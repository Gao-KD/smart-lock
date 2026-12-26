package hq

import (
	"compress/gzip"
	"context"
	"crypto/subtle"
	"embed"
	"encoding/json"
	"errors"
	"io"
	"log"
	"net/http"
	"path/filepath"
	"strconv"
	"strings"
	"time"

	"github.com/Gao-KD/smart-lock/platform/internal/hqwire"
)

//go:embed static
var static embed.FS

type Server struct {
	st    *store
	token string
	http.Handler
}

// Open starts the console on its data directory. token opens the page and
// the API behind it; the schools use their own access codes.
func Open(dir, token string) (*Server, error) {
	if len(token) < 32 || strings.TrimSpace(token) != token {
		return nil, errors.New("SL_HQ_TOKEN with 32+ characters required")
	}
	st, err := openStore(filepath.Join(dir, "hq.db"))
	if err != nil {
		return nil, err
	}
	s := &Server{st: st, token: token}
	mux := http.NewServeMux()
	mux.HandleFunc("POST "+hqwire.Path, s.report)
	route := func(pattern string, h http.HandlerFunc) {
		mux.HandleFunc(pattern, func(w http.ResponseWriter, r *http.Request) {
			t, _ := strings.CutPrefix(r.Header.Get("Authorization"), "Bearer ")
			if subtle.ConstantTimeCompare([]byte(t), []byte(s.token)) != 1 {
				http.Error(w, "unauthorized", 401)
				return
			}
			h(w, r)
		})
	}
	route("GET /hq/v1/schools", s.schools)
	route("POST /hq/v1/schools", s.add)
	route("GET /hq/v1/schools/{id}", s.school)
	route("PUT /hq/v1/schools/{id}", s.rename)
	route("DELETE /hq/v1/schools/{id}", s.remove)
	route("POST /hq/v1/schools/{id}/code", s.newCode)
	route("GET /hq/v1/alarms", s.alarms)
	mux.HandleFunc("GET /{$}", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Security-Policy", "default-src 'self'; script-src 'self' 'unsafe-inline'; style-src 'self' 'unsafe-inline'; img-src 'self' data:; frame-ancestors 'none'")
		w.Header().Set("Referrer-Policy", "no-referrer")
		http.ServeFileFS(w, r, static, "static/hq.html")
	})
	s.Handler = http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Cache-Control", "no-store")
		w.Header().Set("X-Content-Type-Options", "nosniff")
		if r.URL.Path != hqwire.Path {
			r.Body = http.MaxBytesReader(w, r.Body, 16<<10)
		}
		mux.ServeHTTP(w, r)
	})
	return s, nil
}

func (s *Server) Close() error { return s.st.db.Close() }

// Prune deletes old alarms until ctx ends.
func (s *Server) Prune(ctx context.Context, keep time.Duration) {
	for keep > 0 {
		if err := s.st.prune(keep); err != nil {
			log.Printf("prune: %v", err)
		}
		select {
		case <-ctx.Done():
			return
		case <-time.After(6 * time.Hour):
		}
	}
}

func reply(w http.ResponseWriter, code int, v any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.WriteHeader(code)
	_ = json.NewEncoder(w).Encode(v)
}

func fail(w http.ResponseWriter, err error) {
	switch {
	case errors.Is(err, errUnknown):
		http.Error(w, err.Error(), 404)
	case errors.Is(err, errName), errors.Is(err, errPosition):
		http.Error(w, err.Error(), 400)
	case errors.Is(err, errTaken), errors.Is(err, errTenant):
		http.Error(w, err.Error(), 409)
	default:
		log.Printf("hq store: %v", err)
		http.Error(w, "storage error", 500)
	}
}

func (s *Server) report(w http.ResponseWriter, r *http.Request) {
	code, _ := strings.CutPrefix(r.Header.Get("Authorization"), "Bearer ")
	id, ok := s.st.byCode(code)
	if !ok {
		http.Error(w, "unknown access code", 401)
		return
	}
	var body io.Reader = http.MaxBytesReader(w, r.Body, hqwire.MaxBody)
	if r.Header.Get("Content-Encoding") == "gzip" {
		z, err := gzip.NewReader(body)
		if err != nil {
			http.Error(w, "invalid gzip", 400)
			return
		}
		body = z
	}
	// A field this version does not know is ignored: schools and the console
	// are not updated on the same day.
	var rep hqwire.Report
	if err := json.NewDecoder(io.LimitReader(body, hqwire.MaxBody)).Decode(&rep); err != nil || rep.Tenant == "" || rep.Digest == "" {
		http.Error(w, "invalid report", 400)
		return
	}
	answer, err := s.st.report(id, &rep)
	if err != nil {
		fail(w, err)
		return
	}
	reply(w, 200, answer)
}

