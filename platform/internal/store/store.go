// Package store is the durable state of the on-premise IoT platform: the
// credential queue (access.go), the event feed integrators read, the audit
// trail and the API keys. One bbolt file next to fleet.json; the file lock
// keeps a second process out of the same data directory.
//
// The device registry itself stays in fleet.json. Nothing here knows about
// people: a user is only the number the integrating system chose.
package store

import (
	"bytes"
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"sort"
	"sync"
	"time"

	bolt "go.etcd.io/bbolt"
)

var (
	bEvents = []byte("events")    // seq -> storedEvent
	bEvLock = []byte("ev_lock")   // lock | seq
	bSeen   = []byte("ev_seen")   // lock | dedup key -> seq
	bAudit  = []byte("audit")     // seq -> Audit
	bKeys   = []byte("api_keys")  // sha256(token) -> Key
	bJobs   = []byte("jobs")      // id -> Job
	bIdem   = []byte("idem")      // sha256(actor, Idempotency-Key) -> idem
	bOps    = []byte("ops")       // id -> Op
	bOpen   = []byte("ops_open")  // id: ops not finished yet
	bJobOps = []byte("job_ops")   // job | op
	bGrants = []byte("grants")    // lock | credential hash -> Grant
	bPhone  = []byte("phones")    // user | lock -> key in grants, KindPhone only
	bWeChat = []byte("wechat")    // user -> Binding
	bWhoIs  = []byte("wechat_of") // identity -> user
	bFW     = []byte("firmware")  // lock -> version it reported last
	bImages = []byte("images")    // id -> Image
	bImgBin = []byte("image_bin") // id -> the file
	bDocs   = []byte("docs")      // name -> small JSON documents
)

// Event is one line of the feed. Seq only grows and is never reused, so an
// integrator keeps the last Seq it handled and asks for what came after.
type Event struct {
	Seq        uint64         `json:"seq"`
	At         time.Time      `json:"at"`                     // stored by the platform
	OccurredAt time.Time      `json:"occurred_at,omitzero"`   // the lock's own clock
	Type       string         `json:"type"`                   // see docs/iot.md
	Lock       string         `json:"lock,omitempty"`         // EUI
	Building   string         `json:"building,omitempty"`     // where the lock was at that time
	Room       string         `json:"room,omitempty"`         //
	User       uint32         `json:"user_id,omitempty"`      //
	Kind       string         `json:"kind,omitempty"`         // credential kind
	Result     string         `json:"result,omitempty"`       //
	Detail     map[string]any `json:"detail,omitempty"`       //
	LockSeq    uint32         `json:"lock_log_seq,omitempty"` // the lock's record number
}

type storedEvent struct {
	Event
	Dedup []byte `json:"k,omitempty"`
}

// Audit is one state-changing request.
type Audit struct {
	Seq    uint64    `json:"seq"`
	At     time.Time `json:"at"`
	Actor  string    `json:"actor"`
	Role   string    `json:"role"`
	Method string    `json:"method"`
	Path   string    `json:"path"`
	Status int       `json:"status"`
	Note   string    `json:"note,omitempty"`
}

// Key is an API key; only the token's digest is stored.
type Key struct {
	ID        string    `json:"id"`
	Name      string    `json:"name"`
	Role      string    `json:"role"`
	CreatedAt time.Time `json:"created_at"`
	CreatedBy string    `json:"created_by"`
	ExpiresAt time.Time `json:"expires_at,omitzero"`
}

type Store struct {
	db  *bolt.DB
	now func() time.Time

	wmu  sync.Mutex
	wake chan struct{} // closed when an event is appended

	Access *Queue
}

// Open opens (or creates) the database. secret (32 bytes) protects the
// credential values kept for re-sending.
func Open(path string, secret []byte) (*Store, error) {
	db, err := bolt.Open(path, 0o600, &bolt.Options{Timeout: 2 * time.Second})
	if err != nil {
		if errors.Is(err, bolt.ErrTimeout) {
			return nil, fmt.Errorf("store: %s is in use by another platform process", path)
		}
		return nil, err
	}
	err = db.Update(func(tx *bolt.Tx) error {
		for _, b := range [][]byte{bEvents, bEvLock, bSeen, bAudit, bKeys, bJobs, bIdem, bOps, bOpen, bJobOps, bGrants, bPhone, bWeChat, bWhoIs, bFW, bImages, bImgBin, bDocs} {
			if _, err := tx.CreateBucketIfNotExists(b); err != nil {
				return err
			}
		}
		return nil
	})
	if err != nil {
		db.Close()
		return nil, err
	}
	s := &Store{db: db, now: time.Now, wake: make(chan struct{})}
	if s.Access, err = newQueue(s, secret); err != nil {
		db.Close()
		return nil, err
	}
	return s, nil
}

