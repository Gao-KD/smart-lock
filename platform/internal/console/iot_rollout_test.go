package console

import (
	"crypto/ecdh"
	"crypto/rand"
	"fmt"
	"strings"
	"testing"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
)

// rollBench has n bound locks in building B that hang on two gateways.
func rollBench(t *testing.T, n int) (*accessBench, []uint64) {
	b := newAccessBench(t, false)
	fl := b.c.Reg.Fleet
	check := func(err error) {
		t.Helper()
		if err != nil {
			t.Fatal(err)
		}
	}
	priv, err := ecdh.X25519().GenerateKey(rand.Reader)
	check(err)
	csv := "kind,eui,model,hw,fw,id,tenant,ble_addr,addr_type,batch,created_at,secret\n"
	row := func(kind fleet.Kind, eui uint64, addr, secret string) {
		id := fmt.Sprintf("%016x", eui)
		sealed, err := fleet.SealSecret(priv.PublicKey(), kind, id, []byte(secret))
		check(err)
		csv += fmt.Sprintf("%s,%s,L,A,1.0.0,,s,%s,random,b,,%s\n", kind, id, addr, sealed)
	}
	const key = "101112131415161718191a1b1c1d1e1f"
	gws := []uint64{0x6a00000000000201, 0x6a00000000000202}
	for i, g := range gws {
		row(fleet.KindGateway, g, fmt.Sprintf("c2020202020%d", i), `{"k_wrap":"`+key+`"}`)
	}
	var euis []uint64
	for i := range n {
		euis = append(euis, uint64(0x5a00000000020000+i))
		row(fleet.KindLock, euis[i], "", `{"k_link":"`+key+`","k_app":"`+key+`"}`)
	}
	rep, err := fl.Import(strings.NewReader(csv), priv)
	check(err)
	if rep.Added != n+2 {
		t.Fatalf("%+v", rep)
	}
	for i, g := range gws {
		_, err := fl.InstallGateway(g, "B", 1, i+1, "")
		check(err)
	}
	for i, e := range euis {
		_, err := fl.InstallLock(e, "B", 1, fmt.Sprint(101+i), false)
		check(err)
		g, _, _ := fl.Device(gws[i%2])
		_, err = fl.Assign(e, g.ID, "", false)
		check(err)
		qs, err := fl.BindingRequests(e, g.ID)
		check(err)
		ids := []uint32{}
		for j := range qs {
			ids = append(ids, uint32(1000*(i+1)+j))
		}
		fl.BindingSent(e, ids)
		for _, id := range ids {
			fl.OnResult(e, id, true)
		}
		if d, _, _ := fl.Device(e); d.State != fleet.StateBound {
			t.Fatalf("%+v", d)
		}
		b.c.ensureFleetLock(e)
		b.c.locks[e].LinkUp, b.c.locks[e].Gateway = true, g.ID
	}
	return b, euis
}

func (b *accessBench) sessions(euis []uint64, state string) (out []uint64) {
	for _, e := range euis {
		if s := b.c.otaSessionFor(e); s != nil && s.State == state {
			out = append(out, e)
		}
	}
	return
}

func (b *accessBench) finish(eui uint64, ok bool) {
	s := b.c.otaSessionFor(eui)
	b.c.ops.mu.Lock()
	defer b.c.ops.mu.Unlock()
	if ok {
		s.State = "confirmed"
		b.c.ops.device(eui).FwVer = s.Version + "+0"
	} else {
		s.State, s.Reason = "failed", "签名错误"
	}
}

func startRollout(b *accessBench, version string) *rollout {
	b.t.Helper()
	img, err := b.c.addImage(version, []byte("image "+version), false, time.Now())
	if err != nil {
		b.t.Fatal(err)
	}
	b.req("POST", "/iot/v1/rollouts", testOps, `{"image_id":"`+img.ID+`","building":"B"}`, 201)
	b.req("POST", "/iot/v1/rollouts", testOps, `{"image_id":"`+img.ID+`","building":"B"}`, 409)
	return b.c.iot.rollouts[len(b.c.iot.rollouts)-1]
}

