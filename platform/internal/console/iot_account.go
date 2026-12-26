package console

import (
	"crypto/rand"
	"fmt"
	"net/http"
	"slices"
	"strings"
	"time"

	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
	"github.com/Gao-KD/smart-lock/platform/internal/store"
)

// What a logged-in person sees and may start.
//
//   - Residents: "phone" permissions from the credential queue (kind "phone"
//     in /iot/v1/access). They survive restarts, follow the room when the main
//     board is replaced and end with revoke_user like cards do.
//   - Staff without a key of their own: work orders an operator assigned to
//     their number. They live in memory only, like tickets.
//
// Choosing an entry starts the same phone session a ticket would.

const (
	orderTTL     = 2 * time.Hour // how long an assigned order waits, by default
	maxOrderTTL  = 24 * time.Hour
	orderSession = 10 * time.Minute // for the work at the door, starts at each selection
	orderKept    = 24 * time.Hour   // finished orders stay on the operator's list
)

type workOrder struct {
	id      string
	p       *permission // shared with the open session: progress is kept here
	until   time.Time
	created time.Time
	ended   time.Time
	state   string // "" while open
}

func (o *workOrder) status(fl *fleet.Fleet, now time.Time) string {
	switch {
	case o.state != "":
		return o.state
	case !now.Before(o.until):
		return "expired"
	case !o.p.current(fl):
		return "changed"
	}
	return "active"
}

func (o *workOrder) view(status string) map[string]any {
	v := o.p.info()
	v["id"], v["valid_to"], v["user_id"], v["state"], v["created_at"], v["issued_by"] = o.id, o.until, o.p.user, status, o.created, o.p.issuer
	return v
}

func (p *permission) finished(now time.Time) {
	if p.order != nil {
		p.order.state, p.order.ended = "completed", now
	}
}

// assignable turns a checked permission into an order for one person.
func (a *iotAPI) assignable(w http.ResponseWriter, p *permission, until, now time.Time) bool {
	ok, err := a.st.IsBound(p.user)
	if err != nil {
		reply(w, nil, err)
		return false
	}
	if !ok || a.wx.AppID == "" {
		http.Error(w, "this user has not bound a WeChat account", 409)
		return false
	}
	if until.IsZero() {
		until = now.Add(orderTTL)
	}
	if until.After(now.Add(maxOrderTTL)) {
		http.Error(w, "an assigned order lasts 24 hours at most", 400)
		return false
	}
	p.order = &workOrder{id: rand.Text(), p: p, created: now, until: until}
	return true
}

func (a *iotAPI) assign(w http.ResponseWriter, p *permission) {
	now := time.Now().UTC()
	a.mu.Lock()
	defer a.mu.Unlock()
	a.gc(now)
	for _, o := range a.orders {
		// Two people must not each hold a destructive package for one board.
		if o.p.lock == p.lock && o.status(a.fl, now) == "active" {
			http.Error(w, "an open work order for this lock exists", 409)
			return
		}
	}
	a.orders[p.order.id] = p.order
	writeJSON(w, 201, map[string]any{"order_id": p.order.id, "valid_to": p.order.until})
}

func (a *iotAPI) orderList(w http.ResponseWriter, _ *http.Request) {
	now := time.Now()
	a.mu.Lock()
	defer a.mu.Unlock()
	a.gc(now)
	os := make([]*workOrder, 0, len(a.orders))
	for _, o := range a.orders {
		os = append(os, o)
	}
	slices.SortFunc(os, func(x, y *workOrder) int { return y.created.Compare(x.created) })
	out := make([]map[string]any, 0, len(os))
	for _, o := range os {
		out = append(out, o.view(o.status(a.fl, now)))
	}
	writeJSON(w, 200, out)
}

func (a *iotAPI) orderRevoke(w http.ResponseWriter, r *http.Request) {
	now := time.Now()
	a.mu.Lock()
	defer a.mu.Unlock()
	o := a.orders[r.PathValue("id")]
	if o == nil {
		http.NotFound(w, r)
		return
	}
	if o.busy(now) {
		// The lock may have executed it already; only the receipt tells.
		http.Error(w, "commands were handed to the phone, wait for its answer or two minutes", 409)
		return
	}
	if o.state == "" {
		o.state, o.ended = "revoked", now
		a.dropOrder(o)
	}
	note(r, fmt.Sprintf("user %d %s %s", o.p.user, o.p.action, o.p.device.EUI))
	w.WriteHeader(204)
}

// busy: a package is on the phone and could still be executed.
func (o *workOrder) busy(now time.Time) bool {
	return o.state == "" && len(o.p.pending) > 0 && now.Before(o.p.deadline)
}

func (a *iotAPI) dropOrder(o *workOrder) {
	for k, p := range a.sessions {
		if p.order == o {
			delete(a.sessions, k)
		}
	}
}

func (a *iotAPI) dropAccount(k [32]byte) {
	delete(a.accounts, k)
	for s, p := range a.sessions {
		if p.account == k {
			delete(a.sessions, s)
		}
	}
}

func (a *iotAPI) gcAccounts(now time.Time) {
	for k, c := range a.codes {
		if !now.Before(c.until) {
			delete(a.codes, k)
		}
	}
	for k, acc := range a.accounts {
		if !now.Before(acc.until) {
			a.dropAccount(k)
		}
	}
	for k, o := range a.orders {
		end := o.ended
		if end.IsZero() {
			end = o.until
		}
		if now.After(end.Add(orderKept)) {
			delete(a.orders, k)
		}
	}
}

