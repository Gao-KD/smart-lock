package console

import (
	"encoding/hex"
	"encoding/json"
	"fmt"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/ble"
	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/platform/internal/dispatch"
	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
)

func (b *accessBench) list(path, token string) []map[string]any {
	b.t.Helper()
	r := httptest.NewRequest("GET", path, nil)
	r.Header.Set("Authorization", "Bearer "+token)
	w := httptest.NewRecorder()
	b.handler.ServeHTTP(w, r)
	var v []map[string]any
	if err := json.Unmarshal(w.Body.Bytes(), &v); w.Code != 200 || err != nil {
		b.t.Fatalf("%s: %d %s", path, w.Code, w.Body)
	}
	return v
}

func (b *accessBench) apiKey(name, role string) string {
	return b.req("POST", "/iot/v1/keys", testOps, fmt.Sprintf(`{"name":%q,"role":%q}`, name, role), 201)["token"].(string)
}

var upseq uint32 = 1000

// answer lets the lock confirm a command; it returns the opened command.
func (b *accessBench) answer(it dispatch.Item, result uint8) *slp.AppMsg {
	b.t.Helper()
	key, _ := b.c.Reg.Fleet.AppKey(it.LockEUI)
	m, err := slp.OpenDown(key, it.LockEUI, it.AppPayload)
	if err != nil {
		b.t.Fatal(err)
	}
	b.up(it.LockEUI, &slp.AppMsg{Cmd: slp.RspResult, MsgID: it.MsgID, TLV: []slp.TLV{slp.U8(slp.TLVResult, result)}})
	return m
}

func (b *accessBench) up(eui uint64, m *slp.AppMsg) {
	key, _ := b.c.Reg.Fleet.AppKey(eui)
	upseq++
	b.c.onLockUplink(eui, upMsg{AppPayload: slp.SealUp(key, eui, upseq, m)})
}

// relay plays the lock's side of a maintenance package.
func (b *accessBench) relay(token string, pkg map[string]any, phoneOnly bool) map[string]any {
	b.t.Helper()
	id := pkg["lock"].(string)
	key, _ := b.c.Reg.Fleet.AppKey(mustEUI(id))
	var up []string
	for i, v := range pkg["messages"].([]any) {
		m := &slp.AppMsg{Cmd: slp.RspResult, MsgID: uint32(v.(map[string]any)["msg_id"].(float64)), TLV: []slp.TLV{slp.U8(slp.TLVResult, 0)}}
		if i == 1 && phoneOnly {
			m.TLV = append(m.TLV, slp.U8(slp.TLVBindState, slp.BindPhoneOnly))
		}
		up = append(up, hex.EncodeToString(append([]byte{ble.PhRelayUp}, slp.SealUp(key, mustEUI(id), uint32(i+1), m)...)))
	}
	body, _ := json.Marshal(map[string]any{"lock": id, "relay_up": up})
	return b.req("POST", receiptPath, token, string(body), 200)
}

func TestIoTBulkAccess(t *testing.T) {
	b := newAccessBench(t, false)
	const items = `{"items":[
		{"building":"A","room":"201","action":"grant","user_id":45,"kind":"card","uid":"aabbccdd","valid_to":"2035-01-01T00:00:00Z"},
		{"lock":"` + lockID + `","action":"grant","user_id":46,"kind":"password","pin":"135790","valid_to":"2035-01-01T00:00:00Z"}]}`
	bad := strings.Replace(items, `"201"`, `"999"`, 1)
	r := httptest.NewRequest("POST", "/iot/v1/access", strings.NewReader(bad))
	r.Header.Set("Authorization", "Bearer "+testPartner)
	r.Header.Set("Idempotency-Key", "x")
	w := httptest.NewRecorder()
	b.handler.ServeHTTP(w, r)
	if w.Code != 400 || !strings.Contains(w.Body.String(), `"index":0`) {
		t.Fatal(w.Code, w.Body)
	}
	// Before the lock is bound the list is accepted and waits.
	job := b.req("POST", "/iot/v1/access", testPartner, items, 202)["job_id"]
	if n := len(b.sent()); n != 0 {
		t.Fatal("sent to an unbound lock", n)
	}
	b.activate(false)
	sent := b.sent()
	if len(sent) != 2 {
		t.Fatal(len(sent))
	}
	if m := b.answer(sent[0], slp.ResultOK); m.Cmd != slp.CmdCredAdd {
		t.Fatal(m.Cmd)
	}
	m := b.answer(sent[1], slp.ResultFull)
	if v, _ := m.Find(slp.TLVCredID); string(v) != "135790" {
		t.Fatal(v)
	}
	b.sent()
	j := b.req("GET", fmt.Sprintf("/iot/v1/jobs/%v", job), testPartner, "", 200)
	left := j["items"].([]any)
	if j["done"] != true || j["ok"] != false || len(left) != 1 || left[0].(map[string]any)["lock_result"] != "FULL" {
		t.Fatal(j)
	}
	if strings.Contains(jsonText(j), "135790") {
		t.Fatal("password leaked")
	}
	if g := b.list(root+"/access", testPartner); len(g) != 2 || g[0]["confirmed"] != true || g[1]["confirmed"] != false {
		t.Fatal(g)
	}
	// the feed tells an integrator both outcomes
	n := 0
	for _, e := range b.req("GET", "/iot/v1/events?type=access_change", testPartner, "", 200)["events"].([]any) {
		n++
		if e.(map[string]any)["room"] != "201" {
			t.Fatal(e)
		}
	}
	if n != 2 {
		t.Fatal(n)
	}
}

