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
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/ble"
	"github.com/Gao-KD/smart-lock/common/slpgo/simnet"
	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/platform/internal/dispatch"
	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
	"github.com/Gao-KD/smart-lock/platform/internal/store"
)

const (
	testPartner = "1234567890abcdefghijklmnopqrstuv"
	testOps     = "abcdefghijklmnopqrstuv1234567890"
	lockID      = "5a00000000010101"
	spareID     = "5a00000000010102"
	root        = "/iot/v1/locks/" + lockID
	keyPath     = "/mobile/v1/key"
	timePath    = "/mobile/v1/time"
	packagePath = "/mobile/v1/package"
	receiptPath = "/mobile/v1/receipts"
	lockJSON    = `{"lock":"` + lockID + `"}`
)

type accessBench struct {
	t       *testing.T
	c       *Console
	pub     *capPub
	handler http.Handler
	key     []byte
}

func newAccessBench(t *testing.T, phone bool) *accessBench {
	priv, err := ecdh.X25519().GenerateKey(rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	fl, err := fleet.Open(fleet.Config{Path: filepath.Join(t.TempDir(), "fleet.json"), Tenant: "s", KEK: make([]byte, 32)})
	if err != nil {
		t.Fatal(err)
	}
	key := []byte("app--key-0123456")
	const gw = "6a00000000000101"
	row := func(kind fleet.Kind, id, addr, secret string) string {
		sealed, e := fleet.SealSecret(priv.PublicKey(), kind, id, []byte(secret))
		if e != nil {
			t.Fatal(e)
		}
		return fmt.Sprintf("%s,%s,L,A,1,,s,%s,random,b,,%s\n", kind, id, addr, sealed)
	}
	csv := "kind,eui,model,hw,fw,id,tenant,ble_addr,addr_type,batch,created_at,secret\n" +
		row(fleet.KindLock, lockID, "", fmt.Sprintf(`{"k_link":"000102030405060708090a0b0c0d0e0f","k_app":"%x"}`, key)) +
		row(fleet.KindLock, spareID, "", `{"k_link":"101112131415161718191a1b1c1d1e1f","k_app":"101112131415161718191a1b1c1d1e1f"}`) +
		row(fleet.KindGateway, gw, "c10101010101", `{"k_wrap":"000102030405060708090a0b0c0d0e0f"}`)
	if r, e := fl.Import(strings.NewReader(csv), priv); e != nil || r.Added != 3 {
		t.Fatalf("import %+v %v", r, e)
	}
	layout := simnet.Layout{FloorsPerGW: 1}
	reg := Registry{Tenant: "s", Fleet: fl, Routes: NewRoutes(), Layout: layout}
	b := &accessBench{t: t, key: key, pub: &capPub{}}
	b.c = New("s", layout, dispatch.New(dispatch.Config{NextID: fl.NextID}, reg, Sealer{Fleet: fl, FleetOnly: true}, b.pub), time.Minute)
	b.c.Reg = reg
	b.c.Store = openStore(t, fl, filepath.Join(t.TempDir(), "iot.db"))
	b.handler, err = b.c.IoTHandler(testPartner, testOps, WeChatConfig{})
	if err != nil {
		t.Fatal(err)
	}
	b.req("POST", "/api/fleet/install", testOps, fmt.Sprintf(`{"code":"%s","room":"201","building":"A","floor":2,"phone_only":%t}`, lockID, phone), 200)
	b.req("POST", "/api/fleet/install", testOps, `{"code":"`+gw+`","building":"A","floor":2,"position":1}`, 200)
	return b
}

func openStore(t *testing.T, fl *fleet.Fleet, path string) *store.Store {
	st, err := store.Open(path, fl.DeriveKey("iot store"))
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { st.Close() })
	return st
}

// sent runs the queue once and returns what went to the gateways since.
func (b *accessBench) sent() []dispatch.Item {
	n := len(b.pub.batches)
	b.c.iot.pump(context.Background())
	var out []dispatch.Item
	for _, x := range b.pub.batches[n:] {
		out = append(out, x.Items...)
	}
	return out
}

