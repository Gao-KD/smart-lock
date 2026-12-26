package fleet

import (
	"encoding/hex"
	"errors"
	"fmt"
	"sort"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/ble"
)

// InstallGateway records where a gateway was mounted (scanned on site).
// Locks of that building still waiting for gateways are (re)assigned.
func (f *Fleet) InstallGateway(eui uint64, building string, floor, position int, note string) (Device, error) {
	if building == "" || floor == 0 {
		return Device{}, errors.New("building and floor are required")
	}
	f.mu.Lock()
	d := f.devs[eui]
	if d == nil || d.Kind != KindGateway {
		f.mu.Unlock()
		return Device{}, errors.New("gateway not registered (import the factory file first)")
	}
	if err := f.place(building, floor, ""); err != nil {
		f.mu.Unlock()
		return Device{}, err
	}
	d.Building, d.Floor, d.Position, d.Note = building, floor, position, note
	if d.State == StateRegistered {
		d.InstalledAt = f.cfg.Now().UTC()
	}
	d.State = StateInstalled
	changed := f.reassignBuildingLocked(building)
	f.bump()
	err := f.save()
	c := *d
	c.Sealed = nil
	f.mu.Unlock()
	f.notify(append(changed, d.ID))
	return c, err
}

// InstallLock records the room of a lock (scanned on site) and assigns its
// gateways. replace: another lock registered for that room gives it up
// (the old one must be unbound or broken).
func (f *Fleet) InstallLock(eui uint64, building string, floor int, room string, replace bool) (Device, error) {
	if building == "" || room == "" {
		return Device{}, errors.New("building and room are required")
	}
	f.mu.Lock()
	d := f.devs[eui]
	if d == nil || d.Kind != KindLock {
		f.mu.Unlock()
		return Device{}, errors.New("lock not registered (import the factory file first)")
	}
	if d.State == StateRetired {
		f.mu.Unlock()
		return Device{}, errors.New("board was retired as faulty: wipe it with an unbind work order first")
	}
	if d.PhoneOnly || d.AwaitingTech || d.HeldUntil.After(f.cfg.Now()) {
		f.mu.Unlock()
		return Device{}, errors.New("finish the service order before changing the installation")
	}
	if d.State == StateBound || d.State == StateBinding {
		if d.Building != building || d.Room != room {
			f.mu.Unlock()
			return Device{}, fmt.Errorf("lock already bound to %s-%s: unbind it first", d.Building, d.Room)
		}
	}
	if err := f.place(building, floor, room); err != nil {
		f.mu.Unlock()
		return Device{}, err
	}
	var changed []string
	for _, o := range f.devs {
		if o != d && o.Kind == KindLock && o.Building == building && o.Room == room && o.State != StateRegistered {
			if !replace {
				f.mu.Unlock()
				return Device{}, fmt.Errorf("room %s-%s already has lock %s", building, room, o.EUI)
			}
			if o.State == StateBound || o.State == StateBinding || o.AwaitingTech || o.PhoneOnly {
				f.mu.Unlock()
				return Device{}, fmt.Errorf("room %s-%s: lock %s is still bound, unbind it first", building, room, o.EUI)
			}
			changed = append(changed, o.Primary, o.Backup)
			o.Building, o.Floor, o.Room, o.Primary, o.Backup, o.Pinned = "", 0, "", "", "", false
			o.State = StateRegistered
			o.PhoneOnly, o.ReplacedBy = false, d.EUI
		}
	}
	d.HeldFor, d.HeldUntil, d.ReplacedBy = "", time.Time{}, ""
	d.Building, d.Floor, d.Room = building, floor, room
	if d.InstalledAt.IsZero() {
		d.InstalledAt = f.cfg.Now().UTC()
	}
	if d.State == StateRegistered {
		d.State = StateInstalled
	}
	if d.State != StateBound && d.State != StateBinding {
		changed = append(changed, f.assignLocked(d)...)
	}
	f.bump()
	err := f.save()
	c := *d
	c.Sealed = nil
	f.mu.Unlock()
	f.notify(changed)
	return c, err
}

// ObserveRSSI: a gateway heard a lock (up/link "unbound" or "up"). Locks
// that are not bound yet and not pinned follow the best gateways.
func (f *Fleet) ObserveRSSI(lock uint64, gateway string, rssi int) {
	if rssi == 0 {
		return
	}
	f.mu.Lock()
	d := f.devs[lock]
	if d == nil || d.Kind != KindLock {
		f.mu.Unlock()
		return
	}
	if _, ok := f.gwByID[gateway]; !ok {
		f.mu.Unlock()
		return
	}
	if f.rssi[lock] == nil {
		f.rssi[lock] = map[string]obs{}
	}
	f.rssi[lock][gateway] = obs{RSSI: rssi, At: f.cfg.Now()}
	var changed []string
	if (d.State == StateInstalled || d.State == StateAssigned) && !d.Pinned {
		changed = f.assignLocked(d)
		if len(changed) > 0 {
			f.bump()
			_ = f.save()
		}
	}
	f.mu.Unlock()
	f.notify(changed)
}

