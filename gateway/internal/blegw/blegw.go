// Package blegw is the gateway engine of the BLE edition (docs/ble/protocol.md):
// one gateway keeps a BLE connection to each of its 15–30 locks, authenticates
// every connection, carries platform commands down and lock records up, and
// tells the platform which locks are reachable through it right now.
//
// It replaces the 433 MHz runtime's slot scheduler with "one connection per
// lock": every connected lock can be written to at once, so a batch reaches
// all of them within one connection event (<= 1 s with latency 9 at 100 ms).
// The MQTT messages to and from the platform are the same JSON as the 433
// gateway (runtime.Batch, runtime.Ack, runtime.Uplink) plus up/link.
//
// Primary / backup: the platform tells each gateway which locks it serves and
// in which role. A primary connects to its lock whenever it hears it; a backup
// connects only when the lock's (authenticated) advertisement says "any",
// which the lock does after its primary has been gone for a minute.
//
// The link layer is SLP (K_link frames, frame counters, anti-replay); the
// end-to-end payloads stay sealed with K_app, the gateway cannot read them.
package blegw

import (
	"fmt"
	"log"
	"sort"
	"sync"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/ble"
	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/gateway/internal/runtime"
	"github.com/Gao-KD/smart-lock/gateway/internal/topics"
)

// EventKind is what the BLE controller reports.
type EventKind int

const (
	EvAdv           EventKind = iota // advertisement heard (Data = AD payload)
	EvConnected                      // link layer connection up
	EvConnectFailed                  // connection attempt failed / timed out in the controller
	EvDisconnected                   // supervision timeout or either side disconnected
	EvData                           // GATT notification from the lock (Data = one SLP frame)
)

// Event from the BLE controller. Locks are addressed by EUI: the controller
// driver maps BLE addresses to EUIs from the binding table.
type Event struct {
	Kind   EventKind
	EUI    uint64
	RSSI   int8
	Data   []byte
	Reason uint8
}

// Link is the BLE central controller: the NCP/HCI driver on hardware, a UDP
// link to the simulator (SimLink) in development.
type Link interface {
	Connect(eui uint64) error
	Disconnect(eui uint64) error
	Write(eui uint64, frame []byte) error // GATT write without response on the RX characteristic
	Events() <-chan Event
}

// Publisher sends JSON to the platform (MQTT QoS 1).
type Publisher interface {
	Publish(kind topics.Kind, v any, retained bool)
}

// LockConf is one lock this gateway serves.
type LockConf struct {
	EUI  uint64
	Role uint8 // ble.RolePrimary / ble.RoleBackup
}

type Config struct {
	Tenant string
	ID     string
	EUI    uint64
	// MaxConns: simultaneous BLE connections the controller supports
	// (EFR32BG24 / nRF52840 class: 20–32). Default 30.
	MaxConns       int
	ConnectTimeout time.Duration // default 3 s
	AuthTimeout    time.Duration // default 3 s (the lock gives up after 2 s)
	AckTimeout     time.Duration // per write, default 1.5 s (latency 9 => lock listens every 1 s)
	AckTimeoutLow  time.Duration // low-battery lock (latency 29, listens every 3 s), default 3.5 s
	MaxAttempts    int           // per command while connected, default 5
	// LinkDownFail: commands queued for a lock whose link has been down this
	// long fail with "link down" so the platform can park them and re-send
	// through whichever gateway the lock comes back on. Default 30 s.
	LinkDownFail time.Duration
	LinkKey      func(eui uint64) []byte
	GrpKey       []byte
	Locks        []LockConf
	Now          func() time.Time
}

// LinkMsg is published on up/link when a lock's connection comes up or goes down.
type LinkMsg struct {
	LockEUI runtime.HexEUI `json:"lock_eui"`
	State   string         `json:"state"` // up, down, unbound (install mode: heard, not connected)
	Role    string         `json:"role"`  // primary, backup
	RSSI    int8           `json:"rssi,omitempty"`
	Reason  string         `json:"reason,omitempty"`
	AtMs    int64          `json:"at_ms"`
}

