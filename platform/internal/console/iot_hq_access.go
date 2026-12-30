package console

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"log"
	"net/http"
	"net/url"
	"slices"
	"strings"
	"time"

	"github.com/Gao-KD/smart-lock/platform/internal/hqwire"
)

// Temporary access of the head office console. It can only ask. An operator
// of the school says yes, for a number of hours, and can take it back at any
// moment. Every command is checked here against that decision, so a console
// that was broken into still opens no door without it.

type hqAccess struct {
	hqwire.AccessRequest
	State   string    `json:"state"`
	AskedAt time.Time `json:"asked_at,omitzero"`
	Until   time.Time `json:"until,omitzero"`
}

const hqAccessDoc = "hq-access"

// hqAccessNow returns the latest request, nil if there was none.
func (a *iotAPI) hqAccessNow() *hqAccess {
	a.hqMu.Lock()
	defer a.hqMu.Unlock()
	return a.hqAccessLocked()
}

func (a *iotAPI) hqAccessLocked() *hqAccess {
	v := a.hqAccess
	if v.ID == "" {
		return nil
	}
	if v.State == hqwire.Granted && !time.Now().Before(v.Until) {
		v.State = hqwire.Expired
	}
	return &v
}

func (a *iotAPI) hqAccessState() *hqwire.AccessState {
	if v := a.hqAccessNow(); v != nil {
		return &hqwire.AccessState{ID: v.ID, State: v.State, Until: v.Until}
	}
	return nil
}

func (a *iotAPI) setHQAccess(v hqAccess) error {
	if err := a.st.PutDoc(hqAccessDoc, v); err != nil {
		return err
	}
	a.hqAccess = v
	return nil
}

// hqAsked takes in what the console asks for.
func (a *iotAPI) hqAsked(q hqwire.AccessRequest) error {
	a.hqMu.Lock()
	defer a.hqMu.Unlock()
	cur := a.hqAccessLocked()
	if cur != nil && cur.ID == q.ID {
		if q.Canceled && (cur.State == hqwire.Pending || cur.State == hqwire.Granted) {
			cur.State = hqwire.Canceled
			return a.setHQAccess(*cur)
		}
		return nil
	}
	if q.Canceled || q.ID == "" || q.Hours < 1 || q.Hours > 24 || len(q.Reason) > 600 || len(q.By) > 200 || len(q.Scope) == 0 ||
		slices.ContainsFunc(q.Scope, func(s string) bool { return s != hqwire.ScopeOpen && s != hqwire.ScopeBuilding }) {
		return nil
	}
	log.Printf("head office console: %q asks for access", q.By)
	return a.setHQAccess(hqAccess{AccessRequest: q, State: hqwire.Pending, AskedAt: time.Now().UTC()})
}

func (a *iotAPI) hqDecide(w http.ResponseWriter, r *http.Request) {
	var b struct {
		ID    string `json:"id"` // the request that was on the screen
		Allow bool   `json:"allow"`
		Hours int    `json:"hours"` // may be shorter than asked for
	}
	if !strictBody(w, r, &b) {
		return
	}
	a.hqMu.Lock()
	defer a.hqMu.Unlock()
	v := a.hqAccessLocked()
	if v == nil || v.ID != b.ID || v.State != hqwire.Pending {
		http.Error(w, "this request is no longer open", 409)
		return
	}
	if b.Allow && (b.Hours < 1 || b.Hours > v.Hours) {
		http.Error(w, "hours: 1 up to what was asked for", 400)
		return
	}
	v.State = hqwire.Denied
	if b.Allow {
		v.State, v.Until = hqwire.Granted, time.Now().UTC().Add(time.Duration(b.Hours)*time.Hour).Truncate(time.Second)
	}
	a.hqDecided(w, r, *v)
}

func (a *iotAPI) hqRevoke(w http.ResponseWriter, r *http.Request) {
	a.hqMu.Lock()
	defer a.hqMu.Unlock()
	v := a.hqAccessLocked()
	if v == nil || v.State != hqwire.Granted {
		http.Error(w, "no access to take back", 409)
		return
	}
	v.State = hqwire.Revoked
	a.hqDecided(w, r, *v)
}