type schoolView struct {
	ID        string    `json:"id"`
	Name      string    `json:"name"`
	CreatedAt time.Time `json:"created_at"`
	CodeAt    time.Time `json:"code_at"`
	Tenant    string    `json:"tenant,omitempty"`
	Version   string    `json:"version,omitempty"`
	Link      string    `json:"link"` // waiting, online, lost
	LastAt    time.Time `json:"last_at,omitzero"`
	StateAt   time.Time `json:"state_at,omitzero"`
	summary
}

func (s *Server) view(e entry) schoolView {
	v := schoolView{ID: e.ID, Name: e.Name, CreatedAt: e.CreatedAt, CodeAt: e.CodeAt, Tenant: e.Tenant, Version: e.Version,
		Link: "online", LastAt: e.LastAt, StateAt: e.StateAt, summary: e.sum}
	if e.LastAt.IsZero() {
		v.Link = "waiting"
	} else if s.st.now().Sub(e.LastAt) > hqwire.LostWhen {
		v.Link = "lost"
	}
	if v.Buildings == nil {
		v.Buildings = []building{}
	}
	return v
}

func (s *Server) schools(w http.ResponseWriter, _ *http.Request) {
	out := []schoolView{}
	for _, e := range s.st.list() {
		out = append(out, s.view(e))
	}
	reply(w, 200, out)
}

func (s *Server) school(w http.ResponseWriter, r *http.Request) {
	e, ok := s.st.get(r.PathValue("id"))
	if !ok {
		fail(w, errUnknown)
		return
	}
	st, err := s.st.state(e.ID)
	if err != nil {
		fail(w, err)
		return
	}
	if st == nil {
		st = json.RawMessage(`null`)
	}
	reply(w, 200, map[string]any{"school": s.view(e), "state": st})
}

func nameBody(w http.ResponseWriter, r *http.Request) (string, bool) {
	var b struct {
		Name string `json:"name"`
	}
	dec := json.NewDecoder(r.Body)
	dec.DisallowUnknownFields()
	if dec.Decode(&b) != nil {
		http.Error(w, "invalid JSON", 400)
		return "", false
	}
	return b.Name, true
}

func (s *Server) add(w http.ResponseWriter, r *http.Request) {
	name, ok := nameBody(w, r)
	if !ok {
		return
	}
	c, code, err := s.st.add(name)
	if err != nil {
		fail(w, err)
		return
	}
	log.Printf("school %s added: %q", c.ID, c.Name)
	reply(w, 201, map[string]string{"id": c.ID, "name": c.Name, "code": code})
}

func (s *Server) rename(w http.ResponseWriter, r *http.Request) {
	name, ok := nameBody(w, r)
	if !ok {
		return
	}
	c, err := s.st.rename(r.PathValue("id"), name)
	if err != nil {
		fail(w, err)
		return
	}
	log.Printf("school %s renamed: %q", c.ID, c.Name)
	reply(w, 200, map[string]string{"id": c.ID, "name": c.Name})
}

func (s *Server) newCode(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	code, err := s.st.newCode(id)
	if err != nil {
		fail(w, err)
		return
	}
	log.Printf("school %s: new access code", id)
	reply(w, 201, map[string]string{"id": id, "code": code})
}

func (s *Server) remove(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	if err := s.st.remove(id); err != nil {
		fail(w, err)
		return
	}
	log.Printf("school %s removed", id)
	w.WriteHeader(204)
}

func (s *Server) alarms(w http.ResponseWriter, r *http.Request) {
	q := r.URL.Query()
	before, _ := strconv.ParseUint(q.Get("before"), 10, 63)
	limit, _ := strconv.Atoi(q.Get("limit"))
	if limit <= 0 || limit > 500 {
		limit = 100
	}
	p, err := s.st.alarms(q.Get("school"), before, limit)
	if err != nil {
		fail(w, err)
		return
	}
	reply(w, 200, p)
}
