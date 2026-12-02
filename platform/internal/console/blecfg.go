package console

import (
	"fmt"

	"github.com/Gao-KD/smart-lock/common/slpgo/ble"
	"github.com/Gao-KD/smart-lock/common/slpgo/simnet"
)

// BLEGatewayConfigs builds every BLE gateway's down/gw configuration from
// the building layout: its primary and backup locks with their K_link
// wrapped for that gateway, and its group key. Production: the lock list
// comes from the installation records and the keys from the KMS.
func BLEGatewayConfigs(l simnet.Layout, version uint64) map[string]ble.GatewayConfig {
	out := map[string]ble.GatewayConfig{}
	if l.LocksPerGW <= 0 {
		return out
	}
	for g := 1; g <= l.Gateways(); g++ {
		gwEUI := simnet.GatewayEUI(l.Building, g)
		kw := simnet.Key(simnet.TagGwWrap, gwEUI)
		cfg := ble.GatewayConfig{Radio: "ble", Version: version,
			GroupKey: ble.WrapKey(kw, gwEUI, gwEUI, simnet.Key(simnet.TagGrpLink, gwEUI))}
		for f := 1; f <= l.Floors; f++ {
			for r := 1; r <= l.Rooms; r++ {
				role := ""
				switch g {
				case l.BLEPrimary(f, r):
					role = "primary"
				case l.BLEBackup(f, r):
					role = "backup"
				default:
					continue
				}
				eui := simnet.LockEUI(l.Building, f, r)
				cfg.Locks = append(cfg.Locks, ble.ConfigLock{LockEUI: fmt.Sprintf("%016x", eui), Role: role,
					LinkKey: ble.WrapKey(kw, gwEUI, eui, simnet.Key(simnet.TagLink, eui))})
			}
		}
		out[simnet.GatewayID(l.Building, g)] = cfg
	}
	return out
}