func (s *Store) Close() error { return s.db.Close() }

func k64(v ...uint64) []byte {
	b := make([]byte, 0, 8*len(v))
	for _, x := range v {
		b = binary.BigEndian.AppendUint64(b, x)
	}
	return b
}

func put(b *bolt.Bucket, key []byte, v any) error {
	data, err := json.Marshal(v)
	if err != nil {
		return err
	}
	return b.Put(key, data)
}

// ---- events ----

func appendEvent(tx *bolt.Tx, now time.Time, lock uint64, e Event, dedup []byte) (bool, error) {
	var dk []byte
	if len(dedup) > 0 {
		dk = append(k64(lock), dedup...)
		if tx.Bucket(bSeen).Get(dk) != nil {
			return false, nil
		}
	}
	b := tx.Bucket(bEvents)
	b.FillPercent = 0.95 // append only
	seq, err := b.NextSequence()
	if err != nil {
		return false, err
	}
	e.Seq, e.At = seq, now.UTC()
	if lock != 0 {
		e.Lock = fmt.Sprintf("%016x", lock)
		if err := tx.Bucket(bEvLock).Put(k64(lock, seq), nil); err != nil {
			return false, err
		}
	}
	if dk != nil {
		if err := tx.Bucket(bSeen).Put(dk, k64(seq)); err != nil {
			return false, err
		}
	}
	return true, put(b, k64(seq), storedEvent{e, dedup})
}

func (s *Store) wakeReaders() {
	s.wmu.Lock()
	close(s.wake)
	s.wake = make(chan struct{})
	s.wmu.Unlock()
}

// Append stores an event. With a dedup key, a record the lock sent before
// (also before a platform restart) is dropped and false returned.
func (s *Store) Append(lock uint64, e Event, dedup []byte) (bool, error) {
	var added bool
	err := s.db.Batch(func(tx *bolt.Tx) (err error) {
		added, err = appendEvent(tx, s.now(), lock, e, dedup)
		return err
	})
	if err == nil && added {
		s.wakeReaders()
	}
	return added, err
}

// EventQuery selects a page of the feed.
type EventQuery struct {
	After  uint64 // events with a larger seq, oldest first
	Before uint64 // Latest only: events with a smaller seq
	Latest bool   // newest first (for people, not for integrations)
	Lock   uint64
	Type   string
	Limit  int
}

// EventPage: Next is the cursor for the next request. Oldest is the first
// event still kept: a reader whose cursor is below Oldest-1 has a gap.
type EventPage struct {
	Events []Event `json:"events"`
	Next   uint64  `json:"next"`
	Oldest uint64  `json:"oldest"`
	More   bool    `json:"more"`
}

const maxScan = 20000 // rows looked at per filtered request

func (s *Store) Events(q EventQuery) (EventPage, error) {
	if q.Limit <= 0 || q.Limit > 1000 {
		q.Limit = 200
	}
	p := EventPage{Events: []Event{}, Next: q.After}
	if q.Latest {
		p.Next = q.Before
	}
	err := s.db.View(func(tx *bolt.Tx) error {
		all := tx.Bucket(bEvents)
		if k, _ := all.Cursor().First(); k != nil {
			p.Oldest = binary.BigEndian.Uint64(k)
		}
		var prefix []byte
		c := all.Cursor()
		if q.Lock != 0 {
			prefix, c = k64(q.Lock), tx.Bucket(bEvLock).Cursor()
		}
		at := func(seq uint64) []byte { return append(append([]byte(nil), prefix...), k64(seq)...) }
		var k []byte
		step := c.Next
		if q.Latest {
			step = c.Prev
			if q.Before == 0 {
				q.Before = ^uint64(0)
			}
			if k, _ = c.Seek(at(q.Before)); k == nil {
				k, _ = c.Last()
			} else {
				k, _ = c.Prev()
			}
		} else {
			if q.After == ^uint64(0) {
				return nil
			}
			k, _ = c.Seek(at(q.After + 1))
		}
		for n := 0; k != nil && len(k) == len(prefix)+8 && string(k[:len(prefix)]) == string(prefix); k, _ = step() {
			if len(p.Events) == q.Limit || n == maxScan {
				p.More = true
				break
			}
			n++
			seqKey := k[len(prefix):]
			p.Next = binary.BigEndian.Uint64(seqKey)
			var e storedEvent
			if err := json.Unmarshal(all.Get(seqKey), &e); err != nil {
				return err
			}
			if q.Type == "" || e.Type == q.Type {
				p.Events = append(p.Events, e.Event)
			}
		}
		return nil
	})
	return p, err
}

