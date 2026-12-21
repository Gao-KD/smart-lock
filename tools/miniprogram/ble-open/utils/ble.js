// Thin promise wrappers over the wx BLE API, and the resident OPEN flow
// (docs/ble/lock-protocol.md 11.4): connect, subscribe PHONE_TX only,
// answer the CHALLENGE with OPEN, verify the RESULT receipt.
const p = require('./proto.js');

function call(fn, opts) {
  return new Promise((resolve, reject) => {
    fn(Object.assign({}, opts, {
      success: resolve,
      fail: (e) => reject(new Error(bleError(e))),
    }));
  });
}

const ERRORS = {
  10000: '蓝牙适配器未初始化',
  10001: '手机蓝牙没开（或微信没有蓝牙权限）',
  10002: '找不到设备',
  10003: '连接失败',
  10004: '没有找到门锁服务',
  10005: '没有找到特征值',
  10006: '连接已断开',
  10008: '系统错误',
  10009: 'Android 版本太低，不支持 BLE',
  10012: '连接超时',
};

function bleError(e) {
  if (!e) return '未知错误';
  const code = e.errCode;
  let msg = ERRORS[code] || e.errMsg || JSON.stringify(e);
  if (/location|定位/i.test(e.errMsg || '')) msg = 'Android 扫描蓝牙要打开系统定位，并允许微信使用位置';
  return code !== undefined ? `${msg} (${code})` : msg;
}

function sleep(ms) { return new Promise((r) => setTimeout(r, ms)); }

let adapterOpen = false;
async function openAdapter() {
  if (adapterOpen) return;
  await call(wx.openBluetoothAdapter, {});
  adapterOpen = true;
}

async function closeAdapter() {
  if (!adapterOpen) return;
  adapterOpen = false;
  try { await call(wx.closeBluetoothAdapter, {}); } catch (e) { /* already closed */ }
}

// Scans for locks; onLock({deviceId, name, rssi, eui, phone, flags}) for every
// advertisement. Returns a stop() function.
async function startScan(onLock) {
  await openAdapter();
  const handler = (res) => {
    res.devices.forEach((d) => {
      const adv = p.parseAdv(d.advertisData);
      if (!adv) return;
      onLock(Object.assign({ deviceId: d.deviceId, name: d.localName || d.name || '', rssi: d.RSSI }, adv));
    });
  };
  wx.onBluetoothDeviceFound(handler);
  // No service filter: the advertisement carries manufacturer data only.
  await call(wx.startBluetoothDevicesDiscovery, { allowDuplicatesKey: true, powerLevel: 'high', interval: 0 });
  return async () => {
    if (wx.offBluetoothDeviceFound) wx.offBluetoothDeviceFound(handler);
    try { await call(wx.stopBluetoothDevicesDiscovery, {}); } catch (e) { /* not scanning */ }
  };
}

// Waits up to ms for a lock with this EUI whose phone window is open.
async function findLock(eui, ms, log) {
  let seenClosed = false;
  let done;
  const found = new Promise((resolve) => { done = resolve; });
  const stop = await startScan((l) => {
    if (l.eui !== eui) return;
    if (!l.phone && !l.unbound) {
      if (!seenClosed) log(`看到锁 ${eui}，但手机窗口没开（flags ${l.flags.toString(16)}），请碰一下键盘`);
      seenClosed = true;
      return;
    }
    done(l);
  });
  const timer = setTimeout(() => done(null), ms);
  const l = await found;
  clearTimeout(timer);
  await stop();
  return l;
}

function randomBytes(n) {
  return new Promise((resolve) => {
    if (wx.getRandomValues) {
      wx.getRandomValues({
        length: n,
        success: (r) => resolve(new Uint8Array(r.randomValues)),
        fail: () => resolve(weakRandom(n)),
      });
    } else {
      resolve(weakRandom(n));
    }
  });
}
function weakRandom(n) {
  // Test tool only: base libraries before 2.22 have no wx.getRandomValues.
  const b = new Uint8Array(n);
  for (let i = 0; i < n; i++) b[i] = Math.floor(Math.random() * 256);
  return b;
}

