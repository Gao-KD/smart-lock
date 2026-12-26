// The on-premise listener is an allow-list. Never mount the simulator handler
// here: it also has unauthenticated key, raw command and factory-reset routes.
package console

import (
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/binary"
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

	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/platform/internal/dispatch"
	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
)

type iotAPI struct {
	accessRuntime
	c  *Console
	fl *fleet.Fleet
	mu sync.Mutex
	// Only digests are retained for bearer credentials.
	tickets  map[[32]byte]*permission
	sessions map[[32]byte]*permission
	requests map[string]submitted
	receipts map[[32]byte]confirmation
	nextGC   time.Time
}
type confirmation struct {
	until    time.Time
	result   map[string]any
	commands []uint32
}
type submitted struct {
	digest [32]byte
	msg    uint32
	until  time.Time
}
type permission struct {
	grantID         string
	account         [32]byte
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
}

func protected(secret string, h http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if subtle.ConstantTimeCompare([]byte(r.Header.Get("Authorization")), []byte("Bearer "+secret)) != 1 {
			http.Error(w, "unauthorized", 401)
			return
		}
		h.ServeHTTP(w, r)
	})
}

func (c *Console) IoTHandler(partner, operator string, wx WeChatConfig) (http.Handler, error) {
	if c.Reg.Fleet == nil || len(partner) < 32 || len(operator) < 32 || partner == operator || strings.TrimSpace(partner) != partner || strings.TrimSpace(operator) != operator {
		return nil, errors.New("IoT requires -fleet and distinct SL_IOT_TOKEN / SL_OPS_TOKEN (32+ characters)")
	}
	a := &iotAPI{c: c, fl: c.Reg.Fleet, tickets: make(map[[32]byte]*permission), sessions: make(map[[32]byte]*permission), requests: make(map[string]submitted), receipts: make(map[[32]byte]confirmation)}
	if err := a.initAccess(wx); err != nil {
		return nil, err
	}
	c.fleetOnly = true
	mux := http.NewServeMux()
	registerIoTUI(mux)
	a.registerAccess(mux, partner, operator)
	devices := http.NewServeMux()
	c.RegisterFleet(devices, FleetOptions{ImportKey: c.FleetOpt.ImportKey})
	for _, p := range []string{"/api/fleet", "/api/fleet/"} {
		mux.Handle(p, protected(operator, devices))
	}
	partnerRoute := func(pattern string, h http.HandlerFunc) { mux.Handle(pattern, protected(partner, h)) }
	partnerRoute("POST /iot/v1/locks/{lock}/credentials", a.credential)
	partnerRoute("GET /iot/v1/commands/{id}", a.command)
	partnerRoute("GET /iot/v1/locks/{lock}", a.device)

	partnerRoute("DELETE /iot/v1/locks/{lock}/users/{user}/phone", a.revoke)
	if wx.AppID == "" {
		partnerRoute("POST /iot/v1/locks/{lock}/tickets", a.ticket)
		mux.Handle("POST /iot/v1/locks/{lock}/work-orders", protected(operator, http.HandlerFunc(a.ticket)))
		mux.HandleFunc("POST /mobile/v1/exchange", a.exchange)
	}
	mux.HandleFunc("POST /mobile/v1/key", a.mobile)
	mux.HandleFunc("POST /mobile/v1/status", a.mobile)
	mux.HandleFunc("POST /mobile/v1/field", a.mobile)
	mux.HandleFunc("POST /mobile/v1/prepare", a.mobile)
	mux.HandleFunc("POST /mobile/v1/package", a.mobile)
	mux.HandleFunc("POST /mobile/v1/receipts", a.mobile)
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Cache-Control", "no-store")
		w.Header().Set("X-Content-Type-Options", "nosniff")
		if r.URL.Path != "/api/fleet/import" {
			r.Body = http.MaxBytesReader(w, r.Body, 16<<10)
		}
		mux.ServeHTTP(w, r)
	}), nil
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
	return a.installed(w, r.PathValue("lock"))
}
func (a *iotAPI) installed(w http.ResponseWriter, id string) (uint64, fleet.Device, bool) {
	e, _, err := fleet.ParseEUI(id)
	d, _, ok := a.fl.Device(e)
	if err != nil || !ok || d.Kind != fleet.KindLock || d.Building == "" || id != d.EUI {
		http.Error(w, "installed lock required", 404)
		return 0, fleet.Device{}, false
	}
	return e, d, true
}
func (a *iotAPI) device(w http.ResponseWriter, r *http.Request) {
	e, d, ok := a.target(w, r)
	if !ok {
		return
	}
	view, _ := a.c.Lock(e)
	writeJSON(w, 200, map[string]any{"lock": d.EUI, "building": d.Building, "room": d.Room, "state": d.State, "phone_only": d.PhoneOnly, "gateway": d.Primary, "last_seen": view.LastSeen, "battery_mv": view.BatteryMV})
}