// WaitEvents is Events that waits until ctx ends for something to return.
func (s *Store) WaitEvents(ctx context.Context, q EventQuery) (EventPage, error) {
	for {
		s.wmu.Lock()
		wake := s.wake
		s.wmu.Unlock()
		p, err := s.Events(q)
		if err != nil || len(p.Events) > 0 || p.More {
			return p, err
		}
		q.After = p.Next
		select {
		case <-ctx.Done():
			return p, nil
		case <-wake:
		}
	}
}

// LockHistory returns the record numbers among a lock's newest n events since
// a time, and when it was last heard, so a restarted platform does not ask
// every lock to send its log again.
func (s *Store) LockHistory(lock uint64, since time.Time, n int) (seqs []uint32, last time.Time, err error) {
	p, err := s.Events(EventQuery{Lock: lock, Latest: true, Limit: n})
	for _, e := range p.Events {
		if e.LockSeq != 0 && e.At.After(since) {
			seqs = append(seqs, e.LockSeq)
			if e.At.After(last) {
				last = e.At
			}
		}
	}
	return seqs, last, err
}

// LastLink returns the gateway a lock was last reported on, and whether that
// report was a connection or its end.
func (s *Store) LastLink(lock uint64, since time.Time) (gateway string, up bool, err error) {
	p, err := s.Events(EventQuery{Lock: lock, Type: "lock_link", Latest: true, Limit: 1})
	if err != nil || len(p.Events) == 0 || p.Events[0].At.Before(since) {
		return "", false, err
	}
	gateway, _ = p.Events[0].Detail["gateway"].(string)
	return gateway, p.Events[0].Result == "online", nil
}

// ---- audit ----

func (s *Store) AddAudit(a Audit) error {
	return s.db.Batch(func(tx *bolt.Tx) error {
		b := tx.Bucket(bAudit)
		seq, err := b.NextSequence()
		if err != nil {
			return err
		}
		a.Seq, a.At = seq, s.now().UTC()
		return put(b, k64(seq), a)
	})
}

// Audits returns entries newest first, below seq `before` (0: the newest).
func (s *Store) Audits(before uint64, limit int) ([]Audit, error) {
	if limit <= 0 || limit > 1000 {
		limit = 200
	}
	out := []Audit{}
	err := s.db.View(func(tx *bolt.Tx) error {
		c := tx.Bucket(bAudit).Cursor()
		k, v := c.Last()
		if before != 0 {
			if k, _ = c.Seek(k64(before)); k == nil {
				k, v = c.Last()
			} else {
				k, v = c.Prev()
			}
		}
		for ; k != nil && len(out) < limit; k, v = c.Prev() {
			var a Audit
			if err := json.Unmarshal(v, &a); err != nil {
				return err
			}
			out = append(out, a)
		}
		return nil
	})
	return out, err
}

// ---- API keys ----

// NewKey creates a key and returns its token, which is not stored.
func (s *Store) NewKey(name, role, by string, expires time.Time) (string, Key, error) {
	token := "sl_" + rand.Text() + rand.Text()
	h := sha256.Sum256([]byte(token))
	k := Key{ID: hex.EncodeToString(h[:6]), Name: name, Role: role, CreatedAt: s.now().UTC(), CreatedBy: by, ExpiresAt: expires}
	return token, k, s.db.Update(func(tx *bolt.Tx) error {
		b := tx.Bucket(bKeys)
		err := b.ForEach(func(_, v []byte) error {
			var o Key
			if json.Unmarshal(v, &o) == nil && o.Name == name {
				return errors.New("key name already in use")
			}
			return nil
		})
		if err != nil {
			return err
		}
		return put(b, h[:], k)
	})
}

func (s *Store) KeyByToken(token string) (Key, bool) {
	var k Key
	h := sha256.Sum256([]byte(token))
	ok := false
	_ = s.db.View(func(tx *bolt.Tx) error {
		if v := tx.Bucket(bKeys).Get(h[:]); v != nil {
			ok = json.Unmarshal(v, &k) == nil && (k.ExpiresAt.IsZero() || s.now().Before(k.ExpiresAt))
		}
		return nil
	})
	return k, ok
}

func (s *Store) Keys() ([]Key, error) {
	out := []Key{}
	err := s.db.View(func(tx *bolt.Tx) error {
		return tx.Bucket(bKeys).ForEach(func(_, v []byte) error {
			var k Key
			err := json.Unmarshal(v, &k)
			out = append(out, k)
			return err
		})
	})
	sort.Slice(out, func(i, j int) bool { return out[i].CreatedAt.Before(out[j].CreatedAt) })
	return out, err
}

