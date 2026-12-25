package slp

// Operations added for the lock integration protocol (docs/ble/lock-protocol.md):
// device queries, factory reset, OTA, time zone. C mirror:
// common/slp/include/slp/ops.h. Numbers here are the wire contract handed to
// the lock firmware vendor; change them only together with that document.

// Commands (downlink) and events (uplink).
const (
	CmdCredQuery    = 0x15 // USER_ID -> COUNT; or CRED_TYPE + CRED_ID -> OK / DENIED
	CmdPhoneOnly    = 0x33 // bind for phone access, maintenance relay only
	CmdConfigGet    = 0x32 // -> every CFG_* value
	CmdOTABegin     = 0x41 // OTA_ID, FW_VER, OTA_SIZE, OTA_HASH -> OTA_OFFSET (resume point), OTA_STATE
	CmdOTAApply     = 0x42 // OTA_ID [, UNIX_TIME = apply at] -> verify, then reboot into the image
	CmdOTAAbort     = 0x43 // OTA_ID: drop the session and the received bytes
	CmdOTAQuery     = 0x44 // -> OTA_ID, OTA_OFFSET, OTA_STATE, FW_VER
	CmdDevInfo      = 0x51 // -> FW_VER, HW_VER, MODEL, BIND_STATE, UPTIME_S, RESET_CAUSE, CFG_BLE_GW...
	CmdFactoryReset = 0x60 // AUTH_NO, RESET_SCOPE: wipe and return to install mode

	EvtOTA = 0x96 // OTA_ID, OTA_STATE, FW_VER [, OTA_REASON]
)

// TLV types.
const (
	TLVFwVer      = 0x1B // 4 bytes: major, minor, patch, build
	TLVHwVer      = 0x1C // u8
	TLVModel      = 0x1D // ASCII, <= 16 bytes
	TLVUptimeS    = 0x1E // u32
	TLVResetCause = 0x1F // u8, ResetCause*
	TLVAuthNo     = 0x20 // u32, strictly increasing per lock (factory reset authorisation)
	TLVResetScope = 0x21 // u8, ResetScope* bits
	TLVBindState  = 0x22 // u8, BindState*
	TLVOTAID      = 0x28 // u32, platform OTA session id
	TLVOTASize    = 0x29 // u32, image bytes
	TLVOTAHash    = 0x2A // 32 bytes, SHA-256 of the whole image
	TLVOTAOffset  = 0x2B // u32, next byte the lock expects
	TLVOTAState   = 0x2C // u8, OTAState*
	TLVOTAReason  = 0x2D // u8, OTAReason*

	TLVCfgTZOffset = 0x47 // i16, minutes east of UTC (default +480)
)

// Results added to the RESULT list.
const (
	ResultLowBattery = 13 // refused: battery below the low threshold (bind, OTA, reset)
	ResultVerifyFail = 14 // OTA image hash or signature wrong
	ResultBusy       = 15 // another OTA session / operation in progress
)

// AlarmResetAttempt: setting key held on a bound lock without authorisation.
const AlarmResetAttempt = 8

// RESET_SCOPE bits. ResetAll returns the lock to the factory (install) state.
const (
	ResetCreds   = 0x01
	ResetConfig  = 0x02
	ResetLogs    = 0x04
	ResetBinding = 0x08
	ResetAll     = 0xFF
)

// BIND_STATE.
const (
	BindUnbound   = 0 // install mode
	BindBound     = 1
	BindPhoneOnly = 2
)

// RESET_CAUSE.
const (
	ResetCausePowerOn  = 0
	ResetCauseWatchdog = 1
	ResetCauseSoftware = 2 // OTA apply, factory reset, command
	ResetCauseBrownout = 3
	ResetCauseFault    = 4
	ResetCausePin      = 5
)

// OTA_STATE.
const (
	OTAIdle       = 0
	OTAReceiving  = 1
	OTAReceived   = 2 // every byte in, not yet verified
	OTAVerified   = 3 // hash + signature checked, waiting for APPLY time
	OTAApplying   = 4 // rebooting into the new image
	OTAConfirmed  = 5 // new image running and confirmed
	OTARolledBack = 6 // new image failed its self-test, previous image back
	OTAFailed     = 7
)

// OTA_REASON.
const (
	OTAReasonNone      = 0
	OTAReasonLowBatt   = 1
	OTAReasonHash      = 2
	OTAReasonSignature = 3
	OTAReasonTooLarge  = 4
	OTAReasonFlash     = 5
	OTAReasonSelfTest  = 6
	OTAReasonAborted   = 7
	OTAReasonIncompat  = 8
	OTAReasonTimeout   = 9
)

var OTAStateNames = []string{"IDLE", "RECEIVING", "RECEIVED", "VERIFIED", "APPLYING", "CONFIRMED", "ROLLED_BACK", "FAILED"}

func init() {
	ResultNames[ResultLowBattery] = "LOW_BATTERY"
	ResultNames[ResultVerifyFail] = "VERIFY_FAIL"
	ResultNames[ResultBusy] = "BUSY"
	AlarmNames[AlarmResetAttempt] = "未授权的恢复出厂尝试"
}

// FwVer packs a firmware version as TLV FW_VER carries it.
func FwVer(major, minor, patch, build uint8) []byte { return []byte{major, minor, patch, build} }
