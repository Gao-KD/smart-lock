// Package hqwire is what a school's platform tells the head office console.
// The school always calls; the console never connects to a school.
//
// Only devices are in here. There is no field for a user number, a card, a
// PIN, a key or a door opening, and none may be added: people and their
// movements stay inside the school.
package hqwire

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"time"

	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
)

const (
	Path     = "/hq/v1/report"
	Every    = 30 * time.Second // a school reports this often
	LostWhen = 2 * time.Minute  // and counts as disconnected after this long
	MaxBody  = 16 << 20         // unpacked
)

// What is behind a door. The letters draw a building without its details.
const (
	OK    = "ok"
	Off   = "off"
	Low   = "low"
	Wait  = "wait" // not bound yet
	Phone = "phone"
	None  = "none" // no lock installed
)

type Lock struct {
	Lock      string    `json:"lock"`
	Building  string    `json:"building"`
	Floor     int       `json:"floor"`
	Room      string    `json:"room"`
	Is        string    `json:"is"`
	Low       bool      `json:"low,omitempty"`        // an offline lock may have a low battery too
	BatteryMV int       `json:"battery_mv,omitempty"` // steps of 50, so the state stays the same for long
	Gateway   string    `json:"gateway,omitempty"`
	FW        string    `json:"fw,omitempty"`
	LastSeen  time.Time `json:"last_seen,omitzero"` // offline locks only
}

type Gateway struct {
	ID       string    `json:"id"`
	Building string    `json:"building"`
	Floor    int       `json:"floor"`
	Position int       `json:"position"`
	Online   bool      `json:"online"`
	Locks    int       `json:"locks"`
	LastSeen time.Time `json:"last_seen,omitzero"` // offline gateways only
}

type State struct {
	Buildings []fleet.Building `json:"buildings"`
	Locks     []Lock           `json:"locks"`
	Gateways  []Gateway        `json:"gateways"`
}

func (s *State) Digest() string {
	b, _ := json.Marshal(s)
	h := sha256.Sum256(b)
	return hex.EncodeToString(h[:])
}

type Alarm struct {
	At       time.Time `json:"at"` // by the lock's clock if it has one
	Lock     string    `json:"lock,omitempty"`
	Building string    `json:"building,omitempty"`
	Room     string    `json:"room,omitempty"`
	Type     string    `json:"type"`
}

type Report struct {
	Tenant  string `json:"tenant"`
	Version string `json:"version,omitempty"` // of the school's platform
	Digest  string `json:"digest"`            // of the state now
	State   *State `json:"state,omitempty"`   // only when it changed
	// Alarms between two positions of the school's event feed. The console
	// owns the position, so a lost answer neither loses nor doubles any.
	// Without a position known yet both are 0 and Alarms is empty.
	Known  bool    `json:"known"`
	After  uint64  `json:"after"`
	Next   uint64  `json:"next"`
	Alarms []Alarm `json:"alarms,omitempty"`
	// The feed started over (new database): forget the position.
	Restart bool `json:"restart,omitempty"`
}

type Reply struct {
	Cursor    uint64 `json:"cursor"`
	WantState bool   `json:"want_state,omitempty"`
}
