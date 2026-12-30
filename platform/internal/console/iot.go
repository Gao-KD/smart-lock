// The on-premise listener is an allow-list. Never mount the simulator handler
// here: it also has unauthenticated key, raw command and factory-reset routes.
package console

import (
	"crypto/rand"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net/http"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/ble"
	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
	"github.com/Gao-KD/smart-lock/platform/internal/store"
)

type iotAPI struct {
	c  *Console
	fl *fleet.Fleet
	st *store.Store

	partner, operator string
	wx                WeChatConfig

	mu sync.Mutex
	// Only digests are retained for bearer credentials.
	tickets  map[[32]byte]*permission
	sessions map[[32]byte]*permission
	receipts map[[32]byte]confirmation
	staff    map[string]fieldChallenge // actor and lock
	remote   map[uint32]remoteOpen     // unlock commands without an answer yet
	accounts map[[32]byte]account      // people logged in with WeChat
	codes    map[[32]byte]bindingCode  // shown on a phone that is not bound yet
	orders   map[string]*workOrder     // handed to a person instead of a ticket
	logins   chan struct{}
	nextGC   time.Time

	mux      http.Handler
	rollMu   sync.Mutex
	rollouts []*rollout
	hqMu     sync.Mutex
	hqAccess hqAccess
	hqWake   chan struct{} // report now
}
type remoteOpen struct {
	user  uint32
	until time.Time
}
type confirmation struct {
	until  time.Time
	result map[string]any
	job    uint64
}
type permission struct {
	device          fleet.Device
	lock, spare     uint64
	user            uint32
	action          string
	role            string
	field           fieldChallenge
	spares          []string
	spareProof      [32]byte
	redeemBy, until time.Time
	grants          []credentialRequest
	pending         []uint32
	deadline        time.Time

	issuer    string        // who ordered it
	keyTTL    time.Duration // longest life of one phone key
	dead      string        // replace: the old board cannot answer, and why
	keepPanel bool          // replace: only the board changes, sensor modules stay
	anySpare  bool          // replace: any free board of the stock, not a list
	proven    time.Time     // the board now in question proved itself; good until, once

	account [32]byte   // login this session belongs to, zero for tickets and staff keys
	order   *workOrder // named order, shares this permission
}

