package console

import (
	"bytes"
	"encoding/hex"
	"fmt"
	"io"
	"net/http"
	"strings"
	"testing"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/platform/internal/dispatch"
)

const wxSecret = "wx-app-secret"

// fakeWeChat: the login code is the openid; "used" and "down" fail.
type fakeWeChat struct{ t *testing.T }

func (f fakeWeChat) RoundTrip(r *http.Request) (*http.Response, error) {
	q := r.URL.Query()
	if r.URL.Host != "api.weixin.qq.com" || r.URL.Scheme != "https" || q.Get("secret") != wxSecret {
		f.t.Fatal("wrong WeChat request")
	}
	body, status := fmt.Sprintf(`{"openid":%q,"session_key":"x"}`, q.Get("js_code")), 200
	switch q.Get("js_code") {
	case "used":
		body = `{"errcode":40163}`
	case "busy":
		body = `{"errcode":45011}`
	case "down":
		return nil, io.ErrUnexpectedEOF
	case "moved":
		status = 302
	}
	return &http.Response{StatusCode: status, Header: http.Header{"Location": {"https://evil.example"}}, Body: io.NopCloser(bytes.NewBufferString(body)), Request: r}, nil
}

func (b *accessBench) wechat() *accessBench {
	b.t.Helper()
	b.restart(WeChatConfig{AppID: "wx1", Secret: wxSecret, transport: fakeWeChat{b.t}})
	return b
}

// restart keeps the registry and the store, as a new process would.
func (b *accessBench) restart(wx WeChatConfig) {
	b.t.Helper()
	reg := b.c.Reg
	c := New("s", reg.Layout, dispatch.New(dispatch.Config{NextID: reg.Fleet.NextID}, reg, Sealer{Fleet: reg.Fleet, FleetOnly: true}, b.pub), time.Minute)
	c.Reg, c.Store = reg, b.c.Store
	c.LoadFleet()
	h, err := c.IoTHandler(testPartner, testOps, wx)
	if err != nil {
		b.t.Fatal(err)
	}
	b.c, b.handler = c, h
}

func (b *accessBench) wxLogin(code string) map[string]any {
	return b.req("POST", "/mobile/v1/login", "", `{"code":"`+code+`"}`, 200)
}

// bound logs in, lets the operator bind the code, and logs in again.
func (b *accessBench) bound(openid string, user int) string {
	b.t.Helper()
	code := b.wxLogin(openid)["binding_code"].(string)
	b.req("POST", "/iot/v1/bindings", testOps, fmt.Sprintf(`{"user_id":%d,"binding_code":"%s"}`, user, strings.ToLower(code)), 201)
	v := b.wxLogin(openid)
	if v["user_id"] != float64(user) {
		b.t.Fatal(v)
	}
	return v["account"].(string)
}

func (b *accessBench) doors(account string) []any {
	b.t.Helper()
	return b.req("POST", "/mobile/v1/grants", account, "{}", 200)["grants"].([]any)
}

func (b *accessBench) choose(account, id string, status int) map[string]any {
	b.t.Helper()
	return b.req("POST", "/mobile/v1/select", account, `{"id":"`+id+`"}`, status)
}

var idemNo int

// submit posts a list with a key of its own.
func (b *accessBench) submit(items string, status int) {
	b.t.Helper()
	idemNo++
	r, _ := http.NewRequest("POST", "/iot/v1/access", strings.NewReader(`{"items":[`+items+`]}`))
	r.Header.Set("Authorization", "Bearer "+testPartner)
	r.Header.Set("Idempotency-Key", fmt.Sprintf("t-%d", idemNo))
	if w := serve(b.handler, r); w.Code != status {
		b.t.Fatalf("access: %d %s", w.Code, w.Body)
	}
}

func phoneGrant(user int, role string) string {
	return fmt.Sprintf(`{"building":"A","room":"201","action":"grant","user_id":%d,"kind":"phone","role":%q,"valid_to":"2035-01-01T00:00:00Z"}`, user, role)
}