// Status is published (retained) on up/status.
type Status struct {
	Gateway     string `json:"gateway"`
	Online      bool   `json:"online"`
	Radio       string `json:"radio"`
	Locks       int    `json:"locks"`
	OnlineLocks int    `json:"online_locks"`
	Pending     int    `json:"pending"`
	Connections int    `json:"connections"`
	MaxConns    int    `json:"max_conns"`
	AtMs        int64  `json:"at_ms"`
}

type connState int

const (
	stIdle connState = iota
	stConnecting
	stLinked // connected, not authenticated
	stReady
)

type groupJob struct {
	msgID   uint32
	pending int
	acked   int
}

type command struct {
	item     runtime.BatchItem
	group    *groupJob
	attempts int
	seq      uint8
	order    uint64
}

type lockState struct {
	conf     LockConf
	key      []byte
	st       connState
	since    time.Time // when st was entered
	down     time.Time // link down since (zero while ready or never up)
	rxValid  bool
	rxLast   uint32
	rssi     int8
	advAt    time.Time
	advFlags uint8
	advCtr   uint32
	retryAt  time.Time // after a failed connection attempt
	lowBatt  bool      // AUTH_REQ / advertisement said LOW_BATT: longer peripheral latency
	queue    []*command
	inflight *command
	deadline time.Time
	ota      *otaXfer // image block being relayed (ota.go)
}

// Manager is the gateway engine. All methods are safe for concurrent use.
type Manager struct {
	cfg  Config
	link Link
	pub  Publisher

	mu         sync.Mutex
	locks      map[uint64]*lockState
	connecting uint64
	seen       map[uint64]time.Time // unbound locks reported (install mode)
	fc         uint32
	seq        uint8
	order      uint64
	Stats      Stats
}

// Stats for logs and tests.
type Stats struct {
	Connects, AuthOK, AuthFail, Disconnects, Delivered, Retries, Failed, Uplinks, Rejected uint64
}

func New(cfg Config, link Link, pub Publisher) *Manager {
	if cfg.MaxConns <= 0 {
		cfg.MaxConns = 30
	}
	if cfg.ConnectTimeout <= 0 {
		cfg.ConnectTimeout = 3 * time.Second
	}
	if cfg.AuthTimeout <= 0 {
		cfg.AuthTimeout = 3 * time.Second
	}
	if cfg.AckTimeoutLow <= 0 {
		cfg.AckTimeoutLow = 3500 * time.Millisecond
	}
	if cfg.AckTimeout <= 0 {
		cfg.AckTimeout = 1500 * time.Millisecond
	}
	if cfg.MaxAttempts <= 0 {
		cfg.MaxAttempts = 5
	}
	if cfg.LinkDownFail <= 0 {
		cfg.LinkDownFail = 30 * time.Second
	}
	if cfg.Now == nil {
		cfg.Now = time.Now
	}
	m := &Manager{cfg: cfg, link: link, pub: pub, locks: make(map[uint64]*lockState),
		// Never reuse a frame counter across restarts (hardware persists
		// counter blocks like slp_txctr).
		fc: uint32(time.Now().Unix()-1_700_000_000) * 64}
	now := cfg.Now()
	for _, l := range cfg.Locks {
		// down = since boot: a lock that never shows up here (it is on its
		// other gateway) gets its commands handed back after LinkDownFail.
		m.locks[l.EUI] = &lockState{conf: l, key: cfg.LinkKey(l.EUI), down: now}
	}
	return m
}

func (m *Manager) nowMs() int64 { return m.cfg.Now().UnixMilli() }