// Notification queue for PHONE_TX.
function notifyQueue(deviceId) {
  const q = [];
  const waiters = [];
  const handler = (res) => {
    if (res.deviceId !== deviceId || res.characteristicId.toUpperCase() !== p.PHONE_TX) return;
    const d = new Uint8Array(res.value);
    const w = waiters.shift();
    if (w) w(d); else q.push(d);
  };
  wx.onBLECharacteristicValueChange(handler);
  return {
    next(ms) {
      if (q.length) return Promise.resolve(q.shift());
      return new Promise((resolve, reject) => {
        const t = setTimeout(() => {
          const i = waiters.indexOf(fn);
          if (i >= 0) waiters.splice(i, 1);
          reject(new Error('等锁回复超时'));
        }, ms);
        const fn = (d) => { clearTimeout(t); resolve(d); };
        waiters.push(fn);
      });
    },
    async expect(op, ms, log) {
      const end = Date.now() + ms;
      for (;;) {
        const d = await this.next(Math.max(1, end - Date.now()));
        if (d[0] === op) return d;
        log(`忽略通知 ${p.bytesToHex(d.subarray(0, 1))}`);
      }
    },
    close() { if (wx.offBLECharacteristicValueChange) wx.offBLECharacteristicValueChange(handler); },
  };
}

// key: {lock, token_pub, phone_key} as the platform's ble-key returns it.
async function openDoor(deviceId, key, log) {
  const eui = key.lock.toLowerCase();
  const pub = p.hexToBytes(key.token_pub);
  const kph = p.hexToBytes(key.phone_key);
  const sys = wx.getSystemInfoSync ? wx.getSystemInfoSync() : { platform: '' };
  const t0 = Date.now();
  const ms = () => `${Date.now() - t0} ms`;

  log(`连接 ${deviceId} …`);
  await call(wx.createBLEConnection, { deviceId, timeout: 10000 });
  log(`已连接 (${ms()})`);
  const q = notifyQueue(deviceId);
  try {
    if (sys.platform === 'android') {
      // OPEN is 26 bytes, more than the default 20: ask for a bigger ATT MTU.
      // iOS negotiates by itself.
      try {
        const r = await call(wx.setBLEMTU, { deviceId, mtu: 64 });
        log(`MTU ${r.mtu || 64}`);
      } catch (e) {
        log(`设置 MTU 失败：${e.message}（继续试）`);
      }
    }
    await call(wx.getBLEDeviceServices, { deviceId });
    const chars = await call(wx.getBLEDeviceCharacteristics, { deviceId, serviceId: p.SERVICE });
    const ids = chars.characteristics.map((c) => c.uuid.toUpperCase());
    if (ids.indexOf(p.PHONE_TX) < 0 || ids.indexOf(p.PHONE_RX) < 0) throw new Error('锁上没有 PHONE_RX/PHONE_TX 特征值');
    // Only PHONE_TX: subscribing to it first is what makes this a phone connection (11.2).
    await call(wx.notifyBLECharacteristicValueChange, {
      deviceId, serviceId: p.SERVICE, characteristicId: p.PHONE_TX, state: true, type: 'notification',
    });
    log(`已订阅 PHONE_TX，等 CHALLENGE (${ms()})`);

    const ch = p.parseChallenge(await q.expect(p.PH_CHALLENGE, 5000, log));
    if (!ch) throw new Error('CHALLENGE 格式不对');
    log(`CHALLENGE ver ${ch.ver} lock ${ch.eui} nonce_l ${p.bytesToHex(ch.nonceL)}`);
    if (ch.eui !== eui) throw new Error(`连上的锁是 ${ch.eui}，钥匙是给 ${eui} 的`);

    const nonceP = await randomBytes(8);
    const open = p.phoneOpen(kph, eui, pub, ch.nonceL, nonceP);
    log(`发 OPEN ${open.length} 字节`);
    await call(wx.writeBLECharacteristicValue, {
      deviceId, serviceId: p.SERVICE, characteristicId: p.PHONE_RX,
      value: open.buffer, writeType: 'writeNoResponse',
    });
    const r = p.checkResult(await q.expect(p.PH_RESULT, 5000, log), kph, eui, ch.nonceL, nonceP);
    if (!r) throw new Error('RESULT 格式不对');
    log(`RESULT ${r.name} (${ms()})`);
    return r;
  } finally {
    q.close();
    try { await call(wx.closeBLEConnection, { deviceId }); } catch (e) { /* the lock may have hung up first */ }
  }
}

module.exports = { openAdapter, closeAdapter, startScan, findLock, openDoor, sleep };
