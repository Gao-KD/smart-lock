package console

import (
	"context"
	"crypto/ecdh"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/ble"
	"github.com/Gao-KD/smart-lock/common/slpgo/simnet"
	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/platform/internal/dispatch"
	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
)

type capPub struct {
	mu      sync.Mutex
	batches []dispatch.Batch
}

func (p *capPub) Publish(_ context.Context, b dispatch.Batch) error {
	p.mu.Lock()
	p.batches = append(p.batches, b)
	p.mu.Unlock()
	return nil
}

// The whole install path on the platform side: factory file imported,
// gateway and lock scanned, gateways report the unbound lock, the lock
// comes up on one of them, the binding CONFIG goes out sealed with the
// lock's own K_app, the lock's results make it "bound".
func TestFleetInstallFlow(t *testing.T) {
	priv, _ := ecdh.X25519().GenerateKey(rand.Reader)
	kek := make([]byte, 32)
	rand.Read(kek)
	var cfgMu sync.Mutex
	changed := map[string]int{}
	fl, err := fleet.Open(fleet.Config{KEK: kek, Tenant: "school-a",
		OnGWChanged: func(ids []string) {
			cfgMu.Lock()
			for _, id := range ids {
				changed[id]++
			}
			cfgMu.Unlock()
		}})
	if err != nil {
		t.Fatal(err)
	}
	kApp, kLink := make([]byte, 16), make([]byte, 16)
	rand.Read(kApp)
	rand.Read(kLink)
	const lockEUI, gw1EUI, gw2EUI = "d0d1d2d3d4d5d6d7", "e0e1e2e3e4e5e6e7", "e0e1e2e3e4e5e6e8"
	sec := func(kind fleet.Kind, eui, js string) string {
		s, err := fleet.SealSecret(priv.PublicKey(), kind, eui, []byte(js))
		if err != nil {
			t.Fatal(err)
		}
		return s
	}
	csv := "kind,eui,model,hw,fw,id,tenant,ble_addr,addr_type,batch,created_at,secret\n" +
		fmt.Sprintf("gateway,%s,GW,A,1,,school-a,c1c2c3c4c5c6,random,b,,%s\n", gw1EUI, sec(fleet.KindGateway, gw1EUI, `{"k_wrap":"000102030405060708090a0b0c0d0e0f"}`)) +
		fmt.Sprintf("gateway,%s,GW,A,1,,school-a,c1c2c3c4c5c7,random,b,,%s\n", gw2EUI, sec(fleet.KindGateway, gw2EUI, `{"k_wrap":"0f0102030405060708090a0b0c0d0e0f"}`)) +
		fmt.Sprintf("lock,%s,L,A,1,,,,,b,,%s\n", lockEUI, sec(fleet.KindLock, lockEUI,
			fmt.Sprintf(`{"k_link":"%s","k_app":"%s"}`, hex.EncodeToString(kLink), hex.EncodeToString(kApp))))
	if rep, err := fl.Import(strings.NewReader(csv), priv); err != nil || rep.Added != 3 {
		t.Fatalf("%+v %v", rep, err)
	}

	layout := simnet.Layout{Building: 1, Floors: 1, Rooms: 2, LocksPerGW: 2}
	pub := &capPub{}
	reg := Registry{Tenant: "school-a", Layout: layout, Routes: NewRoutes(), Fleet: fl}
	svc := dispatch.New(dispatch.Config{}, reg, Sealer{Fleet: fl}, pub)
	c := New("school-a", layout, svc, time.Hour)
	c.Reg = reg

	g1, g2 := "gw-"+gw1EUI, "gw-"+gw2EUI
	lock, _, _ := fleet.ParseEUI(lockEUI)
	if _, err := fl.InstallGateway(mustEUI(gw1EUI), "7", 3, 1, ""); err != nil {
		t.Fatal(err)
	}
	if _, err := fl.InstallGateway(mustEUI(gw2EUI), "7", 3, 2, ""); err != nil {
		t.Fatal(err)
	}
	if _, err := fl.InstallLock(lock, "7", 3, "305", false); err != nil {
		t.Fatal(err)
	}
	link := func(gw, state string, rssi int) {
		b, _ := json.Marshal(map[string]any{"lock_eui": lockEUI, "state": state, "role": "backup", "rssi": rssi})
		c.HandleUplink(gw, "up/link", b)
	}
	link(g1, "unbound", -80)
	link(g2, "unbound", -60)
	d, _, _ := fl.Device(lock)
	if d.Primary != g2 || d.Backup != g1 {
		t.Fatalf("assignment from RSSI: %+v", d)
	}
	cfgMu.Lock()
	if changed[g1] == 0 || changed[g2] == 0 {
		t.Fatalf("gateway lists not republished: %v", changed)
	}
	cfgMu.Unlock()

	// the lock connects to g1 (listed there as backup): binding goes via g1
	link(g1, "up", -80)
	if len(pub.batches) != 1 || pub.batches[0].Gateway != g1 || len(pub.batches[0].Items) != 2 {
		t.Fatalf("binding batch: %+v", pub.batches)
	}
	var ids []uint32
	for i, it := range pub.batches[0].Items {
		m, err := slp.OpenDown(kApp, lock, it.AppPayload)
		if err != nil || m.Cmd != dispatch.CmdConfig {
			t.Fatalf("item %d does not open with the lock's K_app: %v", i, err)
		}
		types := map[uint8]int{}
		for _, tl := range m.TLV {
			types[tl.Type]++
		}
		if i == 0 && (types[ble.TLVCfgBLEGateway] != 2 || types[ble.TLVCfgBLEGroup] != 1) {
			t.Fatalf("first CONFIG: %v", types)
		}
		if i == 1 && (types[ble.TLVCfgBLEGroup] != 1 || len(types) != 1) {
			t.Fatalf("second CONFIG: %v", types)
		}
		ids = append(ids, it.MsgID)
	}
	// the lock answers OK to both
	for n, id := range ids {
		res := &slp.AppMsg{Cmd: slp.RspResult, MsgID: id, TLV: []slp.TLV{slp.U8(slp.TLVResult, slp.ResultOK)}}
		b, _ := json.Marshal(map[string]any{"lock_eui": lockEUI, "app_payload": slp.SealUp(kApp, lock, uint32(10+n), res)})
		c.HandleUplink(g1, "up/result", b)
	}
	if d, _, _ = fl.Device(lock); d.State != fleet.StateBound {
		t.Fatalf("state %s", d.State)
	}
	if l, ok := c.Lock(lock); !ok || l.Room != "7-305" {
		t.Fatalf("console lock view %+v", l)
	}
	// remote commands now go through the fleet route, sealed with K_app
	if _, err := svc.Unlock(context.Background(), lock, 3); err != nil {
		t.Fatal(err)
	}
	last := pub.batches[len(pub.batches)-1]
	if _, err := slp.OpenDown(kApp, lock, last.Items[0].AppPayload); err != nil || last.Gateway != g1 {
		t.Fatalf("unlock: %v via %s", err, last.Gateway)
	}

	// lock ops on a fleet lock (docs/ble/lock-protocol.md 17, 25.4)
	srv := httptest.NewServer(c.Handler())
	defer srv.Close()
	post := func(path, body string) int {
		r, err := http.Post(srv.URL+path, "application/json", strings.NewReader(body))
		if err != nil {
			t.Fatal(err)
		}
		r.Body.Close()
		return r.StatusCode
	}
	upseq := uint32(20)
	answer := func(from int) { // the lock answers OK to every batch from index from on
		for _, bt := range pub.batches[from:] {
			for _, it := range bt.Items {
				upseq++
				res := &slp.AppMsg{Cmd: slp.RspResult, MsgID: it.MsgID, TLV: []slp.TLV{slp.U8(slp.TLVResult, slp.ResultOK)}}
				b, _ := json.Marshal(map[string]any{"lock_eui": lockEUI, "app_payload": slp.SealUp(kApp, lock, upseq, res)})
				c.HandleUplink(bt.Gateway, "up/result", b)
			}
		}
	}
	// factory reset (binding included): back to "assigned", ready to bind again
	n := len(pub.batches)
	if st := post("/api/locks/"+lockEUI+"/factory-reset", `{"scope":"all"}`); st != 202 {
		t.Fatal(st)
	}
	answer(n)
	if d, _, _ = fl.Device(lock); d.State != fleet.StateAssigned || d.Primary != g2 {
		t.Fatalf("after reset: %s %s", d.State, d.Primary)
	}
	// bind by hand to g1 alone: the fleet's binding goes out over the link
	n = len(pub.batches)
	if st := post("/api/locks/"+lockEUI+"/bind", `{"primary":"`+g1+`"}`); st != 202 {
		t.Fatal(st)
	}
	if len(pub.batches) != n+1 || len(pub.batches[n].Items) != 1 {
		t.Fatalf("bind batch: %d", len(pub.batches)-n)
	}
	answer(n)
	if d, _, _ = fl.Device(lock); d.State != fleet.StateBound || d.Primary != g1 || d.Backup != "" {
		t.Fatalf("after bind: %+v", d)
	}
	if st := post("/api/locks/"+lockEUI+"/bind", `{"primary":"gw-nope"}`); st != 400 {
		t.Fatal(st)
	}
	// a maintenance package for a fleet lock is sealed with its own K_app
	r, err := http.Post(srv.URL+"/api/locks/"+lockEUI+"/maint-package", "application/json", strings.NewReader(`{"ops":["devinfo"]}`))
	if err != nil {
		t.Fatal(err)
	}
	var pkg maintPackage
	json.NewDecoder(r.Body).Decode(&pkg)
	r.Body.Close()
	raw, _ := hex.DecodeString(pkg.Messages[len(pkg.Messages)-1].Relay)
	if m, err := slp.OpenDown(kApp, lock, raw[1:]); err != nil || m.Cmd != slp.CmdDevInfo {
		t.Fatalf("maint message: %v", err)
	}
}

func mustEUI(s string) uint64 {
	v, _, err := fleet.ParseEUI(s)
	if err != nil {
		panic(err)
	}
	return v
}
