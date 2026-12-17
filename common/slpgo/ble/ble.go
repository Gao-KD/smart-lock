// Package ble is the Go side of SLB, the BLE edition of the lock <-> gateway
// link: constants, the advertising payload and the MAC command payloads.
// C mirror: common/slp/include/slp/ble.h. Protocol: docs/ble/protocol.md.
//
// SLP frames (common/slpgo/slp) travel unchanged as GATT values. On a BLE
// connection the peer is known, so unicast frames carry no addresses
// (DstMode = SrcMode = AddrNone, PAN = PAN) and group frames carry only the
// group destination (DstMode = AddrShort).
package ble

import (
	"encoding/binary"
	"errors"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
)

// PAN written in BLE-carried SLP frames (part of the CCM AAD).
const PAN = 0xB1E5

// GATT service and characteristics.
const (
	UUIDService = "5a1b0001-8f2c-4b6e-9d3a-6c0e5b7a1f00"
	UUIDRx      = "5a1b0002-8f2c-4b6e-9d3a-6c0e5b7a1f00" // gateway -> lock, write without response
	UUIDTx      = "5a1b0003-8f2c-4b6e-9d3a-6c0e5b7a1f00" // lock -> gateway, notify
)

// Roles of a gateway for a lock.
const (
	RolePrimary = 0x01
	RoleBackup  = 0x02
)

// MAC commands (payload byte 0 of slp.FTMacCmd frames, secured with K_link).
const (
	MacAuthReq = 0x10 // lock -> gw: challenge(8) | reason | batt_level | flags
	MacAuthRsp = 0x11 // gw -> lock: challenge(8) | unix u32 | role
	MacRelease = 0x12 // gw -> lock: disconnect, primary first
	MacLinkQ   = 0x13 // lock -> gw: optional link statistics

	ChallengeLen = 8
	AuthReqLen   = 12
	AuthRspLen   = 14

	AuthBoot      = 0
	AuthReconnect = 1
)

// Advertising flags.
const (
	FlagAny     = 0x01 // backup gateways may connect now
	FlagAlarm   = 0x02 // an alarm waits to be reported
	FlagLowBatt = 0x04
	FlagReturn  = 0x08 // left a backup to return to the primary
	FlagUnbound = 0x10
	FlagPhone   = 0x20 // keypad touched: a phone key may connect now
)

// CompanyID of the manufacturer data (0xFFFF = test id).
const (
	CompanyID  = 0xFFFF
	AdvVersion = 1
	AdvLen     = 25
)

// TLVCfgBLEGateway is SLP_TLV_CFG_BLE_GW: gateway EUI u64 | addr 6 | role.
const TLVCfgBLEGateway = 0x50

// TLVCfgBLEGroup is SLP_TLV_CFG_BLE_GRP: gateway EUI u64 | K_grp link 16 |
// K_grp app 16, the group keys of one bound gateway (install mode,
// docs/manufacturing.md). Only inside a K_app-sealed CONFIG.
const TLVCfgBLEGroup = 0x51

// BindingTLV is one CFG_BLE_GW entry (addr LSB first, as on air).
func BindingTLV(gwEUI uint64, addr [6]byte, role uint8) []byte {
	v := binary.LittleEndian.AppendUint64(nil, gwEUI)
	v = append(v, addr[:]...)
	v = append(v, role)
	return append([]byte{TLVCfgBLEGateway, byte(len(v))}, v...)
}

// GroupTLV is one CFG_BLE_GRP entry.
func GroupTLV(gwEUI uint64, grpLink, grpApp []byte) []byte {
	v := binary.LittleEndian.AppendUint64(nil, gwEUI)
	v = append(v, grpLink[:16]...)
	v = append(v, grpApp[:16]...)
	return append([]byte{TLVCfgBLEGroup, byte(len(v))}, v...)
}

// Timing (docs/ble/protocol.md section 4).
const (
	ConnInterval     = 100 * time.Millisecond
	ConnLatency      = 9
	Supervision      = 6 * time.Second
	AuthTimeout      = 2 * time.Second
	PrimaryWindow    = 60 * time.Second
	BackupReturn     = 30 * time.Minute
	ReturnWindow     = 10 * time.Second
	AdvFast          = 100 * time.Millisecond
	AdvFastFor       = 30 * time.Second
	AdvMid           = time.Second
	AdvMidUntil      = 5 * time.Minute
	AdvSlow          = 2 * time.Second
	MaxGatewaysBound = 2
)

var ErrFormat = errors.New("ble: bad advertising payload")

// Adv is a parsed advertisement.
type Adv struct {
	Version uint8
	Flags   uint8
	EUI     uint64
	Ctr     uint32
	MAC     [4]byte
}