func (s *Store) DeleteKey(id string) (bool, error) {
	found := false
	err := s.db.Update(func(tx *bolt.Tx) error {
		c := tx.Bucket(bKeys).Cursor()
		for k, v := c.First(); k != nil; k, v = c.Next() {
			var o Key
			if json.Unmarshal(v, &o) == nil && o.ID == id {
				found = true
				return c.Delete()
			}
		}
		return nil
	})
	return found, err
}

// SetFirmware keeps the version a lock reported: it does so only now and then.
func (s *Store) SetFirmware(lock uint64, version string) error {
	return s.db.Update(func(tx *bolt.Tx) error { return tx.Bucket(bFW).Put(k64(lock), []byte(version)) })
}

func (s *Store) Firmware(f func(lock uint64, version string)) error {
	return s.db.View(func(tx *bolt.Tx) error {
		return tx.Bucket(bFW).ForEach(func(k, v []byte) error { f(binary.BigEndian.Uint64(k), string(v)); return nil })
	})
}

// Image is a lock firmware file.
type Image struct {
	ID       string    `json:"id"`
	Version  string    `json:"version"`
	Uploaded time.Time `json:"uploaded"`
	FromHQ   bool      `json:"from_hq,omitempty"`
}

func (s *Store) PutImage(m Image, data []byte) error {
	return s.db.Update(func(tx *bolt.Tx) error {
		return errors.Join(put(tx.Bucket(bImages), []byte(m.ID), m), tx.Bucket(bImgBin).Put([]byte(m.ID), data))
	})
}

func (s *Store) DeleteImage(id string) error {
	return s.db.Update(func(tx *bolt.Tx) error {
		return errors.Join(tx.Bucket(bImages).Delete([]byte(id)), tx.Bucket(bImgBin).Delete([]byte(id)))
	})
}

func (s *Store) Images(f func(m Image, data []byte)) error {
	return s.db.View(func(tx *bolt.Tx) error {
		return tx.Bucket(bImages).ForEach(func(k, v []byte) error {
			var m Image
			if err := json.Unmarshal(v, &m); err != nil {
				return err
			}
			f(m, bytes.Clone(tx.Bucket(bImgBin).Get(k)))
			return nil
		})
	})
}

// PutDoc and Doc keep one JSON document under a name.
func (s *Store) PutDoc(name string, v any) error {
	return s.db.Update(func(tx *bolt.Tx) error { return put(tx.Bucket(bDocs), []byte(name), v) })
}

// Doc leaves v alone if there is none.
func (s *Store) Doc(name string, v any) error {
	return s.db.View(func(tx *bolt.Tx) error {
		if b := tx.Bucket(bDocs).Get([]byte(name)); b != nil {
			return json.Unmarshal(b, v)
		}
		return nil
	})
}

// ---- retention ----

// Prune drops events, audit entries and finished jobs older than keep, in
// small transactions so commands keep flowing meanwhile.
func (s *Store) Prune(keep time.Duration) error {
	cut := s.now().Add(-keep)
	for {
		n := 0
		err := s.db.Update(func(tx *bolt.Tx) error {
			n = 0
			c := tx.Bucket(bEvents).Cursor()
			for k, v := c.First(); k != nil && n < 1000; k, v = c.First() {
				var e storedEvent
				if err := json.Unmarshal(v, &e); err != nil {
					return err
				}
				if e.At.After(cut) {
					break
				}
				var lock uint64
				if _, err := fmt.Sscanf(e.Lock, "%x", &lock); err == nil {
					if err := tx.Bucket(bEvLock).Delete(k64(lock, e.Seq)); err != nil {
						return err
					}
					if len(e.Dedup) > 0 {
						if err := tx.Bucket(bSeen).Delete(append(k64(lock), e.Dedup...)); err != nil {
							return err
						}
					}
				}
				if err := c.Delete(); err != nil {
					return err
				}
				n++
			}
			c = tx.Bucket(bAudit).Cursor()
			for k, v := c.First(); k != nil && n < 2000; k, v = c.First() {
				var a Audit
				if err := json.Unmarshal(v, &a); err != nil {
					return err
				}
				if a.At.After(cut) {
					break
				}
				if err := c.Delete(); err != nil {
					return err
				}
				n++
			}
			return nil
		})
		if err != nil {
			return err
		}
		if n == 0 {
			return s.Access.prune(cut)
		}
	}
}