func TestIoTRecordsSurviveRestart(t *testing.T) {
	b := newAccessBench(t, false)
	b.activate(false)
	eui := mustEUI(lockID)
	rec := func(seq uint32) *slp.AppMsg {
		return &slp.AppMsg{Cmd: slp.EvtAccess, MsgID: seq, TLV: []slp.TLV{slp.U8(slp.TLVResult, 0), slp.U8(slp.TLVCredType, slp.CredCardUID),
			slp.U32(slp.TLVUserID, 45), slp.U32(slp.TLVUnixTime, 1900000000+seq), slp.U32(slp.TLVLogSeq, seq)}}
	}
	b.up(eui, rec(1))
	b.up(eui, rec(2))
	page := func() []any {
		return b.req("GET", "/iot/v1/events?type=access", testPartner, "", 200)["events"].([]any)
	}
	if e := page(); len(e) != 2 || e[0].(map[string]any)["user_id"] != float64(45) || e[0].(map[string]any)["kind"] != "card" {
		t.Fatal(e)
	}
	c := New("s", b.c.Reg.Layout, dispatch.New(dispatch.Config{NextID: b.c.Reg.Fleet.NextID}, b.c.Reg, Sealer{Fleet: b.c.Reg.Fleet, FleetOnly: true}, b.pub), time.Minute)
	c.Reg, c.Store = b.c.Reg, b.c.Store
	c.LoadFleet()
	h, err := c.IoTHandler(testPartner, testOps, WeChatConfig{})
	if err != nil {
		t.Fatal(err)
	}
	b.c, b.handler = c, h
	b.up(eui, &slp.AppMsg{Cmd: slp.EvtHeartbeat, MsgID: 1, TLV: []slp.TLV{slp.U32(slp.TLVLogSeq, 3)}})
	if l, _ := c.Lock(eui); l.Missing != 1 {
		t.Fatalf("asks for %d records, only #3 is unknown", l.Missing)
	}
	b.up(eui, rec(2)) // sent once more
	b.up(eui, rec(3))
	if e := page(); len(e) != 3 {
		t.Fatal(len(e))
	}
}

func TestIoTKeysAndAudit(t *testing.T) {
	b := newAccessBench(t, false)
	b.activate(false)
	inst, tech, dorm := b.apiKey("fitter", "installer"), b.apiKey("repair", "technician"), b.apiKey("dorm", "partner")
	b.req("POST", "/iot/v1/keys", dorm, `{"name":"x","role":"operator"}`, 401)
	b.req("POST", "/iot/v1/keys", testOps, `{"name":"x","role":"root"}`, 400)
	b.req("GET", root, dorm, "", 200)
	b.req("GET", root, inst, "", 401)
	b.req("POST", root+"/unlock", inst, `{}`, 401)
	b.req("GET", "/api/fleet/devices/"+lockID, inst, "", 200)
	b.req("POST", root+"/work-orders", inst, `{"user_id":1,"action":"unbind"}`, 403)
	b.req("POST", root+"/work-orders", tech, `{"user_id":1,"action":"unbind"}`, 201)
	b.req("POST", root+"/work-orders", dorm, `{"user_id":1,"action":"inspect"}`, 401)
	id := b.req("POST", root+"/unlock", dorm, `{"user_id":7}`, 202)["msg_id"].(float64)
	it := b.pub.batches[len(b.pub.batches)-1].Items[0]
	if m := b.answer(it, slp.ResultOK); m.Cmd != slp.CmdUnlock || float64(m.MsgID) != id {
		t.Fatal(m)
	}
	if v := b.req("GET", fmt.Sprintf("/iot/v1/commands/%.0f", id), dorm, "", 200); v["result"] != "OK" {
		t.Fatal(v)
	}
	log := b.list("/iot/v1/audit", testOps)
	if log[0]["actor"] != "dorm" || log[0]["status"] != float64(202) || !strings.Contains(log[0]["note"].(string), "user 7") {
		t.Fatal(log[0])
	}
	for _, k := range b.list("/iot/v1/keys", testOps) {
		if k["name"] == "dorm" {
			b.req("DELETE", "/iot/v1/keys/"+k["id"].(string), testOps, "", 204)
		}
	}
	b.req("GET", root, dorm, "", 401)
}

