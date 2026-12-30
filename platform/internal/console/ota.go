package console

// OTA driver (docs/ble/lock-protocol.md section 18, 25.3): the platform runs
// one session per lock.
//
//	OTA_BEGIN (K_app) ──▶ lock answers OTA_OFFSET (0, or where it stopped)
//	down/ota blocks (2 KB) ──▶ gateway cuts them into OTA_DATA, follows OTA_ACK,
//	                           asks for the next block on up/ota ("need")
//	up/ota "done" / EVT_OTA RECEIVED ──▶ OTA_APPLY (now or at apply_at)
//	EVT_OTA CONFIRMED ──▶ done;  ROLLED_BACK / FAILED ──▶ failed
//
// A lock that drops off ("link_down") gets OTA_BEGIN again when it is back
// (BOOT / RECONNECT heartbeat), and the lock resumes from its persisted
// offset. OTA_BEGIN and OTA_APPLY are management commands: dispatch parks and
// re-sends them like any other.

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"sort"
	"strconv"
	"strings"
	"time"

	"github.com/Gao-KD/smart-lock/common/slpgo/slp"
	"github.com/Gao-KD/smart-lock/platform/internal/dispatch"
	"github.com/Gao-KD/smart-lock/platform/internal/hqwire"
	"github.com/Gao-KD/smart-lock/platform/internal/store"
)

const (
	otaBlock      = 2048 // fits the nRF52 gateway's MQTT_RX_MAX as base64
	otaMaxImage   = hqwire.MaxImage
	otaMaxRetries = 3
	otaBusyRetry  = 15 * time.Second
)

type otaImage struct {
	ID       string    `json:"id"`
	Version  string    `json:"version"`
	Size     int       `json:"size"`
	SHA256   string    `json:"sha256"`
	Uploaded time.Time `json:"uploaded"`
	FromHQ   bool      `json:"from_hq,omitempty"`
	ver      []byte
	data     []byte
	hash     [32]byte
}

type otaSession struct {
	Image    string    `json:"image"`
	Version  string    `json:"version"`
	OTAID    uint32    `json:"ota_id"`
	Size     uint32    `json:"size"`
	State    string    `json:"state"` // begin, transfer, waiting, applying, confirmed, failed, aborted
	Offset   uint32    `json:"offset"`
	Reason   string    `json:"reason,omitempty"`
	ApplyAt  time.Time `json:"apply_at,omitempty"`
	Gateway  string    `json:"gateway,omitempty"`
	Started  time.Time `json:"started"`
	Updated  time.Time `json:"updated"`
	Retries  int       `json:"retries,omitempty"`
	beginMsg uint32
	applyMsg uint32
	applied  bool
	img      *otaImage
}

// parseFwVer reads "1.3.0" or "1.3.0+7".
func parseFwVer(s string) ([]byte, error) {
	main, build, _ := strings.Cut(s, "+")
	parts := strings.Split(main, ".")
	if len(parts) != 3 {
		return nil, fmt.Errorf("version must look like 1.3.0 or 1.3.0+7")
	}
	out := make([]byte, 4)
	for i, p := range append(parts, build) {
		if p == "" && i == 3 {
			continue
		}
		v, err := strconv.ParseUint(p, 10, 8)
		if err != nil {
			return nil, fmt.Errorf("bad version %q", s)
		}
		out[i] = byte(v)
	}
	return out, nil
}

func (c *Console) addImage(version string, data []byte, fromHQ bool, uploaded time.Time) (*otaImage, error) {
	ver, err := parseFwVer(version)
	if err != nil {
		return nil, err
	}
	if len(data) == 0 || len(data) > otaMaxImage {
		return nil, fmt.Errorf("image must be 1 byte .. %d bytes", otaMaxImage)
	}
	img := newImage(version, ver, data, fromHQ, uploaded)
	if c.iot != nil {
		if err := c.iot.st.PutImage(store.Image{ID: img.ID, Version: version, Uploaded: uploaded, FromHQ: fromHQ}, data); err != nil {
			return nil, err
		}
	}
	c.keepImage(img)
	return img, nil
}

func newImage(version string, ver, data []byte, fromHQ bool, uploaded time.Time) *otaImage {
	img := &otaImage{Version: version, Size: len(data), Uploaded: uploaded, FromHQ: fromHQ, ver: ver, data: data, hash: sha256.Sum256(data)}
	img.SHA256 = hex.EncodeToString(img.hash[:])
	img.ID = img.SHA256[:12]
	return img
}