func TestIoTWeChatLogin(t *testing.T) {
	b := newAccessBench(t, true)
	b.req("POST", "/mobile/v1/login", "", `{"code":"alice"}`, 501) // not configured
	for _, wx := range []WeChatConfig{{AppID: "wx1"}, {Secret: "x"}, {AppID: " wx1", Secret: "x"}} {
		if _, err := b.c.IoTHandler(testPartner, testOps, wx); err == nil {
			t.Fatal("accepted", wx.AppID)
		}
	}
	b.wechat()
	for code, status := range map[string]int{"used": 401, "busy": 429, "down": 503, "moved": 503, "": 400, " x": 400} {
		b.req("POST", "/mobile/v1/login", "", `{"code":"`+code+`"}`, status)
	}
	b.req("POST", "/mobile/v1/login", "", `{"code":"alice","user_id":45}`, 400) // a phone never says who it is

	first := b.wxLogin("alice")
	if first["account"] != nil || len(first["binding_code"].(string)) != 12 {
		t.Fatal(first)
	}
	second := b.wxLogin("alice")["binding_code"].(string)
	bind := func(user int, code any, token string, status int) {
		t.Helper()
		b.req("POST", "/iot/v1/bindings", token, fmt.Sprintf(`{"user_id":%d,"binding_code":"%s"}`, user, code), status)
	}
	bind(45, first["binding_code"], testOps, 400) // replaced by the second
	bind(45, second, testPartner, 401)
	bind(0, second, testOps, 400)
	bind(45, second, testOps, 201)
	bind(46, second, testOps, 400) // used
	bind(45, b.wxLogin("mallory")["binding_code"], testOps, 409)
	account := b.wxLogin("alice")["account"].(string)
	if len(b.doors(account)) != 0 {
		t.Fatal("logging in grants nothing")
	}
	for _, path := range []string{"grants", "select", "logout"} {
		b.req("POST", "/mobile/v1/"+path, "", "{}", 401)
		b.req("POST", "/mobile/v1/"+path, testOps, "{}", 401)
	}
	list := b.req("GET", "/iot/v1/bindings", testOps, "", 200)
	if s := jsonText(list); !strings.Contains(s, `"user_id":45`) || strings.Contains(s, "alice") || list["wechat_enabled"] != true {
		t.Fatal(s)
	}
	b.wechat() // restart: the binding stays, the login does not
	b.req("POST", "/mobile/v1/grants", account, "{}", 401)
	account = b.wxLogin("alice")["account"].(string)
	b.req("DELETE", "/iot/v1/bindings/45", testOps, "", 204)
	b.req("DELETE", "/iot/v1/bindings/45", testOps, "", 404)
	b.req("POST", "/mobile/v1/grants", account, "{}", 401)
	if b.wxLogin("alice")["account"] != nil {
		t.Fatal("still bound")
	}
	account = b.bound("alice", 47)
	b.req("POST", "/mobile/v1/logout", account, "{}", 204)
	b.req("POST", "/mobile/v1/grants", account, "{}", 401)
	if _, err := b.c.IoTHandler(testPartner, testOps, WeChatConfig{AppID: "wx2", Secret: "x"}); err == nil {
		t.Fatal("bindings of another AppID")
	}
}

