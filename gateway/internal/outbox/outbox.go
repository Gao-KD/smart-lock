// Package outbox keeps a gateway's uplinks on disk while the backhaul
// (MQTT to the platform) is down, and sends them in order once it is back.
//
// A lock deletes an access record or alarm as soon as the gateway ACKs it
// over BLE, so from that moment the gateway is the only holder: without an
// outbox a network outage loses records. One JSON line per message, synced
// to disk before the call returns; the file is rewritten only when a flush
// stops halfway.
package outbox

import (
	"bufio"
	"encoding/json"
	"errors"
	"os"
	"sync"
	"time"
)

// Msg is one queued uplink.
type Msg struct {
	Topic   string `json:"t"`
	Payload []byte `json:"p"`
	AtMs    int64  `json:"at"`
}

// Outbox is safe for concurrent use.
type Outbox struct {
	mu       sync.Mutex
	path     string
	maxBytes int64
	f        *os.File
	size     int64
	n        int
	Dropped  int // messages refused because the outbox was full
}

// ErrFull: the disk budget is used up (the message is counted in Dropped).
var ErrFull = errors.New("outbox: full")

// Open opens (or creates) the outbox file. maxBytes <= 0 means 64 MiB.
func Open(path string, maxBytes int64) (*Outbox, error) {
	if maxBytes <= 0 {
		maxBytes = 64 << 20
	}
	o := &Outbox{path: path, maxBytes: maxBytes}
	msgs, err := o.load()
	if err != nil {
		return nil, err
	}
	o.n = len(msgs)
	f, err := os.OpenFile(path, os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0o600)
	if err != nil {
		return nil, err
	}
	st, err := f.Stat()
	if err != nil {
		f.Close()
		return nil, err
	}
	o.f, o.size = f, st.Size()
	return o, nil
}

// load reads every complete line; a torn last line (power cut mid-write) is
// ignored.
func (o *Outbox) load() ([]Msg, error) {
	f, err := os.Open(o.path)
	if errors.Is(err, os.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	defer f.Close()
	var out []Msg
	sc := bufio.NewScanner(f)
	sc.Buffer(make([]byte, 64<<10), 1<<20)
	for sc.Scan() {
		var m Msg
		if json.Unmarshal(sc.Bytes(), &m) == nil && m.Topic != "" {
			out = append(out, m)
		}
	}
	return out, sc.Err()
}

// Put appends a message durably.
func (o *Outbox) Put(topic string, payload []byte) error {
	b, err := json.Marshal(Msg{Topic: topic, Payload: payload, AtMs: time.Now().UnixMilli()})
	if err != nil {
		return err
	}
	b = append(b, '\n')
	o.mu.Lock()
	defer o.mu.Unlock()
	if o.size+int64(len(b)) > o.maxBytes {
		o.Dropped++
		return ErrFull
	}
	if _, err := o.f.Write(b); err != nil {
		return err
	}
	if err := o.f.Sync(); err != nil {
		return err
	}
	o.size += int64(len(b))
	o.n++
	return nil
}

// Len is the number of queued messages.
func (o *Outbox) Len() int {
	o.mu.Lock()
	defer o.mu.Unlock()
	return o.n
}

// Flush sends the queued messages in order. It stops at the first error and
// keeps that message and everything after it. Returns how many were sent.
// Put may be called concurrently; those messages are sent by a later Flush.
func (o *Outbox) Flush(send func(Msg) error) (int, error) {
	o.mu.Lock()
	defer o.mu.Unlock()
	if o.n == 0 {
		return 0, nil
	}
	msgs, err := o.load()
	if err != nil {
		return 0, err
	}
	sent := 0
	var sendErr error
	for _, m := range msgs {
		if sendErr = send(m); sendErr != nil {
			break
		}
		sent++
	}
	if err := o.rewrite(msgs[sent:]); err != nil {
		return sent, err
	}
	return sent, sendErr
}

// rewrite replaces the file with rest (atomic rename).
func (o *Outbox) rewrite(rest []Msg) error {
	tmp := o.path + ".tmp"
	f, err := os.OpenFile(tmp, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o600)
	if err != nil {
		return err
	}
	w := bufio.NewWriter(f)
	var size int64
	for _, m := range rest {
		b, _ := json.Marshal(m)
		b = append(b, '\n')
		size += int64(len(b))
		if _, err := w.Write(b); err != nil {
			f.Close()
			return err
		}
	}
	if err := w.Flush(); err != nil {
		f.Close()
		return err
	}
	if err := f.Sync(); err != nil {
		f.Close()
		return err
	}
	f.Close()
	if err := os.Rename(tmp, o.path); err != nil {
		return err
	}
	o.f.Close()
	nf, err := os.OpenFile(o.path, os.O_WRONLY|os.O_APPEND, 0o600)
	if err != nil {
		return err
	}
	o.f, o.size, o.n = nf, size, len(rest)
	return nil
}

// Close closes the file; queued messages stay on disk.
func (o *Outbox) Close() error {
	o.mu.Lock()
	defer o.mu.Unlock()
	return o.f.Close()
}
