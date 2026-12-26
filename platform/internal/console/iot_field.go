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
func (p *permission) challenge(w http.ResponseWriter, lock string, now time.Time) {
	e, _, err := fleet.ParseEUI(lock)
	if err != nil || (lock != p.device.EUI && (p.action != "replace" || !slices.Contains(p.spares, lock))) {
		http.Error(w, "board outside this work order", 403)
		return
	}
	if len(p.pending) > 0 && now.Before(p.deadline) {
		http.Error(w, "package already issued", 409)
		return
	}
	p.field = fieldChallenge{target: e, until: now.Add(45 * time.Second)}
	rand.Read(p.field.nonce[:])
	writeJSON(w, 200, map[string]any{"lock": lock, "probe": "0b" + hex.EncodeToString(p.field.nonce[:])})
}

func (p *permission) checkBoard(e uint64, key []byte, proof string, mode byte, now time.Time) bool {
	c := p.field
	p.field = fieldChallenge{} // one use, including malformed or wrong-mode answers
	b, err := hex.DecodeString(proof)
	if err != nil || len(b) != 10 || b[0] != 0x0c || b[1] != mode || c.target != e || !now.Before(c.until) {
		return false
	}
	m := append([]byte{'B', 'F', 'P', mode}, c.nonce[:]...)
	return subtle.ConstantTimeCompare(b[2:], slp.AppMAC(key, e, m)) == 1
}

func (a *iotAPI) prepareSpare(w http.ResponseWriter, p *permission, lock, proof string, now time.Time) {
	e, _, err := fleet.ParseEUI(lock)
	if err != nil || p.action != "replace" || !slices.Contains(p.spares, lock) || (p.spare != 0 && p.spare != e) {
		http.Error(w, "spare outside this work order", 403)
		return
	}
	if p.spare == e && p.spareProof == tokenHash(proof) {
		writeJSON(w, 200, map[string]string{"prepared": lock})
		return
	}
	key, ok := a.fl.AppKey(e)
	if !ok || !p.checkBoard(e, key, proof, 0, now) {
		http.Error(w, "new board not verified", 409)
		return
	}
	if err := a.fl.HoldSpare(p.lock, e, p.until); err != nil {
		http.Error(w, "spare unavailable", 409)
		return
	}
	p.spare, p.spareProof = e, tokenHash(proof)
	if !a.finishOrder(w, p, "") {
		return
	}
	writeJSON(w, 200, map[string]string{"prepared": fmt.Sprintf("%016x", e)})
}

func (a *iotAPI) checkPackage(p *permission, key []byte, proof string, now time.Time) bool {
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