func TestIoTPhonePermission(t *testing.T) {
	for _, phoneOnly := range []bool{true, false} {
		t.Run(fmt.Sprintf("phone_only=%t", phoneOnly), func(t *testing.T) {
			b := newAccessBench(t, phoneOnly).wechat()
			account := b.bound("alice", 45)
			other := b.bound("bob", 46)
			b.submit(phoneGrant(45, "admin"), 400)
			b.submit(strings.Replace(phoneGrant(45, "student"), `"kind"`, `"uid":"aabbccdd","kind"`, 1), 400)
			b.submit(`{"building":"A","room":"201","action":"grant","user_id":45,"kind":"card","uid":"aabbccdd","role":"warden","valid_to":"2035-01-01T00:00:00Z"}`, 400)
			b.submit(phoneGrant(45, "student"), 202)
			if len(b.doors(account)) != 0 {
				t.Fatal("offered before the lock is in use")
			}
			b.activate(phoneOnly)
			if n := len(b.sent()); n != 0 {
				t.Fatal("a phone permission is nothing for the lock", n)
			}
			g := b.doors(account)
			if len(g) != 1 || g[0].(map[string]any)["id"] != lockID || g[0].(map[string]any)["action"] != "open" {
				t.Fatal(g)
			}
			b.choose(other, lockID, 409)
			b.choose(account, lockID+":status", 409) // students do not get it
			b.choose(account, "nonsense", 409)
			s := b.choose(account, lockID, 200)
			token := s["session"].(string)
			key := b.req("POST", keyPath, token, lockJSON, 200)
			pub, _ := hex.DecodeString(key["token_pub"].(string))
			if until, _ := time.Parse(time.RFC3339, key["valid_to"].(string)); pub[0] != 45 || pub[8] != 0 || time.Until(until) > accessLimits["student"].key {
				t.Fatal(key)
			}
			b.req("POST", packagePath, token, lockJSON, 403)
			again := b.choose(account, lockID, 200)["session"].(string)
			b.req("POST", keyPath, token, lockJSON, 401) // the later choice counts
			b.req("POST", keyPath, again, lockJSON, 200)

			// A changed role ends the session that was started with the old one.
			b.submit(phoneGrant(45, "warden"), 202)
			b.req("POST", keyPath, again, lockJSON, 401)
			if g = b.doors(account); len(g) != 2 {
				t.Fatal(g)
			}
			st := b.choose(account, lockID+":status", 200)["session"].(string)
			b.req("POST", "/mobile/v1/status", st, lockJSON, 200)
			b.req("POST", keyPath, st, lockJSON, 403)
			again = b.choose(account, lockID, 200)["session"].(string)

			b.wechat() // the permission survives a restart
			account = b.wxLogin("alice")["account"].(string)
			again = b.choose(account, lockID, 200)["session"].(string)

			// Moving out ends it at once, also for a session in use.
			b.submit(`{"building":"A","room":"201","action":"revoke_user","user_id":45}`, 202)
			b.req("POST", keyPath, again, lockJSON, 401)
			b.choose(account, lockID, 409)
			if len(b.doors(account)) != 0 {
				t.Fatal("still listed")
			}

			// The same through the single-lock interface.
			b.submit(phoneGrant(45, "user"), 202)
			again = b.choose(account, lockID, 200)["session"].(string)
			b.req("DELETE", root+"/users/45/phone", testPartner, "", 204)
			b.req("POST", keyPath, again, lockJSON, 401)
			b.choose(account, lockID, 409)
			b.submit(phoneGrant(45, "user"), 202)
			b.submit(`{"building":"A","room":"201","action":"revoke","user_id":45,"kind":"phone"}`, 202)
			if len(b.doors(account)) != 0 {
				t.Fatal("still listed")
			}
			// Tickets still work next to it.
			b.req("POST", keyPath, b.session("open"), lockJSON, 200)
		})
	}
}

// The room gets another board: residents open it without anybody granting
// again, although a phone-only lock has no gateway to refill it.
func TestIoTPhoneFollowsBoard(t *testing.T) {
	b := newAccessBench(t, true).wechat()
	b.activate(true)
	account := b.bound("alice", 45)
	b.submit(phoneGrant(45, "student"), 202)
	old := b.choose(account, lockID, 200)["session"].(string)
	s := b.req("POST", "/mobile/v1/staff/locks/"+lockID+"/work-orders", b.apiKey("repair", "technician"),
		`{"action":"replace","old_dead":true,"reason":"water","keep_panel":true}`, 201)
	token := s["session"].(string)
	b.req("POST", "/mobile/v1/prepare", token, b.proof(token, spareID, 0), 200)
	b.req("POST", keyPath, old, lockJSON, 401)
	if len(b.doors(account)) != 0 {
		t.Fatal("offered before the new board is active")
	}
	b.relay(token, b.req("POST", packagePath, token, `{"lock":"`+spareID+`"}`, 200), true)
	if g := b.doors(account); len(g) != 1 || g[0].(map[string]any)["lock"] != spareID {
		t.Fatal(g)
	}
	b.choose(account, lockID, 409)
	fresh := b.choose(account, spareID, 200)["session"].(string)
	b.req("POST", keyPath, fresh, `{"lock":"`+spareID+`"}`, 200)
}

