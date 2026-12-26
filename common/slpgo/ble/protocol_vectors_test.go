package ble

// Vectors N1..N10 of docs/ble/lock-protocol.md (section 22): the messages
// added for install mode, the phone maintenance channel, queries, factory
// reset and OTA. Same keys and EUIs as vectors_test.go. If one of these
// fails, either the code or the document is wrong: fix both together, the
// lock firmware vendor builds against the document.

import (
	"crypto/sha256"
	"encoding/hex"
	"testing"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
)

func seqBytes(first, n byte) []byte {
	b := make([]byte, n)
	for i := range b {
		b[i] = first + byte(i)
	}
	return b
}

func eqHex(t *testing.T, name string, got []byte, want string) {
	t.Helper()
	if hex.EncodeToString(got) != want {
		t.Errorf("%s:\n got  %x\n want %s", name, got, want)
	}
}

func mustFrame(t *testing.T, f *slp.Frame, key []byte, sender uint64) []byte {
	t.Helper()
	b, err := f.EncodeSecure(key, sender)
	if err != nil {
		t.Fatal(err)
	}
	return b
}

func TestLockProtocolVectors(t *testing.T) {
	kl, ka := vecKLink, vecKApp

	// N1 install-mode advertisement
	eqHex(t, "N1", BuildAdv(kl, vecLock, FlagUnbound, 0x10), "02010615ffffff0110030201000000005a100000005f9bb268")

	// N2 AUTH_RSP carrying the gateway EUI as SRC (LONG)
	f := Unicast(slp.FTMacCmd, false, 1, 0x1000, AuthRsp(seqBytes(1, 8), 1764576000, RolePrimary))
	f.SrcMode, f.Src = slp.AddrLong, vecGW
	n2 := mustFrame(t, f, kl, vecGW)
	eqHex(t, "N2", n2, "0c0c01e5b1010100000000006a00100000012981b89ca3b57c8426aa0f3be9950a0e63aeb8d4")
	if d, err := slp.DecodeSecure(n2, func(fr *slp.Frame) ([]byte, uint64, error) { return kl, fr.Src, nil }); err != nil || d.Src != vecGW {
		t.Fatalf("N2 decode: %v", err)
	}

	// N3 binding CONFIG: primary + backup + primary's group keys
	gv := []byte{0x01, 0x01, 0, 0, 0, 0, 0, 0x6a}
	gv = append(gv, seqBytes(0x10, 16)...)
	gv = append(gv, seqBytes(0x20, 16)...)
	cfg := &slp.AppMsg{Cmd: slp.CmdConfig, MsgID: 2001, TLV: []slp.TLV{
		GatewayTLV(vecGW, [6]byte{0x01, 0x01}, RolePrimary),
		GatewayTLV(0x6A00000000000102, [6]byte{0x02, 0x01}, RoleBackup),
		{Type: 0x51, Value: gv}}}
	eqHex(t, "N3 plain", cfg.Encode(), "30d107000000000000500f010100000000006a01010000000001500f020100000000006a020100000000025128010100000000006a101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f")
	sealed := slp.SealDown(ka, vecLock, cfg)
	eqHex(t, "N3 sealed", sealed, "30d107000000000000584abc8052d16a8668dfe331b21db216e0cf76b0e1b139d4b73964b4a5e60ac924e00f14e24d552ff25ab178df2c0683380209d288f43eb53e6ff4907ec9b017784035553474d392acd93ab564ed65abc1cfdf3d")
	eqHex(t, "N3 frame", mustFrame(t, Unicast(slp.FTData, true, 4, 0x1002, sealed), kl, vecGW),
		"2a0004e5b10210000001459ee7e3563779e89e1c38d6bd7447683a85af8071b71d683c8063c89124bd57886273f6365c030b5acd8da0b189b3ca53e2230b2fc47dae1c23faf3b94b4eb08a011226256f14ad82cb61540e8d6f3db28e6343586f6832fc7cc84b26ee4005138381")

	// N4 phone maintenance login
	nl, np := seqBytes(0xa0, 8), seqBytes(0xb0, 8)
	pub := []byte{0x91, 0x5f, 0x01, 0x00, 0x80, 0x9c, 0x2e, 0x69, TokenFMaint}
	kph := PhoneKey(ka, vecLock, pub)
	eqHex(t, "N4 K_ph", kph, "a09f7bb22ab6e919c1971995b70b33b3")
	eqHex(t, "N4 MAINT_AUTH", MaintAuth(kph, vecLock, pub, nl, np), "04915f0100809c2e6910b0b1b2b3b4b5b6b7aa95b3847d592dc6")
	if r, err := VerifyPhoneResult(kph, vecLock, nl, np, []byte{0x03, 0x00, 0x12, 0x56, 0xab, 0xe9}); err != nil || r != 0 {
		t.Fatalf("N4 RESULT: %v", err)
	}

	// 11.8 TIME, also in firmware/lock/tests/test_ble.c
	eqHex(t, "TIME", PhoneTime(ka, vecLock, seqBytes(0, 8), time.Unix(1764576000, 0)), "0d004b2d69339fddbf2f5fb35d")

	// N5 STATUS relayed through the phone, and its answer
	st := &slp.AppMsg{Cmd: slp.CmdStatus, MsgID: 3001, ExpiresAt: 1764576060}
	eqHex(t, "N5 down", append([]byte{PhRelayDown}, slp.SealDown(ka, vecLock, st)...), "0550b90b00003c4b2d691c3c5fb42e2b6321")
	rsp := &slp.AppMsg{Cmd: slp.RspResult, MsgID: 3001, TLV: []slp.TLV{slp.U8(slp.TLVResult, 0), slp.U16(slp.TLVBatteryMV, 5800),
		slp.U8(slp.TLVLockState, 0), slp.U16(slp.TLVCredCount, 3), slp.U8(slp.TLVBattLevel, 0), slp.U8(slp.TLVFlags, 0),
		slp.U32(slp.TLVLogSeq, 42), slp.U16(slp.TLVCfgAutolockS, 5), slp.U8(slp.TLVCfgRemote, 1),
		{Type: slp.TLVFwVer, Value: slp.FwVer(1, 2, 0, 7)}}}
	eqHex(t, "N5 rsp plain", rsp.Encode(), "80b90b0000000000000101000802a8160a01000b0203000c01001a010012042a000000400205004201011b0401020007")
	eqHex(t, "N5 up", append([]byte{PhRelayUp}, slp.SealUp(ka, vecLock, 20, rsp)...),
		"061400000080b90b000000000000406574c808534254b6db0c455bf557b3973967b2c4b31566890a776bac5f28a8956ce2b6193bbadba08a5c499bfb71")

	// N6 FACTORY_RESET
	fr := &slp.AppMsg{Cmd: slp.CmdFactoryReset, MsgID: 4001, ExpiresAt: 1764576300,
		TLV: []slp.TLV{slp.U32(slp.TLVAuthNo, 1), slp.U8(slp.TLVResetScope, slp.ResetAll)}}
	eqHex(t, "N6 plain", fr.Encode(), "60a10f00002c4c2d692004010000002101ff")
	eqHex(t, "N6 sealed", slp.SealDown(ka, vecLock, fr), "60a10f00002c4c2d6913479924ace63b51eba791f8f5d3250db2")

	// N7 OTA_BEGIN
	hash := sha256.Sum256([]byte("smart-lock demo image"))
	ob := &slp.AppMsg{Cmd: slp.CmdOTABegin, MsgID: 5001, TLV: []slp.TLV{slp.U32(slp.TLVOTAID, 7),
		{Type: slp.TLVFwVer, Value: slp.FwVer(1, 3, 0, 0)}, slp.U32(slp.TLVOTASize, 262144), {Type: slp.TLVOTAHash, Value: hash[:]}}}
	eqHex(t, "N7 plain", ob.Encode(), "4189130000000000002804070000001b04010300002904000004002a200827a8ed8803a20713b2d4e8f97ab3d7519a232afc25adb919efde22b98eab6b")
	eqHex(t, "N7 sealed", slp.SealDown(ka, vecLock, ob), "418913000000000000235327dd77f917a8fe0b76013a1809989fbb9f4a48924ab82b7d42d8259c6ff51f742c09bb560718e764b97e6cd6ef0f79d29cafe863f79054bedab2")

	// N8 OTA_DATA (first 96 bytes) and N9 OTA_ACK
	od := OTAData(MacOTAData, 7, 0, seqBytes(0, 96))
	eqHex(t, "N8 hdr", od[:OTADataHdr], "20070000000000")
	eqHex(t, "N8 frame", mustFrame(t, Unicast(slp.FTMacCmd, false, 5, 0x1010, od), kl, vecGW),
		"0c0005e5b110100000019dc2b2147b6b80a8f9c82823a76eec99929bc0d123f661f87ed69a244f128b800fa5e2db9e919a6048b75b3ef3defb5c8d8fbc9606401bb65ce5b273f4cfa4cb153a74234ff9557f85da3448ae7650a55596bd4ad2d09d5732d5a011a5d2bdcd75ff4055840b8ff1bc3aff44b2")
	oa := BuildOTAAck(MacOTAAck, 7, 0x480, OTAAckStatOK)
	eqHex(t, "N9", oa, "2107008004000000")
	if a, err := ParseOTAAck(oa); err != nil || a.NextOffset != 0x480 || a.OTAID != 7 {
		t.Fatalf("N9 parse: %+v %v", a, err)
	}
	eqHex(t, "N9 frame", mustFrame(t, Unicast(slp.FTMacCmd, false, 9, 0x110, oa), kl, vecLock), "0c0009e5b11001000001782e351a77daa66b22848593532b")

	// N10 EVT_OTA CONFIRMED (event sequence 57 as MSG_ID)
	ev := &slp.AppMsg{Cmd: slp.EvtOTA, MsgID: 57, TLV: []slp.TLV{slp.U32(slp.TLVOTAID, 7), slp.U8(slp.TLVOTAState, slp.OTAConfirmed),
		{Type: slp.TLVFwVer, Value: slp.FwVer(1, 3, 0, 0)}}}
	eqHex(t, "N10 plain", ev.Encode(), "9639000000000000002804070000002c01051b0401030000")
	eqHex(t, "N10 sealed", slp.SealUp(ka, vecLock, 31, ev), "1f0000009639000000000000006d5bd21f4b881d9cdee63fe5fda7b491a7997ae2bc9741")
}
