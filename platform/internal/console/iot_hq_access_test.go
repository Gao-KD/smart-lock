package console

import (
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"github.com/Gao-KD/smart-lock/platform/internal/hq"
	"github.com/Gao-KD/smart-lock/platform/internal/hqwire"
)

// office is a console with one school and the bench's platform linked to it.
type office struct {
	*accessBench
	url, school string
	link        *HQLink
}

func newOffice(t *testing.T) *office {
	s, err := hq.Open(t.TempDir(), "head-office-token-0123456789abcdef")
	if err != nil {
		t.Fatal(err)
	}
	srv := httptest.NewServer(s)
	t.Cleanup(func() { srv.Close(); s.Close() })
	o := &office{accessBench: newAccessBench(t, false), url: srv.URL}
	var v struct{ ID, Code string }
	o.call("POST", "/hq/v1/schools", `{"name":"甲校"}`, 201, &v)
	o.school = "/hq/v1/schools/" + v.ID
	if o.link, err = NewHQLink(srv.URL, v.Code, ""); err != nil {
		t.Fatal(err)
	}
	o.c.HQ = o.link
	o.round()
	return o
}

func (o *office) call(method, path, body string, status int, out any) {
	o.t.Helper()
	r, _ := http.NewRequest(method, o.url+path, strings.NewReader(body))
	r.Header.Set("Authorization", "Bearer head-office-token-0123456789abcdef")
	rsp, err := http.DefaultClient.Do(r)
	if err != nil {
		o.t.Fatal(err)
	}
	defer rsp.Body.Close()
	if rsp.StatusCode != status {
		o.t.Fatalf("%s %s: %s", method, path, rsp.Status)
	}
	if out != nil {
		if err := json.NewDecoder(rsp.Body).Decode(out); err != nil {
			o.t.Fatal(err)
		}
	}
}

func (o *office) round() {
	o.t.Helper()
	if err := o.c.iot.hqRound(context.Background(), o.link); err != nil {
		o.t.Fatal(err)
	}
}

func (o *office) state() string {
	var v struct {
		School struct{ Access struct{ State string } }
	}
	o.call("GET", o.school, "", 200, &v)
	return v.School.Access.State
}

func TestHQAccess(t *testing.T) {
	o := newOffice(t)
	a := o.c.iot
	const mine = "/iot/v1/hq/access"
	const ask = `{"reason":"查 201 的故障","hours":2,"scope":["open"]}`
	open := func() string {
		q := hqwire.Command{ID: "x", Kind: hqwire.ScopeOpen, Lock: lockID}
		if v := a.hqAccessNow(); v != nil {
			q.Access = v.ID
		}
		return a.execHQ(context.Background(), q).Detail
	}
	if d := open(); d != "no access" {
		t.Fatal(d)
	}
	o.call("POST", o.school+"/access", ask, 201, nil)
	o.round()
	v := a.hqAccessNow()
	if v == nil || v.State != hqwire.Pending || open() != "no access" {
		t.Fatalf("%+v", v)
	}
	yes := `{"id":"` + v.ID + `","allow":true,"hours":1}`
	o.req("POST", mine, testPartner, yes, 401) // not for the integrating system
	o.req("POST", mine, o.apiKey("crew", "technician"), yes, 401)
	o.req("POST", mine, testOps, `{"id":"other","allow":true,"hours":1}`, 409)
	o.req("POST", mine, testOps, `{"id":"`+v.ID+`","allow":true,"hours":3}`, 400)
	o.req("POST", mine, testOps, yes, 200)
	if left := time.Until(a.hqAccessNow().Until); left < 59*time.Minute || left > time.Hour {
		t.Fatal(left)
	}
	o.round()
	if s := o.state(); s != hqwire.Granted {
		t.Fatal(s)
	}
	// Now it gets as far as an operator would: this lock is not bound yet.
	if d := open(); d != "lock has no gateway" {
		t.Fatal(d)
	}
	if r := a.execHQ(context.Background(), hqwire.Command{Access: v.ID, Kind: hqwire.ScopeBuilding, Building: "A", Action: "lockdown"}); r.Detail != "no access" {
		t.Fatal(r) // outside of what was allowed
	}
	if code, _ := a.as(principal{"x", roleHQ}, "GET", "/iot/v1/events", ""); code != 401 {
		t.Fatal(code)
	}
	log, _ := a.st.Audits(0, 1)
	if log[0].Actor != "总后台 SL_HQ_TOKEN" || log[0].Role != roleHQ {
		t.Fatalf("%+v", log)
	}

	// It survives a restart and ends the moment the school says so.
	a.hqAccess = hqAccess{}
	a.recall()
	if d := open(); d != "lock has no gateway" {
		t.Fatal(d)
	}
	o.req("DELETE", mine, testOps, "", 200)
	if d := open(); d != "no access" {
		t.Fatal(d)
	}
	o.round()
	if s := o.state(); s != hqwire.Revoked {
		t.Fatal(s)
	}
	o.round() // the ended request does not come back
	if v := a.hqAccessNow(); v.State != hqwire.Revoked {
		t.Fatal(v)
	}

	// Time runs out without anybody doing something.
	o.call("POST", o.school+"/access", ask, 201, nil)
	o.round()
	o.req("POST", mine, testOps, `{"id":"`+a.hqAccessNow().ID+`","allow":true,"hours":1}`, 200)
	a.hqAccess.Until = time.Now().Add(-time.Second)
	if d := open(); d != "no access" {
		t.Fatal(d)
	}
	// The console gives up its own request.
	o.round()
	o.call("POST", o.school+"/access", ask, 201, nil)
	o.round()
	o.call("DELETE", o.school+"/access", "", 200, nil)
	o.round()
	if v := a.hqAccessNow(); v.State != hqwire.Canceled {
		t.Fatal(v)
	}
}

