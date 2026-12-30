// Command iotdemo drives a platform in -iot mode against the BLE simulator
// through the same HTTP API that a dormitory platform uses. It is started by
// scripts/iot-e2e.sh, which also restarts the platform between the steps.
//
//	iotdemo setup      import the simulated devices, install and bind them
//	iotdemo bulk       four cards for every room, then the same request again
//	iotdemo remote     remote unlock of many doors, whole-building commands
//	iotdemo offline    a gateway fails: the backup takes over
//	iotdemo queue      submit while a room is out of reach (platform is then killed)
//	iotdemo hq-add     create the school in the head office console, print its access code
//	iotdemo hq-check   the console shows the same locks as the school
//	iotdemo hq-access  the console opens a door, but only while the school allows it
//	iotdemo queue-done after the restart: everything arrives, history is complete
package main

import (
	"bytes"
	"encoding/hex"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"slices"
	"strings"
	"sync"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/simnet"
	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
)

var (
	base      = flag.String("url", "http://127.0.0.1:8080", "platform")
	ctrl      = flag.String("ctrl", "127.0.0.1:9400", "blesim control address")
	importKey = flag.String("import-key", "", "platform import key (setup)")
	floors    = flag.Int("floors", 4, "layout: floors")
	rooms     = flag.Int("rooms", 26, "layout: rooms per floor")
	perGW     = flag.Int("locks-per-gw", 13, "layout: rooms per gateway")
	layout    simnet.Layout
)

const building = "1"

func call(method, path string, body, out any, header ...string) error {
	var rd io.Reader
	switch b := body.(type) {
	case nil:
	case []byte:
		rd = bytes.NewReader(b)
	default:
		data, err := json.Marshal(b)
		if err != nil {
			return err
		}
		rd = bytes.NewReader(data)
	}
	req, err := http.NewRequest(method, *base+path, rd)
	if err != nil {
		return err
	}
	token := os.Getenv("SL_IOT_TOKEN") // what an integrating system holds
	if strings.HasPrefix(path, "/api/") || strings.HasPrefix(path, "/iot/v1/hq") {
		token = os.Getenv("SL_OPS_TOKEN")
	}
	req.Header.Set("Authorization", "Bearer "+token)
	if len(header) > 0 {
		req.Header.Set("Idempotency-Key", header[0])
	}
	res, err := http.DefaultClient.Do(req)
	if err != nil {
		return err
	}
	defer res.Body.Close()
	data, err := io.ReadAll(res.Body)
	if err != nil {
		return err
	}
	if res.StatusCode >= 300 {
		return fmt.Errorf("%s %s: %d %s", method, path, res.StatusCode, bytes.TrimSpace(data))
	}
	if out == nil {
		return nil
	}
	return json.Unmarshal(data, out)
}

func must(err error) {
	if err != nil {
		log.Fatal(err)
	}
}

func sim(cmd string) string {
	c, err := net.Dial("udp", *ctrl)
	must(err)
	defer c.Close()
	must(c.SetDeadline(time.Now().Add(3 * time.Second)))
	_, err = c.Write([]byte(cmd))
	must(err)
	b := make([]byte, 2048)
	n, err := c.Read(b)
	must(err)
	if strings.HasPrefix(string(b[:n]), "ERR") {
		log.Fatalf("blesim %q: %s", cmd, b[:n])
	}
	return string(b[:n])
}

func eachRoom(f func(floor, room int)) {
	for fl := 1; fl <= *floors; fl++ {
		for r := 1; r <= *rooms; r++ {
			f(fl, r)
		}
	}
}

type lockView struct {
	Lock    string `json:"lock"`
	Room    string `json:"room"`
	State   string `json:"state"`
	Online  bool   `json:"online"`
	Gateway string `json:"gateway"`
	Pending int    `json:"pending_changes"`
}

func locks() (out []lockView) {
	must(call("GET", "/iot/v1/locks", nil, &out))
	return out
}

