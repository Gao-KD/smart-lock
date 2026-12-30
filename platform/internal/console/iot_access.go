package console

import (
	"context"
	"crypto/sha256"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"net/http"
	"strconv"
	"strings"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/platform/internal/dispatch"
	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
	"github.com/Gao-KD/smart-lock/platform/internal/store"
)

const maxAccessItems = 5000

// credentialRequest is one change of who may open a door without a phone.
type credentialRequest struct {
	Action string    `json:"action"`
	User   uint32    `json:"user_id"`
	Kind   string    `json:"kind"`
	UID    string    `json:"uid"`
	PIN    string    `json:"pin,omitempty"`
	Index  *uint16   `json:"index"`
	Until  time.Time `json:"valid_to"`
	Role   string    `json:"role,omitempty"` // phone only
}

// accessItem names the door by lock number or by where it is.
type accessItem struct {
	Lock     string `json:"lock,omitempty"`
	Building string `json:"building,omitempty"`
	Room     string `json:"room,omitempty"`
	credentialRequest
}

var errCredential = errors.New("use grant with user_id, future valid_to and card uid, 6-10 digit pin, fingerprint/face index, or phone with optional role; revoke with the same credential; or revoke_user with user_id only")

// change checks a request and turns it into a queue entry (without the lock).
func (b credentialRequest) change(now time.Time) (store.Change, error) {
	c := store.Change{Action: b.Action, User: b.User, Kind: b.Kind, Until: b.Until.UTC()}
	bare := b.UID == "" && b.PIN == "" && b.Index == nil
	if b.Role != "" && (b.Kind != store.KindPhone || b.Action != store.ActGrant) {
		return c, errCredential
	}
	switch b.Action {
	case store.ActRevokeUser:
		if b.User == 0 || b.Kind != "" || !bare || !b.Until.IsZero() {
			return c, errCredential
		}
		c.Until = time.Time{}
		return c, nil
	case store.ActRevoke:
		if !b.Until.IsZero() {
			return c, errCredential
		}
		c.Until = time.Time{}
	case store.ActGrant:
		if b.User == 0 || b.Until.Unix() <= now.Unix() || b.Until.Unix() > 0xffffffff {
			return c, errCredential
		}
	default:
		return c, errCredential
	}
	switch b.Kind {
	case "card":
		id, err := parseUID(b.UID)
		if err != nil || b.PIN != "" || b.Index != nil {
			return c, errCredential
		}
		c.Value, c.Hint = id, fmt.Sprintf("…%x", id[len(id)-2:])
	case "password":
		if !validPIN(b.PIN) || b.UID != "" || b.Index != nil {
			return c, errCredential
		}
		c.Value = []byte(b.PIN)
	case "fingerprint", "face":
		if b.Index == nil || b.UID != "" || b.PIN != "" {
			return c, errCredential
		}
		c.Value, c.Hint = binary.LittleEndian.AppendUint16(nil, *b.Index), strconv.Itoa(int(*b.Index))
	case store.KindPhone: // one per user and lock
		if b.User == 0 || !bare {
			return c, errCredential
		}
		c.Value = binary.LittleEndian.AppendUint32(nil, b.User)
		if b.Action == store.ActGrant {
			if c.Role = b.Role; c.Role == "" {
				c.Role = "student"
			}
			if _, ok := accessLimits[c.Role]; !ok {
				return c, errCredential
			}
			c.Hint = c.Role
		}
	default:
		return c, errCredential
	}
	return c, nil
}

var kindCodes = map[string]uint8{"card": slp.CredCardUID, "password": slp.CredPassword, "fingerprint": slp.CredFinger, "face": slp.CredFace}

// command encodes a queued change for the lock.
func command(o store.Op, value []byte) (uint8, []byte) {
	if o.Action == store.ActRevokeUser {
		return slp.CmdUserDel, slp.EncodeTLV([]slp.TLV{slp.U32(slp.TLVUserID, o.User)})
	}
	cred := []slp.TLV{slp.U8(slp.TLVCredType, kindCodes[o.Kind]), {Type: slp.TLVCredID, Value: value}}
	if o.Action == store.ActRevoke {
		return slp.CmdCredDel, slp.EncodeTLV(cred)
	}
	return slp.CmdCredAdd, slp.EncodeTLV(append([]slp.TLV{slp.U32(slp.TLVUserID, o.User)},
		append(cred, slp.U32(slp.TLVValidTo, uint32(o.Until.Unix())))...))
}

