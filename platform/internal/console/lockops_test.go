package console

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/ble"
	"github.com/Gao-KD/smart-lock/common/slpgo/simnet"
	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/platform/internal/dispatch"
)

// opsLock plays a v1.1 lock behind a gateway: it answers the new commands
// the way docs/ble/lock-protocol.md says and takes OTA blocks.
type opsLock struct {
	eui      uint64
	upseq    uint32
	fw       []byte
	bound    int
	authNo   uint32
	otaID    uint32
	otaSize  uint32
	otaHash  []byte
	img      []byte
	newFw    []byte
	resetCnt int
	logs     map[uint32]bool // LOG_SEQs still in the lock's log ring (READ_LOG)
}

type opsBench struct {
	t     *testing.T
	c     *Console
	lock  *opsLock
	mu    sync.Mutex
	down  []dispatch.Item
	ota   []otaDown
	srv   *httptest.Server
	dropN int // lose this many down/ota blocks' worth of progress (link_down)
}

func (b *opsBench) Publish(_ context.Context, bt dispatch.Batch) error {
	b.mu.Lock()
	b.down = append(b.down, bt.Items...)
	b.mu.Unlock()
	return nil
}

func newOpsBench(t *testing.T) *opsBench {
	layout := simnet.Layout{Building: 1, Floors: 1, Rooms: 4, FloorsPerGW: 1, LocksPerGW: 2}
	b := &opsBench{t: t}
	reg := Registry{Tenant: "s", Layout: layout, Routes: NewRoutes()}
	svc := dispatch.New(dispatch.Config{}, reg, Sealer{}, b)
	b.c = New("s", layout, svc, time.Minute)
	b.c.Reg = reg
	b.c.PublishRaw = func(topic string, p []byte) {
		if !strings.HasSuffix(topic, "/down/ota") {
			t.Errorf("topic %s", topic)
		}
		var d otaDown
		if err := json.Unmarshal(p, &d); err != nil {
			t.Fatal(err)
		}
		b.mu.Lock()
		b.ota = append(b.ota, d)
		b.mu.Unlock()
	}
	b.lock = &opsLock{eui: simnet.LockEUI(1, 1, 1), fw: slp.FwVer(1, 2, 0, 0)}
	b.srv = httptest.NewServer(b.c.Handler())
	t.Cleanup(b.srv.Close)
	return b
}

func (b *opsBench) up(m *slp.AppMsg) {
	l := b.lock
	l.upseq++
	if m.Cmd != slp.RspResult {
		m.MsgID = l.upseq // events: the lock's own increasing sequence
	}
	p, _ := json.Marshal(upMsg{LockEUI: hex.EncodeToString(binary.BigEndian.AppendUint64(nil, l.eui)),
		AppPayload: slp.SealUp(simnet.Key(simnet.TagApp, l.eui), l.eui, l.upseq, m)})
	kind := "up/event"
	if m.Cmd == slp.RspResult {
		kind = "up/result"
	}
	b.c.HandleUplink("gw-1-1", kind, p)
}

func (b *opsBench) progress(id, next uint32, state string) {
	p, _ := json.Marshal(otaProgress{LockEUI: hex.EncodeToString(binary.BigEndian.AppendUint64(nil, b.lock.eui)), OTAID: id, NextOffset: next, State: state})
	b.c.HandleUplink("gw-1-1", "up/ota", p)
}

