package store

import (
	"bytes"
	"crypto/aes"
	"crypto/cipher"
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"sort"
	"sync"
	"time"

	bolt "go.etcd.io/bbolt"
)

// The credential queue. An integrator hands over a list of changes; each one
// is stored before the request is answered and stays here until the lock
// itself has confirmed it, however long the lock is offline and however often
// the platform restarts.
//
// Order matters more than speed: a grant that arrives after the matching
// revocation would let someone who moved out back in. Therefore
//   - changes of one lock that touch the same user or the same credential
//     never overlap: the next one is sent only when the previous one was
//     answered or can no longer be executed (every command carries a short
//     expiry; gateway and lock both refuse it afterwards);
//   - a newer change cancels older ones it makes pointless.
//
// The grants table is what each lock should hold. It answers "who has a
// credential here" and refills a replaced main board.

// Action of a change.
const (
	ActGrant      = "grant"       // add or replace one credential
	ActRevoke     = "revoke"      // remove one credential
	ActRevokeUser = "revoke_user" // remove everything of a user
)

// KindPhone is the permission to open a lock with a phone. The platform
// signs a short key when the phone asks, so the lock has nothing to store.
const KindPhone = "phone"

// State of an Op.
const (
	OpPending    = "pending"    // waiting: lock offline, not bound yet, or behind another change
	OpSent       = "sent"       // on its way, no answer yet
	OpOK         = "ok"         // confirmed by the lock
	OpRejected   = "rejected"   // the lock refused it (Result says why)
	OpSuperseded = "superseded" // a newer change made it pointless
	OpExpired    = "expired"    // valid_to passed before the lock could be reached
	OpCanceled   = "canceled"   // the lock was removed or replaced
)

const (
	CommandTTL  = 90 * time.Second // expiry of one transmission
	settleSlack = 5 * time.Second  // clock difference allowed before a retry
	maxBackoff  = 10 * time.Minute
	perGateway  = 16 // in flight; the gateway board queues 32 for everything
	perLock     = 4
)

// Change is one requested credential change on a resolved lock.
type Change struct {
	Lock   uint64
	Gen    int64 // installation of the lock (InstalledAt), see Migrate
	Action string
	User   uint32
	Kind   string // card, password, fingerprint, face, or KindPhone
	Value  []byte // card UID, PIN digits or template index
	Hint   string // what lists may show of Value
	Role   string // KindPhone only: preset of session and key lifetime
	Until  time.Time
	Local  bool // nothing to send (phone-only lock): finished at once
}

// Op is a stored change.
type Op struct {
	ID       uint64    `json:"id"`
	Job      uint64    `json:"job"`
	Lock     uint64    `json:"lock"`
	Gen      int64     `json:"gen"`
	Action   string    `json:"action"`
	User     uint32    `json:"user,omitempty"`
	Kind     string    `json:"kind,omitempty"`
	Hint     string    `json:"hint,omitempty"`
	Role     string    `json:"role,omitempty"`
	Cred     []byte    `json:"cred,omitempty"`   // keyed hash of kind and value
	Sealed   []byte    `json:"sealed,omitempty"` // value, removed when finished
	Until    time.Time `json:"until,omitzero"`
	State    string    `json:"state"`
	Result   string    `json:"result,omitempty"`
	Msg      uint32    `json:"msg,omitempty"`
	SentExp  time.Time `json:"sent_exp,omitzero"`
	Tries    int       `json:"tries,omitempty"`
	Obsolete bool      `json:"obsolete,omitempty"` // do not send again
	Created  time.Time `json:"created"`
	Updated  time.Time `json:"updated"`

	next time.Time // not before (memory only)
}

func (o *Op) done() bool { return o.State != OpPending && o.State != OpSent }

