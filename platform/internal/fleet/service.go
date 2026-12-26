package fleet

import (
	"errors"
	"slices"
	"time"
)

// NextID reserves blocks before use. Both transports share the same downlink
// sequence. On restart skip the unused tail, even after a power loss.
func (f *Fleet) NextID() (uint32, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	if f.nextID == f.reserved {
		base := max(f.reserved, 0x90000000)
		if base >= 0xbffff000 {
			return 0, errors.New("downlink sequence exhausted")
		}
		f.reserved = base + 4096
		if err := f.save(); err != nil {
			f.reserved = f.nextID
			return 0, err
		}
		f.nextID = base
	}
	f.nextID++
	return f.nextID, nil
}

func (f *Fleet) Listed(lock uint64, gw string) bool {
	f.mu.Lock()
	defer f.mu.Unlock()
	d := f.devs[lock]
	return d != nil && !d.PhoneOnly && !d.AwaitingTech && gw != "" && slices.Contains(listedOn(d), gw)
}

// InstallPhone deliberately stays installed until an authenticated PHONE_ONLY
// response arrives. A later gateway installation must never take it over.
func (f *Fleet) InstallPhone(lock uint64, building string, floor int, room string) (Device, error) {
	f.mu.Lock()
	defer f.mu.Unlock()
	d := f.devs[lock]
	if building == "" || room == "" || floor == 0 || d == nil || d.Kind != KindLock || d.State != StateRegistered || d.HeldUntil.After(f.cfg.Now()) {
		return Device{}, errors.New("need a registered spare lock and a room")
	}
	if err := f.place(building, floor, room); err != nil {
		return Device{}, err
	}
	for _, x := range f.devs {
		if x.Kind == KindLock && x.Building == building && x.Room == room {
			return Device{}, errors.New("room occupied")
		}
	}
	old := *d
	d.HeldFor, d.HeldUntil, d.ReplacedBy = "", time.Time{}, ""
	d.Building, d.Floor, d.Room = building, floor, room
	d.State, d.InstalledAt, d.PhoneOnly = StateInstalled, f.cfg.Now().UTC(), true
	if err := f.save(); err != nil {
		*d = old
		return Device{}, err
	}
	out := *d
	out.Sealed = nil
	return out, nil
}

// FinishService commits only the exact installation a technician was
// authorised for. On removal the device leaves all gateway lists. Replacing
// a lock transfers the room, never the old keys or member permissions.
func (f *Fleet) FinishService(expected Device, action string, spare uint64) (Device, error) {
	return f.finishService(expected, action, spare, "")
}

// ReplaceDead moves an installation to a spare board although the old one
// cannot confirm its wipe any more. The old board leaves every gateway list
// and stays retired: nothing may be installed on it until it was wiped.
func (f *Fleet) ReplaceDead(expected Device, spare uint64, reason string) (Device, error) {
	if reason == "" {
		return Device{}, errors.New("reason required")
	}
	return f.finishService(expected, "replace", spare, reason)
}

