package console

import (
	"context"
	"crypto/rand"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net/http"
	"net/url"
	"strconv"
	"strings"
	"time"

	"github.com/Gao-KD/smart-lock/platform/internal/store"
)

// WeChat login. It only answers "which user number is this phone". What the
// person may open comes from the permissions somebody else stored for that
// number, never from the phone or from being logged in.
//
// A new account proves nothing about its owner, so the first login shows a
// short code. An operator checks the person and binds the code to a number.

type WeChatConfig struct {
	AppID, Secret string
	transport     http.RoundTripper // replaced by tests
}

type bindingCode struct {
	identity [32]byte
	until    time.Time
}

type account struct {
	user  uint32
	until time.Time
}

const (
	accountTTL  = 12 * time.Hour
	bindingTTL  = 5 * time.Minute
	maxBindings = 10000 // codes shown and not used yet
)

func (wx WeChatConfig) check(st *store.Store) error {
	if (wx.AppID == "") != (wx.Secret == "") || strings.TrimSpace(wx.AppID) != wx.AppID || strings.TrimSpace(wx.Secret) != wx.Secret {
		return errors.New("set both SL_WX_APPID and SL_WX_SECRET, without spaces")
	}
	if wx.AppID == "" {
		return nil
	}
	bs, err := st.Bindings()
	for _, b := range bs {
		if b.AppID != wx.AppID {
			return fmt.Errorf("SL_WX_APPID differs from the one user %d was bound with; the same person has another identity there", b.User)
		}
	}
	return err
}

// identify trades the login code for the person's identity. The URL contains
// the app secret: never log it or the transport error, never follow redirects.
func (wx WeChatConfig) identify(ctx context.Context, code string) ([32]byte, int) {
	q := url.Values{"appid": {wx.AppID}, "secret": {wx.Secret}, "js_code": {code}, "grant_type": {"authorization_code"}}
	req, err := http.NewRequestWithContext(ctx, "GET", "https://api.weixin.qq.com/sns/jscode2session?"+q.Encode(), nil)
	if err != nil {
		return [32]byte{}, 503
	}
	client := http.Client{Timeout: 6 * time.Second, Transport: wx.transport, CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }}
	resp, err := client.Do(req)
	if err != nil {
		log.Print("wechat: api.weixin.qq.com does not answer")
		return [32]byte{}, 503
	}
	defer resp.Body.Close()
	var result struct {
		OpenID string `json:"openid"`
		Error  int    `json:"errcode"`
	}
	if resp.StatusCode != 200 || json.NewDecoder(io.LimitReader(resp.Body, 8192)).Decode(&result) != nil {
		log.Printf("wechat: unexpected answer, status %d", resp.StatusCode)
		return [32]byte{}, 503
	}
	switch {
	case result.Error == 40029 || result.Error == 40163: // invalid or used code
		return [32]byte{}, 401
	case result.Error == 45011:
		return [32]byte{}, 429
	case result.Error != 0 || result.OpenID == "":
		log.Printf("wechat: login refused, errcode %d", result.Error) // 40013, 40125: AppID or secret wrong
		return [32]byte{}, 503
	}
	return tokenHash(wx.AppID + "\x00" + result.OpenID), 200
}

func (a *iotAPI) login(w http.ResponseWriter, r *http.Request) {
	var b struct {
		Code string `json:"code"`
	}
	if !strictBody(w, r, &b) {
		return
	}
	if a.wx.AppID == "" {
		http.Error(w, "WeChat login not configured", 501)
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
	// Under a.mu, as is unbind: no login slips in while a binding is removed.
	user, err := a.st.BoundUser(identity[:])
	if err != nil {
		reply(w, nil, err)
		return
	}
	if user != 0 {
		token := rand.Text()
		acc := account{user: user, until: now.Add(accountTTL)}
		a.accounts[tokenHash(token)] = acc
		writeJSON(w, 200, map[string]any{"account": token, "user_id": user, "valid_to": acc.until})
		return
	}
	for k, c := range a.codes { // a new code replaces the earlier one
		if c.identity == identity {
			delete(a.codes, k)
		}
	}
	if len(a.codes) >= maxBindings {
		http.Error(w, "too many pending bindings", 429)
		return
	}
	code := rand.Text()[:12]
	until := now.Add(bindingTTL)
	a.codes[tokenHash(code)] = bindingCode{identity, until}
	writeJSON(w, 200, map[string]any{"binding_code": code, "expires_at": until})
}

func (a *iotAPI) bindingList(w http.ResponseWriter, _ *http.Request) {
	type row struct {
		User    uint32    `json:"user_id"`
		BoundAt time.Time `json:"bound_at"`
		BoundBy string    `json:"bound_by"`
	}
	bs, err := a.st.Bindings()
	rows := []row{}
	for _, b := range bs {
		rows = append(rows, row{b.User, b.BoundAt, b.BoundBy})
	}
	reply(w, map[string]any{"wechat_enabled": a.wx.AppID != "", "bindings": rows}, err)
}

func (a *iotAPI) bind(w http.ResponseWriter, r *http.Request) {
	var b struct {
		User uint32 `json:"user_id"`
		Code string `json:"binding_code"`
	}
	if !strictBody(w, r, &b) {
		return
	}
	note(r, fmt.Sprintf("user %d", b.User))
	key := tokenHash(strings.ToUpper(strings.TrimSpace(b.Code)))
	a.mu.Lock()
	defer a.mu.Unlock()
	c, ok := a.codes[key]
	if b.User == 0 || !ok || !time.Now().Before(c.until) {
		http.Error(w, "invalid or expired binding code", 400)
		return
	}
	err := a.st.Bind(store.Binding{User: b.User, AppID: a.wx.AppID, Identity: c.identity[:], BoundBy: caller(r).Name})
	switch {
	case errors.Is(err, store.ErrBound):
		http.Error(w, err.Error(), 409)
	case err != nil:
		reply(w, nil, err)
	default:
		delete(a.codes, key)
		writeJSON(w, 201, map[string]any{"user_id": b.User})
	}
}

// unbind logs the person out everywhere. Their permissions stay: whether they
// may still open the door is another question than which phone they use.
func (a *iotAPI) unbind(w http.ResponseWriter, r *http.Request) {
	id, err := strconv.ParseUint(r.PathValue("user"), 10, 32)
	if err != nil || id == 0 {
		http.Error(w, "invalid user", 400)
		return
	}
	a.mu.Lock()
	defer a.mu.Unlock()
	found, err := a.st.Unbind(uint32(id))
	switch {
	case err != nil:
		reply(w, nil, err)
	case !found:
		http.NotFound(w, r)
	default:
		for k, acc := range a.accounts {
			if acc.user == uint32(id) {
				a.dropAccount(k)
			}
		}
		w.WriteHeader(204)
	}
}
