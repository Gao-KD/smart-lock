package main

import (
	"bytes"
	"encoding/json"
	"flag"
	"fmt"
	"net/http"
	"os"
	"time"
)

var hqURL = flag.String("hq", "http://127.0.0.1:8090", "head office console")

func hqCall(method, path, body string, out any) error {
	req, err := http.NewRequest(method, *hqURL+path, bytes.NewReader([]byte(body)))
	if err != nil {
		return err
	}
	req.Header.Set("Authorization", "Bearer "+os.Getenv("SL_HQ_TOKEN"))
	res, err := http.DefaultClient.Do(req)
	if err != nil {
		return err
	}
	defer res.Body.Close()
	if res.StatusCode >= 300 {
		return fmt.Errorf("%s %s: %s", method, path, res.Status)
	}
	return json.NewDecoder(res.Body).Decode(out)
}

// hqAdd prints the access code of a new school, for the script.
func hqAdd() {
	var s struct{ Code string }
	must(hqCall("POST", "/hq/v1/schools", `{"name":"联调学校"}`, &s))
	fmt.Println(s.Code)
}

// hqCheck: the console shows what the school itself shows, also after the
// platform was killed.
func hqCheck() {
	wait("console shows the school", 90*time.Second, func() (bool, string) {
		on := 0
		ls := locks()
		for _, l := range ls {
			if l.State == "bound" && l.Online {
				on++
			}
		}
		var v []struct {
			Link                              string
			Locks, Offline, Waiting, Gateways int
			FW                                map[string]int
		}
		if err := hqCall("GET", "/hq/v1/schools", "", &v); err != nil || len(v) != 1 {
			return false, fmt.Sprint(v, err)
		}
		s := v[0]
		return s.Link == "online" && s.Locks == len(ls) && s.Locks-s.Offline-s.Waiting == on && s.Gateways > 0 && s.FW[""] == 0,
			fmt.Sprintf("%+v, school: %d of %d online", s, on, len(ls))
	})
}