func (b *accessBench) req(method, path, token, body string, status int) map[string]any {
	b.t.Helper()
	r := httptest.NewRequest(method, path, strings.NewReader(body))
	r.Header.Set("Authorization", "Bearer "+token)
	r.Header.Set("Idempotency-Key", "case-1")
	w := httptest.NewRecorder()
	b.handler.ServeHTTP(w, r)
	if w.Code != status {
		b.t.Fatalf("%s %s: got %d want %d: %s", method, path, w.Code, status, w.Body)
	}
	var v map[string]any
	if status < 300 && status != 204 {
		if err := json.Unmarshal(w.Body.Bytes(), &v); err != nil {
			b.t.Fatal(err)
		}
	}
	return v
}
func serve(h http.Handler, r *http.Request) *httptest.ResponseRecorder {
	w := httptest.NewRecorder()
	h.ServeHTTP(w, r)
	return w
}
func (b *accessBench) session(action string) string {
	path, token, body := root+"/work-orders", testOps, fmt.Sprintf(`{"user_id":45,"action":"%s"}`, action)
	if action == "open" {
		path, token, body = root+"/tickets", testPartner, `{"user_id":45,"valid_to":"2035-06-01T00:00:00Z"}`
	}
	ticket := b.req("POST", path, token, body, 201)["ticket"].(string)
	exchange := `{"ticket":"` + ticket + `"}`
	v := b.req("POST", "/mobile/v1/exchange", "", exchange, 200)
	b.req("POST", "/mobile/v1/exchange", "", exchange, 401)
	return v["session"].(string)
}
func (b *accessBench) activate(phone bool) {
	t := b.t
	token := b.session("activate")
	b.req("POST", keyPath, token, lockJSON, 403)
	b.req("POST", packagePath, token, lockJSON, 409)
	pkg := b.req("POST", packagePath, token, b.proof(token, lockID, 0), 200)
	b.req("POST", packagePath, token, lockJSON, 409)
	var up []string
	for i, v := range pkg["messages"].([]any) {
		raw, _ := hex.DecodeString(v.(map[string]any)["relay_down"].(string))
		msg, err := slp.OpenDown(b.key, mustEUI(lockID), raw[1:])
		if err != nil || raw[0] != ble.PhRelayDown {
			t.Fatal(err)
		}
		if i == 0 && msg.Cmd != slp.CmdTimeSync || i == 1 && (phone && msg.Cmd != slp.CmdPhoneOnly || !phone && msg.Cmd != slp.CmdConfig) {
			t.Fatal(msg.Cmd)
		}
		result := &slp.AppMsg{Cmd: slp.RspResult, MsgID: msg.MsgID, TLV: []slp.TLV{slp.U8(slp.TLVResult, slp.ResultOK)}}
		if phone && i == 1 {
			result.TLV = append(result.TLV, slp.U8(slp.TLVBindState, slp.BindPhoneOnly))
		}
		up = append(up, hex.EncodeToString(append([]byte{ble.PhRelayUp}, slp.SealUp(b.key, mustEUI(lockID), uint32(i+1), result)...)))
	}
	receipt := func(u []string) string {
		data, _ := json.Marshal(map[string]any{"lock": lockID, "relay_up": u})
		return string(data)
	}
	b.req("POST", receiptPath, token, receipt(up[:1]), 409)
	b.req("POST", receiptPath, token, receipt([]string{up[1], up[0]}), 409)
	b.req("POST", receiptPath, token, receipt([]string{up[0], up[1] + "ff"}), 409)
	b.req("POST", root+"/tickets", testPartner, `{"user_id":45,"valid_to":"2035-01-01T00:00:00Z"}`, 409)
	b.req("POST", receiptPath, token, receipt(up), 200)
	b.req("POST", receiptPath, token, receipt(up), 200) // lost HTTP response
	b.req("POST", receiptPath, token, receipt(up[:1]), 401)
	b.req("POST", packagePath, token, lockJSON, 401)
}

