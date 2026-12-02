package ble

import (
	"encoding/hex"
	"testing"
	"time"
)

// Shared with firmware/lock/tests/test_ble.c (test_phone_vector).
func TestPhoneVector(t *testing.T) {
	kApp := []byte("0123456789abcdef")
	const eui = 0x5A00000000010203
	pub := PhonePub(9001, time.Unix(1800003600, 0), 0x01)
	kph := PhoneKey(kApp, eui, pub)
	nl := []byte{0, 1, 2, 3, 4, 5, 6, 7}
	np := []byte{0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7}
	open := PhoneOpen(kph, eui, pub, nl, np)
	if len(open) != PhOpenLen {
		t.Fatalf("OPEN %d bytes", len(open))
	}
	if got := hex.EncodeToString(kph); got != "6afbac04a97c2ba11fe58f66b6fc8f32" {
		t.Errorf("K_ph %s", got)
	}
	if got := hex.EncodeToString(open); got != "022923000010e0496b01a0a1a2a3a4a5a6a72af5e2e01951604e" {
		t.Errorf("OPEN %s", got)
	}

	// RESULT round trip, and a RESULT under another key is refused
	res := append([]byte{PhResult, 0}, phoneResultMAC(kph, eui, 0, nl, np)...)
	if r, err := VerifyPhoneResult(kph, eui, nl, np, res); err != nil || r != 0 {
		t.Fatalf("result %d %v", r, err)
	}
	if _, err := VerifyPhoneResult(PhoneKey(kApp, eui+1, pub), eui, nl, np, res); err == nil {
		t.Fatal("RESULT verified under a foreign key")
	}
	ch := append([]byte{PhChallenge, PhVersion, 3, 2, 1, 0, 0, 0, 0, 0x5A}, nl...)
	if e, n, err := ParsePhoneChallenge(ch); err != nil || e != eui || hex.EncodeToString(n) != "0001020304050607" {
		t.Fatalf("challenge %x %x %v", e, n, err)
	}
}

func TestWrapKey(t *testing.T) {
	kw := []byte("wrap-key-0123456")
	k := []byte("link-key-0123456")
	w := WrapKey(kw, 0x6A01, 0x5A0102, k)
	if got, err := UnwrapKey(kw, 0x6A01, 0x5A0102, w); err != nil || string(got) != string(k) {
		t.Fatalf("unwrap %q %v", got, err)
	}
	if _, err := UnwrapKey(kw, 0x6A02, 0x5A0102, w); err == nil {
		t.Fatal("opened for another gateway")
	}
	if _, err := UnwrapKey(kw, 0x6A01, 0x5A0103, w); err == nil {
		t.Fatal("opened for another lock")
	}
}