type cand struct {
	id       string
	measured bool
	rssi     int
	prim     int // locks it serves as primary now
	list     int // entries on its list now
}

// load counts list entries per gateway (excluding lock skip).
func (f *Fleet) load(skip *Device) (prim, list map[string]int) {
	prim, list = map[string]int{}, map[string]int{}
	for _, l := range f.devs {
		if l.Kind != KindLock || l == skip {
			continue
		}
		for _, g := range listedOn(l) {
			list[g]++
		}
		if l.Primary != "" {
			prim[l.Primary]++
		}
	}
	return prim, list
}

// listedOn: gateways whose down/gw carries the lock now.
func listedOn(l *Device) []string {
	if l.State != StateAssigned && l.State != StateBinding && l.State != StateBound {
		return nil
	}
	var out []string
	for _, g := range []string{l.Primary, l.Backup, l.PrevPrimary, l.PrevBackup} {
		if g == "" {
			continue
		}
		dup := false
		for _, o := range out {
			dup = dup || o == g
		}
		if !dup {
			out = append(out, g)
		}
	}
	return out
}

// rank orders a building's installed gateways for one lock: measured RSSI
// first (strongest first; links weaker than MinRSSI after the others),
// then the ones never heard, nearest floor first.
func (f *Fleet) rank(d *Device) []cand {
	prim, list := f.load(d)
	now := f.cfg.Now()
	var cs []cand
	for id, e := range f.gwByID {
		g := f.devs[e]
		if g.State != StateInstalled || g.Building != d.Building {
			continue
		}
		c := cand{id: id, prim: prim[id], list: list[id]}
		if o, ok := f.rssi[d.eui()][id]; ok && now.Sub(o.At) <= f.cfg.RSSIMaxAge {
			c.measured, c.rssi = true, o.RSSI
		} else {
			df := g.Floor - d.Floor
			if df < 0 {
				df = -df
			}
			c.rssi = -75 - 12*df // estimate: same floor first
		}
		cs = append(cs, c)
	}
	min := f.cfg.MinRSSI
	sort.Slice(cs, func(i, j int) bool {
		a, b := cs[i], cs[j]
		ag, bg := a.measured && a.rssi >= min, b.measured && b.rssi >= min
		if ag != bg {
			return ag
		}
		if a.measured != b.measured {
			return !a.measured // a weak measured link after the unknown ones
		}
		if a.rssi != b.rssi {
			return a.rssi > b.rssi
		}
		if a.prim != b.prim {
			return a.prim < b.prim
		}
		return a.id < b.id
	})
	return cs
}

// assignLocked picks primary and backup for a lock that is not pinned and
// not bound. Returns the gateways whose lists changed.
func (f *Fleet) assignLocked(d *Device) []string {
	if d.PhoneOnly || d.AwaitingTech || d.Pinned || d.State == StateBound || d.State == StateBinding || d.Building == "" {
		return nil
	}
	oldP, oldB := d.Primary, d.Backup
	p, b := "", ""
	for _, c := range f.rank(d) {
		if c.list >= f.cfg.MaxList {
			continue
		}
		if p == "" && c.prim < f.cfg.MaxPrimary {
			p = c.id
			continue
		}
		if p != "" && b == "" && c.id != p {
			b = c.id
			break
		}
	}
	d.Primary, d.Backup = p, b
	if p != "" {
		d.State = StateAssigned
	} else {
		d.State = StateInstalled
	}
	if p == oldP && b == oldB {
		return nil
	}
	return []string{oldP, oldB, p, b}
}

func (f *Fleet) reassignBuildingLocked(building string) []string {
	var changed []string
	for _, l := range f.devs {
		if l.Kind == KindLock && l.Building == building {
			changed = append(changed, f.assignLocked(l)...)
		}
	}
	return changed
}