func TestIoTScopes(t *testing.T) {
	b := newAccessBench(t, true)
	sealer := Sealer{Fleet: b.c.Reg.Fleet, FleetOnly: true}
	if _, err := sealer.Seal(context.Background(), 1, slp.CmdStatus, 1, time.Now(), nil); err == nil {
		t.Fatal("unknown lock used a simulation key")
	}
	if _, err := sealer.SealGroup(context.Background(), "s", "gw-1-1", 0xffff, slp.CmdStatus, 2, time.Now(), nil); err == nil {
		t.Fatal("unknown gateway used a simulation key")
	}
	b.req("GET", "/api/fleet", testPartner, "", 401)
	b.req("GET", root, "", "", 401)
	b.req("POST", "/api/locks/"+lockID+"/ble-key", testPartner, "{}", 404)
	b.req("POST", root+"/work-orders", testPartner, "{}", 401)
	b.req("POST", root+"/tickets", testPartner, `{"user_id":45,"admin":true}`, 400)
	b.activate(true)
	if d := b.req("GET", root, testPartner, "", 200); d["state"] != "bound" || d["gateway"] != "" {
		t.Fatal(d)
	}
	b.req("POST", root+"/credentials", testPartner, "{}", 409)
	token := b.session("open")
	b.req("POST", packagePath, token, lockJSON, 403)
	b.req("POST", keyPath, token, `{"lock":"0000000000000001"}`, 403)
	key := b.req("POST", keyPath, token, lockJSON, 200)
	pub, _ := hex.DecodeString(key["token_pub"].(string))
	if len(pub) != 9 || pub[8] != 0 || pub[0] != 45 || key["phone_key"] != hex.EncodeToString(ble.PhoneKey(b.key, mustEUI(lockID), pub)) {
		t.Fatal("wrong phone scope")
	}
	b.req("DELETE", root+"/users/45/phone", testPartner, "", 204)
	b.req("POST", keyPath, token, lockJSON, 401)
}

func TestIoTCredentials(t *testing.T) {
	b := newAccessBench(t, false)
	b.activate(false)
	const body = `{"action":"grant","kind":"card","user_id":45,"uid":"aabbccdd","valid_to":"2035-01-01T00:00:00Z"}`
	b.req("POST", root+"/credentials", testPartner, strings.Replace(body, "2035", "2020", 1), 400)
	first := b.req("POST", root+"/credentials", testPartner, body, 202)
	if again := b.req("POST", root+"/credentials", testPartner, body, 202); again["job_id"] != first["job_id"] {
		t.Fatal("second job")
	}
	b.req("POST", root+"/credentials", testPartner, strings.Replace(body, "45", "46", 1), 409)
	items := b.sent()
	if len(items) != 1 || len(b.sent()) != 0 {
		t.Fatal("duplicate publish")
	}
	item := items[0]
	msg, err := slp.OpenDown(b.key, mustEUI(lockID), item.AppPayload)
	if err != nil || msg.Cmd != slp.CmdCredAdd || msg.MsgID != item.MsgID {
		t.Fatal("wrong message")
	}
	data := slp.SealUp(b.key, item.LockEUI, 12, &slp.AppMsg{Cmd: slp.RspResult, MsgID: item.MsgID, TLV: []slp.TLV{slp.U8(slp.TLVResult, 0)}})
	b.c.onLockUplink(item.LockEUI, upMsg{AppPayload: data})
	b.sent()
	if j := b.req("GET", fmt.Sprintf("/iot/v1/jobs/%v", first["job_id"]), testPartner, "", 200); j["ok"] != true || j["done"] != true {
		t.Fatal(j)
	}
	for kind, typ := range map[string]byte{"fingerprint": 3, "face": 4} {
		idx := uint16(513)
		c, err := (credentialRequest{User: 45, Action: "grant", Kind: kind, Index: &idx, Until: time.Now().Add(time.Hour)}).change(time.Now())
		_, raw := command(store.Op{Action: c.Action, Kind: c.Kind, User: c.User, Until: c.Until}, c.Value)
		m, _ := slp.ParseApp(append(make([]byte, slp.AppHdrLen), raw...))
		x, _ := m.U8(slp.TLVCredType)
		val, _ := m.U16(slp.TLVCredID)
		if err != nil || x != typ || val != idx {
			t.Fatal(kind)
		}
	}
}

func TestIoTActualPhone(t *testing.T) {
	if os.Getenv("SL_BLE_TEST") == "" {
		t.Skip("scripts/test-access.sh builds the C peer")
	}
	t.Run("standalone", func(t *testing.T) { testActualPhone(t, true) })
	t.Run("gateway", func(t *testing.T) { testActualPhone(t, false) })
}

