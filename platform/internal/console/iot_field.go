package console

import (
	"crypto/rand"
	"crypto/subtle"
	"encoding/hex"
	"fmt"
	"net/http"
	"slices"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
)

// Ceilings of a phone session and of one offline key. The school's backend
// sends the real end (valid_to, session_s, key_s) and can only shorten them;
// the role names are presets for it and mean nothing else here.
// A role only places ceilings on a grant issued by a trusted school backend.
// It never selects a room, bypasses double-lock or confers a master key.
type accessLimit struct {
	session time.Duration
	key     time.Duration
}

var accessLimits = map[string]accessLimit{
	"student": {7 * 24 * time.Hour, 15 * time.Minute},
	"user":    {24 * time.Hour, 10 * time.Minute},
	"teacher": {15 * time.Minute, 3 * time.Minute},
	"warden":  {5 * time.Minute, time.Minute},
}

type fieldChallenge struct {
	target uint64
	nonce  [16]byte
	until  time.Time
}

// A fresh signed response from a board after a local button press is
// required before issuing a maintenance package. BLE labels are hints.
func (a *iotAPI) challenge(w http.ResponseWriter, p *permission, lock string, now time.Time) {
	e, _, err := fleet.ParseEUI(lock)
	if err != nil || (lock != p.device.EUI && !a.spareAllowed(p, lock)) {
		http.Error(w, "board outside this work order", 403)
		return
	}
	if len(p.pending) > 0 && now.Before(p.deadline) {
		http.Error(w, "package already issued", 409)
		return
	}
	p.field = newChallenge(w, e, now)
}

func newChallenge(w http.ResponseWriter, e uint64, now time.Time) fieldChallenge {
	c := fieldChallenge{target: e, until: now.Add(90 * time.Second)} // includes the look at the door
	rand.Read(c.nonce[:])
	writeJSON(w, 200, map[string]any{"lock": fmt.Sprintf("%016x", e), "probe": "0b" + hex.EncodeToString(c.nonce[:])})
	return c
}

func (a *iotAPI) spareAllowed(p *permission, lock string) bool {
	if p.action != "replace" || lock == p.device.EUI {
		return false
	}
	if !p.anySpare {
		return slices.Contains(p.spares, lock)
	}
	e, _, err := fleet.ParseEUI(lock)
	d, _, ok := a.fl.Device(e)
	return err == nil && ok && d.EUI == lock && d.Kind == fleet.KindLock && d.State == fleet.StateRegistered
}

func (p *permission) checkBoard(e uint64, key []byte, proof string, mode byte, now time.Time) bool {
	c := p.field
	p.field = fieldChallenge{} // one use, including malformed or wrong-mode answers
	return c.proves(e, key, proof, mode, now)
}

func (c fieldChallenge) proves(e uint64, key []byte, proof string, mode byte, now time.Time) bool {
	b, err := hex.DecodeString(proof)
	if err != nil || len(b) != 10 || b[0] != 0x0c || b[1] != mode || c.target != e || !now.Before(c.until) {
		return false
	}
	m := append([]byte{'B', 'F', 'P', mode}, c.nonce[:]...)
	return subtle.ConstantTimeCompare(b[2:], slp.AppMAC(key, e, m)) == 1
}

// prepareSpare verifies the new board. With a dead old board that is all the
// proof there can be, so the room moves right away; it reports true then.
func (a *iotAPI) prepareSpare(w http.ResponseWriter, p *permission, lock, proof string, now time.Time) bool {
	e, _, err := fleet.ParseEUI(lock)
	if err == nil && p.dead != "" && p.action == "activate" && p.lock == e && p.spareProof == tokenHash(proof) {
		writeJSON(w, 200, map[string]any{"prepared": lock, "next": p.info()}) // that answer got lost
		return false
	}
	if err != nil || !a.spareAllowed(p, lock) || (p.spare != 0 && p.spare != e) {
		http.Error(w, "spare outside this work order", 403)
		return false
	}
	if p.spare != e || p.spareProof != tokenHash(proof) {
		key, ok := a.fl.AppKey(e)
		if !ok || !p.checkBoard(e, key, proof, 0, now) {
			http.Error(w, "new board not verified", 409)
			return false
		}
		if p.spare != e {
			if err := a.fl.HoldSpare(p.lock, e, p.until); err != nil {
				http.Error(w, "spare unavailable", 409)
				return false
			}
		}
		p.spare, p.spareProof = e, tokenHash(proof)
	}
	if p.dead == "" {
		writeJSON(w, 200, map[string]string{"prepared": lock})
		return false
	}
	d, err := a.fl.ReplaceDead(p.device, e, p.dead)
	if err != nil {
		http.Error(w, "registry not updated, inspect device", 409)
		return false
	}
	a.moved(p, d)
	p.proven = now.Add(2 * time.Minute)
	writeJSON(w, 200, map[string]any{"prepared": lock, "next": p.info()})
	return true
}

func (a *iotAPI) checkPackage(p *permission, key []byte, proof string, now time.Time) bool {
	if proof == "" && now.Before(p.proven) {
		p.proven = time.Time{} // the same board proved itself a moment ago
		return true
	}
	if p.action == "replace" && (p.spare == 0 || !a.fl.SpareHeld(p.lock, p.spare)) {
		return false
	}
	mode := byte(1)
	if p.action == "activate" || awaitingActivation(p.device) {
		mode = 0
	} else if p.device.PhoneOnly {
		mode = slp.BindPhoneOnly
	}
	return p.checkBoard(p.lock, key, proof, mode, now)
}
