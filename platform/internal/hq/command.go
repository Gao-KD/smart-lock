package hq

import (
	"context"
	"crypto/rand"
	"errors"
	"slices"
	"sync"
	"time"

	"github.com/Gao-KD/smart-lock/platform/internal/hqwire"
)

// Commands to a school, in memory only: they are worth something for
// seconds. Each is handed out at most once. The school checks it again.

type command struct {
	hqwire.Command
	School string         `json:"school"`
	By     string         `json:"by"`
	Place  string         `json:"place"` // for the record
	At     time.Time      `json:"at"`
	Sent   bool           `json:"sent"`   // the school picked it up
	Result *hqwire.Result `json:"result"` // nil: none yet
}

type board struct {
	mu   sync.Mutex
	all  map[string]*command
	wake map[string]chan struct{} // school -> closed when a command arrives
}

const commandKeep = 10 * time.Minute

var errNoAccess = errors.New("no access to this school at the moment")

func (b *board) add(c command) *command {
	b.mu.Lock()
	defer b.mu.Unlock()
	for id, o := range b.all {
		if c.At.Sub(o.At) > commandKeep {
			delete(b.all, id)
		}
	}
	c.ID = rand.Text()
	b.all[c.ID] = &c
	if w := b.wake[c.School]; w != nil {
		close(w)
		delete(b.wake, c.School)
	}
	cp := c
	return &cp
}

func (b *board) get(id string) (command, bool) {
	b.mu.Lock()
	defer b.mu.Unlock()
	if c := b.all[id]; c != nil {
		return *c, true
	}
	return command{}, false
}

// next hands out what is waiting for a school, after up to hold.
func (b *board) next(ctx context.Context, school string, hold time.Duration, now func() time.Time) []hqwire.Command {
	ctx, cancel := context.WithTimeout(ctx, hold)
	defer cancel()
	for {
		b.mu.Lock()
		out := []hqwire.Command{}
		for _, c := range b.all {
			if c.School == school && !c.Sent && c.Result == nil && now().Sub(c.At) < hqwire.Fresh {
				c.Sent = true
				out = append(out, c.Command)
			}
		}
		if len(out) > 0 || ctx.Err() != nil {
			b.mu.Unlock()
			return out
		}
		w := b.wake[school]
		if w == nil {
			w = make(chan struct{})
			b.wake[school] = w
		}
		b.mu.Unlock()
		select {
		case <-w:
		case <-ctx.Done():
			return out
		}
	}
}

// done stores a result once.
func (b *board) done(school string, r hqwire.Result) (command, bool) {
	b.mu.Lock()
	defer b.mu.Unlock()
	c := b.all[r.ID]
	if c == nil || c.School != school || !c.Sent || c.Result != nil {
		return command{}, false
	}
	r.Rooms = r.Rooms[:min(len(r.Rooms), 1000)]
	c.Result = &r
	return *c, true
}

func (e *entry) may(by string, q *hqwire.Command, now time.Time) error {
	a := e.Access.at(now)
	if a == nil || a.State != hqwire.Granted || a.By != by || !slices.Contains(a.Scope, q.Kind) {
		return errNoAccess
	}
	q.Access = a.ID
	return nil
}
