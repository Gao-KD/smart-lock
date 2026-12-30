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
	"slices"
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
	cmds  board
	http.Handler
}

// Open starts the console on its data directory. token is the first admin key;
// people get their own, and the schools use their access codes.
func Open(dir, token string) (*Server, error) {
	if len(token) < 32 || strings.TrimSpace(token) != token {
		return nil, errors.New("SL_HQ_TOKEN with 32+ characters required")
	}
	st, err := openStore(filepath.Join(dir, "hq.db"))
	if err != nil {
		return nil, err
	}
	s := &Server{st: st, token: token, cmds: board{all: map[string]*command{}, wake: map[string]chan struct{}{}}}
	mux := http.NewServeMux()
	mux.HandleFunc("POST "+hqwire.Path, s.report)
	mux.HandleFunc("POST "+hqwire.Commands, s.next)
	mux.HandleFunc("GET "+hqwire.Firmware+"{id}", s.firmware)
	route := func(pattern string, h http.HandlerFunc, roles ...string) {
		mux.HandleFunc(pattern, func(w http.ResponseWriter, r *http.Request) {
			u, ok := s.identify(r)
			if !ok {
				http.Error(w, "unauthorized", 401)
				return
			}
			if !slices.Contains(roles, u.Role) {
				http.Error(w, "not allowed for this account", 403)
				return
			}
			h(w, r.WithContext(context.WithValue(r.Context(), ctxUser{}, u)))
		})
	}
	all, crew := []string{roleViewer, roleOperator, roleAdmin}, []string{roleOperator, roleAdmin}
	route("GET /hq/v1/me", func(w http.ResponseWriter, r *http.Request) { reply(w, 200, caller(r)) }, all...)
	route("GET /hq/v1/schools", s.schools, all...)
	route("GET /hq/v1/schools/{id}", s.school, all...)
	route("GET /hq/v1/alarms", s.alarms, all...)
	route("GET /hq/v1/images", s.images, all...)
	route("GET /hq/v1/audit", s.auditList, crew...)
	route("POST /hq/v1/schools/{id}/access", s.ask, crew...)
	route("DELETE /hq/v1/schools/{id}/access", s.giveBack, crew...)
	route("POST /hq/v1/schools/{id}/commands", s.command, crew...)
	route("GET /hq/v1/commands/{id}", s.commandState, crew...)
	route("POST /hq/v1/schools", s.add, roleAdmin)
	route("PUT /hq/v1/schools/{id}", s.rename, roleAdmin)
	route("DELETE /hq/v1/schools/{id}", s.remove, roleAdmin)
	route("POST /hq/v1/schools/{id}/code", s.newCode, roleAdmin)
	route("POST /hq/v1/images", s.imageAdd, roleAdmin)
	route("PUT /hq/v1/images/{id}/schools", s.imageOffer, roleAdmin)
	route("DELETE /hq/v1/images/{id}", s.imageRemove, roleAdmin)
	route("GET /hq/v1/users", s.userList, roleAdmin)
	route("POST /hq/v1/users", s.userAdd, roleAdmin)
	route("DELETE /hq/v1/users/{id}", s.userRemove, roleAdmin)
	mux.HandleFunc("GET /{$}", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Security-Policy", "default-src 'self'; script-src 'self' 'unsafe-inline'; style-src 'self' 'unsafe-inline'; img-src 'self' data:; frame-ancestors 'none'")
		w.Header().Set("Referrer-Policy", "no-referrer")
		http.ServeFileFS(w, r, static, "static/hq.html")
	})
	s.Handler = http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Cache-Control", "no-store")
		w.Header().Set("X-Content-Type-Options", "nosniff")
		switch r.URL.Path {
		case hqwire.Path: // limits itself
		case "/hq/v1/images":
			r.Body = http.MaxBytesReader(w, r.Body, hqwire.MaxImage+1)
		default:
			r.Body = http.MaxBytesReader(w, r.Body, 64<<10)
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
	case errors.Is(err, errUnknown), errors.Is(err, errImage), errors.Is(err, errPlace):
		http.Error(w, err.Error(), 404)
	case errors.Is(err, errName), errors.Is(err, errPosition), errors.Is(err, errUser), errors.Is(err, errVersion), errors.Is(err, errSize), errors.Is(err, errAsk):
		http.Error(w, err.Error(), 400)
	case errors.Is(err, errTaken), errors.Is(err, errTenant), errors.Is(err, errOpen), errors.Is(err, errNoAsk), errors.Is(err, errNoAccess):
		http.Error(w, err.Error(), 409)
	default:
		log.Printf("hq store: %v", err)
		http.Error(w, "storage error", 500)
	}
}

