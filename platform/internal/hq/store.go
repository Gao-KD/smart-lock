// Package hq is the head office console: one page over all schools. Every
// school keeps running its own platform; this program only holds a copy of
// the device state each of them sends (see internal/hqwire). It has no key of
// any lock and no way to reach one. When it is down no school notices.
package hq

import (
	"cmp"
	"crypto/rand"
	"crypto/sha256"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"slices"
	"strings"
	"sync"
	"time"
	"unicode/utf8"

	bolt "go.etcd.io/bbolt"

	"github.com/Gao-KD/smart-lock/platform/internal/hqwire"
)

var (
	bSchools = []byte("schools") // id -> school
	bCodes   = []byte("codes")   // sha256(access code) -> id
	bStates  = []byte("states")  // id -> hqwire.State
	bAlarms  = []byte("alarms")  // seq -> Alarm
	bUsers   = []byte("users")   // sha256(key) -> User
	bAudit   = []byte("audit")   // seq -> Audit
	bImages  = []byte("images")  // id -> image
	bImgBin  = []byte("image_bin")

	errUnknown  = errors.New("no such school")
	errName     = errors.New("name of 1 to 40 characters required")
	errTaken    = errors.New("this name exists")
	errTenant   = errors.New("this access code belongs to another platform")
	errPosition = errors.New("alarms do not follow the last position")
)

type school struct {
	ID        string    `json:"id"`
	Name      string    `json:"name"`
	CreatedAt time.Time `json:"created_at"`
	CodeAt    time.Time `json:"code_at"`
	Tenant    string    `json:"tenant,omitempty"` // of the platform that uses the code
	Version   string    `json:"version,omitempty"`
	LastAt    time.Time `json:"last_at,omitzero"`  // last report, by our clock
	StateAt   time.Time `json:"state_at,omitzero"` // last change of the state

	Code   []byte `json:"code"` // digest
	Digest string `json:"digest,omitempty"`
	Cursor uint64 `json:"cursor,omitempty"`

	Offers []string `json:"offers,omitempty"` // firmware for this school
	Has    []string `json:"has,omitempty"`    // what it fetched
	Access *access  `json:"access,omitempty"` // the latest request
}

type Alarm struct {
	Seq    uint64    `json:"seq"`
	School string    `json:"school"`
	GotAt  time.Time `json:"got_at"`
	hqwire.Alarm
}

type entry struct {
	school
	sum summary
}

type store struct {
	db  *bolt.DB
	now func() time.Time

	mu     sync.Mutex
	all    map[string]*entry
	images map[string]image
}

func openStore(path string) (*store, error) {
	db, err := bolt.Open(path, 0o600, &bolt.Options{Timeout: 2 * time.Second})
	if err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	s := &store{db: db, now: time.Now, all: map[string]*entry{}, images: map[string]image{}}
	err = db.Update(func(tx *bolt.Tx) error {
		for _, b := range [][]byte{bSchools, bCodes, bStates, bAlarms, bUsers, bAudit, bImages, bImgBin} {
			if _, err := tx.CreateBucketIfNotExists(b); err != nil {
				return err
			}
		}
		if err := tx.Bucket(bImages).ForEach(func(k, v []byte) error {
			var m image
			err := json.Unmarshal(v, &m)
			s.images[string(k)] = m
			return err
		}); err != nil {
			return err
		}
		return tx.Bucket(bSchools).ForEach(func(k, v []byte) error {
			e := &entry{}
			if err := json.Unmarshal(v, &e.school); err != nil {
				return err
			}
			if b := tx.Bucket(bStates).Get(k); b != nil {
				var st hqwire.State
				if err := json.Unmarshal(b, &st); err != nil {
					return err
				}
				e.sum = summarise(&st)
			}
			s.all[e.ID] = e
			return nil
		})
	})
	if err != nil {
		db.Close()
		return nil, err
	}
	return s, nil
}

func putJSON(b *bolt.Bucket, key []byte, v any) error {
	data, err := json.Marshal(v)
	if err != nil {
		return err
	}
	return b.Put(key, data)
}