// SetLocks replaces the served locks (down/gw from the platform): new ones
// are added, a changed role or key is taken over, and a lock no longer
// listed is disconnected and its queued commands are failed back to the
// platform. keys holds each lock's (unwrapped) K_link; grpKey and maxConns
// are kept when empty / 0.
func (m *Manager) SetLocks(locks []LockConf, keys map[uint64][]byte, grpKey []byte, maxConns int) {
	m.mu.Lock()
	defer m.mu.Unlock()
	now := m.cfg.Now()
	if len(grpKey) == 16 {
		m.cfg.GrpKey = grpKey
	}
	if maxConns > 0 {
		m.cfg.MaxConns = maxConns
	}
	keep := make(map[uint64]bool, len(locks))
	for _, l := range locks {
		k := keys[l.EUI]
		if len(k) != 16 {
			continue
		}
		keep[l.EUI] = true
		if st := m.locks[l.EUI]; st != nil {
			st.conf.Role = l.Role
			st.key = k
			continue
		}
		m.locks[l.EUI] = &lockState{conf: l, key: k, down: now}
	}
	for eui, st := range m.locks {
		if keep[eui] {
			continue
		}
		if st.st != stIdle {
			_ = m.link.Disconnect(eui)
		}
		if m.connecting == eui {
			m.connecting = 0
		}
		if st.inflight != nil {
			m.fail(st.inflight, "lock not bound to this gateway", now)
		}
		for _, c := range st.queue {
			m.fail(c, "lock not bound to this gateway", now)
		}
		delete(m.locks, eui)
	}
	m.cfg.Locks = locks
}

func roleName(r uint8) string {
	if r == ble.RoleBackup {
		return "backup"
	}
	return "primary"
}

// Run drives the manager until stop is closed.
func (m *Manager) Run(stop <-chan struct{}) {
	tick := time.NewTicker(100 * time.Millisecond)
	status := time.NewTicker(5 * time.Second)
	defer tick.Stop()
	defer status.Stop()
	m.PublishStatus(true)
	for {
		select {
		case <-stop:
			return
		case ev := <-m.link.Events():
			m.Handle(ev)
		case <-tick.C:
			m.Tick()
		case <-status.C:
			m.PublishStatus(true)
		}
	}
}

// ---- platform side ----

// HandleBatch queues a command batch from down/cmd.
func (m *Manager) HandleBatch(b runtime.Batch) {
	m.mu.Lock()
	defer m.mu.Unlock()
	now := m.cfg.Now()
	for _, it := range b.Items {
		ack := runtime.Ack{MsgID: it.MsgID, LockEUI: it.LockEUI, AtMs: now.UnixMilli()}
		if it.Group != 0 {
			// A broadcast reaches the locks connected here now; locks on
			// other gateways get it from those (the platform broadcasts
			// to every gateway of the building).
			job := &groupJob{msgID: it.MsgID}
			for _, st := range m.sortedLocks() {
				if st.st == stReady {
					job.pending++
					m.enqueue(st, &command{item: it, group: job})
				}
			}
			ack.State, ack.Reason = "accepted", fmt.Sprintf("broadcast to %d connected locks", job.pending)
			m.pub.Publish(topics.UpAck, ack, false)
			if job.pending == 0 {
				m.pub.Publish(topics.UpAck, runtime.Ack{MsgID: it.MsgID, State: "delivered", Reason: "broadcast", Cells: 0, AtMs: now.UnixMilli()}, false)
			}
			continue
		}
		st := m.locks[uint64(it.LockEUI)]
		if st == nil {
			ack.State, ack.Reason = "failed", "lock not bound to this gateway"
			m.pub.Publish(topics.UpAck, ack, false)
			continue
		}
		ack.State = "accepted"
		if st.st != stReady {
			ack.Reason = "lock link down, queued"
		}
		m.pub.Publish(topics.UpAck, ack, false)
		m.enqueue(st, &command{item: it})
	}
	for _, st := range m.locks {
		m.pump(st, now)
	}
}

func (m *Manager) enqueue(st *lockState, c *command) {
	m.order++
	c.order = m.order
	st.queue = append(st.queue, c)
	sort.SliceStable(st.queue, func(i, j int) bool {
		if st.queue[i].item.Priority != st.queue[j].item.Priority {
			return st.queue[i].item.Priority < st.queue[j].item.Priority
		}
		return st.queue[i].order < st.queue[j].order
	})
}

func (m *Manager) sortedLocks() []*lockState {
	out := make([]*lockState, 0, len(m.locks))
	for _, st := range m.locks {
		out = append(out, st)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].conf.EUI < out[j].conf.EUI })
	return out
}

