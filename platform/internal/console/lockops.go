package console

// Per-lock operations of the lock integration protocol v1.1
// (docs/ble/lock-protocol.md): bind, queries, time sync, factory reset, the
// phone maintenance package, and the decoded device data the answers carry.
// OTA is in ota.go.
//
// Every operation is an end-to-end (K_app) command that goes through the
// dispatch service to the lock's current gateway, or, for the maintenance
// package, is sealed here and handed to the installer's phone, which relays
// it over BLE (section 11.5) and uploads the lock's answers.

import (
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"log"
	"net/http"
	"sync"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/ble"
	"github.com/Gao-KD/smart-lock/common/slpgo/simnet"
	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/platform/internal/dispatch"
	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
)

func init() {
	for k, v := range map[uint8]string{
		slp.CmdCredQuery: "查询凭证", slp.CmdConfigGet: "读取配置", slp.CmdDevInfo: "设备信息查询",
		slp.CmdFactoryReset: "恢复出厂", slp.CmdOTABegin: "固件升级开始", slp.CmdOTAApply: "固件升级应用",
		slp.CmdOTAAbort: "固件升级中止", slp.CmdOTAQuery: "固件升级进度查询",
	} {
		dispatch.CmdNames[k] = v
	}
}

// BindingView is one entry of the lock's binding table.
type BindingView struct {
	Gateway string `json:"gateway,omitempty"`
	EUI     string `json:"eui"`
	Addr    string `json:"addr"`
	Role    string `json:"role"`
}

// DeviceView is what the lock last told us about itself (DEV_INFO,
// CONFIG_GET, STATUS, OTA answers, BOOT heartbeat).
type DeviceView struct {
	FwVer      string         `json:"fw_ver,omitempty"`
	HwVer      int            `json:"hw_ver,omitempty"`
	Model      string         `json:"model,omitempty"`
	Bound      *bool          `json:"bound,omitempty"`
	UptimeS    uint32         `json:"uptime_s,omitempty"`
	ResetCause string         `json:"reset_cause,omitempty"`
	OTASlot    uint32         `json:"ota_slot_bytes,omitempty"`
	Bindings   []BindingView  `json:"bindings,omitempty"`
	Config     map[string]int `json:"config,omitempty"`
	CredQuery  string         `json:"cred_query,omitempty"`
	UpdatedAt  time.Time      `json:"updated_at"`
	AuthNo     uint32         `json:"factory_reset_auth_no"`
	ResetAt    time.Time      `json:"factory_reset_at,omitempty"`
	ResetScope string         `json:"factory_reset_scope,omitempty"`

	resetBits uint8 // scope of the last FACTORY_RESET issued
}

type opsState struct {
	mu       sync.Mutex
	dev      map[uint64]*DeviceView
	ota      map[uint64]*otaSession
	images   map[string]*otaImage
	maint    uint32           // message ids of maintenance packages (own range)
	maintCmd map[uint32]uint8 // their commands
	otaSeq   uint32
}

func (o *opsState) device(eui uint64) *DeviceView {
	if o.dev == nil {
		o.dev = map[uint64]*DeviceView{}
	}
	d := o.dev[eui]
	if d == nil {
		d = &DeviceView{}
		o.dev[eui] = d
	}
	return d
}

var resetCauses = []string{"上电", "看门狗", "软件重启", "欠压", "异常", "复位脚"}

var cfgNames = map[uint8]string{slp.TLVCfgAutolockS: "autolock_s", slp.TLVCfgVolume: "volume", slp.TLVCfgRemote: "remote",
	slp.TLVCfgWrongLimit: "wrong_limit", slp.TLVCfgLockoutS: "lockout_s", slp.TLVCfgHeartbeatS: "heartbeat_s",
	slp.TLVCfgDoorAlarmS: "door_alarm_s", slp.TLVCfgTZOffset: "tz_offset_min"}

func fwVer(v []byte) string {
	if len(v) != 4 {
		return ""
	}
	return fmt.Sprintf("%d.%d.%d+%d", v[0], v[1], v[2], v[3])
}

