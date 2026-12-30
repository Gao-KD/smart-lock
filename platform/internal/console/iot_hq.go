package console

import (
	"bytes"
	"cmp"
	"compress/gzip"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"net/url"
	"slices"
	"strings"
	"sync"
	"time"

	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
	"github.com/Gao-KD/smart-lock/platform/internal/hqwire"
	"github.com/Gao-KD/smart-lock/platform/internal/store"
)

// HQLink reports the device state to the head office console (cmd/hq). The
// school calls out, the console never calls in, and nothing here waits for
// it: without the console everything in the school works the same.
type HQLink struct {
	url, code, version string
	client             *http.Client

	// used by the reporting goroutine only
	known  bool   // the console told us its position in our event feed
	cursor uint64 //
	sent   string // digest of the state it has

	mu     sync.Mutex
	lastOK time.Time
	err    string
}

// NewHQLink checks the settings. Plain HTTP is only for a console on the
// same machine: the access code would be readable on the way.
func NewHQLink(address, code, version string) (*HQLink, error) {
	u, err := url.Parse(address)
	if err != nil || u.Host == "" || u.User != nil || u.RawQuery != "" || u.Fragment != "" {
		return nil, errors.New("-hq: address like https://hq.example.com required")
	}
	ip := net.ParseIP(u.Hostname())
	if u.Scheme != "https" && !(u.Scheme == "http" && (u.Hostname() == "localhost" || ip != nil && ip.IsLoopback())) {
		return nil, errors.New("-hq: https required")
	}
	if len(code) < 32 || strings.TrimSpace(code) != code {
		return nil, errors.New("-hq requires SL_HQ_CODE, the access code of this school")
	}
	return &HQLink{url: strings.TrimRight(address, "/"), code: code, version: version,
		client: &http.Client{Timeout: 45 * time.Second, CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }}}, nil
}

func (a *iotAPI) reportHQ(ctx context.Context, h *HQLink) {
	wait := 5 * time.Second // gateways report first after a start
	for {
		select {
		case <-ctx.Done():
			return
		case <-time.After(wait):
		case <-a.hqWake:
		}
		wait = hqwire.Every
		err := a.hqRound(ctx, h)
		h.mu.Lock()
		text := ""
		if err != nil {
			text = err.Error()
		} else {
			h.lastOK = time.Now()
		}
		if text != h.err {
			if h.err = text; text == "" {
				text = "connected"
			}
			log.Printf("head office console: %s", text)
		}
		h.mu.Unlock()
	}
}

// hqRound sends what the console does not have yet.
func (a *iotAPI) hqRound(ctx context.Context, h *HQLink) error {
	for range 100 { // pages of alarms after a long time without connection
		st := a.hqState()
		r := hqwire.Report{Tenant: a.c.Tenant, Version: h.version, Digest: st.Digest(), Known: h.known, After: h.cursor, Next: h.cursor}
		if r.Digest != h.sent {
			r.State = st
		}
		r.Images, r.Access = a.hqImages(), a.hqAccessState()
		more := !h.known
		if h.known {
			last, err := a.st.Events(store.EventQuery{Latest: true, Limit: 1})
			if err != nil {
				return err
			}
			if len(last.Events) == 0 && h.cursor > 0 || len(last.Events) > 0 && last.Events[0].Seq < h.cursor {
				r.Restart, more = true, len(last.Events) > 0
			} else {
				p, err := a.st.Events(store.EventQuery{After: h.cursor, Type: "alarm", Limit: 500})
				if err != nil {
					return err
				}
				r.Next, more = p.Next, p.More
				for _, e := range p.Events {
					r.Alarms = append(r.Alarms, hqAlarm(e))
				}
			}
		}
		var answer hqwire.Reply
		err := h.send(ctx, h.url+hqwire.Path, &r, &answer)
		if err != nil {
			return err
		}
		h.known, h.cursor, h.sent = true, answer.Cursor, r.Digest
		if answer.Access != nil {
			if err := a.hqAsked(*answer.Access); err != nil {
				return err
			}
		}
		if answer.Images != nil {
			if err := a.hqSyncImages(ctx, h, *answer.Images); err != nil {
				return err
			}
		}
		if answer.WantState {
			h.sent, more = "", true
		}
		if !more {
			return nil
		}
	}
	return nil // the rest next time
}

func (h *HQLink) send(ctx context.Context, address string, in, out any) error {
	var body bytes.Buffer
	z := gzip.NewWriter(&body)
	if err := json.NewEncoder(z).Encode(in); err != nil {
		return err
	}
	if err := z.Close(); err != nil {
		return err
	}
	b, err := h.do(ctx, http.MethodPost, address, &body, 64<<10)
	if err != nil {
		return err
	}
	return json.Unmarshal(b, out)
}

