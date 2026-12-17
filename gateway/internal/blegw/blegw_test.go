package blegw

import (
	"sync"
	"testing"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/ble"
	"github.com/Gao-KD/smart-lock/common/slpgo/simnet"
	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/gateway/internal/runtime"
	"github.com/Gao-KD/smart-lock/gateway/internal/topics"
)

const gwEUI = 0x6A00000000000101

// ---- a lock played in Go (the C node is tested in firmware/lock/tests) ----

type fakeLock struct {
	eui      uint64
	kLink    []byte
	kApp     []byte
	fc       uint32
	upseq    uint32
	seq      uint8
	ready    bool
	conn     bool
	flags    uint8
	ignore   bool // stops answering (radio shadow)
	rxLast   uint32
	executed []uint32
	ch       []byte
	reason   uint8
}

func newFakeLock(eui uint64) *fakeLock {
	return &fakeLock{eui: eui, kLink: simnet.Key(simnet.TagLink, eui), kApp: simnet.Key(simnet.TagApp, eui)}
}

func (l *fakeLock) adv() []byte {
	l.fc++
	return ble.BuildAdv(l.kLink, l.eui, l.flags, l.fc)
}

func (l *fakeLock) frame(typ uint8, ack bool, seq uint8, pl []byte) []byte {
	l.fc++
	b, err := ble.Unicast(typ, ack, seq, l.fc, pl).EncodeSecure(l.kLink, l.eui)
	if err != nil {
		panic(err)
	}
	return b
}

func (l *fakeLock) authReq() []byte {
	l.ch = []byte{byte(l.eui), 2, 3, 4, 5, 6, 7, 8}
	pl := append([]byte{ble.MacAuthReq}, l.ch...)
	pl = append(pl, l.reason, 0, 0)
	l.seq++
	return l.frame(slp.FTMacCmd, false, l.seq, pl)
}

// rx handles one gateway write and returns the lock's answers.
func (l *fakeLock) rx(b []byte, gw uint64, grpLink, grpApp []byte) [][]byte {
	if l.ignore {
		return nil
	}
	f, _, err := slp.Decode(b)
	if err != nil {
		return nil
	}
	key := l.kLink
	if f.DstMode == slp.AddrShort {
		key = grpLink
	}
	g, err := slp.DecodeSecure(b, func(*slp.Frame) ([]byte, uint64, error) { return key, gw, nil })
	if err != nil || (f.DstMode == slp.AddrNone && g.FrameCounter <= l.rxLast) {
		return nil
	}
	if f.DstMode == slp.AddrNone {
		l.rxLast = g.FrameCounter
	}
	switch g.Type {
	case slp.FTMacCmd:
		if len(g.Payload) >= ble.AuthRspLen && g.Payload[0] == ble.MacAuthRsp && string(g.Payload[1:9]) == string(l.ch) {
			l.ready = true
			l.seq++
			hb := &slp.AppMsg{Cmd: slp.EvtHeartbeat, MsgID: 1}
			l.upseq++
			return [][]byte{l.frame(slp.FTData, true, l.seq, slp.SealUp(l.kApp, l.eui, l.upseq, hb))}
		}
	case slp.FTData:
		if !l.ready {
			return nil
		}
		out := [][]byte{l.frame(slp.FTAck, false, g.Seq, nil)}
		var m *slp.AppMsg
		if f.DstMode == slp.AddrShort {
			m, err = slp.OpenDown(grpApp, gw, g.Payload)
		} else {
			m, err = slp.OpenDown(l.kApp, l.eui, g.Payload)
		}
		if err != nil {
			return out
		}
		l.executed = append(l.executed, m.MsgID)
		res := &slp.AppMsg{Cmd: slp.RspResult, MsgID: m.MsgID, TLV: []slp.TLV{slp.U8(slp.TLVResult, 0)}}
		l.upseq++
		l.seq++
		return append(out, l.frame(slp.FTData, true, l.seq, slp.SealUp(l.kApp, l.eui, l.upseq, res)))
	}
	return nil
}

