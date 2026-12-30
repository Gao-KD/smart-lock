// Command hq is the head office console over the platforms of many schools.
//
//	SL_HQ_TOKEN=... hq -data ~/.smartlock/hq -http 127.0.0.1:8090
//
// Put an HTTPS reverse proxy in front of it; the schools refuse plain HTTP.
package main

import (
	"context"
	"flag"
	"log"
	"net/http"
	"os"
	"time"

	"github.com/Gao-KD/smart-lock/platform/internal/hq"
)

func main() {
	addr := flag.String("http", "127.0.0.1:8090", "listen address")
	data := flag.String("data", "", "data directory (created if missing)")
	keep := flag.Int("keep-days", 180, "days to keep alarms (0 = forever)")
	flag.Parse()
	if *data == "" {
		log.Fatal("-data required")
	}
	if err := os.MkdirAll(*data, 0o700); err != nil {
		log.Fatal(err)
	}
	s, err := hq.Open(*data, os.Getenv("SL_HQ_TOKEN"))
	if err != nil {
		log.Fatal(err)
	}
	go s.Prune(context.Background(), time.Duration(*keep)*24*time.Hour)
	log.Printf("HTTP listener %s", *addr)
	srv := &http.Server{Addr: *addr, Handler: s, ReadHeaderTimeout: 5 * time.Second, ReadTimeout: 60 * time.Second, WriteTimeout: 60 * time.Second}
	log.Fatal(srv.ListenAndServe())
}