func testActualPhone(t *testing.T, phone bool) {
	b := newAccessBench(t, phone)
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	cmd := exec.CommandContext(ctx, "node", "../../../tools/miniprogram/ble-open/test/phone-pipe.js")
	cmd.Stderr = os.Stderr
	in, _ := cmd.StdinPipe()
	out, _ := cmd.StdoutPipe()
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	enc, dec := json.NewEncoder(in), json.NewDecoder(out)
	// answer reads the phone's result and signs the time when it asks for it.
	answer := func(token string, v any) (signed int) {
		for {
			var raw json.RawMessage
			if err := dec.Decode(&raw); err != nil {
				t.Fatal(err)
			}
			var ask struct{ Sign string }
			if json.Unmarshal(raw, &ask); ask.Sign == "" {
				if err := json.Unmarshal(raw, v); err != nil {
					t.Fatal(err)
				}
				return signed
			}
			signed++
			enc.Encode(b.req("POST", timePath, token, `{"lock":"`+lockID+`","nonce":"`+ask.Sign+`"}`, 200))
		}
	}
	// The clock of the lock before each step: right, lost, or a day fast.
	fast := time.Now().Add(24 * time.Hour).Unix()
	clocks := []any{0, nil, 0, fast, fast}
	actions := []string{"activate", "open", "open", "open", "inspect"}
	if !phone {
		actions = append(actions, "sync")
	}
	for step, action := range append(actions, "unbind") {
		var token string
		if action == "sync" {
			const grant = `{"action":"grant","user_id":45,"kind":"card","uid":"aabbccdd","valid_to":"2035-01-01T00:00:00Z"}`
			body := `{"action":"sync","user_id":91,"grants":[` + grant + `]}`
			b.req("POST", root+"/work-orders", testPartner, body, 401)
			b.req("POST", root+"/work-orders", testOps, strings.Replace(body, grant, grant+","+grant, 1), 400)
			code := b.req("POST", root+"/work-orders", testOps, body, 201)["ticket"].(string)
			v := b.req("POST", "/mobile/v1/exchange", "", `{"ticket":"`+code+`"}`, 200)
			token = v["session"].(string)
			if v["count"] != float64(1) || v["grants"] != nil {
				t.Fatal("unexpected sync scope")
			}
		} else {
			token = b.session(action)
		}
		path, body := packagePath, lockJSON
		if action == "open" {
			path = keyPath
		} else {
			challenge := b.req("POST", "/mobile/v1/field", token, lockJSON, 200)
			if err := enc.Encode(challenge); err != nil {
				t.Fatal(err)
			}
			var proof string
			if err := dec.Decode(&proof); err != nil {
				t.Fatal(err)
			}
			body = fmt.Sprintf(`{"lock":"%s","proof":"%s"}`, lockID, proof)
		}
		pkg := b.req("POST", path, token, body, 200)
		if step < len(clocks) && clocks[step] != nil {
			pkg["clock"] = clocks[step]
		}
		if err := enc.Encode(pkg); err != nil {
			t.Fatal(err)
		}
		if action == "open" {
			var v struct {
				Verified bool
				Code     int
			}
			signed, want := answer(token, &v), 0
			if clocks[step] != nil {
				want = 1 // only when the lock's clock is wrong
			}
			if !v.Verified || v.Code != 0 || signed != want {
				t.Fatalf("open %d: %+v, time signed %d times", step, v, signed)
			}
			continue
		}
		var up []string
		answer(token, &up)
		data, _ := json.Marshal(map[string]any{"lock": lockID, "relay_up": up})
		if action == "sync" && len(b.pub.batches) != 0 {
			t.Fatal("submitted before lock receipt")
		}
		result := b.req("POST", receiptPath, token, string(data), 200)
		if action == "sync" {
			items := b.sent()
			if result["sync"] != "pending" || len(items) != 1 {
				t.Fatal(result)
			}
			item := items[0]
			msg, err := slp.OpenDown(b.key, item.LockEUI, item.AppPayload)
			if err != nil || msg.Cmd != slp.CmdCredAdd {
				t.Fatal("wrong gateway sync")
			}
			payload := slp.SealUp(b.key, item.LockEUI, 49, &slp.AppMsg{Cmd: slp.RspResult, MsgID: item.MsgID, TLV: []slp.TLV{slp.U8(slp.TLVResult, 0)}})
			b.c.onLockUplink(item.LockEUI, upMsg{AppPayload: payload})
			b.sent()
			v := b.req("POST", receiptPath, token, string(data), 200)
			if v["sync"] != "ok" || v["completed"] != true || len(b.pub.batches) != 1 {
				t.Fatal(v)
			}
		}
		if action == "inspect" && (result["battery_mv"] == nil || result["credential_count"] == nil) {
			t.Fatal(result)
		}
	}
	in.Close()
	if err := cmd.Wait(); err != nil {
		t.Fatal(err)
	}
	b.req("GET", root, testPartner, "", 404)
}