// Grant is a credential a lock should hold.
type Grant struct {
	Lock      uint64    `json:"lock"`
	Gen       int64     `json:"gen"`
	User      uint32    `json:"user"`
	Kind      string    `json:"kind"`
	Hint      string    `json:"hint,omitempty"`
	Role      string    `json:"role,omitempty"`
	Sealed    []byte    `json:"sealed"`
	Until     time.Time `json:"until"`
	Confirmed bool      `json:"confirmed"`
	Op        uint64    `json:"op"`
	Updated   time.Time `json:"updated"`
}

type Job struct {
	ID      uint64    `json:"job_id"`
	Actor   string    `json:"actor"`
	Name    string    `json:"name,omitempty"`
	Created time.Time `json:"created_at"`
	Total   int       `json:"total"`
}

// JobStatus counts the job's changes by state.
type JobStatus struct {
	Job
	Counts map[string]int `json:"counts"`
	Done   bool           `json:"done"`
	OK     bool           `json:"ok"` // done, and nothing was refused or given up
}

type idem struct {
	Digest []byte `json:"digest"`
	Job    uint64 `json:"job"`
}

var ErrIdempotency = errors.New("Idempotency-Key was used with a different request")

// Send is one command to transmit now.
type Send struct {
	Op    Op
	Value []byte
}

type answer struct {
	lock   uint64
	msg    uint32
	result string
}

type Queue struct {
	s    *Store
	aead cipher.AEAD
	mac  []byte

	mu   sync.Mutex
	open map[uint64][]*Op // lock -> unfinished, oldest first

	amu     sync.Mutex
	answers []answer
	kick    chan struct{}
}

func newQueue(s *Store, secret []byte) (*Queue, error) {
	if len(secret) != 32 {
		return nil, errors.New("store: secret must be 32 bytes")
	}
	derive := func(label string) []byte {
		h := hmac.New(sha256.New, secret)
		h.Write([]byte(label))
		return h.Sum(nil)
	}
	blk, err := aes.NewCipher(derive("credential values"))
	if err != nil {
		return nil, err
	}
	q := &Queue{s: s, mac: derive("credential index"), open: map[uint64][]*Op{}, kick: make(chan struct{}, 1)}
	if q.aead, err = cipher.NewGCM(blk); err != nil {
		return nil, err
	}
	return q, s.db.View(func(tx *bolt.Tx) error {
		return tx.Bucket(bOpen).ForEach(func(k, _ []byte) error {
			o := &Op{}
			if err := json.Unmarshal(tx.Bucket(bOps).Get(k), o); err != nil {
				return err
			}
			q.open[o.Lock] = append(q.open[o.Lock], o) // keys ascend: oldest first
			return nil
		})
	})
}

func (q *Queue) seal(lock uint64, kind string, v []byte) []byte {
	n := make([]byte, q.aead.NonceSize())
	rand.Read(n)
	return q.aead.Seal(n, n, v, append(k64(lock), kind...))
}

func (q *Queue) unseal(lock uint64, kind string, b []byte) ([]byte, error) {
	n := q.aead.NonceSize()
	if len(b) < n {
		return nil, errors.New("store: credential value missing")
	}
	return q.aead.Open(nil, b[:n], b[n:], append(k64(lock), kind...))
}

func (q *Queue) credID(kind string, v []byte) []byte {
	h := hmac.New(sha256.New, q.mac)
	h.Write([]byte(kind + "|"))
	h.Write(v)
	return h.Sum(nil)[:16]
}

// Kick asks the sender to look again soon.
func (q *Queue) Kick() {
	select {
	case q.kick <- struct{}{}:
	default:
	}
}

// Wake returns the channel Kick signals.
func (q *Queue) Wake() <-chan struct{} { return q.kick }

// batch collects the changes of one transaction; memory follows only after
// the commit.
type batch struct {
	q      *Queue
	tx     *bolt.Tx
	now    time.Time
	view   map[uint64][]*Op // copies of the touched locks
	events int
	done   func(o *Op) Event
}

