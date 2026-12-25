package console

import (
	"context"
	"crypto/ecdh"
	"crypto/subtle"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"slices"
	"strings"

	"github.com/Gao-KD/smart-lock/platform/internal/dispatch"
	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
)

// Production devices (docs/manufacturing.md): import of the factory file,
// installation by scanning the labels (install.html on the installer's
// phone), gateway assignment, and the binding of factory-fresh locks.

// FleetOptions configure the fleet endpoints.
type FleetOptions struct {
	ImportKey    *ecdh.PrivateKey // decrypts the factory files
	InstallToken string           // required on /api/fleet/* when set (header X-Install-Token)
}

// ensureFleetLock adds an installed fleet lock to the console's lock table.
func (c *Console) ensureFleetLock(eui uint64) {
	fl := c.Reg.Fleet
	if fl == nil {
		return
	}
	d, _, ok := fl.Device(eui)
	if !ok || d.Kind != fleet.KindLock || d.Building == "" {
		return
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	l := c.locks[eui]
	if l == nil {
		l = &LockView{EUI: d.EUI}
		c.locks[eui] = l
	}
	l.Room, l.Floor = d.Building+"-"+d.Room, d.Floor
	if l.Gateway == "" || !l.LinkUp {
		l.Gateway = d.Primary
	}
}

// LoadFleet puts every installed fleet lock on the console (at start).
func (c *Console) LoadFleet() {
	if c.Reg.Fleet == nil {
		return
	}
	for _, d := range c.Reg.Fleet.List(fleet.KindLock, "") {
		if v, _, err := fleet.ParseEUI(d.EUI); err == nil {
			c.ensureFleetLock(v)
		}
	}
}

// sendBinding: a fleet lock came up on gateway gw; if it waits for its
// binding (install mode, or moved to other gateways), send the CONFIGs.
func (c *Console) sendBinding(eui uint64, gw string) {
	fl := c.Reg.Fleet
	if fl == nil || !fl.HasLock(eui) {
		return
	}
	c.bindMu.Lock() // link and uplink messages arrive in parallel
	defer c.bindMu.Unlock()
	d, _, _ := fl.Device(eui)
	if d.AwaitingTech {
		return
	}
	if d.State == fleet.StateBinding && len(d.BindMsgs) > 0 {
		for _, id := range d.BindMsgs {
			// Unknown: the platform restarted since, its queue is gone.
			if st, ok := c.Svc.Status(id); !slices.Contains(d.BindDone, id) && (!ok || st == dispatch.StatusExpired) {
				fl.ResetBinding(eui) // nobody will re-send them: start over
				break
			}
		}
	}
	reqs, err := fl.BindingRequests(eui, gw)
	if err != nil {
		c.AddEvent(eui, "alarm", "绑定消息生成失败: "+err.Error())
		return
	}
	if len(reqs) == 0 {
		return
	}
	var rs []dispatch.Request
	for _, r := range reqs {
		rs = append(rs, dispatch.Request{LockEUI: r.Lock, Cmd: dispatch.CmdConfig, TLV: r.TLV, Priority: dispatch.P2Management})
	}
	ids, err := c.Svc.Submit(context.Background(), rs)
	if err != nil {
		c.AddEvent(eui, "alarm", "绑定下发失败: "+err.Error())
		return
	}
	fl.BindingSent(eui, ids)
	c.AddEvent(eui, "cmd", fmt.Sprintf("经 %s 下发绑定：主网关 %s，备网关 %s（指令 %v）", gw, d.Primary, orDash(d.Backup), ids))
}

// resumeBinding: after a platform restart a connected lock sends no new
// "link up"; its next message (heartbeat at the latest) restarts a binding
// whose commands the old process took with it.
func (c *Console) resumeBinding(eui uint64, gw string) {
	if fl := c.Reg.Fleet; fl != nil && fl.Listed(eui, gw) {
		if d, _, ok := fl.Device(eui); ok && d.State == fleet.StateBinding {
			c.sendBinding(eui, gw)
		}
	}
}

func orDash(s string) string {
	if s == "" {
		return "-"
	}
	return s
}

func (c *Console) fleetAuth(opt FleetOptions, h http.HandlerFunc) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		if c.Reg.Fleet == nil {
			http.Error(w, "fleet registry not enabled (start the platform with -fleet)", http.StatusNotFound)
			return
		}
		if opt.InstallToken != "" {
			t := r.Header.Get("X-Install-Token")
			if subtle.ConstantTimeCompare([]byte(t), []byte(opt.InstallToken)) != 1 {
				http.Error(w, "install token required", http.StatusUnauthorized)
				return
			}
		}
		h(w, r)
	}
}