func (a *iotAPI) hqDecided(w http.ResponseWriter, r *http.Request, v hqAccess) {
	if err := a.setHQAccess(v); err != nil {
		log.Printf("iot store: %v", err)
		http.Error(w, "storage error", 500)
		return
	}
	note(r, fmt.Sprintf("%s %s: %s, %s", v.State, v.By, strings.Join(v.Scope, "+"), v.Reason))
	select { // tell the console now
	case a.hqWake <- struct{}{}:
	default:
	}
	writeJSON(w, 200, v)
}

// allowed returns the person a command is from, if the access covers it.
func (a *iotAPI) hqAllowed(q hqwire.Command) (string, bool) {
	v := a.hqAccessNow()
	if v == nil || v.State != hqwire.Granted || v.ID != q.Access || !slices.Contains(v.Scope, q.Kind) {
		return "", false
	}
	return v.By, true
}

// serveHQ picks up commands, but only while there is access.
func (a *iotAPI) serveHQ(ctx context.Context, h *HQLink) {
	seen := map[string]bool{}
	for ctx.Err() == nil {
		pause := time.Second
		if v := a.hqAccessNow(); v != nil && v.State == hqwire.Granted {
			var got hqwire.Orders
			if err := h.send(ctx, h.url+hqwire.Commands, hqwire.Exchange{Wait: true}, &got); err != nil {
				pause = 5 * time.Second
			} else {
				pause = 0
				for _, q := range got.Commands {
					if !seen[q.ID] {
						seen[q.ID] = true
						go a.runHQ(ctx, h, q)
					}
				}
			}
		} else {
			clear(seen)
		}
		select {
		case <-ctx.Done():
		case <-time.After(pause):
		}
	}
}

func (a *iotAPI) runHQ(ctx context.Context, h *HQLink, q hqwire.Command) {
	res := a.execHQ(ctx, q)
	res.ID = q.ID
	for range 3 { // only the answer is repeated, never the command
		if err := h.send(ctx, h.url+hqwire.Commands, hqwire.Exchange{Results: []hqwire.Result{res}}, new(hqwire.Orders)); err == nil {
			return
		}
		time.Sleep(2 * time.Second)
	}
}

func (a *iotAPI) execHQ(ctx context.Context, q hqwire.Command) hqwire.Result {
	by, ok := a.hqAllowed(q)
	if !ok {
		return hqwire.Result{Status: "rejected", Detail: "no access"}
	}
	who := principal{"总后台 " + by, roleHQ}
	poll := func(limit time.Duration, step func() bool) {
		for end := time.Now().Add(limit); time.Now().Before(end) && ctx.Err() == nil && !step(); {
			time.Sleep(300 * time.Millisecond)
		}
	}
	switch q.Kind {
	case hqwire.ScopeOpen:
		code, b := a.as(who, "POST", "/iot/v1/locks/"+url.PathEscape(q.Lock)+"/unlock", `{}`)
		if code != 202 {
			return hqwire.Result{Status: "failed", Detail: strings.TrimSpace(string(b))}
		}
		var m struct {
			ID uint32 `json:"msg_id"`
		}
		_ = json.Unmarshal(b, &m)
		out := hqwire.Result{Status: "failed", Detail: "no answer from the lock"}
		poll(35*time.Second, func() bool {
			var v struct{ Status, Result string }
			_, b := a.as(who, "GET", fmt.Sprintf("/iot/v1/commands/%d", m.ID), "")
			_ = json.Unmarshal(b, &v)
			switch {
			case v.Status == "executed" && v.Result == "OK":
				out = hqwire.Result{Status: "ok"}
			case v.Status == "executed":
				out = hqwire.Result{Status: "rejected", Detail: v.Result}
			case v.Status != "failed" && v.Status != "expired":
				return false
			}
			return true
		})
		return out
	case hqwire.ScopeBuilding:
		code, b := a.as(who, "POST", "/iot/v1/buildings/"+url.PathEscape(q.Building)+"/"+url.PathEscape(q.Action), "")
		var op struct {
			ID        uint64   `json:"operation_id"`
			NoGateway []string `json:"no_gateway"`
		}
		_ = json.Unmarshal(b, &op)
		if code != 202 {
			return hqwire.Result{Status: "failed", Detail: strings.TrimSpace(string(b))}
		}
		out := hqwire.Result{Status: "partly"}
		poll(32*time.Second, func() bool {
			var v struct {
				Confirmed, Total int
				Unconfirmed      []struct{ Room string }
			}
			_, b := a.as(who, "GET", fmt.Sprintf("/iot/v1/operations/%d", op.ID), "")
			if json.Unmarshal(b, &v) != nil {
				return false
			}
			out.Confirmed, out.Total, out.Rooms = v.Confirmed, v.Total, slices.Clone(op.NoGateway)
			for _, x := range v.Unconfirmed {
				out.Rooms = append(out.Rooms, x.Room)
			}
			return v.Confirmed == v.Total
		})
		if len(out.Rooms) == 0 && out.Total > 0 {
			out.Status = "ok"
		}
		return out
	}
	return hqwire.Result{Status: "rejected", Detail: "unknown command"}
}

