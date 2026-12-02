package ble

import (
	"encoding/binary"
	"errors"

	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
)

// GatewayConfig is the BLE gateway's configuration on down/gw (retained,
// JSON): which locks it serves, as primary or backup, and their K_link
// wrapped for this gateway. docs/ble/protocol.md 10.3.
type GatewayConfig struct {
	Radio    string       `json:"radio"`   // "ble"
	Version  uint64       `json:"version"` // grows with every change; older ones are ignored
	MaxConns int          `json:"max_conns,omitempty"`
	GroupKey []byte       `json:"group_key"` // K_grp link key, wrapped (subject = gateway EUI)
	Locks    []ConfigLock `json:"locks"`
}

type ConfigLock struct {
	LockEUI string `json:"lock_eui"` // 16 hex digits
	Role    string `json:"role"`     // primary | backup
	LinkKey []byte `json:"link_key"` // K_link, wrapped (subject = lock EUI)
}

const wrapMIC = 8

func wrapAAD(subject uint64) []byte {
	return binary.BigEndian.AppendUint64([]byte("SLKW"), subject)
}

// WrapKey seals a 16-byte key for one gateway: AES-CCM under the gateway's
// wrapping key, bound to the key's subject (lock or gateway EUI). On
// hardware the platform wraps for the gateway's secure element and the key
// is unwrapped inside it.
func WrapKey(kWrap []byte, gwEUI, subject uint64, key []byte) []byte {
	return slp.CCMSeal(kWrap, slp.Nonce(gwEUI, uint32(subject), slp.SecEncMIC64), wrapAAD(subject), key, wrapMIC)
}

// UnwrapKey reverses WrapKey; a key wrapped for another gateway or subject
// does not open.
func UnwrapKey(kWrap []byte, gwEUI, subject uint64, wrapped []byte) ([]byte, error) {
	k, err := slp.CCMOpen(kWrap, slp.Nonce(gwEUI, uint32(subject), slp.SecEncMIC64), wrapAAD(subject), wrapped, wrapMIC)
	if err != nil || len(k) != 16 {
		return nil, errors.New("ble: wrapped key does not open")
	}
	return k, nil
}
