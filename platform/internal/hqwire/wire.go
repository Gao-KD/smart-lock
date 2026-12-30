// Package hqwire is what a school's platform tells the head office console.
// The school always calls; the console never connects to a school.
//
// What the console may ask for comes back in the answers: firmware to offer,
// and a request for temporary access. The school decides about both, and it
// alone checks every command against the access it gave.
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
	Commands = "/hq/v1/commands/next"
	Firmware = "/hq/v1/firmware/" // + image id
	Hold     = 25 * time.Second   // the console keeps Commands open this long
	MaxImage = 2 << 20            // one firmware file
	Fresh    = 20 * time.Second   // a command not picked up by then is dropped
	Every    = 30 * time.Second   // a school reports this often
	LostWhen = 2 * time.Minute    // and counts as disconnected after this long
	MaxBody  = 16 << 20           // unpacked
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

	Images []string     `json:"images,omitempty"` // firmware from the console the school has
	Access *AccessState `json:"access,omitempty"` // what the school decided
}

// Access of the console to this school, for one named person.
const (
	Pending  = "pending"
	Granted  = "granted"
	Denied   = "denied"
	Revoked  = "revoked"  // taken back by the school
	Canceled = "canceled" // given back by the console, or never answered
	Expired  = "expired"

	ScopeOpen     = "open"     // open one door
	ScopeBuilding = "building" // emergency open, lockdown and release of a building
)

type AccessRequest struct {
	ID       string   `json:"id"`
	By       string   `json:"by"`
	Reason   string   `json:"reason"`
	Hours    int      `json:"hours"`
	Scope    []string `json:"scope"`
	Canceled bool     `json:"canceled,omitempty"`
}

type AccessState struct {
	ID    string    `json:"id"`
	State string    `json:"state"`
	Until time.Time `json:"until,omitzero"`
}

type Image struct {
	ID      string `json:"id"`
	Version string `json:"version"`
	Size    int    `json:"size"`
	SHA256  string `json:"sha256"`
}

type Command struct {
	ID       string `json:"id"`
	Access   string `json:"access"`
	Kind     string `json:"kind"` // a Scope
	Lock     string `json:"lock,omitempty"`
	Building string `json:"building,omitempty"`
	Action   string `json:"action,omitempty"`
}

type Result struct {
	ID        string   `json:"id"`
	Status    string   `json:"status"` // ok, rejected, failed, partly
	Detail    string   `json:"detail,omitempty"`
	Confirmed int      `json:"confirmed,omitempty"`
	Total     int      `json:"total,omitempty"`
	Rooms     []string `json:"rooms,omitempty"` // that did not confirm
}

type Exchange struct {
	Results []Result `json:"results,omitempty"`
	Wait    bool     `json:"wait"`
}

type Orders struct {
	Commands []Command `json:"commands"`
}

type Reply struct {
	Cursor    uint64 `json:"cursor"`
	WantState bool   `json:"want_state,omitempty"`

	Images *[]Image       `json:"images,omitempty"` // all that are offered; nil from an older console
	Access *AccessRequest `json:"access,omitempty"` // the latest one
}