func (c *Console) IoTHandler(partner, operator string, wx WeChatConfig) (http.Handler, error) {
	if c.Reg.Fleet == nil || len(partner) < 32 || len(operator) < 32 || partner == operator || strings.TrimSpace(partner) != partner || strings.TrimSpace(operator) != operator {
		return nil, errors.New("IoT requires -fleet and distinct SL_IOT_TOKEN / SL_OPS_TOKEN (32+ characters)")
	}
	if c.Store == nil {
		return nil, errors.New("IoT requires a store")
	}
	if err := wx.check(c.Store); err != nil {
		return nil, err
	}
	a := &iotAPI{wx: wx, accounts: make(map[[32]byte]account), codes: make(map[[32]byte]bindingCode), orders: make(map[string]*workOrder), logins: make(chan struct{}, 32), hqWake: make(chan struct{}, 1), c: c, fl: c.Reg.Fleet, st: c.Store, partner: partner, operator: operator, tickets: make(map[[32]byte]*permission), sessions: make(map[[32]byte]*permission), receipts: make(map[[32]byte]confirmation), staff: make(map[string]fieldChallenge), remote: make(map[uint32]remoteOpen)}
	c.fleetOnly, c.iot = true, a
	a.recall()
	a.reconcile()

	mux := http.NewServeMux()
	a.mux = mux
	route := func(pattern string, h http.HandlerFunc, roles ...string) { mux.Handle(pattern, a.allow(h, roles...)) }
	// What an integrating system uses. An operator can do the same by hand.
	both := []string{rolePartner, roleOperator}
	remote := []string{rolePartner, roleOperator, roleHQ}
	route("GET /iot/v1/me", a.whoami, rolePartner, roleOperator, roleTech, roleInstaller)
	route("GET /iot/v1/locks", a.locks, both...)
	route("GET /iot/v1/locks/{lock}", a.device, both...)
	route("GET /iot/v1/gateways", a.gateways, both...)
	route("GET /iot/v1/buildings", a.buildingList, both...)
	route("POST /iot/v1/access", a.access, both...)
	route("GET /iot/v1/jobs", a.jobs, both...)
	route("GET /iot/v1/jobs/{id}", a.job, both...)
	route("GET /iot/v1/locks/{lock}/access", a.lockAccess, both...)
	route("POST /iot/v1/locks/{lock}/credentials", a.credential, both...)
	route("GET /iot/v1/events", a.events, both...)
	route("POST /iot/v1/locks/{lock}/unlock", a.unlock, remote...)
	route("GET /iot/v1/commands/{id}", a.command, remote...)
	route("POST /iot/v1/buildings/{building}/{action}", a.building, remote...)
	route("GET /iot/v1/operations/{id}", a.operation, remote...)
	route("POST /iot/v1/locks/{lock}/tickets", a.ticket, both...)
	route("DELETE /iot/v1/locks/{lock}/users/{user}/phone", a.revoke, both...)

	// Running the devices.
	route("POST /iot/v1/buildings", a.buildingAdd, roleOperator)
	route("PUT /iot/v1/buildings/{building}", a.buildingSet, roleOperator)
	route("DELETE /iot/v1/buildings/{building}", a.buildingDelete, roleOperator)
	route("POST /iot/v1/locks/{lock}/work-orders", a.ticket, roleOperator, roleTech, roleInstaller)
	route("POST /iot/v1/locks/{lock}/panel-replaced", a.panelReplaced, roleOperator)
	route("POST /iot/v1/locks/{lock}/config", a.config, roleOperator)
	route("GET /iot/v1/locks/{lock}/info", a.deviceInfo, roleOperator)
	route("POST /iot/v1/locks/{lock}/info", a.deviceInfo, roleOperator)
	route("GET /iot/v1/audit", a.auditList, roleOperator)
	route("GET /iot/v1/hq", a.hqStatus, roleOperator)
	route("POST /iot/v1/hq/access", a.hqDecide, roleOperator)
	route("DELETE /iot/v1/hq/access", a.hqRevoke, roleOperator)
	route("GET /iot/v1/rollouts", a.rolloutList, roleOperator)
	route("POST /iot/v1/rollouts", a.rolloutAdd, roleOperator)
	route("POST /iot/v1/rollouts/{id}/{action}", a.rolloutAct, roleOperator)
	route("GET /iot/v1/orders", a.orderList, roleOperator)
	route("DELETE /iot/v1/orders/{id}", a.orderRevoke, roleOperator)
	route("GET /iot/v1/bindings", a.bindingList, roleOperator)
	route("POST /iot/v1/bindings", a.bind, roleOperator)
	route("DELETE /iot/v1/bindings/{user}", a.unbind, roleOperator)
	route("GET /iot/v1/keys", a.keyList, roleOperator)
	route("POST /iot/v1/keys", a.keyCreate, roleOperator)
	route("DELETE /iot/v1/keys/{id}", a.keyDelete, roleOperator)
	devices := http.NewServeMux()
	c.RegisterFleet(devices, FleetOptions{ImportKey: c.FleetOpt.ImportKey})
	changed := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		devices.ServeHTTP(w, r)
		a.reconcile() // a board may have left its room
	})
	for _, p := range []string{"/api/fleet", "/api/fleet/", "POST /api/fleet/import"} {
		mux.Handle(p, a.allow(devices, roleOperator))
	}
	mux.Handle("DELETE /api/fleet/devices/{code}", a.allow(changed, roleOperator))
	mux.Handle("POST /api/fleet/assign", a.allow(noteBody(devices), roleOperator))
	mux.Handle("POST /api/fleet/install", a.allow(noteBody(changed), roleOperator, roleTech, roleInstaller))
	route("GET /api/fleet/devices/{code}", a.lookup, roleOperator, roleTech, roleInstaller)
	ota := http.NewServeMux()
	c.registerOTA(ota)
	mux.Handle("/api/ota/images", a.allow(ota, roleOperator))
	mux.Handle("/api/locks/{lock}/ota", a.allow(noteBody(ota), roleOperator))
	mux.Handle("/api/locks/{lock}/ota/abort", a.allow(ota, roleOperator))

	// Staff at the door, with their own key in the mini program. The indoor
	// button and the board's own key say which lock it is, not a label.
	crew := []string{roleOperator, roleTech, roleInstaller}
	route("GET /mobile/v1/staff/me", a.whoami, crew...)
	route("GET /mobile/v1/staff/rooms", a.staffRooms, crew...)
	route("GET /mobile/v1/staff/buildings", a.staffBuildings, crew...)
	route("POST /mobile/v1/staff/boards", a.staffBoards, crew...)
	route("POST /mobile/v1/staff/field", a.staffField, crew...)
	route("POST /mobile/v1/staff/install", a.staffInstall, crew...)
	route("POST /mobile/v1/staff/locks/{lock}/work-orders", a.staffOrder, crew...)

	route("POST /mobile/v1/staff/locks/{lock}/panel-replaced", a.panelReplaced, roleOperator, roleTech)

	// Residents, and staff without a key of their own, log in with WeChat.
	mux.HandleFunc("POST /mobile/v1/login", a.login)
	for _, p := range []string{"grants", "select", "logout"} {
		mux.HandleFunc("POST /mobile/v1/"+p, a.accountAction)
	}
	mux.HandleFunc("POST /mobile/v1/exchange", a.exchange)
	mux.HandleFunc("POST /mobile/v1/key", a.mobile)
	mux.HandleFunc("POST /mobile/v1/time", a.mobile)
	mux.HandleFunc("POST /mobile/v1/status", a.mobile)
	mux.HandleFunc("POST /mobile/v1/field", a.mobile)
	mux.HandleFunc("POST /mobile/v1/prepare", a.mobile)
	mux.HandleFunc("POST /mobile/v1/package", a.mobile)
	mux.HandleFunc("POST /mobile/v1/receipts", a.mobile)

	// The pages hold no data; they ask for a key and use the API above.
	page := func(name string) http.HandlerFunc {
		return func(w http.ResponseWriter, r *http.Request) {
			w.Header().Set("Content-Security-Policy", "default-src 'self'; script-src 'self' 'unsafe-inline'; style-src 'self' 'unsafe-inline'; img-src 'self' data: blob:; media-src 'self' blob:; frame-ancestors 'none'")
			w.Header().Set("Referrer-Policy", "no-referrer")
			http.ServeFileFS(w, r, static, "static/"+name)
		}
	}
	mux.HandleFunc("GET /{$}", page("ops.html"))
	mux.Handle("GET /ops/", http.RedirectHandler("/", http.StatusFound)) // older bookmark
	mux.HandleFunc("GET /install.html", page("install.html"))
	mux.HandleFunc("GET /vendor/jsQR.js", page("vendor/jsQR.js"))
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Cache-Control", "no-store")
		w.Header().Set("X-Content-Type-Options", "nosniff")
		switch r.URL.Path {
		case "/api/fleet/import":
		case "/api/ota/images":
			r.Body = http.MaxBytesReader(w, r.Body, otaMaxImage+1)
		case "/iot/v1/access":
			r.Body = http.MaxBytesReader(w, r.Body, 4<<20)
		default:
			limit := int64(16 << 10)
			if strings.HasPrefix(r.URL.Path, "/iot/v1/buildings") {
				limit = 128 << 10 // a thousand rooms
			}
			r.Body = http.MaxBytesReader(w, r.Body, limit)
		}
		mux.ServeHTTP(w, r)
	}), nil
}