func (c *Console) keepImage(img *otaImage) {
	c.ops.mu.Lock()
	defer c.ops.mu.Unlock()
	if c.ops.images == nil {
		c.ops.images = map[string]*otaImage{}
	}
	c.ops.images[img.ID] = img
}

func (c *Console) startOTA(eui uint64, imageID string, applyAt time.Time) (*otaSession, error) {
	c.ops.mu.Lock()
	img := c.ops.images[imageID]
	if img == nil {
		c.ops.mu.Unlock()
		return nil, fmt.Errorf("unknown image %q", imageID)
	}
	if c.ops.ota == nil {
		c.ops.ota = map[uint64]*otaSession{}
	}
	if s := c.ops.ota[eui]; s != nil && (s.State == "begin" || s.State == "transfer" || s.State == "applying") {
		c.ops.mu.Unlock()
		return nil, fmt.Errorf("lock already upgrading (%s)", s.State)
	}
	// The low 16 bits travel in every OTA_DATA: make consecutive sessions differ.
	c.ops.otaSeq++
	id := uint32(time.Now().Unix())<<16 | c.ops.otaSeq&0xFFFF
	s := &otaSession{Image: img.ID, Version: img.Version, OTAID: id, Size: uint32(img.Size), State: "begin",
		ApplyAt: applyAt, Started: time.Now(), Updated: time.Now(), img: img}
	c.ops.ota[eui] = s
	c.ops.mu.Unlock()
	if err := c.otaBegin(eui, s); err != nil {
		return nil, err
	}
	c.AddEvent(eui, "cmd", fmt.Sprintf("开始固件升级到 %s（%d 字节，会话 %d）", img.Version, img.Size, id))
	return s, nil
}

func (c *Console) otaBegin(eui uint64, s *otaSession) error {
	tlv := slp.EncodeTLV([]slp.TLV{slp.U32(slp.TLVOTAID, s.OTAID), {Type: slp.TLVFwVer, Value: s.img.ver},
		slp.U32(slp.TLVOTASize, s.Size), {Type: slp.TLVOTAHash, Value: s.img.hash[:]}})
	ids, err := c.Svc.Submit(reqCtx(), []dispatch.Request{{LockEUI: eui, Cmd: slp.CmdOTABegin, TLV: tlv, Priority: dispatch.P2Management}})
	if err != nil {
		return err
	}
	c.ops.mu.Lock()
	s.beginMsg, s.State, s.Updated = ids[0], "begin", time.Now()
	c.ops.mu.Unlock()
	return nil
}

func (c *Console) otaApply(eui uint64, s *otaSession) {
	c.ops.mu.Lock()
	if s.applied {
		c.ops.mu.Unlock()
		return
	}
	s.applied, s.State, s.Offset, s.Updated = true, "applying", s.Size, time.Now()
	tlvs := []slp.TLV{slp.U32(slp.TLVOTAID, s.OTAID)}
	if !s.ApplyAt.IsZero() {
		tlvs = append(tlvs, slp.U32(slp.TLVUnixTime, uint32(s.ApplyAt.Unix())))
	}
	c.ops.mu.Unlock()
	ids, err := c.Svc.Submit(reqCtx(), []dispatch.Request{{LockEUI: eui, Cmd: slp.CmdOTAApply, TLV: slp.EncodeTLV(tlvs), Priority: dispatch.P2Management}})
	c.ops.mu.Lock()
	if err != nil {
		s.State, s.Reason = "failed", err.Error()
	} else {
		s.applyMsg = ids[0]
	}
	c.ops.mu.Unlock()
}

type otaDown struct {
	LockEUI string `json:"lock_eui"`
	OTAID   uint32 `json:"ota_id"`
	Offset  uint32 `json:"offset"`
	Size    uint32 `json:"size"`
	Data    []byte `json:"data"`
}

// otaSendBlock publishes the block at off to the lock's current gateway.
func (c *Console) otaSendBlock(eui uint64, s *otaSession, off uint32) {
	c.mu.Lock()
	gw, _ := c.Reg.Routes.Get(eui)
	if l := c.locks[eui]; gw == "" && l != nil {
		gw = l.Gateway
	}
	c.mu.Unlock()
	c.ops.mu.Lock()
	if off >= s.Size {
		c.ops.mu.Unlock()
		return
	}
	end := off + otaBlock
	if end > s.Size {
		end = s.Size
	}
	s.State, s.Offset, s.Gateway, s.Updated = "transfer", off, gw, time.Now()
	b, _ := json.Marshal(otaDown{LockEUI: fmt.Sprintf("%016x", eui), OTAID: s.OTAID, Offset: off, Size: s.Size, Data: s.img.data[off:end]})
	pub := c.PublishRaw
	c.ops.mu.Unlock()
	if pub == nil || gw == "" {
		c.otaFail(eui, s, "no MQTT publisher / route")
		return
	}
	pub("sl/v1/"+c.Tenant+"/"+gw+"/down/ota", b)
}