// The command goes over the wire and the answer comes back.
func TestHQCommandLoop(t *testing.T) {
	o := newOffice(t)
	a := o.c.iot
	o.call("POST", o.school+"/access", `{"reason":"r","hours":1,"scope":["open"]}`, 201, nil)
	o.round()
	o.req("POST", "/iot/v1/hq/access", testOps, `{"id":"`+a.hqAccessNow().ID+`","allow":true,"hours":1}`, 200)
	o.round()
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go a.serveHQ(ctx, o.link)
	var c struct {
		ID     string
		Result *hqwire.Result
	}
	o.call("POST", o.school+"/commands", `{"kind":"open","lock":"`+lockID+`"}`, 202, &c)
	for end := time.Now().Add(5 * time.Second); c.Result == nil; time.Sleep(20 * time.Millisecond) {
		if time.Now().After(end) {
			t.Fatal("no result")
		}
		o.call("GET", "/hq/v1/commands/"+c.ID, "", 200, &c)
	}
	if c.Result.Status != "failed" || c.Result.Detail != "lock has no gateway" {
		t.Fatalf("%+v", c.Result)
	}
}

func TestHQFirmware(t *testing.T) {
	o := newOffice(t)
	a := o.c.iot
	var m struct{ ID string }
	o.call("POST", "/hq/v1/images?version=1.x", "data", 400, nil)
	o.call("POST", "/hq/v1/images?version=1.3.0", "signed firmware", 201, &m)
	o.round()
	if len(a.hqImages()) != 0 {
		t.Fatal("not offered yet")
	}
	id := strings.TrimPrefix(o.school, "/hq/v1/schools/")
	o.call("PUT", "/hq/v1/images/"+m.ID+"/schools", `{"schools":["`+id+`"]}`, 200, nil)
	o.round()
	o.round()
	var v struct {
		School struct{ Offers, Has []string }
	}
	o.call("GET", o.school, "", 200, &v)
	if len(v.School.Has) != 1 || v.School.Has[0] != m.ID {
		t.Fatalf("%+v", v)
	}
	o.c.ops.images = nil // restart
	a.recall()
	if x := o.c.ops.images[m.ID]; x == nil || string(x.data) != "signed firmware" || !x.FromHQ {
		t.Fatalf("%+v", x)
	}
	// Uploaded by the school itself: the console has no say in it.
	own, err := o.c.addImage("1.2.9", []byte("own"), false, time.Now())
	if err != nil {
		t.Fatal(err)
	}
	a.rollouts = []*rollout{{ID: "r", Image: m.ID, Building: "A", State: rollActive}}
	o.call("DELETE", "/hq/v1/images/"+m.ID, "", 204, nil)
	o.round()
	if o.c.ops.images[m.ID] != nil || o.c.ops.images[own.ID] == nil || a.rollouts[0].State != rollStopped {
		t.Fatal("withdrawn firmware")
	}
}
