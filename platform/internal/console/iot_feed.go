package console

import (
	"context"
	"encoding/binary"
	"log"
	"net/http"
	"strconv"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
	"github.com/Gao-KD/smart-lock/platform/internal/store"
)

// The event feed is the only way results leave the platform: an integrator
// keeps the last seq it handled and asks for what came after. Nothing is lost
// while the other side is down, and the platform needs no address of it.

var credKinds = map[uint8]string{slp.CredCardUID: "card", slp.CredPassword: "password", slp.CredFinger: "fingerprint",
	slp.CredFace: "face", slp.CredBLEToken: "phone", slp.CredOfflinePwd: "offline_password"}

var alarmCodes = map[uint8]string{slp.AlarmWrongAttempts: "wrong_attempts", slp.AlarmTamper: "tamper", slp.AlarmDuress: "duress",
	slp.AlarmDoorOpen: "door_left_open", slp.AlarmMechKey: "mechanical_key", slp.AlarmHWFault: "hardware_fault",
	slp.AlarmRFJam: "radio_attack", slp.AlarmResetAttempt: "reset_attempt"}

func (a *iotAPI) place(eui uint64, e *store.Event) {
	if d, _, ok := a.fl.Device(eui); ok {
		e.Building, e.Room = d.Building, d.Room
	}
}

func (a *iotAPI) emit(eui uint64, e store.Event, dedup []byte) {
	if eui != 0 && e.Room == "" {
		a.place(eui, &e)
	}
	if _, err := a.st.Append(eui, e, dedup); err != nil {
		log.Printf("EVENT NOT STORED lock=%016x type=%s: %v", eui, e.Type, err)
	}
}

// lockEvent stores a record of the lock (called without c.mu).
func (a *iotAPI) lockEvent(eui uint64, m *slp.AppMsg) {
	e := store.Event{Detail: map[string]any{}}
	switch m.Cmd {
	case slp.EvtAccess:
		e.Type = "access"
		ct, _ := m.U8(slp.TLVCredType)
		res, _ := m.U8(slp.TLVResult)
		e.Kind, e.Result = credKinds[ct], slp.ResultNames[res]
		if src, ok := m.U8(slp.TLVSource); ok && src == 5 { // some locks also log these, see answered
			e.Kind = "remote"
		}
	case slp.EvtAlarm:
		e.Type = "alarm"
		n, _ := m.U8(slp.TLVAlarm)
		if e.Result = alarmCodes[n]; e.Result == "" {
			e.Result = "alarm_" + strconv.Itoa(int(n))
		}
	case slp.EvtDoor:
		e.Type = "door"
		door, _ := m.U8(slp.TLVDoor)
		dl, _ := m.U8(slp.TLVDoubleLck)
		e.Result = map[bool]string{true: "open", false: "closed"}[door == 1]
		e.Detail["double_locked"] = dl == 1
	case slp.EvtBattery:
		e.Type = "battery"
		lv, _ := m.U8(slp.TLVBattLevel)
		mv, _ := m.U16(slp.TLVBatteryMV)
		e.Result = map[uint8]string{0: "normal", 1: "low"}[lv]
		if lv > 1 {
			e.Result = "critical"
		}
		e.Detail["battery_mv"] = mv
	case slp.EvtUnlockReq:
		e.Type = "unlock_request"
		id, _ := m.U16(slp.TLVReqID)
		win, _ := m.U16(slp.TLVDurationS)
		e.Detail["request_id"], e.Detail["window_s"] = id, win
	default:
		return
	}
	e.User, _ = m.U32(slp.TLVUserID)
	at, _ := m.U32(slp.TLVUnixTime)
	if at != 0 {
		e.OccurredAt = time.Unix(int64(at), 0).UTC()
	}
	if v, _ := m.U8(slp.TLVReplayed); v == 1 {
		e.Detail["late"] = true
	}
	if len(e.Detail) == 0 {
		e.Detail = nil
	}
	var dedup []byte
	if e.LockSeq, _ = m.U32(slp.TLVLogSeq); e.LockSeq != 0 {
		// With the time: the lock's log starts over after a factory reset.
		dedup = binary.BigEndian.AppendUint32(nil, e.LockSeq)
		dedup = binary.BigEndian.AppendUint32(append(dedup, m.Cmd), at)
	}
	a.emit(eui, e, dedup)
}

func (a *iotAPI) linkEvent(eui uint64, gateway string, lm linkMsg) {
	e := store.Event{Type: "lock_link", Result: "offline", Detail: map[string]any{"gateway": gateway}}
	if lm.State == "up" {
		e.Result = "online"
		a.st.Access.Seen(eui)
	}
	a.emit(eui, e, nil)
}

func (a *iotAPI) gatewayEvent(id string, online bool) {
	e := store.Event{Type: "gateway", Result: "offline", Detail: map[string]any{"gateway": id}}
	if online {
		e.Result = "online"
	}
	if d, ok := a.fl.Gateway(id); ok {
		e.Building = d.Building
	}
	a.emit(0, e, nil)
}

func (a *iotAPI) deviceEvent(d fleet.Device, result string, detail map[string]any) {
	eui, _, err := fleet.ParseEUI(d.EUI)
	if err == nil {
		a.emit(eui, store.Event{Type: "device", Building: d.Building, Room: d.Room, Result: result, Detail: detail}, nil)
	}
}

// describe is the event of a finished credential change. It runs inside the
// queue's transaction, so a change and its event appear together.
func (a *iotAPI) describe(o *store.Op) store.Event {
	e := store.Event{Type: "access_change", User: o.User, Kind: o.Kind, Result: o.State,
		Detail: map[string]any{"job_id": o.Job, "action": o.Action}}
	if o.Result != "" {
		e.Detail["lock_result"] = o.Result
	}
	if o.Hint != "" {
		e.Detail["credential"] = o.Hint
	}
	a.place(o.Lock, &e)
	return e
}

func (a *iotAPI) events(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	num := func(name string) (uint64, bool) {
		if q.Get(name) == "" {
			return 0, true
		}
		v, err := strconv.ParseUint(q.Get(name), 10, 63)
		return v, err == nil
	}
	after, ok1 := num("after")
	before, ok2 := num("before")
	limit, ok3 := num("limit")
	wait, ok4 := num("wait")
	eq := store.EventQuery{After: after, Before: before, Latest: q.Get("latest") == "1", Type: q.Get("type"), Limit: int(min(limit, 1000))}
	ok5 := true
	if s := q.Get("lock"); s != "" {
		e, _, err := fleet.ParseEUI(s)
		eq.Lock, ok5 = e, err == nil && e != 0
	}
	if !ok1 || !ok2 || !ok3 || !ok4 || !ok5 {
		http.Error(w, "invalid query", 400)
		return
	}
	if wait == 0 || eq.Latest {
		p, err := a.st.Events(eq)
		reply(w, p, err)
		return
	}
	ctx, cancel := context.WithTimeout(r.Context(), time.Duration(min(wait, 30))*time.Second)
	defer cancel()
	p, err := a.st.WaitEvents(ctx, eq)
	reply(w, p, err)
}
