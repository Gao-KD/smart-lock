package ble

// Interop vectors of docs/ble/lock-protocol.md (section 22), also pinned on the C
// side (common/slp/tests/test_ble_vectors.c): the Go platform/gateway code
// must open every frame the C lock firmware builds and vice versa.

import (
	"bytes"
	"encoding/hex"
	"testing"

	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
)

const (
	vecLock = 0x5A00000000010203
	vecGW   = 0x6A00000000000101
)

var (
	vecKLink = []byte("0123456789abcdef")
	vecKApp  = []byte("fedcba9876543210")
)

func vecFrame(t *testing.T, h string, sender uint64) *slp.Frame {
	t.Helper()
	b, _ := hex.DecodeString(h)
	f, err := slp.DecodeSecure(b, func(*slp.Frame) ([]byte, uint64, error) { return vecKLink, sender, nil })
	if err != nil {
		t.Fatalf("%s: %v", h, err)
	}
	if f.PAN != 0xB1E5 || f.DstMode != 0 || f.SrcMode != 0 {
		t.Fatalf("addressing: %+v", f)
	}
	return f
}

func TestLockGuideVectors(t *testing.T) {
	// V2 AUTH_REQ lock -> gateway
	f := vecFrame(t, "0c0001e5b100010000017df0a8eec2269a45094e0a15d2d44368def1", vecLock)
	if f.Type != 4 || f.Seq != 1 || f.FrameCounter != 0x100 || hex.EncodeToString(f.Payload) != "100102030405060708000000" {
		t.Fatalf("V2: %+v %x", f, f.Payload)
	}
	// V3 AUTH_RSP gateway -> lock
	f = vecFrame(t, "0c0001e5b100100000012981b89ca3b57c8426aa0f3be9958e41747d9356", vecGW)
	if f.Type != 4 || f.FrameCounter != 0x1000 || hex.EncodeToString(f.Payload) != "110102030405060708004b2d6901" {
		t.Fatalf("V3: %x", f.Payload)
	}
	// V4 DATA gateway -> lock carrying UNLOCK sealed with K_app
	f = vecFrame(t, "2a0002e5b101100000016e4326684ab7768c1ce7586f0850709f1a9b0117ed96f51b2e0b4c", vecGW)
	if f.Type != 2 || !f.AckRequest || f.Seq != 2 {
		t.Fatalf("V4: %+v", f)
	}
	m, err := slp.OpenDown(vecKApp, vecLock, f.Payload)
	if err != nil || m.Cmd != 0x01 || m.MsgID != 1001 || m.ExpiresAt != 1764576030 || len(m.TLV) != 1 ||
		m.TLV[0].Type != 0x02 || !bytes.Equal(m.TLV[0].Value, []byte{5, 0}) {
		t.Fatalf("V4 app: %+v %v", m, err)
	}
	want := slp.SealDown(vecKApp, vecLock, &slp.AppMsg{Cmd: 0x01, MsgID: 1001, ExpiresAt: 1764576030,
		TLV: []slp.TLV{slp.U16(0x02, 5)}})
	if !bytes.Equal(want, f.Payload) {
		t.Fatalf("V4 seal: %x != %x", want, f.Payload)
	}
	// V5 ACK lock -> gateway
	f = vecFrame(t, "0b0002e5b10101000001da000dcafac9", vecLock)
	if f.Type != 3 || f.Seq != 2 || len(f.Payload) != 0 {
		t.Fatalf("V5: %+v", f)
	}
	// V6 DATA lock -> gateway carrying RESULT sealed with K_app, UPSEQ 7
	f = vecFrame(t, "2a0003e5b1020100000132ac3d29746244d51cb388a13e07a4530637a993610532fec1e2fb0d93cd", vecLock)
	seq, m, err := slp.OpenUp(vecKApp, vecLock, f.Payload)
	if err != nil || seq != 7 || m.Cmd != 0x80 || m.MsgID != 1001 || len(m.TLV) != 1 || m.TLV[0].Type != 0x01 ||
		!bytes.Equal(m.TLV[0].Value, []byte{0}) {
		t.Fatalf("V6: %d %+v %v", seq, m, err)
	}
	// V7 ACK gateway -> lock with the Unix time
	f = vecFrame(t, "0b0003e5b102100000017404cd8a724e97d35192", vecGW)
	if f.Type != 3 || f.Seq != 3 || hex.EncodeToString(f.Payload) != "014b2d69" {
		t.Fatalf("V7: %x", f.Payload)
	}
	if got := hex.EncodeToString(slp.AppMAC(vecKLink, vecLock, []byte("ADV"))); got != "bf5ef13ce2f6a725" {
		t.Fatalf("app_mac: %s", got)
	}
}
