package hq

import (
	"encoding/json"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
	"github.com/Gao-KD/smart-lock/platform/internal/hqwire"
)

const token = "head-office-token-0123456789abcdef"

type bench struct {
	*testing.T
	s   *Server
	dir string
}

func (b *bench) open() {
	s, err := Open(b.dir, token)
	if err != nil {
		b.Fatal(err)
	}
	b.s = s
	b.Cleanup(func() { s.Close() })
}

func (b *bench) req(method, path, key, body string, status int, out any) {
	b.Helper()
	r := httptest.NewRequest(method, path, strings.NewReader(body))
	r.Header.Set("Authorization", "Bearer "+key)
	w := httptest.NewRecorder()
	b.s.ServeHTTP(w, r)
	if w.Code != status {
		b.Fatalf("%s %s: got %d want %d: %s", method, path, w.Code, status, w.Body)
	}
	if out != nil {
		if err := json.Unmarshal(w.Body.Bytes(), out); err != nil {
			b.Fatal(err)
		}
	}
}

func (b *bench) report(code string, r hqwire.Report, status int) (out hqwire.Reply) {
	b.Helper()
	body, _ := json.Marshal(r)
	if status != 200 {
		b.req("POST", hqwire.Path, code, string(body), status, nil)
		return
	}
	b.req("POST", hqwire.Path, code, string(body), 200, &out)
	return
}

func TestConsole(t *testing.T) {
	b := &bench{T: t, dir: t.TempDir()}
	b.open()
	now := time.Now()
	b.s.st.now = func() time.Time { return now }
	const list = "/hq/v1/schools"
	var school struct{ ID, Code string }
	b.req("GET", list, "", "", 401, nil)
	b.req("POST", list, token, `{"name":" "}`, 400, nil)
	b.req("POST", list, token, `{"name":"甲校"}`, 201, &school)
	b.req("POST", list, token, `{"name":"甲校"}`, 409, nil)
	b.req("GET", list, school.Code, "", 401, nil) // a school cannot read the others

	views := func() (v []schoolView) { b.Helper(); b.req("GET", list, token, "", 200, &v); return }
	if v := views(); len(v) != 1 || v[0].Link != "waiting" || strings.Contains(string(mustJSON(v)), school.Code) {
		t.Fatalf("%+v", v)
	}
	st := &hqwire.State{Buildings: []fleet.Building{{ID: "A", Name: "1号楼", Floors: []fleet.Floor{{Floor: 1, Rooms: []string{"101", "102", "103"}}}}},
		Locks:    []hqwire.Lock{{Lock: "1", Building: "A", Room: "101", Is: hqwire.OK, FW: "1.2.0"}, {Lock: "2", Building: "A", Room: "103", Is: hqwire.Off, Low: true, FW: "1.2.0"}},
		Gateways: []hqwire.Gateway{{ID: "g", Building: "A"}}}
	first := hqwire.Report{Tenant: "a", Digest: st.Digest()}
	b.report("wrong-code", first, 401)
	if r := b.report(school.Code, first, 200); !r.WantState || r.Cursor != 0 {
		t.Fatal(r)
	}
	alarms := hqwire.Report{Tenant: "a", Digest: st.Digest(), State: st, Known: true, Next: 7, Alarms: []hqwire.Alarm{{At: now, Building: "A", Room: "101", Type: "tamper"}, {At: now, Type: "duress"}}}
	for range 2 { // the second time the answer got lost
		if r := b.report(school.Code, alarms, 200); r.WantState || r.Cursor != 7 {
			t.Fatal(r)
		}
	}
	b.report(school.Code, hqwire.Report{Tenant: "b", Digest: "x"}, 409) // the code copied to another school
	v := views()[0]
	if v.Link != "online" || v.Locks != 2 || v.Offline != 1 || v.Low != 1 || v.GatewaysOff != 1 || v.FW["1.2.0"] != 2 || v.Buildings[0].Floors[0] != "onx" {
		t.Fatalf("%+v", v)
	}
	var page alarmPage
	b.req("GET", "/hq/v1/alarms?limit=1", token, "", 200, &page)
	if len(page.Alarms) != 1 || page.Alarms[0].Type != "duress" || !page.More || page.Next != 2 {
		t.Fatalf("%+v", page)
	}
	b.req("GET", "/hq/v1/alarms?before=2&school="+school.ID, token, "", 200, &page)
	if len(page.Alarms) != 1 || page.Alarms[0].Type != "tamper" || page.More {
		t.Fatalf("%+v", page)
	}

	// Everything is still there after a restart; silence shows as lost.
	b.s.Close()
	b.open()
	now = now.Add(3 * time.Minute)
	b.s.st.now = func() time.Time { return now }
	if v := views()[0]; v.Link != "lost" || v.Locks != 2 || v.Buildings[0].Floors[0] != "onx" {
		t.Fatalf("%+v", v)
	}
	if r := b.report(school.Code, hqwire.Report{Tenant: "a", Digest: st.Digest(), Restart: true}, 200); r.Cursor != 0 || r.WantState {
		t.Fatal(r)
	}

	// A new code replaces the old one, also for a new server of the school.
	old := school.Code
	b.req("POST", list+"/"+school.ID+"/code", token, "", 201, &school)
	b.report(old, first, 401)
	b.report(school.Code, hqwire.Report{Tenant: "a2", Digest: st.Digest()}, 200)
	b.req("PUT", list+"/"+school.ID, token, `{"name":"乙校"}`, 200, nil)

	if err := b.s.st.prune(time.Minute); err != nil {
		t.Fatal(err)
	}
	b.req("GET", "/hq/v1/alarms", token, "", 200, &page)
	if len(page.Alarms) != 0 {
		t.Fatalf("%+v", page)
	}
	b.req("DELETE", list+"/"+school.ID, token, "", 204, nil)
	b.report(school.Code, first, 401)
	if len(views()) != 0 {
		t.Fatal("still there")
	}
}

func mustJSON(v any) []byte { b, _ := json.Marshal(v); return b }
