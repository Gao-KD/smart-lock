// Command bledemo checks the BLE edition end to end against a running
// scripts/blesim.sh (platform + BLE gateways + blesim virtual locks):
//
//	go run ./cmd/bledemo -api http://localhost:8080 -blesim 127.0.0.1:9400 all
//
// Scenarios (docs/ble/protocol.md section 9):
//
//	connect   every lock connects to its primary gateway and authenticates
//	bulk      every room gets its card: one batch, per-gateway parallel
//	peak      class change: most students open their doors at once (local,
//	          no gateway) while the dorm keeper sends remote unlocks
//	failover  a gateway loses power: its locks move to their backup gateway
//	          and remote unlocks still arrive; the gateway comes back
//	shadow    one lock is shadowed for 10 s: link drops, door still opens,
//	          the record arrives after the reconnect
package main

import (
	"bytes"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"strings"
	"time"
)

var (
	api    string
	simCtl string
	perGW  int
)

type scenario struct {
	name, title string
	run         func() error
}

var scenarios = []scenario{
	{"connect", "全部门锁连上主网关并完成鉴权", scConnect},
	{"bulk", "整栋楼批量发卡（每台网关并行下发）", scBulk},
	{"peak", "上下课高峰：大量本地开门 + 远程开门并发", scPeak},
	{"failover", "网关断电：门锁切到备用网关，远程开门照常", scFailover},
	{"shadow", "单把锁信号遮挡：断开、本地开门、重连补传", scShadow},
	{"phone", "手机蓝牙钥匙：与网关连接同时在线，挑战应答防重放", scPhone},
}

func main() {
	flag.StringVar(&api, "api", "http://localhost:8080", "platform address")
	flag.StringVar(&simCtl, "blesim", "127.0.0.1:9400", "blesim control address")
	flag.IntVar(&perGW, "locks-per-gw", 20, "rooms per gateway segment (as given to blesim.sh)")
	flag.Parse()
	names := flag.Args()
	if len(names) == 0 || names[0] == "all" {
		names = nil
		for _, s := range scenarios {
			names = append(names, s.name)
		}
	}
	failed := 0
	for _, n := range names {
		var sc *scenario
		for i := range scenarios {
			if scenarios[i].name == n {
				sc = &scenarios[i]
			}
		}
		if sc == nil {
			fmt.Printf("unknown scenario %q\n", n)
			os.Exit(2)
		}
		fmt.Printf("\n=== %s: %s ===\n", sc.name, sc.title)
		start := time.Now()
		if err := sc.run(); err != nil {
			failed++
			fmt.Printf("FAIL %s: %v\n", sc.name, err)
		} else {
			fmt.Printf("PASS %s (%.1f s)\n", sc.name, time.Since(start).Seconds())
		}
	}
	if failed > 0 {
		os.Exit(1)
	}
}

// ---- helpers ----

func ctl(cmd string) (string, error) {
	c, err := net.Dial("udp", simCtl)
	if err != nil {
		return "", err
	}
	defer c.Close()
	_ = c.SetDeadline(time.Now().Add(2 * time.Second))
	if _, err := c.Write([]byte(cmd)); err != nil {
		return "", err
	}
	buf := make([]byte, 4096)
	n, err := c.Read(buf)
	if err != nil {
		return "", err
	}
	return string(buf[:n]), nil
}

type simStats struct {
	Locks, Gateways, Ready, OnBackup, Advertising, QueuedRecords int
	Connects, Disconnects, Takeovers, DoorOpens                  int
}

func stats() (simStats, error) {
	s, err := ctl("stats")
	if err != nil {
		return simStats{}, err
	}
	var raw map[string]int
	if err := json.Unmarshal([]byte(s), &raw); err != nil {
		return simStats{}, fmt.Errorf("stats %q: %w", s, err)
	}
	return simStats{Locks: raw["locks"], Gateways: raw["gateways"], Ready: raw["ready"], OnBackup: raw["on_backup"],
		Advertising: raw["advertising"], QueuedRecords: raw["queued_records"], Connects: raw["connects"],
		Disconnects: raw["disconnects"], Takeovers: raw["takeovers"], DoorOpens: raw["door_opens"]}, nil
}