type credentialRequest struct {
	Action string    `json:"action"`
	User   uint32    `json:"user_id"`
	Kind   string    `json:"kind"`
	UID    string    `json:"uid"`
	Index  *uint16   `json:"index"`
	Until  time.Time `json:"valid_to"`
}

func (b credentialRequest) encode(now time.Time) (uint8, []byte, error) {
	invalid := errors.New("use grant with user_id, future valid_to and card uid or fingerprint/face index, or revoke_user with user_id only")
	if b.User == 0 {
		return 0, nil, invalid
	}
	t := []slp.TLV{slp.U32(slp.TLVUserID, b.User)}
	if b.Action == "revoke_user" && b.Kind == "" && b.UID == "" && b.Index == nil && b.Until.IsZero() {
		return slp.CmdUserDel, slp.EncodeTLV(t), nil
	}
	if b.Action != "grant" || b.Until.Unix() <= now.Unix() || b.Until.Unix() > 0xffffffff {
		return 0, nil, invalid
	}
	var typ uint8
	var value []byte
	switch b.Kind {
	case "card":
		id, err := parseUID(b.UID)
		if err != nil || b.Index != nil {
			return 0, nil, invalid
		}
		typ, value = slp.CredCardUID, id
	case "fingerprint", "face":
		if b.Index == nil || b.UID != "" {
			return 0, nil, invalid
		}
		typ = slp.CredFinger
		if b.Kind == "face" {
			typ = slp.CredFace
		}
		value = binary.LittleEndian.AppendUint16(nil, *b.Index)
	default:
		return 0, nil, invalid
	}
	t = append(t, slp.U8(slp.TLVCredType, typ), slp.TLV{Type: slp.TLVCredID, Value: value}, slp.U32(slp.TLVValidTo, uint32(b.Until.Unix())))
	return slp.CmdCredAdd, slp.EncodeTLV(t), nil
}

