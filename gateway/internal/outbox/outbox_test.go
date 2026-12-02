package outbox

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"testing"
)

func TestOrderPersistAndPartialFlush(t *testing.T) {
	p := filepath.Join(t.TempDir(), "outbox.jsonl")
	o, err := Open(p, 0)
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 5; i++ {
		if err := o.Put("t/event", []byte(fmt.Sprintf("m%d", i))); err != nil {
			t.Fatal(err)
		}
	}
	o.Close()

	// power cut: reopen, and a torn line at the end is ignored
	f, _ := os.OpenFile(p, os.O_APPEND|os.O_WRONLY, 0)
	f.WriteString(`{"t":"t/event","p":"bTU`)
	f.Close()
	o, err = Open(p, 0)
	if err != nil {
		t.Fatal(err)
	}
	if o.Len() != 5 {
		t.Fatalf("len %d after reopen", o.Len())
	}

	// backhaul fails after two messages: they go, the rest stay, in order
	var got []string
	n, err := o.Flush(func(m Msg) error {
		if len(got) == 2 {
			return errors.New("broker gone")
		}
		got = append(got, string(m.Payload))
		return nil
	})
	if n != 2 || err == nil || o.Len() != 3 {
		t.Fatalf("partial flush: sent %d err %v left %d", n, err, o.Len())
	}
	o.Put("t/event", []byte("m5"))
	if _, err := o.Flush(func(m Msg) error { got = append(got, string(m.Payload)); return nil }); err != nil {
		t.Fatal(err)
	}
	if fmt.Sprint(got) != "[m0 m1 m2 m3 m4 m5]" || o.Len() != 0 {
		t.Fatalf("order %v, left %d", got, o.Len())
	}
	o.Close()
	o, _ = Open(p, 0)
	if o.Len() != 0 {
		t.Fatalf("flushed messages came back: %d", o.Len())
	}
}

func TestFull(t *testing.T) {
	o, err := Open(filepath.Join(t.TempDir(), "o"), 200)
	if err != nil {
		t.Fatal(err)
	}
	var full int
	for i := 0; i < 10; i++ {
		if errors.Is(o.Put("t", make([]byte, 40)), ErrFull) {
			full++
		}
	}
	if full == 0 || o.Dropped != full || o.Len()+full != 10 {
		t.Fatalf("full %d dropped %d len %d", full, o.Dropped, o.Len())
	}
}