type itemError struct {
	Index int    `json:"index"`
	Error string `json:"error"`
}

// changes resolves every item to an installed lock; all or none.
func (a *iotAPI) changes(items []accessItem, now time.Time) ([]store.Change, []itemError) {
	byRoom := map[string]fleet.Device{}
	byEUI := map[string]fleet.Device{}
	for _, d := range a.fl.List(fleet.KindLock, "") {
		if d.Building != "" {
			byRoom[d.Building+"\x00"+d.Room] = d
			byEUI[d.EUI] = d
		}
	}
	var out []store.Change
	var bad []itemError
	for i, it := range items {
		var d fleet.Device
		var ok bool
		switch {
		case it.Lock != "" && it.Building == "" && it.Room == "":
			d, ok = byEUI[it.Lock]
		case it.Lock == "" && it.Building != "" && it.Room != "":
			d, ok = byRoom[it.Building+"\x00"+it.Room]
		default:
			bad = append(bad, itemError{i, "give either lock or building and room"})
			continue
		}
		if !ok {
			bad = append(bad, itemError{i, "no lock installed there"})
			continue
		}
		c, err := it.change(now)
		if err != nil {
			bad = append(bad, itemError{i, err.Error()})
			continue
		}
		if d.PhoneOnly {
			if c.Action != store.ActRevokeUser && c.Kind != store.KindPhone {
				bad = append(bad, itemError{i, "phone-only lock takes no cards, passwords or templates"})
				continue
			}
			c.Local = true
		}
		c.Lock, _, _ = fleet.ParseEUI(d.EUI)
		c.Gen = generation(d)
		out = append(out, c)
	}
	return out, bad
}

// generation tells two installations of the same board apart.
func generation(d fleet.Device) int64 { return d.InstalledAt.UnixNano() }

// submit stores the changes and answers 202 with the job number.
func (a *iotAPI) submit(w http.ResponseWriter, r *http.Request, content any, items []accessItem) {
	key := strings.TrimSpace(r.Header.Get("Idempotency-Key"))
	if key == "" || len(key) > 96 {
		http.Error(w, "Idempotency-Key required", 400)
		return
	}
	data, _ := json.Marshal(content)
	digest := sha256.Sum256(data)
	actor := caller(r).Name
	id, found, err := a.st.Access.Lookup(actor, key, digest)
	total := len(items)
	if err == nil && !found {
		cs, bad := a.changes(items, time.Now())
		if len(bad) > 0 {
			n := len(bad)
			writeJSON(w, 400, map[string]any{"error": "nothing was stored, correct the items", "invalid": n, "items": bad[:min(n, 100)]})
			return
		}
		a.mu.Lock()
		for _, c := range cs {
			if c.Action == store.ActRevokeUser {
				a.drop(c.Lock, c.User, true)
			} else if c.Action == store.ActRevoke && c.Kind == store.KindPhone {
				a.drop(c.Lock, c.User, false)
			}
		}
		a.mu.Unlock()
		id, err = a.st.Access.Submit(actor, "", key, digest, cs, a.describe)
	}
	switch {
	case errors.Is(err, store.ErrIdempotency):
		http.Error(w, err.Error(), 409)
	case err != nil:
		log.Printf("iot access: %v", err)
		http.Error(w, "not stored, repeat with the same Idempotency-Key", 503)
	default:
		note(r, fmt.Sprintf("job %d, %d changes", id, total))
		writeJSON(w, 202, map[string]any{"job_id": id, "total": total})
	}
}

// access: the bulk entry point ("these students move into these rooms").
func (a *iotAPI) access(w http.ResponseWriter, r *http.Request) {
	var b struct {
		Items []accessItem `json:"items"`
	}
	if !strictBody(w, r, &b) {
		return
	}
	if len(b.Items) == 0 || len(b.Items) > maxAccessItems {
		http.Error(w, fmt.Sprintf("1 to %d items", maxAccessItems), 400)
		return
	}
	a.submit(w, r, b.Items, b.Items)
}

// credential changes one lock.
func (a *iotAPI) credential(w http.ResponseWriter, r *http.Request) {
	_, d, ok := a.target(w, r)
	if !ok {
		return
	}
	var b credentialRequest
	if !strictBody(w, r, &b) {
		return
	}
	if d.PhoneOnly && b.Kind != store.KindPhone && b.Action != store.ActRevokeUser {
		http.Error(w, "phone-only lock takes no cards, passwords or templates", 409)
		return
	}
	a.submit(w, r, []any{d.EUI, generation(d), b}, []accessItem{{Lock: d.EUI, credentialRequest: b}})
}

