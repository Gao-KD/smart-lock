package console

import (
	"bytes"
	"crypto/rand"
	"fmt"
	"log"
	"net/http"
	"slices"
	"strings"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/platform/internal/dispatch"
	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
	"github.com/Gao-KD/smart-lock/platform/internal/store"
)

// A rollout upgrades the locks of one building. The first lock goes alone;
// only when it runs the new version do the others follow, one per gateway.
// Locks that are offline get their turn when they are back. When too many
// fail it pauses and waits for a person.

const (
	rollActive  = "active"
	rollPaused  = "paused"
	rollStopped = "stopped"
	rollDone    = "done"

	rollTries    = 2                // per lock
	rollParallel = 8                // transfers in the whole school
	rollStuck    = 10 * time.Minute // a transfer without progress
	rolloutsDoc  = "rollouts"
)

type rollout struct {
	ID       string    `json:"id"`
	Image    string    `json:"image_id"`
	Version  string    `json:"version"`
	Building string    `json:"building"`
	By       string    `json:"by"`
	At       time.Time `json:"created_at"`
	StartAt  time.Time `json:"start_at"`
	State    string    `json:"state"`
	Reason   string    `json:"reason,omitempty"`

	Upgraded map[string]bool   `json:"upgraded"` // locks this rollout brought to the version
	Tries    map[string]int    `json:"tries"`    // failed attempts
	Failed   map[string]string `json:"failed"`   // given up, and why
	counted  map[string]uint32 // the attempt that is in Tries already
}

func (a *iotAPI) recallOTA() error {
	if err := a.st.Images(func(m store.Image, data []byte) {
		ver, err := parseFwVer(m.Version)
		if err != nil {
			return
		}
		a.c.keepImage(newImage(m.Version, ver, data, m.FromHQ, m.Uploaded))
	}); err != nil {
		return err
	}
	if err := a.st.Doc(rolloutsDoc, &a.rollouts); err != nil {
		return err
	}
	for _, r := range a.rollouts {
		r.counted = map[string]uint32{}
	}
	return a.st.Doc(hqAccessDoc, &a.hqAccess)
}

func (a *iotAPI) saveRollouts() error { return a.st.PutDoc(rolloutsDoc, a.rollouts) }

// behind: the lock runs something older. A newer lock is never set back.
func (a *iotAPI) behind(eui uint64, d fleet.Device, want []byte) bool {
	have, err := parseFwVer(a.c.firmware(eui, d.FW))
	return err != nil || bytes.Compare(have, want) < 0
}

type rollView struct {
	*rollout
	Total   int      `json:"total"`
	Done    int      `json:"done"`
	Running []string `json:"running"`
	Offline []string `json:"offline"`
	Waiting int      `json:"waiting"` // for their turn
	Broken  []string `json:"failed_rooms"`
	Phone   int      `json:"phone_only"` // cannot be upgraded from here
}

// look walks over the locks of the building. Called with rollMu held.
func (a *iotAPI) look(r *rollout, each func(eui uint64, d fleet.Device, s *otaSession)) rollView {
	v := rollView{rollout: r, Running: []string{}, Offline: []string{}, Broken: []string{}}
	want, _ := parseFwVer(r.Version)
	for _, d := range a.fl.List(fleet.KindLock, r.Building) {
		if d.Building != r.Building {
			continue
		}
		if d.PhoneOnly {
			v.Phone++
			continue
		}
		if d.State != fleet.StateBound || d.Primary == "" {
			continue
		}
		v.Total++
		eui, _, _ := fleet.ParseEUI(d.EUI)
		if !a.behind(eui, d, want) {
			v.Done++
			continue
		}
		if r.Failed[d.EUI] != "" {
			v.Broken = append(v.Broken, d.Room+"："+r.Failed[d.EUI])
			continue
		}
		var s *otaSession
		a.c.ops.mu.Lock()
		if x := a.c.ops.ota[eui]; x != nil && x.Image == r.Image && !x.Started.Before(r.StartAt) {
			cp := *x
			s = &cp
		}
		a.c.ops.mu.Unlock()
		switch {
		case !a.online(eui):
			v.Offline = append(v.Offline, d.Room)
		case s != nil && (s.State == "begin" || s.State == "transfer" || s.State == "applying"):
			v.Running = append(v.Running, d.Room)
		default:
			v.Waiting++
		}
		if each != nil {
			each(eui, d, s)
		}
	}
	return v
}

