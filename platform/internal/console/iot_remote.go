package console

import (
	"errors"
	"fmt"
	"net/http"
	"strconv"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/platform/internal/dispatch"
	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
	"github.com/Gao-KD/smart-lock/platform/internal/store"
)

// Remote control. Unlike the credential queue these commands are worth
// something only now: they expire after 30 seconds and are never repeated by
// the platform. A door must not open an hour after somebody asked for it.

func (a *iotAPI) online(eui uint64) bool {
	a.c.mu.Lock()
	defer a.c.mu.Unlock()
	l := a.c.locks[eui]
	return l != nil && l.LinkUp
}

func (a *iotAPI) unlock(w http.ResponseWriter, r *http.Request) {
	e, d, ok := a.target(w, r)
	if !ok {
		return
	}
	var b struct {
		User     uint32 `json:"user_id"` // on whose behalf, for the audit trail
		Duration uint16 `json:"duration_s"`
	}
	if !strictBody(w, r, &b) {
		return
	}
	if b.Duration > 60 {
		http.Error(w, "duration_s: at most 60", 400)
		return
	}
	id, err := a.fl.NextID()
	if err != nil {
		http.Error(w, "registry not writable", 503)
		return
	}
	now := time.Now()
	a.mu.Lock()
	a.gc(now)
	a.remote[id] = remoteOpen{b.User, now.Add(2 * time.Minute)} // first: the answer may be faster than this request
	a.mu.Unlock()
	a.one(w, r, d, dispatch.Request{LockEUI: e, MsgID: id, Cmd: dispatch.CmdUnlock, TLV: durationTLV(b.Duration)}, fmt.Sprintf("user %d", b.User))
}

// answered: a lock keeps no record of remote openings, so its answer to the
// command becomes the record.
func (a *iotAPI) answered(eui uint64, msgID uint32, result string) {
	a.mu.Lock()
	o, ok := a.remote[msgID]
	delete(a.remote, msgID)
	a.mu.Unlock()
	if ok {
		if result == "DUPLICATE" { // the first answer got lost
			result = "OK"
		}
		a.emit(eui, store.Event{Type: "access", Kind: "remote", User: o.user, Result: result}, nil)
	}
}

func (a *iotAPI) one(w http.ResponseWriter, r *http.Request, d fleet.Device, q dispatch.Request, why string) {
	if d.PhoneOnly || d.State != fleet.StateBound || d.Primary == "" {
		http.Error(w, "lock has no gateway", 409)
		return
	}
	q.Priority = dispatch.P1Interactive
	ids, err := a.c.Svc.Submit(r.Context(), []dispatch.Request{q})
	if err != nil {
		http.Error(w, "not sent, the message broker does not answer", 503)
		return
	}
	note(r, fmt.Sprintf("message %d, %s", ids[0], why))
	writeJSON(w, 202, map[string]any{"msg_id": ids[0], "online": a.online(q.LockEUI)})
}

// command reports a command of one, config or a building operation.
func (a *iotAPI) command(w http.ResponseWriter, r *http.Request) {
	id, err := strconv.ParseUint(r.PathValue("id"), 10, 32)
	rec, ok := a.c.Svc.Record(uint32(id))
	if err != nil || !ok {
		http.NotFound(w, r)
		return
	}
	writeJSON(w, 200, rec)
}

func (a *iotAPI) config(w http.ResponseWriter, r *http.Request) {
	e, d, ok := a.target(w, r)
	if !ok {
		return
	}
	if tlv, ok := a.c.configTLV(w, r); ok {
		a.one(w, r, d, dispatch.Request{LockEUI: e, Cmd: dispatch.CmdConfig, TLV: tlv}, "config")
	}
}

func (a *iotAPI) deviceInfo(w http.ResponseWriter, r *http.Request) {
	e, d, ok := a.target(w, r)
	if !ok {
		return
	}
	if r.Method == http.MethodPost { // ask the lock; the answer shows up in GET
		a.one(w, r, d, dispatch.Request{LockEUI: e, Cmd: slp.CmdDevInfo}, "device info")
		return
	}
	a.c.ops.mu.Lock()
	v := *a.c.ops.device(e)
	a.c.ops.mu.Unlock()
	writeJSON(w, 200, v)
}

var buildingActions = map[string]uint8{"emergency-open": dispatch.CmdEmergency, "lockdown": dispatch.CmdLockdown, "release": dispatch.CmdRelease}