func (q *Queue) update(describe func(o *Op) Event, fn func(b *batch) error) error {
	b := &batch{q: q, now: q.s.now().UTC(), view: map[uint64][]*Op{}, done: describe}
	err := q.s.db.Update(func(tx *bolt.Tx) error {
		b.tx = tx
		return fn(b)
	})
	if err != nil {
		return err
	}
	for lock, ops := range b.view {
		keep := ops[:0]
		for _, o := range ops {
			if !o.done() {
				keep = append(keep, o)
			}
		}
		if len(keep) == 0 {
			delete(q.open, lock)
		} else {
			q.open[lock] = keep
		}
	}
	if b.events > 0 {
		q.s.wakeReaders()
	}
	return nil
}

func (b *batch) ops(lock uint64) []*Op {
	if v, ok := b.view[lock]; ok {
		return v
	}
	src := b.q.open[lock]
	v := make([]*Op, len(src))
	for i, o := range src {
		c := *o
		v[i] = &c
	}
	b.view[lock] = v
	return v
}

func (b *batch) save(o *Op) error {
	o.Updated = b.now
	if !o.done() {
		if err := b.tx.Bucket(bOpen).Put(k64(o.ID), nil); err != nil {
			return err
		}
		return put(b.tx.Bucket(bOps), k64(o.ID), o)
	}
	o.Sealed = nil
	if err := b.tx.Bucket(bOpen).Delete(k64(o.ID)); err != nil {
		return err
	}
	if b.done != nil {
		if _, err := appendEvent(b.tx, b.now, o.Lock, b.done(o), nil); err != nil {
			return err
		}
		b.events++
	}
	return put(b.tx.Bucket(bOps), k64(o.ID), o)
}

func (b *batch) finish(o *Op, state, result string) error {
	o.State, o.Result = state, result
	return b.save(o)
}

func grantKey(lock uint64, cred []byte) []byte { return append(k64(lock), cred...) }

// phoneKey orders phone permissions by user, for the list on the phone.
func phoneKey(user uint32, lock uint64) []byte {
	return binary.BigEndian.AppendUint64(binary.BigEndian.AppendUint32(nil, user), lock)
}

func (b *batch) dropGrant(key []byte, g *Grant) error {
	if g.Kind == KindPhone {
		if err := b.tx.Bucket(bPhone).Delete(phoneKey(g.User, g.Lock)); err != nil {
			return err
		}
	}
	return b.tx.Bucket(bGrants).Delete(key)
}

func (b *batch) eachGrant(lock uint64, fn func(key []byte, g *Grant) error) error {
	type row struct {
		k []byte
		g Grant
	}
	var rows []row // collected first: fn may change the bucket
	c := b.tx.Bucket(bGrants).Cursor()
	p := k64(lock)
	for k, v := c.Seek(p); k != nil && string(k[:8]) == string(p); k, v = c.Next() {
		var g Grant
		if err := json.Unmarshal(v, &g); err != nil {
			return err
		}
		rows = append(rows, row{append([]byte(nil), k...), g})
	}
	for i := range rows {
		if err := fn(rows[i].k, &rows[i].g); err != nil {
			return err
		}
	}
	return nil
}