// recall loads what earlier runs stored about each lock's log and link.
func (a *iotAPI) recall() {
	if err := a.st.Firmware(func(eui uint64, version string) {
		a.c.ops.mu.Lock()
		a.c.ops.device(eui).FwVer = version
		a.c.ops.mu.Unlock()
	}); err != nil {
		log.Printf("iot store: %v", err)
	}
	if err := a.recallOTA(); err != nil {
		log.Printf("iot store: %v", err)
	}
	for _, d := range a.fl.List(fleet.KindLock, "") {
		e, _, err := fleet.ParseEUI(d.EUI)
		if err != nil || d.Building == "" {
			continue
		}
		seqs, last, err := a.st.LockHistory(e, d.InstalledAt, 3*lockLogWindow)
		if err != nil {
			log.Printf("iot store: %v", err)
			return
		}
		gw, up, err := a.st.LastLink(e, d.InstalledAt)
		if err != nil {
			log.Printf("iot store: %v", err)
			return
		}
		a.c.mu.Lock()
		if l := a.c.locks[e]; l != nil {
			l.stored = make(map[uint32]bool, len(seqs))
			for _, s := range seqs {
				l.stored[s] = true
			}
			if l.LastSeen.IsZero() {
				l.LastSeen = last
			}
			// The lock may well sit on its backup gateway. This is only the
			// best guess (linkKnown stays false) until a gateway reports.
			if gw != "" && a.fl.Listed(e, gw) {
				l.Gateway, l.LinkUp = gw, up
				a.c.Reg.Routes.Set(e, gw)
			}
		}
		a.c.mu.Unlock()
	}
}