func (s *store) list() []entry {
	s.mu.Lock()
	defer s.mu.Unlock()
	out := make([]entry, 0, len(s.all))
	for _, e := range s.all {
		out = append(out, *e)
	}
	slices.SortFunc(out, func(a, b entry) int { return cmp.Or(a.CreatedAt.Compare(b.CreatedAt), strings.Compare(a.ID, b.ID)) })
	return out
}

func (s *store) get(id string) (entry, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if e := s.all[id]; e != nil {
		return *e, true
	}
	return entry{}, false
}

func (s *store) checkName(id, name string) error {
	if name == "" || name != strings.TrimSpace(name) || !utf8.ValidString(name) || utf8.RuneCountInString(name) > 40 {
		return errName
	}
	for _, e := range s.all {
		if e.ID != id && e.Name == name {
			return errTaken
		}
	}
	return nil
}

func digest(code string) []byte {
	h := sha256.Sum256([]byte(code))
	return h[:]
}

// add creates a school. The code is returned once and only kept as a digest.
func (s *store) add(name string) (school, string, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if err := s.checkName("", name); err != nil {
		return school{}, "", err
	}
	now := s.now().UTC()
	e := &entry{school: school{ID: strings.ToLower(rand.Text()[:12]), Name: name, CreatedAt: now}}
	code, err := s.recode(e)
	return e.school, code, err
}

// newCode replaces the access code; the old one stops working at once. The
// platform that uses the new one may be another one (a new server).
func (s *store) newCode(id string) (string, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	e := s.all[id]
	if e == nil {
		return "", errUnknown
	}
	c := *e
	c.Tenant = ""
	c.Access = c.Access.cancel()
	return s.recode(&c)
}

func (s *store) recode(e *entry) (string, error) {
	code := rand.Text() + rand.Text()
	old := e.Code
	e.Code, e.CodeAt = digest(code), s.now().UTC()
	err := s.db.Update(func(tx *bolt.Tx) error {
		if old != nil {
			if err := tx.Bucket(bCodes).Delete(old); err != nil {
				return err
			}
		}
		if err := tx.Bucket(bCodes).Put(e.Code, []byte(e.ID)); err != nil {
			return err
		}
		return putJSON(tx.Bucket(bSchools), []byte(e.ID), e.school)
	})
	if err != nil {
		return "", err
	}
	s.all[e.ID] = e
	return code, nil
}

func (s *store) rename(id, name string) (school, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	e := s.all[id]
	if e == nil {
		return school{}, errUnknown
	}
	if err := s.checkName(id, name); err != nil {
		return school{}, err
	}
	c := *e
	c.Name = name
	if err := s.db.Update(func(tx *bolt.Tx) error { return putJSON(tx.Bucket(bSchools), []byte(id), c.school) }); err != nil {
		return school{}, err
	}
	s.all[id] = &c
	return c.school, nil
}

func (s *store) remove(id string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	e := s.all[id]
	if e == nil {
		return errUnknown
	}
	err := s.db.Update(func(tx *bolt.Tx) error {
		if err := deleteAlarms(tx, func(a *Alarm) (bool, bool) { return a.School == id, true }); err != nil {
			return err
		}
		return errors.Join(tx.Bucket(bCodes).Delete(e.Code), tx.Bucket(bStates).Delete([]byte(id)), tx.Bucket(bSchools).Delete([]byte(id)))
	})
	if err == nil {
		delete(s.all, id)
	}
	return err
}

// deleteAlarms walks from the oldest; f says whether to delete and to go on.
func deleteAlarms(tx *bolt.Tx, f func(*Alarm) (del, more bool)) error {
	b := tx.Bucket(bAlarms)
	var keys [][]byte
	c := b.Cursor()
	for k, v := c.First(); k != nil; k, v = c.Next() {
		var a Alarm
		if err := json.Unmarshal(v, &a); err != nil {
			return err
		}
		del, more := f(&a)
		if del {
			keys = append(keys, slices.Clone(k))
		}
		if !more {
			break
		}
	}
	for _, k := range keys {
		if err := b.Delete(k); err != nil {
			return err
		}
	}
	return nil
}

func (s *store) prune(keep time.Duration) error {
	limit := s.now().Add(-keep)
	return s.db.Update(func(tx *bolt.Tx) error {
		return deleteAlarms(tx, func(a *Alarm) (bool, bool) { old := a.GotAt.Before(limit); return old, old })
	})
}

