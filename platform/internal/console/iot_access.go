package console

import (
	"crypto/rand"
	"crypto/subtle"
	"errors"
	"fmt"
	"log"
	"maps"
	"net/http"
	"slices"
	"strings"
	"time"

	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
)

// All changes to the access file and session maps are serialized by iotAPI.mu.
// A grant authorizes one action on a particular installation. No role is
// inferred from the phone or from the existence of a WeChat binding.
type accessData struct {
	AppID    string
	Bindings map[uint32]identityBinding
	Grants   map[string]doorGrant
}

type doorGrant struct {
	Spec      grantSpec
	Device    fleet.Device
	CreatedAt time.Time
	EndedAt   time.Time
	State     string
	Prepared  string
}

type accessRuntime struct {
	wx         WeChatConfig
	data       accessData
	accounts   map[[32]byte]account
	challenges map[[32]byte]bindingChallenge
	logins     chan struct{}
}

func (a *iotAPI) initAccess(wx WeChatConfig) error {
	if (wx.AppID == "") != (wx.Secret == "") || strings.TrimSpace(wx.AppID) != wx.AppID || strings.TrimSpace(wx.Secret) != wx.Secret {
		return errors.New("set both SL_WX_APPID and SL_WX_SECRET, without surrounding whitespace")
	}
	a.wx = wx
	a.accounts = make(map[[32]byte]account)
	a.challenges = make(map[[32]byte]bindingChallenge)
	a.logins = make(chan struct{}, 32)
	a.data = accessData{Bindings: make(map[uint32]identityBinding), Grants: make(map[string]doorGrant)}
	if err := a.fl.LoadAccess(&a.data); err != nil {
		return err
	}
	if a.data.Bindings == nil || a.data.Grants == nil {
		return errors.New("invalid access registry")
	}
	if a.data.AppID != "" && a.data.AppID != wx.AppID {
		return errors.New("SL_WX_APPID missing or different from the access registry")
	}
	if wx.AppID != "" && a.data.AppID == "" {
		a.data.AppID = wx.AppID
		return a.fl.SaveAccess(a.data)
	}
	return nil
}

func (a *iotAPI) registerAccess(mux *http.ServeMux, partner, operator string) {
	for _, pattern := range []string{"GET /iot/v1/bindings", "POST /iot/v1/bindings", "DELETE /iot/v1/bindings/{user}"} {
		mux.Handle(pattern, protected(operator, http.HandlerFunc(a.bindings)))
	}
	for _, pattern := range []string{"GET /iot/v1/grants", "POST /iot/v1/grants", "DELETE /iot/v1/grants/{id}"} {
		mux.HandleFunc(pattern, func(w http.ResponseWriter, r *http.Request) {
			auth := []byte(r.Header.Get("Authorization"))
			ops := subtle.ConstantTimeCompare(auth, []byte("Bearer "+operator)) == 1
			if !ops && subtle.ConstantTimeCompare(auth, []byte("Bearer "+partner)) != 1 {
				http.Error(w, "unauthorized", 401)
				return
			}
			a.manageGrants(w, r, ops)
		})
	}
	mux.HandleFunc("POST /mobile/v1/login", a.login)
	for _, path := range []string{"grants", "select", "logout"} {
		mux.HandleFunc("POST /mobile/v1/"+path, a.accountAction)
	}
}

// Edits replace entire entries, never mutate the backing slices. Keep
// the old snapshot live until the replacement was successfully saved.
func (a *iotAPI) commit(w http.ResponseWriter, next accessData) bool {
	if err := a.fl.SaveAccess(next); err != nil {
		log.Printf("iot access save failed: %v", err)
		http.Error(w, "access registry write failed, check installation before retrying", 503)
		return false
	}
	a.data = next
	return true
}
func (a *iotAPI) putGrant(w http.ResponseWriter, id string, g doorGrant) bool {
	next := a.data
	next.Grants = maps.Clone(next.Grants)
	next.Grants[id] = g
	return a.commit(w, next)
}

func (g doorGrant) permission() *permission {
	e, _, _ := fleet.ParseEUI(g.Device.EUI)
	p := &permission{device: g.Device, lock: e, user: g.Spec.User, role: g.Spec.Role, action: g.Spec.Action,
		until: g.Spec.Until, grants: g.Spec.Grants, spares: g.Spec.Spares}
	if g.Prepared != "" {
		p.spare, _, _ = fleet.ParseEUI(g.Prepared)
	}
	return p
}
func (g doorGrant) state(fl *fleet.Fleet, now time.Time) string {
	if g.State != "" {
		return g.State
	}
	if !now.Before(g.Spec.Until) {
		return "expired"
	}
	if !g.permission().current(fl) {
		return "changed"
	}
	return "active"
}
func (g doorGrant) view(id, state string) map[string]any {
	v := g.permission().info()
	v["id"], v["user_id"], v["state"], v["created_at"] = id, g.Spec.User, state, g.CreatedAt
	if !g.EndedAt.IsZero() {
		v["ended_at"] = g.EndedAt
	}
	return v
}

