package console

import (
	"context"
	"crypto/rand"
	"encoding/json"
	"io"
	"log"
	"maps"
	"net/http"
	"net/url"
	"slices"
	"strconv"
	"strings"
	"time"
)

type WeChatConfig struct {
	AppID, Secret string
	transport     http.RoundTripper // test double, never set by the caller's request
}

type identityBinding struct {
	Identity [32]byte
	BoundAt  time.Time
}
type bindingChallenge struct {
	identity [32]byte
	until    time.Time
}
type account struct {
	user  uint32
	until time.Time
}

// The URL contains the app secret. Never log a request, response, or the
// underlying transport error, and never follow a redirect to another host.
func (wx WeChatConfig) identify(ctx context.Context, code string) ([32]byte, int) {
	q := url.Values{"appid": {wx.AppID}, "secret": {wx.Secret}, "js_code": {code}, "grant_type": {"authorization_code"}}
	req, err := http.NewRequestWithContext(ctx, "GET", "https://api.weixin.qq.com/sns/jscode2session?"+q.Encode(), nil)
	if err != nil {
		return [32]byte{}, 503
	}
	client := http.Client{Timeout: 6 * time.Second, Transport: wx.transport, CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }}
	resp, err := client.Do(req)
	if err != nil {
		return [32]byte{}, 503
	}
	defer resp.Body.Close()
	var result struct {
		OpenID string `json:"openid"`
		Error  int    `json:"errcode"`
	}
	if resp.StatusCode != 200 || json.NewDecoder(io.LimitReader(resp.Body, 8192)).Decode(&result) != nil {
		return [32]byte{}, 503
	}
	if result.Error == 40029 || result.Error == 40163 {
		return [32]byte{}, 401
	}
	if result.Error != 0 || result.OpenID == "" {
		return [32]byte{}, 503
	}
	return tokenHash(wx.AppID + "\x00" + result.OpenID), 200
}

func (a *iotAPI) gcAccounts(now time.Time) {
	for k, p := range a.challenges {
		if !now.Before(p.until) {
			delete(a.challenges, k)
		}
	}
	for k, acc := range a.accounts {
		if !now.Before(acc.until) {
			delete(a.accounts, k)
		}
	}
}

func (a *iotAPI) login(w http.ResponseWriter, r *http.Request) {
	if a.wx.AppID == "" {
		http.Error(w, "WeChat login not configured", 503)
		return
	}
	var b struct {
		Code string `json:"code"`
	}
	if !strictBody(w, r, &b) {
		return
	}
	if b.Code == "" || len(b.Code) > 256 || strings.TrimSpace(b.Code) != b.Code {
		http.Error(w, "missing login code", 400)
		return
	}
	select {
	case a.logins <- struct{}{}:
		defer func() { <-a.logins }()
	default:
		http.Error(w, "too many logins", 429)
		return
	}
	identity, status := a.wx.identify(r.Context(), b.Code)
	if status != 200 {
		http.Error(w, "WeChat login failed", status)
		return
	}
	a.mu.Lock()
	defer a.mu.Unlock()
	now := time.Now().UTC()
	a.gc(now)
	for user, binding := range a.data.Bindings {
		if binding.Identity == identity {
			token := rand.Text()
			acc := account{user: user, until: now.Add(12 * time.Hour)}
			a.accounts[tokenHash(token)] = acc
			writeJSON(w, 200, map[string]any{"account": token, "user_id": user, "valid_to": acc.until})
			return
		}
	}
	// Issuing a new binding code invalidates any earlier one. The phone
	// never supplies a school user ID, even during initial enrollment.
	for k, c := range a.challenges {
		if c.identity == identity {
			delete(a.challenges, k)
		}
	}
	if len(a.challenges) >= 10000 {
		http.Error(w, "too many pending bindings", 429)
		return
	}
	code := rand.Text()[:12]
	expires := now.Add(5 * time.Minute)
	a.challenges[tokenHash(code)] = bindingChallenge{identity: identity, until: expires}
	writeJSON(w, 200, map[string]any{"binding_code": code, "expires_at": expires})
}

