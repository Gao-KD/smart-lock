package console

import (
	"context"
	"crypto/subtle"
	"encoding/json"
	"io"
	"log"
	"net/http"
	"strconv"
	"strings"
	"time"

	"github.com/Gao-KD/smart-lock/platform/internal/store"
)

// Who may call the platform. These are systems and maintenance staff, not
// residents: which person may open which door is decided by the integrating
// system and only arrives here as a user number, a lock and an end time.
const (
	rolePartner   = "partner"    // dormitory platform or a third party
	roleOperator  = "operator"   // runs the devices
	roleInstaller = "installer"  // registers new devices at the door
	roleTech      = "technician" // also replaces and removes them
	roleHQ        = "hq"         // head office console with access the operator gave, never a key
)

type principal struct{ Name, Role string }

type ctxKey int

const (
	ctxPrincipal ctxKey = iota
	ctxNote
	ctxInside // principal of a request made by this program, see as
)

func caller(r *http.Request) principal {
	p, _ := r.Context().Value(ctxPrincipal).(principal)
	return p
}

// note adds detail to the audit entry of the current request.
func note(r *http.Request, text string) {
	if n, ok := r.Context().Value(ctxNote).(*string); ok {
		*n = text
	}
}

func (a *iotAPI) identify(r *http.Request) (principal, bool) {
	if p, ok := r.Context().Value(ctxInside).(principal); ok {
		return p, true
	}
	token, ok := strings.CutPrefix(r.Header.Get("Authorization"), "Bearer ")
	if !ok {
		token = r.Header.Get("X-Install-Token") // install.html
	}
	if len(token) < 32 {
		return principal{}, false
	}
	switch {
	case subtle.ConstantTimeCompare([]byte(token), []byte(a.partner)) == 1:
		return principal{"SL_IOT_TOKEN", rolePartner}, true
	case subtle.ConstantTimeCompare([]byte(token), []byte(a.operator)) == 1:
		return principal{"SL_OPS_TOKEN", roleOperator}, true
	}
	if k, ok := a.st.KeyByToken(token); ok {
		return principal{k.Name, k.Role}, true
	}
	return principal{}, false
}

type statusWriter struct {
	http.ResponseWriter
	status int
}

func (w *statusWriter) WriteHeader(code int) {
	if w.status == 0 {
		w.status = code
	}
	w.ResponseWriter.WriteHeader(code)
}

func (w *statusWriter) Write(b []byte) (int, error) {
	if w.status == 0 {
		w.status = 200
	}
	return w.ResponseWriter.Write(b)
}

func (w *statusWriter) Unwrap() http.ResponseWriter { return w.ResponseWriter }

// allow admits the given roles and records every state-changing request.
func (a *iotAPI) allow(h http.Handler, roles ...string) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		p, ok := a.identify(r)
		allowed := false
		for _, role := range roles {
			allowed = allowed || ok && role == p.Role
		}
		if !allowed {
			http.Error(w, "unauthorized", 401)
			return
		}
		var text string
		ctx := context.WithValue(context.WithValue(r.Context(), ctxPrincipal, p), ctxNote, &text)
		r = r.WithContext(ctx)
		if r.Method == http.MethodGet {
			h.ServeHTTP(w, r)
			return
		}
		sw := &statusWriter{ResponseWriter: w}
		h.ServeHTTP(sw, r)
		if r.URL.Path == "/mobile/v1/staff/boards" || r.URL.Path == "/mobile/v1/staff/field" {
			return // looks around, changes nothing
		}
		a.audit(store.Audit{Actor: p.Name, Role: p.Role, Method: r.Method, Path: r.URL.Path, Status: sw.status, Note: text})
	})
}

func (a *iotAPI) audit(e store.Audit) {
	if err := a.st.AddAudit(e); err != nil {
		log.Printf("AUDIT NOT STORED %+v: %v", e, err)
	}
}

// noteBody keeps a small, secret-free request body as the audit detail.
func noteBody(h http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodGet {
			b, err := io.ReadAll(io.LimitReader(r.Body, 2048))
			if err != nil {
				http.Error(w, "body unreadable", 400)
				return
			}
			note(r, string(b))
			r.Body = struct {
				io.Reader
				io.Closer
			}{io.MultiReader(strings.NewReader(string(b)), r.Body), r.Body}
		}
		h.ServeHTTP(w, r)
	})
}

func (a *iotAPI) whoami(w http.ResponseWriter, r *http.Request) {
	p := caller(r)
	writeJSON(w, 200, map[string]string{"name": p.Name, "role": p.Role, "tenant": a.c.Tenant, "site": a.c.Site})
}

func (a *iotAPI) keyCreate(w http.ResponseWriter, r *http.Request) {
	var b struct {
		Name      string    `json:"name"`
		Role      string    `json:"role"`
		ExpiresAt time.Time `json:"expires_at"`
	}
	if !strictBody(w, r, &b) {
		return
	}
	b.Name = strings.TrimSpace(b.Name)
	if b.Name == "" || len(b.Name) > 64 || strings.HasPrefix(b.Name, "SL_") ||
		b.Role != rolePartner && b.Role != roleOperator && b.Role != roleInstaller && b.Role != roleTech || !b.ExpiresAt.IsZero() && !b.ExpiresAt.After(time.Now()) {
		http.Error(w, "name, role (partner, operator, technician, installer) and optionally a future expires_at required", 400)
		return
	}
	token, k, err := a.st.NewKey(b.Name, b.Role, caller(r).Name, b.ExpiresAt)
	if err != nil {
		http.Error(w, err.Error(), 409)
		return
	}
	note(r, k.ID+" "+k.Role+" "+k.Name)
	writeJSON(w, 201, struct {
		store.Key
		Token string `json:"token"`
	}{k, token})
}

func (a *iotAPI) keyList(w http.ResponseWriter, _ *http.Request) {
	ks, err := a.st.Keys()
	reply(w, ks, err)
}

func (a *iotAPI) keyDelete(w http.ResponseWriter, r *http.Request) {
	ok, err := a.st.DeleteKey(r.PathValue("id"))
	switch {
	case err != nil:
		http.Error(w, "storage error", 500)
	case !ok:
		http.NotFound(w, r)
	default:
		w.WriteHeader(204)
	}
}

func (a *iotAPI) auditList(w http.ResponseWriter, r *http.Request) {
	before, _ := strconv.ParseUint(r.URL.Query().Get("before"), 10, 64)
	limit, _ := strconv.Atoi(r.URL.Query().Get("limit"))
	v, err := a.st.Audits(before, limit)
	reply(w, v, err)
}

func reply(w http.ResponseWriter, v any, err error) {
	if err != nil {
		log.Printf("iot store: %v", err)
		http.Error(w, "storage error", 500)
		return
	}
	writeJSON(w, 200, v)
}

func jsonText(v any) string {
	b, _ := json.Marshal(v)
	return string(b)
}
