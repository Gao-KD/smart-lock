package fleet

import (
	"crypto/aes"
	"crypto/cipher"
	"crypto/ecdh"
	"crypto/hkdf"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/csv"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"strings"
)

// Import file (written by tools/provision, docs/manufacturing.md): CSV with
// a header line; the keys of each device are in the "secret" column,
// encrypted to the platform's import public key, so the file can travel
// (USB stick, e-mail) without exposing them and the factory cannot read
// back what it wrote:
//
//	secret = base64( eph_pub[32] | nonce[12] | AES-256-GCM(k, nonce, json, aad) )
//	k      = HKDF-SHA256(X25519(eph, platform), salt = eph_pub | platform_pub,
//	                     info = "smart-lock import v1")
//	aad    = "SLIMP1|" kind "|" eui
//	json   = {"k_link":"<32 hex>","k_app":"<32 hex>"}               lock
//	         {"k_wrap":"<32 hex>","mqtt_pass":"..."}                 gateway
var importColumns = []string{"kind", "eui", "model", "hw", "fw", "id", "tenant", "ble_addr", "addr_type", "batch", "created_at", "secret"}

const importInfo = "smart-lock import v1"

// GenerateImportKey writes a new X25519 key pair: priv (0600, hex) and pub
// (hex, for the factory).
func GenerateImportKey(privPath, pubPath string) error {
	k, err := ecdh.X25519().GenerateKey(rand.Reader)
	if err != nil {
		return err
	}
	if _, err := os.Stat(privPath); err == nil {
		return fmt.Errorf("%s exists: not overwriting an import key", privPath)
	}
	if err := os.WriteFile(privPath, []byte(hex.EncodeToString(k.Bytes())+"\n"), 0o600); err != nil {
		return err
	}
	return os.WriteFile(pubPath, []byte(hex.EncodeToString(k.PublicKey().Bytes())+"\n"), 0o644)
}

// LoadImportKey reads the private key written by GenerateImportKey.
func LoadImportKey(path string) (*ecdh.PrivateKey, error) {
	b, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	raw, err := hex.DecodeString(strings.TrimSpace(string(b)))
	if err != nil {
		return nil, fmt.Errorf("%s: %v", path, err)
	}
	return ecdh.X25519().NewPrivateKey(raw)
}

func importKey(shared, ephPub, pub []byte) ([]byte, error) {
	salt := append(append([]byte{}, ephPub...), pub...)
	return hkdf.Key(sha256.New, shared, salt, importInfo, 32)
}

// SealSecret encrypts one record's secret JSON (the tool does the same in
// Python; this is for tests and Go tools).
func SealSecret(pub *ecdh.PublicKey, kind Kind, eui string, plain []byte) (string, error) {
	eph, err := ecdh.X25519().GenerateKey(rand.Reader)
	if err != nil {
		return "", err
	}
	shared, err := eph.ECDH(pub)
	if err != nil {
		return "", err
	}
	k, err := importKey(shared, eph.PublicKey().Bytes(), pub.Bytes())
	if err != nil {
		return "", err
	}
	b, _ := aes.NewCipher(k)
	g, _ := cipher.NewGCM(b)
	n := make([]byte, 12)
	if _, err := rand.Read(n); err != nil {
		return "", err
	}
	out := append(eph.PublicKey().Bytes(), n...)
	out = g.Seal(out, n, plain, []byte("SLIMP1|"+string(kind)+"|"+eui))
	return base64.StdEncoding.EncodeToString(out), nil
}

func openSecret(priv *ecdh.PrivateKey, kind Kind, eui, secret string) ([]byte, error) {
	raw, err := base64.StdEncoding.DecodeString(secret)
	if err != nil || len(raw) < 32+12+16 {
		return nil, errors.New("secret: bad encoding")
	}
	ephPub, err := ecdh.X25519().NewPublicKey(raw[:32])
	if err != nil {
		return nil, err
	}
	shared, err := priv.ECDH(ephPub)
	if err != nil {
		return nil, err
	}
	k, err := importKey(shared, raw[:32], priv.PublicKey().Bytes())
	if err != nil {
		return nil, err
	}
	b, _ := aes.NewCipher(k)
	g, _ := cipher.NewGCM(b)
	pt, err := g.Open(nil, raw[32:44], raw[44:], []byte("SLIMP1|"+string(kind)+"|"+eui))
	if err != nil {
		return nil, errors.New("secret does not open (other platform's import key, or the row was altered)")
	}
	return pt, nil
}

// ImportReport says what an import did, row by row.
type ImportReport struct {
	Added   int      `json:"added"`
	Skipped int      `json:"skipped"` // already imported, same keys
	Errors  []string `json:"errors,omitempty"`
}

func key16(h string) ([]byte, error) {
	k, err := hex.DecodeString(h)
	if err != nil || len(k) != 16 {
		return nil, errors.New("want a 16-byte key")
	}
	return k, nil
}

func sameKey(a, b []byte) bool { return len(a) == len(b) && string(a) == string(b) }

