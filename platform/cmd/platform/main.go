// Command platform is the on-premise platform, simulator edition: command
// dispatch + uplink processing + web console, with an optional embedded
// MQTT broker so the whole system runs on one PC without Docker.
//
//	go run ./cmd/platform -embedded-broker :1883 -http :8080 -locksim 127.0.0.1:9200
//
// Production replaces the simulator pieces: PostgreSQL registry instead of
// the layout registry, KMS-backed sealer instead of simulation keys, EMQX
// instead of the embedded broker, TLS + authentication on every port.
package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"runtime/debug"
	"strings"
	"sync"
	"time"

	mqtt "github.com/eclipse/paho.mqtt.golang"
	mochi "github.com/mochi-mqtt/server/v2"
	"github.com/mochi-mqtt/server/v2/hooks/auth"
	"github.com/mochi-mqtt/server/v2/listeners"

	"github.com/Gao-KD/smart-lock/common/slpgo/simnet"
	"github.com/Gao-KD/smart-lock/platform/internal/console"
	"github.com/Gao-KD/smart-lock/platform/internal/dispatch"
	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
	"github.com/Gao-KD/smart-lock/platform/internal/store"
)

func main() {
	if len(os.Args) > 1 && os.Args[1] == "importkey" {
		importKeyCmd(os.Args[2:])
		return
	}
	httpAddr := flag.String("http", ":8080", "web console / API listen address")
	brokerURL := flag.String("mqtt", "tcp://127.0.0.1:1883", "MQTT broker URL")
	embedded := flag.String("embedded-broker", "", "run an embedded MQTT broker on this address (e.g. :1883)")
	locksim := flag.String("locksim", "127.0.0.1:9200", "locksim control address (empty: no simulator)")
	tenant := flag.String("tenant", "school-demo", "tenant (school) id")
	site := flag.String("site", "", "-iot: name of the school or campus shown on the operations page (default: the tenant id)")
	building := flag.Int("building", 1, "building number")
	floors := flag.Int("floors", 12, "floors")
	rooms := flag.Int("rooms", 30, "rooms per floor")
	floorsPerGW := flag.Int("floors-per-gw", 6, "floors served by one gateway")
	locksPerGW := flag.Int("locks-per-gw", 0, "BLE edition: rooms per gateway segment (0 = 433 MHz edition)")
	fleetDir := flag.String("fleet", "", "production devices: registry directory (fleet.json + kek, created if missing); empty = simulator only")
	importKey := flag.String("import-key", "", "private key that opens the factory import files (platform importkey)")
	installToken := flag.String("install-token", "", "token the installer page and /api/fleet need (X-Install-Token); empty = none")
	offline := flag.Duration("offline-after", 95*time.Minute, "lock shown offline after this long without uplink (3 heartbeats + margin)")
	iot := flag.Bool("iot", false, "on-premise IoT API only, without simulator or legacy endpoints")
	keepDays := flag.Int("keep-days", 180, "-iot: days to keep events, audit entries and finished jobs (0 = forever)")
	hqURL := flag.String("hq", "", "-iot: address of the head office console this school reports to, e.g. https://hq.example.com (access code in SL_HQ_CODE)")
	flag.Parse()
	if *hqURL != "" && !*iot {
		log.Fatal("-hq requires -iot")
	}
	if *iot {
		if *fleetDir == "" || *embedded != "" || *tenant == "" || strings.ContainsAny(*tenant, "/+#") {
			log.Fatal("-iot requires -fleet, valid -tenant and no embedded broker")
		}
		*locksim = ""
		if !flagWasSet("http") {
			*httpAddr = "127.0.0.1:8080"
		}
		*floors, *rooms, *floorsPerGW, *locksPerGW = 0, 0, 1, 0
	}

	if *embedded != "" {
		srv := mochi.New(&mochi.Options{InlineClient: false})
		_ = srv.AddHook(new(auth.AllowHook), nil) // simulator only: no auth
		if err := srv.AddListener(listeners.NewTCP(listeners.Config{ID: "tcp", Address: *embedded})); err != nil {
			log.Fatal(err)
		}
		go func() {
			if err := srv.Serve(); err != nil {
				log.Fatal(err)
			}
		}()
		log.Printf("embedded MQTT broker on %s", *embedded)
	}

	layout := simnet.Layout{Building: *building, Floors: *floors, Rooms: *rooms, FloorsPerGW: *floorsPerGW, LocksPerGW: *locksPerGW}
	pub := &mqttPublisher{}
	gwPub := &gwConfigPublisher{tenant: *tenant}
	var fl *fleet.Fleet
	if *fleetDir != "" {
		kek, err := fleet.LoadOrCreateKEK(filepath.Join(*fleetDir, "kek"))
		if err != nil {
			log.Fatal(err)
		}
		maxPrimary := 0
		if *iot {
			maxPrimary = 13 // leave seven live links for neighbouring gateways
		}
		fl, err = fleet.Open(fleet.Config{Path: filepath.Join(*fleetDir, "fleet.json"), KEK: kek, Tenant: *tenant, MaxPrimary: maxPrimary,
			OnGWChanged: func(ids []string) { gwPub.publish(console.FleetGatewayConfigs(gwPub.fleet, ids)) }})
		if err != nil {
			log.Fatal(err)
		}
		gwPub.fleet = fl
		log.Printf("fleet registry: %s (%d gateways)", *fleetDir, len(fl.GatewayIDs()))
	}
	reg := console.Registry{Tenant: *tenant, Layout: layout, Routes: console.NewRoutes(), Fleet: fl}
	cfg := dispatch.Config{}
	if *iot {
		cfg.NextID = fl.NextID
		cfg.MaxBatchItems = 8
	}
	svc := dispatch.New(cfg, reg, console.Sealer{Fleet: fl, FleetOnly: *iot}, pub)
	con := console.New(*tenant, layout, svc, *offline)
	con.Site = *site
	if con.Site == "" {
		con.Site = *tenant
	}
	con.Reg = reg // one route table for dispatch and console
	con.FleetOpt.InstallToken = *installToken
	if *importKey != "" {
		k, err := fleet.LoadImportKey(*importKey)
		if err != nil {
			log.Fatal(err)
		}
		con.FleetOpt.ImportKey = k
	}
	con.LoadFleet()
	var handler http.Handler
	if *iot {
		st, err := store.Open(filepath.Join(*fleetDir, "iot.db"), fl.DeriveKey("iot store"))
		if err != nil {
			log.Fatal(err)
		}
		con.Store, con.KeepEvents = st, time.Duration(*keepDays)*24*time.Hour
		h, err := con.IoTHandler(os.Getenv("SL_IOT_TOKEN"), os.Getenv("SL_OPS_TOKEN"), console.WeChatConfig{
			AppID: os.Getenv("SL_WX_APPID"), Secret: os.Getenv("SL_WX_SECRET"),
		})
		if err != nil {
			log.Fatal(err)
		}
		handler = h
		if *hqURL != "" {
			if con.HQ, err = console.NewHQLink(*hqURL, os.Getenv("SL_HQ_CODE"), version()); err != nil {
				log.Fatal(err)
			}
		}
	} else {
		handler = con.Handler()
	}

	if *locksim != "" {
		sc, err := console.NewSimCtl(*locksim, con.OnFirmwareLog)
		if err != nil {
			log.Fatal(err)
		}
		con.Sim = sc
		go sc.Run()
	}

	if *brokerURL != "" {
		uplink := func(_ mqtt.Client, m mqtt.Message) {
			gw, kind, ok := splitTopic(m.Topic())
			if ok && (!*iot || con.AcceptGateway(gw, kind, m.Payload())) {
				con.HandleUplink(gw, kind, m.Payload())
			}
		}
		opts := mqtt.NewClientOptions().AddBroker(*brokerURL).SetClientID("platform-" + *tenant).
			SetAutoReconnect(true).SetConnectRetry(true).SetConnectRetryInterval(time.Second).SetOrderMatters(false)
		// BLE edition: each gateway's lock list + wrapped keys, retained on
		// down/gw so a gateway gets it whenever it (re)connects.
		if *iot {
			opts.SetUsername(os.Getenv("SL_MQTT_USER")).SetPassword(os.Getenv("SL_MQTT_PASSWORD"))
			// The broker keeps what gateways report while the platform is
			// down, and may deliver it before the subscription is renewed.
			opts.SetCleanSession(false).SetDefaultPublishHandler(uplink)
		}
		gwCfgs := console.BLEGatewayConfigs(layout, uint64(time.Now().Unix()))
		opts.SetOnConnectHandler(func(c mqtt.Client) {
			log.Print("platform connected to MQTT")
			for id, cfg := range gwCfgs {
				b, _ := json.Marshal(cfg)
				c.Publish("sl/v1/"+*tenant+"/"+id+"/down/gw", 1, true, b)
			}
			gwPub.publish(console.FleetGatewayConfigs(fl, nil))
			// Production: shared subscription ($share/platform/...) over several
			// instances, see gateway/internal/topics.PlatformSubscription.
			c.Subscribe("sl/v1/"+*tenant+"/+/up/#", 1, uplink)
		})
		client := mqtt.NewClient(opts)
		pub.client = client
		con.BrokerUp = client.IsConnectionOpen
		con.PublishRaw = func(topic string, b []byte) { client.Publish(topic, 1, false, b) }
		gwPub.setClient(client)
		client.Connect()
	} else if !*iot {
		log.Fatal("empty broker URL only supported with -iot")
	}

	go con.RunBackground(context.Background()) // pulls missing lock records (READ_LOG), sends queued credentials
	con.AddEvent(0, "system", "平台启动")
	log.Printf("HTTP listener %s  (building %d: %d floors x %d rooms, %d gateways)",
		*httpAddr, *building, *floors, *rooms, layout.Gateways())
	srv := &http.Server{Addr: *httpAddr, Handler: handler, ReadHeaderTimeout: 5 * time.Second, ReadTimeout: 60 * time.Second, WriteTimeout: 65 * time.Second}
	log.Fatal(srv.ListenAndServe())
}