func (c *Console) otaFail(eui uint64, s *otaSession, reason string) {
	c.ops.mu.Lock()
	s.State, s.Reason, s.Updated = "failed", reason, time.Now()
	c.ops.mu.Unlock()
	c.AddEvent(eui, "alarm", "固件升级失败: "+reason)
}

func (c *Console) otaSessionFor(eui uint64) *otaSession {
	c.ops.mu.Lock()
	defer c.ops.mu.Unlock()
	return c.ops.ota[eui]
}

var otaReasons = []string{"", "电量低", "镜像哈希不符", "签名错误", "镜像过大", "存储写失败", "新固件自检失败", "已中止", "硬件不兼容", "等待应用超时"}

func otaReasonText(m *slp.AppMsg) string {
	if r, ok := m.U8(slp.TLVOTAReason); ok && int(r) < len(otaReasons) {
		return otaReasons[r]
	}
	return ""
}

// otaOnUplink follows the session on the lock's answers and events.
func (c *Console) otaOnUplink(eui uint64, m *slp.AppMsg) {
	s := c.otaSessionFor(eui)
	if s == nil {
		return
	}
	c.ops.mu.Lock()
	state, beginMsg, applyMsg := s.State, s.beginMsg, s.applyMsg
	c.ops.mu.Unlock()
	if state == "aborted" {
		return
	}
	switch {
	case m.Cmd == slp.RspResult && m.MsgID == beginMsg && state == "begin":
		res, _ := m.U8(slp.TLVResult)
		if res != slp.ResultOK && res != slp.ResultDuplicate {
			c.otaFail(eui, s, "OTA_BEGIN: "+slp.ResultNames[res])
			return
		}
		if res == slp.ResultDuplicate {
			// The lock already answered this OTA_BEGIN (the result got lost):
			// ask again with a new message id to learn the offset.
			_ = c.otaBegin(eui, s)
			return
		}
		off, _ := m.U32(slp.TLVOTAOffset)
		st, _ := m.U8(slp.TLVOTAState)
		switch st {
		case slp.OTAConfirmed:
			c.ops.mu.Lock()
			s.State, s.Reason, s.Offset, s.Updated = "confirmed", "门锁已经是这个版本", s.Size, time.Now()
			c.ops.mu.Unlock()
		case slp.OTAReceived, slp.OTAVerified:
			c.otaApply(eui, s)
		default:
			c.otaSendBlock(eui, s, off)
		}
	case m.Cmd == slp.RspResult && m.MsgID == applyMsg && applyMsg != 0:
		res, _ := m.U8(slp.TLVResult)
		if res != slp.ResultOK && res != slp.ResultDuplicate {
			c.otaFail(eui, s, "OTA_APPLY: "+slp.ResultNames[res])
		}
	case m.Cmd == slp.EvtOTA:
		id, _ := m.U32(slp.TLVOTAID)
		st, _ := m.U8(slp.TLVOTAState)
		if id != s.OTAID {
			return
		}
		ver, _ := m.Find(slp.TLVFwVer)
		switch st {
		case slp.OTAReceived:
			c.otaApply(eui, s)
		case slp.OTAConfirmed:
			c.ops.mu.Lock()
			s.State, s.Updated = "confirmed", time.Now()
			c.ops.mu.Unlock()
			c.AddEvent(eui, "cmd", "固件升级完成，新版本 "+fwVer(ver)+" 已确认")
		case slp.OTARolledBack, slp.OTAFailed:
			c.otaFail(eui, s, fmt.Sprintf("门锁报告 %s %s（当前版本 %s）", slp.OTAStateNames[st], otaReasonText(m), fwVer(ver)))
		}
	case m.Cmd == slp.EvtHeartbeat && state == "waiting":
		if r, _ := m.U8(slp.TLVHBReason); r == slp.HBReconnect || r == slp.HBBoot {
			_ = c.otaBegin(eui, s) // resume from the lock's persisted offset
		}
	}
}

