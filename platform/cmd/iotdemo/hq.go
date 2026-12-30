package main

import (
	"bytes"
	"encoding/json"
	"flag"
	"fmt"
	"log"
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
	if out == nil {
		return nil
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

// hqAccess: ask, allow, open a door, command the building, take it back.
func hqAccess() {
	var schools []struct{ ID string }
	must(hqCall("GET", "/hq/v1/schools", "", &schools))
	school := "/hq/v1/schools/" + schools[0].ID
	l := locks()[0]
	open := fmt.Sprintf(`{"kind":"open","lock":"%s"}`, l.Lock)
	refused := func(when string) {
		if err := hqCall("POST", school+"/commands", open, nil); err == nil {
			log.Fatalf("FAIL console may open a door %s", when)
		}
	}
	refused("without access")
	must(hqCall("POST", school+"/access", `{"reason":"联调","hours":1,"scope":["open","building"]}`, nil))
	type status struct {
		Access *struct{ ID, State string }
	}
	var s status
	wait("the request reaches the school", 40*time.Second, func() (bool, string) {
		must(call("GET", "/iot/v1/hq", nil, &s))
		return s.Access != nil && s.Access.State == "pending", fmt.Sprintf("%+v", s.Access)
	})
	refused("before the school answered")
	must(call("POST", "/iot/v1/hq/access", map[string]any{"id": s.Access.ID, "allow": true, "hours": 1}, nil))
	run := func(what, body string) {
		var c struct {
			ID     string
			Result *struct {
				Status, Detail   string
				Confirmed, Total int
			}
		}
		wait(what, 45*time.Second, func() (bool, string) {
			if c.ID == "" { // the decision is on its way
				return false, fmt.Sprint(hqCall("POST", school+"/commands", body, &c))
			}
			must(hqCall("GET", "/hq/v1/commands/"+c.ID, "", &c))
			if c.Result != nil && c.Result.Status != "ok" {
				log.Fatalf("FAIL %s: %+v", what, *c.Result)
			}
			return c.Result != nil, "no result"
		})
	}
	run("console opens a door", open)
	run("console locks the building down", `{"kind":"building","building":"1","action":"lockdown"}`)
	run("console releases the building", `{"kind":"building","building":"1","action":"release"}`)
	must(call("DELETE", "/iot/v1/hq/access", nil, nil))
	time.Sleep(2 * time.Second)
	refused("after the school took the access back")
	log.Print("ok   no access, no door")
}
