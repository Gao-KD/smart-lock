package ble

import (
	"crypto/subtle"
	"encoding/binary"
	"errors"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
)

// Phone key over BLE (docs/ble/protocol.md 8.1, C: common/slp/src/ble.c).
// The platform hands a phone Pub + PhoneKey; the phone answers the lock's
// CHALLENGE with an OPEN whose proof is keyed by PhoneKey, so nothing that
// goes over the air can be replayed.
const (
	PhChallenge    = 0x01
	PhOpen         = 0x02
	PhResult       = 0x03
	PhVersion      = 1
	PhNonceLen     = 8
	PhPubLen       = 9
	PhChallengeLen = 18
	PhOpenLen      = 26
	PhResultLen    = 6
	PhTime         = 0x0d
)

// PhonePub is the token's public part: USER_ID u32 | VALID_TO u32 | FLAGS u8.
func PhonePub(userID uint32, validTo time.Time, flags uint8) []byte {
	b := binary.LittleEndian.AppendUint32(nil, userID)
	b = binary.LittleEndian.AppendUint32(b, uint32(validTo.Unix()))
	return append(b, flags)
}

// PhoneKey derives K_ph from the lock's K_app (platform side).
func PhoneKey(appKey []byte, lockEUI uint64, pub []byte) []byte {
	k := slp.AppMAC(appKey, lockEUI, append([]byte("BK1"), pub...))
	return append(k, slp.AppMAC(appKey, lockEUI, append([]byte("BK2"), pub...))...)
}

// ParsePhoneChallenge returns the lock EUI and its nonce.
func ParsePhoneChallenge(b []byte) (eui uint64, nonce []byte, err error) {
	if len(b) != PhChallengeLen || b[0] != PhChallenge || b[1] != PhVersion {
		return 0, nil, errors.New("ble: not a phone CHALLENGE")
	}
	return binary.LittleEndian.Uint64(b[2:]), append([]byte(nil), b[10:18]...), nil
}

// PhoneTime builds TIME: the platform's clock, signed for the nonce of the
// phone connection it is meant for (platform side).
func PhoneTime(appKey []byte, lockEUI uint64, nonceL []byte, now time.Time) []byte {
	t := binary.LittleEndian.AppendUint32(nil, uint32(now.Unix()))
	mac := slp.AppMAC(appKey, lockEUI, append(append([]byte("BTM"), t...), nonceL...))
	return append(append([]byte{PhTime}, t...), mac...)
}

func phoneProof(kph []byte, eui uint64, pub, nonceL, nonceP []byte) []byte {
	m := append([]byte("BKO"), pub...)
	m = append(m, nonceL...)
	return slp.AppMAC(kph, eui, append(m, nonceP...))
}

func phoneResultMAC(kph []byte, eui uint64, result uint8, nonceL, nonceP []byte) []byte {
	m := append([]byte("BKR"), result)
	m = append(m, nonceL...)
	return slp.AppMAC(kph, eui, append(m, nonceP...))[:4]
}

// PhoneOpen builds the phone's OPEN for a CHALLENGE (phone side).
func PhoneOpen(kph []byte, eui uint64, pub, nonceL, nonceP []byte) []byte {
	b := append([]byte{PhOpen}, pub...)
	b = append(b, nonceP...)
	return append(b, phoneProof(kph, eui, pub, nonceL, nonceP)...)
}

// VerifyPhoneResult checks the lock's RESULT and returns the result code.
func VerifyPhoneResult(kph []byte, eui uint64, nonceL, nonceP, msg []byte) (uint8, error) {
	if len(msg) != PhResultLen || msg[0] != PhResult {
		return 0, errors.New("ble: not a phone RESULT")
	}
	if subtle.ConstantTimeCompare(msg[2:6], phoneResultMAC(kph, eui, msg[1], nonceL, nonceP)) != 1 {
		return 0, errors.New("ble: RESULT not from this lock")
	}
	return msg[1], nil
}