func (c *Console) gatewayName(gwEUI uint64) string {
	l := c.Reg.Layout
	for g := 1; g <= l.Gateways(); g++ {
		if simnet.GatewayEUI(l.Building, g) == gwEUI {
			return simnet.GatewayID(l.Building, g)
		}
	}
	return ""
}

// onOpsUplink takes the v1.1 fields out of any accepted uplink of a lock.
// Called without c.mu held.
func (c *Console) onOpsUplink(eui uint64, m *slp.AppMsg) {
	c.ops.mu.Lock()
	d := c.ops.device(eui)
	touched, had := false, d.FwVer
	var bindings []BindingView
	cfg := map[string]int{}
	for _, t := range m.TLV {
		v := t.Value
		switch t.Type {
		case slp.TLVFwVer:
			d.FwVer = fwVer(v)
		case slp.TLVHwVer:
			if len(v) == 1 {
				d.HwVer = int(v[0])
			}
		case slp.TLVModel:
			d.Model = string(v)
		case slp.TLVBindState:
			if len(v) == 1 {
				b := v[0] == slp.BindBound
				d.Bound = &b
			}
		case slp.TLVUptimeS:
			if len(v) == 4 {
				d.UptimeS = binary.LittleEndian.Uint32(v)
			}
		case slp.TLVResetCause:
			if len(v) == 1 && int(v[0]) < len(resetCauses) {
				d.ResetCause = resetCauses[v[0]]
			}
		case slp.TLVOTASize:
			if m.Cmd == slp.RspResult && len(v) == 4 && m.MsgID != 0 && c.isCmd(m.MsgID, slp.CmdDevInfo) {
				d.OTASlot = binary.LittleEndian.Uint32(v)
			}
		case ble.TLVCfgBLEGateway:
			if len(v) == 15 {
				ge := binary.LittleEndian.Uint64(v)
				role := "primary"
				if v[14] == ble.RoleBackup {
					role = "backup"
				}
				bindings = append(bindings, BindingView{Gateway: c.gatewayName(ge), EUI: fmt.Sprintf("%016x", ge),
					Addr: fmt.Sprintf("%02x:%02x:%02x:%02x:%02x:%02x", v[13], v[12], v[11], v[10], v[9], v[8]), Role: role})
			}
		}
		if name, ok := cfgNames[t.Type]; ok {
			switch len(v) {
			case 1:
				cfg[name] = int(v[0])
			case 2:
				if t.Type == slp.TLVCfgTZOffset {
					cfg[name] = int(int16(binary.LittleEndian.Uint16(v)))
				} else {
					cfg[name] = int(binary.LittleEndian.Uint16(v))
				}
			}
		}
		touched = true
	}
	isDevInfo := m.Cmd == slp.RspResult && c.isCmd(m.MsgID, slp.CmdDevInfo)
	if isDevInfo {
		d.Bindings = bindings
		b := len(bindings) > 0
		if d.Bound == nil {
			d.Bound = &b
		}
	}
	if m.Cmd == slp.RspResult && c.isCmd(m.MsgID, slp.CmdConfigGet) {
		d.Config = cfg
	} else if len(cfg) > 0 {
		if d.Config == nil {
			d.Config = map[string]int{}
		}
		for k, v := range cfg {
			d.Config[k] = v
		}
	}
	if m.Cmd == slp.RspResult && c.isCmd(m.MsgID, slp.CmdCredQuery) {
		res, _ := m.U8(slp.TLVResult)
		n, _ := m.U16(slp.TLVCount)
		if cc, ok := m.U16(slp.TLVCredCount); ok {
			n = cc
		}
		d.CredQuery = fmt.Sprintf("%s, %d 条", slp.ResultNames[res], n)
	}
	if touched {
		d.UpdatedAt = time.Now()
	}
	unbound := false
	if m.Cmd == slp.RspResult && c.isCmd(m.MsgID, slp.CmdFactoryReset) {
		res, _ := m.U8(slp.TLVResult)
		unbound = res == slp.ResultOK && d.resetBits&slp.ResetBinding != 0
		if unbound {
			f := false
			d.Bound, d.Bindings = &f, nil
		}
	}
	now := d.FwVer
	c.ops.mu.Unlock()
	if now != had && c.iot != nil {
		if err := c.iot.st.SetFirmware(eui, now); err != nil {
			log.Printf("iot store: %v", err)
		}
	}
	if unbound && c.Reg.Fleet != nil && c.Reg.Fleet.HasLock(eui) {
		c.Reg.Fleet.Unbound(eui) // back to install mode: bind again from the install page
		c.AddEvent(eui, "cmd", "恢复出厂完成，门锁回到待绑定状态")
	}
	c.otaOnUplink(eui, m)
}