// PublishStatus sends the retained gateway status.
func (m *Manager) PublishStatus(online bool) {
	m.mu.Lock()
	s := Status{Gateway: m.cfg.ID, Online: online, Radio: "ble", Locks: len(m.locks), MaxConns: m.cfg.MaxConns, AtMs: m.nowMs()}
	for _, st := range m.locks {
		if st.st == stReady {
			s.OnlineLocks++
		}
		if st.st != stIdle {
			s.Connections++
		}
		s.Pending += len(st.queue)
		if st.inflight != nil {
			s.Pending++
		}
	}
	m.mu.Unlock()
	m.pub.Publish(topics.UpStatus, s, true)
}

// ---- BLE side ----

// Handle processes one controller event.
func (m *Manager) Handle(ev Event) {
	m.mu.Lock()
	defer m.mu.Unlock()
	now := m.cfg.Now()
	st := m.locks[ev.EUI]
	if ev.Kind == EvAdv {
		m.reportUnbound(ev, now)
	}
	if st == nil {
		if ev.Kind == EvConnected {
			_ = m.link.Disconnect(ev.EUI) // not ours (should not happen with the filter list)
		}
		return
	}
	switch ev.Kind {
	case EvAdv:
		m.onAdv(st, ev, now)
	case EvConnected:
		if m.connecting == ev.EUI {
			m.connecting = 0
		}
		st.st, st.since = stLinked, now
		st.rssi = ev.RSSI
		m.Stats.Connects++
		m.tryConnect(now)
	case EvConnectFailed:
		if m.connecting == ev.EUI {
			m.connecting = 0
		}
		if st.st == stConnecting {
			st.st, st.since = stIdle, now
		}
		st.retryAt = now.Add(time.Second) // let the others go first
		m.tryConnect(now)
	case EvDisconnected:
		m.onDisconnect(st, now, ev.Reason)
		m.tryConnect(now)
	case EvData:
		m.onFrame(st, ev.Data, now)
	}
}

// UnboundReportEvery: an unbound lock (install mode) heard by this gateway
// is reported on up/link at most this often, with its RSSI, so the platform
// can choose its primary and backup (docs/manufacturing.md). Unverified:
// the gateway may not hold that lock's K_link; it is only a hint.
const UnboundReportEvery = 30 * time.Second

func (m *Manager) reportUnbound(ev Event, now time.Time) {
	a, err := ble.ParseAdv(ev.Data)
	if err != nil || a.Flags&ble.FlagUnbound == 0 {
		return
	}
	if m.seen == nil {
		m.seen = map[uint64]time.Time{}
	}
	if t, ok := m.seen[a.EUI]; ok && now.Sub(t) < UnboundReportEvery {
		return
	}
	if len(m.seen) > 256 {
		for k, t := range m.seen {
			if now.Sub(t) >= UnboundReportEvery {
				delete(m.seen, k)
			}
		}
	}
	m.seen[a.EUI] = now
	m.pub.Publish(topics.UpLink, LinkMsg{LockEUI: runtime.HexEUI(a.EUI), State: "unbound", RSSI: ev.RSSI,
		AtMs: now.UnixMilli()}, false)
}

func (m *Manager) onAdv(st *lockState, ev Event, now time.Time) {
	a, err := ble.ParseAdv(ev.Data)
	if err != nil || a.EUI != st.conf.EUI || !a.Verify(st.key) {
		m.Stats.Rejected++
		return // forged or foreign advertisement
	}
	if a.Ctr < st.advCtr {
		return // replayed old advertisement
	}
	st.advCtr, st.advFlags, st.advAt, st.rssi = a.Ctr, a.Flags, now, ev.RSSI
	m.tryConnect(now)
}

// eligible: this gateway may connect to the lock now.
func (st *lockState) eligible(now time.Time) bool {
	if st.st != stIdle || now.Sub(st.advAt) > 3*time.Second || st.advAt.IsZero() || now.Before(st.retryAt) {
		return false
	}
	// an unbound lock (install mode) takes whichever listed gateway comes
	return st.conf.Role == ble.RolePrimary || st.advFlags&(ble.FlagAny|ble.FlagUnbound) != 0
}