// rollOn does the next steps of every active rollout.
func (a *iotAPI) rollOn(now time.Time) {
	a.rollMu.Lock()
	defer a.rollMu.Unlock()
	changed := false
	busy, transfers := map[string]bool{}, 0 // gateways relaying a file already
	a.c.ops.mu.Lock()
	for _, s := range a.c.ops.ota {
		if (s.State == "begin" || s.State == "transfer") && now.Sub(s.Updated) < rollStuck {
			busy[s.Gateway] = true
			transfers++
		}
	}
	a.c.ops.mu.Unlock()
	for _, r := range a.rollouts {
		if r.State != rollActive || now.Before(r.StartAt) {
			continue
		}
		type job struct {
			eui uint64
			gw  string
		}
		var ready []job
		running := 0
		v := a.look(r, func(eui uint64, d fleet.Device, s *otaSession) {
			if s != nil {
				failed := s.State == "failed" || s.State == "aborted"
				if (s.State == "begin" || s.State == "transfer") && now.Sub(s.Updated) >= rollStuck && a.online(eui) {
					failed, s.Reason = true, "传输没有进展"
					a.c.otaFail(eui, a.c.otaSessionFor(eui), s.Reason)
				}
				switch {
				case failed && r.counted[d.EUI] != s.OTAID:
					r.counted[d.EUI] = s.OTAID
					r.Tries[d.EUI]++
					changed = true
					if r.Tries[d.EUI] >= rollTries {
						r.Failed[d.EUI] = s.Reason
						return
					}
				case failed:
				case s.State == "confirmed":
					if now.Sub(s.Updated) > time.Minute { // it says so, but its version is still the old one
						r.Failed[d.EUI], changed = "升级后的版本与填写的不一致", true
					}
					return
				default:
					if s.State != "waiting" { // for the connection
						running++
					}
					return
				}
			}
			a.c.mu.Lock()
			l := a.c.locks[eui]
			gw, up := "", l != nil && l.LinkUp
			if l != nil {
				gw = l.Gateway
			}
			a.c.mu.Unlock()
			if up {
				ready = append(ready, job{eui, gw})
			}
		})
		for _, d := range a.fl.List(fleet.KindLock, r.Building) {
			if eui, _, _ := fleet.ParseEUI(d.EUI); !r.Upgraded[d.EUI] && a.confirmed(eui, r) {
				r.Upgraded[d.EUI], changed = true, true
			}
		}
		if n := len(r.Failed); n >= 3 && n*5 >= n+len(r.Upgraded) {
			r.State, r.Reason, changed = rollPaused, fmt.Sprintf("%d 把门锁升级失败", n), true
			continue
		}
		if v.Done+len(r.Failed) >= v.Total {
			r.State, changed = rollDone, true
			continue
		}
		for _, j := range ready {
			if busy[j.gw] || transfers >= rollParallel || len(r.Upgraded) == 0 && running > 0 {
				continue
			}
			if _, err := a.c.startOTA(j.eui, r.Image, time.Time{}); err != nil {
				log.Printf("rollout %s lock=%016x: %v", r.ID, j.eui, err)
				continue
			}
			a.c.ops.mu.Lock()
			a.c.ops.ota[j.eui].Gateway = j.gw
			a.c.ops.mu.Unlock()
			busy[j.gw] = true
			transfers++
			running++
		}
	}
	if changed {
		if err := a.saveRollouts(); err != nil {
			log.Printf("iot store: %v", err)
		}
	}
}

func (a *iotAPI) confirmed(eui uint64, r *rollout) bool {
	a.c.ops.mu.Lock()
	defer a.c.ops.mu.Unlock()
	s := a.c.ops.ota[eui]
	return s != nil && s.Image == r.Image && s.State == "confirmed" && !s.Started.Before(r.StartAt)
}

// pauseImage: the file is gone, nothing more can be sent.
func (a *iotAPI) pauseImage(image, why string) {
	a.rollMu.Lock()
	defer a.rollMu.Unlock()
	for _, r := range a.rollouts {
		if r.Image == image && (r.State == rollActive || r.State == rollPaused) {
			r.State, r.Reason = rollStopped, why
			a.abort(r)
		}
	}
	if err := a.saveRollouts(); err != nil {
		log.Printf("iot store: %v", err)
	}
}