// isCmd: was msgID a command of this kind? Caller holds c.ops.mu.
func (c *Console) isCmd(msgID uint32, cmd uint8) bool {
	if msgID >= maintMsgBase {
		return c.ops.maintCmd[msgID] == cmd
	}
	r, ok := c.Svc.Record(msgID)
	return ok && r.Cmd == cmd
}

// ---- binding ----

// bindingTLVs are the CONFIG payloads that bind a lock to primary (+ backup):
// first the table and the primary's group keys, then the backup's group keys
// (section 13.4: one CONFIG cannot hold both sets).
func bindingTLVs(primary, backup uint64) [][]byte {
	gwTLV := func(gw uint64, role uint8) slp.TLV { return ble.GatewayTLV(gw, simnet.BLEAddr(gw), role) }
	grpTLV := func(gw uint64) slp.TLV {
		v := binary.LittleEndian.AppendUint64(nil, gw)
		v = append(v, simnet.Key(simnet.TagGrpLink, gw)...)
		v = append(v, simnet.Key(simnet.TagGrpApp, gw)...)
		return slp.TLV{Type: ble.TLVCfgBLEGroup, Value: v}
	}
	first := []slp.TLV{gwTLV(primary, ble.RolePrimary)}
	if backup != 0 {
		first = append(first, gwTLV(backup, ble.RoleBackup))
	}
	out := [][]byte{slp.EncodeTLV(append(first, grpTLV(primary)))}
	if backup != 0 {
		out = append(out, slp.EncodeTLV([]slp.TLV{grpTLV(backup)}))
	}
	return out
}

// layoutBinding is the default assignment of the simulated building.
// Production: the fleet registry (install page, RSSI-based assignment).
func (c *Console) layoutBinding(eui uint64) (primary, backup uint64, err error) {
	b, f, r, ok := simnet.SplitLockEUI(eui)
	l := c.Reg.Layout
	if !ok || b != l.Building || l.LocksPerGW <= 0 {
		return 0, 0, fmt.Errorf("no gateway assignment for %016x", eui)
	}
	primary = simnet.GatewayEUI(b, l.BLEPrimary(f, r))
	if g := l.BLEBackup(f, r); g > 0 {
		backup = simnet.GatewayEUI(b, g)
	}
	return primary, backup, nil
}

// bindFleetLock: a fleet lock is bound to the gateways the fleet registry
// gives it (pinned by hand when primary is set, else the RSSI choice).
// The CONFIGs go out now if the lock is connected, else when it is next
// seen (sendBinding on its uplink).
func (c *Console) bindFleetLock(w http.ResponseWriter, eui uint64, primary, backup string) {
	fl := c.Reg.Fleet
	d, _, _ := fl.Device(eui)
	var err error
	switch {
	case primary != "":
		d, err = fl.Assign(eui, primary, backup, false)
	case d.State == fleet.StateInstalled:
		d, err = fl.Assign(eui, "", "", true)
	case d.Primary == "":
		err = fmt.Errorf("lock %s is %s: install it to a room first", d.EUI, d.State)
	}
	if err != nil {
		http.Error(w, err.Error(), http.StatusBadRequest)
		return
	}
	c.ensureFleetLock(eui)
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
	d, _, _ = fl.Device(eui)
	writeJSON(w, http.StatusAccepted, map[string]any{"msg_ids": d.BindMsgs, "primary": d.Primary, "backup": d.Backup,
		"state": d.State, "sent": up && len(d.BindMsgs) > 0})
}

func (c *Console) gatewayByName(name string) (uint64, error) {
	if name == "" {
		return 0, nil
	}
	return gatewayEUI(name)
}

