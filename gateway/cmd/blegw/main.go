// Command blegw is the BLE edition of the building gateway
// (docs/ble/protocol.md): one gateway per corridor segment of 15–30 rooms,
// a BLE connection to each lock, MQTT to the platform.
//
// Simulator mode: the BLE controller is blesim over UDP, the locks this
// gateway serves (as primary or backup) come from the building layout:
//
//	go run ./cmd/blegw -building 1 -index 3 -floors 4 -rooms 40 -locks-per-gw 20 \
//	    -mqtt tcp://127.0.0.1:1883 -ble 127.0.0.1:9302
//
// Production: the BLE controller is an EFR32BG24 / nRF52840-class NCP on
// UART (up to 32 connections), the lock list and wrapped K_link keys come
// from the platform (GatewayConfig.ble_locks on down/gw).
package main

import (
	"encoding/json"
	"flag"
	"log"
	"os"
	"os/signal"
	"syscall"
	"time"

	mqtt "github.com/eclipse/paho.mqtt.golang"

	"github.com/Gao-KD/smart-lock/common/slpgo/ble"
	"github.com/Gao-KD/smart-lock/common/slpgo/simnet"
	"github.com/Gao-KD/smart-lock/gateway/internal/blegw"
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
	flag.Parse()

	id := simnet.GatewayID(*building, *index)
	eui := simnet.GatewayEUI(*building, *index)
	layout := simnet.Layout{Building: *building, Floors: *floors, Rooms: *rooms, LocksPerGW: *perGW}
	var locks []blegw.LockConf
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

	link, err := blegw.DialSim(*bleAddr, eui)
	if err != nil {
		log.Fatal(err)
	}
	pub := &mqttPublisher{tenant: *tenant, gw: id}
	m := blegw.New(blegw.Config{
		Tenant: *tenant, ID: id, EUI: eui, MaxConns: *maxConns, Locks: locks,
		LinkKey: func(e uint64) []byte { return simnet.Key(simnet.TagLink, e) },
		GrpKey:  simnet.Key(simnet.TagGrpLink, eui),
	}, link, pub)

	lwt, _ := json.Marshal(blegw.Status{Gateway: id, Online: false, Radio: "ble"})
	opts := mqtt.NewClientOptions().AddBroker(*broker).SetClientID(id).
		SetAutoReconnect(true).SetConnectRetry(true).SetConnectRetryInterval(time.Second).
		SetCleanSession(false).
		SetWill(topics.Build(*tenant, id, topics.UpStatus), string(lwt), 1, true)
	opts.SetOnConnectHandler(func(c mqtt.Client) {
		log.Printf("%s: connected to %s", id, *broker)
		c.Subscribe(topics.Build(*tenant, id, topics.DownCmd), 1, func(_ mqtt.Client, msg mqtt.Message) {
			var b runtime.Batch
			if err := json.Unmarshal(msg.Payload(), &b); err != nil {
				log.Printf("bad batch: %v", err)
				return
			}
			m.HandleBatch(b)
		})
	})
	client := mqtt.NewClient(opts)
	pub.client = client
	client.Connect()

	primaries := 0
	for _, l := range locks {
		if l.Role == ble.RolePrimary {
			primaries++
		}
	}
	log.Printf("BLE gateway %s (EUI %016x): %d locks as primary, %d as backup, up to %d connections, controller at %s",
		id, eui, primaries, len(locks)-primaries, *maxConns, *bleAddr)
	stop := make(chan struct{})
	go func() {
		sig := make(chan os.Signal, 1)
		signal.Notify(sig, os.Interrupt, syscall.SIGTERM)
		<-sig
		close(stop)
	}()
	m.Run(stop)
	m.PublishStatus(false)
	client.Disconnect(500)
}

type mqttPublisher struct {
	client mqtt.Client
	tenant string
	gw     string
}

func (p *mqttPublisher) Publish(kind topics.Kind, v any, retained bool) {
	b, err := json.Marshal(v)
	if err != nil || p.client == nil || !p.client.IsConnected() {
		return // a real gateway keeps it in its persistent queue
	}
	p.client.Publish(topics.Build(p.tenant, p.gw, kind), 1, retained, b)
}