// abort ends the transfers of r. A lock that restarts already goes on; it is
// safe at any point.
func (a *iotAPI) abort(r *rollout) {
	for _, d := range a.fl.List(fleet.KindLock, r.Building) {
		eui, _, _ := fleet.ParseEUI(d.EUI)
		a.c.ops.mu.Lock()
		s := a.c.ops.ota[eui]
		hit := s != nil && s.Image == r.Image && (s.State == "begin" || s.State == "transfer" || s.State == "waiting")
		var id uint32
		if hit {
			id, s.State, s.Reason, s.Updated = s.OTAID, "aborted", "升级已停止", time.Now()
		}
		a.c.ops.mu.Unlock()
		if hit {
			_, _ = a.c.Svc.Submit(reqCtx(), []dispatch.Request{{LockEUI: eui, Cmd: slp.CmdOTAAbort,
				TLV: slp.EncodeTLV([]slp.TLV{slp.U32(slp.TLVOTAID, id)}), Priority: dispatch.P2Management}})
		}
	}
}

func (a *iotAPI) rolloutList(w http.ResponseWriter, _ *http.Request) {
	a.rollMu.Lock()
	defer a.rollMu.Unlock()
	out := []rollView{}
	for _, r := range slices.Backward(a.rollouts) {
		out = append(out, a.look(r, nil))
	}
	writeJSON(w, 200, out) // under the lock: the views share the maps
}

func (a *iotAPI) rolloutAdd(w http.ResponseWriter, r *http.Request) {
	var b struct {
		Image    string    `json:"image_id"`
		Building string    `json:"building"`
		StartAt  time.Time `json:"start_at"` // empty: now
	}
	if !strictBody(w, r, &b) {
		return
	}
	a.c.ops.mu.Lock()
	img := a.c.ops.images[b.Image]
	a.c.ops.mu.Unlock()
	if img == nil || strings.TrimSpace(b.Building) == "" {
		http.Error(w, "image_id and building required", 400)
		return
	}
	now := time.Now().UTC()
	if b.StartAt.Before(now) {
		b.StartAt = now
	}
	if b.StartAt.After(now.Add(30 * 24 * time.Hour)) {
		http.Error(w, "start_at: within 30 days", 400)
		return
	}
	x := &rollout{ID: strings.ToLower(rand.Text()[:10]), Image: img.ID, Version: img.Version, Building: b.Building, By: caller(r).Name, At: now,
		StartAt: b.StartAt.UTC(), State: rollActive, Upgraded: map[string]bool{}, Tries: map[string]int{}, Failed: map[string]string{}, counted: map[string]uint32{}}
	a.rollMu.Lock()
	defer a.rollMu.Unlock()
	for _, o := range a.rollouts {
		if o.Building == b.Building && (o.State == rollActive || o.State == rollPaused) {
			http.Error(w, "this building has an unfinished upgrade", 409)
			return
		}
	}
	v := a.look(x, nil)
	if v.Total == 0 || v.Done == v.Total {
		http.Error(w, "no lock of this building can be upgraded to this version", 409)
		return
	}
	before := a.rollouts
	a.rollouts = append(slices.Clone(a.rollouts), x)
	if n := len(a.rollouts); n > 50 { // finished long ago
		if i := slices.IndexFunc(a.rollouts, func(o *rollout) bool { return o.State == rollDone || o.State == rollStopped }); i >= 0 {
			a.rollouts = slices.Delete(a.rollouts, i, i+1)
		}
	}
	if err := a.saveRollouts(); err != nil {
		a.rollouts = before
		log.Printf("iot store: %v", err)
		http.Error(w, "storage error", 500)
		return
	}
	note(r, fmt.Sprintf("%s: %s to %s from %s", x.ID, x.Building, x.Version, x.StartAt.Format(time.RFC3339)))
	writeJSON(w, 201, v)
}

// rolloutAct: resume gives failed locks another chance.
func (a *iotAPI) rolloutAct(w http.ResponseWriter, r *http.Request) {
	a.rollMu.Lock()
	defer a.rollMu.Unlock()
	i := slices.IndexFunc(a.rollouts, func(o *rollout) bool { return o.ID == r.PathValue("id") })
	if i < 0 {
		http.NotFound(w, r)
		return
	}
	x := a.rollouts[i]
	switch act := r.PathValue("action"); {
	case act == "stop" && (x.State == rollActive || x.State == rollPaused):
		x.State, x.Reason = rollStopped, ""
		a.abort(x)
	case act == "resume" && x.State == rollPaused:
		x.State, x.Reason, x.Tries, x.Failed = rollActive, "", map[string]int{}, map[string]string{}
	default:
		http.Error(w, "not possible in this state", 409)
		return
	}
	if err := a.saveRollouts(); err != nil {
		log.Printf("iot store: %v", err)
		http.Error(w, "storage error", 500)
		return
	}
	note(r, x.Building+" to "+x.Version)
	writeJSON(w, 200, a.look(x, nil))
}