// ---- maintenance package (phone relay, section 11.5 / 13.3) ----

const maintMsgBase = 0xC0000000

type maintMsg struct {
	MsgID uint32 `json:"msg_id"`
	Name  string `json:"name"`
	Relay string `json:"relay_down"` // hex: 0x05 | sealed downlink, write to PHONE_RX as is
}

type maintPackage struct {
	Lock     string     `json:"lock"`
	ValidTo  time.Time  `json:"valid_to"`
	TokenPub string     `json:"token_pub"` // hex, 9 bytes
	PhoneKey string     `json:"phone_key"` // hex, K_ph (16 bytes): keep in the app's secure storage
	Messages []maintMsg `json:"messages"`
}

func (c *Console) maintPackage(eui uint64, ops []string, hours int, resetScope uint8) (maintPackage, error) {
	if hours <= 0 || hours > 72 {
		hours = 72
	}
	validTo := time.Now().Add(time.Duration(hours) * time.Hour)
	pub := ble.PhonePub(0, validTo, ble.TokenFMaint)
	kApp := AppKey(c.Reg.Fleet, eui)
	pkg := maintPackage{Lock: fmt.Sprintf("%016x", eui), ValidTo: validTo, TokenPub: hex.EncodeToString(pub),
		PhoneKey: hex.EncodeToString(ble.PhoneKey(kApp, eui, pub))}
	add := func(name string, cmd uint8, tlv []byte) uint32 {
		c.ops.mu.Lock()
		c.ops.maint++
		id := maintMsgBase + c.ops.maint
		if c.ops.maintCmd == nil {
			c.ops.maintCmd = map[uint32]uint8{}
		}
		c.ops.maintCmd[id] = cmd
		c.ops.mu.Unlock()
		sealed := slp.SealDownRaw(kApp, eui, cmd, id, uint32(validTo.Unix()), tlv)
		pkg.Messages = append(pkg.Messages, maintMsg{MsgID: id, Name: name, Relay: hex.EncodeToString(append([]byte{ble.PhRelayDown}, sealed...))})
		return id
	}
	add("校时", slp.CmdTimeSync, slp.EncodeTLV([]slp.TLV{slp.U32(slp.TLVUnixTime, uint32(time.Now().Unix()))}))
	for _, op := range ops {
		switch op {
		case "bind":
			if fl := c.Reg.Fleet; fl != nil && fl.HasLock(eui) {
				// fleet lock: the gateways the install page assigned
				d, _, _ := fl.Device(eui)
				reqs, err := fl.BindingRequests(eui, d.Primary)
				if err != nil {
					return pkg, err
				}
				if len(reqs) == 0 {
					return pkg, fmt.Errorf("lock %s is %s: assign its gateways first (or it has a binding in flight)", d.EUI, d.State)
				}
				var ids []uint32
				for i, r := range reqs {
					ids = append(ids, add(fmt.Sprintf("绑定 %d/%d", i+1, len(reqs)), slp.CmdConfig, r.TLV))
				}
				fl.BindingSent(eui, ids)
				continue
			}
			p, b, err := c.layoutBinding(eui)
			if err != nil {
				return pkg, err
			}
			for i, tlv := range bindingTLVs(p, b) {
				add(fmt.Sprintf("绑定 %d/%d", i+1, len(bindingTLVs(p, b))), slp.CmdConfig, tlv)
			}
		case "status":
			add("状态查询", slp.CmdStatus, nil)
		case "devinfo":
			add("设备信息", slp.CmdDevInfo, nil)
		case "factory-reset":
			no := c.nextAuthNo(eui, resetScope)
			add("恢复出厂", slp.CmdFactoryReset, slp.EncodeTLV([]slp.TLV{slp.U32(slp.TLVAuthNo, no), slp.U8(slp.TLVResetScope, resetScope)}))
		default:
			return pkg, fmt.Errorf("unknown op %q (bind, status, devinfo, factory-reset)", op)
		}
	}
	return pkg, nil
}

