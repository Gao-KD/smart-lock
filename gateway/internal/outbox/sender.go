package outbox

import (
	"sync/atomic"
	"time"
)

// Client is the backhaul (MQTT on the gateway): Publish returns only once
// the broker has the message (QoS 1 PUBACK) or with an error.
type Client interface {
	IsConnected() bool
	Publish(topic string, payload []byte) error
}

// Sender sends uplinks straight to the broker while it is reachable and
// through the outbox otherwise, keeping their order: once anything is
// queued, newer messages queue behind it until the outbox is drained.
type Sender struct {
	ob     *Outbox
	c      Client
	ch     chan Msg
	Direct atomic.Int64 // published straight away
	Queued atomic.Int64 // went through the outbox
	Lost   atomic.Int64 // outbox full or disk error
}

func NewSender(ob *Outbox, c Client) *Sender {
	return &Sender{ob: ob, c: c, ch: make(chan Msg, 8192)}
}

// Send never blocks the caller (the BLE engine).
func (s *Sender) Send(topic string, payload []byte) {
	m := Msg{Topic: topic, Payload: payload}
	select {
	case s.ch <- m:
	default:
		s.queue(m) // burst larger than the channel: straight to disk
	}
}

func (s *Sender) queue(m Msg) {
	if err := s.ob.Put(m.Topic, m.Payload); err != nil {
		s.Lost.Add(1)
		return
	}
	s.Queued.Add(1)
}

func (s *Sender) handle(m Msg) {
	if s.ob.Len() > 0 || !s.c.IsConnected() || s.c.Publish(m.Topic, m.Payload) != nil {
		s.queue(m)
		return
	}
	s.Direct.Add(1)
}

// Drain sends what the outbox holds if the broker is reachable.
func (s *Sender) Drain() (int, error) {
	if s.ob.Len() == 0 || !s.c.IsConnected() {
		return 0, nil
	}
	return s.ob.Flush(func(m Msg) error { return s.c.Publish(m.Topic, m.Payload) })
}

// Run processes Send calls and retries the outbox every interval.
func (s *Sender) Run(stop <-chan struct{}, interval time.Duration) {
	t := time.NewTicker(interval)
	defer t.Stop()
	for {
		select {
		case <-stop:
			for {
				select {
				case m := <-s.ch:
					s.queue(m) // keep what is in memory
				default:
					return
				}
			}
		case m := <-s.ch:
			s.handle(m)
		case <-t.C:
			_, _ = s.Drain()
		}
	}
}
