package console

import (
	"encoding/hex"
	"errors"
	"fmt"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/ble"
	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/platform/internal/fleet"
)

// No K_app or generic command authorisation crosses the mobile interface.
func (p *permission) issue(fl *fleet.Fleet, key []byte, now time.Time) (maintPackage, error) {
	var flags uint8
	deadline := now.Add(accessLimits[p.role].key)
	if p.action != "open" {
		flags = ble.TokenFMaint
		deadline = now.Add(2 * time.Minute)
	}
	if deadline.After(p.until) {
		deadline = p.until
	}
	deadline = deadline.Truncate(time.Second)
	if !deadline.After(now) {
		return maintPackage{}, errors.New("expired")
	}
	pub := ble.PhonePub(p.user, deadline, flags)
	pkg := maintPackage{Lock: p.device.EUI, ValidTo: deadline, TokenPub: hex.EncodeToString(pub), PhoneKey: hex.EncodeToString(ble.PhoneKey(key, p.lock, pub))}
	if p.action == "open" {
		return pkg, nil
	}
	var ids []uint32
	add := func(name string, cmd uint8, tlv []byte) error {
		id, err := fl.NextID()
		if err != nil {
			return err
		}
		if cmd == slp.CmdFactoryReset {
			tlv = slp.EncodeTLV([]slp.TLV{slp.U32(slp.TLVAuthNo, id), slp.U8(slp.TLVResetScope, slp.ResetAll)})
		}
		msg := slp.SealDownRaw(key, p.lock, cmd, id, uint32(deadline.Unix()), tlv)
		ids = append(ids, id)
		pkg.Messages = append(pkg.Messages, maintMsg{MsgID: id, Name: name, Relay: hex.EncodeToString(append([]byte{ble.PhRelayDown}, msg...))})
		return nil
	}
	if err := add("校时", slp.CmdTimeSync, slp.EncodeTLV([]slp.TLV{slp.U32(slp.TLVUnixTime, uint32(now.Unix()))})); err != nil {
		return maintPackage{}, err
	}
	var err error
	switch p.action {
	case "inspect", "sync":
		err = add("状态查询", slp.CmdStatus, nil)
	case "unbind", "replace":
		err = add("清除数据并解绑", slp.CmdFactoryReset, nil)
	case "activate":
		if p.device.PhoneOnly {
			err = add("启用仅手机模式", slp.CmdPhoneOnly, nil)
		} else {
			reqs, e := fl.BindingRequests(p.lock, p.device.Primary)
			if e != nil || len(reqs) == 0 {
				return maintPackage{}, errors.New("gateway assignment unavailable")
			}
			for _, q := range reqs {
				if err = add("写入网关配置", slp.CmdConfig, q.TLV); err != nil {
					break
				}
			}
		}
	default:
		err = errors.New("unknown operation")
	}
	if err != nil {
		return maintPackage{}, err
	}
	p.pending, p.deadline = ids, deadline
	return pkg, nil
}

// A valid MAC alone is insufficient. Match every result to this work order,
// in order, for this lock, before making any registry changes.
func (p *permission) verify(key []byte, frames []string, now time.Time, out map[string]any) error {
	invalid := errors.New("invalid or incomplete lock receipts")
	if len(p.pending) == 0 || len(frames) != len(p.pending) || !now.Before(p.deadline) {
		return invalid
	}
	var prev uint32
	for i, s := range frames {
		frame, err := hex.DecodeString(s)
		if err != nil || len(frame) < 2 || len(frame) > 128 || frame[0] != ble.PhRelayUp {
			return invalid
		}
		seq, m, err := slp.OpenUp(key, p.lock, frame[1:])
		if err != nil || seq <= prev || m.Cmd != slp.RspResult || m.MsgID != p.pending[i] {
			return invalid
		}
		prev = seq
		code, ok := m.U8(slp.TLVResult)
		if !ok {
			return invalid
		}
		if code != slp.ResultOK {
			return fmt.Errorf("lock rejected step %d (result %d)", i+1, code)
		}
		if i == 1 && p.action == "inspect" {
			if mv, ok := m.U16(slp.TLVBatteryMV); ok {
				out["battery_mv"] = mv
			}
			if count, ok := m.U16(slp.TLVCredCount); ok {
				out["credential_count"] = count
			}
		}
		if i == 1 && p.action == "activate" && p.device.PhoneOnly {
			if mode, ok := m.U8(slp.TLVBindState); !ok || mode != slp.BindPhoneOnly {
				return invalid
			}
		}
	}
	return nil
}