// ---- a fake controller connecting the manager to fake locks ----

type air struct {
	t      *testing.T
	m      *Manager
	locks  map[uint64]*fakeLock
	queue  []Event
	conns  int
	maxSim int
	now    time.Time
	grpL   []byte
	grpA   []byte
}

func (a *air) Connect(eui uint64) error {
	l := a.locks[eui]
	if l == nil || l.ignore {
		a.queue = append(a.queue, Event{Kind: EvConnectFailed, EUI: eui})
		return nil
	}
	l.conn = true
	a.conns++
	if a.conns > a.maxSim {
		a.maxSim = a.conns
	}
	a.queue = append(a.queue, Event{Kind: EvConnected, EUI: eui, RSSI: -60}, Event{Kind: EvData, EUI: eui, Data: l.authReq()})
	return nil
}

func (a *air) Disconnect(eui uint64) error {
	if l := a.locks[eui]; l != nil && l.conn {
		l.conn, l.ready = false, false
		a.conns--
		a.queue = append(a.queue, Event{Kind: EvDisconnected, EUI: eui, Reason: 0x16})
	}
	return nil
}

func (a *air) Write(eui uint64, b []byte) error {
	l := a.locks[eui]
	if l == nil || !l.conn {
		return nil
	}
	for _, r := range l.rx(b, gwEUI, a.grpL, a.grpA) {
		a.queue = append(a.queue, Event{Kind: EvData, EUI: eui, Data: r})
	}
	return nil
}

func (a *air) Events() <-chan Event { return nil }

// drop simulates a supervision timeout seen by both sides.
func (a *air) drop(eui uint64) {
	l := a.locks[eui]
	l.conn, l.ready = false, false
	a.conns--
	a.queue = append(a.queue, Event{Kind: EvDisconnected, EUI: eui, Reason: 0x08})
}

func (a *air) advertise() {
	for _, l := range a.locks {
		if !l.conn && !l.ignore {
			a.queue = append(a.queue, Event{Kind: EvAdv, EUI: l.eui, RSSI: -70, Data: l.adv()})
		}
	}
}

// run delivers queued events until quiet, then advances the clock by step
// and ticks, n times.
func (a *air) run(n int, step time.Duration) {
	for i := 0; i < n; i++ {
		for len(a.queue) > 0 {
			ev := a.queue[0]
			a.queue = a.queue[1:]
			a.m.Handle(ev)
		}
		a.now = a.now.Add(step)
		a.m.Tick()
		for len(a.queue) > 0 {
			ev := a.queue[0]
			a.queue = a.queue[1:]
			a.m.Handle(ev)
		}
	}
}

type recPub struct {
	mu   sync.Mutex
	msgs map[topics.Kind][]any
}

func (p *recPub) Publish(k topics.Kind, v any, _ bool) {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.msgs == nil {
		p.msgs = map[topics.Kind][]any{}
	}
	p.msgs[k] = append(p.msgs[k], v)
}

func (p *recPub) acks(state string) []runtime.Ack {
	p.mu.Lock()
	defer p.mu.Unlock()
	var out []runtime.Ack
	for _, v := range p.msgs[topics.UpAck] {
		if a := v.(runtime.Ack); a.State == state {
			out = append(out, a)
		}
	}
	return out
}

func (p *recPub) links(state string) int {
	p.mu.Lock()
	defer p.mu.Unlock()
	n := 0
	for _, v := range p.msgs[topics.UpLink] {
		if v.(LinkMsg).State == state {
			n++
		}
	}
	return n
}