type jobItem struct {
	Lock       string `json:"lock"`
	Building   string `json:"building,omitempty"`
	Room       string `json:"room,omitempty"`
	Action     string `json:"action"`
	User       uint32 `json:"user_id,omitempty"`
	Kind       string `json:"kind,omitempty"`
	Credential string `json:"credential,omitempty"`
	State      string `json:"state"`
	Result     string `json:"lock_result,omitempty"`
	Tries      int    `json:"tries,omitempty"`
}

// job reports progress; items lists what is not confirmed (all=1: everything).
func (a *iotAPI) job(w http.ResponseWriter, r *http.Request) {
	id, err := strconv.ParseUint(r.PathValue("id"), 10, 63)
	if err != nil {
		http.NotFound(w, r)
		return
	}
	all := r.URL.Query().Get("all") == "1"
	items := []jobItem{}
	st, ok, err := a.st.Access.Job(id, func(o *store.Op) {
		if !all && (o.State == store.OpOK || len(items) >= 500) {
			return
		}
		it := jobItem{Lock: fmt.Sprintf("%016x", o.Lock), Action: o.Action, User: o.User, Kind: o.Kind, Credential: o.Hint,
			State: o.State, Result: o.Result, Tries: o.Tries}
		if d, _, ok := a.fl.Device(o.Lock); ok {
			it.Building, it.Room = d.Building, d.Room
		}
		items = append(items, it)
	})
	if err == nil && !ok {
		http.NotFound(w, r)
		return
	}
	reply(w, struct {
		store.JobStatus
		Items []jobItem `json:"items"`
	}{st, items}, err)
}

func (a *iotAPI) jobs(w http.ResponseWriter, _ *http.Request) {
	v, err := a.st.Access.Jobs(50)
	reply(w, v, err)
}

// lockAccess lists what a lock should hold, for reconciliation.
func (a *iotAPI) lockAccess(w http.ResponseWriter, r *http.Request) {
	e, _, ok := a.target(w, r)
	if !ok {
		return
	}
	gs, err := a.st.Access.Grants(e)
	type row struct {
		User       uint32    `json:"user_id"`
		Kind       string    `json:"kind"`
		Credential string    `json:"credential,omitempty"`
		Role       string    `json:"role,omitempty"`
		Until      time.Time `json:"valid_to"`
		Confirmed  bool      `json:"confirmed"`
	}
	out := []row{}
	for _, g := range gs {
		out = append(out, row{g.User, g.Kind, g.Hint, g.Role, g.Until, g.Confirmed})
	}
	reply(w, out, err)
}

// ---- sender ----

func (a *iotAPI) route(eui uint64) store.Route {
	d, _, ok := a.fl.Device(eui)
	if !ok || d.Building == "" {
		return store.Route{Gone: true}
	}
	rt := store.Route{Gen: generation(d), Gateway: d.Primary}
	if d.PhoneOnly {
		rt.Gone = true
		return rt
	}
	if d.State != fleet.StateBound || d.Primary == "" || a.c.BrokerUp != nil && !a.c.BrokerUp() {
		return rt
	}
	a.c.mu.Lock()
	defer a.c.mu.Unlock()
	if l := a.c.locks[eui]; l != nil {
		if l.Gateway != "" {
			rt.Gateway = l.Gateway
		}
		// Right after a start nobody has reported the link yet: just try.
		rt.Ready = l.LinkUp || !l.linkKnown || time.Since(l.LastSeen) < 2*time.Minute
	}
	return rt
}

// pump sends what can be sent.
func (a *iotAPI) pump(ctx context.Context) {
	sends, err := a.st.Access.Next(a.route, a.fl.NextID, a.describe)
	if err != nil {
		log.Printf("iot queue: %v", err)
		return
	}
	if len(sends) == 0 {
		return
	}
	reqs := make([]dispatch.Request, 0, len(sends))
	for _, s := range sends {
		if s.Op.Tries > 1 {
			a.tryOther(s.Op.Lock)
		}
		cmd, tlv := command(s.Op, s.Value)
		reqs = append(reqs, dispatch.Request{LockEUI: s.Op.Lock, Cmd: cmd, TLV: tlv, Priority: dispatch.P2Management,
			MsgID: s.Op.Msg, TTL: time.Until(s.Op.SentExp)})
	}
	// An error leaves the delivery unknown; the queue repeats after expiry.
	if _, err := a.c.Svc.Submit(ctx, reqs); err != nil {
		log.Printf("iot queue: publish: %v", err)
	}
}