type ctxUser struct{}

func caller(r *http.Request) User { return r.Context().Value(ctxUser{}).(User) }

func (s *Server) identify(r *http.Request) (User, bool) {
	t, _ := strings.CutPrefix(r.Header.Get("Authorization"), "Bearer ")
	if subtle.ConstantTimeCompare([]byte(t), []byte(s.token)) == 1 {
		return User{Name: "SL_HQ_TOKEN", Role: roleAdmin}, true
	}
	return s.st.byKey(t)
}

func (s *Server) note(actor, school, action, detail string) {
	if err := s.st.audit(actor, school, action, detail); err != nil {
		log.Printf("AUDIT NOT STORED %s %s %s %s: %v", actor, school, action, detail, err)
	}
}

// fromSchool checks the access code and unpacks the body.
func (s *Server) fromSchool(w http.ResponseWriter, r *http.Request, dst any) (string, bool) {
	code, _ := strings.CutPrefix(r.Header.Get("Authorization"), "Bearer ")
	id, ok := s.st.byCode(code)
	if !ok {
		http.Error(w, "unknown access code", 401)
		return "", false
	}
	if dst == nil {
		return id, true
	}
	var body io.Reader = http.MaxBytesReader(w, r.Body, hqwire.MaxBody)
	if r.Header.Get("Content-Encoding") == "gzip" {
		z, err := gzip.NewReader(body)
		if err != nil {
			http.Error(w, "invalid gzip", 400)
			return "", false
		}
		body = z
	}
	// A field this version does not know is ignored: schools and the console
	// are not updated on the same day.
	if err := json.NewDecoder(io.LimitReader(body, hqwire.MaxBody)).Decode(dst); err != nil {
		http.Error(w, "invalid JSON", 400)
		return "", false
	}
	return id, true
}