func setup(t *testing.T, n int, role uint8, maxConns int) (*air, *recPub, []uint64) {
	a := &air{t: t, locks: map[uint64]*fakeLock{}, now: time.Unix(1_760_000_000, 0),
		grpL: simnet.Key(simnet.TagGrpLink, gwEUI), grpA: simnet.Key(simnet.TagGrpApp, gwEUI)}
	var confs []LockConf
	var euis []uint64
	for i := 1; i <= n; i++ {
		eui := simnet.LockEUI(1, 3, i)
		a.locks[eui] = newFakeLock(eui)
		confs = append(confs, LockConf{EUI: eui, Role: role})
		euis = append(euis, eui)
	}
	pub := &recPub{}
	a.m = New(Config{ID: "gw-1-1", EUI: gwEUI, MaxConns: maxConns, Locks: confs, GrpKey: a.grpL,
		LinkKey: func(e uint64) []byte { return simnet.Key(simnet.TagLink, e) }, Now: func() time.Time { return a.now }}, a, pub)
	return a, pub, euis
}

func unlockBatch(euis []uint64, base uint32, exp time.Time) runtime.Batch {
	var b runtime.Batch
	for i, e := range euis {
		id := base + uint32(i)
		b.Items = append(b.Items, runtime.BatchItem{MsgID: id, LockEUI: runtime.HexEUI(e), Priority: 1, ExpiresAt: exp,
			AppPayload: slp.SealDownRaw(simnet.Key(simnet.TagApp, e), e, slp.CmdUnlock, id, uint32(exp.Unix()), nil)})
	}
	return b
}

func TestConnectAuthAndBatch(t *testing.T) {
	a, pub, euis := setup(t, 24, ble.RolePrimary, 30)
	a.advertise()
	a.run(30, 20*time.Millisecond)
	if got := a.m.ReadyCount(); got != 24 {
		t.Fatalf("ready %d of 24", got)
	}
	if pub.links("up") != 24 || len(pub.msgs[topics.UpEvent]) != 24 {
		t.Fatalf("link up %d, heartbeats %d", pub.links("up"), len(pub.msgs[topics.UpEvent]))
	}
	start := a.now
	a.m.HandleBatch(unlockBatch(euis, 100, a.now.Add(30*time.Second)))
	a.run(1, 10*time.Millisecond)
	if d := pub.acks("delivered"); len(d) != 24 {
		t.Fatalf("delivered %d of 24", len(d))
	}
	if len(pub.msgs[topics.UpResult]) != 24 {
		t.Fatalf("results %d", len(pub.msgs[topics.UpResult]))
	}
	if a.now.Sub(start) > time.Second {
		t.Fatal("batch took more than one connection event")
	}
	for _, e := range euis {
		if len(a.locks[e].executed) != 1 {
			t.Fatalf("%016x executed %v", e, a.locks[e].executed)
		}
	}
}

func TestMaxConnections(t *testing.T) {
	a, _, _ := setup(t, 8, ble.RolePrimary, 5)
	a.advertise()
	a.run(20, 20*time.Millisecond)
	if a.m.ReadyCount() != 5 || a.maxSim > 5 {
		t.Fatalf("ready %d, max simultaneous %d", a.m.ReadyCount(), a.maxSim)
	}
}

func TestBackupWaitsForAnyFlag(t *testing.T) {
	a, pub, euis := setup(t, 3, ble.RoleBackup, 30)
	a.advertise()
	a.run(10, 50*time.Millisecond)
	if a.m.ReadyCount() != 0 {
		t.Fatal("backup connected during the primary window")
	}
	a.locks[euis[0]].flags = ble.FlagAny
	a.advertise()
	a.run(10, 50*time.Millisecond)
	if !a.m.Ready(euis[0]) || a.m.ReadyCount() != 1 {
		t.Fatalf("backup takeover: ready=%d", a.m.ReadyCount())
	}
	l := pub.msgs[topics.UpLink][0].(LinkMsg)
	if l.Role != "backup" || l.State != "up" {
		t.Fatalf("%+v", l)
	}
}