func (b *batch) add(job uint64, c Change) error {
	id, err := b.tx.Bucket(bOps).NextSequence()
	if err != nil {
		return err
	}
	o := &Op{ID: id, Job: job, Lock: c.Lock, Gen: c.Gen, Action: c.Action, User: c.User, Kind: c.Kind, Hint: c.Hint, Role: c.Role,
		Until: c.Until, State: OpPending, Created: b.now}
	if c.Action != ActRevokeUser {
		o.Cred, o.Sealed = b.q.credID(c.Kind, c.Value), b.q.seal(c.Lock, c.Kind, c.Value)
	}
	if err := b.tx.Bucket(bJobOps).Put(k64(job, id), nil); err != nil {
		return err
	}
	// What is still queued and no longer wanted: do not send it (again).
	ops := b.ops(c.Lock)
	for _, x := range ops {
		if x.done() || x.Action != ActGrant ||
			!(c.Action == ActRevokeUser && x.User == c.User || c.Action != ActRevokeUser && string(x.Cred) == string(o.Cred)) {
			continue
		}
		x.Obsolete = true
		if x.State == OpPending {
			err = b.finish(x, OpSuperseded, "")
		} else {
			err = b.save(x) // may still execute: the new change waits for it
		}
		if err != nil {
			return err
		}
	}
	local := c.Local || c.Kind == KindPhone
	switch c.Action {
	case ActGrant:
		err = put(b.tx.Bucket(bGrants), grantKey(c.Lock, o.Cred), Grant{Lock: c.Lock, Gen: c.Gen, User: c.User, Kind: c.Kind, Hint: c.Hint,
			Role: c.Role, Sealed: o.Sealed, Until: c.Until, Confirmed: local, Op: id, Updated: b.now})
		if err == nil && c.Kind == KindPhone {
			err = b.tx.Bucket(bPhone).Put(phoneKey(c.User, c.Lock), grantKey(c.Lock, o.Cred))
		}
	case ActRevoke:
		err = b.dropGrant(grantKey(c.Lock, o.Cred), &Grant{Lock: c.Lock, User: c.User, Kind: c.Kind})
	case ActRevokeUser:
		err = b.eachGrant(c.Lock, func(k []byte, g *Grant) error {
			if g.User == c.User {
				return b.dropGrant(k, g)
			}
			return nil
		})
	}
	if err != nil {
		return err
	}
	if local {
		return b.finish(o, OpOK, "NOTHING_TO_SEND")
	}
	b.view[c.Lock] = append(ops, o)
	return b.save(o)
}

func (b *batch) newJob(actor, name string, total int) (Job, error) {
	id, err := b.tx.Bucket(bJobs).NextSequence()
	if err != nil {
		return Job{}, err
	}
	j := Job{ID: id, Actor: actor, Name: name, Created: b.now, Total: total}
	return j, put(b.tx.Bucket(bJobs), k64(id), j)
}

// Lookup finds the job an earlier request with this key created. A key that
// was used for different content is ErrIdempotency.
func (q *Queue) Lookup(actor, key string, digest [32]byte) (job uint64, found bool, err error) {
	err = q.s.db.View(func(tx *bolt.Tx) error {
		job, found, err = lookup(tx, actor, key, digest)
		return err
	})
	return job, found, err
}

func idemKey(actor, key string) []byte {
	h := sha256.Sum256([]byte(actor + "\x00" + key))
	return h[:]
}

func lookup(tx *bolt.Tx, actor, key string, digest [32]byte) (uint64, bool, error) {
	v := tx.Bucket(bIdem).Get(idemKey(actor, key))
	if v == nil {
		return 0, false, nil
	}
	var i idem
	if err := json.Unmarshal(v, &i); err != nil {
		return 0, false, err
	}
	if string(i.Digest) != string(digest[:]) {
		return 0, false, ErrIdempotency
	}
	return i.Job, true, nil
}

// Describe turns a finished op into its event.
type Describe func(o *Op) Event

// Submit stores a job, all or nothing. A repeated (actor, key) with the same
// digest returns the first job.
func (q *Queue) Submit(actor, name, key string, digest [32]byte, changes []Change, d Describe) (uint64, error) {
	q.mu.Lock()
	defer q.mu.Unlock()
	var id uint64
	err := q.update(d, func(b *batch) error {
		if key != "" {
			old, found, err := lookup(b.tx, actor, key, digest)
			if err != nil || found {
				id = old
				return err
			}
		}
		j, err := b.newJob(actor, name, len(changes))
		if err != nil {
			return err
		}
		id = j.ID
		if key != "" {
			if err := put(b.tx.Bucket(bIdem), idemKey(actor, key), idem{digest[:], id}); err != nil {
				return err
			}
		}
		for _, c := range changes {
			if err := b.add(id, c); err != nil {
				return err
			}
		}
		return nil
	})
	if err == nil {
		q.Kick()
	}
	return id, err
}