func strictBody(w http.ResponseWriter, r *http.Request, dst any) bool {
	dec := json.NewDecoder(r.Body)
	dec.DisallowUnknownFields()
	if dec.Decode(dst) != nil || dec.Decode(new(any)) != io.EOF {
		http.Error(w, "invalid JSON", 400)
		return false
	}
	return true
}

func (a *iotAPI) target(w http.ResponseWriter, r *http.Request) (uint64, fleet.Device, bool) {
	return a.board(w, r, false)
}

// board is target that also finds a retired board (it is in no room).
func (a *iotAPI) board(w http.ResponseWriter, r *http.Request, retired bool) (uint64, fleet.Device, bool) {
	e, _, err := fleet.ParseEUI(r.PathValue("lock"))
	d, _, ok := a.fl.Device(e)
	if err != nil || !ok || d.Kind != fleet.KindLock || d.Building == "" && !(retired && d.State == fleet.StateRetired) || r.PathValue("lock") != d.EUI {
		http.Error(w, "installed lock required", 404)
		return 0, fleet.Device{}, false
	}
	return e, d, true
}
func (a *iotAPI) gc(now time.Time) {
	if now.Before(a.nextGC) {
		return
	}
	a.nextGC = now.Add(time.Minute)
	a.gcAccounts(now)
	for k, r := range a.receipts {
		if !now.Before(r.until) {
			delete(a.receipts, k)
		}
	}
	for k, f := range a.staff {
		if !now.Before(f.until) {
			delete(a.staff, k)
		}
	}
	for k, o := range a.remote {
		if !now.Before(o.until) {
			delete(a.remote, k)
		}
	}
	for k, t := range a.tickets {
		if !now.Before(t.redeemBy) {
			delete(a.tickets, k)
		}
	}
	for k, s := range a.sessions {
		if !now.Before(s.until) {
			delete(a.sessions, k)
		}
	}
}

func (a *iotAPI) drop(lock uint64, user uint32, revokeGrants bool) {
	for _, set := range []map[[32]byte]*permission{a.tickets, a.sessions} {
		for k, p := range set {
			if p.lock != lock {
				continue
			}
			for _, grant := range p.grants {
				if revokeGrants && grant.User == user {
					delete(set, k)
					break
				}
			}
			if (p.action == "open" || p.action == "status") && p.user == user {
				delete(set, k)
			}
		}
	}
}
func (a *iotAPI) revoke(w http.ResponseWriter, r *http.Request) {
	lock, _, ok := a.target(w, r)
	if !ok {
		return
	}
	user, err := strconv.ParseUint(r.PathValue("user"), 10, 32)
	if err != nil || user == 0 {
		http.Error(w, "invalid user", 400)
		return
	}
	// The stored permission first, or the phone could just ask again.
	gs, err := a.st.Access.Phones(uint32(user), lock)
	if err == nil && len(gs) > 0 {
		_, err = a.st.Access.Submit(caller(r).Name, "phone-revoke", "", [32]byte{}, []store.Change{{Lock: lock, Gen: gs[0].Gen, Action: store.ActRevoke,
			User: uint32(user), Kind: store.KindPhone, Value: binary.LittleEndian.AppendUint32(nil, uint32(user))}}, a.describe)
	}
	if err != nil {
		log.Printf("iot store: %v", err)
		http.Error(w, "not revoked, repeat", 503)
		return
	}
	a.mu.Lock()
	a.drop(lock, uint32(user), false)
	a.mu.Unlock()
	w.WriteHeader(204)
}

func tokenHash(t string) [32]byte { return sha256.Sum256([]byte(t)) }
func (a *iotAPI) ticket(w http.ResponseWriter, r *http.Request) {
	t := a.grant(w, r, false)
	if t == nil {
		return
	}
	if t.order != nil {
		a.assign(w, t)
		return
	}
	code := rand.Text()
	a.mu.Lock()
	a.gc(time.Now())
	a.tickets[tokenHash(code)] = t
	a.mu.Unlock()
	writeJSON(w, 201, map[string]any{"ticket": code, "redeem_by": t.redeemBy, "valid_to": t.until})
}