func TestForgedAdvAndAuthIgnored(t *testing.T) {
	a, _, euis := setup(t, 1, ble.RolePrimary, 30)
	l := a.locks[euis[0]]
	good := l.kLink
	l.kLink = []byte("attacker-key-012")
	a.advertise()
	a.run(5, 50*time.Millisecond)
	if a.m.Stats.Rejected == 0 || a.m.ReadyCount() != 0 {
		t.Fatal("forged advertisement accepted")
	}
	// Valid advertisement, but the AUTH_REQ is forged: no session, and the
	// gateway drops the link after AuthTimeout.
	l.kLink = good
	a.queue = append(a.queue, Event{Kind: EvAdv, EUI: l.eui, RSSI: -60, Data: l.adv()})
	l.kLink = []byte("attacker-key-012")
	a.run(1, 10*time.Millisecond)
	if a.m.ReadyCount() != 0 {
		t.Fatal("forged AUTH_REQ accepted")
	}
	a.run(40, 100*time.Millisecond)
	if a.m.Stats.AuthFail == 0 {
		t.Fatal("unauthenticated link not dropped")
	}
}

func TestDisconnectRequeueAndLinkDownFail(t *testing.T) {
	a, pub, euis := setup(t, 2, ble.RolePrimary, 30)
	a.advertise()
	a.run(10, 20*time.Millisecond)
	l := a.locks[euis[0]]

	// The lock stops answering mid-command: retries, then the link drops;
	// the command goes back to the queue and is delivered after reconnect.
	l.ignore = true
	a.m.HandleBatch(unlockBatch(euis[:1], 500, a.now.Add(time.Hour)))
	a.run(3, time.Second)
	if len(pub.acks("retrying")) == 0 {
		t.Fatal("no retry")
	}
	a.drop(l.eui)
	a.run(1, 100*time.Millisecond)
	if pub.links("down") != 1 {
		t.Fatal("no link down")
	}
	l.ignore = false
	l.reason = ble.AuthReconnect
	a.advertise()
	a.run(5, 50*time.Millisecond)
	if len(pub.acks("delivered")) != 1 || len(l.executed) != 1 {
		t.Fatalf("delivered %d, executed %v", len(pub.acks("delivered")), l.executed)
	}

	// Gone for good: queued commands are handed back after LinkDownFail.
	l.ignore = true
	a.drop(l.eui)
	a.m.HandleBatch(unlockBatch(euis[:1], 600, a.now.Add(time.Hour)))
	a.run(35, time.Second)
	f := pub.acks("failed")
	if len(f) != 1 || f[0].MsgID != 600 || f[0].Reason != "lock link down" {
		t.Fatalf("failed acks %+v", f)
	}
}

func TestBroadcastAndReplay(t *testing.T) {
	a, pub, euis := setup(t, 4, ble.RolePrimary, 30)
	a.advertise()
	a.run(10, 20*time.Millisecond)
	exp := a.now.Add(30 * time.Second)
	pl := slp.SealDownRaw(a.grpA, gwEUI, slp.CmdLockdown, 900, uint32(exp.Unix()), nil)
	a.m.HandleBatch(runtime.Batch{Items: []runtime.BatchItem{{MsgID: 900, Group: 0xFFFF, Priority: 0, ExpiresAt: exp, AppPayload: pl}}})
	a.run(1, 10*time.Millisecond)
	d := pub.acks("delivered")
	if len(d) != 1 || d[0].Cells != 4 {
		t.Fatalf("broadcast delivered %+v", d)
	}
	for _, e := range euis {
		if len(a.locks[e].executed) != 1 {
			t.Fatal("broadcast not executed everywhere")
		}
	}
	// A recorded uplink sent again is dropped.
	up := len(pub.msgs[topics.UpResult])
	l := a.locks[euis[0]]
	old := l.fc
	l.fc = 1
	a.queue = append(a.queue, Event{Kind: EvData, EUI: l.eui, Data: l.frame(slp.FTData, true, 1,
		slp.SealUp(l.kApp, l.eui, 99, &slp.AppMsg{Cmd: slp.RspResult, MsgID: 1}))})
	l.fc = old
	a.run(1, 10*time.Millisecond)
	if len(pub.msgs[topics.UpResult]) != up {
		t.Fatal("replayed uplink forwarded")
	}
}