func TestIoTBuilding(t *testing.T) {
	b := newAccessBench(t, false)
	b.req("POST", "/iot/v1/buildings/A/emergency-open", testPartner, "", 409)
	b.activate(false)
	b.req("POST", "/iot/v1/buildings/B/emergency-open", testPartner, "", 404)
	b.req("POST", "/iot/v1/buildings/A/explode", testPartner, "", 404)
	op := fmt.Sprintf("/iot/v1/operations/%.0f", b.req("POST", "/iot/v1/buildings/A/emergency-open", testPartner, "", 202)["operation_id"])
	if v := b.req("GET", op, testPartner, "", 200); len(v["unconfirmed"].([]any)) != 1 || v["confirmed"] != float64(0) {
		t.Fatal(v)
	}
	it := b.pub.batches[len(b.pub.batches)-1].Items[0]
	if m := b.answer(it, slp.ResultOK); m.Cmd != slp.CmdEmergency || it.Priority != dispatch.P0Emergency {
		t.Fatal(m.Cmd)
	}
	if v := b.req("GET", op, testPartner, "", 200); len(v["unconfirmed"].([]any)) != 0 || v["confirmed"] != float64(1) {
		t.Fatal(v)
	}
}

func (b *accessBench) staffProof(token, id string, mode byte) string {
	c := b.req("POST", "/mobile/v1/staff/field", token, `{"lock":"`+id+`"}`, 200)
	raw, _ := hex.DecodeString(c["probe"].(string))
	key, _ := b.c.Reg.Fleet.AppKey(mustEUI(id))
	return fmt.Sprintf("0c%02x%x", mode, slp.AppMAC(key, mustEUI(id), append([]byte{'B', 'F', 'P', mode}, raw[1:]...)))
}

// The button, not a label, says which lock goes into the room.
func TestStaffInstall(t *testing.T) {
	b := newAccessBench(t, false)
	inst := b.apiKey("fitter", "installer")
	body := func(id, proof, room string, phone bool) string {
		return fmt.Sprintf(`{"lock":"%s","proof":"%s","building":"A","floor":3,"room":"%s","phone_only":%t}`, id, proof, room, phone)
	}
	const path = "/mobile/v1/staff/install"
	b.req("POST", path, testPartner, body(spareID, "", "301", false), 401)
	b.req("POST", path, inst, body(spareID, "", "301", false), 409)
	b.req("POST", path, inst, body(spareID, b.staffProof(inst, spareID, 1), "301", false), 409) // bound elsewhere
	b.req("POST", path, inst, body(spareID, b.staffProof(inst, lockID, 0), "301", false), 409)  // another door answered
	proof := b.staffProof(inst, spareID, 0)
	b.req("POST", path, inst, body(spareID, proof, "201", false), 409) // room taken
	b.req("POST", path, inst, body(spareID, proof, "301", false), 409) // a proof counts once
	v := b.req("POST", path, inst, body(spareID, b.staffProof(inst, spareID, 0), "301", true), 200)
	next := v["next"].(map[string]any)
	token := next["session"].(string)
	pkg := b.req("POST", packagePath, token, `{"lock":"`+spareID+`"}`, 200) // proved a moment ago
	if v := b.relay(token, pkg, true); v["completed"] != true {
		t.Fatal(v)
	}
	if d, _, _ := b.c.Reg.Fleet.Device(mustEUI(spareID)); d.State != fleet.StateBound || d.Room != "301" || !d.PhoneOnly {
		t.Fatalf("%+v", d)
	}
}

