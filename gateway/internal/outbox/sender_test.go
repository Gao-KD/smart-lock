package outbox

import (
	"errors"
	"fmt"
	"path/filepath"
	"sync"
	"testing"
	"time"
)

type fakeBroker struct {
	mu   sync.Mutex
	up   bool
	got  []string
	fail bool // connected but PUBACK never comes
}

func (b *fakeBroker) IsConnected() bool { b.mu.Lock(); defer b.mu.Unlock(); return b.up }
func (b *fakeBroker) Publish(topic string, p []byte) error {
	b.mu.Lock()
	defer b.mu.Unlock()
	if !b.up || b.fail {
		return errors.New("timeout")
	}
	b.got = append(b.got, string(p))
	return nil
}
func (b *fakeBroker) set(up, fail bool) { b.mu.Lock(); b.up, b.fail = up, fail; b.mu.Unlock() }
func (b *fakeBroker) seen() string      { b.mu.Lock(); defer b.mu.Unlock(); return fmt.Sprint(b.got) }

func TestSenderOutageKeepsOrder(t *testing.T) {
	ob, err := Open(filepath.Join(t.TempDir(), "ob"), 0)
	if err != nil {
		t.Fatal(err)
	}
	b := &fakeBroker{up: true}
	s := NewSender(ob, b)
	stop := make(chan struct{})
	done := make(chan struct{})
	go func() { s.Run(stop, 20*time.Millisecond); close(done) }()

	wait := func(want string) {
		t.Helper()
		for i := 0; i < 200 && b.seen() != want; i++ {
			time.Sleep(5 * time.Millisecond)
		}
		if b.seen() != want {
			t.Fatalf("broker saw %s, want %s", b.seen(), want)
		}
	}
	s.Send("e", []byte("1"))
	wait("[1]")
	b.set(false, false) // backhaul down
	s.Send("e", []byte("2"))
	s.Send("e", []byte("3"))
	time.Sleep(50 * time.Millisecond)
	b.set(true, true) // reconnected but publishes time out
	s.Send("e", []byte("4"))
	time.Sleep(50 * time.Millisecond)
	if ob.Len() != 3 {
		t.Fatalf("outbox %d, want 3", ob.Len())
	}
	b.set(true, false) // healthy: drained in order, new ones behind
	s.Send("e", []byte("5"))
	wait("[1 2 3 4 5]")
	close(stop)
	<-done
	if s.Direct.Load() < 1 || s.Queued.Load() < 3 || s.Lost.Load() != 0 {
		t.Fatalf("direct %d queued %d lost %d", s.Direct.Load(), s.Queued.Load(), s.Lost.Load())
	}
}