// version is the source revision this program was built from.
func version() string {
	info, ok := debug.ReadBuildInfo()
	if !ok {
		return ""
	}
	set := map[string]string{}
	for _, s := range info.Settings {
		set[s.Key] = s.Value
	}
	if len(set["vcs.revision"]) < 7 || len(set["vcs.time"]) < 10 {
		return ""
	}
	return set["vcs.time"][:10] + " " + set["vcs.revision"][:7]
}

func flagWasSet(name string) bool {
	found := false
	flag.Visit(func(f *flag.Flag) { found = found || f.Name == name })
	return found
}

// splitTopic: sl/v1/{tenant}/{gateway}/up/{x}
func splitTopic(t string) (gw, kind string, ok bool) {
	var parts []string
	start := 0
	for i := 0; i <= len(t); i++ {
		if i == len(t) || t[i] == '/' {
			parts = append(parts, t[start:i])
			start = i + 1
		}
	}
	if len(parts) != 6 {
		return "", "", false
	}
	return parts[3], parts[4] + "/" + parts[5], true
}

type mqttPublisher struct{ client mqtt.Client }

func (p *mqttPublisher) Publish(_ context.Context, b dispatch.Batch) error {
	if p.client == nil {
		return errors.New("MQTT disabled")
	}
	data, err := jsonMarshal(b)
	if err != nil {
		return err
	}
	tok := p.client.Publish("sl/v1/"+b.Tenant+"/"+b.Gateway+"/down/cmd", 1, false, data)
	if !tok.WaitTimeout(3 * time.Second) {
		return context.DeadlineExceeded
	}
	return tok.Error()
}

