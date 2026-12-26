package console

import (
	"mime"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
)

func TestIoTUI(t *testing.T) {
	mux := http.NewServeMux()
	registerIoTUI(mux)
	for path, contentType := range map[string]string{
		"/ops/":        "text/html",
		"/ops/ops.css": "text/css",
		"/ops/ops.js":  "text/javascript",
	} {
		w := httptest.NewRecorder()
		mux.ServeHTTP(w, httptest.NewRequest("GET", path, nil))
		mediaType, _, _ := mime.ParseMediaType(w.Header().Get("Content-Type"))
		if w.Code != 200 || w.Body.Len() == 0 || (mediaType != contentType && !(path == "/ops/ops.js" && mediaType == "application/javascript")) {
			t.Errorf("%s: got status %d, content type %q, size %d", path, w.Code, mediaType, w.Body.Len())
		}
		policy := w.Header().Get("Content-Security-Policy")
		for _, directive := range []string{"default-src 'none'", "connect-src 'self'", "frame-ancestors 'none'", "form-action 'none'"} {
			if !strings.Contains(policy, directive) {
				t.Errorf("%s missing %q", path, directive)
			}
		}
	}
	for _, tc := range []struct {
		method, path string
		status       int
	}{
		{"GET", "/ops", http.StatusMovedPermanently},
		{"GET", "/ops/index.html", http.StatusNotFound},
		{"GET", "/ops/other.js", http.StatusNotFound},
		{"GET", "/api/fleet", http.StatusNotFound},
		{"GET", "/iot/v1/grants", http.StatusNotFound},
		{"POST", "/ops/", http.StatusMethodNotAllowed},
	} {
		w := httptest.NewRecorder()
		mux.ServeHTTP(w, httptest.NewRequest(tc.method, tc.path, nil))
		if w.Code != tc.status {
			t.Errorf("%s %s: got status %d, want %d", tc.method, tc.path, w.Code, tc.status)
		}
	}
}