func (s *store) byCode(code string) (string, bool) {
	var id string
	_ = s.db.View(func(tx *bolt.Tx) error {
		id = string(tx.Bucket(bCodes).Get(digest(code)))
		return nil
	})
	return id, id != ""
}

// report takes in one report of a school, all of it or nothing.
func (s *store) report(id string, r *hqwire.Report) (hqwire.Reply, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	old := s.all[id]
	if old == nil {
		return hqwire.Reply{}, errUnknown
	}
	if old.Tenant != "" && old.Tenant != r.Tenant {
		return hqwire.Reply{}, errTenant
	}
	now := s.now().UTC()
	e := *old
	e.Tenant, e.Version, e.LastAt = r.Tenant, r.Version, now
	if r.State != nil {
		e.Digest, e.StateAt, e.sum = r.State.Digest(), now, summarise(r.State)
	}
	e.Has = r.Images
	decided := e.Access.follow(r.Access, now)
	if decided != nil {
		e.Access = decided
	}
	var alarms []hqwire.Alarm
	switch {
	case r.Restart:
		e.Cursor = 0
	case r.Known && r.After == e.Cursor: // else a repeated or outdated one: answer with the position
		if r.Next < r.After {
			return hqwire.Reply{}, errPosition
		}
		alarms, e.Cursor = r.Alarms, r.Next
	}
	err := s.db.Update(func(tx *bolt.Tx) error {
		if r.State != nil {
			if err := putJSON(tx.Bucket(bStates), []byte(id), r.State); err != nil {
				return err
			}
		}
		if decided != nil {
			if err := addAudit(tx, Audit{At: now, Actor: decided.By, School: e.Name, Action: "access." + decided.State, Detail: decided.text()}); err != nil {
				return err
			}
		}
		b := tx.Bucket(bAlarms)
		for _, a := range alarms {
			seq, err := b.NextSequence()
			if err != nil {
				return err
			}
			if err := putJSON(b, binary.BigEndian.AppendUint64(nil, seq), Alarm{Seq: seq, School: id, GotAt: now, Alarm: a}); err != nil {
				return err
			}
		}
		return putJSON(tx.Bucket(bSchools), []byte(id), e.school)
	})
	if err != nil {
		return hqwire.Reply{}, err
	}
	s.all[id] = &e
	offers := s.offers(&e)
	out := hqwire.Reply{Cursor: e.Cursor, WantState: e.Digest != r.Digest, Images: &offers}
	if e.Access != nil {
		q := e.Access.AccessRequest
		q.Canceled = e.Access.State == hqwire.Canceled
		out.Access = &q
	}
	return out, nil
}

func (s *store) state(id string) (json.RawMessage, error) {
	var out json.RawMessage
	err := s.db.View(func(tx *bolt.Tx) error {
		out = slices.Clone(tx.Bucket(bStates).Get([]byte(id)))
		return nil
	})
	return out, err
}

type alarmPage struct {
	Alarms []Alarm `json:"alarms"`
	Next   uint64  `json:"next"` // pass as before
	More   bool    `json:"more"`
}

// alarms lists the newest first.
func (s *store) alarms(id string, before uint64, limit int) (alarmPage, error) {
	p := alarmPage{Alarms: []Alarm{}}
	err := s.db.View(func(tx *bolt.Tx) error {
		c := tx.Bucket(bAlarms).Cursor()
		k, v := c.Last()
		if before > 0 {
			if k, _ = c.Seek(binary.BigEndian.AppendUint64(nil, before)); k == nil {
				k, v = c.Last()
			} else {
				k, v = c.Prev()
			}
		}
		for n := 0; k != nil; k, v = c.Prev() {
			if len(p.Alarms) == limit || n == 20000 {
				p.More = true
				break
			}
			n++
			var a Alarm
			if err := json.Unmarshal(v, &a); err != nil {
				return err
			}
			p.Next = a.Seq
			if id == "" || a.School == id {
				p.Alarms = append(p.Alarms, a)
			}
		}
		return nil
	})
	return p, err
}