// The board is dead: it cannot confirm anything, and the residents must get
// their cards back without the dormitory system doing anything.
func TestReplaceDeadBoard(t *testing.T) {
	b := newAccessBench(t, false)
	b.activate(false)
	card := `{"action":"grant","kind":"card","user_id":45,"uid":"aabbccdd","valid_to":"2035-01-01T00:00:00Z"}`
	b.req("POST", root+"/credentials", testPartner, card, 202)
	for _, it := range b.sent() {
		b.answer(it, slp.ResultOK)
	}
	b.sent()
	tech := b.apiKey("repair", "technician")
	order := "/mobile/v1/staff/locks/" + lockID + "/work-orders"
	b.req("POST", order, b.apiKey("fitter", "installer"), `{"action":"replace"}`, 403)
	b.req("POST", order, tech, `{"action":"replace","old_dead":true}`, 400) // why?
	s := b.req("POST", order, tech, `{"action":"replace","old_dead":true,"reason":"water damage","keep_panel":true}`, 201)
	token := s["session"].(string)
	proof := b.proof(token, spareID, 0)
	res := b.req("POST", "/mobile/v1/prepare", token, proof, 200)
	if n := res["next"].(map[string]any); n["action"] != "activate" || n["lock"] != spareID {
		t.Fatal(res)
	}
	b.req("POST", "/mobile/v1/prepare", token, proof, 200) // answer lost, asked again
	b.req("GET", root, testPartner, "", 404)
	old, _, _ := b.c.Reg.Fleet.Device(mustEUI(lockID))
	if old.State != fleet.StateRetired || old.RetireReason != "water damage" || old.ReplacedBy != spareID {
		t.Fatalf("%+v", old)
	}
	if v := b.req("GET", "/api/fleet/devices/"+lockID, tech, "", 200); v["replaced_by"].(map[string]any)["eui"] != spareID {
		t.Fatal(v)
	}
	b.req("POST", "/api/fleet/install", testOps, `{"code":"`+lockID+`","building":"A","floor":1,"room":"109"}`, 409)
	if len(b.sent()) != 0 {
		t.Fatal("sent before the new board is bound")
	}
	if v := b.relay(token, b.req("POST", packagePath, token, `{"lock":"`+spareID+`"}`, 200), false); v["completed"] != true {
		t.Fatal(v)
	}
	items := b.sent()
	if len(items) != 1 || items[0].LockEUI != mustEUI(spareID) {
		t.Fatal("cards not sent to the new board", items)
	}
	if m := b.answer(items[0], slp.ResultOK); m.Cmd != slp.CmdCredAdd {
		t.Fatal(m.Cmd)
	}
	// Repaired on the bench: wiped by phone, then it is stock again.
	b.req("POST", order, tech, `{"action":"inspect"}`, 409)
	s = b.req("POST", order, tech, `{"action":"unbind"}`, 201)
	token = s["session"].(string)
	b.relay(token, b.req("POST", packagePath, token, b.proof(token, lockID, 1), 200), false)
	if old, _, _ = b.c.Reg.Fleet.Device(mustEUI(lockID)); old.State != fleet.StateRegistered {
		t.Fatal(old.State)
	}
	if v := b.req("GET", "/iot/v1/locks/"+spareID, testPartner, "", 200); v["room"] != "201" {
		t.Fatal(v)
	}
}

// Killed between the registry and the queue: the next start finishes it.
func TestReconcileAfterCrash(t *testing.T) {
	b := newAccessBench(t, false)
	b.activate(false)
	b.req("POST", root+"/credentials", testPartner, `{"action":"grant","kind":"card","user_id":45,"uid":"aabbccdd","valid_to":"2035-01-01T00:00:00Z"}`, 202)
	fl := b.c.Reg.Fleet
	d, _, _ := fl.Device(mustEUI(lockID))
	if _, err := fl.ReplaceDead(d, mustEUI(spareID), "test"); err != nil {
		t.Fatal(err)
	}
	b.c.iot.reconcile()
	if g := b.list("/iot/v1/locks/"+spareID+"/access", testPartner); len(g) != 1 {
		t.Fatal(g)
	}
}

func TestPanelReplaced(t *testing.T) {
	b := newAccessBench(t, false)
	b.activate(false)
	b.req("POST", "/iot/v1/access", testPartner, `{"items":[
		{"lock":"`+lockID+`","action":"grant","user_id":45,"kind":"fingerprint","index":5,"valid_to":"2035-01-01T00:00:00Z"},
		{"lock":"`+lockID+`","action":"grant","user_id":46,"kind":"card","uid":"aabbccdd","valid_to":"2035-01-01T00:00:00Z"}]}`, 202)
	for _, it := range b.sent() {
		b.answer(it, slp.ResultOK)
	}
	b.sent()
	if v := b.req("POST", root+"/panel-replaced", testOps, "", 202); v["total"] != float64(1) {
		t.Fatal(v)
	}
	items := b.sent()
	if len(items) != 1 {
		t.Fatal(items)
	}
	if m := b.answer(items[0], slp.ResultOK); m.Cmd != slp.CmdCredDel {
		t.Fatal(m.Cmd)
	}
	if g := b.list(root+"/access", testPartner); len(g) != 1 || g[0]["kind"] != "card" {
		t.Fatal(g)
	}
}