// RegisterFleet adds the /api/fleet endpoints.
func (c *Console) RegisterFleet(mux *http.ServeMux, opt FleetOptions) {
	mux.HandleFunc("POST /api/fleet/import", c.fleetAuth(opt, func(w http.ResponseWriter, r *http.Request) {
		if opt.ImportKey == nil {
			http.Error(w, "no import key (start the platform with -import-key)", http.StatusServiceUnavailable)
			return
		}
		var body io.Reader = http.MaxBytesReader(w, r.Body, 64<<20)
		if strings.HasPrefix(r.Header.Get("Content-Type"), "multipart/") {
			f, _, err := r.FormFile("file")
			if err != nil {
				http.Error(w, "multipart: field \"file\" missing", http.StatusBadRequest)
				return
			}
			defer f.Close()
			body = f
		}
		rep, err := c.Reg.Fleet.Import(body, opt.ImportKey)
		if err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		c.AddEvent(0, "system", fmt.Sprintf("导入出厂设备: 新增 %d，已存在 %d，错误 %d", rep.Added, rep.Skipped, len(rep.Errors)))
		writeJSON(w, http.StatusOK, rep)
	}))
	mux.HandleFunc("GET /api/fleet", c.fleetAuth(opt, func(w http.ResponseWriter, r *http.Request) {
		q := r.URL.Query()
		writeJSON(w, http.StatusOK, c.Reg.Fleet.List(fleet.Kind(q.Get("kind")), q.Get("building")))
	}))
	mux.HandleFunc("GET /api/fleet/devices/{code}", c.fleetAuth(opt, func(w http.ResponseWriter, r *http.Request) {
		eui, _, err := fleet.ParseEUI(r.PathValue("code"))
		if err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		d, _, ok := c.Reg.Fleet.Device(eui)
		if !ok {
			http.Error(w, "not registered", http.StatusNotFound)
			return
		}
		writeJSON(w, http.StatusOK, map[string]any{"device": d, "rssi": c.Reg.Fleet.RSSI(eui)})
	}))
	mux.HandleFunc("DELETE /api/fleet/devices/{code}", c.fleetAuth(opt, func(w http.ResponseWriter, r *http.Request) {
		eui, _, err := fleet.ParseEUI(r.PathValue("code"))
		if err == nil {
			err = c.Reg.Fleet.Delete(eui)
		}
		if err != nil {
			http.Error(w, err.Error(), http.StatusConflict)
			return
		}
		writeJSON(w, http.StatusOK, map[string]bool{"ok": true})
	}))
	// Installer: scanned label + where it is.
	mux.HandleFunc("POST /api/fleet/install", c.fleetAuth(opt, func(w http.ResponseWriter, r *http.Request) {
		var b struct {
			Code      string `json:"code"`
			Building  string `json:"building"`
			Floor     int    `json:"floor"`
			Room      string `json:"room"`
			Position  int    `json:"position"`
			Note      string `json:"note"`
			Replace   bool   `json:"replace"`
			PhoneOnly bool   `json:"phone_only"`
		}
		if !decode(w, r, &b) {
			return
		}
		eui, kind, err := fleet.ParseEUI(b.Code)
		if err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		if kind == "" {
			d, _, ok := c.Reg.Fleet.Device(eui)
			if !ok {
				http.Error(w, "not registered (import the factory file first)", http.StatusNotFound)
				return
			}
			kind = d.Kind
		}
		var d fleet.Device
		if b.PhoneOnly {
			if kind != fleet.KindLock || b.Replace {
				http.Error(w, "phone_only requires an uninstalled lock", 400)
				return
			}
			d, err = c.Reg.Fleet.InstallPhone(eui, b.Building, b.Floor, b.Room)
		} else if kind == fleet.KindGateway {
			d, err = c.Reg.Fleet.InstallGateway(eui, b.Building, b.Floor, b.Position, b.Note)
		} else {
			d, err = c.Reg.Fleet.InstallLock(eui, b.Building, b.Floor, b.Room, b.Replace)
		}
		if err != nil {
			http.Error(w, err.Error(), http.StatusConflict)
			return
		}
		if kind == fleet.KindLock {
			c.ensureFleetLock(eui)
			c.AddEvent(eui, "system", fmt.Sprintf("扫码安装: 门锁 %s 装在 %s-%s，主网关 %s，备网关 %s", d.EUI, d.Building, d.Room, orDash(d.Primary), orDash(d.Backup)))
		} else {
			c.AddEvent(0, "system", fmt.Sprintf("扫码安装: 网关 %s 装在 %s 栋 %d 层 位置 %d", d.ID, d.Building, d.Floor, d.Position))
		}
		writeJSON(w, http.StatusOK, d)
	}))
	// Gateways of a lock by hand ({"auto": true} gives it back to the RSSI).
	mux.HandleFunc("POST /api/fleet/assign", c.fleetAuth(opt, func(w http.ResponseWriter, r *http.Request) {
		var b struct {
			Lock    string `json:"lock"`
			Primary string `json:"primary"`
			Backup  string `json:"backup"`
			Auto    bool   `json:"auto"`
		}
		if !decode(w, r, &b) {
			return
		}
		eui, _, err := fleet.ParseEUI(b.Lock)
		if err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		d, err := c.Reg.Fleet.Assign(eui, b.Primary, b.Backup, b.Auto)
		if err != nil {
			http.Error(w, err.Error(), http.StatusConflict)
			return
		}
		c.ensureFleetLock(eui)
		// a bound lock that is connected gets its new binding right away
		c.mu.Lock()
		l := c.locks[eui]
		up, via := l != nil && l.LinkUp, ""
		if up {
			via = l.Gateway
		}
		c.mu.Unlock()
		if up {
			c.sendBinding(eui, via)
		}
		d, _, _ = c.Reg.Fleet.Device(eui)
		writeJSON(w, http.StatusOK, d)
	}))
}

// FleetGatewayConfigs: down/gw of the given fleet gateways (all if ids is nil).
func FleetGatewayConfigs(fl *fleet.Fleet, ids []string) map[string]json.RawMessage {
	out := map[string]json.RawMessage{}
	if fl == nil {
		return out
	}
	if ids == nil {
		ids = fl.GatewayIDs()
	}
	for _, id := range ids {
		cfg, ok, err := fl.GatewayConfig(id)
		if !ok || err != nil {
			continue
		}
		b, _ := json.Marshal(cfg)
		out[id] = b
	}
	return out
}