type roomState struct {
	Ready     bool   `json:"ready"`
	Gateway   string `json:"gateway"`
	Role      int    `json:"role"`
	LockState int    `json:"lock_state"`
	Queued    int    `json:"queued"`
}

func room(r string) (roomState, error) {
	s, err := ctl("state " + r)
	if err != nil {
		return roomState{}, err
	}
	var st roomState
	err = json.Unmarshal([]byte(s), &st)
	return st, err
}

func post(path string, body any, out any) error {
	var rd io.Reader
	if body != nil {
		b, _ := json.Marshal(body)
		rd = bytes.NewReader(b)
	}
	resp, err := http.Post(api+path, "application/json", rd)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	b, _ := io.ReadAll(resp.Body)
	if resp.StatusCode >= 300 {
		return fmt.Errorf("POST %s: %s %s", path, resp.Status, strings.TrimSpace(string(b)))
	}
	if out != nil {
		return json.Unmarshal(b, out)
	}
	return nil
}

func get(path string, out any) error {
	resp, err := http.Get(api + path)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	if resp.StatusCode >= 300 {
		return fmt.Errorf("GET %s: %s", path, resp.Status)
	}
	return json.NewDecoder(resp.Body).Decode(out)
}

type record struct {
	Status     string    `json:"status"`
	Result     string    `json:"result"`
	Gateway    string    `json:"gateway"`
	Reason     string    `json:"reason"`
	Resends    int       `json:"resends"`
	QueuedAt   time.Time `json:"queued_at"`
	ExecutedAt time.Time `json:"executed_at"`
}

// latency is the platform-side time from queueing to the lock's result.
func (r record) latency() time.Duration { return r.ExecutedAt.Sub(r.QueuedAt) }

func unlock(r string) (uint32, error) {
	var resp struct {
		MsgID uint32 `json:"msg_id"`
	}
	err := post("/api/locks/"+r+"/unlock", map[string]any{"duration_s": 3}, &resp)
	return resp.MsgID, err
}

// waitExecuted waits until a command has the lock's result.
func waitExecuted(id uint32, timeout time.Duration) (record, time.Duration, error) {
	start := time.Now()
	var rec record
	for time.Since(start) < timeout {
		if err := get(fmt.Sprintf("/api/commands/%d", id), &rec); err == nil && rec.Status == "executed" {
			return rec, time.Since(start), nil
		}
		time.Sleep(50 * time.Millisecond)
	}
	return rec, time.Since(start), fmt.Errorf("command %d not executed after %s (status %s, %s)", id, timeout, rec.Status, rec.Reason)
}

func waitFor(what string, timeout time.Duration, cond func() (bool, error)) error {
	start := time.Now()
	for {
		ok, err := cond()
		if err == nil && ok {
			fmt.Printf("  %s: %.1f s\n", what, time.Since(start).Seconds())
			return nil
		}
		if time.Since(start) > timeout {
			if err != nil {
				return fmt.Errorf("%s: %v", what, err)
			}
			return fmt.Errorf("%s: not after %s", what, timeout)
		}
		time.Sleep(200 * time.Millisecond)
	}
}

// ---- scenarios ----

func scConnect() error {
	return waitFor("all locks connected and authenticated", 60*time.Second, func() (bool, error) {
		s, err := stats()
		if err == nil {
			fmt.Printf("    ready %d / %d\r", s.Ready, s.Locks)
		}
		return err == nil && s.Ready == s.Locks && s.Locks > 0, err
	})
}

type jobProgress struct {
	Done       bool  `json:"done"`
	LocksDone  int   `json:"locks_done"`
	LocksTotal int   `json:"locks_total"`
	ElapsedMs  int64 `json:"elapsed_ms"`
	P50Ms      int64 `json:"p50_ms"`
	P99Ms      int64 `json:"p99_ms"`
}