// user=0 lists administrative rows, otherwise only this user's active grants.
func (a *iotAPI) grantList(user uint32, includeTech bool, now time.Time) []map[string]any {
	rows := make([]map[string]any, 0)
	for id, g := range a.data.Grants {
		if user != 0 && g.Spec.User != user || !includeTech && g.Spec.Role == "technician" {
			continue
		}
		state := g.state(a.fl, now)
		if user != 0 && state != "active" {
			continue
		}
		rows = append(rows, g.view(id, state))
	}
	slices.SortFunc(rows, func(x, y map[string]any) int {
		return y["created_at"].(time.Time).Compare(x["created_at"].(time.Time))
	})
	return rows
}

func (a *iotAPI) manageGrants(w http.ResponseWriter, r *http.Request, ops bool) {
	var body struct {
		grantSpec
		Lock string `json:"lock"`
	}
	if r.Method == "POST" && !strictBody(w, r, &body) {
		return
	}
	a.mu.Lock()
	defer a.mu.Unlock()
	now := time.Now().UTC()
	switch r.Method {
	case "GET":
		writeJSON(w, 200, map[string]any{"grants": a.grantList(0, ops, now)})
	case "POST":
		if body.Role == "" || body.Action == "" {
			http.Error(w, "explicit role and action required", 400)
			return
		}
		tech := body.Role == "technician"
		if tech && !ops {
			http.Error(w, "operator required", 403)
			return
		}
		lock, d, ok := a.installed(w, body.Lock)
		if !ok {
			return
		}
		p := a.makePermission(w, lock, d, body.grantSpec, tech, now)
		if p == nil {
			return
		}
		for _, g := range a.data.Grants {
			if g.Device.EUI != d.EUI {
				continue
			}
			// A single active field order per board prevents competing
			// technicians from each obtaining a destructive package.
			conflict := tech && g.Spec.Role == "technician" ||
				g.Spec.User == body.User && g.Spec.Role == body.Role && g.Spec.Action == body.Action
			if conflict && g.state(a.fl, now) == "active" {
				http.Error(w, "active grant or work order already exists", 409)
				return
			}
		}
		if tech {
			body.Until = p.until
			body.Spares, body.Replacement = p.spares, ""
		}
		d.BindMsgs, d.BindDone, d.Sealed = nil, nil, nil
		g := doorGrant{Spec: body.grantSpec, Device: d, CreatedAt: now}
		id := rand.Text()
		if !a.putGrant(w, id, g) {
			return
		}
		log.Printf("iot grant created id=%s user=%d role=%s lock=%s action=%s ops=%t", id, body.User, body.Role, d.EUI, body.Action, ops)
		writeJSON(w, 201, g.view(id, "active"))
	case "DELETE":
		id := r.PathValue("id")
		g, ok := a.data.Grants[id]
		if !ok || !ops && g.Spec.Role == "technician" {
			http.NotFound(w, r)
			return
		}
		if g.State == "" {
			g.State, g.EndedAt = "revoked", now
			if !a.putGrant(w, id, g) {
				return
			}
			for k, p := range a.sessions {
				if p.grantID == id {
					delete(a.sessions, k)
				}
			}
			log.Printf("iot revoked id=%s user=%d lock=%s ops=%t", id, g.Spec.User, g.Device.EUI, ops)
		}
		w.WriteHeader(204)
	}
}

func (a *iotAPI) revokeUserGrants(w http.ResponseWriter, lock uint64, user uint32, sync bool) bool {
	next := a.data
	dirty := false
	eui := fmt.Sprintf("%016x", lock)
	now := time.Now().UTC()
	for id, g := range a.data.Grants {
		if g.Device.EUI != eui || g.State != "" || !now.Before(g.Spec.Until) {
			continue
		}
		revoke := g.Spec.User == user && (g.Spec.Action == "open" || g.Spec.Action == "status")
		if sync && slices.ContainsFunc(g.Spec.Grants, func(c credentialRequest) bool { return c.User == user }) {
			revoke = true
		}
		if revoke {
			if !dirty {
				next.Grants = maps.Clone(next.Grants)
				dirty = true
			}
			g.State, g.EndedAt = "revoked", now
			next.Grants[id] = g
		}
	}
	return !dirty || a.commit(w, next)
}

func (a *iotAPI) grantCurrent(p *permission, now time.Time) bool {
	if p.grantID == "" {
		return true
	} // isolated one-time ticket mode
	acc, ok := a.accounts[p.account]
	g, found := a.data.Grants[p.grantID]
	return ok && found && acc.user == p.user && now.Before(acc.until) && g.State == "" &&
		g.Spec.User == p.user && g.Spec.Action == p.action && g.Spec.Role == p.role &&
		g.Device.EUI == p.device.EUI && now.Before(g.Spec.Until)
}

// Replacement advances the same named order to the new installation.
// No resident permissions follow the board, even if the room stays the same.
func (a *iotAPI) finishOrder(w http.ResponseWriter, p *permission, state string) bool {
	if p.grantID == "" {
		return true
	}
	g := a.data.Grants[p.grantID]
	g.State = state
	if state != "" {
		g.EndedAt = time.Now().UTC()
		g.Spec.Grants = nil
	} else {
		g.Device, g.Spec.Action, g.Spec.Spares = p.device, p.action, p.spares
		g.Prepared = ""
		if p.spare != 0 {
			g.Prepared = fmt.Sprintf("%016x", p.spare)
		}
	}
	return a.putGrant(w, p.grantID, g)
}
