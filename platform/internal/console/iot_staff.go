package console

import (
	"crypto/rand"
	"fmt"
	"net/http"
	"time"

	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
)

// Installing without labels: the installer picks the room, presses the
// setting button inside the door, and the phone looks for boards that
// announce a fresh press. Several doors may answer at once, so
//   - the board the phone picked signs a fresh challenge with its own key
//     and beeps and lights green while doing so;
//   - the installer confirms that it was this door;
//   - only then the phone sends the signature here and the room is recorded.
// A radio name alone never decides anything.

type boardView struct {
	Lock      string      `json:"lock"`
	Known     bool        `json:"known"`
	State     fleet.State `json:"state,omitempty"`
	Building  string      `json:"building,omitempty"`
	Room      string      `json:"room,omitempty"`
	PhoneOnly bool        `json:"phone_only,omitempty"`
}

func (a *iotAPI) boardView(id string) boardView {
	v := boardView{Lock: id}
	e, _, err := fleet.ParseEUI(id)
	if d, _, ok := a.fl.Device(e); err == nil && ok && d.Kind == fleet.KindLock {
		v = boardView{d.EUI, true, d.State, d.Building, d.Room, d.PhoneOnly}
	}
	return v
}

func (a *iotAPI) staffRooms(w http.ResponseWriter, r *http.Request) {
	out := []boardView{}
	for _, d := range a.fl.List(fleet.KindLock, r.URL.Query().Get("building")) {
		if d.Building != "" {
			out = append(out, boardView{d.EUI, true, d.State, d.Building, d.Room, d.PhoneOnly})
		}
	}
	writeJSON(w, 200, out)
}

// staffBoards says what the platform knows about the boards a phone hears.
func (a *iotAPI) staffBoards(w http.ResponseWriter, r *http.Request) {
	var b struct {
		Locks []string `json:"locks"`
	}
	if !strictBody(w, r, &b) {
		return
	}
	if len(b.Locks) > 32 {
		http.Error(w, "at most 32 locks", 400)
		return
	}
	out := []boardView{}
	for _, id := range b.Locks {
		out = append(out, a.boardView(id))
	}
	writeJSON(w, 200, out)
}

func (a *iotAPI) staffField(w http.ResponseWriter, r *http.Request) {
	var b struct {
		Lock string `json:"lock"`
	}
	if !strictBody(w, r, &b) {
		return
	}
	v := a.boardView(b.Lock)
	if !v.Known || v.Lock != b.Lock {
		http.Error(w, "board not in stock (import the factory file first)", 404)
		return
	}
	e, _, _ := fleet.ParseEUI(b.Lock)
	now := time.Now()
	a.mu.Lock()
	defer a.mu.Unlock()
	a.gc(now)
	a.staff[caller(r).Name+"|"+b.Lock] = newChallenge(w, e, now)
}

func (a *iotAPI) staffInstall(w http.ResponseWriter, r *http.Request) {
	var b struct {
		Lock      string `json:"lock"`
		Proof     string `json:"proof"`
		Building  string `json:"building"`
		Floor     int    `json:"floor"`
		Room      string `json:"room"`
		PhoneOnly bool   `json:"phone_only"`
	}
	if !strictBody(w, r, &b) {
		return
	}
	e, _, err := fleet.ParseEUI(b.Lock)
	key, ok := a.fl.AppKey(e)
	if err != nil || !ok {
		http.Error(w, "board not in stock (import the factory file first)", 404)
		return
	}
	now := time.Now().UTC()
	id := caller(r).Name + "|" + b.Lock
	a.mu.Lock()
	c := a.staff[id]
	delete(a.staff, id)
	a.mu.Unlock()
	if !c.proves(e, key, b.Proof, 0, now) { // mode 0: a board that belongs to no room
		http.Error(w, "board not verified, or still bound to a room: press its button and search again", 409)
		return
	}
	var d fleet.Device
	if b.PhoneOnly {
		d, err = a.fl.InstallPhone(e, b.Building, b.Floor, b.Room)
	} else {
		d, err = a.fl.InstallLock(e, b.Building, b.Floor, b.Room, false)
	}
	if err != nil {
		http.Error(w, err.Error(), 409)
		return
	}
	a.c.ensureFleetLock(e)
	a.reconcile()
	note(r, fmt.Sprintf("%s installed in %s-%s", d.EUI, d.Building, d.Room))
	a.deviceEvent(d, "installed", nil)
	out := map[string]any{"lock": d.EUI, "building": d.Building, "room": d.Room, "state": d.State, "gateway": d.Primary, "phone_only": d.PhoneOnly}
	if d.PhoneOnly {
		// No gateway will come by: the same phone activates it right away.
		p := &permission{device: d, lock: e, action: "activate", role: "technician", issuer: caller(r).Name,
			until: now.Add(10 * time.Minute), proven: now.Add(2 * time.Minute)}
		out["next"] = a.open(p, now)
	}
	writeJSON(w, 200, out)
}

// open starts a phone session without a ticket.
func (a *iotAPI) open(p *permission, now time.Time) map[string]any {
	token := rand.Text()
	out := p.info()
	out["session"] = token
	a.mu.Lock()
	defer a.mu.Unlock()
	a.gc(now)
	a.sessions[tokenHash(token)] = p
	return out
}

func (a *iotAPI) staffOrder(w http.ResponseWriter, r *http.Request) {
	if p := a.grant(w, r, true); p != nil {
		writeJSON(w, 201, a.open(p, time.Now()))
	}
}
