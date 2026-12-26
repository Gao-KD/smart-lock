package console

import (
	"embed"
	"net/http"
)

// The operator page is public static content. Every data request still needs
// SL_OPS_TOKEN, which the browser keeps only for the lifetime of this page.
//
//go:embed web/iot/index.html web/iot/ops.css web/iot/ops.js
var iotUI embed.FS

func registerIoTUI(mux *http.ServeMux) {
	for path, name := range map[string]string{
		"/ops/{$}":     "index.html",
		"/ops/ops.css": "ops.css",
		"/ops/ops.js":  "ops.js",
	} {
		mux.HandleFunc("GET "+path, func(w http.ResponseWriter, r *http.Request) {
			w.Header().Set("Content-Security-Policy", "default-src 'none'; script-src 'self'; style-src 'self'; connect-src 'self'; base-uri 'none'; frame-ancestors 'none'; form-action 'none'")
			w.Header().Set("Referrer-Policy", "no-referrer")
			http.ServeFileFS(w, r, iotUI, "web/iot/"+name)
		})
	}
}
