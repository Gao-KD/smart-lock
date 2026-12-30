package hq

import (
	"cmp"
	"crypto/rand"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"time"
	"unicode/utf8"

	bolt "go.etcd.io/bbolt"

	"github.com/Gao-KD/smart-lock/platform/internal/hqwire"
)

// People who use the console, what they did, the firmware on offer and the
// temporary access to a school.

const (
	roleViewer   = "viewer"   // looks
	roleOperator = "operator" // also asks a school for access and uses it
	roleAdmin    = "admin"    // also schools, firmware and accounts
)

type User struct {
	ID        string    `json:"id"`
	Name      string    `json:"name"`
	Role      string    `json:"role"`
	CreatedAt time.Time `json:"created_at"`
	CreatedBy string    `json:"created_by"`
}

type Audit struct {
	Seq    uint64    `json:"seq"`
	At     time.Time `json:"at"`
	Actor  string    `json:"actor"`
	School string    `json:"school,omitempty"` // its name at that time
	Action string    `json:"action"`
	Detail string    `json:"detail,omitempty"`
}

type image struct {
	hqwire.Image
	Uploaded time.Time `json:"uploaded"`
	By       string    `json:"by"`
}

type access struct {
	hqwire.AccessRequest
	State   string    `json:"state"`
	AskedAt time.Time `json:"asked_at"`
	Until   time.Time `json:"until,omitzero"`
}

var (
	errUser    = errors.New("name of 1 to 40 characters and role viewer, operator or admin required")
	errVersion = errors.New("version must look like 1.3.0 or 1.3.0+7")
	errImage   = errors.New("no such firmware")
	errSize    = errors.New("firmware file of 1 byte to 2 MB required")
	errAsk     = errors.New("reason of 1 to 200 characters, 1 to 24 hours and scope open or building required")
	errOpen    = errors.New("there is an open request or access already")
	errPlace   = errors.New("no such lock or building in this school")
	errNoAsk   = errors.New("no request or access to end")
)

const askLimit = 24 * time.Hour // a school that does not answer

func (a *access) open() bool {
	return a != nil && (a.State == hqwire.Pending || a.State == hqwire.Granted)
}

func (a *access) cancel() *access {
	if !a.open() {
		return a
	}
	c := *a
	c.State = hqwire.Canceled
	return &c
}

// at is the access as it stands now.
func (a *access) at(now time.Time) *access {
	if a == nil {
		return nil
	}
	c := *a
	if c.State == hqwire.Granted && !now.Before(c.Until) {
		c.State = hqwire.Expired
	}
	return &c
}

func (a *access) text() string {
	t := strings.Join(a.Scope, "+") + ", " + strconv.Itoa(a.Hours) + "h: " + a.Reason
	if a.State == hqwire.Granted {
		t = strings.Join(a.Scope, "+") + " → " + a.Until.UTC().Format(time.RFC3339)
	}
	return t
}

// follow returns the access as the school decided, nil without news.
func (a *access) follow(s *hqwire.AccessState, now time.Time) *access {
	if !a.open() {
		return nil
	}
	if a.State == hqwire.Pending && now.Sub(a.AskedAt) > askLimit {
		return a.cancel()
	}
	if s == nil || s.ID != a.ID || s.State == a.State {
		return nil
	}
	switch s.State {
	case hqwire.Granted, hqwire.Denied, hqwire.Revoked, hqwire.Expired:
		c := *a
		c.State, c.Until = s.State, s.Until
		return &c
	}
	return nil
}

func addAudit(tx *bolt.Tx, a Audit) error {
	b := tx.Bucket(bAudit)
	seq, err := b.NextSequence()
	if err != nil {
		return err
	}
	a.Seq = seq
	return putJSON(b, binary.BigEndian.AppendUint64(nil, seq), a)
}

func (s *store) audit(actor, school, action, detail string) error {
	return s.db.Update(func(tx *bolt.Tx) error {
		return addAudit(tx, Audit{At: s.now().UTC(), Actor: actor, School: school, Action: action, Detail: detail})
	})
}

