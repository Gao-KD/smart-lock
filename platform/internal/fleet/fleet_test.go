package fleet

import (
	"bytes"
	"crypto/ecdh"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/ble"
)

type world struct {
	t       *testing.T
	f       *Fleet
	priv    *ecdh.PrivateKey
	path    string
	kek     []byte
	now     time.Time
	mu      sync.Mutex
	changed []string
	keys    map[string]map[string]string // eui -> secret json fields (what the factory wrote)
}

func newWorld(t *testing.T) *world {
	w := &world{t: t, now: time.Unix(1_765_000_000, 0), keys: map[string]map[string]string{}}
	var err error
	w.priv, err = ecdh.X25519().GenerateKey(rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	w.path = filepath.Join(t.TempDir(), "fleet.json")
	w.kek = make([]byte, 32)
	rand.Read(w.kek)
	w.open()
	return w
}

func (w *world) open() {
	var err error
	w.f, err = Open(Config{Path: w.path, KEK: w.kek, Tenant: "school-a", Now: func() time.Time { return w.now },
		OnGWChanged: func(ids []string) { w.mu.Lock(); w.changed = append(w.changed, ids...); w.mu.Unlock() }})
	if err != nil {
		w.t.Fatal(err)
	}
}

func rnd16() string {
	b := make([]byte, 16)
	rand.Read(b)
	return hex.EncodeToString(b)
}

// row builds one import CSV row as the factory tool does.
func (w *world) row(kind Kind, eui string, tenant string, addr string) string {
	var js string
	if kind == KindLock {
		w.keys[eui] = map[string]string{"k_link": rnd16(), "k_app": rnd16()}
		js = fmt.Sprintf(`{"k_link":"%s","k_app":"%s"}`, w.keys[eui]["k_link"], w.keys[eui]["k_app"])
	} else {
		w.keys[eui] = map[string]string{"k_wrap": rnd16()}
		js = fmt.Sprintf(`{"k_wrap":"%s","mqtt_pass":"p"}`, w.keys[eui]["k_wrap"])
	}
	sec, err := SealSecret(w.priv.PublicKey(), kind, eui, []byte(js))
	if err != nil {
		w.t.Fatal(err)
	}
	id := ""
	at := ""
	if kind == KindGateway {
		id = "gw-" + eui
		at = "random"
	}
	return fmt.Sprintf("%s,%s,SL-1,A,1.0,%s,%s,%s,%s,b1,2026-12-14T00:00:00Z,%s\n", kind, eui, id, tenant, addr, at, sec)
}

const header = "kind,eui,model,hw,fw,id,tenant,ble_addr,addr_type,batch,created_at,secret\n"

func gwEUI(i int) string   { return fmt.Sprintf("f1c2c3c4c5c6c7%02x", i) }
func lockEUI(i int) string { return fmt.Sprintf("a1a2a3a4a5a6a7%02x", i) }
func eu(s string) uint64   { v, _, _ := ParseEUI(s); return v }

func (w *world) importN(gws, locks int) {
	var b strings.Builder
	b.WriteString(header)
	for i := 1; i <= gws; i++ {
		b.WriteString(w.row(KindGateway, gwEUI(i), "school-a", fmt.Sprintf("c0ffee0000%02x", i)))
	}
	for i := 1; i <= locks; i++ {
		b.WriteString(w.row(KindLock, lockEUI(i), "", ""))
	}
	rep, err := w.f.Import(strings.NewReader(b.String()), w.priv)
	if err != nil || rep.Added != gws+locks || len(rep.Errors) != 0 {
		w.t.Fatalf("import: %+v %v", rep, err)
	}
}

// A new platform has no devices; the stock page needs "[]", not "null".
func TestListEmptyIsArray(t *testing.T) {
	b, err := json.Marshal(newWorld(t).f.List("", ""))
	if err != nil || string(b) != "[]" {
		t.Fatalf("%s %v", b, err)
	}
}

func TestImportChecks(t *testing.T) {
	w := newWorld(t)
	w.importN(1, 2)
	var b bytes.Buffer
	b.WriteString(header)
	b.WriteString(w.row(KindGateway, gwEUI(9), "school-b", "c0ffee000009")) // other school
	other, _ := ecdh.X25519().GenerateKey(rand.Reader)
	sec, _ := SealSecret(other.PublicKey(), KindLock, lockEUI(9), []byte(`{"k_link":"00","k_app":"00"}`))
	b.WriteString("lock," + lockEUI(9) + ",,,,,,,,,," + sec + "\n") // another platform's key
	good := w.row(KindLock, lockEUI(8), "", "")
	b.WriteString(strings.Replace(good, lockEUI(8), lockEUI(7), 1)) // secret bound to another EUI
	b.WriteString(good)
	rep, err := w.f.Import(&b, w.priv)
	if err != nil || rep.Added != 1 || len(rep.Errors) != 3 {
		t.Fatalf("%+v %v", rep, err)
	}
	// same file again: skipped; same EUI with other keys: refused
	b.Reset()
	b.WriteString(header + good)
	if rep, _ := w.f.Import(&b, w.priv); rep.Skipped != 1 {
		t.Fatalf("%+v", rep)
	}
	b.Reset()
	b.WriteString(header + w.row(KindLock, lockEUI(8), "", ""))
	if rep, _ := w.f.Import(&b, w.priv); len(rep.Errors) != 1 {
		t.Fatalf("%+v", rep)
	}
	// keys survive a restart; a wrong KEK is noticed at once
	w.open()
	if k, ok := w.f.AppKey(eu(lockEUI(1))); !ok || hex.EncodeToString(k) != w.keys[lockEUI(1)]["k_app"] {
		t.Fatal("K_app lost")
	}
	w.kek[0] ^= 1
	if _, err := Open(Config{Path: w.path, KEK: w.kek}); err == nil {
		t.Fatal("wrong KEK accepted")
	}
}

func TestInstallAssignBind(t *testing.T) {
	w := newWorld(t)
	w.importN(3, 3)
	g1, g2, g3 := "gw-"+gwEUI(1), "gw-"+gwEUI(2), "gw-"+gwEUI(3)
	// lock scanned before any gateway: waits
	d, err := w.f.InstallLock(eu(lockEUI(1)), "3", 2, "201", false)
	if err != nil || d.State != StateInstalled || d.Primary != "" {
		t.Fatalf("%+v %v", d, err)
	}
	for i, fl := range []int{1, 2, 3} {
		if _, err := w.f.InstallGateway(eu(gwEUI(i+1)), "3", fl, 1, ""); err != nil {
			t.Fatal(err)
		}
	}
	// without RSSI: same floor first, then the nearest
	d, _, _ = w.f.Device(eu(lockEUI(1)))
	if d.State != StateAssigned || d.Primary != g2 || (d.Backup != g1 && d.Backup != g3) {
		t.Fatalf("estimate: %+v", d)
	}
	// RSSI from the gateways moves it (not pinned, not bound)
	w.f.ObserveRSSI(eu(lockEUI(1)), g3, -58)
	w.f.ObserveRSSI(eu(lockEUI(1)), g2, -71)
	w.f.ObserveRSSI(eu(lockEUI(1)), g1, -93) // too weak
	d, _, _ = w.f.Device(eu(lockEUI(1)))
	if d.Primary != g3 || d.Backup != g2 {
		t.Fatalf("rssi: %+v", d)
	}
	// the room is taken
	if _, err := w.f.InstallLock(eu(lockEUI(2)), "3", 2, "201", false); err == nil {
		t.Fatal("two locks in one room")
	}
	// gateway lists: g3 primary, g2 backup, K_link wrapped for each
	cfg, ok, err := w.f.GatewayConfig(g3)
	if !ok || err != nil || len(cfg.Locks) != 1 || cfg.Locks[0].Role != "primary" {
		t.Fatalf("%+v %v", cfg, err)
	}
	kw, _ := hex.DecodeString(w.keys[gwEUI(3)]["k_wrap"])
	kl, err := ble.UnwrapKey(kw, eu(gwEUI(3)), eu(lockEUI(1)), cfg.Locks[0].LinkKey)
	if err != nil || hex.EncodeToString(kl) != w.keys[lockEUI(1)]["k_link"] {
		t.Fatal("K_link does not unwrap on its gateway")
	}
	if _, err := ble.UnwrapKey(kw, eu(gwEUI(3)), eu(gwEUI(3)), cfg.GroupKey); err != nil {
		t.Fatal("group key")
	}
	cfg2, _, _ := w.f.GatewayConfig(g2)
	if len(cfg2.Locks) != 1 || cfg2.Locks[0].Role != "backup" || cfg2.Version != cfg.Version {
		t.Fatalf("%+v", cfg2)
	}
	if c1, _, _ := w.f.GatewayConfig(g1); len(c1.Locks) != 0 {
		t.Fatal("g1 lists the lock")
	}

	// the lock (install mode) comes up on its backup: binding + g2's group keys first
	reqs, err := w.f.BindingRequests(eu(lockEUI(1)), g2)
	if err != nil || len(reqs) != 2 {
		t.Fatalf("%v %v", reqs, err)
	}
	r0 := reqs[0].TLV
	if len(r0) != 17+17+42 || r0[0] != ble.TLVCfgBLEGateway || r0[17] != ble.TLVCfgBLEGateway || r0[34] != ble.TLVCfgBLEGroup {
		t.Fatalf("% x", r0)
	}
	if r0[16] != ble.RolePrimary || r0[33] != ble.RoleBackup || !bytes.Equal(r0[10:16], []byte{3, 0, 0, 0xee, 0xff, 0xc0}) {
		t.Fatalf("binding entry % x", r0[:17])
	}
	if !bytes.Equal(r0[36:44], []byte{2, 0xc7, 0xc6, 0xc5, 0xc4, 0xc3, 0xc2, 0xf1}) {
		t.Fatalf("group keys of the current gateway first: % x", r0[36:44])
	}
	w.f.BindingSent(eu(lockEUI(1)), []uint32{11, 12})
	if again, _ := w.f.BindingRequests(eu(lockEUI(1)), g2); len(again) != 0 {
		t.Fatal("binding sent twice")
	}
	w.f.OnResult(eu(lockEUI(1)), 11, true)
	w.f.OnResult(eu(lockEUI(1)), 12, true)
	d, _, _ = w.f.Device(eu(lockEUI(1)))
	if d.State != StateBound {
		t.Fatalf("%+v", d)
	}
	// bound: RSSI no longer moves it
	w.f.ObserveRSSI(eu(lockEUI(1)), g1, -40)
	if d, _, _ = w.f.Device(eu(lockEUI(1))); d.Primary != g3 {
		t.Fatal("bound lock moved by RSSI")
	}
	// by hand: g1 primary; old gateways keep it until the lock confirms
	if _, err := w.f.Assign(eu(lockEUI(1)), g1, g2, false); err != nil {
		t.Fatal(err)
	}
	if c, _, _ := w.f.GatewayConfig(g3); len(c.Locks) != 1 {
		t.Fatal("old primary dropped the lock before the new binding arrived")
	}
	if r, _ := w.f.LockRoute(eu(lockEUI(1))); r != g3 {
		t.Fatalf("route %s", r)
	}
	reqs, _ = w.f.BindingRequests(eu(lockEUI(1)), g3)
	if len(reqs) != 2 || reqs[0].TLV[0] != ble.TLVCfgBLEGateway {
		t.Fatal("rebind")
	}
	w.f.BindingSent(eu(lockEUI(1)), []uint32{21, 22})
	w.f.OnResult(eu(lockEUI(1)), 21, true)
	w.f.OnResult(eu(lockEUI(1)), 22, true)
	if c, _, _ := w.f.GatewayConfig(g3); len(c.Locks) != 0 {
		t.Fatal("old primary still lists the lock")
	}
	// persisted
	w.open()
	if d, _, _ = w.f.Device(eu(lockEUI(1))); d.State != StateBound || d.Primary != g1 || !d.Pinned {
		t.Fatalf("%+v", d)
	}
}

func TestCapacity(t *testing.T) {
	w := newWorld(t)
	w.importN(2, 5)
	w.f.cfg.MaxPrimary = 2
	w.f.cfg.MaxList = 3
	w.f.InstallGateway(eu(gwEUI(1)), "1", 1, 1, "")
	w.f.InstallGateway(eu(gwEUI(2)), "1", 1, 2, "")
	prim := map[string]int{}
	for i := 1; i <= 5; i++ {
		d, err := w.f.InstallLock(eu(lockEUI(i)), "1", 1, fmt.Sprint(100+i), false)
		if err != nil {
			t.Fatal(err)
		}
		prim[d.Primary]++
	}
	c1, _, _ := w.f.GatewayConfig("gw-" + gwEUI(1))
	c2, _, _ := w.f.GatewayConfig("gw-" + gwEUI(2))
	if len(c1.Locks) > 3 || len(c2.Locks) > 3 || prim["gw-"+gwEUI(1)] > 2 || prim["gw-"+gwEUI(2)] > 2 {
		t.Fatalf("%v %d %d", prim, len(c1.Locks), len(c2.Locks))
	}
	if prim[""] == 0 {
		t.Fatal("over capacity locks should wait")
	}
}

func TestParseEUI(t *testing.T) {
	if v, k, err := ParseEUI("SL1:L:a1a2a3a4a5a6a701"); err != nil || k != KindLock || v != 0xa1a2a3a4a5a6a701 {
		t.Fatal(v, k, err)
	}
	if _, _, err := ParseEUI("SL1:X:a1a2a3a4a5a6a701"); err == nil {
		t.Fatal("bad kind accepted")
	}
}

// testdata/factory.csv was written by tools/provision/slprov.py (Python)
// against its fake devices with testdata/import.pub: the Go side opens it.
// import.key is a test-only key.
func TestImportFromPythonTool(t *testing.T) {
	priv, err := LoadImportKey("testdata/import.key")
	if err != nil {
		t.Fatal(err)
	}
	b, err := os.ReadFile("testdata/factory.csv")
	if err != nil {
		t.Fatal(err)
	}
	var want map[string]string
	kb, _ := os.ReadFile("testdata/expected_keys.json")
	if err := json.Unmarshal(kb, &want); err != nil {
		t.Fatal(err)
	}
	kek := make([]byte, 32)
	f, _ := Open(Config{KEK: kek, Tenant: "school-a"})
	rep, err := f.Import(bytes.NewReader(b), priv)
	if err != nil || rep.Added != 2 || len(rep.Errors) != 0 {
		t.Fatalf("%+v %v", rep, err)
	}
	if k, ok := f.AppKey(0xf00dcafe00000101); !ok || hex.EncodeToString(k) != want["lock_k_app"] {
		t.Fatal("lock K_app")
	}
	g, ok := f.Gateway("gw-f00dcafe00000001")
	if !ok || g.BLEAddr != "d1d2d3d4d5d6" || g.AddrType != "random" {
		t.Fatalf("%+v", g)
	}
	s, _ := f.open(f.devs[0xf00dcafe00000001])
	if hex.EncodeToString(s.KWrap) != want["gateway_k_wrap"] || s.MQTTPass == "" {
		t.Fatal("gateway secrets")
	}
}

func TestServiceReplacement(t *testing.T) {
	w := newWorld(t)
	w.importN(1, 2)
	a, b := eu(lockEUI(1)), eu(lockEUI(2))
	d, err := w.f.InstallPhone(a, "A", 1, "101")
	if err != nil {
		t.Fatal(err)
	}
	old, err := w.f.FinishService(d, "activate", 0)
	if err != nil {
		t.Fatal(err)
	}
	if _, err = w.f.FinishService(old, "replace", eu(gwEUI(1))); err == nil {
		t.Fatal("gateway used as spare")
	}
	next, err := w.f.FinishService(old, "replace", b)
	if err != nil || next.Room != "101" || !next.PhoneOnly || next.State != StateInstalled {
		t.Fatal(next, err)
	}
	id, err := w.f.NextID()
	if err != nil {
		t.Fatal(err)
	}
	w.open()
	id2, err := w.f.NextID()
	if err != nil || id2 <= id {
		t.Fatal(id, id2, err)
	}
	if _, err = w.f.FinishService(old, "replace", b); err == nil {
		t.Fatal("stale receipt accepted")
	}
	if _, err = w.f.FinishService(next, "activate", 0); err != nil {
		t.Fatal(err)
	}
	if d, _, _ := w.f.Device(a); d.Room != "" || d.State != StateRegistered {
		t.Fatal(d)
	}
}

func TestServiceReplacementGateway(t *testing.T) {
	w := newWorld(t)
	w.importN(1, 2)
	a, b := eu(lockEUI(1)), eu(lockEUI(2))
	g, err := w.f.InstallGateway(eu(gwEUI(1)), "A", 1, 1, "")
	if err != nil {
		t.Fatal(err)
	}
	d, err := w.f.InstallLock(a, "A", 1, "101", false)
	if err != nil {
		t.Fatal(err)
	}
	old, err := w.f.FinishService(d, "activate", 0)
	if err != nil {
		t.Fatal(err)
	}
	next, err := w.f.FinishService(old, "replace", b)
	if err != nil {
		t.Fatal(err)
	}
	w.open()
	cfg, _, err := w.f.GatewayConfig(g.ID)
	if err != nil || !next.AwaitingTech || len(cfg.Locks) != 0 || w.f.Listed(b, g.ID) {
		t.Fatal("premature auto-binding", err)
	}
	if _, err = w.f.Assign(b, g.ID, "", false); err == nil {
		t.Fatal("reassigned mid-order")
	}
	if reqs, err := w.f.BindingRequests(b, g.ID); err != nil || len(reqs) != 1 {
		t.Fatal("missing mobile CONFIG", err)
	}
	if _, err = w.f.FinishService(next, "activate", 0); err != nil {
		t.Fatal(err)
	}
	cfg, _, err = w.f.GatewayConfig(g.ID)
	if err != nil || len(cfg.Locks) != 1 || !w.f.Listed(b, g.ID) || w.f.Listed(a, g.ID) {
		t.Fatal("wrong post-activation list", err)
	}
}