func TestRollout(t *testing.T) {
	b, euis := rollBench(t, 5)
	a := b.c.iot
	b.c.ops.mu.Lock()
	b.c.ops.device(euis[4]).FwVer = "1.4.0+0" // newer: never set back
	b.c.ops.mu.Unlock()
	b.c.locks[euis[3]].LinkUp = false
	r := startRollout(b, "1.3.0")
	a.rollOn(time.Now())
	a.rollOn(time.Now())
	first := b.sessions(euis, "begin")
	if len(first) != 1 {
		t.Fatalf("the first lock goes alone: %x", first)
	}
	b.finish(first[0], true)
	a.rollOn(time.Now())
	if n := len(b.sessions(euis, "begin")); n != 2 { // one per gateway
		t.Fatal(n)
	}
	for _, e := range b.sessions(euis, "begin") {
		b.finish(e, true)
	}
	a.rollOn(time.Now())
	if v := a.look(r, nil); r.State != rollActive || v.Done != 4 || len(v.Offline) != 1 || v.Total != 5 {
		t.Fatalf("%s %+v", r.State, v)
	}
	b.c.locks[euis[3]].LinkUp = true // it comes back
	a.rollOn(time.Now())
	b.finish(euis[3], true)
	a.rollOn(time.Now())
	if r.State != rollDone || b.c.otaSessionFor(euis[4]) != nil {
		t.Fatal(r.State)
	}
}

func TestRolloutPausesAndStops(t *testing.T) {
	b, euis := rollBench(t, 6)
	a := b.c.iot
	r := startRollout(b, "1.3.0")
	for range 20 {
		a.rollOn(time.Now())
		for _, e := range b.sessions(euis, "begin") {
			b.finish(e, false)
		}
	}
	if r.State != rollPaused || len(r.Failed) != 3 {
		t.Fatalf("%+v", r)
	}
	for _, e := range euis[3:] {
		if b.c.otaSessionFor(e) != nil {
			t.Fatal("bad firmware reached more locks")
		}
	}
	b.req("POST", "/iot/v1/rollouts/"+r.ID+"/resume", testOps, "", 200)
	a.rollOn(time.Now())
	running := b.sessions(euis, "begin")
	if len(running) != 1 {
		t.Fatal(running)
	}
	b.req("POST", "/iot/v1/rollouts/"+r.ID+"/stop", testOps, "", 200)
	if len(b.sessions(euis, "aborted")) != 1 {
		t.Fatal("still sending")
	}
	b.c.otaOnUplink(running[0], &slp.AppMsg{Cmd: slp.EvtHeartbeat, TLV: []slp.TLV{slp.U8(slp.TLVHBReason, slp.HBReconnect)}})
	a.rollOn(time.Now())
	if len(b.sessions(euis, "begin")) != 0 {
		t.Fatal("went on")
	}
	a.rollouts = nil // restart
	a.recall()
	if len(a.rollouts) != 1 || a.rollouts[0].State != rollStopped {
		t.Fatal(a.rollouts)
	}
}

func TestRolloutLater(t *testing.T) {
	b, euis := rollBench(t, 1)
	img, _ := b.c.addImage("1.3.0", []byte("x"), false, time.Now())
	at := time.Now().Add(time.Hour)
	b.req("POST", "/iot/v1/rollouts", testOps, `{"image_id":"`+img.ID+`","building":"B","start_at":"`+at.Format(time.RFC3339)+`"}`, 201)
	b.c.iot.rollOn(time.Now())
	if b.c.otaSessionFor(euis[0]) != nil {
		t.Fatal("too early")
	}
	b.c.iot.rollOn(at.Add(time.Second))
	if b.c.otaSessionFor(euis[0]) == nil {
		t.Fatal("not started")
	}
}