// grant checks a request for phone access or a work order. staff: the person
// holding the key does it now, there is no user number.
func (a *iotAPI) grant(w http.ResponseWriter, r *http.Request, staff bool) *permission {
	order := strings.HasSuffix(r.Pattern, "/work-orders")
	lock, d, ok := a.board(w, r, order)
	if !ok {
		return nil
	}
	var body struct {
		User        uint32              `json:"user_id"`
		Action      string              `json:"action"`
		Until       time.Time           `json:"valid_to"`
		Role        string              `json:"role"`
		Spares      []string            `json:"spares"`
		Replacement string              `json:"replacement"`
		Grants      []credentialRequest `json:"grants"`
		// The integrating system may shorten the ceilings of this platform.
		SessionS int `json:"session_s"`
		KeyS     int `json:"key_s"`
		// Replacing a main board: the old one cannot answer any more (with
		// the reason), and whether its front panel stays on the door.
		OldDead   bool   `json:"old_dead"`
		Reason    string `json:"reason"`
		KeepPanel bool   `json:"keep_panel"`
		// Put the order on this person's list in the mini program instead of
		// returning a ticket. They must have bound their WeChat account.
		Assign bool `json:"assign"`
	}
	if !strictBody(w, r, &body) {
		return nil
	}
	now := time.Now().UTC()
	t := &permission{device: d, lock: lock, user: body.User, action: body.Action, until: now.Add(10 * time.Minute), redeemBy: now.Add(2 * time.Minute)}
	t.role, t.issuer = body.Role, caller(r).Name
	if body.SessionS < 0 || body.KeyS < 0 || (order && body.SessionS+body.KeyS != 0) ||
		body.Assign && (!order || staff) || body.Action != "replace" && (body.OldDead || body.KeepPanel || body.Reason != "") {
		http.Error(w, "invalid scope", 400)
		return nil
	}
	if (t.user == 0) != staff || body.Action != "replace" && (body.Replacement != "" || body.Spares != nil) || body.Action != "sync" && body.Grants != nil {
		http.Error(w, "invalid scope", 400)
		return nil
	}
	if !order {
		if t.role == "" {
			t.role = "student"
		}
		limits, allowed := accessLimits[t.role]
		if !allowed || (t.action != "" && !(t.role == "warden" && t.action == "status")) {
			http.Error(w, "invalid school role or operation", 403)
			return nil
		}
		if d.State != fleet.StateBound || body.Until.Unix() <= now.Unix() {
			http.Error(w, "resident needs an active lock and valid_to", 409)
			return nil
		}
		if t.action == "" {
			t.action = "open"
		}
		t.until, t.keyTTL = body.Until, limits.key
		if body.KeyS > 0 {
			t.keyTTL = min(t.keyTTL, time.Duration(body.KeyS)*time.Second)
		}
		if body.SessionS > 0 {
			limits.session = min(limits.session, time.Duration(body.SessionS)*time.Second)
		}
		if limit := now.Add(limits.session); t.until.After(limit) {
			t.until = limit
		}
	} else {
		if t.role == "" {
			t.role = "technician"
		}
		if t.role != "technician" {
			http.Error(w, "technician grant required", 403)
			return nil
		}
		role := caller(r).Role
		if role == roleInstaller && t.action != "activate" && t.action != "inspect" || role == roleTech && t.action == "sync" {
			http.Error(w, "not allowed for this key", 403)
			return nil
		}
		if d.State == fleet.StateRetired && t.action != "unbind" {
			http.Error(w, "retired board: only unbind (wipe) is possible", 409)
			return nil
		}
		if !body.Until.IsZero() {
			if !body.Until.After(now) {
				http.Error(w, "expired work order", 400)
				return nil
			}
			if body.Until.Before(t.until) {
				t.until = body.Until
			}
		}
		if body.Assign && !a.assignable(w, t, body.Until, now) {
			return nil
		}
		switch t.action {
		case "inspect":
		case "sync":
			if d.State != fleet.StateBound || d.PhoneOnly || d.Primary == "" {
				http.Error(w, "bound gateway required", 409)
				return nil
			}
			t.grants = body.Grants
			if _, err := t.syncItems(now); err != nil {
				http.Error(w, err.Error(), 400)
				return nil
			}
		case "activate":
			if !awaitingActivation(d) {
				http.Error(w, "not awaiting activation", 409)
				return nil
			}
		case "unbind", "replace":
			if d.State != fleet.StateBound && !body.OldDead && !(t.action == "unbind" && d.State == fleet.StateRetired) {
				http.Error(w, "not bound", 409)
				return nil
			}
			if t.action == "replace" {
				t.keepPanel = body.KeepPanel
				if t.dead = strings.TrimSpace(body.Reason); body.OldDead != (t.dead != "") || len(t.dead) > 200 {
					http.Error(w, errRetire.Error(), 400)
					return nil
				}
				if body.Replacement == "" && body.Spares == nil {
					t.anySpare = true // the technician presses the button of the one they brought
				} else if body.Replacement != "" && body.Spares == nil {
					body.Spares = []string{body.Replacement}
				} else if body.Replacement != "" || len(body.Spares) < 1 || len(body.Spares) > 16 {
					http.Error(w, "replacement, 1-16 spares, or neither for any free board", 400)
					return nil
				}
				seen := map[string]bool{}
				for _, id := range body.Spares {
					spare, _, err := fleet.ParseEUI(id)
					x, _, found := a.fl.Device(spare)
					if err != nil || !found || x.EUI != id || x.Kind != fleet.KindLock || x.State != fleet.StateRegistered || x.HeldUntil.After(now) || seen[id] {
						http.Error(w, "registered free spare required", 409)
						return nil
					}
					seen[id] = true
				}
				t.spares = body.Spares
			}
		default:
			http.Error(w, "unknown work order", 400)
			return nil
		}
	}
	if t.redeemBy.After(t.until) {
		t.redeemBy = t.until
	}
	note(r, strings.TrimSpace(fmt.Sprintf("user %d %s %s", t.user, t.action, t.dead)))
	return t
}
func awaitingActivation(d fleet.Device) bool {
	return d.PhoneOnly && d.State == fleet.StateInstalled || !d.PhoneOnly && d.State == fleet.StateAssigned && d.Primary != ""
}
func (p *permission) current(fl *fleet.Fleet) bool {
	d, _, ok := fl.Device(p.lock)
	old := p.device
	return ok && d.State == old.State && d.Building == old.Building && d.Room == old.Room && d.Primary == old.Primary && d.Backup == old.Backup && d.PhoneOnly == old.PhoneOnly && d.InstalledAt.Equal(old.InstalledAt) && d.BoundAt.Equal(old.BoundAt)
}
func (p *permission) info() map[string]any {
	d := p.device
	room := d.Building + " · " + d.Room
	if d.State == fleet.StateRetired {
		room = "停用主板"
	}
	out := map[string]any{"role": p.role, "action": p.action, "lock": d.EUI, "room": room, "phone_only": d.PhoneOnly, "valid_to": p.until}
	if p.action == "sync" {
		out["count"] = len(p.grants)
	}
	if p.action == "replace" && p.spare != 0 {
		out["prepared"] = fmt.Sprintf("%016x", p.spare)
	}
	if p.action == "replace" {
		out["spares"], out["any_spare"], out["old_dead"] = p.spares, p.anySpare, p.dead != ""
	}
	return out
}
func (a *iotAPI) exchange(w http.ResponseWriter, r *http.Request) {
	var b struct {
		Ticket string `json:"ticket"`
	}
	if !strictBody(w, r, &b) {
		return
	}
	k := tokenHash(b.Ticket)
	var done []store.Audit
	defer func() { a.auditAll(done) }() // after a.mu: storage may be slow
	a.mu.Lock()
	defer a.mu.Unlock()
	a.gc(time.Now())
	p := a.tickets[k]
	delete(a.tickets, k)
	if p == nil || !time.Now().Before(p.redeemBy) || !p.current(a.fl) {
		http.Error(w, "ticket invalid", 401)
		return
	}
	token := rand.Text()
	a.sessions[tokenHash(token)] = p
	done = append(done, p.entry(r, "session "+p.action))
	out := p.info()
	out["session"] = token
	writeJSON(w, 200, out)
}