// tryConnect starts one connection at a time (a central creates one link
// at a time): locks advertising a pending alarm first, then primaries, then
// the strongest signal.
func (m *Manager) tryConnect(now time.Time) {
	if m.connecting != 0 {
		return
	}
	conns := 0
	var cand []*lockState
	for _, st := range m.locks {
		if st.st != stIdle {
			conns++
		} else if st.eligible(now) {
			cand = append(cand, st)
		}
	}
	if len(cand) == 0 {
		return
	}
	if conns >= m.cfg.MaxConns {
		return
	}
	sort.Slice(cand, func(i, j int) bool {
		ai, aj := cand[i].advFlags&ble.FlagAlarm != 0, cand[j].advFlags&ble.FlagAlarm != 0
		if ai != aj {
			return ai
		}
		if cand[i].conf.Role != cand[j].conf.Role {
			return cand[i].conf.Role == ble.RolePrimary
		}
		if cand[i].rssi != cand[j].rssi {
			return cand[i].rssi > cand[j].rssi
		}
		return cand[i].conf.EUI < cand[j].conf.EUI
	})
	st := cand[0]
	if err := m.link.Connect(st.conf.EUI); err != nil {
		return
	}
	st.st, st.since = stConnecting, now
	m.connecting = st.conf.EUI
}

func (m *Manager) onDisconnect(st *lockState, now time.Time, reason uint8) {
	if m.connecting == st.conf.EUI {
		m.connecting = 0
	}
	was := st.st
	st.st, st.since = stIdle, now
	m.otaLinkDown(st, now)
	if st.inflight != nil {
		// Back to the front; it is sent again (new frame counter) after the
		// reconnect, and the lock de-duplicates by message id.
		c := st.inflight
		st.inflight = nil
		if c.group != nil {
			m.groupDone(c, false, now)
		} else {
			st.queue = append([]*command{c}, st.queue...)
		}
	}
	if was == stReady {
		m.Stats.Disconnects++
		st.down = now
		m.pub.Publish(topics.UpLink, LinkMsg{LockEUI: runtime.HexEUI(st.conf.EUI), State: "down", Role: roleName(st.conf.Role),
			Reason: fmt.Sprintf("disconnected (0x%02x)", reason), AtMs: now.UnixMilli()}, false)
	}
}

func (m *Manager) nextFC() uint32 {
	m.fc++
	return m.fc
}

func (m *Manager) write(st *lockState, f *slp.Frame, key []byte) error {
	b, err := f.EncodeSecure(key, m.cfg.EUI)
	if err != nil {
		return err
	}
	return m.link.Write(st.conf.EUI, b)
}