// wait polls until ok, and reports how long it took.
func wait(what string, limit time.Duration, ok func() (bool, string)) time.Duration {
	start := time.Now()
	for {
		done, state := ok()
		if done {
			d := time.Since(start)
			log.Printf("ok   %s (%.1f s)", what, d.Seconds())
			return d
		}
		if time.Since(start) > limit {
			log.Fatalf("FAIL %s: %s after %v", what, state, limit)
		}
		time.Sleep(200 * time.Millisecond)
	}
}

func setup() {
	priv, err := fleet.LoadImportKey(*importKey)
	must(err)
	var csv strings.Builder
	csv.WriteString("kind,eui,model,hw,fw,id,tenant,ble_addr,addr_type,batch,created_at,secret\n")
	row := func(kind fleet.Kind, eui uint64, id, addr, addrType string, keys map[string]string) {
		plain, _ := json.Marshal(keys)
		e := fmt.Sprintf("%016x", eui)
		s, err := fleet.SealSecret(priv.PublicKey(), kind, e, plain)
		must(err)
		fmt.Fprintf(&csv, "%s,%s,SIM,A,1.0.0,%s,school-e2e,%s,%s,sim,2026-01-01T00:00:00Z,%s\n", kind, e, id, addr, addrType, s)
	}
	key := func(tag byte, eui uint64) string { return hex.EncodeToString(simnet.Key(tag, eui)) }
	gws := *floors * layout.BLEGatewaysPerFloor()
	for i := 1; i <= gws; i++ {
		e := simnet.GatewayEUI(1, i)
		a := simnet.BLEAddr(e)
		slices.Reverse(a[:]) // written most significant byte first
		row(fleet.KindGateway, e, simnet.GatewayID(1, i), hex.EncodeToString(a[:]), "public",
			map[string]string{"k_wrap": key(simnet.TagGwWrap, e), "mqtt_pass": "unused"})
	}
	eachRoom(func(f, r int) {
		e := simnet.LockEUI(1, f, r)
		row(fleet.KindLock, e, "", "", "", map[string]string{"k_link": key(simnet.TagLink, e), "k_app": key(simnet.TagApp, e)})
	})
	var rep fleet.ImportReport
	must(call("POST", "/api/fleet/import", []byte(csv.String()), &rep))
	if len(rep.Errors) > 0 {
		log.Fatalf("import: %+v", rep)
	}
	log.Printf("ok   imported %d devices", rep.Added)
	for i := 1; i <= gws; i++ {
		must(call("POST", "/api/fleet/install", map[string]any{"code": fmt.Sprintf("%016x", simnet.GatewayEUI(1, i)), "building": building,
			"floor": (i-1)/layout.BLEGatewaysPerFloor() + 1, "position": (i-1)%layout.BLEGatewaysPerFloor() + 1}, nil))
	}
	eachRoom(func(f, r int) {
		e := fmt.Sprintf("%016x", simnet.LockEUI(1, f, r))
		must(call("POST", "/api/fleet/install", map[string]any{"code": e, "building": building, "floor": f, "room": simnet.RoomName(f, r)}, nil))
		// The simulated radio only knows two gateways for each lock.
		must(call("POST", "/api/fleet/assign", map[string]any{"lock": e, "primary": simnet.GatewayID(1, layout.BLEPrimary(f, r)),
			"backup": simnet.GatewayID(1, layout.BLEBackup(f, r))}, nil))
	})
	allOnline(2 * time.Minute)
}

func allOnline(limit time.Duration) {
	wait("all locks bound and online", limit, func() (bool, string) {
		n := 0
		ls := locks()
		for _, l := range ls {
			if l.State == "bound" && l.Online {
				n++
			}
		}
		return n == len(ls) && n > 0, fmt.Sprintf("%d of %d", n, len(ls))
	})
}

type item map[string]any

func cards(perRoom, series int, until time.Time) (out []item) {
	eachRoom(func(f, r int) {
		for i := 1; i <= perRoom; i++ {
			user := f*10000 + r*100 + i
			out = append(out, item{"building": building, "room": simnet.RoomName(f, r), "action": "grant", "user_id": user,
				"kind": "card", "uid": fmt.Sprintf("%02x%06x", series, user), "valid_to": until})
		}
	})
	return out
}