func advMAC(kLink []byte, ver, flags uint8, eui uint64, ctr uint32) []byte {
	m := []byte{'A', 'D', 'V', ver, flags}
	m = binary.LittleEndian.AppendUint64(m, eui)
	m = binary.LittleEndian.AppendUint32(m, ctr)
	return slp.AppMAC(kLink, eui, m)[:4]
}

// BuildAdv returns the 25-byte advertising payload (slb_adv_build).
func BuildAdv(kLink []byte, eui uint64, flags uint8, ctr uint32) []byte {
	b := []byte{0x02, 0x01, 0x06, 21, 0xFF, CompanyID & 0xFF, CompanyID >> 8, AdvVersion, flags}
	b = binary.LittleEndian.AppendUint64(b, eui)
	b = binary.LittleEndian.AppendUint32(b, ctr)
	return append(b, advMAC(kLink, AdvVersion, flags, eui, ctr)...)
}

// ParseAdv finds the SLB manufacturer data in an advertising payload. The
// MAC is not checked (Verify).
func ParseAdv(data []byte) (Adv, error) {
	for i := 0; i < len(data); {
		l := int(data[i])
		if l == 0 || i+1+l > len(data) {
			return Adv{}, ErrFormat
		}
		ad := data[i+1 : i+1+l]
		if ad[0] == 0xFF && l == 21 && binary.LittleEndian.Uint16(ad[1:]) == CompanyID {
			a := Adv{Version: ad[3], Flags: ad[4], EUI: binary.LittleEndian.Uint64(ad[5:]),
				Ctr: binary.LittleEndian.Uint32(ad[13:])}
			copy(a.MAC[:], ad[17:21])
			if a.Version != AdvVersion {
				return Adv{}, ErrFormat
			}
			return a, nil
		}
		i += 1 + l
	}
	return Adv{}, ErrFormat
}

// Verify checks the advertisement's MAC with the lock's K_link.
func (a Adv) Verify(kLink []byte) bool {
	m := advMAC(kLink, a.Version, a.Flags, a.EUI, a.Ctr)
	var d byte
	for i := range 4 {
		d |= m[i] ^ a.MAC[i]
	}
	return d == 0
}

// AuthRsp builds the AUTH_RSP MAC payload.
func AuthRsp(challenge []byte, unix uint32, role uint8) []byte {
	b := append([]byte{MacAuthRsp}, challenge[:ChallengeLen]...)
	b = binary.LittleEndian.AppendUint32(b, unix)
	return append(b, role)
}

// AuthReq is a parsed AUTH_REQ.
type AuthReq struct {
	Challenge [ChallengeLen]byte
	Reason    uint8
	BattLevel uint8
	Flags     uint8
}

// ParseAuthReq parses an AUTH_REQ MAC payload (byte 0 = MacAuthReq).
func ParseAuthReq(p []byte) (AuthReq, bool) {
	if len(p) < AuthReqLen || p[0] != MacAuthReq {
		return AuthReq{}, false
	}
	var r AuthReq
	copy(r.Challenge[:], p[1:9])
	r.Reason, r.BattLevel, r.Flags = p[9], p[10], p[11]
	return r, true
}

// AckPayload is the gateway ACK payload: unix u32.
func AckPayload(unix uint32) []byte { return binary.LittleEndian.AppendUint32(nil, unix) }

// GatewayTLV encodes one SLP_TLV_CFG_BLE_GW value.
func GatewayTLV(gwEUI uint64, addr [6]byte, role uint8) slp.TLV {
	v := binary.LittleEndian.AppendUint64(nil, gwEUI)
	v = append(v, addr[:]...)
	return slp.TLV{Type: TLVCfgBLEGateway, Value: append(v, role)}
}

// Unicast returns a unicast SLP frame header for a BLE link.
func Unicast(typ uint8, ack bool, seq uint8, fc uint32, payload []byte) *slp.Frame {
	return &slp.Frame{Type: typ, Security: true, AckRequest: ack, Seq: seq, PAN: PAN,
		DstMode: slp.AddrNone, SrcMode: slp.AddrNone, FrameCounter: fc, KeyID: slp.KeyLink, Payload: payload}
}

// Named is Unicast with the sender's EUI as source address (SRC = LONG):
// the AUTH_RSP, so a lock in install mode learns which gateway it is.
func Named(f *slp.Frame, eui uint64) *slp.Frame {
	f.SrcMode, f.Src = slp.AddrLong, eui
	return f
}

// Group returns a group SLP frame (K_grp) for a BLE link.
func Group(ack bool, seq uint8, fc uint32, dst uint16, payload []byte) *slp.Frame {
	return &slp.Frame{Type: slp.FTData, Security: true, AckRequest: ack, Seq: seq, PAN: PAN,
		DstMode: slp.AddrShort, Dst: uint64(dst), SrcMode: slp.AddrNone, FrameCounter: fc, KeyID: slp.KeyGrp, Payload: payload}
}
