package blegw

import (
	"bytes"
	"encoding/binary"
	"testing"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/ble"
	"github.com/Gao-KD/smart-lock/common/slpgo/simnet"
	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/gateway/internal/runtime"
	"github.com/Gao-KD/smart-lock/gateway/internal/topics"
)

// otaAir is the fake air with locks that also take OTA_DATA the way
// docs/ble/lock-protocol.md 18.5 says: in-order bytes only, an OTA_ACK every
// 1024 bytes, on a gap and at the end.
type otaAir struct {
	*air
	img      map[uint64][]byte
	next     map[uint64]uint32
	size     uint32
	id       uint32
	dropOnce map[uint64]uint32 // drop the chunk at this offset once (lost write)
	chunks   int
}

func (o *otaAir) Write(eui uint64, b []byte) error {
	l := o.locks[eui]
	if l == nil || !l.conn || l.ignore {
		return nil
	}
	g, err := slp.DecodeSecure(b, func(*slp.Frame) ([]byte, uint64, error) { return l.kLink, gwEUI, nil })
	if err == nil && g.Type == slp.FTMacCmd && len(g.Payload) > ble.OTADataHdr && g.Payload[0] == ble.MacOTAData {
		if g.FrameCounter <= l.rxLast {
			return nil
		}
		l.rxLast = g.FrameCounter
		o.chunks++
		off := binary.LittleEndian.Uint32(g.Payload[3:])
		if d, ok := o.dropOnce[eui]; ok && d == off {
			delete(o.dropOnce, eui)
			return nil
		}
		data := g.Payload[ble.OTADataHdr:]
		rxID := uint32(binary.LittleEndian.Uint16(g.Payload[1:]))
		ack := func(st uint8) {
			l.seq++
			p := ble.BuildOTAAck(ble.MacOTAAck, rxID, o.next[eui], st) // echoes the id it got
			o.queue = append(o.queue, Event{Kind: EvData, EUI: eui, Data: l.frame(slp.FTMacCmd, false, l.seq, p)})
		}
		if binary.LittleEndian.Uint16(g.Payload[1:]) != uint16(o.id) {
			ack(ble.OTAAckStale)
			return nil
		}
		if off != o.next[eui] {
			ack(ble.OTAAckGap)
			return nil
		}
		before := o.next[eui]
		o.img[eui] = append(o.img[eui], data...)
		o.next[eui] += uint32(len(data))
		switch {
		case o.next[eui] == o.size:
			ack(ble.OTAAckDone)
		case o.next[eui]/ble.OTAAckEvery != before/ble.OTAAckEvery:
			ack(ble.OTAAckStatOK)
		}
		return nil
	}
	return o.air.Write(eui, b)
}

func otaSetup(t *testing.T, n int) (*otaAir, *recPub, []uint64) {
	a, _, euis := setup(t, n, ble.RolePrimary, 30)
	o := &otaAir{air: a, img: map[uint64][]byte{}, next: map[uint64]uint32{}, dropOnce: map[uint64]uint32{}, id: 0x10007}
	var confs []LockConf
	for _, e := range euis {
		confs = append(confs, LockConf{EUI: e, Role: ble.RolePrimary})
	}
	pub := &recPub{}
	a.m = New(Config{ID: "gw-1-1", EUI: gwEUI, MaxConns: 30, Locks: confs, GrpKey: a.grpL,
		LinkKey: func(e uint64) []byte { return simnet.Key(simnet.TagLink, e) }, Now: func() time.Time { return a.now }}, o, pub)
	a.advertise()
	a.run(20, 100*time.Millisecond)
	for _, e := range euis {
		if !a.m.Ready(e) {
			t.Fatalf("%x not ready", e)
		}
	}
	return o, pub, euis
}

func (p *recPub) ota() []OTAProgress {
	p.mu.Lock()
	defer p.mu.Unlock()
	var out []OTAProgress
	for _, v := range p.msgs[topics.UpOTA] {
		out = append(out, v.(OTAProgress))
	}
	return out
}