type job struct {
	ID     uint64         `json:"job_id"`
	Total  int            `json:"total"`
	Counts map[string]int `json:"counts"`
	Done   bool           `json:"done"`
	OK     bool           `json:"ok"`
}

func submit(items []item, number string) uint64 {
	var j job
	must(call("POST", "/iot/v1/access", map[string]any{"items": items}, &j, number))
	return j.ID
}

func status(id uint64) (j job) {
	must(call("GET", fmt.Sprintf("/iot/v1/jobs/%d", id), nil, &j))
	return j
}

func waitJob(what string, id uint64, limit time.Duration) time.Duration {
	return wait(what, limit, func() (bool, string) {
		j := status(id)
		if j.Done && !j.OK {
			log.Fatalf("FAIL %s: %+v", what, j)
		}
		return j.OK, fmt.Sprint(j.Counts)
	})
}

func bulk() {
	items := cards(4, 0x11, time.Now().Add(200*24*time.Hour).UTC().Truncate(time.Second))
	start := time.Now()
	id := submit(items, "e2e-bulk")
	log.Printf("ok   %d changes accepted in %d ms", len(items), time.Since(start).Milliseconds())
	d := waitJob(fmt.Sprintf("%d cards confirmed by %d locks", len(items), *floors**rooms), id, 5*time.Minute)
	log.Printf("     %.0f confirmations per second", float64(len(items))/d.Seconds())
	if again := submit(items, "e2e-bulk"); again != id {
		log.Fatalf("FAIL the repeated request became job %d, not %d", again, id)
	}
	log.Print("ok   the repeated request changed nothing")
}

func remoteOpenings() (n int) {
	for _, e := range events() {
		if e.Type == "access" && e.Kind == "remote" && e.Result == "OK" {
			n++
		}
	}
	return n
}

func remote() {
	ls := locks()
	before := remoteOpenings()
	took := make([]time.Duration, len(ls))
	var wg sync.WaitGroup
	for i, l := range ls {
		wg.Add(1)
		go func() {
			defer wg.Done()
			start := time.Now()
			var m struct {
				ID uint32 `json:"msg_id"`
			}
			must(call("POST", "/iot/v1/locks/"+l.Lock+"/unlock", map[string]any{"user_id": 7}, &m))
			for time.Since(start) < 30*time.Second {
				var r struct{ Status, Result string }
				must(call("GET", fmt.Sprintf("/iot/v1/commands/%d", m.ID), nil, &r))
				if r.Status == "executed" && r.Result == "OK" {
					took[i] = time.Since(start)
					return
				}
				if r.Status == "failed" || r.Status == "expired" || r.Status == "executed" {
					log.Fatalf("FAIL unlock %s: %+v", l.Room, r)
				}
				time.Sleep(50 * time.Millisecond)
			}
			log.Fatalf("FAIL unlock %s: no answer", l.Room)
		}()
	}
	wg.Wait()
	slices.Sort(took)
	log.Printf("ok   %d doors opened at the same time: half within %.1f s, 95%% within %.1f s, all within %.1f s", len(took),
		took[len(took)/2].Seconds(), took[len(took)*95/100].Seconds(), took[len(took)-1].Seconds())

	// A command is reported as executed only once its record is stored.
	if n := remoteOpenings() - before; n != len(ls) {
		log.Fatalf("FAIL %d remote openings in the records, not %d", n, len(ls))
	}

	for _, action := range []string{"emergency-open", "release"} {
		var op struct {
			ID    uint64 `json:"operation_id"`
			Total int    `json:"total"`
		}
		must(call("POST", "/iot/v1/buildings/"+building+"/"+action, nil, &op))
		wait(fmt.Sprintf("building %s on %d locks", action, op.Total), 30*time.Second, func() (bool, string) {
			var s struct {
				Confirmed   int               `json:"confirmed"`
				Unconfirmed []json.RawMessage `json:"unconfirmed"`
			}
			must(call("GET", fmt.Sprintf("/iot/v1/operations/%d", op.ID), nil, &s))
			return s.Confirmed == op.Total, fmt.Sprintf("%d confirmed, waiting for %s", s.Confirmed, s.Unconfirmed)
		})
	}
}