func (a *iotAPI) mobile(w http.ResponseWriter, r *http.Request) {
	var b struct {
		Lock  string   `json:"lock"`
		Relay []string `json:"relay_up"`
		Proof string   `json:"proof"`
		Nonce string   `json:"nonce"`
	}
	if !strictBody(w, r, &b) {
		return
	}
	raw, ok := strings.CutPrefix(r.Header.Get("Authorization"), "Bearer ")
	k := tokenHash(raw)
	var done []store.Audit
	defer func() { a.auditAll(done) }()
	a.mu.Lock()
	defer a.mu.Unlock()
	now := time.Now().UTC()
	// If the HTTP response was lost after commit, acknowledge only the exact
	// prior submission. Never run FinishService twice or reissue a session.
	var receiptID [32]byte
	if ok && r.URL.Path == "/mobile/v1/receipts" {
		input, _ := json.Marshal(b)
		receiptID = sha256.Sum256(append(k[:], input...))
		if cached, found := a.receipts[receiptID]; found && now.Before(cached.until) {
			writeJSON(w, 200, a.progress(cached))
			return
		}
	}
	p := a.sessions[k]
	if !ok || p == nil || !now.Before(p.until) || !p.current(a.fl) || !a.permitted(p, now) {
		delete(a.sessions, k)
		http.Error(w, "session expired or device changed", 401)
		return
	}
	if p.role == "technician" {
		switch r.URL.Path {
		case "/mobile/v1/field":
			a.challenge(w, p, b.Lock, now)
			return
		case "/mobile/v1/prepare":
			if before := p.device; a.prepareSpare(w, p, b.Lock, b.Proof, now) {
				done = append(done, p.entry(r, "replaced dead board "+before.EUI+": "+p.dead))
			}
			return
		}
	}
	if p.device.EUI != b.Lock {
		http.Error(w, "outside scope", 403)
		return
	}
	if p.role == "warden" && p.action == "status" && r.URL.Path == "/mobile/v1/status" {
		l, _ := a.c.Lock(p.lock)
		writeJSON(w, 200, map[string]any{"lock": b.Lock, "phone_only": p.device.PhoneOnly, "last_seen": l.LastSeen, "battery_mv": l.BatteryMV, "link_up": l.LinkUp})
		return
	}
	open := p.action == "open" && r.URL.Path == "/mobile/v1/key"
	service := p.role == "technician" && (r.URL.Path == "/mobile/v1/package" || r.URL.Path == "/mobile/v1/receipts")
	clock := (p.action == "open" || p.role == "technician") && r.URL.Path == "/mobile/v1/time"
	if !open && !service && !clock {
		http.Error(w, "outside scope", 403)
		return
	}
	appKey, ok := a.fl.AppKey(p.lock)
	if !ok {
		http.Error(w, "device key unavailable", 503)
		return
	}
	if clock {
		// Good for one connection of this lock only: the lock chose the nonce.
		nonce, err := hex.DecodeString(b.Nonce)
		if err != nil || len(nonce) != ble.PhNonceLen {
			http.Error(w, "nonce", 400)
			return
		}
		done = append(done, p.entry(r, "signed the time"))
		writeJSON(w, 200, map[string]string{"lock": b.Lock, "time": hex.EncodeToString(ble.PhoneTime(appKey, p.lock, nonce, now))})
		return
	}
	if r.URL.Path == "/mobile/v1/receipts" {
		out := map[string]any{"completed": true}
		if err := p.verify(appKey, b.Relay, now, out); err != nil {
			http.Error(w, err.Error(), 409)
			return
		}
		if p.action == "sync" {
			items, err := p.syncItems(now)
			if err != nil {
				http.Error(w, err.Error(), 409)
				return
			}
			cs, bad := a.changes(items, now)
			if len(bad) > 0 {
				http.Error(w, bad[0].Error, 409)
				return
			}
			// Stored before the answer: repeated uploads only read progress.
			id, err := a.st.Access.Submit(p.issuer, "field-sync", hex.EncodeToString(receiptID[:]), receiptID, cs, a.describe)
			if err != nil {
				http.Error(w, "not stored, upload again", 503)
				return
			}
			p.finished(now)
			delete(a.sessions, k)
			cached := confirmation{until: p.until, job: id}
			a.receipts[receiptID] = cached
			done = append(done, p.entry(r, fmt.Sprintf("field sync, job %d", id)))
			writeJSON(w, 200, a.progress(cached))
			return
		}
		if p.action != "inspect" {
			d, err := a.fl.FinishService(p.device, p.action, p.spare)
			if err != nil {
				http.Error(w, "registry not updated, inspect device", 409)
				return
			}
			switch p.action {
			case "activate":
				a.deviceEvent(d, "bound", nil)
				a.st.Access.Seen(p.lock)
			case "unbind":
				if err := a.st.Access.Drop(p.lock, a.describe); err != nil {
					log.Printf("iot queue: %v", err)
				}
				a.deviceEvent(p.device, "removed", nil)
			}
			if p.action == "replace" {
				a.moved(p, d)
				out = p.info()
				out["completed"] = false
			}
		}
		if out["completed"] == true {
			p.finished(now)
			delete(a.sessions, k)
		}
		a.receipts[receiptID] = confirmation{until: p.until, result: out}
		done = append(done, p.entry(r, "lock confirmed on "+b.Lock))
		writeJSON(w, 200, out)
		return
	}
	if p.action != "open" && len(p.pending) != 0 && now.Before(p.deadline) {
		http.Error(w, "package already issued, upload receipts first", 409)
		return
	}
	if service && !a.checkPackage(p, appKey, b.Proof, now) {
		http.Error(w, "verify the board at the door first", 409)
		return
	}
	pkg, err := p.issue(a.fl, appKey, now)
	if err != nil {
		http.Error(w, err.Error(), 409)
		return
	}
	done = append(done, p.entry(r, "issued "+p.action))
	writeJSON(w, 200, pkg)
}