// maintUpload takes the RELAY_UP messages the phone collected.
func (c *Console) maintUpload(eui uint64, relays []string) (int, error) {
	n := 0
	for _, h := range relays {
		b, err := hex.DecodeString(h)
		if err != nil || len(b) < 2 || b[0] != ble.PhRelayUp {
			return n, fmt.Errorf("not a RELAY_UP: %q", h)
		}
		seq, m, err := slp.OpenUp(AppKey(c.Reg.Fleet, eui), eui, b[1:])
		if err != nil {
			return n, fmt.Errorf("RELAY_UP failed the end-to-end MIC")
		}
		c.onLockUplink(eui, upMsg{LockEUI: fmt.Sprintf("%016x", eui), AppPayload: b[1:]})
		res, _ := m.U8(slp.TLVResult)
		c.AddEvent(eui, "cmd", fmt.Sprintf("手机维护回执 (指令 %d, 上行序号 %d): %s", m.MsgID, seq, slp.ResultNames[res]))
		n++
	}
	return n, nil
}

// ---- factory reset ----

var resetScopes = map[string]uint8{"all": slp.ResetAll, "creds": slp.ResetCreds,
	"data": slp.ResetCreds | slp.ResetConfig | slp.ResetLogs}

func (c *Console) nextAuthNo(eui uint64, scope uint8) uint32 {
	c.ops.mu.Lock()
	defer c.ops.mu.Unlock()
	d := c.ops.device(eui)
	if d.AuthNo == 0 {
		// Production: the persisted per-lock counter. Here: the clock, so
		// a restarted platform never issues a smaller number.
		d.AuthNo = uint32(time.Now().Unix())
	}
	d.AuthNo++
	d.ResetAt = time.Now()
	d.ResetScope = fmt.Sprintf("0x%02x", scope)
	d.resetBits = scope
	return d.AuthNo
}

// ---- HTTP ----