func (s *store) audits(before uint64, limit int) ([]Audit, error) {
	out := []Audit{}
	err := s.db.View(func(tx *bolt.Tx) error {
		c := tx.Bucket(bAudit).Cursor()
		k, v := c.Last()
		if before > 0 {
			c.Seek(binary.BigEndian.AppendUint64(nil, before))
			if k, v = c.Prev(); k == nil {
				k, v = nil, nil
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

// ---- people ----

func (s *store) users() ([]User, error) {
	out := []User{}
	err := s.db.View(func(tx *bolt.Tx) error {
		return tx.Bucket(bUsers).ForEach(func(_, v []byte) error {
			var u User
			err := json.Unmarshal(v, &u)
			out = append(out, u)
			return err
		})
	})
	slices.SortFunc(out, func(a, b User) int { return a.CreatedAt.Compare(b.CreatedAt) })
	return out, err
}

func (s *store) addUser(name, role, by string) (User, string, error) {
	if name == "" || name != strings.TrimSpace(name) || !utf8.ValidString(name) || utf8.RuneCountInString(name) > 40 || strings.HasPrefix(name, "SL_") ||
		role != roleViewer && role != roleOperator && role != roleAdmin {
		return User{}, "", errUser
	}
	key := "hq_" + rand.Text() + rand.Text()
	h := digest(key)
	u := User{ID: hex.EncodeToString(h[:6]), Name: name, Role: role, CreatedAt: s.now().UTC(), CreatedBy: by}
	return u, key, s.db.Update(func(tx *bolt.Tx) error {
		b := tx.Bucket(bUsers)
		if err := b.ForEach(func(_, v []byte) error {
			var o User
			if err := json.Unmarshal(v, &o); err != nil {
				return err
			}
			if o.Name == name {
				return errTaken
			}
			return nil
		}); err != nil {
			return err
		}
		return putJSON(b, h, u)
	})
}

func (s *store) byKey(key string) (User, bool) {
	var u User
	ok := false
	_ = s.db.View(func(tx *bolt.Tx) error {
		if v := tx.Bucket(bUsers).Get(digest(key)); v != nil {
			ok = json.Unmarshal(v, &u) == nil
		}
		return nil
	})
	return u, ok
}

// removeUser also ends the access the person holds or asks for.
func (s *store) removeUser(id string) (User, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	var gone User
	var changed []*entry
	err := s.db.Update(func(tx *bolt.Tx) error {
		b := tx.Bucket(bUsers)
		c := b.Cursor()
		for k, v := c.First(); k != nil; k, v = c.Next() {
			var u User
			if err := json.Unmarshal(v, &u); err != nil {
				return err
			}
			if u.ID != id {
				continue
			}
			gone = u
			for _, e := range s.all {
				if e.Access.open() && e.Access.By == u.Name {
					n := *e
					n.Access = e.Access.cancel()
					if err := putJSON(tx.Bucket(bSchools), []byte(n.ID), n.school); err != nil {
						return err
					}
					changed = append(changed, &n)
				}
			}
			return b.Delete(slices.Clone(k))
		}
		return errUnknown
	})
	if err != nil {
		return User{}, err
	}
	for _, e := range changed {
		s.all[e.ID] = e
	}
	return gone, nil
}

// ---- access ----

// setSchool stores a changed copy. Called with mu held.
func (s *store) setSchool(e entry) error {
	if err := s.db.Update(func(tx *bolt.Tx) error { return putJSON(tx.Bucket(bSchools), []byte(e.ID), e.school) }); err != nil {
		return err
	}
	s.all[e.ID] = &e
	return nil
}

func (s *store) ask(id, by, reason string, hours int, scope []string) (entry, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	e := s.all[id]
	if e == nil {
		return entry{}, errUnknown
	}
	scope = slices.Compact(slices.Sorted(slices.Values(scope)))
	if reason == "" || reason != strings.TrimSpace(reason) || !utf8.ValidString(reason) || utf8.RuneCountInString(reason) > 200 || hours < 1 || hours > 24 || len(scope) == 0 ||
		slices.ContainsFunc(scope, func(x string) bool { return x != hqwire.ScopeOpen && x != hqwire.ScopeBuilding }) {
		return entry{}, errAsk
	}
	now := s.now().UTC()
	if a := e.Access.at(now); a.open() && !(a.State == hqwire.Pending && now.Sub(a.AskedAt) > askLimit) {
		return entry{}, errOpen
	}
	c := *e
	c.Access = &access{AccessRequest: hqwire.AccessRequest{ID: rand.Text(), By: by, Reason: reason, Hours: hours, Scope: scope}, State: hqwire.Pending, AskedAt: now}
	return c, s.setSchool(c)
}

func (s *store) giveBack(id string) (entry, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	e := s.all[id]
	if e == nil {
		return entry{}, errUnknown
	}
	if !e.Access.at(s.now()).open() {
		return entry{}, errNoAsk
	}
	c := *e
	c.Access = c.Access.cancel()
	return c, s.setSchool(c)
}

// ---- firmware ----

var versionForm = regexp.MustCompile(`^\d{1,3}\.\d{1,3}\.\d{1,3}(\+\d{1,3})?$`)

func versionOK(v string) bool {
	if !versionForm.MatchString(v) {
		return false
	}
	for _, p := range strings.FieldsFunc(v, func(r rune) bool { return r == '.' || r == '+' }) {
		if n, _ := strconv.Atoi(p); n > 255 {
			return false
		}
	}
	return true
}

func (s *store) addImage(version, by string, data []byte) (image, error) {
	if !versionOK(version) {
		return image{}, errVersion
	}
	if len(data) == 0 || len(data) > hqwire.MaxImage {
		return image{}, errSize
	}
	sum := sha256.Sum256(data)
	h := hex.EncodeToString(sum[:])
	m := image{Image: hqwire.Image{ID: h[:12], Version: version, Size: len(data), SHA256: h}, Uploaded: s.now().UTC(), By: by}
	s.mu.Lock()
	defer s.mu.Unlock()
	for _, o := range s.images {
		if o.ID == m.ID || o.Version == version {
			return image{}, errTaken
		}
	}
	if err := s.db.Update(func(tx *bolt.Tx) error {
		return errors.Join(putJSON(tx.Bucket(bImages), []byte(m.ID), m), tx.Bucket(bImgBin).Put([]byte(m.ID), data))
	}); err != nil {
		return image{}, err
	}
	s.images[m.ID] = m
	return m, nil
}

func (s *store) listImages() []image {
	s.mu.Lock()
	defer s.mu.Unlock()
	out := []image{}
	for _, m := range s.images {
		out = append(out, m)
	}
	slices.SortFunc(out, func(a, b image) int { return cmp.Or(b.Uploaded.Compare(a.Uploaded), strings.Compare(a.ID, b.ID)) })
	return out
}

// offer sets which schools get a firmware. remove also deletes the file.
func (s *store) offer(id string, schools []string, remove bool) (image, []string, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	m, ok := s.images[id]
	if !ok {
		return image{}, nil, errImage
	}
	for _, x := range schools {
		if s.all[x] == nil {
			return image{}, nil, errUnknown
		}
	}
	var changed []*entry
	names := []string{}
	err := s.db.Update(func(tx *bolt.Tx) error {
		for _, e := range s.all {
			want, has := slices.Contains(schools, e.ID), slices.Contains(e.Offers, id)
			if want {
				names = append(names, e.Name)
			}
			if want == has {
				continue
			}
			n := *e
			n.Offers = slices.DeleteFunc(slices.Clone(e.Offers), func(x string) bool { return x == id })
			if want {
				n.Offers = append(n.Offers, id)
			}
			if err := putJSON(tx.Bucket(bSchools), []byte(n.ID), n.school); err != nil {
				return err
			}
			changed = append(changed, &n)
		}
		if remove {
			return errors.Join(tx.Bucket(bImages).Delete([]byte(id)), tx.Bucket(bImgBin).Delete([]byte(id)))
		}
		return nil
	})
	if err != nil {
		return image{}, nil, err
	}
	for _, e := range changed {
		s.all[e.ID] = e
	}
	if remove {
		delete(s.images, id)
	}
	slices.Sort(names)
	return m, names, nil
}

// offers lists what a school may fetch. Called with mu held.
func (s *store) offers(e *entry) []hqwire.Image {
	out := []hqwire.Image{}
	for _, id := range e.Offers {
		if m, ok := s.images[id]; ok {
			out = append(out, m.Image)
		}
	}
	return out
}

// file returns a firmware offered to this school.
func (s *store) file(school, id string) ([]byte, error) {
	e, ok := s.get(school)
	if !ok || !slices.Contains(e.Offers, id) {
		return nil, errImage
	}
	var out []byte
	err := s.db.View(func(tx *bolt.Tx) error {
		out = slices.Clone(tx.Bucket(bImgBin).Get([]byte(id)))
		return nil
	})
	if err == nil && out == nil {
		err = errImage
	}
	return out, err
}