// exec runs one downlink on the lock and returns its answer.
func (l *opsLock) exec(m *slp.AppMsg) []*slp.AppMsg {
	res := slp.TLV{Type: slp.TLVResult, Value: []byte{slp.ResultOK}}
	rsp := &slp.AppMsg{Cmd: slp.RspResult, MsgID: m.MsgID, TLV: []slp.TLV{res}}
	set := func(r uint8) { rsp.TLV[0].Value[0] = r }
	var extra []*slp.AppMsg
	switch m.Cmd {
	case slp.CmdReadLog:
		from, _ := m.U32(slp.TLVLogSeq)
		cnt, _ := m.U16(slp.TLVCount)
		n := uint16(0)
		for s := from; s < from+uint32(cnt); s++ {
			if l.logs[s] {
				extra = append(extra, &slp.AppMsg{Cmd: slp.EvtAccess, TLV: []slp.TLV{slp.U32(slp.TLVLogSeq, s),
					slp.U8(slp.TLVResult, slp.ResultOK), slp.U8(slp.TLVReplayed, 1)}})
				n++
			}
		}
		rsp.TLV = append(rsp.TLV, slp.U16(slp.TLVCount, n))
	case slp.CmdDevInfo:
		rsp.TLV = append(rsp.TLV, slp.TLV{Type: slp.TLVFwVer, Value: l.fw}, slp.U8(slp.TLVHwVer, 2),
			slp.TLV{Type: slp.TLVModel, Value: []byte("SL-54L")}, slp.U8(slp.TLVBindState, uint8(l.bound)),
			slp.U32(slp.TLVOTASize, 512*1024), ble.GatewayTLV(simnet.GatewayEUI(1, 1), simnet.BLEAddr(simnet.GatewayEUI(1, 1)), 1))
	case slp.CmdConfigGet:
		rsp.TLV = append(rsp.TLV, slp.U16(slp.TLVCfgAutolockS, 5), slp.U16(slp.TLVCfgTZOffset, 480))
	case slp.CmdConfig:
		if _, ok := m.Find(ble.TLVCfgBLEGateway); ok {
			l.bound = 1
		}
	case slp.CmdFactoryReset:
		no, _ := m.U32(slp.TLVAuthNo)
		if no <= l.authNo {
			set(slp.ResultDenied)
		} else {
			l.authNo, l.bound = no, 0
			l.resetCnt++
		}
	case slp.CmdOTABegin:
		id, _ := m.U32(slp.TLVOTAID)
		size, _ := m.U32(slp.TLVOTASize)
		h, _ := m.Find(slp.TLVOTAHash)
		ver, _ := m.Find(slp.TLVFwVer)
		if id != l.otaID || !bytes.Equal(h, l.otaHash) {
			l.otaID, l.otaSize, l.otaHash, l.img, l.newFw = id, size, h, nil, ver
		}
		st := uint8(slp.OTAReceiving)
		if uint32(len(l.img)) == size {
			st = slp.OTAReceived
		}
		rsp.TLV = append(rsp.TLV, slp.U32(slp.TLVOTAOffset, uint32(len(l.img))/4096*4096), slp.U8(slp.TLVOTAState, st))
		l.img = l.img[:uint32(len(l.img))/4096*4096] // resumes from the last persisted page
	case slp.CmdOTAApply:
		sum := sha256.Sum256(l.img)
		if !bytes.Equal(sum[:], l.otaHash) {
			set(slp.ResultVerifyFail)
			break
		}
		l.fw = l.newFw
		extra = append(extra, &slp.AppMsg{Cmd: slp.EvtOTA, TLV: []slp.TLV{slp.U32(slp.TLVOTAID, l.otaID),
			slp.U8(slp.TLVOTAState, slp.OTAConfirmed), {Type: slp.TLVFwVer, Value: l.fw}}})
	}
	return append([]*slp.AppMsg{rsp}, extra...)
}

// run plays gateway + lock until nothing is pending.
func (b *opsBench) run() {
	for i := 0; i < 10000; i++ {
		b.mu.Lock()
		down, ota := b.down, b.ota
		b.down, b.ota = nil, nil
		b.mu.Unlock()
		if len(down) == 0 && len(ota) == 0 {
			return
		}
		for _, it := range down {
			m, err := slp.OpenDown(simnet.Key(simnet.TagApp, it.LockEUI), it.LockEUI, it.AppPayload)
			if err != nil {
				b.t.Fatal(err)
			}
			for _, r := range b.lock.exec(m) {
				b.up(r)
			}
		}
		for _, d := range ota {
			l := b.lock
			if d.Offset != uint32(len(l.img)) {
				b.progress(d.OTAID, uint32(len(l.img)), "need")
				continue
			}
			if b.dropN > 0 && d.Offset > 0 {
				b.dropN--
				l.img = append(l.img, d.Data[:100]...) // got part of the block, then the link dropped
				b.progress(d.OTAID, uint32(len(l.img)), "link_down")
				b.up(&slp.AppMsg{Cmd: slp.EvtHeartbeat, TLV: []slp.TLV{slp.U8(slp.TLVHBReason, slp.HBReconnect)}})
				continue
			}
			l.img = append(l.img, d.Data...)
			if uint32(len(l.img)) == d.Size {
				b.progress(d.OTAID, d.Size, "done")
			} else {
				b.progress(d.OTAID, uint32(len(l.img)), "need")
			}
		}
	}
	b.t.Fatal("bench did not settle")
}

func (b *opsBench) post(path, body string) *http.Response {
	r, err := http.Post(b.srv.URL+path, "application/json", strings.NewReader(body))
	if err != nil {
		b.t.Fatal(err)
	}
	return r
}

func TestLockOpsQueriesBindReset(t *testing.T) {
	b := newOpsBench(t)
	b.post("/api/locks/101/bind", `{}`)
	b.post("/api/locks/101/query", `{"what":"devinfo"}`)
	b.post("/api/locks/101/query", `{"what":"config"}`)
	b.run()
	if b.lock.bound != 1 {
		t.Fatal("bind CONFIG not executed")
	}
	b.c.ops.mu.Lock()
	d := *b.c.ops.device(b.lock.eui)
	b.c.ops.mu.Unlock()
	if d.FwVer != "1.2.0+0" || d.Model != "SL-54L" || d.OTASlot != 512*1024 || len(d.Bindings) != 1 ||
		d.Bindings[0].Gateway != "gw-1-1" || d.Config["tz_offset_min"] != 480 || d.Bound == nil || !*d.Bound {
		t.Fatalf("device view %+v", d)
	}
	b.post("/api/locks/101/factory-reset", `{"scope":"all"}`)
	b.post("/api/locks/101/factory-reset", `{"scope":"creds"}`)
	b.run()
	if b.lock.resetCnt != 2 {
		t.Fatalf("resets %d: auth numbers must increase", b.lock.resetCnt)
	}
	if r := b.post("/api/locks/101/factory-reset", `{"scope":"bogus"}`); r.StatusCode != 400 {
		t.Fatal(r.Status)
	}
}