// Assign sets a lock's gateways by hand (pinned: RSSI does not move it).
// backup may be empty. auto=true un-pins and lets the RSSI decide again.
// A bound lock gets a new binding (its old gateways keep it listed until
// the lock confirms), sent the next time it is seen or right away by the
// caller through BindingRequests.
func (f *Fleet) Assign(lock uint64, primary, backup string, auto bool) (Device, error) {
	f.mu.Lock()
	d := f.devs[lock]
	if d == nil || d.Kind != KindLock {
		f.mu.Unlock()
		return Device{}, errors.New("lock not registered")
	}
	if d.PhoneOnly || d.AwaitingTech || d.State == StateRetired {
		f.mu.Unlock()
		return Device{}, errors.New("phone-only or awaiting technician activation")
	}
	if d.Building == "" {
		f.mu.Unlock()
		return Device{}, errors.New("lock not installed yet (scan it to a room first)")
	}
	var changed []string
	if auto {
		d.Pinned = false
		if d.State == StateBound || d.State == StateBinding {
			f.mu.Unlock()
			return Device{}, errors.New("lock is bound: choose its gateways explicitly")
		}
		changed = f.assignLocked(d)
	} else {
		if primary == "" || primary == backup {
			f.mu.Unlock()
			return Device{}, errors.New("primary required, and different from backup")
		}
		for _, id := range []string{primary, backup} {
			if id == "" {
				continue
			}
			e, ok := f.gwByID[id]
			if !ok || f.devs[e].State != StateInstalled {
				f.mu.Unlock()
				return Device{}, fmt.Errorf("gateway %s not installed", id)
			}
		}
		changed = []string{d.Primary, d.Backup, primary, backup}
		if d.State == StateBound || d.State == StateBinding {
			if d.State == StateBound {
				d.PrevPrimary, d.PrevBackup = d.Primary, d.Backup
			}
			d.State = StateBinding
			d.BindMsgs, d.BindDone = nil, nil
		} else {
			d.State = StateAssigned
		}
		d.Primary, d.Backup, d.Pinned = primary, backup, true
	}
	f.bump()
	err := f.save()
	c := *d
	c.Sealed = nil
	f.mu.Unlock()
	f.notify(changed)
	return c, err
}

// BindRequest is one CONFIG to send to a lock (sealed with its K_app by the
// dispatch service).
type BindRequest struct {
	Lock uint64
	TLV  []byte
}

func gwBinding(g *Device, role uint8) ([]byte, error) {
	a, err := hex.DecodeString(g.BLEAddr)
	if err != nil || len(a) != 6 {
		return nil, fmt.Errorf("gateway %s: bad BLE address", g.ID)
	}
	var lsb [6]byte
	for i := 0; i < 6; i++ {
		lsb[i] = a[5-i]
	}
	return ble.BindingTLV(g.eui(), lsb, role), nil
}

// BindingRequests: a lock just came up on `via` (up/link "up"). If it waits
// for its binding (assigned, or binding without the messages sent), it
// returns the CONFIG messages: first the binding with the group keys of
// the gateway it is on (so a lock that drops the link right after still
// has them for that gateway), then the other gateway's group keys.
// The caller submits them and reports the message ids (BindingSent).
func (f *Fleet) BindingRequests(lock uint64, via string) ([]BindRequest, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	d := f.devs[lock]
	if d == nil || d.Kind != KindLock {
		return nil, nil
	}
	if !(d.State == StateAssigned || (d.State == StateBinding && len(d.BindMsgs) == 0)) {
		return nil, nil
	}
	type gwk struct {
		dev  *Device
		role uint8
	}
	var gws []gwk
	for i, id := range []string{d.Primary, d.Backup} {
		if id == "" {
			continue
		}
		e, ok := f.gwByID[id]
		if !ok {
			return nil, fmt.Errorf("gateway %s not registered", id)
		}
		role := uint8(ble.RolePrimary)
		if i == 1 {
			role = ble.RoleBackup
		}
		gws = append(gws, gwk{f.devs[e], role})
	}
	if len(gws) == 0 {
		return nil, nil
	}
	if len(gws) == 2 && gws[1].dev.ID == via {
		gws[0], gws[1] = gws[1], gws[0] // group keys of the current gateway first
	}
	var first []byte
	// binding entries in role order (primary first), whatever the key order
	for i, id := range []string{d.Primary, d.Backup} {
		if id == "" {
			continue
		}
		role := uint8(ble.RolePrimary)
		if i == 1 {
			role = ble.RoleBackup
		}
		t, err := gwBinding(f.devs[f.gwByID[id]], role)
		if err != nil {
			return nil, err
		}
		first = append(first, t...)
	}
	var out []BindRequest
	for i, g := range gws {
		s, err := f.open(g.dev)
		if err != nil {
			return nil, err
		}
		grp := ble.GroupTLV(g.dev.eui(), s.KGrpLink, s.KGrpApp)
		if i == 0 {
			out = append(out, BindRequest{Lock: lock, TLV: append(append([]byte{}, first...), grp...)})
		} else {
			out = append(out, BindRequest{Lock: lock, TLV: grp})
		}
	}
	return out, nil
}

// BindingSent records the message ids of the binding CONFIGs.
func (f *Fleet) BindingSent(lock uint64, ids []uint32) {
	f.mu.Lock()
	defer f.mu.Unlock()
	d := f.devs[lock]
	if d == nil || len(ids) == 0 {
		return
	}
	if d.State == StateAssigned {
		d.State = StateBinding
	}
	d.BindMsgs, d.BindDone = ids, nil
	_ = f.save()
}