func (a *iotAPI) credential(w http.ResponseWriter, r *http.Request) {
	e, d, ok := a.target(w, r)
	if !ok {
		return
	}
	if d.PhoneOnly || d.Primary == "" || d.State != fleet.StateBound {
		http.Error(w, "bound gateway required", 409)
		return
	}
	var body credentialRequest
	if !strictBody(w, r, &body) {
		return
	}
	key := strings.TrimSpace(r.Header.Get("Idempotency-Key"))
	if key == "" || len(key) > 96 {
		http.Error(w, "Idempotency-Key required", 400)
		return
	}
	data, _ := json.Marshal(body)
	digest := sha256.Sum256(append([]byte(d.EUI+d.BoundAt.String()), data...))
	now := time.Now()
	a.mu.Lock()
	a.gc(now)
	if old, found := a.requests[key]; found && now.Before(old.until) {
		a.mu.Unlock()
		if old.digest != digest {
			http.Error(w, "idempotency conflict", 409)
			return
		}
		if old.msg == 0 {
			http.Error(w, "dispatch pending or uncertain", 409)
			return
		}
		writeJSON(w, 202, map[string]uint32{"msg_id": old.msg})
		return
	}
	cmd, tlv, err := body.encode(now)
	if err != nil {
		a.mu.Unlock()
		http.Error(w, err.Error(), 400)
		return
	}
	item := submitted{digest: digest, until: now.Add(24 * time.Hour)}
	if cmd == slp.CmdUserDel && !a.drop(w, e, body.User, true) {
		a.mu.Unlock()
		return
	}
	a.requests[key] = item
	a.mu.Unlock()
	ids, err := a.c.Svc.Submit(r.Context(), []dispatch.Request{{LockEUI: e, Cmd: cmd, TLV: tlv, Priority: dispatch.P2Management}})
	if err != nil {
		http.Error(w, "delivery uncertain, check broker before retry", 503)
		return
	}
	item.msg = ids[0]
	a.mu.Lock()
	a.requests[key] = item
	a.mu.Unlock()
	log.Printf("iot credential lock=%s user=%d action=%s msg=%d", d.EUI, body.User, body.Action, item.msg)
	writeJSON(w, 202, map[string]uint32{"msg_id": item.msg})
}
func (a *iotAPI) command(w http.ResponseWriter, r *http.Request) {
	id, err := strconv.ParseUint(r.PathValue("id"), 10, 32)
	rec, ok := a.c.Svc.Record(uint32(id))
	if err != nil || !ok || (rec.Cmd != slp.CmdCredAdd && rec.Cmd != slp.CmdUserDel) {
		http.NotFound(w, r)
		return
	}
	writeJSON(w, 200, rec)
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
	for k, d := range a.requests {
		if !now.Before(d.until) {
			delete(a.requests, k)
		}
	}
}

func (a *iotAPI) drop(w http.ResponseWriter, lock uint64, user uint32, revokeGrants bool) bool {
	if !a.revokeUserGrants(w, lock, user, revokeGrants) {
		return false
	}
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
	return true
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
	a.mu.Lock()
	defer a.mu.Unlock()
	if !a.drop(w, lock, uint32(user), false) {
		return
	}
	w.WriteHeader(204)
}

func tokenHash(t string) [32]byte { return sha256.Sum256([]byte(t)) }

type grantSpec struct {
	User        uint32              `json:"user_id"`
	Action      string              `json:"action"`
	Until       time.Time           `json:"valid_to"`
	Role        string              `json:"role"`
	Spares      []string            `json:"spares"`
	Replacement string              `json:"replacement"`
	Grants      []credentialRequest `json:"grants"`
}