// A work order handed to a person: a whole board replacement, with the phone
// giving up half way and coming back.
func TestIoTAssignedOrder(t *testing.T) {
	b := newAccessBench(t, true).wechat()
	b.activate(true)
	const path, body = root + "/work-orders", `{"user_id":91,"action":"replace","assign":true}`
	b.req("POST", path, testOps, body, 409) // nobody bound as 91
	tech, alice := b.bound("tech", 91), b.bound("alice", 45)
	b.req("POST", root+"/tickets", testPartner, `{"user_id":91,"valid_to":"2035-01-01T00:00:00Z","assign":true}`, 400)
	b.req("POST", path, testOps, strings.Replace(body, `true}`, `true,"valid_to":"2035-01-01T00:00:00Z"}`, 1), 400)
	id := b.req("POST", path, testOps, body, 201)["order_id"].(string)
	b.req("POST", path, testOps, body, 409) // one at a time for a board
	if len(b.doors(alice)) != 0 {
		t.Fatal("somebody else's order")
	}
	b.choose(alice, id, 409)
	if g := b.doors(tech); len(g) != 1 || g[0].(map[string]any)["any_spare"] != true {
		t.Fatal(g)
	}
	token := b.choose(tech, id, 200)["session"].(string)
	b.req("POST", "/mobile/v1/prepare", token, b.proof(token, spareID, 0), 200)
	// Closed the app, starts again: the new board is still the verified one.
	s := b.choose(tech, id, 200)
	b.req("POST", packagePath, token, lockJSON, 401)
	token = s["session"].(string)
	if s["prepared"] != spareID {
		t.Fatal(s)
	}
	pkg := b.req("POST", packagePath, token, b.proof(token, lockID, slp.BindPhoneOnly), 200)
	b.choose(tech, id, 409) // the wipe may be under way
	b.req("DELETE", "/iot/v1/orders/"+id, testOps, "", 409)
	if v := b.relay(token, pkg, false); v["completed"] != false || v["lock"] != spareID {
		t.Fatal(v)
	}
	if g := b.doors(tech); len(g) != 1 || g[0].(map[string]any)["action"] != "activate" {
		t.Fatal(g)
	}
	token = b.choose(tech, id, 200)["session"].(string)
	pkg = b.req("POST", packagePath, token, b.proof(token, spareID, 0), 200)
	if v := b.relay(token, pkg, true); v["completed"] != true {
		t.Fatal(v)
	}
	if o := b.list("/iot/v1/orders", testOps); len(o) != 1 || o[0]["state"] != "completed" {
		t.Fatal(o)
	}
	if len(b.doors(tech)) != 0 {
		t.Fatal("finished order still offered")
	}

	// Withdrawn, and expired.
	const next = "/iot/v1/locks/" + spareID + "/work-orders"
	inspect := `{"user_id":91,"action":"inspect","assign":true}`
	id = b.req("POST", next, testOps, inspect, 201)["order_id"].(string)
	token = b.choose(tech, id, 200)["session"].(string)
	b.req("DELETE", "/iot/v1/orders/"+id, testPartner, "", 401)
	b.req("DELETE", "/iot/v1/orders/"+id, testOps, "", 204)
	b.req("POST", "/mobile/v1/field", token, `{"lock":"`+spareID+`"}`, 401)
	id = b.req("POST", next, testOps, inspect, 201)["order_id"].(string)
	b.c.iot.orders[id].until = time.Now()
	b.choose(tech, id, 409)
	if o := b.list("/iot/v1/orders", testOps); len(o) != 3 || o[0]["state"] != "expired" {
		t.Fatal(o)
	}
	// Losing the WeChat binding ends work in progress.
	id = b.req("POST", next, testOps, inspect, 201)["order_id"].(string)
	token = b.choose(tech, id, 200)["session"].(string)
	b.req("DELETE", "/iot/v1/bindings/91", testOps, "", 204)
	b.req("POST", "/mobile/v1/field", token, `{"lock":"`+spareID+`"}`, 401)
	for _, a := range b.list("/iot/v1/audit", testOps) {
		if strings.Contains(jsonText(a), "91 (SL_OPS_TOKEN)") {
			return
		}
	}
	t.Fatal("no audit entry names the person")
}