func (f *Fleet) finishService(expected Device, action string, spare uint64, dead string) (Device, error) {
	f.mu.Lock()
	var changed []string
	defer func() { f.mu.Unlock(); f.notify(changed) }()
	d := f.devs[expected.eui()]
	if d == nil || d.Kind != KindLock || (d.Building == "" && d.State != StateRetired) || d.Building != expected.Building || d.Room != expected.Room ||
		d.State != expected.State || d.PhoneOnly != expected.PhoneOnly || d.AwaitingTech != expected.AwaitingTech || d.Primary != expected.Primary || d.Backup != expected.Backup ||
		!d.BoundAt.Equal(expected.BoundAt) || !d.InstalledAt.Equal(expected.InstalledAt) {
		return Device{}, errors.New("installation changed")
	}
	old := *d
	out := d
	var original Device
	switch action {
	case "activate":
		if !(d.PhoneOnly && d.State == StateInstalled || !d.PhoneOnly && d.State == StateAssigned && d.Primary != "") {
			return Device{}, errors.New("not awaiting activation")
		}
		if d.AwaitingTech {
			d.AwaitingTech = false
			f.bump()
		}
		d.State, d.BoundAt = StateBound, f.cfg.Now().UTC()
	case "replace", "unbind":
		if d.State != StateBound && dead == "" && !(action == "unbind" && d.State == StateRetired) {
			return Device{}, errors.New("not bound")
		}
		if action == "replace" {
			out = f.devs[spare]
			if out == nil || out.Kind != KindLock || out.State != StateRegistered || out == d {
				return Device{}, errors.New("spare unavailable")
			}
			if out.HeldUntil.After(f.cfg.Now()) && out.HeldFor != d.EUI {
				return Device{}, errors.New("spare held for another lock")
			}
			original = *out
			out.HeldFor, out.HeldUntil, out.ReplacedBy = "", time.Time{}, ""
			out.Building, out.Floor, out.Room, out.InstalledAt = d.Building, d.Floor, d.Room, f.cfg.Now().UTC()
			out.Primary, out.Backup, out.Pinned, out.PhoneOnly = d.Primary, d.Backup, d.Pinned, d.PhoneOnly
			out.State = StateInstalled
			if out.Primary != "" {
				out.State, out.AwaitingTech = StateAssigned, true
			}
		}
		d.Building, d.Floor, d.Room, d.Primary, d.Backup = "", 0, "", "", ""
		d.ReplacedBy, d.RetiredAt, d.RetireReason = "", time.Time{}, ""
		if out != d {
			d.ReplacedBy = out.EUI
		}
		if dead != "" {
			// PhoneOnly stays: it says how to talk to the board for the wipe.
			d.Pinned, d.State, d.RetiredAt, d.RetireReason = false, StateRetired, f.cfg.Now().UTC(), dead
		} else {
			d.Pinned, d.PhoneOnly, d.State = false, false, StateRegistered
		}
		d.AwaitingTech = false
		d.InstalledAt, d.BoundAt = time.Time{}, time.Time{}
		d.BindMsgs, d.BindDone = nil, nil
		d.PrevPrimary, d.PrevBackup = "", ""
		f.bump()
	default:
		return Device{}, errors.New("unknown service action")
	}
	if err := f.save(); err != nil {
		*d = old
		if out != d {
			*out = original
		}
		return Device{}, err
	}
	if action != "activate" || old.AwaitingTech {
		changed = listedOn(&old)
	}
	copy := *out
	copy.Sealed = nil
	return copy, nil
}

// KeepSpare renews the hold of the same replacement, or takes it again after
// it ran out if nobody else did.
func (f *Fleet) KeepSpare(old, spare uint64, until time.Time) error {
	if !f.SpareHeld(old, spare) {
		return f.HoldSpare(old, spare, until)
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	d := f.devs[spare]
	before := d.HeldUntil
	d.HeldUntil = until
	if err := f.save(); err != nil {
		d.HeldUntil = before
		return err
	}
	return nil
}

// HoldSpare prevents another work order or a parallel installation from
// claiming the verified board while the old board is being removed.
func (f *Fleet) HoldSpare(old, spare uint64, until time.Time) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	src, d := f.devs[old], f.devs[spare]
	now := f.cfg.Now()
	if src == nil || src.Kind != KindLock || src.Building == "" || d == nil || d.Kind != KindLock ||
		d.State != StateRegistered || !until.After(now) {
		return errors.New("not available for replacement")
	}
	for _, x := range f.devs {
		if x.HeldUntil.After(now) && (x == d || x.HeldFor == src.EUI) {
			return errors.New("replacement in progress")
		}
	}
	before := *d
	d.HeldFor, d.HeldUntil = src.EUI, until
	if err := f.save(); err != nil {
		*d = before
		return err
	}
	return nil
}

func (f *Fleet) SpareHeld(old, spare uint64) bool {
	f.mu.Lock()
	defer f.mu.Unlock()
	src, d := f.devs[old], f.devs[spare]
	return src != nil && d != nil && d.State == StateRegistered && d.HeldFor == src.EUI && d.HeldUntil.After(f.cfg.Now())
}