// OnResult: the lock answered a command. When every binding CONFIG is
// executed the lock is bound; the old gateways (if it moved) drop it.
func (f *Fleet) OnResult(lock uint64, msgID uint32, ok bool) {
	f.mu.Lock()
	d := f.devs[lock]
	if d == nil || d.State != StateBinding {
		f.mu.Unlock()
		return
	}
	mine := false
	for _, id := range d.BindMsgs {
		mine = mine || id == msgID
	}
	if !mine {
		f.mu.Unlock()
		return
	}
	if !ok {
		d.BindMsgs, d.BindDone = nil, nil // send again next time it is seen
		_ = f.save()
		f.mu.Unlock()
		return
	}
	done := false
	for _, id := range d.BindDone {
		done = done || id == msgID
	}
	if !done {
		d.BindDone = append(d.BindDone, msgID)
	}
	var changed []string
	if len(d.BindDone) == len(d.BindMsgs) {
		d.State = StateBound
		d.BoundAt = f.cfg.Now().UTC()
		changed = []string{d.PrevPrimary, d.PrevBackup}
		d.PrevPrimary, d.PrevBackup = "", ""
		if changed[0] != "" || changed[1] != "" {
			f.bump()
		}
	}
	_ = f.save()
	f.mu.Unlock()
	f.notify(changed)
}

// Unbound: the lock was reset to factory state (unbind / factory reset
// confirmed). It returns to "installed" (keeps its room), its gateways
// keep it listed as before so it can be bound again (install mode).
func (f *Fleet) Unbound(lock uint64) {
	f.mu.Lock()
	d := f.devs[lock]
	if d == nil || d.Kind != KindLock {
		f.mu.Unlock()
		return
	}
	d.PrevPrimary, d.PrevBackup = "", ""
	d.PhoneOnly = false
	d.BindMsgs, d.BindDone = nil, nil
	d.BoundAt = time.Time{}
	if d.Primary != "" {
		d.State = StateAssigned
	} else if d.Building != "" {
		d.State = StateInstalled
	}
	f.bump()
	_ = f.save()
	ids := []string{d.Primary, d.Backup}
	f.mu.Unlock()
	f.notify(ids)
}

// GatewayConfig builds a gateway's down/gw: its locks with their K_link,
// and its group key, wrapped with its K_wrap.
func (f *Fleet) GatewayConfig(id string) (ble.GatewayConfig, bool, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	e, ok := f.gwByID[id]
	if !ok {
		return ble.GatewayConfig{}, false, nil
	}
	g := f.devs[e]
	gs, err := f.open(g)
	if err != nil {
		return ble.GatewayConfig{}, true, err
	}
	cfg := ble.GatewayConfig{Radio: "ble", Version: f.version, GroupKey: ble.WrapKey(gs.KWrap, e, e, gs.KGrpLink)}
	var euis []uint64
	roles := map[uint64]string{}
	for le, l := range f.devs {
		if l.Kind != KindLock || l.AwaitingTech {
			continue
		}
		role := ""
		switch id {
		case l.Primary:
			role = "primary"
		case l.Backup:
			role = "backup"
		case l.PrevPrimary:
			role = "primary"
		case l.PrevBackup:
			role = "backup"
		}
		listed := false
		for _, x := range listedOn(l) {
			listed = listed || x == id
		}
		if role != "" && listed {
			euis = append(euis, le)
			roles[le] = role
		}
	}
	sort.Slice(euis, func(i, j int) bool { return euis[i] < euis[j] })
	for _, le := range euis {
		ls, err := f.open(f.devs[le])
		if err != nil {
			return ble.GatewayConfig{}, true, err
		}
		cfg.Locks = append(cfg.Locks, ble.ConfigLock{LockEUI: hexEUI(le), Role: roles[le],
			LinkKey: ble.WrapKey(gs.KWrap, e, le, ls.KLink)})
	}
	return cfg, true, nil
}

// RSSI reports for a lock (for the console).
func (f *Fleet) RSSI(lock uint64) map[string]int {
	f.mu.Lock()
	defer f.mu.Unlock()
	out := map[string]int{}
	for g, o := range f.rssi[lock] {
		out[g] = o.RSSI
	}
	return out
}

// ResetBinding: the binding CONFIGs expired before the lock confirmed them;
// they are sent again the next time the lock is seen.
func (f *Fleet) ResetBinding(lock uint64) {
	f.mu.Lock()
	defer f.mu.Unlock()
	if d := f.devs[lock]; d != nil && d.State == StateBinding {
		d.BindMsgs, d.BindDone = nil, nil
		_ = f.save()
	}
}
