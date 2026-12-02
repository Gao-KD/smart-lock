package simnet

import "encoding/binary"

// UDP wire format between a BLE gateway host and the simulated BLE air in
// blesim (firmware/lock/port/blesim/blesim.c), one UDP port per gateway. It
// stands in for the gateway's BLE controller (NCP over UART / HCI). Locks are
// addressed by EUI; a real driver maps BLE addresses to EUIs from the binding.
const (
	// gateway -> blesim
	BleHello      = 0x11 // gw_eui u64 (every 2 s: "this gateway is alive")
	BleConnect    = 0x12 // lock_eui u64
	BleDisconnect = 0x13 // lock_eui u64
	BleWrite      = 0x14 // lock_eui u64 | SLP frame

	// blesim -> gateway
	BleAdv           = 0x91 // lock_eui u64 | rssi i8 | AD payload
	BleConnected     = 0x92 // lock_eui u64 | rssi i8
	BleConnectFailed = 0x93 // lock_eui u64
	BleDisconnected  = 0x94 // lock_eui u64 | reason u8
	BleNotify        = 0x95 // lock_eui u64 | SLP frame
)

// BleMsg encodes one gateway -> blesim message.
func BleMsg(typ byte, eui uint64, body []byte) []byte {
	b := binary.LittleEndian.AppendUint64([]byte{typ}, eui)
	return append(b, body...)
}
