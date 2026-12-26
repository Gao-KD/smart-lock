package console

import (
	"bytes"
	"compress/gzip"
	"context"
	"encoding/json"
	"io"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	"github.com/Gao-KD/smart-lock/platform/internal/hq"
	"github.com/Gao-KD/smart-lock/platform/internal/store"
)

func TestHQLinkSettings(t *testing.T) {
	code := strings.Repeat("x", 52)
	for address, ok := range map[string]bool{"https://hq.example.com": true, "http://127.0.0.1:8090": true, "http://hq.example.com": false,
		"hq.example.com": false, "https://user:pw@hq.example.com": false, "http://10.0.0.8": false} {
		if _, err := NewHQLink(address, code, ""); (err == nil) != ok {
			t.Errorf("%s: %v", address, err)
		}
	}
	if _, err := NewHQLink("https://hq.example.com", "short", ""); err == nil {
		t.Error("short code accepted")
	}
}

func TestHQReport(t *testing.T) {
	const token = "head-office-token-0123456789abcdef"
	office, err := hq.Open(t.TempDir(), token)
	if err != nil {
		t.Fatal(err)
	}
	defer office.Close()
	var sent [][]byte
	drop := false // the answer gets lost
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.Method == "POST" && r.Header.Get("Content-Encoding") == "gzip" {
			b, _ := io.ReadAll(r.Body)
			sent = append(sent, b)
			r.Body = io.NopCloser(strings.NewReader(string(b)))
			if drop {
				office.ServeHTTP(httptest.NewRecorder(), r)
				w.WriteHeader(502)
				return
			}
		}
		office.ServeHTTP(w, r)
	}))
	defer srv.Close()
	call := func(method, path, body string, out any) {
		t.Helper()
		r, _ := http.NewRequest(method, srv.URL+path, strings.NewReader(body))
		r.Header.Set("Authorization", "Bearer "+token)
		rsp, err := http.DefaultClient.Do(r)
		if err != nil {
			t.Fatal(err)
		}
		defer rsp.Body.Close()
		if err := json.NewDecoder(rsp.Body).Decode(out); err != nil {
			t.Fatal(err)
		}
	}
	var school struct{ ID, Code string }
	call("POST", "/hq/v1/schools", `{"name":"甲校"}`, &school)

	b := newAccessBench(t, false)
	a := b.c.iot
	link, err := NewHQLink(srv.URL, school.Code, "v1")
	if err != nil {
		t.Fatal(err)
	}
	b.c.HQ = link
	b.req("POST", "/iot/v1/access", testPartner, `{"items":[{"building":"A","room":"201","action":"grant","user_id":987654,"kind":"password","pin":"483920","valid_to":"2035-01-01T00:00:00Z"}]}`, 202)
	alarm := func() {
		a.emit(0x5a00000000010001, store.Event{Type: "alarm", Result: "duress", User: 987654, Building: "A", Room: "201", Detail: map[string]any{"secret": 1}}, nil)
		a.emit(0x5a00000000010001, store.Event{Type: "access", Result: "OK", User: 987654, Kind: "card"}, nil)
	}
	count := func() int {
		t.Helper()
		var p struct{ Alarms []map[string]any }
		call("GET", "/hq/v1/alarms", "", &p)
		return len(p.Alarms)
	}
	alarm()
	round := func(ok bool) {
		t.Helper()
		if err := a.hqRound(context.Background(), link); (err == nil) != ok {
			t.Fatal(err)
		}
	}
	round(true)
	if count() != 1 {
		t.Fatal(count())
	}
	var got struct {
		School struct {
			Tenant, Version string
			Locks, Waiting  int
		}
		State struct{ Locks []map[string]any }
	}
	call("GET", "/hq/v1/schools/"+school.ID, "", &got)
	if got.School.Tenant != "s" || got.School.Version != "v1" || got.School.Locks != 1 || got.School.Waiting != 1 || got.State.Locks[0]["room"] != "201" {
		t.Fatalf("%+v", got)
	}

	// A lost answer: sent again, stored once.
	alarm()
	drop = true
	round(false)
	drop = false
	round(true)
	if count() != 2 {
		t.Fatal(count())
	}
	// Nothing changed: no state in the report.
	sent = nil
	round(true)
	if len(sent) != 1 || strings.Contains(unzip(t, sent[0]), `"state"`) {
		t.Fatal(len(sent))
	}
	// The event feed starts over.
	link.cursor = 1 << 40
	round(true)

	// The console lost its data: a new link with the same school.
	var all strings.Builder
	link2, _ := NewHQLink(srv.URL, school.Code, "v1")
	sent = nil
	round2 := a.hqRound(context.Background(), link2)
	if round2 != nil {
		t.Fatal(round2)
	}
	for _, s := range sent {
		all.WriteString(unzip(t, s))
	}
	for _, private := range []string{"987654", "483920", "secret", "access", "user"} {
		if strings.Contains(all.String(), private) {
			t.Errorf("%q leaves the school: %s", private, all.String())
		}
	}
	if v := b.req("GET", "/iot/v1/hq", testOps, "", 200); v["enabled"] != true {
		t.Fatal(v)
	}
	b.req("GET", "/iot/v1/hq", testPartner, "", 401)
}

func TestFirmwareSurvivesRestart(t *testing.T) {
	b := newAccessBench(t, false)
	if err := b.c.Store.SetFirmware(7, "1.3.0+0"); err != nil {
		t.Fatal(err)
	}
	b.c.iot.recall()
	if v := b.c.firmware(7, "1.2.0"); v != "1.3.0" {
		t.Fatal(v)
	}
}

func unzip(t *testing.T, b []byte) string {
	t.Helper()
	z, err := gzip.NewReader(bytes.NewReader(b))
	if err != nil {
		t.Fatal(err)
	}
	out, err := io.ReadAll(z)
	if err != nil {
		t.Fatal(err)
	}
	return string(out)
}