// moved continues a replacement on the new board.
func (a *iotAPI) moved(p *permission, d fleet.Device) {
	old := p.lock
	a.boardReplaced(old, d, p.issuer, p.keepPanel)
	a.deviceEvent(d, "board_replaced", map[string]any{"old_lock": p.device.EUI, "old_dead": p.dead != "", "reason": p.dead})
	p.lock, p.device, p.action, p.spare = p.spare, d, "activate", 0
	p.pending, p.spares = nil, nil
	p.field, p.proven = fieldChallenge{}, time.Time{}
	a.c.ensureFleetLock(p.lock)
}

// entry is the audit line of a step done with a ticket.
func (p *permission) entry(r *http.Request, text string) store.Audit {
	return store.Audit{Actor: fmt.Sprintf("user %d (%s)", p.user, p.issuer), Role: p.role, Method: r.Method,
		Path: r.URL.Path + " " + p.device.EUI, Status: 200, Note: text}
}

func (a *iotAPI) auditAll(es []store.Audit) {
	for _, e := range es {
		a.audit(e)
	}
}

// Only the operator backend supplies the grants. The phone sees a count
// and proves proximity with a verified status response before dispatch.
func (p *permission) syncItems(now time.Time) ([]accessItem, error) {
	if len(p.grants) < 1 || len(p.grants) > 8 {
		return nil, errors.New("sync needs 1 to 8 grants")
	}
	var out []accessItem
	seen := make(map[string]bool)
	for _, g := range p.grants {
		c, err := g.change(now)
		if err != nil || c.Action != store.ActGrant {
			return nil, errors.New("invalid or expired grant")
		}
		if id := g.Kind + ":" + string(c.Value); seen[id] {
			return nil, errors.New("duplicate credential")
		} else {
			seen[id] = true
		}
		out = append(out, accessItem{Lock: p.device.EUI, credentialRequest: g})
	}
	return out, nil
}

