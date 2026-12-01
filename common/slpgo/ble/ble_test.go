package ble

import (
	"encoding/hex"
	"testing"

	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
)

// Cross-language vector: firmware/lock/tests/test_ble.c (test_adv_vector)
// builds the same advertisement in C.
func TestAdvInteropVector(t *testing.T) {
	key := []byte("0123456789abcdef")
	got := hex.EncodeToString(BuildAdv(key, 0x5A00000000010203, FlagAny|FlagAlarm, 0x01020304))
	const want = "02010615ffffff0103030201000000005a04030201c20496d2"
	if got != want {
		t.Fatalf("got %s", got)
	}
}

func TestAdvRoundTrip(t *testing.T) {
	key := []byte("link-key-0123456")
	b := BuildAdv(key, 0x5A00000000010101, FlagReturn, 77)
	if len(b) != AdvLen {
		t.Fatalf("len %d", len(b))
	}
	// Scan responses / other AD structures before ours are skipped.
	a, err := ParseAdv(append([]byte{0x03, 0x03, 0x01, 0x5a}, b...))
	if err != nil || a.EUI != 0x5A00000000010101 || a.Flags != FlagReturn || a.Ctr != 77 {
		t.Fatalf("%+v %v", a, err)
	}
	if !a.Verify(key) || a.Verify([]byte("other-key-012345")) {
		t.Fatal("verify")
	}
	a.Flags |= FlagAny // forged flag
	if a.Verify(key) {
		t.Fatal("forged flags verified")
	}
}

func TestFramesAndAuth(t *testing.T) {
	key := []byte("link-key-0123456")
	ch := []byte{1, 2, 3, 4, 5, 6, 7, 8}
	f := Unicast(slp.FTMacCmd, false, 3, 10, AuthRsp(ch, 0x665E1000, RolePrimary))
	b, err := f.EncodeSecure(key, 0x6A00000000000101)
	if err != nil {
		t.Fatal(err)
	}
	g, err := slp.DecodeSecure(b, func(*slp.Frame) ([]byte, uint64, error) { return key, 0x6A00000000000101, nil })
	if err != nil || g.DstMode != slp.AddrNone || g.PAN != PAN || len(g.Payload) != AuthRspLen {
		t.Fatalf("%+v %v", g, err)
	}
	req := append([]byte{MacAuthReq}, ch...)
	req = append(req, AuthReconnect, 1, FlagAlarm)
	r, ok := ParseAuthReq(req)
	if !ok || r.Reason != AuthReconnect || r.Flags != FlagAlarm || r.Challenge[7] != 8 {
		t.Fatalf("%+v", r)
	}
	if tlv := GatewayTLV(0x6A00000000000101, [6]byte{1, 2, 3, 4, 5, 6}, RoleBackup); len(tlv.Value) != 15 || tlv.Value[14] != RoleBackup {
		t.Fatal("tlv")
	}
}