func (s *Server) report(w http.ResponseWriter, r *http.Request) {
	var rep hqwire.Report
	id, ok := s.fromSchool(w, r, &rep)
	if !ok {
		return
	}
	if rep.Tenant == "" || rep.Digest == "" {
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
	Offers    []string  `json:"offers"`
	Has       []string  `json:"has"`
	Access    *access   `json:"access"`
	summary
}

func (s *Server) view(e entry) schoolView {
	v := schoolView{ID: e.ID, Name: e.Name, CreatedAt: e.CreatedAt, CodeAt: e.CodeAt, Tenant: e.Tenant, Version: e.Version,
		Link: "online", LastAt: e.LastAt, StateAt: e.StateAt, summary: e.sum,
		Offers: append([]string{}, e.Offers...), Has: append([]string{}, e.Has...), Access: e.Access.at(s.st.now())}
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

func body(w http.ResponseWriter, r *http.Request, dst any) bool {
	dec := json.NewDecoder(r.Body)
	dec.DisallowUnknownFields()
	if dec.Decode(dst) != nil {
		http.Error(w, "invalid JSON", 400)
		return false
	}
	return true
}

func nameBody(w http.ResponseWriter, r *http.Request) (string, bool) {
	var b struct {
		Name string `json:"name"`
	}
	ok := body(w, r, &b)
	return b.Name, ok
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
	s.note(caller(r).Name, c.Name, "school.add", "")
	reply(w, 201, map[string]string{"id": c.ID, "name": c.Name, "code": code})
}

func (s *Server) rename(w http.ResponseWriter, r *http.Request) {
	name, ok := nameBody(w, r)
	if !ok {
		return
	}
	old, _ := s.st.get(r.PathValue("id"))
	c, err := s.st.rename(r.PathValue("id"), name)
	if err != nil {
		fail(w, err)
		return
	}
	s.note(caller(r).Name, c.Name, "school.rename", old.Name+" → "+c.Name)
	reply(w, 200, map[string]string{"id": c.ID, "name": c.Name})
}

func (s *Server) newCode(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	code, err := s.st.newCode(id)
	if err != nil {
		fail(w, err)
		return
	}
	e, _ := s.st.get(id)
	s.note(caller(r).Name, e.Name, "school.code", "")
	reply(w, 201, map[string]string{"id": id, "code": code})
}

func (s *Server) remove(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	e, _ := s.st.get(id)
	if err := s.st.remove(id); err != nil {
		fail(w, err)
		return
	}
	s.note(caller(r).Name, e.Name, "school.remove", "")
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

// ---- people ----

func (s *Server) auditList(w http.ResponseWriter, r *http.Request) {
	before, _ := strconv.ParseUint(r.URL.Query().Get("before"), 10, 63)
	v, err := s.st.audits(before, 100)
	if err != nil {
		fail(w, err)
		return
	}
	reply(w, 200, v)
}

func (s *Server) userList(w http.ResponseWriter, _ *http.Request) {
	v, err := s.st.users()
	if err != nil {
		fail(w, err)
		return
	}
	reply(w, 200, v)
}

func (s *Server) userAdd(w http.ResponseWriter, r *http.Request) {
	var b struct {
		Name string `json:"name"`
		Role string `json:"role"`
	}
	if !body(w, r, &b) {
		return
	}
	u, key, err := s.st.addUser(b.Name, b.Role, caller(r).Name)
	if err != nil {
		fail(w, err)
		return
	}
	s.note(caller(r).Name, "", "user.add", u.Name+" ("+u.Role+")")
	reply(w, 201, struct {
		User
		Key string `json:"key"`
	}{u, key})
}

func (s *Server) userRemove(w http.ResponseWriter, r *http.Request) {
	u, err := s.st.removeUser(r.PathValue("id"))
	if err != nil {
		fail(w, err)
		return
	}
	s.note(caller(r).Name, "", "user.remove", u.Name)
	w.WriteHeader(204)
}

// ---- access and commands ----

func (s *Server) ask(w http.ResponseWriter, r *http.Request) {
	var b struct {
		Reason string   `json:"reason"`
		Hours  int      `json:"hours"`
		Scope  []string `json:"scope"`
	}
	if !body(w, r, &b) {
		return
	}
	e, err := s.st.ask(r.PathValue("id"), caller(r).Name, b.Reason, b.Hours, b.Scope)
	if err != nil {
		fail(w, err)
		return
	}
	s.note(caller(r).Name, e.Name, "access.ask", e.Access.text())
	reply(w, 201, s.view(e))
}

func (s *Server) giveBack(w http.ResponseWriter, r *http.Request) {
	e, err := s.st.giveBack(r.PathValue("id"))
	if err != nil {
		fail(w, err)
		return
	}
	s.note(caller(r).Name, e.Name, "access.canceled", e.Access.text())
	reply(w, 200, s.view(e))
}

func (s *Server) command(w http.ResponseWriter, r *http.Request) {
	var q hqwire.Command
	if !body(w, r, &q) {
		return
	}
	e, ok := s.st.get(r.PathValue("id"))
	if !ok {
		fail(w, errUnknown)
		return
	}
	if q.Kind == hqwire.ScopeOpen && q.Lock == "" || q.Kind == hqwire.ScopeBuilding && (q.Building == "" || q.Action == "") {
		http.Error(w, "lock, or building and action required", 400)
		return
	}
	now := s.st.now()
	if err := e.may(caller(r).Name, &q, now); err != nil {
		fail(w, err)
		return
	}
	place, err := s.place(e.ID, q)
	if err != nil {
		fail(w, err)
		return
	}
	// No record, no command: this is the trail of who opened a door.
	if err := s.st.audit(caller(r).Name, e.Name, "command."+q.Kind, place); err != nil {
		fail(w, err)
		return
	}
	reply(w, 202, s.cmds.add(command{Command: q, School: e.ID, By: caller(r).Name, Place: place, At: now}))
}

// place names what a command is about, by the last state of the school.
func (s *Server) place(school string, q hqwire.Command) (string, error) {
	raw, err := s.st.state(school)
	if err != nil {
		return "", err
	}
	var st hqwire.State
	if raw != nil {
		if err := json.Unmarshal(raw, &st); err != nil {
			return "", err
		}
	}
	name := func(id string) string {
		for _, b := range st.Buildings {
			if b.ID == id {
				return strings.TrimSpace(b.Campus + " " + b.Name)
			}
		}
		return ""
	}
	if q.Kind == hqwire.ScopeBuilding {
		if n := name(q.Building); n != "" {
			return n + " " + q.Action, nil
		}
		return "", errPlace
	}
	for _, l := range st.Locks {
		if l.Lock == q.Lock {
			return name(l.Building) + " " + l.Room + " (" + l.Lock + ")", nil
		}
	}
	return "", errPlace
}

func (s *Server) commandState(w http.ResponseWriter, r *http.Request) {
	c, ok := s.cmds.get(r.PathValue("id"))
	if !ok {
		http.NotFound(w, r)
		return
	}
	reply(w, 200, c)
}

// next is called by a school that gave access.
func (s *Server) next(w http.ResponseWriter, r *http.Request) {
	var x hqwire.Exchange
	id, ok := s.fromSchool(w, r, &x)
	if !ok {
		return
	}
	for _, res := range x.Results {
		if c, ok := s.cmds.done(id, res); ok {
			e, _ := s.st.get(id)
			text := c.Place + ": " + res.Status
			if res.Total > 0 {
				text += " " + strconv.Itoa(res.Confirmed) + "/" + strconv.Itoa(res.Total)
			}
			if len(res.Detail) > 0 {
				text += " " + res.Detail[:min(len(res.Detail), 200)]
			}
			s.note(c.By, e.Name, "result."+c.Kind, strings.ToValidUTF8(text, ""))
		}
	}
	out := hqwire.Orders{Commands: []hqwire.Command{}}
	if x.Wait {
		out.Commands = s.cmds.next(r.Context(), id, hqwire.Hold, s.st.now)
	}
	reply(w, 200, out)
}

// ---- firmware ----

func (s *Server) firmware(w http.ResponseWriter, r *http.Request) {
	id, ok := s.fromSchool(w, r, nil)
	if !ok {
		return
	}
	b, err := s.st.file(id, r.PathValue("id"))
	if err != nil {
		fail(w, err)
		return
	}
	w.Header().Set("Content-Type", "application/octet-stream")
	_, _ = w.Write(b)
}

func (s *Server) images(w http.ResponseWriter, _ *http.Request) { reply(w, 200, s.st.listImages()) }

func (s *Server) imageAdd(w http.ResponseWriter, r *http.Request) {
	data, err := io.ReadAll(r.Body)
	if err != nil {
		fail(w, errSize)
		return
	}
	m, err := s.st.addImage(r.URL.Query().Get("version"), caller(r).Name, data)
	if err != nil {
		fail(w, err)
		return
	}
	s.note(caller(r).Name, "", "image.add", m.Version+" "+m.ID)
	reply(w, 201, m)
}

func (s *Server) imageOffer(w http.ResponseWriter, r *http.Request) {
	var b struct {
		Schools []string `json:"schools"`
	}
	if !body(w, r, &b) {
		return
	}
	m, names, err := s.st.offer(r.PathValue("id"), b.Schools, false)
	if err != nil {
		fail(w, err)
		return
	}
	s.note(caller(r).Name, "", "image.offer", m.Version+" → "+strings.Join(names, "、"))
	reply(w, 200, m)
}

func (s *Server) imageRemove(w http.ResponseWriter, r *http.Request) {
	m, _, err := s.st.offer(r.PathValue("id"), nil, true)
	if err != nil {
		fail(w, err)
		return
	}
	s.note(caller(r).Name, "", "image.remove", m.Version+" "+m.ID)
	w.WriteHeader(204)
}