func scBulk() error {
	var resp struct {
		Job   uint64 `json:"job"`
		Locks int    `json:"count"`
	}
	if err := post("/api/buildings/1/issue-cards", nil, &resp); err != nil {
		return err
	}
	var p jobProgress
	err := waitFor(fmt.Sprintf("%d cards executed", resp.Locks), 30*time.Second, func() (bool, error) {
		err := get(fmt.Sprintf("/api/jobs/%d", resp.Job), &p)
		return err == nil && p.LocksDone == resp.Locks, err
	})
	if err != nil {
		return fmt.Errorf("%v (done %d / %d)", err, p.LocksDone, resp.Locks)
	}
	fmt.Printf("  per lock: P50 %d ms, P99 %d ms, last %d ms\n", p.P50Ms, p.P99Ms, p.ElapsedMs)
	if p.P99Ms > 3000 {
		return fmt.Errorf("P99 %d ms above 3 s", p.P99Ms)
	}
	return nil
}

func scPeak() error {
	before, err := stats()
	if err != nil {
		return err
	}
	// 80 % of the rooms open within 5 s, and the keeper sends 20 remote
	// unlocks in the middle of it.
	r, err := ctl("peak 5 80")
	if err != nil {
		return err
	}
	fmt.Printf("  blesim: %s\n", r)
	time.Sleep(2 * time.Second)
	var ids []uint32
	for f := 1; f <= 2; f++ {
		for rm := 1; rm <= 10; rm++ {
			id, err := unlock(fmt.Sprintf("%d%02d", f, rm))
			if err != nil {
				return err
			}
			ids = append(ids, id)
		}
	}
	var worst time.Duration
	for _, id := range ids {
		rec, _, err := waitExecuted(id, 10*time.Second)
		if err != nil {
			return err
		}
		if rec.Result != "OK" {
			return fmt.Errorf("remote unlock %d: %s", id, rec.Result)
		}
		worst = max(worst, rec.latency())
	}
	fmt.Printf("  20 remote unlocks during the peak: all OK, slowest %d ms from queue to lock result\n", worst.Milliseconds())
	time.Sleep(5 * time.Second)
	after, err := stats()
	if err != nil {
		return err
	}
	opened := after.DoorOpens - before.DoorOpens
	fmt.Printf("  local door opens: %d (every one checked in the lock, no gateway involved)\n", opened)
	if opened == 0 {
		return fmt.Errorf("no door opened")
	}
	if after.Disconnects != before.Disconnects {
		return fmt.Errorf("%d links dropped during the peak", after.Disconnects-before.Disconnects)
	}
	return waitFor("all access records uploaded", 20*time.Second, func() (bool, error) {
		s, err := stats()
		return err == nil && s.QueuedRecords == 0, err
	})
}

func scFailover() error {
	// gateway 1 serves rooms 101..1(perGW); room 101 has gateway 1 as primary.
	st, err := room("101")
	if err != nil {
		return err
	}
	if !st.Ready || st.Role != 1 {
		return fmt.Errorf("room 101 not on its primary: %+v", st)
	}
	before, _ := stats()
	if _, err := ctl("gw 1 off"); err != nil {
		return err
	}
	fmt.Println("  gateway gw-1-1 powered off")
	// Supervision timeout (6 s) + primary window (60 s) + connect.
	err = waitFor("room 101 connected through its backup gateway", 100*time.Second, func() (bool, error) {
		st, err := room("101")
		return err == nil && st.Ready && st.Role == 2, err
	})
	if err != nil {
		return err
	}
	// every lock of the dead gateway (rooms 101..1xx of its segment) is
	// picked up by one of its two backups
	want := before.OnBackup + perGW
	err = waitFor(fmt.Sprintf("all %d locks of gw-1-1 on their backups", perGW), 30*time.Second, func() (bool, error) {
		s, err := stats()
		return err == nil && s.OnBackup >= want, err
	})
	if err != nil {
		return err
	}
	s, _ := stats()
	fmt.Printf("  locks on backup gateways: %d (takeovers %d), ready %d / %d\n", s.OnBackup, s.Takeovers-before.Takeovers, s.Ready, s.Locks)
	id, err := unlock("101")
	if err != nil {
		return err
	}
	rec, _, err := waitExecuted(id, 15*time.Second)
	if err != nil {
		return err
	}
	fmt.Printf("  remote unlock to room 101 via %s: %s in %d ms\n", rec.Gateway, rec.Result, rec.latency().Milliseconds())
	if rec.Gateway == "gw-1-1" {
		return fmt.Errorf("command still routed to the dead gateway")
	}
	if _, err := ctl("gw 1 on"); err != nil {
		return err
	}
	fmt.Println("  gateway gw-1-1 back (locks return to it after 30 min idle on the backup)")
	return nil
}