func (b *accessBench) proof(token, id string, mode byte) string {
	c := b.req("POST", "/mobile/v1/field", token, `{"lock":"`+id+`"}`, 200)
	raw, _ := hex.DecodeString(c["probe"].(string))
	if len(raw) != 17 || raw[0] != 11 {
		b.t.Fatal("wrong challenge")
	}
	key, _ := b.c.Reg.Fleet.AppKey(mustEUI(id))
	mac := slp.AppMAC(key, mustEUI(id), append([]byte{'B', 'F', 'P', mode}, raw[1:]...))
	return fmt.Sprintf(`{"lock":"%s","proof":"0c%02x%x"}`, id, mode, mac)
}

func (b *accessBench) redeem(path, auth, body string) map[string]any {
	code := b.req("POST", path, auth, body, 201)["ticket"].(string)
	return b.req("POST", "/mobile/v1/exchange", "", `{"ticket":"`+code+`"}`, 200)
}

func TestIoTFieldAndRoles(t *testing.T) {
	b := newAccessBench(t, true)
	b.activate(true)
	ticket := func(role, action string) string {
		return fmt.Sprintf(`{"user_id":45,"role":"%s","action":"%s","valid_to":"2035-07-01T00:00:00Z"}`, role, action)
	}
	for _, role := range []string{"student", "user", "teacher", "warden"} {
		data := b.redeem(root+"/tickets", testPartner, ticket(role, ""))
		token := data["session"].(string)
		if data["role"] != role {
			t.Fatal("role changed")
		}
		key := b.req("POST", keyPath, token, lockJSON, 200)
		until, err := time.Parse(time.RFC3339, key["valid_to"].(string))
		if err != nil || time.Until(until) > accessLimits[role].key || !strings.HasSuffix(key["token_pub"].(string), "00") {
			t.Fatal("bad key scope")
		}
		b.req("POST", keyPath, token, `{"lock":"`+lockID+`","role":"technician"}`, 400)
		b.req("POST", "/mobile/v1/field", token, lockJSON, 403)
		b.req("POST", "/mobile/v1/status", token, lockJSON, 403)
		b.req("POST", root+"/work-orders", testOps, ticket(role, "unbind"), 403)
		b.req("POST", root+"/tickets", testPartner, ticket(role, "replace"), 403)
	}
	for _, role := range []string{"admin", "technician", "other"} {
		b.req("POST", root+"/tickets", testPartner, ticket(role, ""), 403)
	}
	b.req("POST", root+"/tickets", testPartner, ticket("student", "status"), 403)
	status := b.redeem(root+"/tickets", testPartner, ticket("warden", "status"))["session"].(string)
	b.req("POST", "/mobile/v1/status", status, lockJSON, 200)
	const nonce = `","nonce":"0001020304050607"}`
	b.req("POST", timePath, status, `{"lock":"`+lockID+nonce, 403) // looks only, never at the door
	b.req("POST", timePath, "", `{"lock":"`+lockID+nonce, 401)
	resident := b.session("open")
	b.req("POST", timePath, resident, `{"lock":"5a00000000010103`+nonce, 403)
	b.req("POST", timePath, resident, lockJSON, 400)
	b.req("POST", timePath, resident, `{"lock":"`+lockID+nonce, 200)
	b.req("POST", keyPath, status, lockJSON, 403)
	b.req("POST", packagePath, status, lockJSON, 403)
	token := b.session("inspect")
	b.req("POST", packagePath, token, b.proof(token, lockID, 0), 409)
	proof := b.proof(token, lockID, 2)
	b.req("POST", packagePath, token, lockJSON, 409)
	b.req("POST", packagePath, token, proof, 409)
	b.req("POST", packagePath, token, b.proof(token, lockID, 2), 200)
}