// Route tells the queue whether a lock can be sent to now.
type Route struct {
	Gateway string
	Gen     int64
	Gone    bool // no longer an installed lock
	Ready   bool // bound, and not known to be disconnected
}

// Next marks everything that can be sent now as sent and returns it. nextID
// supplies message ids (the lock's downlink counter); they are stored before
// transmission, so an answer finds its change even after a restart.
func (q *Queue) Next(route func(lock uint64) Route, nextID func() (uint32, error), d Describe) ([]Send, error) {
	q.amu.Lock()
	answers := q.answers
	q.answers = nil
	q.amu.Unlock()

	q.mu.Lock()
	defer q.mu.Unlock()
	now := q.s.now()
	locks := make([]uint64, 0, len(q.open))
	for l := range q.open {
		locks = append(locks, l)
	}
	sort.Slice(locks, func(i, j int) bool { return locks[i] < locks[j] })
	routes := make(map[uint64]Route, len(locks))
	busy := map[string]int{}
	work := len(answers) > 0
	for _, l := range locks {
		r := route(l)
		routes[l] = r
		for _, o := range q.open[l] {
			switch {
			case o.State == OpSent && now.Before(o.SentExp.Add(settleSlack)):
				busy[r.Gateway]++
			case o.State == OpSent, r.Gone, r.Gen != o.Gen, !o.Until.IsZero() && !now.Before(o.Until):
				work = true
			case r.Ready && !now.Before(o.next):
				work = true
			}
		}
	}
	if !work {
		return nil, nil
	}
	var out []Send
	err := q.update(d, func(b *batch) error {
		out = nil
		for _, a := range answers {
			if err := b.answer(a); err != nil {
				return err
			}
		}
		type cand struct {
			o  *Op
			gw string
		}
		var ready []cand
		for _, l := range locks {
			r := routes[l]
			inflight := 0
			users, creds := map[uint32]bool{}, map[string]bool{}
			for _, o := range b.ops(l) {
				if o.done() {
					continue
				}
				if r.Gone || r.Gen != o.Gen {
					if err := b.finish(o, OpCanceled, "LOCK_REMOVED"); err != nil {
						return err
					}
					continue
				}
				if o.State == OpSent && !now.Before(o.SentExp.Add(settleSlack)) {
					// Nobody can execute that transmission any more.
					if o.Obsolete {
						if err := b.finish(o, OpSuperseded, ""); err != nil {
							return err
						}
						continue
					}
					o.State, o.next = OpPending, now.Add(backoff(o.Tries))
					if err := b.save(o); err != nil {
						return err
					}
				}
				if o.State == OpPending && !o.Until.IsZero() && !now.Before(o.Until) {
					if err := b.finish(o, OpExpired, ""); err != nil {
						return err
					}
					continue
				}
				blocked := users[o.User] || o.Cred != nil && creds[string(o.Cred)]
				users[o.User] = true
				if o.Cred != nil {
					creds[string(o.Cred)] = true
				}
				if o.State == OpSent {
					inflight++
					continue
				}
				if blocked || !r.Ready || now.Before(o.next) || inflight >= perLock {
					continue
				}
				inflight++
				ready = append(ready, cand{o, r.Gateway})
			}
		}
		// Taking access away goes first when a gateway is saturated.
		sort.SliceStable(ready, func(i, j int) bool { return ready[i].o.Action != ActGrant && ready[j].o.Action == ActGrant })
		for _, c := range ready {
			if busy[c.gw] >= perGateway {
				continue
			}
			o := c.o
			var v []byte
			var err error
			if o.Action != ActRevokeUser {
				if v, err = q.unseal(o.Lock, o.Kind, o.Sealed); err != nil {
					if err := b.finish(o, OpRejected, "VALUE_UNREADABLE"); err != nil {
						return err
					}
					continue
				}
			}
			if o.Msg, err = nextID(); err != nil {
				return err
			}
			busy[c.gw]++
			o.State, o.SentExp, o.Tries = OpSent, now.Add(CommandTTL).UTC().Truncate(time.Second), o.Tries+1
			if err := b.save(o); err != nil {
				return err
			}
			out = append(out, Send{*o, v})
		}
		return nil
	})
	if err != nil {
		q.amu.Lock()
		q.answers = append(answers, q.answers...)
		q.amu.Unlock()
		return nil, err
	}
	return out, nil
}