func scShadow() error {
	if _, err := ctl("block 205 10"); err != nil {
		return err
	}
	err := waitFor("room 205 link dropped after the supervision timeout", 12*time.Second, func() (bool, error) {
		st, err := room("205")
		return err == nil && !st.Ready, err
	})
	if err != nil {
		return err
	}
	if _, err := ctl("card 205"); err != nil {
		return err
	}
	st, _ := room("205")
	fmt.Printf("  card at room 205 while offline: lock state %d, %d record(s) waiting in the lock\n", st.LockState, st.Queued)
	if st.Queued == 0 {
		return fmt.Errorf("record not kept in the lock")
	}
	return waitFor("room 205 reconnected and its record uploaded", 30*time.Second, func() (bool, error) {
		st, err := room("205")
		return err == nil && st.Ready && st.Queued == 0, err
	})
}

type phoneRes struct {
	Result       int  `json:"result"`
	ResultMACOK  bool `json:"result_mac_ok"`
	LockState    int  `json:"lock_state"`
	GatewayReady bool `json:"gateway_ready"`
}

func phone(r, mode string) (phoneRes, error) {
	var p phoneRes
	s, err := ctl(strings.TrimSpace("phone " + r + " " + mode))
	if err != nil {
		return p, err
	}
	if err := json.Unmarshal([]byte(s), &p); err != nil {
		return p, fmt.Errorf("blesim: %s", s)
	}
	return p, nil
}

func scPhone() error {
	const r = "103"
	st, err := room(r)
	if err != nil {
		return err
	}
	if !st.Ready {
		return fmt.Errorf("room %s not connected to its gateway", r)
	}
	before, _ := stats()
	p, err := phone(r, "")
	if err != nil {
		return err
	}
	fmt.Printf("  phone token at room %s: result %d, receipt verified %v, lock state %d, gateway link up %v\n",
		r, p.Result, p.ResultMACOK, p.LockState, p.GatewayReady)
	if p.Result != 0 || !p.ResultMACOK || p.LockState != 1 || !p.GatewayReady {
		return fmt.Errorf("phone key did not open next to the gateway link: %+v", p)
	}
	for _, c := range []struct {
		mode string
		want int
		what string
	}{{"wrong", 3, "wrong key / replayed OPEN"}, {"expired", 1, "expired token"}} {
		time.Sleep(1500 * time.Millisecond) // the lock drops each phone after its RESULT
		p, err := phone(r, c.mode)
		if err != nil {
			return err
		}
		if p.Result != c.want {
			return fmt.Errorf("%s: result %d, want %d", c.what, p.Result, c.want)
		}
		fmt.Printf("  %s: refused (result %d)\n", c.what, p.Result)
	}
	after, _ := stats()
	if after.Disconnects != before.Disconnects {
		return fmt.Errorf("gateway links dropped during phone use")
	}
	return waitFor("phone access records reached the platform", 10*time.Second, func() (bool, error) {
		s, err := room(r)
		return err == nil && s.Queued == 0, err
	})
}