func (a *iotAPI) ticket(w http.ResponseWriter, r *http.Request) {
	lock, d, ok := a.target(w, r)
	if !ok {
		return
	}
	var body grantSpec
	if !strictBody(w, r, &body) {
		return
	}
	now := time.Now().UTC()
	tech := strings.HasSuffix(r.Pattern, "/work-orders")
	t := a.makePermission(w, lock, d, body, tech, now)
	if t == nil {
		return
	}
	code := rand.Text()
	a.mu.Lock()
	a.gc(now)
	a.tickets[tokenHash(code)] = t
	a.mu.Unlock()
	log.Printf("iot ticket user=%d role=%s action=%s lock=%s", t.user, t.role, t.action, d.EUI)
	writeJSON(w, 201, map[string]any{"ticket": code, "redeem_by": t.redeemBy, "valid_to": t.until})
}
func (a *iotAPI) makePermission(w http.ResponseWriter, lock uint64, d fleet.Device, body grantSpec, tech bool, now time.Time) *permission {
	t := &permission{device: d, lock: lock, user: body.User, action: body.Action, until: now.Add(10 * time.Minute), redeemBy: now.Add(2 * time.Minute)}
	t.role = body.Role
	if t.user == 0 || body.Action != "replace" && (body.Replacement != "" || body.Spares != nil) || body.Action != "sync" && body.Grants != nil {
		http.Error(w, "invalid scope", 400)
		return nil
	}
	if !tech {
		if t.role == "" {
			t.role = "student"
		}
		limits, allowed := accessLimits[t.role]
		if !allowed || (t.action != "" && t.action != "open" && !(t.role == "warden" && t.action == "status")) {
			http.Error(w, "invalid school role or operation", 403)
			return nil
		}
		if d.State != fleet.StateBound || body.Until.Unix() <= now.Unix() || body.Until.Unix() > 0xffffffff {
			http.Error(w, "resident needs an active lock and valid_to", 409)
			return nil
		}
		if t.action == "" {
			t.action = "open"
		}
		t.until = body.Until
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
		if !body.Until.IsZero() {
			if !body.Until.After(now) {
				http.Error(w, "expired work order", 400)
				return nil
			}
			if body.Until.Before(t.until) {
				t.until = body.Until
			}
		}
		switch t.action {
		case "inspect":
		case "sync":
			if d.State != fleet.StateBound || d.PhoneOnly || d.Primary == "" {
				http.Error(w, "bound gateway required", 409)
				return nil
			}
			t.grants = body.Grants
			if _, err := t.syncRequests(now); err != nil {
				http.Error(w, err.Error(), 400)
				return nil
			}
		case "activate":
			if !awaitingActivation(d) {
				http.Error(w, "not awaiting activation", 409)
				return nil
			}
		case "unbind", "replace":
			if d.State != fleet.StateBound {
				http.Error(w, "not bound", 409)
				return nil
			}
			if t.action == "replace" {
				if body.Replacement != "" && body.Spares == nil {
					body.Spares = []string{body.Replacement}
				} else if body.Replacement != "" || len(body.Spares) < 1 || len(body.Spares) > 16 {
					http.Error(w, "provide replacement or 1-16 allocated spares", 400)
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
	out := map[string]any{"role": p.role, "action": p.action, "lock": d.EUI, "room": d.Building + " · " + d.Room, "phone_only": d.PhoneOnly, "valid_to": p.until}
	if p.action == "sync" {
		out["count"] = len(p.grants)
	}
	if p.action == "replace" {
		out["spares"] = p.spares
		if p.spare != 0 {
			out["prepared"] = fmt.Sprintf("%016x", p.spare)
		}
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
	out := p.info()
	out["session"] = token
	writeJSON(w, 200, out)
}

func (a *iotAPI) mobile(w http.ResponseWriter, r *http.Request) {
	var b struct {
		Lock  string   `json:"lock"`
		Relay []string `json:"relay_up"`
		Proof string   `json:"proof"`
	}
	if !strictBody(w, r, &b) {
		return
	}
	raw, ok := strings.CutPrefix(r.Header.Get("Authorization"), "Bearer ")
	k := tokenHash(raw)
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
	if !ok || p == nil || !now.Before(p.until) || !p.current(a.fl) || !a.grantCurrent(p, now) {
		delete(a.sessions, k)
		http.Error(w, "session expired or device changed", 401)
		return
	}
	if p.role == "technician" {
		switch r.URL.Path {
		case "/mobile/v1/field":
			p.challenge(w, b.Lock, now)
			return
		case "/mobile/v1/prepare":
			a.prepareSpare(w, p, b.Lock, b.Proof, now)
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
	if !open && !service {
		http.Error(w, "outside scope", 403)
		return
	}
	appKey, ok := a.fl.AppKey(p.lock)
	if !ok {
		http.Error(w, "device key unavailable", 503)
		return
	}
	if r.URL.Path == "/mobile/v1/receipts" {
		out := map[string]any{"completed": true}
		if err := p.verify(appKey, b.Relay, now, out); err != nil {
			http.Error(w, err.Error(), 409)
			return
		}
		if p.action == "sync" {
			reqs, err := p.syncRequests(now)
			if err != nil {
				http.Error(w, err.Error(), 409)
				return
			}
			if !a.finishOrder(w, p, "submitted") {
				return
			}
			// Consume before publishing. Repeated phone uploads only poll the
			// same command IDs, including when the broker's answer is lost.
			delete(a.sessions, k)
			cached := confirmation{until: p.until, result: map[string]any{"sync": "pending", "completed": false}}
			a.receipts[receiptID] = cached
			a.mu.Unlock()
			ids, err := a.c.Svc.Submit(r.Context(), reqs)
			a.mu.Lock()
			if err != nil {
				cached.result = map[string]any{"sync": "uncertain", "completed": false}
			} else {
				cached.commands = ids
			}
			a.receipts[receiptID] = cached
			log.Printf("iot sync user=%d lock=%s messages=%v err=%v", p.user, b.Lock, ids, err)
			writeJSON(w, 200, a.progress(cached))
			return
		}
		if p.action != "inspect" {
			d, err := a.fl.FinishService(p.device, p.action, p.spare)
			if err != nil {
				http.Error(w, "registry not updated, inspect device", 409)
				return
			}
			if p.action == "replace" {
				p.lock, p.device, p.action, p.spare = p.spare, d, "activate", 0
				p.pending, p.spares = nil, nil
				p.field = fieldChallenge{}
				a.c.ensureFleetLock(p.lock)
				if !a.finishOrder(w, p, "") {
					return
				}
				out = p.info()
				out["completed"] = false
			}
		}
		if out["completed"] == true {
			if !a.finishOrder(w, p, "completed") {
				return
			}
			delete(a.sessions, k)
		}
		a.receipts[receiptID] = confirmation{until: p.until, result: out}
		log.Printf("iot receipt user=%d lock=%s completed=%v", p.user, b.Lock, out["completed"])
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
	log.Printf("iot issued user=%d action=%s lock=%s", p.user, p.action, b.Lock)
	writeJSON(w, 200, pkg)
}

// Only the operator backend supplies the grants. The phone sees a count
// and proves proximity with a verified status response before dispatch.
func (p *permission) syncRequests(now time.Time) ([]dispatch.Request, error) {
	if len(p.grants) < 1 || len(p.grants) > 8 {
		return nil, errors.New("sync needs 1 to 8 grants")
	}
	var rs []dispatch.Request
	seen := make(map[string]bool)
	for _, g := range p.grants {
		cmd, data, err := g.encode(now)
		if err != nil || cmd != slp.CmdCredAdd {
			return nil, errors.New("invalid or expired grant")
		}
		id := g.Kind + ":" + strings.ToLower(strings.NewReplacer(":", "", " ", "").Replace(g.UID))
		if g.Index != nil {
			id += strconv.Itoa(int(*g.Index))
		}
		if seen[id] {
			return nil, errors.New("duplicate credential")
		}
		seen[id] = true
		rs = append(rs, dispatch.Request{LockEUI: p.lock, Cmd: cmd, TLV: data, Priority: dispatch.P2Management})
	}
	return rs, nil
}

func (a *iotAPI) progress(c confirmation) map[string]any {
	if len(c.commands) == 0 {
		return c.result
	}
	okCount := 0
	status := "pending"
	for _, id := range c.commands {
		rec, ok := a.c.Svc.Record(id)
		switch {
		case !ok || rec.Status == dispatch.StatusExpired || rec.Status == dispatch.StatusFailed:
			status = "uncertain"
		case rec.Status == dispatch.StatusExecuted:
			if rec.Result == "OK" {
				okCount++
			} else {
				status = "uncertain"
			}
		}
	}
	if okCount == len(c.commands) {
		status = "ok"
	}
	return map[string]any{"completed": status == "ok", "sync": status, "confirmed": okCount, "total": len(c.commands), "msg_ids": c.commands}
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
	case "up/result", "up/event", "up/link":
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