// tryOther: after a restart nobody may have said which of its gateways holds a
// lock. If one attempt stayed without an answer, the next goes to the other.
func (a *iotAPI) tryOther(eui uint64) {
	d, _, ok := a.fl.Device(eui)
	if !ok || d.Primary == "" || d.Backup == "" {
		return
	}
	a.c.mu.Lock()
	defer a.c.mu.Unlock()
	l := a.c.locks[eui]
	if l == nil || l.linkKnown {
		return
	}
	next := d.Backup
	if l.Gateway == d.Backup {
		next = d.Primary
	}
	l.Gateway = next
	a.c.Reg.Routes.Set(eui, next)
}

func (a *iotAPI) run(ctx context.Context) {
	tick := time.NewTicker(2 * time.Second)
	defer tick.Stop()
	prune := time.NewTicker(6 * time.Hour)
	defer prune.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-prune.C:
			if a.c.KeepEvents > 0 {
				go func() {
					if err := a.st.Prune(a.c.KeepEvents); err != nil {
						log.Printf("iot store: prune: %v", err)
					}
				}()
			}
			continue
		case <-tick.C:
		case <-a.st.Access.Wake():
			time.Sleep(20 * time.Millisecond) // answers come in bursts: one commit for many
		}
		a.pump(ctx)
		a.rollOn(time.Now())
	}
}

// ---- board changes ----

func anyKind(string) bool { return true }

// Templates live in the sensor module of the front panel, not on the board.
func withoutTemplates(kind string) bool { return kind != "fingerprint" && kind != "face" }

func (a *iotAPI) boardReplaced(old uint64, d fleet.Device, actor string, keepPanel bool) {
	to, _, _ := fleet.ParseEUI(d.EUI)
	keep := withoutTemplates
	if keepPanel {
		keep = anyKind
	}
	if d.PhoneOnly {
		keep = func(kind string) bool { return kind == store.KindPhone }
	}
	if err := a.st.Access.Migrate(old, to, generation(d), actor, keep, a.describe); err != nil {
		log.Printf("iot queue: moving credentials %016x -> %s: %v (repeated at the next start)", old, d.EUI, err)
	}
}

// reconcile brings the grants table in line with the registry: after a crash
// between the two files, or when devices were moved through /api/fleet.
func (a *iotAPI) reconcile() {
	locks, err := a.st.Access.GrantLocks()
	if err != nil {
		log.Printf("iot store: %v", err)
		return
	}
	for eui, gen := range locks {
		d, _, ok := a.fl.Device(eui)
		if ok && d.Building != "" && generation(d) == gen {
			continue
		}
		if n, found := a.successor(d); ok && d.Building == "" && found {
			a.boardReplaced(eui, n, "platform", false)
		} else if err := a.st.Access.Drop(eui, a.describe); err != nil {
			log.Printf("iot queue: %v", err)
		}
	}
}

// successor follows ReplacedBy to the board that is in the door now.
func (a *iotAPI) successor(d fleet.Device) (fleet.Device, bool) {
	for i := 0; i < 32 && d.ReplacedBy != ""; i++ {
		e, _, err := fleet.ParseEUI(d.ReplacedBy)
		n, _, ok := a.fl.Device(e)
		if err != nil || !ok {
			break
		}
		if n.Building != "" {
			return n, true
		}
		d = n
	}
	return fleet.Device{}, false
}

// panelReplaced: new sensor modules hold no (or somebody else's) templates,
// so every template number this lock knows is taken back.
func (a *iotAPI) panelReplaced(w http.ResponseWriter, r *http.Request) {
	e, d, ok := a.target(w, r)
	if !ok {
		return
	}
	j, err := a.st.Access.RevokeKinds(e, generation(d), caller(r).Name, "panel-replacement", map[string]bool{"fingerprint": true, "face": true}, a.describe)
	if err != nil {
		reply(w, nil, err)
		return
	}
	note(r, fmt.Sprintf("job %d, %d templates", j.ID, j.Total))
	a.deviceEvent(d, "panel_replaced", map[string]any{"job_id": j.ID})
	writeJSON(w, 202, map[string]any{"job_id": j.ID, "total": j.Total})
}