func TestIoTFieldReplace(t *testing.T) {
	b := newAccessBench(t, true)
	b.activate(true)
	old := b.session("open")
	makeOrder := func() string {
		return b.redeem(root+"/work-orders", testOps, `{"user_id":91,"action":"replace","spares":["`+spareID+`"]}`)["session"].(string)
	}
	token := makeOrder()
	other := makeOrder()
	b.req("POST", packagePath, token, b.proof(token, lockID, 2), 409)
	b.req("POST", "/mobile/v1/field", token, `{"lock":"5a00000000010103"}`, 403)
	b.req("POST", "/mobile/v1/prepare", token, b.proof(token, spareID, 1), 409)
	proof := b.proof(token, spareID, 0)
	b.req("POST", "/mobile/v1/prepare", token, proof, 200)
	b.req("POST", "/mobile/v1/prepare", token, proof, 200)
	b.req("POST", "/mobile/v1/prepare", other, b.proof(other, spareID, 0), 409)
	b.req("POST", "/api/fleet/install", testOps, `{"code":"`+spareID+`","building":"A","floor":1,"room":"A1","phone_only":true}`, 409)
	for i, id := range []string{lockID, spareID} {
		mode := byte(2)
		if i == 1 {
			mode = 0
		}
		pkg := b.req("POST", packagePath, token, b.proof(token, id, mode), 200)
		key, _ := b.c.Reg.Fleet.AppKey(mustEUI(id))
		var up []string
		for j, v := range pkg["messages"].([]any) {
			msgID := uint32(v.(map[string]any)["msg_id"].(float64))
			m := &slp.AppMsg{Cmd: slp.RspResult, MsgID: msgID, TLV: []slp.TLV{slp.U8(slp.TLVResult, 0)}}
			if i == 1 && j == 1 {
				m.TLV = append(m.TLV, slp.U8(slp.TLVBindState, 2))
			}
			up = append(up, hex.EncodeToString(append([]byte{6}, slp.SealUp(key, mustEUI(id), uint32(j+1), m)...)))
		}
		body, _ := json.Marshal(map[string]any{"lock": id, "relay_up": up})
		v := b.req("POST", receiptPath, token, string(body), 200)
		if i == 0 && (v["action"] != "activate" || v["lock"] != spareID) || i == 1 && v["completed"] != true {
			t.Fatal(v)
		}
	}
	b.req("POST", keyPath, old, lockJSON, 401)
	b.req("GET", root, testPartner, "", 404)
	v := b.req("GET", "/iot/v1/locks/"+spareID, testPartner, "", 200)
	if v["state"] != "bound" || v["room"] != "201" {
		t.Fatal(v)
	}
}

// The platform restarts while binding CONFIGs are on their way: the next
// message of the (still connected) lock must start the binding again.
func TestBindingSurvivesRestart(t *testing.T) {
	b := newAccessBench(t, false)
	fl, eui := b.c.Reg.Fleet, mustEUI(lockID)
	d, _, _ := fl.Device(eui)
	b.c.sendBinding(eui, d.Primary)
	if d, _, _ = fl.Device(eui); d.State != fleet.StateBinding || len(b.pub.batches) != 1 {
		t.Fatalf("%s, %d batches", d.State, len(b.pub.batches))
	}
	b.c.resumeBinding(eui, d.Primary) // still in flight: nothing to do
	if len(b.pub.batches) != 1 {
		t.Fatal("binding sent twice")
	}
	pub := &capPub{}
	c := New("s", b.c.Reg.Layout, dispatch.New(dispatch.Config{NextID: fl.NextID}, b.c.Reg, Sealer{Fleet: fl, FleetOnly: true}, pub), time.Minute)
	c.Reg, c.fleetOnly = b.c.Reg, true
	c.LoadFleet()
	beat := slp.SealUp(b.key, eui, 9, &slp.AppMsg{Cmd: slp.EvtHeartbeat, MsgID: 9})
	msg, _ := json.Marshal(map[string]any{"lock_eui": lockID, "app_payload": beat})
	c.HandleUplink(d.Primary, "up/event", msg)
	if len(pub.batches) != 1 {
		t.Fatalf("binding not restarted: %d batches", len(pub.batches))
	}
	for _, it := range pub.batches[0].Items {
		c.onLockUplink(eui, upMsg{AppPayload: slp.SealUp(b.key, eui, 10+it.MsgID%16, &slp.AppMsg{Cmd: slp.RspResult, MsgID: it.MsgID, TLV: []slp.TLV{slp.U8(slp.TLVResult, 0)}})})
	}
	if d, _, _ = fl.Device(eui); d.State != fleet.StateBound {
		t.Fatal(d.State)
	}
}
