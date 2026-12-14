// Command blegw is the BLE edition of the building gateway
// (docs/ble/protocol.md): one gateway per corridor segment of 15–30 rooms,
// a BLE connection to each lock, MQTT to the platform.
//
// Lock list and keys come from the platform: a retained down/gw/<gw>
// GatewayConfig (§10.3) carries the locks this gateway serves, primary or
// backup, with K_link wrapped under the gateway's K_wrap. The last config
// applied is cached in -config so the gateway serves its locks after a
// restart even while the backhaul is down. Uplinks that cannot reach the
// broker go to the -outbox file and are re-sent in order on recovery (§10.4).
//
//	go run ./cmd/blegw -building 1 -index 3 -mqtt tcp://127.0.0.1:1883 \
//	    -ble 127.0.0.1:9302 -config gw3.json -outbox gw3.outbox
//
// -from-layout derives the lock list from the simulated building layout
// instead (bench use without a platform).
//
// Production: the BLE controller is an EFR32BG24 / nRF52840-class NCP on
// UART (up to 32 connections).
package main

import (
	"encoding/json"
	"errors"
	"flag"
	"log"
	"os"
	"os/signal"
	"strconv"
	"sync"
	"syscall"
	"time"

	mqtt "github.com/eclipse/paho.mqtt.golang"

	"github.com/Gao-KD/smart-lock/common/slpgo/ble"
	"github.com/Gao-KD/smart-lock/common/slpgo/simnet"
	"github.com/Gao-KD/smart-lock/gateway/internal/blegw"
	"github.com/Gao-KD/smart-lock/gateway/internal/outbox"
	"github.com/Gao-KD/smart-lock/gateway/internal/runtime"
	"github.com/Gao-KD/smart-lock/gateway/internal/topics"
)

func main() {
	tenant := flag.String("tenant", "school-demo", "tenant (school) id")
	building := flag.Int("building", 1, "building number")
	index := flag.Int("index", 1, "gateway index in the building (1-based)")
	floors := flag.Int("floors", 4, "simulator layout: floors")
	rooms := flag.Int("rooms", 40, "simulator layout: rooms per floor")
	perGW := flag.Int("locks-per-gw", 20, "simulator layout: rooms per gateway segment")
	maxConns := flag.Int("max-conns", 30, "simultaneous BLE connections of the controller")
	broker := flag.String("mqtt", "tcp://127.0.0.1:1883", "MQTT broker URL")
	bleAddr := flag.String("ble", "127.0.0.1:9300", "simulator: blesim UDP address of this gateway")
	obPath := flag.String("outbox", "", "file that keeps uplinks while the backhaul is down (default <id>.outbox)")
	cfgPath := flag.String("config", "", "last lock list from the platform (down/gw), used at boot (default <id>.config.json)")
	fromLayout := flag.Bool("from-layout", false, "simulator: compute the lock list from the building layout instead of down/gw")
	flag.Parse()

	id := simnet.GatewayID(*building, *index)
	eui := simnet.GatewayEUI(*building, *index)
	layout := simnet.Layout{Building: *building, Floors: *floors, Rooms: *rooms, LocksPerGW: *perGW}
	var locks []blegw.LockConf
	if *fromLayout {
		for f := 1; f <= *floors; f++ {
			for r := 1; r <= *rooms; r++ {
				switch *index {
				case layout.BLEPrimary(f, r):
					locks = append(locks, blegw.LockConf{EUI: simnet.LockEUI(*building, f, r), Role: ble.RolePrimary})
				case layout.BLEBackup(f, r):
					locks = append(locks, blegw.LockConf{EUI: simnet.LockEUI(*building, f, r), Role: ble.RoleBackup})
				}
			}
		}
	}
	if *cfgPath == "" {
		*cfgPath = id + ".config.json"
	}

	link, err := blegw.DialSim(*bleAddr, eui)
	if err != nil {
		log.Fatal(err)
	}
	if *obPath == "" {
		*obPath = id + ".outbox"
	}
	ob, err := outbox.Open(*obPath, 0)
	if err != nil {
		log.Fatalf("outbox %s: %v", *obPath, err)
	}
	if n := ob.Len(); n > 0 {
		log.Printf("%s: %d uplinks from before the restart wait in %s", id, n, *obPath)
	}
	pub := &mqttPublisher{tenant: *tenant, gw: id}
	m := blegw.New(blegw.Config{
		Tenant: *tenant, ID: id, EUI: eui, MaxConns: *maxConns, Locks: locks,
		LinkKey: func(e uint64) []byte { return simnet.Key(simnet.TagLink, e) },
		GrpKey:  simnet.Key(simnet.TagGrpLink, eui),
	}, link, pub)
	// Hardware: the wrapping key never leaves the gateway's secure element.
	gc := &gwConfig{m: m, id: id, eui: eui, path: *cfgPath, kWrap: simnet.Key(simnet.TagGwWrap, eui)}
	if !*fromLayout {
		if raw, err := os.ReadFile(*cfgPath); err == nil {
			gc.apply(raw, false) // serve the locks at once, even before the backhaul is up
		}
	}

	lwt, _ := json.Marshal(blegw.Status{Gateway: id, Online: false, Radio: "ble"})
	opts := mqtt.NewClientOptions().AddBroker(*broker).SetClientID(id).
		SetAutoReconnect(true).SetConnectRetry(true).SetConnectRetryInterval(time.Second).
		SetCleanSession(false).
		SetWill(topics.Build(*tenant, id, topics.UpStatus), string(lwt), 1, true)
	opts.SetOnConnectHandler(func(c mqtt.Client) {
		log.Printf("%s: connected to %s", id, *broker)
		if !*fromLayout {
			c.Subscribe(topics.Build(*tenant, id, topics.DownGw), 1, func(_ mqtt.Client, msg mqtt.Message) {
				gc.apply(msg.Payload(), true)
			})
		}
		c.Subscribe(topics.Build(*tenant, id, topics.DownCmd), 1, func(_ mqtt.Client, msg mqtt.Message) {
			var b runtime.Batch
			if err := json.Unmarshal(msg.Payload(), &b); err != nil {
				log.Printf("bad batch: %v", err)
				return
			}
			m.HandleBatch(b)
		})
		c.Subscribe(topics.Build(*tenant, id, topics.DownOTA), 1, func(_ mqtt.Client, msg mqtt.Message) {
			var b blegw.OTABlock
			if err := json.Unmarshal(msg.Payload(), &b); err != nil {
				log.Printf("bad OTA block: %v", err)
				return
			}
			m.HandleOTA(b)
		})
	})
	client := mqtt.NewClient(opts)
	pub.client = client
	pub.sender = outbox.NewSender(ob, pahoClient{client})
	client.Connect()

	if *fromLayout {
		logLocks(id, locks)
	}
	log.Printf("BLE gateway %s (EUI %016x): up to %d connections, controller at %s", id, eui, *maxConns, *bleAddr)
	stop := make(chan struct{})
	senderDone := make(chan struct{})
	go func() { pub.sender.Run(stop, time.Second); close(senderDone) }()
	go func() {
		sig := make(chan os.Signal, 1)
		signal.Notify(sig, os.Interrupt, syscall.SIGTERM)
		<-sig
		close(stop)
	}()
	m.Run(stop)
	<-senderDone
	m.PublishStatus(false)
	client.Disconnect(500)
	ob.Close()
}