// permitted repeats the check on every request of a logged-in session, so a
// revocation counts at once. Tickets and staff keys have their own rules.
func (a *iotAPI) permitted(p *permission, now time.Time) bool {
	if p.account == ([32]byte{}) {
		return true
	}
	acc, ok := a.accounts[p.account]
	if !ok || acc.user != p.user || !now.Before(acc.until) {
		return false
	}
	if p.order != nil {
		return p.order.state == ""
	}
	gs, err := a.st.Access.Phones(p.user, p.lock)
	if err != nil || len(gs) != 1 || gs[0].Role != p.role || gs[0].Gen != generation(p.device) {
		return false
	}
	if gs[0].Until.Before(p.until) {
		p.until = gs[0].Until
	}
	return true
}

// doors turns one stored permission into entries of the phone's list. A
// warden may also read the state without opening.
func (a *iotAPI) doors(g store.Grant) map[string]*permission {
	d, _, ok := a.fl.Device(g.Lock)
	limits, known := accessLimits[g.Role]
	if !ok || !known || d.State != fleet.StateBound || d.Building == "" || generation(d) != g.Gen {
		return nil // not in use yet, or no longer that installation
	}
	p := &permission{device: d, lock: g.Lock, user: g.User, role: g.Role, action: "open", until: g.Until, keyTTL: limits.key, issuer: "wechat"}
	out := map[string]*permission{d.EUI: p}
	if g.Role == "warden" {
		q := *p
		q.action = "status"
		out[d.EUI+":status"] = &q
	}
	return out
}

func (a *iotAPI) accountAction(w http.ResponseWriter, r *http.Request) {
	var b struct {
		ID string `json:"id"`
	}
	if !strictBody(w, r, &b) {
		return
	}
	raw, _ := strings.CutPrefix(r.Header.Get("Authorization"), "Bearer ")
	k := tokenHash(raw)
	var done []store.Audit
	defer func() { a.auditAll(done) }() // after a.mu
	a.mu.Lock()
	defer a.mu.Unlock()
	now := time.Now().UTC()
	a.gc(now)
	acc, ok := a.accounts[k]
	if !ok || !now.Before(acc.until) {
		http.Error(w, "login expired", 401)
		return
	}
	switch r.URL.Path {
	case "/mobile/v1/logout":
		a.dropAccount(k)
		w.WriteHeader(204)
	case "/mobile/v1/grants":
		a.grantList(w, acc.user, now)
	case "/mobile/v1/select":
		if p := a.pick(w, k, acc, b.ID, now); p != nil {
			token := rand.Text()
			a.sessions[tokenHash(token)] = p
			done = append(done, p.entry(r, "session "+p.action))
			out := p.info()
			out["session"] = token
			writeJSON(w, 200, out)
		}
	}
}

func (a *iotAPI) grantList(w http.ResponseWriter, user uint32, now time.Time) {
	rows := []map[string]any{}
	for _, o := range a.orders {
		if o.p.user == user && o.status(a.fl, now) == "active" {
			rows = append(rows, o.view("active"))
		}
	}
	gs, err := a.st.Access.Phones(user, 0)
	if err != nil {
		reply(w, nil, err)
		return
	}
	for _, g := range gs {
		for id, p := range a.doors(g) {
			v := p.info()
			v["id"] = id
			rows = append(rows, v)
		}
	}
	// Work first, then by room; the same order each time.
	key := func(v map[string]any) string {
		tech := "1"
		if v["role"] == "technician" {
			tech = "0"
		}
		return tech + v["room"].(string) + "\x00" + v["id"].(string)
	}
	slices.SortFunc(rows, func(x, y map[string]any) int { return strings.Compare(key(x), key(y)) })
	writeJSON(w, 200, map[string]any{"grants": rows})
}

// pick starts a session for an entry of the list.
func (a *iotAPI) pick(w http.ResponseWriter, k [32]byte, acc account, id string, now time.Time) *permission {
	if o := a.orders[id]; o != nil && o.p.user == acc.user && o.status(a.fl, now) == "active" {
		if o.busy(now) {
			http.Error(w, "upload the pending receipts first", 409)
			return nil
		}
		a.dropOrder(o) // one phone at a time
		p := o.p
		p.account, p.until = k, now.Add(orderSession)
		if p.until.After(o.until) {
			p.until = o.until
		}
		if p.until.After(acc.until) {
			p.until = acc.until
		}
		p.field, p.proven, p.pending = fieldChallenge{}, time.Time{}, nil
		if p.spare != 0 && a.fl.KeepSpare(p.lock, p.spare, p.until) != nil {
			p.spare, p.spareProof = 0, [32]byte{} // taken meanwhile: verify another one
		}
		return p
	}
	lock, _, _ := strings.Cut(id, ":")
	e, _, err := fleet.ParseEUI(lock)
	if err != nil {
		http.Error(w, "not available any more", 409)
		return nil
	}
	gs, err := a.st.Access.Phones(acc.user, e)
	if err != nil {
		reply(w, nil, err)
		return nil
	}
	for _, g := range gs {
		p := a.doors(g)[id]
		if p == nil {
			continue
		}
		p.account = k
		if limit := now.Add(accessLimits[p.role].session); p.until.After(limit) {
			p.until = limit
		}
		if p.until.After(acc.until) {
			p.until = acc.until
		}
		for s, old := range a.sessions {
			if old.account == k && old.order == nil && old.lock == p.lock && old.action == p.action {
				delete(a.sessions, s)
			}
		}
		return p
	}
	http.Error(w, "not available any more", 409)
	return nil
}