// gwConfigPublisher publishes fleet gateways' down/gw (retained) whenever
// the registry changes a gateway's lock list.
type gwConfigPublisher struct {
	mu     sync.Mutex
	client mqtt.Client
	tenant string
	fleet  *fleet.Fleet
}

func (g *gwConfigPublisher) setClient(c mqtt.Client) {
	g.mu.Lock()
	g.client = c
	g.mu.Unlock()
}

func (g *gwConfigPublisher) publish(cfgs map[string]json.RawMessage) {
	g.mu.Lock()
	c := g.client
	g.mu.Unlock()
	if c == nil || !c.IsConnected() {
		return // published on (re)connect
	}
	for id, b := range cfgs {
		c.Publish("sl/v1/"+g.tenant+"/"+id+"/down/gw", 1, true, []byte(b))
	}
}

// importKeyCmd: platform importkey -out DIR
// The private key stays on the platform; the public key goes to the factory.
func importKeyCmd(args []string) {
	fs := flag.NewFlagSet("importkey", flag.ExitOnError)
	out := fs.String("out", ".", "directory for import.key (private, 0600) and import.pub (for the factory)")
	_ = fs.Parse(args)
	if err := os.MkdirAll(*out, 0o700); err != nil {
		log.Fatal(err)
	}
	priv, pub := filepath.Join(*out, "import.key"), filepath.Join(*out, "import.pub")
	if err := fleet.GenerateImportKey(priv, pub); err != nil {
		log.Fatal(err)
	}
	b, _ := os.ReadFile(pub)
	fmt.Printf("private key: %s (keep it on the platform, start with -import-key %s)\npublic key for the factory (%s): %s", priv, priv, pub, b)
}