// platformDrive plays the platform: sends 4 KB blocks as up/ota asks.
func platformDrive(t *testing.T, o *otaAir, pub *recPub, eui uint64, image []byte, steps int) OTAProgress {
	const block = 4096
	o.size = uint32(len(image))
	send := func(off uint32) {
		end := off + block
		if end > o.size {
			end = o.size
		}
		o.m.HandleOTA(OTABlock{LockEUI: runtime.HexEUI(eui), OTAID: o.id, Offset: off, Size: o.size, Data: image[off:end]})
	}
	send(0)
	seen := 0
	for i := 0; i < steps; i++ {
		o.run(1, 100*time.Millisecond)
		ps := pub.ota()
		for ; seen < len(ps); seen++ {
			p := ps[seen]
			switch p.State {
			case "need":
				send(p.NextOffset)
			default:
				return p
			}
		}
	}
	t.Fatalf("OTA did not finish, lock at %d of %d", o.next[eui], o.size)
	return OTAProgress{}
}

func testImage(n int) []byte {
	b := make([]byte, n)
	for i := range b {
		b[i] = byte(i*7 + i>>8)
	}
	return b
}

func TestOTARelayWholeImage(t *testing.T) {
	o, pub, euis := otaSetup(t, 1)
	img := testImage(10*1024 + 123)
	p := platformDrive(t, o, pub, euis[0], img, 400)
	if p.State != "done" || p.NextOffset != uint32(len(img)) {
		t.Fatalf("last progress %+v", p)
	}
	if !bytes.Equal(o.img[euis[0]], img) {
		t.Fatal("image differs")
	}
	// No more than the window was ever outstanding: every chunk sent once.
	if want := (len(img) + ble.OTAChunk - 1) / ble.OTAChunk; o.chunks > want+3 {
		t.Fatalf("%d chunks for %d", o.chunks, want)
	}
}

func TestOTARelayRecoversLostChunk(t *testing.T) {
	o, pub, euis := otaSetup(t, 1)
	img := testImage(6000)
	o.dropOnce[euis[0]] = 960 // a chunk in the middle of the first KB-window
	p := platformDrive(t, o, pub, euis[0], img, 600)
	if p.State != "done" || !bytes.Equal(o.img[euis[0]], img) {
		t.Fatalf("%+v, %d bytes", p, len(o.img[euis[0]]))
	}
}

func TestOTARelayLinkDownAndLimits(t *testing.T) {
	o, pub, euis := otaSetup(t, 3)
	img := testImage(8192)
	o.size = uint32(len(img))
	for _, e := range euis {
		o.m.HandleOTA(OTABlock{LockEUI: runtime.HexEUI(e), OTAID: o.id, Offset: 0, Size: o.size, Data: img[:4096]})
	}
	ps := pub.ota()
	if len(ps) != 1 || ps[0].State != "busy" || uint64(ps[0].LockEUI) != euis[2] {
		t.Fatalf("third lock should be refused: %+v", ps)
	}
	o.run(2, 100*time.Millisecond)
	o.drop(euis[0])
	o.run(1, 100*time.Millisecond)
	var down *OTAProgress
	for _, p := range pub.ota() {
		if p.State == "link_down" && uint64(p.LockEUI) == euis[0] {
			p := p
			down = &p
		}
	}
	if down == nil || down.NextOffset > o.next[euis[0]] {
		t.Fatalf("link_down progress %+v (lock at %d)", down, o.next[euis[0]])
	}
	// Stale session id: the lock answers STALE, the gateway reports it.
	o.id = 0x10008 // the lock moved on to another session
	o.m.HandleOTA(OTABlock{LockEUI: runtime.HexEUI(euis[1]), OTAID: 0x10007, Offset: o.next[euis[1]], Size: o.size, Data: img[o.next[euis[1]]:8192]})
	o.run(2, 100*time.Millisecond)
	stale := false
	for _, p := range pub.ota() {
		stale = stale || (p.State == "stale" && uint64(p.LockEUI) == euis[1])
	}
	if !stale {
		t.Fatalf("no stale report: %+v", pub.ota())
	}
	o.m.HandleOTA(OTABlock{LockEUI: runtime.HexEUI(0x5A00000000999999), OTAID: 1, Size: 10, Data: []byte{1}})
	if ps := pub.ota(); ps[len(ps)-1].State != "not_bound" {
		t.Fatalf("%+v", ps[len(ps)-1])
	}
}
