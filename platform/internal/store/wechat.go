package store

import (
	"encoding/binary"
	"encoding/json"
	"errors"
	"time"

	bolt "go.etcd.io/bbolt"
)

// Binding says which user number a WeChat account belongs to. Identity is a
// digest of AppID and openid; the openid itself is never stored.
type Binding struct {
	User     uint32    `json:"user_id"`
	AppID    string    `json:"app_id"`
	Identity []byte    `json:"identity"`
	BoundAt  time.Time `json:"bound_at"`
	BoundBy  string    `json:"bound_by"`
}

var ErrBound = errors.New("user or WeChat account already bound, remove that binding first")

func userKey(u uint32) []byte { return binary.BigEndian.AppendUint32(nil, u) }

// Bind never replaces a binding: moving an account takes an explicit Unbind.
func (s *Store) Bind(b Binding) error {
	b.BoundAt = s.now().UTC()
	return s.db.Update(func(tx *bolt.Tx) error {
		users, who := tx.Bucket(bWeChat), tx.Bucket(bWhoIs)
		if users.Get(userKey(b.User)) != nil || who.Get(b.Identity) != nil {
			return ErrBound
		}
		if err := who.Put(b.Identity, userKey(b.User)); err != nil {
			return err
		}
		return put(users, userKey(b.User), b)
	})
}

func (s *Store) Unbind(user uint32) (found bool, err error) {
	err = s.db.Update(func(tx *bolt.Tx) error {
		v := tx.Bucket(bWeChat).Get(userKey(user))
		if v == nil {
			return nil
		}
		found = true
		var b Binding
		if err := json.Unmarshal(v, &b); err != nil {
			return err
		}
		if err := tx.Bucket(bWhoIs).Delete(b.Identity); err != nil {
			return err
		}
		return tx.Bucket(bWeChat).Delete(userKey(user))
	})
	return found, err
}

// BoundUser returns 0 for an account nobody has bound yet.
func (s *Store) BoundUser(identity []byte) (user uint32, err error) {
	err = s.db.View(func(tx *bolt.Tx) error {
		if v := tx.Bucket(bWhoIs).Get(identity); v != nil {
			user = binary.BigEndian.Uint32(v)
		}
		return nil
	})
	return user, err
}

func (s *Store) IsBound(user uint32) (ok bool, err error) {
	err = s.db.View(func(tx *bolt.Tx) error {
		ok = tx.Bucket(bWeChat).Get(userKey(user)) != nil
		return nil
	})
	return ok, err
}

// Bindings are sorted by user number.
func (s *Store) Bindings() ([]Binding, error) {
	out := []Binding{}
	err := s.db.View(func(tx *bolt.Tx) error {
		return tx.Bucket(bWeChat).ForEach(func(_, v []byte) error {
			var b Binding
			err := json.Unmarshal(v, &b)
			out = append(out, b)
			return err
		})
	})
	return out, err
}
