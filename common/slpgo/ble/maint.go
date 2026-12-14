package ble

import (
	"encoding/binary"
	"errors"

	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
)

// Maintenance channel and OTA transfer (docs/ble/lock-protocol.md).
//
// A phone with a maintenance token (token FLAGS has TokenFMaint) logs in on
// the phone characteristics with MAINT_AUTH instead of OPEN; the lock answers
// with the usual RESULT. After a successful login the phone may relay
// end-to-end app messages (RELAY_DOWN / RELAY_UP), sealed by the platform
// under K_app exactly as they travel through a gateway, and OTA data.
const (
	PhMaintAuth = 0x04 // phone -> lock: pub 9 | nonce_p 8 | proof 8 (label "BKM")
	PhRelayDown = 0x05 // phone -> lock: sealed downlink app message
	PhRelayUp   = 0x06 // lock -> phone: sealed uplink app message
	PhOTAData   = 0x07 // phone -> lock: same body as MAC OTA_DATA
	PhOTAAck    = 0x08 // lock -> phone: same body as MAC OTA_ACK

	PhMaintAuthLen = 26

	// TokenFMaint in the token FLAGS: maintenance login (relay, OTA). It
	// does not open the door unless slp.CredFAdmin is also set.
	TokenFMaint = 0x10
)

// MAC commands for OTA data through a gateway (K_link, no ACK request).
const (
	MacOTAData = 0x20 // gw -> lock: ota_id low 16 | offset u32 | data
	MacOTAAck  = 0x21 // lock -> gw: ota_id low 16 | next_offset u32 | status u8

	OTADataHdr = 7 // id + ota_id 2 + offset 4
	// OTAMaxData through a gateway: a unicast frame leaves 111 bytes of
	// payload. Through a phone the chunk may be longer (ATT value <= 244).
	OTAMaxData   = 104
	OTAChunk     = 96   // what the gateway sends
	OTAAckEvery  = 1024 // the lock acks each time next_offset crosses a multiple of this
	OTAWindow    = 2048 // unacknowledged bytes in flight at most
	OTAAckStatOK = 0
	OTAAckGap    = 1 // offset not the expected one: resend from next_offset
	OTAAckStale  = 2 // no session with this ota_id: send OTA_BEGIN again
	OTAAckDone   = 3 // last byte received (next_offset == size)
	OTAAckFlash  = 4 // write failed
)

// MaintAuth builds the phone's MAINT_AUTH for a CHALLENGE.
func MaintAuth(kph []byte, eui uint64, pub, nonceL, nonceP []byte) []byte {
	m := append([]byte("BKM"), pub...)
	m = append(m, nonceL...)
	m = append(m, nonceP...)
	b := append([]byte{PhMaintAuth}, pub...)
	b = append(b, nonceP...)
	return append(b, slp.AppMAC(kph, eui, m)...)
}

// OTAData builds the body of an OTA_DATA (MAC command or phone opcode).
func OTAData(op uint8, otaID, offset uint32, data []byte) []byte {
	b := []byte{op}
	b = binary.LittleEndian.AppendUint16(b, uint16(otaID))
	b = binary.LittleEndian.AppendUint32(b, offset)
	return append(b, data...)
}

// OTAAck is a parsed OTA_ACK.
type OTAAck struct {
	OTAID      uint16
	NextOffset uint32
	Status     uint8
}

// BuildOTAAck builds an OTA_ACK body (lock side, tests).
func BuildOTAAck(op uint8, otaID uint32, next uint32, status uint8) []byte {
	b := []byte{op}
	b = binary.LittleEndian.AppendUint16(b, uint16(otaID))
	b = binary.LittleEndian.AppendUint32(b, next)
	return append(b, status)
}

// ParseOTAAck parses an OTA_ACK (MacOTAAck or PhOTAAck).
func ParseOTAAck(p []byte) (OTAAck, error) {
	if len(p) != 8 || (p[0] != MacOTAAck && p[0] != PhOTAAck) {
		return OTAAck{}, errors.New("ble: not an OTA_ACK")
	}
	return OTAAck{OTAID: binary.LittleEndian.Uint16(p[1:]), NextOffset: binary.LittleEndian.Uint32(p[3:]), Status: p[7]}, nil
}
