package console

import (
	"context"
	"testing"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
)

// A lock that restarted lost the records it still had queued in RAM and
// skipped the LOG_SEQs up to its saved bound. READ_LOG cannot bring those
// back: the platform must stop asking instead of pulling #1 every 10 s.
func TestReadLogGivesUpRecordsTheLockNoLongerHas(t *testing.T) {
	b := newOpsBench(t)
	// The lock still has 20 and 21; everything else below 40 is gone.
	b.lock.logs = map[uint32]bool{20: true, 21: true}
	b.up(&slp.AppMsg{Cmd: slp.EvtAccess, TLV: []slp.TLV{slp.U32(slp.TLVLogSeq, 40), slp.U8(slp.TLVResult, slp.ResultOK)}})

	view := func() LockView {
		b.c.mu.Lock()
		defer b.c.mu.Unlock()
		return *b.c.locks[b.lock.eui]
	}
	if v := view(); v.Missing != 39 {
		t.Fatalf("missing %d, want 39", v.Missing)
	}
	// One pull per readLogRetry; age the gaps past the grace time each round.
	pull := func() {
		b.c.mu.Lock()
		l := b.c.locks[b.lock.eui]
		for s := range l.missing {
			l.missing[s] = time.Now().Add(-time.Minute)
		}
		l.readLogAt = time.Time{}
		b.c.mu.Unlock()
		b.c.pullGaps(context.Background())
		b.run()
	}
	reads := 0
	for i := 0; i < 20 && view().Missing > 0; i++ {
		pull()
		reads++
	}
	v := view()
	if v.Missing != 0 {
		t.Fatalf("still missing %d after %d READ_LOGs", v.Missing, reads)
	}
	if v.Records != 3 || v.Lost != 37 {
		t.Fatalf("records %d lost %d, want 3 and 37", v.Records, v.Lost)
	}
	if reads > 5 {
		t.Fatalf("%d READ_LOGs for 3 ranges", reads)
	}
	// Nothing left to pull: no further READ_LOG.
	before := v.ReadLogs
	pull()
	if view().ReadLogs != before {
		t.Fatal("READ_LOG sent with no gap left")
	}
	// A new gap after that is still pulled: 42 comes back, 41 never existed.
	b.lock.logs[42] = true
	b.up(&slp.AppMsg{Cmd: slp.EvtAccess, TLV: []slp.TLV{slp.U32(slp.TLVLogSeq, 43), slp.U8(slp.TLVResult, slp.ResultOK)}})
	for i := 0; i < 5 && view().Missing > 0; i++ {
		pull()
	}
	if v := view(); v.Missing != 0 || v.Records != 5 || v.Lost != 38 {
		t.Fatalf("new gap: missing %d records %d lost %d", v.Missing, v.Records, v.Lost)
	}
}

// A READ_LOG the lock did not execute (offline, expired) gives nothing up.
func TestReadLogNotExecutedKeepsGap(t *testing.T) {
	b := newOpsBench(t)
	b.up(&slp.AppMsg{Cmd: slp.EvtAccess, TLV: []slp.TLV{slp.U32(slp.TLVLogSeq, 5), slp.U8(slp.TLVResult, slp.ResultOK)}})
	b.c.mu.Lock()
	l := b.c.locks[b.lock.eui]
	l.readLogs = map[uint32]logRange{77: {1, 4}}
	note := b.c.readLogAnsweredLocked(l, &slp.AppMsg{Cmd: slp.RspResult, MsgID: 77, TLV: []slp.TLV{slp.U16(slp.TLVCount, 0)}}, slp.ResultExpired)
	missing, lost := l.Missing, l.Lost
	b.c.mu.Unlock()
	if note != "" || missing != 4 || lost != 0 {
		t.Fatalf("expired READ_LOG: note %q missing %d lost %d", note, missing, lost)
	}
}