func offline() {
	sim("gw 1 off")
	defer sim("gw 1 on")
	var items []item
	for r := 1; r <= *perGW; r++ {
		items = append(items, item{"building": building, "room": simnet.RoomName(1, r), "action": "revoke_user", "user_id": 10000 + r*100 + 1})
	}
	waitJob("gateway 1 lost power, revocations arrive through the backup", submit(items, "e2e-backup"), 3*time.Minute)
}

type event struct {
	Seq    uint64         `json:"seq"`
	Type   string         `json:"type"`
	Lock   string         `json:"lock"`
	Kind   string         `json:"kind"`
	Result string         `json:"result"`
	Detail map[string]any `json:"detail"`
}

func events() (all []event) {
	var after uint64
	for {
		var p struct {
			Events []event `json:"events"`
			Next   uint64  `json:"next"`
			More   bool    `json:"more"`
		}
		must(call("GET", fmt.Sprintf("/iot/v1/events?after=%d&limit=1000", after), nil, &p))
		all = append(all, p.Events...)
		if !p.More {
			return all
		}
		after = p.Next
	}
}

const farRoom = 5 // of the top floor

func queue() {
	room := simnet.RoomName(*floors, farRoom)
	sim("block " + room + " 40")
	lock := fmt.Sprintf("%016x", simnet.LockEUI(1, *floors, farRoom))
	wait("room "+room+" out of reach", 30*time.Second, func() (bool, string) {
		var l lockView
		must(call("GET", "/iot/v1/locks/"+lock, nil, &l))
		return !l.Online, "still online"
	})
	items := cards(1, 0x22, time.Now().Add(24*time.Hour).UTC().Truncate(time.Second))
	submit(items, "e2e-queue")
	sim("card " + room) // recorded by the lock, delivered later
	log.Print("ok   submitted, the platform is killed now")
}

func queueDone() {
	var js []job
	must(call("GET", "/iot/v1/jobs", nil, &js))
	if len(js) == 0 || js[0].Total != *floors**rooms {
		log.Fatalf("FAIL the job did not survive: %+v", js)
	}
	id := js[0].ID
	waitJob("all changes confirmed after the restart, also by the room that was out of reach", id, 3*time.Minute)
	lock := fmt.Sprintf("%016x", simnet.LockEUI(1, *floors, farRoom))
	wait("the opening during the outage is in the records", time.Minute, func() (bool, string) {
		for _, e := range events() {
			if e.Lock == lock && e.Type == "access" && e.Kind == "card" {
				return true, ""
			}
		}
		return false, "no such event"
	})
	done, last := 0, uint64(0)
	for _, e := range events() {
		if e.Seq != last+1 {
			log.Fatalf("FAIL events jump from %d to %d", last, e.Seq)
		}
		last = e.Seq
		if e.Type == "access_change" && e.Result == "ok" && e.Detail["job_id"] == float64(id) {
			done++
		}
	}
	if done != js[0].Total {
		log.Fatalf("FAIL %d results in the feed for %d changes", done, js[0].Total)
	}
	log.Printf("ok   %d events without a gap, one result for every change", last)
	allOnline(time.Minute)
}

func main() {
	log.SetFlags(log.Ltime)
	flag.Parse()
	layout = simnet.Layout{Building: 1, Floors: *floors, Rooms: *rooms, LocksPerGW: *perGW}
	steps := map[string]func(){"setup": setup, "bulk": bulk, "remote": remote, "offline": offline, "queue": queue, "queue-done": queueDone,
		"hq-add": hqAdd, "hq-check": hqCheck, "hq-access": hqAccess}
	for _, s := range flag.Args() {
		f := steps[s]
		if f == nil {
			log.Fatalf("unknown step %q", s)
		}
		log.Printf("== %s", s)
		f()
	}
}
