package console

import (
	"context"
	"errors"
	"fmt"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/simnet"
	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/platform/internal/dispatch"
	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
)

// Registry resolves locks from the simulated building layout (production:
// PostgreSQL).
type Registry struct {
	Tenant string
	Layout simnet.Layout
	// Routes: BLE edition, the gateway each lock is connected through now
	// (from up/link). nil or no entry: the layout's default gateway.
	Routes *Routes
	// Fleet: production devices (imported from the factory, installed by
	// scanning, docs/manufacturing.md); nil in the pure simulator.
	Fleet *fleet.Fleet
}

func (r Registry) Lock(_ context.Context, eui uint64) (dispatch.LockInfo, error) {
	b, f, room, ok := simnet.SplitLockEUI(eui)
	if !ok || b != r.Layout.Building || f < 1 || f > r.Layout.Floors || room < 1 || room > r.Layout.Rooms {
		if r.Fleet != nil {
			if gw, ok := r.Fleet.LockRoute(eui); ok {
				if g, ok := r.Routes.Get(eui); ok && r.Fleet.Listed(eui, g) {
					gw = g
				}
				if gw == "" {
					return dispatch.LockInfo{}, errors.New("lock has no gateway yet")
				}
				return dispatch.LockInfo{EUI: eui, Tenant: r.Tenant, Gateway: gw}, nil
			}
		}
		return dispatch.LockInfo{}, errors.New("not found")
	}
	gw := simnet.GatewayID(b, r.Layout.GatewayOf(f, room))
	if g, ok := r.Routes.Get(eui); ok {
		gw = g
	}
	return dispatch.LockInfo{EUI: eui, Tenant: r.Tenant, Gateway: gw}, nil
}

// Routes is the live lock -> gateway table of the BLE edition: a lock is
// reachable through the gateway that last reported its link up (primary or
// backup). Production keeps it in the database next to the binding.
type Routes struct {
	mu sync.Mutex
	m  map[uint64]string
}

func NewRoutes() *Routes { return &Routes{m: map[uint64]string{}} }

func (r *Routes) Get(eui uint64) (string, bool) {
	if r == nil {
		return "", false
	}
	r.mu.Lock()
	defer r.mu.Unlock()
	g, ok := r.m[eui]
	return g, ok
}

func (r *Routes) Set(eui uint64, gw string) {
	if r == nil {
		return
	}
	r.mu.Lock()
	r.m[eui] = gw
	r.mu.Unlock()
}

func (r Registry) GatewaysOfBuilding(_ context.Context, _, building string) ([]string, error) {
	if r.Fleet != nil {
		if ids := r.Fleet.GatewaysOfBuilding(building); len(ids) > 0 {
			return ids, nil
		}
	}
	if building != strconv.Itoa(r.Layout.Building) {
		return nil, fmt.Errorf("unknown building %q", building)
	}
	var out []string
	for g := 1; g <= r.Layout.Gateways(); g++ {
		out = append(out, simnet.GatewayID(r.Layout.Building, g))
	}
	return out, nil
}

// Resolve accepts a room name ("1203") or a 16-digit EUI.
func (r Registry) Resolve(s string) (uint64, error) {
	if len(s) == 16 {
		v, err := strconv.ParseUint(s, 16, 64)
		if err == nil {
			if _, err := r.Lock(context.Background(), v); err == nil {
				return v, nil
			}
		}
		return 0, dispatch.ErrUnknownLock
	}
	n, err := strconv.Atoi(s)
	if err != nil {
		return 0, dispatch.ErrUnknownLock
	}
	eui := simnet.LockEUI(r.Layout.Building, n/100, n%100)
	if _, err := r.Lock(context.Background(), eui); err != nil {
		return 0, dispatch.ErrUnknownLock
	}
	return eui, nil
}

func gatewayEUI(id string) (uint64, error) {
	var b, g int
	if _, err := fmt.Sscanf(strings.TrimPrefix(id, "gw-"), "%d-%d", &b, &g); err != nil {
		return 0, err
	}
	return simnet.GatewayEUI(b, g), nil
}

// Sealer: real AES-128-CCM* end-to-end encryption. Fleet devices use their
// imported keys (production); the simulated building derives its keys from
// the simulation master key.
type Sealer struct {
	Fleet     *fleet.Fleet
	FleetOnly bool
}

// AppKey of a lock: imported, or the simulator's.
func AppKey(fl *fleet.Fleet, eui uint64) []byte {
	if fl != nil {
		if k, ok := fl.AppKey(eui); ok {
			return k
		}
	}
	return simnet.Key(simnet.TagApp, eui)
}

func (s Sealer) Seal(_ context.Context, eui uint64, cmd uint8, msgID uint32, exp time.Time, tlv []byte) ([]byte, error) {
	if s.FleetOnly {
		if s.Fleet != nil {
			if k, ok := s.Fleet.AppKey(eui); ok {
				return slp.SealDownRaw(k, eui, cmd, msgID, uint32(exp.Unix()), tlv), nil
			}
		}
		return nil, errors.New("fleet lock key unavailable")
	}
	return slp.SealDownRaw(AppKey(s.Fleet, eui), eui, cmd, msgID, uint32(exp.Unix()), tlv), nil
}

func (s Sealer) SealGroup(_ context.Context, _, gateway string, _ uint16, cmd uint8, msgID uint32, exp time.Time, tlv []byte) ([]byte, error) {
	if s.Fleet != nil {
		if k, ge, ok := s.Fleet.GroupAppKey(gateway); ok {
			return slp.SealDownRaw(k, ge, cmd, msgID, uint32(exp.Unix()), tlv), nil
		}
	}
	if s.FleetOnly {
		return nil, errors.New("fleet gateway key unavailable")
	}
	ge, err := gatewayEUI(gateway)
	if err != nil {
		return nil, err
	}
	return slp.SealDownRaw(simnet.Key(simnet.TagGrpApp, ge), ge, cmd, msgID, uint32(exp.Unix()), tlv), nil
}