func (a *iotAPI) bindings(w http.ResponseWriter, r *http.Request) {
	var b struct {
		User uint32 `json:"user_id"`
		Code string `json:"binding_code"`
	}
	if r.Method == "POST" && !strictBody(w, r, &b) {
		return
	}
	a.mu.Lock()
	defer a.mu.Unlock()
	now := time.Now().UTC()
	switch r.Method {
	case "GET":
		users := slices.Sorted(maps.Keys(a.data.Bindings))
		rows := make([]map[string]any, 0, len(users))
		for _, u := range users {
			rows = append(rows, map[string]any{"user_id": u, "bound_at": a.data.Bindings[u].BoundAt})
		}
		writeJSON(w, 200, map[string]any{"bindings": rows, "wechat_enabled": a.wx.AppID != ""})
	case "POST":
		key := tokenHash(strings.ToUpper(strings.TrimSpace(b.Code)))
		challenge, ok := a.challenges[key]
		if b.User == 0 || !ok || !now.Before(challenge.until) {
			http.Error(w, "invalid or expired binding code", 400)
			return
		}
		if _, exists := a.data.Bindings[b.User]; exists {
			http.Error(w, "user already bound", 409)
			return
		}
		for _, row := range a.data.Bindings {
			if row.Identity == challenge.identity {
				http.Error(w, "WeChat already bound", 409)
				return
			}
		}
		next := a.data
		next.Bindings = maps.Clone(next.Bindings)
		next.Bindings[b.User] = identityBinding{Identity: challenge.identity, BoundAt: now}
		if !a.commit(w, next) {
			return
		}
		delete(a.challenges, key)
		log.Printf("iot WeChat bound user=%d", b.User)
		writeJSON(w, 201, map[string]any{"user_id": b.User})
	case "DELETE":
		id, err := strconv.ParseUint(r.PathValue("user"), 10, 32)
		user := uint32(id)
		if err != nil || user == 0 {
			http.Error(w, "invalid user", 400)
			return
		}
		if _, ok := a.data.Bindings[user]; !ok {
			http.NotFound(w, r)
			return
		}
		next := a.data
		next.Bindings = maps.Clone(next.Bindings)
		delete(next.Bindings, user)
		if !a.commit(w, next) {
			return
		}
		for k, acc := range a.accounts {
			if acc.user == user {
				delete(a.accounts, k)
			}
		}
		for k, p := range a.sessions {
			if p.user == user {
				delete(a.sessions, k)
			}
		}
		log.Printf("iot WeChat unbound user=%d", user)
		w.WriteHeader(204)
	}
}

func (a *iotAPI) accountAction(w http.ResponseWriter, r *http.Request) {
	var id string
	if r.URL.Path == "/mobile/v1/select" {
		var b struct {
			ID string `json:"id"`
		}
		if !strictBody(w, r, &b) {
			return
		}
		id = b.ID
	} else if !strictBody(w, r, &struct{}{}) {
		return
	}
	raw, ok := strings.CutPrefix(r.Header.Get("Authorization"), "Bearer ")
	k := tokenHash(raw)
	a.mu.Lock()
	defer a.mu.Unlock()
	now := time.Now().UTC()
	a.gc(now)
	acc, found := a.accounts[k]
	if !ok || !found || !now.Before(acc.until) {
		http.Error(w, "account expired", 401)
		return
	}
	switch r.URL.Path {
	case "/mobile/v1/logout":
		delete(a.accounts, k)
		for key, p := range a.sessions {
			if p.account == k {
				delete(a.sessions, key)
			}
		}
		w.WriteHeader(204)
	case "/mobile/v1/grants":
		writeJSON(w, 200, map[string]any{"grants": a.grantList(acc.user, true, now)})
	case "/mobile/v1/select":
		g, exists := a.data.Grants[id]
		if !exists || g.Spec.User != acc.user || g.state(a.fl, now) != "active" {
			http.Error(w, "grant unavailable", 409)
			return
		}
		p := g.permission()
		if p.action == "sync" {
			if _, err := p.syncRequests(now); err != nil {
				http.Error(w, "sync list expired", 409)
				return
			}
		}
		for key, old := range a.sessions {
			if old.grantID != id {
				continue
			}
			if old.role == "technician" && len(old.pending) > 0 && now.Before(old.deadline) {
				http.Error(w, "upload pending receipts first", 409)
				return
			}
			if old.role == "technician" || old.account == k {
				delete(a.sessions, key)
			}
		}
		p.grantID, p.account = id, k
		if limits, ok := accessLimits[p.role]; ok && p.until.After(now.Add(limits.session)) {
			p.until = now.Add(limits.session)
		}
		if p.until.After(acc.until) {
			p.until = acc.until
		}
		token := rand.Text()
		a.sessions[tokenHash(token)] = p
		out := p.info()
		out["session"] = token
		writeJSON(w, 200, out)
	}
}
