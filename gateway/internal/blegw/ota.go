package blegw

// OTA relay (docs/ble/lock-protocol.md section 18.5, 25.3).
//
// The platform drives an OTA session end to end (OTA_BEGIN / OTA_APPLY are
// ordinary K_app commands on down/cmd). The image bytes come on down/ota in
// blocks of a few KB for one lock at a time; the gateway cuts each block into
// OTA_DATA MAC commands (K_link), keeps at most ble.OTAWindow bytes
// unacknowledged, follows the lock's OTA_ACK (go-back-N on GAP or timeout)
// and asks for the next block on up/ota once this one is through. The
// gateway never holds more than one block per lock, so the nRF52840 port can
// do the same in RAM. The image is protected by the SHA-256 in OTA_BEGIN and
// the vendor signature, not by the gateway.

import (
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/ble"
	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/gateway/internal/runtime"
	"github.com/Gao-KD/smart-lock/gateway/internal/topics"
)

// OTABlock is one down/ota message: Data is image[Offset : Offset+len(Data)].
type OTABlock struct {
	LockEUI runtime.HexEUI `json:"lock_eui"`
	OTAID   uint32         `json:"ota_id"`
	Offset  uint32         `json:"offset"`
	Size    uint32         `json:"size"` // whole image
	Data    []byte         `json:"data"` // base64 in JSON, <= 2 KB (nRF52 gateway limit)
}

// OTAProgress is published on up/ota.
//
//	need      block consumed: send the block starting at next_offset
//	done      the lock has every byte (it also reports EVT_OTA RECEIVED end to end)
//	stale     the lock has no session with this id: send OTA_BEGIN again
//	failed    flash error on the lock, or no OTA_ACK after retries
//	link_down the lock disconnected; resume with OTA_BEGIN when it is back
//	busy      too many locks receiving through this gateway right now
//	not_bound the lock is not served here
type OTAProgress struct {
	LockEUI    runtime.HexEUI `json:"lock_eui"`
	OTAID      uint32         `json:"ota_id"`
	NextOffset uint32         `json:"next_offset"`
	State      string         `json:"state"`
	Reason     string         `json:"reason,omitempty"`
	AtMs       int64          `json:"at_ms"`
}

// OTA tuning.
const (
	OTAMaxActive  = 2 // locks receiving image data through one gateway at once
	OTAAckTimeout = 2 * time.Second
	OTAMaxRetries = 5
	otaChunkPerTx = 4 // chunks written per pump call (one connection event's worth)
)

type otaXfer struct {
	id       uint32
	base     uint32 // block offset in the image
	data     []byte
	size     uint32
	acked    uint32 // lock's next_offset
	sent     uint32 // next byte to send
	deadline time.Time
	retries  int
}

func (x *otaXfer) end() uint32 { return x.base + uint32(len(x.data)) }

func (m *Manager) otaProgress(st *lockState, id, next uint32, state, reason string, now time.Time) {
	m.pub.Publish(topics.UpOTA, OTAProgress{LockEUI: runtime.HexEUI(st.conf.EUI), OTAID: id, NextOffset: next,
		State: state, Reason: reason, AtMs: now.UnixMilli()}, false)
}

// HandleOTA takes one image block from down/ota.
func (m *Manager) HandleOTA(b OTABlock) {
	m.mu.Lock()
	defer m.mu.Unlock()
	now := m.cfg.Now()
	st := m.locks[uint64(b.LockEUI)]
	if st == nil {
		m.pub.Publish(topics.UpOTA, OTAProgress{LockEUI: b.LockEUI, OTAID: b.OTAID, NextOffset: b.Offset, State: "not_bound",
			AtMs: now.UnixMilli()}, false)
		return
	}
	if st.st != stReady {
		m.otaProgress(st, b.OTAID, b.Offset, "link_down", "lock not connected", now)
		return
	}
	if st.ota == nil {
		active := 0
		for _, o := range m.locks {
			if o.ota != nil {
				active++
			}
		}
		if active >= OTAMaxActive {
			m.otaProgress(st, b.OTAID, b.Offset, "busy", "gateway already relaying OTA to other locks", now)
			return
		}
	}
	if len(b.Data) == 0 || b.Offset+uint32(len(b.Data)) > b.Size {
		m.otaProgress(st, b.OTAID, b.Offset, "failed", "bad block", now)
		return
	}
	st.ota = &otaXfer{id: b.OTAID, base: b.Offset, data: append([]byte(nil), b.Data...), size: b.Size,
		acked: b.Offset, sent: b.Offset}
	m.otaPump(st, now)
}

// otaPump writes OTA_DATA chunks while the window allows.
func (m *Manager) otaPump(st *lockState, now time.Time) {
	x := st.ota
	if x == nil || st.st != stReady {
		return
	}
	for n := 0; n < otaChunkPerTx && x.sent < x.end() && x.sent-x.acked < ble.OTAWindow; n++ {
		off := x.sent - x.base
		end := off + ble.OTAChunk
		if end > uint32(len(x.data)) {
			end = uint32(len(x.data))
		}
		m.seq++
		f := ble.Unicast(slp.FTMacCmd, false, m.seq, m.nextFC(), ble.OTAData(ble.MacOTAData, x.id, x.sent, x.data[off:end]))
		if m.write(st, f, st.key) != nil {
			break
		}
		x.sent = x.base + end
		x.deadline = now.Add(OTAAckTimeout)
	}
}

func (m *Manager) onOTAAck(st *lockState, p []byte, now time.Time) {
	a, err := ble.ParseOTAAck(p)
	x := st.ota
	if err != nil || x == nil || a.OTAID != uint16(x.id) {
		return
	}
	switch a.Status {
	case ble.OTAAckStale:
		st.ota = nil
		m.otaProgress(st, x.id, a.NextOffset, "stale", "lock has no such OTA session", now)
		return
	case ble.OTAAckFlash:
		st.ota = nil
		m.otaProgress(st, x.id, a.NextOffset, "failed", "lock flash write failed", now)
		return
	case ble.OTAAckDone:
		st.ota = nil
		m.otaProgress(st, x.id, a.NextOffset, "done", "", now)
		return
	}
	if a.NextOffset < x.base || a.NextOffset > x.end() {
		// The lock is somewhere outside this block (e.g. it lost progress):
		// let the platform send the block it needs.
		st.ota = nil
		m.otaProgress(st, x.id, a.NextOffset, "need", "lock expects another block", now)
		return
	}
	x.acked, x.retries = a.NextOffset, 0
	if a.Status == ble.OTAAckGap || x.sent < x.acked {
		x.sent = x.acked
	}
	if x.acked >= x.end() {
		st.ota = nil
		m.otaProgress(st, x.id, x.acked, "need", "", now)
		return
	}
	m.otaPump(st, now)
}

// otaTick: go back to the last acknowledged byte when the lock went quiet,
// and keep the window full.
func (m *Manager) otaTick(st *lockState, now time.Time) {
	x := st.ota
	if x == nil {
		return
	}
	if x.sent > x.acked && now.After(x.deadline) {
		x.retries++
		if x.retries > OTAMaxRetries {
			st.ota = nil
			m.otaProgress(st, x.id, x.acked, "failed", "no OTA_ACK after retries", now)
			return
		}
		x.sent = x.acked
	}
	m.otaPump(st, now)
}

func (m *Manager) otaLinkDown(st *lockState, now time.Time) {
	if x := st.ota; x != nil {
		st.ota = nil
		m.otaProgress(st, x.id, x.acked, "link_down", "lock disconnected", now)
	}
}