type memoryWriter struct {
	head http.Header
	code int
	bytes.Buffer
}

func (m *memoryWriter) Header() http.Header { return m.head }
func (m *memoryWriter) WriteHeader(code int) {
	if m.code == 0 {
		m.code = code
	}
}

// as makes a request to our own API, with its checks and its audit entry.
func (a *iotAPI) as(p principal, method, path, body string) (int, []byte) {
	r, err := http.NewRequestWithContext(context.WithValue(context.Background(), ctxInside, p), method, path, strings.NewReader(body))
	if err != nil {
		return 400, []byte(err.Error())
	}
	w := &memoryWriter{head: http.Header{}}
	a.mux.ServeHTTP(w, r)
	if w.code == 0 {
		w.code = 200
	}
	return w.code, w.Bytes()
}

// ---- firmware from the console ----

func (a *iotAPI) hqImages() (out []string) {
	a.c.ops.mu.Lock()
	defer a.c.ops.mu.Unlock()
	for id, m := range a.c.ops.images {
		if m.FromHQ {
			out = append(out, id)
		}
	}
	slices.Sort(out)
	return out
}

// hqSyncImages fetches what is offered and drops what was withdrawn. Having
// a file upgrades nothing: the operator starts that (iot_rollout.go).
func (a *iotAPI) hqSyncImages(ctx context.Context, h *HQLink, offered []hqwire.Image) error {
	for _, id := range a.hqImages() {
		if slices.ContainsFunc(offered, func(m hqwire.Image) bool { return m.ID == id }) {
			continue
		}
		if err := a.st.DeleteImage(id); err != nil {
			return err
		}
		a.c.ops.mu.Lock()
		delete(a.c.ops.images, id)
		a.c.ops.mu.Unlock()
		a.pauseImage(id, "固件已被总后台撤回")
	}
	for _, m := range offered {
		a.c.ops.mu.Lock()
		have := a.c.ops.images[m.ID] != nil
		a.c.ops.mu.Unlock()
		if have {
			continue
		}
		b, err := h.do(ctx, http.MethodGet, h.url+hqwire.Firmware+url.PathEscape(m.ID), nil, otaMaxImage+1)
		if err != nil {
			return fmt.Errorf("firmware %s: %w", m.Version, err)
		}
		if sum := sha256.Sum256(b); hex.EncodeToString(sum[:]) != m.SHA256 {
			return fmt.Errorf("firmware %s: file damaged", m.Version)
		}
		if _, err := a.c.addImage(m.Version, b, true, time.Now().UTC()); err != nil {
			return err
		}
		log.Printf("head office console: firmware %s received", m.Version)
	}
	return nil
}