func (m *Manager) onFrame(st *lockState, b []byte, now time.Time) {
	if st.st != stLinked && st.st != stReady {
		return
	}
	g, err := slp.DecodeSecure(b, func(*slp.Frame) ([]byte, uint64, error) { return st.key, st.conf.EUI, nil })
	if err != nil || g.PAN != ble.PAN || g.DstMode != slp.AddrNone {
		log.Printf("%s: frame from %016x failed link MIC, dropped", m.cfg.ID, st.conf.EUI)
		return
	}
	if st.rxValid && g.FrameCounter <= st.rxLast {
		log.Printf("%s: replayed frame counter %d from %016x, dropped", m.cfg.ID, g.FrameCounter, st.conf.EUI)
		return
	}
	st.rxValid, st.rxLast = true, g.FrameCounter
	switch g.Type {
	case slp.FTMacCmd:
		if len(g.Payload) > 0 && g.Payload[0] == ble.MacOTAAck {
			if st.st == stReady {
				m.onOTAAck(st, g.Payload, now)
			}
			return
		}
		if r, ok := ble.ParseAuthReq(g.Payload); ok && st.st == stLinked {
			m.seq++
			rsp := ble.Named(ble.Unicast(slp.FTMacCmd, false, m.seq, m.nextFC(), ble.AuthRsp(r.Challenge[:], uint32(now.Unix()), st.conf.Role)), m.cfg.EUI)
			if m.write(st, rsp, st.key) != nil {
				return
			}
			st.st, st.since, st.down = stReady, now, time.Time{}
			st.lowBatt = r.Flags&ble.FlagLowBatt != 0 || st.advFlags&ble.FlagLowBatt != 0
			m.Stats.AuthOK++
			reason := "boot"
			if r.Reason == ble.AuthReconnect {
				reason = "reconnect"
			}
			if r.Flags&ble.FlagAlarm != 0 {
				reason += ", alarm pending"
			}
			if st.advFlags&ble.FlagUnbound != 0 {
				reason += ", unbound"
			}
			m.pub.Publish(topics.UpLink, LinkMsg{LockEUI: runtime.HexEUI(st.conf.EUI), State: "up", Role: roleName(st.conf.Role),
				RSSI: st.rssi, Reason: reason, AtMs: now.UnixMilli()}, false)
			m.pump(st, now)
		}
	case slp.FTAck:
		c := st.inflight
		if c == nil || g.Seq != c.seq {
			return
		}
		st.inflight = nil
		m.Stats.Delivered++
		if c.group != nil {
			m.groupDone(c, true, now)
		} else {
			m.pub.Publish(topics.UpAck, runtime.Ack{MsgID: c.item.MsgID, State: "delivered", LockEUI: c.item.LockEUI,
				Attempts: c.attempts, AtMs: now.UnixMilli()}, false)
		}
		m.pump(st, now)
	case slp.FTData:
		if st.st != stReady {
			return
		}
		if g.AckRequest {
			m.seq++
			_ = m.write(st, ble.Unicast(slp.FTAck, false, g.Seq, m.nextFC(), ble.AckPayload(uint32(now.Unix()))), st.key)
		}
		if len(g.Payload) < slp.UpSeqLen+slp.AppHdrLen {
			return
		}
		m.Stats.Uplinks++
		msg := runtime.Uplink{LockEUI: runtime.HexEUI(st.conf.EUI), AppPayload: append([]byte(nil), g.Payload...), RSSI: st.rssi, AtMs: now.UnixMilli()}
		if g.Payload[slp.UpSeqLen] == slp.RspResult {
			m.pub.Publish(topics.UpResult, msg, false)
		} else {
			m.pub.Publish(topics.UpEvent, msg, false)
		}
	}
}

func (m *Manager) groupDone(c *command, acked bool, now time.Time) {
	c.group.pending--
	if acked {
		c.group.acked++
	}
	if c.group.pending == 0 {
		m.pub.Publish(topics.UpAck, runtime.Ack{MsgID: c.group.msgID, State: "delivered", Reason: "broadcast",
			Cells: c.group.acked, AtMs: now.UnixMilli()}, false)
	}
}

// pump sends the next queued command to a ready lock (one in flight per
// lock: the lock answers each with an ACK frame within one listen interval).
func (m *Manager) pump(st *lockState, now time.Time) {
	if st.st != stReady || st.inflight != nil {
		return
	}
	for len(st.queue) > 0 {
		c := st.queue[0]
		st.queue = st.queue[1:]
		if !c.item.ExpiresAt.IsZero() && now.After(c.item.ExpiresAt) {
			m.expire(c, now)
			continue
		}
		m.send(st, c, now)
		return
	}
}

func (m *Manager) send(st *lockState, c *command, now time.Time) {
	m.seq++
	c.seq = m.seq
	c.attempts++
	var f *slp.Frame
	key := st.key
	if c.group != nil {
		f = ble.Group(true, c.seq, m.nextFC(), c.item.Group, c.item.AppPayload)
		key = m.cfg.GrpKey
	} else {
		f = ble.Unicast(slp.FTData, true, c.seq, m.nextFC(), c.item.AppPayload)
	}
	if err := m.write(st, f, key); err != nil {
		log.Printf("%s: write to %016x: %v", m.cfg.ID, st.conf.EUI, err)
	}
	ackTO := m.cfg.AckTimeout
	if st.lowBatt {
		ackTO = m.cfg.AckTimeoutLow
	}
	st.inflight, st.deadline = c, now.Add(ackTO)
}