func (h *HQLink) do(ctx context.Context, method, address string, body io.Reader, limit int64) ([]byte, error) {
	req, err := http.NewRequestWithContext(ctx, method, address, body)
	if err != nil {
		return nil, err
	}
	req.Header.Set("Authorization", "Bearer "+h.code)
	if body != nil {
		req.Header.Set("Content-Type", "application/json")
		req.Header.Set("Content-Encoding", "gzip")
	}
	rsp, err := h.client.Do(req)
	if err != nil {
		return nil, err
	}
	defer rsp.Body.Close()
	b, err := io.ReadAll(io.LimitReader(rsp.Body, limit))
	if err != nil {
		return nil, err
	}
	if rsp.StatusCode != 200 {
		return nil, fmt.Errorf("%s: %.200s", rsp.Status, strings.TrimSpace(string(b)))
	}
	return b, nil
}

// hqAlarm copies the allowed fields only. An alarm may name the user whose
// PIN caused it; that stays here.
func hqAlarm(e store.Event) hqwire.Alarm {
	at := e.OccurredAt
	if at.IsZero() {
		at = e.At
	}
	return hqwire.Alarm{At: at, Lock: e.Lock, Building: e.Building, Room: e.Room, Type: e.Result}
}

func (a *iotAPI) hqState() *hqwire.State {
	st := &hqwire.State{Buildings: a.fl.Buildings(), Locks: []hqwire.Lock{}, Gateways: []hqwire.Gateway{}}
	for _, d := range a.fl.List(fleet.KindLock, "") {
		if d.Building == "" {
			continue
		}
		e, _, _ := fleet.ParseEUI(d.EUI)
		l, _ := a.c.Lock(e)
		v := hqwire.Lock{Lock: d.EUI, Building: d.Building, Floor: d.Floor, Room: d.Room, Is: hqwire.OK, Low: l.BattLevel > 0,
			BatteryMV: (l.BatteryMV + 25) / 50 * 50, Gateway: d.Primary, FW: a.c.firmware(e, d.FW)}
		switch {
		case d.State != fleet.StateBound:
			v.Is = hqwire.Wait
		case !d.PhoneOnly && !l.LinkUp:
			v.Is, v.LastSeen = hqwire.Off, l.LastSeen.UTC().Truncate(time.Second)
		case v.Low:
			v.Is = hqwire.Low
		case d.PhoneOnly:
			v.Is = hqwire.Phone
		}
		st.Locks = append(st.Locks, v)
	}
	for _, d := range a.fl.List(fleet.KindGateway, "") {
		if d.State != fleet.StateInstalled {
			continue
		}
		g := hqwire.Gateway{ID: d.ID, Building: d.Building, Floor: d.Floor, Position: d.Position}
		a.c.mu.Lock()
		if v := a.c.gws[d.ID]; v != nil {
			g.Online, g.Locks = v.Online, v.Locks
			if !g.Online && !v.LastSeen.IsZero() {
				g.LastSeen = v.LastSeen.UTC().Truncate(time.Second)
			}
		}
		a.c.mu.Unlock()
		st.Gateways = append(st.Gateways, g)
	}
	slices.SortFunc(st.Locks, func(a, b hqwire.Lock) int { return cmp.Compare(a.Lock, b.Lock) })
	slices.SortFunc(st.Gateways, func(a, b hqwire.Gateway) int { return cmp.Compare(a.ID, b.ID) })
	return st
}

// firmware is the version the lock reported, or the one it left the factory
// with.
func (c *Console) firmware(eui uint64, factory string) string {
	c.ops.mu.Lock()
	defer c.ops.mu.Unlock()
	v := factory
	if d := c.ops.dev[eui]; d != nil && d.FwVer != "" {
		v = d.FwVer
	}
	return strings.TrimSuffix(v, "+0")
}

// hqStatus tells the operator whether the console hears this school.
func (a *iotAPI) hqStatus(w http.ResponseWriter, _ *http.Request) {
	h := a.c.HQ
	if h == nil {
		writeJSON(w, 200, map[string]any{"enabled": false})
		return
	}
	access := a.hqAccessNow()
	h.mu.Lock()
	defer h.mu.Unlock()
	writeJSON(w, 200, map[string]any{"enabled": true, "connected": h.err == "" && !h.lastOK.IsZero(), "last_ok": h.lastOK, "error": h.err, "access": access})
}