type mqttPublisher struct {
	client mqtt.Client
	sender *outbox.Sender
	tenant string
	gw     string
}

// Publish: the retained status goes straight out (only the latest matters);
// everything else goes through the outbox sender, so records, results and
// link events survive a backhaul outage or a gateway restart.
func (p *mqttPublisher) Publish(kind topics.Kind, v any, retained bool) {
	b, err := json.Marshal(v)
	if err != nil || p.client == nil {
		return
	}
	topic := topics.Build(p.tenant, p.gw, kind)
	if retained {
		if p.client.IsConnected() {
			p.client.Publish(topic, 1, true, b)
		}
		return
	}
	p.sender.Send(topic, b)
}

// pahoClient waits for the broker's PUBACK, so a message counts as sent only
// once the broker has it.
type pahoClient struct{ c mqtt.Client }

func (p pahoClient) IsConnected() bool { return p.c.IsConnected() }

func (p pahoClient) Publish(topic string, payload []byte) error {
	t := p.c.Publish(topic, 1, false, payload)
	if !t.WaitTimeout(5 * time.Second) {
		return errors.New("no PUBACK within 5 s")
	}
	return t.Error()
}

func logLocks(id string, locks []blegw.LockConf) {
	primaries := 0
	for _, l := range locks {
		if l.Role == ble.RolePrimary {
			primaries++
		}
	}
	log.Printf("%s: %d locks as primary, %d as backup", id, primaries, len(locks)-primaries)
}

// gwConfig applies down/gw: the lock list with K_link wrapped for this
// gateway. The last one is kept on disk so a reboot without backhaul still
// serves every lock.
type gwConfig struct {
	mu      sync.Mutex
	m       *blegw.Manager
	id      string
	eui     uint64
	path    string
	kWrap   []byte
	version uint64
}

func (g *gwConfig) apply(raw []byte, persist bool) {
	var cfg ble.GatewayConfig
	if err := json.Unmarshal(raw, &cfg); err != nil || cfg.Radio != "ble" {
		log.Printf("%s: ignoring gateway config: %v", g.id, err)
		return
	}
	g.mu.Lock()
	defer g.mu.Unlock()
	if cfg.Version <= g.version {
		return
	}
	var locks []blegw.LockConf
	keys := map[uint64][]byte{}
	bad := 0
	for _, l := range cfg.Locks {
		e, err := strconv.ParseUint(l.LockEUI, 16, 64)
		if err != nil {
			bad++
			continue
		}
		k, err := ble.UnwrapKey(g.kWrap, g.eui, e, l.LinkKey)
		if err != nil {
			bad++
			continue
		}
		role := ble.RolePrimary
		if l.Role == "backup" {
			role = ble.RoleBackup
		}
		locks = append(locks, blegw.LockConf{EUI: e, Role: uint8(role)})
		keys[e] = k
	}
	grp, err := ble.UnwrapKey(g.kWrap, g.eui, g.eui, cfg.GroupKey)
	if err != nil {
		grp = nil
	}
	g.m.SetLocks(locks, keys, grp, cfg.MaxConns)
	g.version = cfg.Version
	logLocks(g.id, locks)
	if bad > 0 {
		log.Printf("%s: %d locks in the config had a key not wrapped for this gateway: skipped", g.id, bad)
	}
	if persist {
		tmp := g.path + ".tmp"
		if err := os.WriteFile(tmp, raw, 0o600); err == nil {
			_ = os.Rename(tmp, g.path)
		}
	}
}