func backoff(tries int) time.Duration {
	d := 5 * time.Second
	for i := 1; i < tries && d < maxBackoff; i++ {
		d *= 2
	}
	return min(d, maxBackoff)
}

// Answer records the lock's own answer to message msg (applied by Next).
func (q *Queue) Answer(lock uint64, msg uint32, result string) {
	q.amu.Lock()
	q.answers = append(q.answers, answer{lock, msg, result})
	q.amu.Unlock()
	q.Kick()
}

func (b *batch) answer(a answer) error {
	for _, o := range b.ops(a.lock) {
		if o.Msg != a.msg || o.done() { // a late answer to a message given up counts too
			continue
		}
		switch a.result {
		case "OK", "DUPLICATE": // DUPLICATE: executed before, that answer got lost
			if o.Action == ActGrant {
				k := grantKey(o.Lock, o.Cred)
				var g Grant
				if v := b.tx.Bucket(bGrants).Get(k); v != nil && json.Unmarshal(v, &g) == nil && g.Op == o.ID {
					g.Confirmed, g.Updated = true, b.now
					if err := put(b.tx.Bucket(bGrants), k, g); err != nil {
						return err
					}
				}
			}
			return b.finish(o, OpOK, a.result)
		case "EXPIRED", "BUSY":
			if o.State != OpSent {
				return nil
			}
			if o.Obsolete {
				return b.finish(o, OpSuperseded, "")
			}
			o.State, o.next = OpPending, b.now.Add(backoff(o.Tries))
			return b.save(o)
		default:
			return b.finish(o, OpRejected, a.result)
		}
	}
	return nil
}

// Seen: the lock was just heard, so waiting for a retry makes no sense.
func (q *Queue) Seen(lock uint64) {
	q.mu.Lock()
	ops := q.open[lock]
	for _, o := range ops {
		if o.State == OpPending && o.Tries < 6 { // a lock that answers but never confirms keeps its back-off
			o.next = time.Time{}
		}
	}
	q.mu.Unlock()
	if len(ops) > 0 {
		q.Kick()
	}
}

// Drop forgets a lock that was removed: queued changes are cancelled.
func (q *Queue) Drop(lock uint64, d Describe) error { return q.move(lock, 0, 0, "", nil, d) }

// Migrate moves a lock's credentials to the board that replaces it. The old
// board's queue is cancelled; every grant still valid (and accepted by keep)
// is queued for the new board under a new job.
func (q *Queue) Migrate(from, to uint64, gen int64, actor string, keep func(kind string) bool, d Describe) error {
	return q.move(from, to, gen, actor, keep, d)
}

