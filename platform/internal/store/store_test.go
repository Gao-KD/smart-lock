package store

import (
	"context"
	"errors"
	"path/filepath"
	"testing"
	"time"
)

type bench struct {
	t    *testing.T
	path string
	s    *Store
	now  time.Time
	id   uint32
	rt   map[uint64]Route
}

func newBench(t *testing.T) *bench {
	b := &bench{t: t, path: filepath.Join(t.TempDir(), "iot.db"), now: time.Unix(1_900_000_000, 0), rt: map[uint64]Route{}}
	b.open()
	t.Cleanup(func() { b.s.Close() })
	for l := uint64(1); l <= 3; l++ {
		b.rt[l] = Route{Gateway: "g", Gen: 1, Ready: true}
	}
	return b
}

func (b *bench) open() {
	s, err := Open(b.path, make([]byte, 32))
	if err != nil {
		b.t.Fatal(err)
	}
	s.now = func() time.Time { return b.now }
	b.s = s
}

func (b *bench) restart() {
	b.s.Close()
	b.open()
}

func desc(o *Op) Event { return Event{Type: "access_change", User: o.User, Result: o.State} }

func (b *bench) next() []Send {
	b.t.Helper()
	out, err := b.s.Access.Next(func(l uint64) Route { return b.rt[l] }, func() (uint32, error) { b.id++; return b.id, nil }, desc)
	if err != nil {
		b.t.Fatal(err)
	}
	return out
}

func (b *bench) submit(cs ...Change) uint64 {
	b.t.Helper()
	id, err := b.s.Access.Submit("p", "", "", [32]byte{}, cs, desc)
	if err != nil {
		b.t.Fatal(err)
	}
	return id
}

func (b *bench) counts(job uint64) map[string]int {
	j, ok, err := b.s.Access.Job(job, nil)
	if err != nil || !ok {
		b.t.Fatal(ok, err)
	}
	return j.Counts
}

func (b *bench) grant(lock uint64, user uint32, card string) Change {
	return Change{Lock: lock, Gen: 1, Action: ActGrant, User: user, Kind: "card", Value: []byte(card), Until: b.now.Add(1000 * time.Hour)}
}

func revokeUser(lock uint64, user uint32) Change {
	return Change{Lock: lock, Gen: 1, Action: ActRevokeUser, User: user}
}

// Moving out must win, whatever is still on its way.
func TestRevokeNeverOvertaken(t *testing.T) {
	b := newBench(t)
	g := b.submit(b.grant(1, 45, "aaaa"))
	first := b.next()
	if len(first) != 1 || string(first[0].Value) != "aaaa" {
		t.Fatal(first)
	}
	r := b.submit(revokeUser(1, 45), b.grant(1, 46, "bbbb"))
	// The grant may still execute: the revocation waits, another user does not.
	if out := b.next(); len(out) != 1 || out[0].Op.User != 46 {
		t.Fatal(out)
	}
	b.now = b.now.Add(CommandTTL + settleSlack)
	out := b.next()
	if len(out) != 1 || out[0].Op.Action != ActRevokeUser {
		t.Fatal(out)
	}
	if c := b.counts(g); c[OpSuperseded] != 1 {
		t.Fatal("the grant would be sent again", c)
	}
	// and granting again waits for the revocation in turn
	b.submit(b.grant(1, 45, "aaaa"))
	for _, x := range b.next() {
		if x.Op.User == 45 {
			t.Fatal("grant overtook the revocation")
		}
	}
	b.s.Access.Answer(1, out[0].Op.Msg, "OK")
	if out = b.next(); len(out) != 1 || out[0].Op.Action != ActGrant {
		t.Fatal(out)
	}
	if c := b.counts(r); c[OpOK] != 1 {
		t.Fatal(c)
	}
}

func TestPendingGrantIsDropped(t *testing.T) {
	b := newBench(t)
	b.rt[1] = Route{Gateway: "g", Gen: 1} // offline
	g := b.submit(b.grant(1, 45, "aaaa"))
	b.submit(revokeUser(1, 45))
	b.rt[1] = Route{Gateway: "g", Gen: 1, Ready: true}
	if out := b.next(); len(out) != 1 || out[0].Op.Action != ActRevokeUser {
		t.Fatal(out)
	}
	if c := b.counts(g); c[OpSuperseded] != 1 {
		t.Fatal(c)
	}
}

func TestRestartKeepsQueue(t *testing.T) {
	b := newBench(t)
	b.rt[2] = Route{Gateway: "g", Gen: 1}
	j := b.submit(b.grant(1, 45, "aaaa"), b.grant(2, 46, "bbbb"))
	out := b.next()
	b.restart()
	b.s.Access.Answer(1, out[0].Op.Msg, "OK") // the answer to the old process
	b.next()
	if c := b.counts(j); c[OpOK] != 1 || c[OpPending] != 1 {
		t.Fatal(c)
	}
	b.restart()
	b.rt[2] = Route{Gateway: "g", Gen: 1, Ready: true}
	if out = b.next(); len(out) != 1 || string(out[0].Value) != "bbbb" {
		t.Fatal(out)
	}
	b.s.Access.Answer(2, out[0].Op.Msg, "FULL")
	b.next()
	if st, _, _ := b.s.Access.Job(j, nil); !st.Done || st.OK || st.Counts[OpRejected] != 1 {
		t.Fatal(st)
	}
	p, err := b.s.Events(EventQuery{})
	if err != nil || len(p.Events) != 2 || p.Events[1].Result != OpRejected {
		t.Fatal(p, err)
	}
}