type otaProgress struct {
	LockEUI    string `json:"lock_eui"`
	OTAID      uint32 `json:"ota_id"`
	NextOffset uint32 `json:"next_offset"`
	State      string `json:"state"`
	Reason     string `json:"reason"`
}

// onOTAProgress handles up/ota from a gateway.
func (c *Console) onOTAProgress(gateway string, payload []byte) {
	var p otaProgress
	if json.Unmarshal(payload, &p) != nil {
		return
	}
	eui, err := strconv.ParseUint(p.LockEUI, 16, 64)
	if err != nil {
		return
	}
	s := c.otaSessionFor(eui)
	if s == nil || s.OTAID != p.OTAID {
		return
	}
	c.ops.mu.Lock()
	if s.State == "aborted" {
		c.ops.mu.Unlock()
		return
	}
	s.Offset, s.Updated = p.NextOffset, time.Now()
	c.ops.mu.Unlock()
	switch p.State {
	case "need":
		c.otaSendBlock(eui, s, p.NextOffset)
	case "done":
		c.otaApply(eui, s)
	case "link_down":
		c.ops.mu.Lock()
		s.State, s.Reason = "waiting", "门锁断开，重连后续传"
		c.ops.mu.Unlock()
	case "busy":
		time.AfterFunc(otaBusyRetry, func() { c.otaSendBlock(eui, s, p.NextOffset) })
	case "stale", "failed", "not_bound":
		c.ops.mu.Lock()
		s.Retries++
		retry := s.Retries <= otaMaxRetries
		c.ops.mu.Unlock()
		if !retry {
			c.otaFail(eui, s, fmt.Sprintf("网关 %s: %s %s", gateway, p.State, p.Reason))
			return
		}
		_ = c.otaBegin(eui, s)
	}
}

func (c *Console) registerOTA(mux *http.ServeMux) {
	// Upload a signed image: raw body, ?version=1.3.0+0
	mux.HandleFunc("POST /api/ota/images", func(w http.ResponseWriter, r *http.Request) {
		data, err := io.ReadAll(io.LimitReader(r.Body, otaMaxImage+1))
		if err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		img, err := c.addImage(r.URL.Query().Get("version"), data, false, time.Now())
		if err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		writeJSON(w, http.StatusCreated, img)
	})
	mux.HandleFunc("GET /api/ota/images", func(w http.ResponseWriter, r *http.Request) {
		c.ops.mu.Lock()
		out := make([]*otaImage, 0, len(c.ops.images))
		for _, img := range c.ops.images {
			out = append(out, img)
		}
		c.ops.mu.Unlock()
		sort.Slice(out, func(i, j int) bool { return out[i].Uploaded.Before(out[j].Uploaded) })
		writeJSON(w, http.StatusOK, out)
	})
	mux.HandleFunc("POST /api/locks/{lock}/ota", c.withLock(func(w http.ResponseWriter, r *http.Request, eui uint64) {
		var b struct {
			Image   string    `json:"image_id"`
			ApplyAt time.Time `json:"apply_at"` // optional, e.g. tonight 03:00
		}
		if !decode(w, r, &b) {
			return
		}
		s, err := c.startOTA(eui, b.Image, b.ApplyAt)
		if err != nil {
			http.Error(w, err.Error(), http.StatusConflict)
			return
		}
		c.ops.mu.Lock()
		v := *s
		c.ops.mu.Unlock()
		writeJSON(w, http.StatusAccepted, v)
	}))
	mux.HandleFunc("GET /api/locks/{lock}/ota", c.withLock(func(w http.ResponseWriter, r *http.Request, eui uint64) {
		c.ops.mu.Lock()
		s := c.ops.ota[eui]
		var v otaSession
		if s != nil {
			v = *s
		}
		c.ops.mu.Unlock()
		if s == nil {
			http.Error(w, "no OTA session", http.StatusNotFound)
			return
		}
		writeJSON(w, http.StatusOK, v)
	}))
	mux.HandleFunc("POST /api/locks/{lock}/ota/abort", c.withLock(func(w http.ResponseWriter, r *http.Request, eui uint64) {
		s := c.otaSessionFor(eui)
		var id uint32
		if s != nil {
			c.ops.mu.Lock()
			id, s.State, s.Reason, s.Updated = s.OTAID, "aborted", "平台中止", time.Now()
			c.ops.mu.Unlock()
		}
		c.submit(w, eui, slp.CmdOTAAbort, slp.EncodeTLV([]slp.TLV{slp.U32(slp.TLVOTAID, id)}), dispatch.P2Management)
	}))
}