func TestMaintPackageRoundTrip(t *testing.T) {
	b := newOpsBench(t)
	r := b.post("/api/locks/101/maint-package", `{"ops":["bind","devinfo"]}`)
	var pkg maintPackage
	if err := json.NewDecoder(r.Body).Decode(&pkg); err != nil {
		t.Fatal(err)
	}
	if len(pkg.Messages) != 4 { // time sync, bind 1/2, bind 2/2, devinfo
		t.Fatalf("%d messages", len(pkg.Messages))
	}
	// The phone: MAINT login with the package's key, then relay.
	eui := b.lock.eui
	pub, _ := hex.DecodeString(pkg.TokenPub)
	kph, _ := hex.DecodeString(pkg.PhoneKey)
	if !bytes.Equal(kph, ble.PhoneKey(simnet.Key(simnet.TagApp, eui), eui, pub)) || pub[8] != ble.TokenFMaint {
		t.Fatal("maintenance token")
	}
	var ups []string
	for _, m := range pkg.Messages {
		raw, _ := hex.DecodeString(m.Relay)
		dm, err := slp.OpenDown(simnet.Key(simnet.TagApp, eui), eui, raw[1:])
		if err != nil || raw[0] != ble.PhRelayDown {
			t.Fatal("relay message does not open on the lock")
		}
		for _, rsp := range b.lock.exec(dm) {
			b.lock.upseq++
			ups = append(ups, hex.EncodeToString(append([]byte{ble.PhRelayUp}, slp.SealUp(simnet.Key(simnet.TagApp, eui), eui, b.lock.upseq, rsp)...)))
		}
	}
	body, _ := json.Marshal(map[string]any{"relay_up": ups})
	if r := b.post("/api/locks/101/maint-upload", string(body)); r.StatusCode != 200 {
		t.Fatal(r.Status)
	}
	b.c.ops.mu.Lock()
	d := *b.c.ops.device(eui)
	b.c.ops.mu.Unlock()
	if b.lock.bound != 1 || d.Model != "SL-54L" || len(d.Bindings) != 1 {
		t.Fatalf("after upload %+v", d)
	}
}

func uploadImage(t *testing.T, b *opsBench, n int) otaImage {
	img := make([]byte, n)
	for i := range img {
		img[i] = byte(i * 13)
	}
	r, err := http.Post(b.srv.URL+"/api/ota/images?version=1.3.0", "application/octet-stream", bytes.NewReader(img))
	if err != nil || r.StatusCode != 201 {
		t.Fatalf("%v %v", err, r.Status)
	}
	var v otaImage
	_ = json.NewDecoder(r.Body).Decode(&v)
	return v
}

func TestOTASessionWithResume(t *testing.T) {
	b := newOpsBench(t)
	img := uploadImage(t, b, 3*4096+1000)
	b.dropN = 1 // the link drops once in the middle
	if r := b.post("/api/locks/101/ota", `{"image_id":"`+img.ID+`"}`); r.StatusCode != 202 {
		t.Fatal(r.Status)
	}
	b.run()
	s := b.c.otaSessionFor(b.lock.eui)
	if s.State != "confirmed" || string(b.lock.fw) != string(slp.FwVer(1, 3, 0, 0)) {
		t.Fatalf("session %+v, lock fw %v", *s, b.lock.fw)
	}
	if r := b.post("/api/locks/101/ota", `{"image_id":"nope"}`); r.StatusCode != 409 {
		t.Fatal(r.Status)
	}
	// Same version again: the lock says CONFIRMED... our fake keeps the
	// finished session, so OTA_BEGIN finds every byte and goes to APPLY.
	if r := b.post("/api/locks/101/ota", `{"image_id":"`+img.ID+`"}`); r.StatusCode != 202 {
		t.Fatal(r.Status)
	}
	b.run()
	if s := b.c.otaSessionFor(b.lock.eui); s.State != "confirmed" {
		t.Fatalf("%+v", *s)
	}
}

func TestParseFwVer(t *testing.T) {
	for s, want := range map[string]string{"1.3.0": "01030000", "2.0.1+7": "02000107"} {
		v, err := parseFwVer(s)
		if err != nil || hex.EncodeToString(v) != want {
			t.Fatalf("%s: %x %v", s, v, err)
		}
	}
	if _, err := parseFwVer("1.3"); err == nil {
		t.Fatal("1.3 accepted")
	}
}
