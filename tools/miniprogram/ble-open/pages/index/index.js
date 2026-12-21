const ble = require('../../utils/ble.js');
const p = require('../../utils/proto.js');

const CFG_KEY = 'cfg';
const KEY_PREFIX = 'key:'; // + lock EUI

function pad(n) { return (n < 10 ? '0' : '') + n; }
function fmtTime(sec) {
  const d = new Date(sec * 1000);
  return `${d.getMonth() + 1}-${pad(d.getDate())} ${pad(d.getHours())}:${pad(d.getMinutes())}`;
}
function now() {
  const d = new Date();
  return `${pad(d.getHours())}:${pad(d.getMinutes())}:${pad(d.getSeconds())}`;
}

Page({
  data: {
    platform: 'http://192.168.1.2:8080',
    lock: '5a00000000010101',
    userId: '1',
    hours: '2',
    admin: false,
    keyInfo: '',
    busy: false,
    scanning: false,
    locks: [],
    result: null,
    logs: [],
  },

  onLoad() {
    const cfg = wx.getStorageSync(CFG_KEY);
    if (cfg) this.setData(cfg);
    this.showKey();
  },

  onUnload() {
    this.stopScan();
    ble.closeAdapter();
  },

  log(s) {
    console.log(s);
    const logs = this.data.logs.concat(`${now()} ${s}`).slice(-80);
    this.setData({ logs });
  },

  clearLog() { this.setData({ logs: [], result: null }); },

  onInput(e) {
    this.setData({ [e.currentTarget.dataset.f]: e.detail.value.trim() });
    this.saveCfg();
  },
  onAdmin(e) { this.setData({ admin: e.detail.value }); this.saveCfg(); },
  saveCfg() {
    const { platform, lock, userId, hours, admin } = this.data;
    wx.setStorageSync(CFG_KEY, { platform, lock, userId, hours, admin });
  },

  lockEui() {
    const l = this.data.lock.toLowerCase();
    if (!/^[0-9a-f]{16}$/.test(l)) throw new Error('锁 EUI 要 16 位十六进制');
    return l;
  },

  cachedKey() {
    const k = wx.getStorageSync(KEY_PREFIX + this.data.lock.toLowerCase());
    if (!k) return null;
    const pub = p.parsePub(p.hexToBytes(k.token_pub));
    return Object.assign({ pub }, k);
  },

  showKey() {
    const k = this.cachedKey();
    if (!k) { this.setData({ keyInfo: '还没有钥匙' }); return; }
    const left = k.pub.validTo - Date.now() / 1000;
    const role = (k.pub.flags & 0x04) ? '宿管' : '住户';
    this.setData({
      keyInfo: `用户 ${k.pub.userId}（${role}），有效至 ${fmtTime(k.pub.validTo)}${left <= 0 ? '，已过期' : ''}`,
    });
  },

  // POST {platform}/api/locks/{lock}/ble-key -> {lock, token_pub, phone_key, valid_to}
  fetchKey() {
    const eui = this.lockEui();
    const base = this.data.platform.replace(/\/+$/, '');
    if (!/^https?:\/\//.test(base)) throw new Error('平台地址要以 http:// 开头');
    const url = `${base}/api/locks/${eui}/ble-key`;
    this.log(`申请钥匙 ${url}`);
    return new Promise((resolve, reject) => {
      wx.request({
        url,
        method: 'POST',
        header: { 'Content-Type': 'application/json' },
        data: { user_id: parseInt(this.data.userId, 10) || 1, hours: parseInt(this.data.hours, 10) || 2, admin: this.data.admin },
        timeout: 8000,
        success: (res) => {
          if (res.statusCode !== 200) {
            reject(new Error(`平台返回 ${res.statusCode}：${typeof res.data === 'string' ? res.data : JSON.stringify(res.data)}`));
            return;
          }
          const k = res.data;
          if (!k || !k.phone_key || !k.token_pub) {
            reject(new Error('平台没有返回 phone_key：平台要更新到 PR 31 之后的版本'));
            return;
          }
          wx.setStorageSync(KEY_PREFIX + eui, { lock: k.lock || eui, token_pub: k.token_pub, phone_key: k.phone_key });
          this.showKey();
          this.log(`拿到钥匙：${this.data.keyInfo}`);
          resolve(this.cachedKey());
        },
        fail: (e) => reject(new Error(`连不上平台（${e.errMsg}）。手机和 Mac 要在同一个 Wi-Fi，地址用 Mac 的局域网 IP；真机预览要打开“开发调试”`)),
      });
    });
  },

  async onFetchKey() {
    if (this.data.busy) return;
    this.setData({ busy: true });
    try { await this.fetchKey(); } catch (e) { this.log(`失败：${e.message}`); } finally { this.setData({ busy: false }); }
  },

  onForgetKey() {
    wx.removeStorageSync(KEY_PREFIX + this.data.lock.toLowerCase());
    this.showKey();
    this.log('已删除本地钥匙');
  },

  async onScan() {
    if (this.data.scanning) { await this.stopScan(); return; }
    const byId = {};
    this.setData({ scanning: true, locks: [] });
    this.log('开始扫描（锁和网关在线时，只有碰过键盘的 30 秒内才看得到）');
    try {
      this.stopFn = await ble.startScan((l) => {
        byId[l.deviceId] = l;
        const locks = Object.keys(byId).map((k) => byId[k]).sort((a, b) => b.rssi - a.rssi);
        this.setData({ locks });
      });
      this.scanTimer = setTimeout(() => this.stopScan(), 15000);
    } catch (e) {
      this.log(`扫描失败：${e.message}`);
      this.setData({ scanning: false });
    }
  },

  async stopScan() {
    clearTimeout(this.scanTimer);
    if (this.stopFn) { const f = this.stopFn; this.stopFn = null; await f(); }
    if (this.data.scanning) { this.setData({ scanning: false }); this.log(`扫描结束，找到 ${this.data.locks.length} 把锁`); }
  },

  onPickLock(e) {
    const l = this.data.locks[e.currentTarget.dataset.i];
    this.setData({ lock: l.eui });
    this.saveCfg();
    this.showKey();
    this.log(`选中锁 ${l.eui}（${l.deviceId}）`);
  },

  // One button: key (cached or fetched) -> find the lock in its phone window -> OPEN.
  async onOpen() {
    if (this.data.busy) return;
    await this.stopScan();
    this.setData({ busy: true, result: null });
    try {
      const eui = this.lockEui();
      let key = this.cachedKey();
      if (!key || key.pub.validTo - Date.now() / 1000 < 60) {
        key = await this.fetchKey();
      } else {
        this.log(`用本地钥匙：${this.data.keyInfo}`);
      }
      this.log(`找锁 ${eui}（10 秒内）…`);
      const l = await ble.findLock(eui, 10000, (s) => this.log(s));
      if (!l) throw new Error('10 秒内没找到开着手机窗口的锁：先碰一下键盘（或串口 pin *），再点开门');
      this.log(`找到 ${l.deviceId} RSSI ${l.rssi}`);
      const r = await ble.openDoor(l.deviceId, key, (s) => this.log(s));
      const ok = r.code === 0 && r.verified;
      this.setData({ result: { ok, title: ok ? '开门成功' : r.name, text: `${r.text}；回执${r.verified ? '校验通过' : '校验失败'}` } });
      this.log(`OPEN: ${r.name} (receipt ${r.verified ? 'verified' : 'NOT verified'})`);
      wx.vibrateShort && wx.vibrateShort({ type: 'medium' });
    } catch (e) {
      this.setData({ result: { ok: false, title: '失败', text: e.message } });
      this.log(`失败：${e.message}`);
    } finally {
      this.setData({ busy: false });
    }
  },
});