func TestIdempotency(t *testing.T) {
	b := newBench(t)
	q := b.s.Access
	cs := []Change{b.grant(1, 45, "aaaa")}
	one, err := q.Submit("p", "", "k", [32]byte{1}, cs, desc)
	if err != nil {
		t.Fatal(err)
	}
	b.restart()
	q = b.s.Access
	if again, err := q.Submit("p", "", "k", [32]byte{1}, cs, desc); err != nil || again != one {
		t.Fatal(again, err)
	}
	if _, err := q.Submit("p", "", "k", [32]byte{2}, cs, desc); !errors.Is(err, ErrIdempotency) {
		t.Fatal(err)
	}
	if other, err := q.Submit("other", "", "k", [32]byte{2}, cs, desc); err != nil || other == one {
		t.Fatal(other, err)
	}
}

func TestLimitsAndExpiry(t *testing.T) {
	b := newBench(t)
	var cs []Change
	for l := uint64(1); l <= 3; l++ {
		for i := 0; i < 10; i++ {
			cs = append(cs, b.grant(l, uint32(l*100)+uint32(i), string(rune('a'+i))+"aaa"))
		}
	}
	cs = append(cs, revokeUser(3, 999))
	b.submit(cs...)
	out := b.next()
	if len(out) != 3*perLock {
		t.Fatal(len(out))
	}
	short := b.grant(1, 7, "zzzz")
	short.Until = b.now.Add(time.Minute)
	j := b.submit(short)
	b.now = b.now.Add(2 * time.Minute)
	b.next()
	if c := b.counts(j); c[OpExpired] != 1 {
		t.Fatal(c)
	}
}

func TestMigrate(t *testing.T) {
	b := newBench(t)
	finger := b.grant(1, 45, "\x05\x00")
	finger.Kind = "fingerprint"
	old := b.grant(1, 47, "cccc")
	old.Until = b.now.Add(time.Minute)
	b.submit(b.grant(1, 45, "aaaa"), finger, b.grant(1, 46, "bbbb"), old)
	b.submit(revokeUser(1, 46))
	b.now = b.now.Add(time.Hour)
	if err := b.s.Access.Migrate(1, 2, 1, "tech", func(k string) bool { return k == "card" }, desc); err != nil {
		t.Fatal(err)
	}
	delete(b.rt, 1)
	out := b.next()
	if len(out) != 1 || out[0].Op.Lock != 2 || out[0].Op.User != 45 || string(out[0].Value) != "aaaa" {
		t.Fatal(out)
	}
	if g, _ := b.s.Access.Grants(1); len(g) != 0 {
		t.Fatal(g)
	}
	if g, _ := b.s.Access.Grants(2); len(g) != 1 || g[0].Confirmed {
		t.Fatal(g)
	}
}

func TestEvents(t *testing.T) {
	b := newBench(t)
	for i := byte(0); i < 5; i++ {
		if ok, err := b.s.Append(uint64(1+i%2), Event{Type: "access", LockSeq: uint32(i) + 1}, []byte{i}); !ok || err != nil {
			t.Fatal(ok, err)
		}
	}
	b.restart()
	if ok, err := b.s.Append(1, Event{Type: "access"}, []byte{0}); ok || err != nil {
		t.Fatal("record stored twice", err)
	}
	p, _ := b.s.Events(EventQuery{After: 1, Lock: 1, Limit: 1})
	if len(p.Events) != 1 || p.Events[0].Seq != 3 || !p.More || p.Next != 3 {
		t.Fatalf("%+v", p)
	}
	p, _ = b.s.Events(EventQuery{Latest: true, Limit: 2})
	if len(p.Events) != 2 || p.Events[0].Seq != 5 {
		t.Fatalf("%+v", p)
	}
	p, _ = b.s.Events(EventQuery{Latest: true, Before: 2})
	if len(p.Events) != 1 || p.Events[0].Seq != 1 {
		t.Fatalf("%+v", p)
	}
	seqs, _, _ := b.s.LockHistory(1, time.Time{}, 10)
	if len(seqs) != 3 {
		t.Fatal(seqs)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	go func() {
		time.Sleep(20 * time.Millisecond)
		b.s.Append(3, Event{Type: "alarm"}, nil)
	}()
	if p, _ = b.s.WaitEvents(ctx, EventQuery{After: 5}); len(p.Events) != 1 || p.Events[0].Type != "alarm" {
		t.Fatalf("%+v", p)
	}
	j := b.submit(Change{Lock: 1, Gen: 1, Action: ActRevokeUser, User: 1, Local: true})
	b.now = b.now.Add(100 * time.Hour)
	if err := b.s.Prune(time.Hour); err != nil {
		t.Fatal(err)
	}
	if p, _ = b.s.Events(EventQuery{}); len(p.Events) != 0 {
		t.Fatal(p)
	}
	if _, ok, _ := b.s.Access.Job(j, nil); ok {
		t.Fatal("old job kept")
	}
	b.s.Append(1, Event{Type: "x"}, []byte{0})
	if p, _ = b.s.Events(EventQuery{}); len(p.Events) != 1 || p.Events[0].Seq < 7 {
		t.Fatal("sequence reused", p)
	}
}

func TestKeys(t *testing.T) {
	b := newBench(t)
	tok, k, err := b.s.NewKey("a", "partner", "root", b.now.Add(time.Hour))
	if err != nil {
		t.Fatal(err)
	}
	if _, _, err := b.s.NewKey("a", "operator", "root", time.Time{}); err == nil {
		t.Fatal("name used twice")
	}
	if got, ok := b.s.KeyByToken(tok); !ok || got.ID != k.ID {
		t.Fatal(got, ok)
	}
	b.now = b.now.Add(2 * time.Hour)
	if _, ok := b.s.KeyByToken(tok); ok {
		t.Fatal("expired key accepted")
	}
	if ok, err := b.s.DeleteKey(k.ID); !ok || err != nil {
		t.Fatal(ok, err)
	}
}