// building sends one command to every lock of a building, addressed to each
// lock instead of a radio broadcast: in an emergency the answer that counts is
// which doors did not confirm.
func (a *iotAPI) building(w http.ResponseWriter, r *http.Request) {
	name, action := r.PathValue("building"), r.PathValue("action")
	cmd, ok := buildingActions[action]
	if !ok {
		http.NotFound(w, r)
		return
	}
	var reqs []dispatch.Request
	noGateway := []string{}
	found := false
	for _, d := range a.fl.List(fleet.KindLock, name) {
		if d.Building != name || name == "" {
			continue
		}
		found = true
		if d.PhoneOnly || d.State != fleet.StateBound || d.Primary == "" {
			noGateway = append(noGateway, d.Room)
			continue
		}
		e, _, _ := fleet.ParseEUI(d.EUI)
		reqs = append(reqs, dispatch.Request{LockEUI: e, Cmd: cmd, Priority: dispatch.P0Emergency})
	}
	if !found {
		http.Error(w, "no locks in this building", 404)
		return
	}
	if len(reqs) == 0 {
		writeJSON(w, 409, map[string]any{"error": "no lock of this building has a gateway", "no_gateway": noGateway})
		return
	}
	ids, err := a.c.Svc.Submit(r.Context(), reqs)
	if err != nil {
		http.Error(w, "possibly sent to part of the building, repeat: the message broker does not answer", 503)
		return
	}
	j := a.c.Svc.NewJob(action, ids)
	note(r, fmt.Sprintf("operation %d, %d locks", j.ID, len(ids)))
	a.emit(0, store.Event{Type: "building", Building: name, Result: action, Detail: map[string]any{"operation_id": j.ID, "by": caller(r).Name}}, nil)
	writeJSON(w, 202, map[string]any{"operation_id": j.ID, "total": len(ids), "no_gateway": noGateway})
}

func (a *iotAPI) operation(w http.ResponseWriter, r *http.Request) {
	id, err := strconv.ParseUint(r.PathValue("id"), 10, 64)
	p, ok := a.c.Svc.Job(id)
	if err != nil || !ok {
		http.NotFound(w, r)
		return
	}
	type row struct {
		Lock   string          `json:"lock"`
		Room   string          `json:"room"`
		Status dispatch.Status `json:"status"`
		Result string          `json:"result,omitempty"`
		Reason string          `json:"reason,omitempty"`
	}
	open := []row{}
	confirmed := 0
	for _, rec := range a.c.Svc.JobRecords(id) {
		if rec.Status == dispatch.StatusExecuted && rec.Result == "OK" {
			confirmed++
			continue
		}
		v := row{Lock: rec.Lock, Status: rec.Status, Result: rec.Result, Reason: rec.Reason}
		if d, _, ok := a.fl.Device(rec.LockEUI); ok {
			v.Room = d.Room
		}
		open = append(open, v)
	}
	writeJSON(w, 200, map[string]any{"operation_id": id, "action": p.Name, "started_at": p.Started, "total": p.Total,
		"confirmed": confirmed, "unconfirmed": open})
}

// ---- views ----

func (a *iotAPI) lockView(d fleet.Device, backlog map[uint64]int) map[string]any {
	e, _, _ := fleet.ParseEUI(d.EUI)
	l, _ := a.c.Lock(e)
	v := map[string]any{"lock": d.EUI, "building": d.Building, "floor": d.Floor, "room": d.Room, "state": d.State,
		"phone_only": d.PhoneOnly, "gateway": d.Primary, "backup_gateway": d.Backup, "online": l.LinkUp,
		"last_seen": l.LastSeen, "battery_mv": l.BatteryMV, "battery_low": l.BattLevel > 0, "lock_state": l.State, "pending_changes": backlog[e]}
	if d.PhoneOnly {
		v["online"] = nil // nobody can know
	}
	return v
}

func (a *iotAPI) device(w http.ResponseWriter, r *http.Request) {
	if _, d, ok := a.target(w, r); ok {
		writeJSON(w, 200, a.lockView(d, a.st.Access.Backlog()))
	}
}

func (a *iotAPI) locks(w http.ResponseWriter, r *http.Request) {
	backlog := a.st.Access.Backlog()
	out := []map[string]any{}
	for _, d := range a.fl.List(fleet.KindLock, r.URL.Query().Get("building")) {
		if d.Building != "" {
			out = append(out, a.lockView(d, backlog))
		}
	}
	writeJSON(w, 200, out)
}

func (a *iotAPI) gateways(w http.ResponseWriter, r *http.Request) {
	out := []map[string]any{}
	for _, d := range a.fl.List(fleet.KindGateway, r.URL.Query().Get("building")) {
		a.c.mu.Lock()
		var g GatewayView
		if v := a.c.gws[d.ID]; v != nil {
			g = *v
		}
		a.c.mu.Unlock()
		out = append(out, map[string]any{"id": d.ID, "eui": d.EUI, "building": d.Building, "floor": d.Floor, "position": d.Position,
			"note": d.Note, "state": d.State, "online": g.Online, "locks": g.Locks, "online_locks": g.OnlineLocks, "last_seen": g.LastSeen})
	}
	writeJSON(w, 200, out)
}

// lookup answers a scanned label. A label left on a housing whose board was
// changed leads to the board that is in the door now.
func (a *iotAPI) lookup(w http.ResponseWriter, r *http.Request) {
	eui, _, err := fleet.ParseEUI(r.PathValue("code"))
	d, _, ok := a.fl.Device(eui)
	if err != nil {
		http.Error(w, err.Error(), 400)
		return
	}
	if !ok {
		http.Error(w, "not registered", 404)
		return
	}
	out := map[string]any{"device": d, "rssi": a.fl.RSSI(eui)}
	if n, ok := a.successor(d); ok && d.Building == "" {
		out["replaced_by"] = n
	}
	writeJSON(w, 200, out)
}

var errRetire = errors.New("old_dead needs a reason (what is broken, which ticket)")
