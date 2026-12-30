package hq

import (
	"context"
	"testing"
	"time"

	"github.com/Gao-KD/smart-lock/platform/internal/hqwire"
)

func TestRoles(t *testing.T) {
	b := &bench{T: t, dir: t.TempDir()}
	b.open()
	key := map[string]string{}
	for _, role := range []string{"viewer", "operator", "admin"} {
		var u struct{ Key string }
		b.req("POST", "/hq/v1/users", token, `{"name":"`+role+`1","role":"`+role+`"}`, 201, &u)
		key[role] = u.Key
	}
	b.req("POST", "/hq/v1/users", token, `{"name":"viewer1","role":"viewer"}`, 409, nil)
	b.req("POST", "/hq/v1/users", token, `{"name":"x","role":"root"}`, 400, nil)
	for _, c := range []struct {
		method, path            string
		viewer, operator, admin int
	}{
		{"GET", "/hq/v1/schools", 200, 200, 200},
		{"GET", "/hq/v1/images", 200, 200, 200},
		{"GET", "/hq/v1/audit", 403, 200, 200},
		{"POST", "/hq/v1/schools/x/access", 403, 400, 400},
		{"POST", "/hq/v1/schools/x/commands", 403, 400, 400},
		{"POST", "/hq/v1/schools", 403, 403, 400},
		{"DELETE", "/hq/v1/schools/x", 403, 403, 404},
		{"POST", "/hq/v1/images", 403, 403, 400},
		{"PUT", "/hq/v1/images/x/schools", 403, 403, 400},
		{"DELETE", "/hq/v1/images/x", 403, 403, 404},
		{"GET", "/hq/v1/users", 403, 403, 200},
	} {
		b.req(c.method, c.path, key["viewer"], "", c.viewer, nil)
		b.req(c.method, c.path, key["operator"], "", c.operator, nil)
		b.req(c.method, c.path, key["admin"], "", c.admin, nil)
	}
	var us []User
	b.req("GET", "/hq/v1/users", token, "", 200, &us)
	b.req("DELETE", "/hq/v1/users/"+us[0].ID, token, "", 204, nil)
	b.req("GET", "/hq/v1/me", key[us[0].Role], "", 401, nil)
	var log []Audit
	b.req("GET", "/hq/v1/audit", token, "", 200, &log)
	if len(log) != 4 || log[0].Action != "user.remove" || log[0].Actor != "SL_HQ_TOKEN" {
		t.Fatalf("%+v", log)
	}
	b.req("GET", "/hq/v1/audit?before=2", token, "", 200, &log)
	if len(log) != 1 || log[0].Seq != 1 {
		t.Fatalf("%+v", log)
	}
}

// The console's own side; the school's is tested in internal/console.
func TestAccessLife(t *testing.T) {
	b := &bench{T: t, dir: t.TempDir()}
	b.open()
	now := time.Now()
	b.s.st.now = func() time.Time { return now }
	var school struct{ ID, Code string }
	b.req("POST", "/hq/v1/schools", token, `{"name":"甲校"}`, 201, &school)
	var ann, bob struct{ ID, Key string }
	b.req("POST", "/hq/v1/users", token, `{"name":"ann","role":"operator"}`, 201, &ann)
	b.req("POST", "/hq/v1/users", token, `{"name":"bob","role":"operator"}`, 201, &bob)
	st := &hqwire.State{Locks: []hqwire.Lock{{Lock: "1", Room: "101"}}}
	path := "/hq/v1/schools/" + school.ID
	rep := hqwire.Report{Tenant: "a", Digest: st.Digest(), State: st}
	b.report(school.Code, rep, 200)
	const open = `{"kind":"open","lock":"1"}`
	b.req("POST", path+"/commands", ann.Key, open, 409, nil)
	const ask = `{"reason":"查网关","hours":2,"scope":["open"]}`
	b.req("POST", path+"/access", ann.Key, `{"reason":"查网关","hours":25,"scope":["open"]}`, 400, nil)
	b.req("POST", path+"/access", ann.Key, ask, 201, nil)
	b.req("POST", path+"/access", bob.Key, ask, 409, nil)
	b.req("POST", path+"/commands", ann.Key, open, 409, nil) // not answered yet

	q := b.report(school.Code, rep, 200).Access
	rep.Access = &hqwire.AccessState{ID: q.ID, State: hqwire.Granted, Until: now.Add(time.Hour)}
	b.report(school.Code, rep, 200)
	b.req("POST", path+"/commands", bob.Key, open, 409, nil) // the school said yes to somebody else
	b.req("POST", path+"/commands", ann.Key, `{"kind":"building","building":"A","action":"lockdown"}`, 409, nil)
	b.req("POST", path+"/commands", ann.Key, `{"kind":"open","lock":"2"}`, 404, nil)
	var c command
	b.req("POST", path+"/commands", ann.Key, open, 202, &c)
	next := func() []hqwire.Command {
		return b.s.cmds.next(context.Background(), school.ID, time.Millisecond, b.s.st.now)
	}
	if got := next(); len(got) != 1 || got[0].Access != q.ID {
		t.Fatalf("%+v", got)
	}
	if got := next(); len(got) != 0 {
		t.Fatal("handed out twice")
	}
	if _, ok := b.s.cmds.done("other", hqwire.Result{ID: c.ID}); ok {
		t.Fatal("answered by another school")
	}
	b.req("POST", hqwire.Commands, school.Code, `{"results":[{"id":"`+c.ID+`","status":"ok"}]}`, 200, nil)
	b.req("GET", "/hq/v1/commands/"+c.ID, ann.Key, "", 200, &c)
	if c.Result == nil || c.Result.Status != "ok" {
		t.Fatalf("%+v", c)
	}
	// Nobody picks it up: a door must not open later.
	b.req("POST", path+"/commands", ann.Key, open, 202, nil)
	now = now.Add(hqwire.Fresh)
	if got := next(); len(got) != 0 {
		t.Fatal("old command")
	}
	now = now.Add(time.Hour)
	b.req("POST", path+"/commands", ann.Key, open, 409, nil) // over

	// Without an answer a request ends, and so does one of a removed person.
	rep.Access = nil
	b.req("POST", path+"/access", bob.Key, ask, 201, nil)
	b.req("DELETE", "/hq/v1/users/"+bob.ID, token, "", 204, nil)
	if r := b.report(school.Code, rep, 200); !r.Access.Canceled {
		t.Fatal(r.Access)
	}
	b.req("POST", path+"/access", ann.Key, ask, 201, nil)
	now = now.Add(askLimit + time.Second)
	if r := b.report(school.Code, rep, 200); !r.Access.Canceled {
		t.Fatal(r.Access)
	}
}