func (a *iotAPI) progress(c confirmation) map[string]any {
	if c.job == 0 {
		return c.result
	}
	st, ok, err := a.st.Access.Job(c.job, nil)
	status := "pending"
	switch {
	case !ok || err != nil:
		status = "uncertain"
	case st.OK:
		status = "ok"
	case st.Done:
		status = "uncertain"
	}
	return map[string]any{"completed": status == "ok", "sync": status, "confirmed": st.Counts[store.OpOK], "total": st.Total, "job_id": c.job}
}

// AcceptGateway rejects simulator identities and unassigned routes on the
// IoT listener. Broker ACLs must separately authenticate the topic owner.
func (c *Console) AcceptGateway(gw, kind string, b []byte) bool {
	fl := c.Reg.Fleet
	d, ok := fl.Gateway(gw)
	if !ok || d.State != fleet.StateInstalled {
		return false
	}
	switch kind {
	case "up/status":
		return true
	case "up/ack":
		var a ackMsg
		if json.Unmarshal(b, &a) != nil {
			return false
		}
		rec, ok := c.Svc.Record(a.MsgID)
		return ok && rec.Gateway == gw
	case "up/result", "up/event", "up/link", "up/ota":
		var u struct {
			Lock  string `json:"lock_eui"`
			State string `json:"state"`
		}
		if json.Unmarshal(b, &u) != nil {
			return false
		}
		e, err := strconv.ParseUint(u.Lock, 16, 64)
		if err != nil {
			return false
		}
		if kind == "up/link" && u.State == "unbound" {
			return fl.HasLock(e)
		}
		return fl.Listed(e, gw)
	}
	return false
}