func (q *Queue) move(from, to uint64, gen int64, actor string, keep func(string) bool, d Describe) error {
	q.mu.Lock()
	defer q.mu.Unlock()
	defer q.Kick()
	return q.update(d, func(b *batch) error {
		for _, o := range b.ops(from) {
			if !o.done() {
				if err := b.finish(o, OpCanceled, "LOCK_REMOVED"); err != nil {
					return err
				}
			}
		}
		var again []Change
		err := b.eachGrant(from, func(k []byte, g *Grant) error {
			if err := b.dropGrant(k, g); err != nil {
				return err
			}
			if to == 0 || !g.Until.After(b.now) || !keep(g.Kind) {
				return nil
			}
			v, err := q.unseal(from, g.Kind, g.Sealed)
			if err != nil {
				return fmt.Errorf("credential of user %d: %w", g.User, err)
			}
			again = append(again, Change{Lock: to, Gen: gen, Action: ActGrant, User: g.User, Kind: g.Kind, Value: v, Hint: g.Hint, Role: g.Role, Until: g.Until})
			return nil
		})
		if err != nil || len(again) == 0 {
			return err
		}
		j, err := b.newJob(actor, "board-replacement", len(again))
		if err != nil {
			return err
		}
		for _, c := range again {
			if err := b.add(j.ID, c); err != nil {
				return err
			}
		}
		return nil
	})
}

// RevokeKinds queues the removal of every credential of the given kinds.
func (q *Queue) RevokeKinds(lock uint64, gen int64, actor, name string, kinds map[string]bool, d Describe) (Job, error) {
	q.mu.Lock()
	defer q.mu.Unlock()
	var j Job
	err := q.update(d, func(b *batch) error {
		var cs []Change
		err := b.eachGrant(lock, func(_ []byte, g *Grant) error {
			if !kinds[g.Kind] {
				return nil
			}
			v, err := q.unseal(lock, g.Kind, g.Sealed)
			cs = append(cs, Change{Lock: lock, Gen: gen, Action: ActRevoke, User: g.User, Kind: g.Kind, Value: v, Hint: g.Hint})
			return err
		})
		if err != nil {
			return err
		}
		if j, err = b.newJob(actor, name, len(cs)); err != nil {
			return err
		}
		for _, c := range cs {
			if err := b.add(j.ID, c); err != nil {
				return err
			}
		}
		return nil
	})
	q.Kick()
	return j, err
}

// Grants a lock should hold, by user.
func (q *Queue) Grants(lock uint64) ([]Grant, error) {
	out := []Grant{}
	err := q.s.db.View(func(tx *bolt.Tx) error {
		return (&batch{tx: tx}).eachGrant(lock, func(_ []byte, g *Grant) error {
			out = append(out, *g)
			return nil
		})
	})
	sort.SliceStable(out, func(i, j int) bool { return out[i].User < out[j].User })
	return out, err
}

// Phones lists the locks a user may open with a phone at this moment. lock
// limits the answer to one lock (0: all).
func (q *Queue) Phones(user uint32, lock uint64) ([]Grant, error) {
	out := []Grant{}
	now := q.s.now()
	err := q.s.db.View(func(tx *bolt.Tx) error {
		p := phoneKey(user, lock)
		if lock == 0 {
			p = p[:4]
		}
		c := tx.Bucket(bPhone).Cursor()
		for k, v := c.Seek(p); bytes.HasPrefix(k, p); k, v = c.Next() {
			var g Grant
			if err := json.Unmarshal(tx.Bucket(bGrants).Get(v), &g); err != nil {
				return err
			}
			if g.Until.After(now) {
				out = append(out, g)
			}
		}
		return nil
	})
	return out, err
}

// GrantLocks lists the locks that have entries in the grants table.
func (q *Queue) GrantLocks() (map[uint64]int64, error) {
	out := map[uint64]int64{}
	err := q.s.db.View(func(tx *bolt.Tx) error {
		c := tx.Bucket(bGrants).Cursor()
		for k, v := c.First(); k != nil; {
			var g Grant
			if err := json.Unmarshal(v, &g); err != nil {
				return err
			}
			out[g.Lock] = g.Gen
			if g.Lock == ^uint64(0) {
				break
			}
			k, v = c.Seek(k64(g.Lock + 1))
		}
		return nil
	})
	return out, err
}

// Backlog is the number of unfinished changes per lock.
func (q *Queue) Backlog() map[uint64]int {
	q.mu.Lock()
	defer q.mu.Unlock()
	out := make(map[uint64]int, len(q.open))
	for l, ops := range q.open {
		out[l] = len(ops)
	}
	return out
}

