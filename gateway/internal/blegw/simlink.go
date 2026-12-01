package blegw

import (
	"encoding/binary"
	"net"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/simnet"
)

// SimLink is the gateway's BLE controller in the simulator: UDP to blesim
// (wire format: common/slpgo/simnet/blesim.go).
type SimLink struct {
	conn   *net.UDPConn
	gwEUI  uint64
	events chan Event
}

// DialSim connects to this gateway's blesim port and starts the hello loop.
func DialSim(addr string, gwEUI uint64) (*SimLink, error) {
	ra, err := net.ResolveUDPAddr("udp", addr)
	if err != nil {
		return nil, err
	}
	c, err := net.DialUDP("udp", nil, ra)
	if err != nil {
		return nil, err
	}
	_ = c.SetReadBuffer(1 << 20)
	l := &SimLink{conn: c, gwEUI: gwEUI, events: make(chan Event, 8192)}
	go l.read()
	go l.hello()
	return l, nil
}

func (l *SimLink) hello() {
	for {
		_, _ = l.conn.Write(simnet.BleMsg(simnet.BleHello, l.gwEUI, nil))
		time.Sleep(time.Second)
	}
}

func (l *SimLink) read() {
	buf := make([]byte, 2048)
	for {
		n, err := l.conn.Read(buf)
		if err != nil {
			time.Sleep(200 * time.Millisecond) // blesim not up yet
			continue
		}
		if n < 9 {
			continue
		}
		m := buf[:n]
		eui := binary.LittleEndian.Uint64(m[1:])
		ev := Event{EUI: eui}
		switch m[0] {
		case simnet.BleAdv:
			if n < 10 {
				continue
			}
			ev.Kind, ev.RSSI, ev.Data = EvAdv, int8(m[9]), append([]byte(nil), m[10:]...)
		case simnet.BleConnected:
			ev.Kind = EvConnected
			if n >= 10 {
				ev.RSSI = int8(m[9])
			}
		case simnet.BleConnectFailed:
			ev.Kind = EvConnectFailed
		case simnet.BleDisconnected:
			ev.Kind = EvDisconnected
			if n >= 10 {
				ev.Reason = m[9]
			}
		case simnet.BleNotify:
			ev.Kind, ev.Data = EvData, append([]byte(nil), m[9:]...)
		default:
			continue
		}
		l.events <- ev
	}
}

func (l *SimLink) send(typ byte, eui uint64, body []byte) error {
	_, err := l.conn.Write(simnet.BleMsg(typ, eui, body))
	return err
}

func (l *SimLink) Connect(eui uint64) error             { return l.send(simnet.BleConnect, eui, nil) }
func (l *SimLink) Disconnect(eui uint64) error          { return l.send(simnet.BleDisconnect, eui, nil) }
func (l *SimLink) Write(eui uint64, frame []byte) error { return l.send(simnet.BleWrite, eui, frame) }
func (l *SimLink) Events() <-chan Event                 { return l.events }