// down/gw replaces the lock list: a removed lock is dropped and its queued
// commands fail back, a new one is connected, a wrong key never authenticates.
func TestSetLocks(t *testing.T) {
	a, pub, euis := setup(t, 2, ble.RolePrimary, 30)
	a.advertise()
	a.run(10, 20*time.Millisecond)
	if !a.m.Ready(euis[0]) || !a.m.Ready(euis[1]) {
		t.Fatal("not connected")
	}
	a.locks[euis[1]].ignore = true // stops answering: a command stays queued
	a.m.HandleBatch(unlockBatch(euis[1:], 700, a.now.Add(time.Hour)))

	extra := simnet.LockEUI(1, 3, 9)
	a.locks[extra] = newFakeLock(extra)
	bad := simnet.LockEUI(1, 3, 10)
	a.locks[bad] = newFakeLock(bad)
	keys := map[uint64][]byte{
		euis[0]: simnet.Key(simnet.TagLink, euis[0]),
		extra:   simnet.Key(simnet.TagLink, extra),
		bad:     simnet.Key(simnet.TagLink, extra), // not its key
	}
	a.m.SetLocks([]LockConf{{EUI: euis[0], Role: ble.RoleBackup}, {EUI: extra, Role: ble.RolePrimary},
		{EUI: bad, Role: ble.RolePrimary}}, keys, nil, 0)
	a.run(1, 10*time.Millisecond)
	if f := pub.acks("failed"); len(f) != 1 || f[0].MsgID != 700 || f[0].Reason != "lock not bound to this gateway" {
		t.Fatalf("failed acks %+v", f)
	}
	if a.m.Ready(euis[1]) {
		t.Fatal("removed lock still served")
	}
	if !a.m.Ready(euis[0]) {
		t.Fatal("kept lock was dropped")
	}
	a.advertise()
	a.run(10, 20*time.Millisecond)
	if !a.m.Ready(extra) {
		t.Fatal("added lock not connected")
	}
	if a.m.Ready(bad) {
		t.Fatal("lock with a wrong key authenticated")
	}
}

// Install mode (docs/manufacturing.md): an unbound lock is reported with its
// RSSI whether or not it is on the list; a listed one is connected even as
// backup, and the AUTH_RSP names the gateway so the lock can verify it.
func TestUnboundLock(t *testing.T) {
	a, pub, euis := setup(t, 1, ble.RoleBackup, 30)
	stranger := newFakeLock(simnet.LockEUI(1, 9, 9))
	stranger.flags = ble.FlagUnbound
	a.locks[stranger.eui] = stranger
	a.locks[euis[0]].flags = ble.FlagUnbound
	a.advertise()
	a.run(10, 50*time.Millisecond)
	if !a.m.Ready(euis[0]) {
		t.Fatal("unbound listed lock not connected")
	}
	if a.m.Ready(stranger.eui) {
		t.Fatal("unlisted lock connected")
	}
	if pub.links("unbound") != 2 {
		t.Fatalf("unbound reports %d", pub.links("unbound"))
	}
	a.advertise()
	a.run(1, time.Second)
	if pub.links("unbound") != 2 {
		t.Fatal("unbound report not rate-limited")
	}
	a.now = a.now.Add(UnboundReportEvery)
	a.advertise()
	a.run(1, time.Second)
	if pub.links("unbound") != 3 {
		t.Fatalf("stranger not reported again: %d", pub.links("unbound"))
	}
}

func TestAuthRspNamesGateway(t *testing.T) {
	f := ble.Named(ble.Unicast(slp.FTMacCmd, false, 1, 5, ble.AuthRsp(make([]byte, 8), 1, ble.RolePrimary)), gwEUI)
	b, err := f.EncodeSecure(simnet.Key(simnet.TagLink, 1), gwEUI)
	if err != nil {
		t.Fatal(err)
	}
	g, _, err := slp.Decode(b)
	if err != nil || g.SrcMode != slp.AddrLong || g.Src != gwEUI {
		t.Fatalf("%+v %v", g, err)
	}
}