// Job returns the status, and calls each (if set) for every change.
func (q *Queue) Job(id uint64, each func(o *Op)) (JobStatus, bool, error) {
	st := JobStatus{Counts: map[string]int{}, Done: true, OK: true}
	found := false
	err := q.s.db.View(func(tx *bolt.Tx) error {
		v := tx.Bucket(bJobs).Get(k64(id))
		if v == nil {
			return nil
		}
		found = true
		if err := json.Unmarshal(v, &st.Job); err != nil {
			return err
		}
		c := tx.Bucket(bJobOps).Cursor()
		p := k64(id)
		for k, _ := c.Seek(p); k != nil && string(k[:8]) == string(p); k, _ = c.Next() {
			var o Op
			if err := json.Unmarshal(tx.Bucket(bOps).Get(k[8:]), &o); err != nil {
				return err
			}
			st.Counts[o.State]++
			st.Done = st.Done && o.done()
			st.OK = st.OK && (o.State == OpOK || o.State == OpSuperseded)
			if each != nil {
				each(&o)
			}
		}
		return nil
	})
	st.OK = st.OK && st.Done
	return st, found, err
}

// Jobs lists the newest jobs first.
func (q *Queue) Jobs(limit int) ([]JobStatus, error) {
	var ids []uint64
	err := q.s.db.View(func(tx *bolt.Tx) error {
		c := tx.Bucket(bJobs).Cursor()
		for k, _ := c.Last(); k != nil && len(ids) < limit; k, _ = c.Prev() {
			ids = append(ids, binary.BigEndian.Uint64(k))
		}
		return nil
	})
	out := []JobStatus{}
	for _, id := range ids {
		if j, ok, e := q.Job(id, nil); e != nil {
			err = e
		} else if ok {
			out = append(out, j)
		}
	}
	return out, err
}

// prune drops jobs created before cut whose changes are all finished.
func (q *Queue) prune(cut time.Time) error {
	var old []uint64
	err := q.s.db.View(func(tx *bolt.Tx) error {
		c := tx.Bucket(bJobs).Cursor()
		for k, v := c.First(); k != nil; k, v = c.Next() {
			var j Job
			if err := json.Unmarshal(v, &j); err != nil {
				return err
			}
			if j.Created.After(cut) {
				break
			}
			old = append(old, j.ID)
		}
		return nil
	})
	for _, id := range old {
		st, _, e := q.Job(id, nil)
		if e != nil {
			return e
		}
		if !st.Done {
			continue
		}
		e = q.s.db.Update(func(tx *bolt.Tx) error {
			c := tx.Bucket(bJobOps).Cursor()
			p := k64(id)
			for k, _ := c.Seek(p); k != nil && string(k[:8]) == string(p); k, _ = c.Seek(p) {
				if err := tx.Bucket(bOps).Delete(append([]byte(nil), k[8:]...)); err != nil {
					return err
				}
				if err := c.Delete(); err != nil {
					return err
				}
			}
			return tx.Bucket(bJobs).Delete(p)
		})
		if e != nil {
			return e
		}
		err = e
	}
	if err != nil || len(old) == 0 {
		return err
	}
	// Keys of jobs that are gone may be used again.
	return q.s.db.Update(func(tx *bolt.Tx) error {
		c := tx.Bucket(bIdem).Cursor()
		var gone [][]byte
		for k, v := c.First(); k != nil; k, v = c.Next() {
			var i idem
			if json.Unmarshal(v, &i) == nil && tx.Bucket(bJobs).Get(k64(i.Job)) == nil {
				gone = append(gone, append([]byte(nil), k...))
			}
		}
		for _, k := range gone {
			if err := tx.Bucket(bIdem).Delete(k); err != nil {
				return err
			}
		}
		return nil
	})
}