func (c *Console) registerLockOps(mux *http.ServeMux) {
	mux.HandleFunc("GET /api/locks/{lock}/device", c.withLock(func(w http.ResponseWriter, r *http.Request, eui uint64) {
		c.ops.mu.Lock()
		d := *c.ops.device(eui)
		c.ops.mu.Unlock()
		writeJSON(w, http.StatusOK, d)
	}))

	// Queries: status | devinfo | config | creds | ota
	mux.HandleFunc("POST /api/locks/{lock}/query", c.withLock(func(w http.ResponseWriter, r *http.Request, eui uint64) {
		var b struct {
			What     string `json:"what"`
			UserID   uint32 `json:"user_id"`
			CredType uint8  `json:"cred_type"`
			CredID   string `json:"cred_id"` // card UID hex, or the PIN digits
		}
		if !decode(w, r, &b) {
			return
		}
		switch b.What {
		case "", "status":
			c.submit(w, eui, slp.CmdStatus, nil, dispatch.P1Interactive)
		case "devinfo":
			c.submit(w, eui, slp.CmdDevInfo, nil, dispatch.P1Interactive)
		case "config":
			c.submit(w, eui, slp.CmdConfigGet, nil, dispatch.P1Interactive)
		case "ota":
			c.submit(w, eui, slp.CmdOTAQuery, nil, dispatch.P1Interactive)
		case "creds":
			var tlv []slp.TLV
			switch {
			case b.UserID != 0:
				tlv = append(tlv, slp.U32(slp.TLVUserID, b.UserID))
			case b.CredType != 0 && b.CredID != "":
				id := []byte(b.CredID)
				if b.CredType == slp.CredCardUID {
					u, err := parseUID(b.CredID)
					if err != nil {
						http.Error(w, err.Error(), http.StatusBadRequest)
						return
					}
					id = u
				}
				tlv = append(tlv, slp.U8(slp.TLVCredType, b.CredType), slp.TLV{Type: slp.TLVCredID, Value: id})
			}
			c.submit(w, eui, slp.CmdCredQuery, slp.EncodeTLV(tlv), dispatch.P1Interactive)
		default:
			http.Error(w, "what: status, devinfo, config, creds, ota", http.StatusBadRequest)
		}
	}))

	mux.HandleFunc("POST /api/locks/{lock}/time-sync", c.withLock(func(w http.ResponseWriter, r *http.Request, eui uint64) {
		c.submit(w, eui, slp.CmdTimeSync, slp.EncodeTLV([]slp.TLV{slp.U32(slp.TLVUnixTime, uint32(time.Now().Unix()))}), dispatch.P2Management)
	}))

	// Bind through the gateway the lock is on (install mode or rebinding).
	mux.HandleFunc("POST /api/locks/{lock}/bind", c.withLock(func(w http.ResponseWriter, r *http.Request, eui uint64) {
		var b struct {
			Primary string `json:"primary"` // gateway id; default: the building layout
			Backup  string `json:"backup"`
		}
		if !decode(w, r, &b) {
			return
		}
		if fl := c.Reg.Fleet; fl != nil && fl.HasLock(eui) {
			c.bindFleetLock(w, eui, b.Primary, b.Backup)
			return
		}
		p, bk, err := c.layoutBinding(eui)
		if b.Primary != "" {
			if p, err = c.gatewayByName(b.Primary); err == nil {
				bk, err = c.gatewayByName(b.Backup)
			}
		}
		if err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		var reqs []dispatch.Request
		for _, tlv := range bindingTLVs(p, bk) {
			reqs = append(reqs, dispatch.Request{LockEUI: eui, Cmd: slp.CmdConfig, TLV: tlv, Priority: dispatch.P2Management})
		}
		ids, err := c.Svc.Submit(reqCtx(), reqs)
		if err != nil {
			http.Error(w, err.Error(), http.StatusInternalServerError)
			return
		}
		c.AddEvent(eui, "cmd", fmt.Sprintf("平台下发绑定: 主网关 %s、备网关 %s (指令 %v)", c.gatewayName(p), c.gatewayName(bk), ids))
		writeJSON(w, http.StatusAccepted, map[string]any{"msg_ids": ids, "primary": c.gatewayName(p), "backup": c.gatewayName(bk)})
	}))

	mux.HandleFunc("POST /api/locks/{lock}/factory-reset", c.withLock(func(w http.ResponseWriter, r *http.Request, eui uint64) {
		var b struct {
			Scope string `json:"scope"` // all (default) | creds | data
		}
		if !decode(w, r, &b) {
			return
		}
		if b.Scope == "" {
			b.Scope = "all"
		}
		scope, ok := resetScopes[b.Scope]
		if !ok {
			http.Error(w, "scope: all, creds, data", http.StatusBadRequest)
			return
		}
		no := c.nextAuthNo(eui, scope)
		c.submit(w, eui, slp.CmdFactoryReset, slp.EncodeTLV([]slp.TLV{slp.U32(slp.TLVAuthNo, no), slp.U8(slp.TLVResetScope, scope)}), dispatch.P2Management)
	}))

	// Phone relay: everything the installer's app needs, sealed in advance.
	mux.HandleFunc("POST /api/locks/{lock}/maint-package", c.withLock(func(w http.ResponseWriter, r *http.Request, eui uint64) {
		var b struct {
			Ops   []string `json:"ops"` // bind, status, devinfo, factory-reset
			Hours int      `json:"hours"`
			Scope string   `json:"scope"`
		}
		if !decode(w, r, &b) {
			return
		}
		if len(b.Ops) == 0 {
			b.Ops = []string{"bind", "devinfo"}
		}
		scope := resetScopes[b.Scope]
		if scope == 0 {
			scope = slp.ResetAll
		}
		pkg, err := c.maintPackage(eui, b.Ops, b.Hours, scope)
		if err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		c.AddEvent(eui, "cmd", fmt.Sprintf("签发手机维护包: %d 条指令，有效期至 %s", len(pkg.Messages), pkg.ValidTo.Format("01-02 15:04")))
		writeJSON(w, http.StatusOK, pkg)
	}))
	mux.HandleFunc("POST /api/locks/{lock}/maint-upload", c.withLock(func(w http.ResponseWriter, r *http.Request, eui uint64) {
		var b struct {
			RelayUp []string `json:"relay_up"`
		}
		if !decode(w, r, &b) {
			return
		}
		n, err := c.maintUpload(eui, b.RelayUp)
		if err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		writeJSON(w, http.StatusOK, map[string]int{"accepted": n})
	}))

	c.registerOTA(mux)
}