// Import registers the devices of an import file. Rows with errors are
// reported and skipped; the others are imported. A device imported before
// with the same keys is skipped; with other keys it is an error (re-written
// at the factory: the old keys must not stay valid silently).
func (f *Fleet) Import(r io.Reader, priv *ecdh.PrivateKey) (ImportReport, error) {
	var rep ImportReport
	cr := csv.NewReader(r)
	cr.Comment = '#'
	cr.FieldsPerRecord = -1
	head, err := cr.Read()
	if err != nil {
		return rep, fmt.Errorf("import: %v", err)
	}
	col := map[string]int{}
	for i, h := range head {
		col[strings.TrimSpace(h)] = i
	}
	for _, c := range []string{"kind", "eui", "secret"} {
		if _, ok := col[c]; !ok {
			return rep, fmt.Errorf("import: missing column %q (want %s)", c, strings.Join(importColumns, ","))
		}
	}
	get := func(row []string, c string) string {
		if i, ok := col[c]; ok && i < len(row) {
			return strings.TrimSpace(row[i])
		}
		return ""
	}
	f.mu.Lock()
	defer f.mu.Unlock()
	line := 1
	changed := false
	for {
		row, err := cr.Read()
		line++
		if err == io.EOF {
			break
		}
		if err != nil {
			rep.Errors = append(rep.Errors, fmt.Sprintf("line %d: %v", line, err))
			continue
		}
		fail := func(format string, a ...any) {
			rep.Errors = append(rep.Errors, fmt.Sprintf("line %d (%s): %s", line, get(row, "eui"), fmt.Sprintf(format, a...)))
		}
		kind := Kind(get(row, "kind"))
		if kind != KindLock && kind != KindGateway {
			fail("kind %q: want lock or gateway", kind)
			continue
		}
		eui, _, err := ParseEUI(get(row, "eui"))
		if err != nil || eui == 0 || eui == ^uint64(0) {
			fail("bad EUI")
			continue
		}
		es := hexEUI(eui)
		pt, err := openSecret(priv, kind, es, get(row, "secret"))
		if err != nil {
			fail("%v", err)
			continue
		}
		var sj struct {
			KLink    string `json:"k_link"`
			KApp     string `json:"k_app"`
			KWrap    string `json:"k_wrap"`
			MQTTPass string `json:"mqtt_pass"`
		}
		err = json.Unmarshal(pt, &sj)
		clear(pt)
		if err != nil {
			fail("secret: %v", err)
			continue
		}
		var s Secrets
		d := &Device{Kind: kind, EUI: es, Model: get(row, "model"), HW: get(row, "hw"), FW: get(row, "fw"),
			Batch: get(row, "batch"), State: StateRegistered, ImportedAt: f.cfg.Now().UTC()}
		if kind == KindLock {
			if s.KLink, err = key16(sj.KLink); err == nil {
				s.KApp, err = key16(sj.KApp)
			}
			if err != nil {
				fail("lock keys: %v", err)
				continue
			}
		} else {
			if s.KWrap, err = key16(sj.KWrap); err != nil {
				fail("k_wrap: %v", err)
				continue
			}
			s.MQTTPass = sj.MQTTPass
			d.ID = get(row, "id")
			if d.ID == "" {
				d.ID = "gw-" + es
			}
			if t := get(row, "tenant"); f.cfg.Tenant != "" && t != f.cfg.Tenant {
				fail("tenant %q, this platform is %q (written for another school?)", t, f.cfg.Tenant)
				continue
			}
			d.BLEAddr = strings.ToLower(get(row, "ble_addr"))
			if a, err := hex.DecodeString(d.BLEAddr); err != nil || len(a) != 6 {
				fail("ble_addr %q: want 12 hex digits", d.BLEAddr)
				continue
			}
			d.AddrType = get(row, "addr_type")
			if d.AddrType != "public" && d.AddrType != "random" {
				fail("addr_type %q: want public or random", d.AddrType)
				continue
			}
			if other, ok := f.gwByID[d.ID]; ok && other != eui {
				fail("gateway id %s already used by %016x", d.ID, other)
				continue
			}
		}
		if old := f.devs[eui]; old != nil {
			os, err := f.open(old)
			if err == nil && old.Kind == kind &&
				sameKey(os.KLink, s.KLink) && sameKey(os.KApp, s.KApp) && sameKey(os.KWrap, s.KWrap) {
				rep.Skipped++
				continue
			}
			fail("already registered with other keys: re-written at the factory? delete it first")
			continue
		}
		if kind == KindGateway {
			s.KGrpLink, s.KGrpApp = make([]byte, 16), make([]byte, 16)
			if _, err := rand.Read(s.KGrpLink); err != nil {
				return rep, err
			}
			if _, err := rand.Read(s.KGrpApp); err != nil {
				return rep, err
			}
		}
		if err := f.seal(d, &s); err != nil {
			return rep, err
		}
		f.devs[eui] = d
		if kind == KindGateway {
			f.gwByID[d.ID] = eui
		}
		rep.Added++
		changed = true
	}
	if changed {
		if err := f.save(); err != nil {
			return rep, err
		}
	}
	return rep, nil
}

// Delete removes a device that is not in use (a mistaken import, a broken
// unit). A lock must not be bound; a gateway must not serve any lock.
func (f *Fleet) Delete(eui uint64) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	d := f.devs[eui]
	if d == nil {
		return errors.New("not registered")
	}
	if d.Kind == KindLock && (d.State == StateBound || d.State == StateBinding || d.AwaitingTech || d.HeldUntil.After(f.cfg.Now())) {
		return errors.New("lock is bound: unbind it first")
	}
	if d.Kind == KindGateway {
		for _, l := range f.devs {
			if l.Kind == KindLock && (l.Primary == d.ID || l.Backup == d.ID || l.PrevPrimary == d.ID || l.PrevBackup == d.ID) {
				return fmt.Errorf("gateway serves lock %s: move it first", l.EUI)
			}
		}
		delete(f.gwByID, d.ID)
	}
	var gws []string
	if d.Kind == KindLock {
		gws = []string{d.Primary, d.Backup}
		f.bump()
	}
	delete(f.devs, eui)
	delete(f.rssi, eui)
	err := f.save()
	if err == nil {
		go f.notify(gws)
	}
	return err
}