func (m *Manager) expire(c *command, now time.Time) {
	if c.group != nil {
		m.groupDone(c, false, now)
		return
	}
	m.pub.Publish(topics.UpAck, runtime.Ack{MsgID: c.item.MsgID, State: "expired", LockEUI: c.item.LockEUI, AtMs: now.UnixMilli()}, false)
}

func (m *Manager) fail(c *command, reason string, now time.Time) {
	m.Stats.Failed++
	if c.group != nil {
		m.groupDone(c, false, now)
		return
	}
	m.pub.Publish(topics.UpAck, runtime.Ack{MsgID: c.item.MsgID, State: "failed", LockEUI: c.item.LockEUI,
		Attempts: c.attempts, Reason: reason, AtMs: now.UnixMilli()}, false)
}

// Tick runs the timers: connection and authentication deadlines, ACK
// timeouts and retries, expiry, and failing commands of long-gone locks.
func (m *Manager) Tick() {
	m.mu.Lock()
	defer m.mu.Unlock()
	now := m.cfg.Now()
	for _, st := range m.locks {
		switch st.st {
		case stConnecting:
			if now.Sub(st.since) > m.cfg.ConnectTimeout {
				_ = m.link.Disconnect(st.conf.EUI)
				st.st, st.since, st.retryAt = stIdle, now, now.Add(time.Second)
				if m.connecting == st.conf.EUI {
					m.connecting = 0
				}
			}
		case stLinked:
			if now.Sub(st.since) > m.cfg.AuthTimeout {
				m.Stats.AuthFail++
				_ = m.link.Disconnect(st.conf.EUI)
				st.st, st.since = stIdle, now
			}
		case stReady:
			if c := st.inflight; c != nil && now.After(st.deadline) {
				st.inflight = nil
				if c.attempts >= m.cfg.MaxAttempts {
					m.fail(c, "no ACK after retries", now)
				} else {
					m.Stats.Retries++
					if c.group == nil {
						m.pub.Publish(topics.UpAck, runtime.Ack{MsgID: c.item.MsgID, State: "retrying", LockEUI: c.item.LockEUI,
							Attempts: c.attempts, Reason: "no ACK", AtMs: now.UnixMilli()}, false)
					}
					m.send(st, c, now)
					continue
				}
			}
			m.pump(st, now)
			m.otaTick(st, now)
		case stIdle:
			// Expire, and after LinkDownFail hand everything back to the
			// platform (it parks management commands and re-sends them
			// when the lock reports back, possibly via another gateway).
			kept := st.queue[:0]
			for _, c := range st.queue {
				switch {
				case !c.item.ExpiresAt.IsZero() && now.After(c.item.ExpiresAt):
					m.expire(c, now)
				case now.Sub(st.down) > m.cfg.LinkDownFail:
					m.fail(c, "lock link down", now)
				default:
					kept = append(kept, c)
				}
			}
			st.queue = kept
		}
	}
	m.tryConnect(now)
}

// Ready reports whether a lock is connected and authenticated (tests, status).
func (m *Manager) Ready(eui uint64) bool {
	m.mu.Lock()
	defer m.mu.Unlock()
	st := m.locks[eui]
	return st != nil && st.st == stReady
}

// ReadyCount is the number of authenticated connections.
func (m *Manager) ReadyCount() int {
	m.mu.Lock()
	defer m.mu.Unlock()
	n := 0
	for _, st := range m.locks {
		if st.st == stReady {
			n++
		}
	}
	return n
}

// Release asks a lock connected here to leave and return to its primary
// (used when this gateway is the backup and the primary is back).
func (m *Manager) Release(eui uint64) error {
	m.mu.Lock()
	defer m.mu.Unlock()
	st := m.locks[eui]
	if st == nil || st.st != stReady {
		return fmt.Errorf("blegw: %016x not connected", eui)
	}
	m.seq++
	return m.write(st, ble.Unicast(slp.FTMacCmd, false, m.seq, m.nextFC(), []byte{ble.MacRelease}), st.key)
}
