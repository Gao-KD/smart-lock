// Thin promise wrappers over the wx BLE API, and the resident OPEN flow
// (docs/ble/lock-protocol.md 11.4): connect, subscribe PHONE_TX only,
// answer the CHALLENGE with OPEN, verify the RESULT receipt.
const p = require('./proto.js');
const packet = require('./packet');

function call(fn, opts, timeout = 12000) {
  return new Promise((resolve, reject) => {
    if (typeof fn !== 'function') return reject(new Error('微信版本不支持此蓝牙功能'));
    const timer = setTimeout(() => reject(new Error('蓝牙操作超时，请先核对门锁状态')), timeout);
    try {
      fn(Object.assign({}, opts, {
        success: value => { clearTimeout(timer); resolve(value); },
        fail: e => { clearTimeout(timer); reject(new Error(bleError(e))); },
      }));
    } catch (e) { clearTimeout(timer); reject(e); }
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
  try {
    await call(wx.startBluetoothDevicesDiscovery, { allowDuplicatesKey: true, powerLevel: 'high', interval: 0 });
  } catch (e) {
    if (wx.offBluetoothDeviceFound) wx.offBluetoothDeviceFound(handler);
    throw e;
  }
  return async () => {
    if (wx.offBluetoothDeviceFound) wx.offBluetoothDeviceFound(handler);
    try { await call(wx.stopBluetoothDevicesDiscovery, {}); } catch (e) { /* not scanning */ }
  };
}

// Waits up to ms for a lock with this EUI whose phone window is open.
async function findLock(eui, ms, log, setup = false) {
  let seenClosed = false;
  let done;
  const found = new Promise((resolve) => { done = resolve; });
  const stop = await startScan((l) => {
    if (l.eui !== eui) return;
    if (setup && (!l.setup || !l.small || !l.phone)) return;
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

// Only an allocated mainboard with a fresh indoor-button advertisement
// can be selected. Never choose the strongest signal in a corridor.
async function findServiceBoard(allowed, ms = 3500) {
  const seen = new Map();
  const stop = await startScan(device => {
    if (device.setup && device.small && device.phone && allowed.includes(device.eui)) {
      seen.set(device.deviceId + '/' + device.eui, device);
    }
  });
  try { await sleep(ms); } finally { await stop(); }
  if (!seen.size) throw new Error('未发现工单指定主板，请短按室内设置键再搜索，并确认固件支持现场核验');
  if (seen.size !== 1) throw new Error('有多块主板同时处于维修状态，请只保留目标板后重试');
  return seen.values().next().value;
}

function randomBytes(n) {
  return new Promise((resolve, reject) => {
    const fail = () => reject(new Error('无法获取安全随机数，请升级微信后重试'));
    if (!wx.getRandomValues) return fail();
    wx.getRandomValues({
      length: n,
      success: (r) => {
        const bytes = new Uint8Array(r.randomValues);
        if (bytes.length === n) resolve(bytes);
        else fail();
      },
      fail,
    });
  });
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

// The legacy firmware cannot reassemble small packets. Never assume that
// a requested MTU was negotiated, or that an oversized write will fail fast.
async function legacyCapacity(deviceId, required) {
  const sys = wx.getDeviceInfo ? wx.getDeviceInfo() : (wx.getSystemInfoSync ? wx.getSystemInfoSync() : {});
  if (sys.platform === 'android' && wx.setBLEMTU) {
    try { await call(wx.setBLEMTU, { deviceId, mtu: Math.max(64, required + 3) }, 2000); }
    catch (_) { /* read the actual link below */ }
  }
  let mtu = 23;
  if (wx.getBLEMTU) {
    try {
      const info = await call(wx.getBLEMTU, { deviceId, writeType: 'writeNoResponse' }, 2000);
      if (Number.isInteger(info.mtu) && info.mtu >= 23) mtu = info.mtu;
    } catch (_) { /* default only */ }
  }
  if (mtu - 3 < required) {
    throw new Error('当前蓝牙单包仅能传 ' + (mtu - 3) + ' 字节，请升级门锁分包固件');
  }
  return mtu - 3;
}

async function transact(device, key, log, maintenance) {
  const deviceId = typeof device === 'string' ? device : device.deviceId;
  const small = device.small === true;
  const eui = key.lock.toLowerCase();
  const probe = key.probe ? p.hexToBytes(key.probe) : null;
  if (probe && (!small || !device.setup || probe.length !== 17 || probe[0] !== 11)) {
    throw new Error('请在主板上短按室内设置键');
  }
  const pub = probe ? null : p.hexToBytes(key.token_pub);
  const kph = probe ? null : p.hexToBytes(key.phone_key);
  if (!probe && (pub.length !== 9 || kph.length !== 16 || pub[8] !== (maintenance ? 0x10 : 0))) {
    throw new Error('授权格式或用途不符');
  }
  log('连接门锁');
  await call(wx.createBLEConnection, { deviceId, timeout: 10000 });
  const q = notifyQueue(deviceId);
  try {
    const capacity = small ? 20 : await legacyCapacity(deviceId, maintenance ? 128 : 26);
    await call(wx.getBLEDeviceServices, { deviceId });
    const chars = await call(wx.getBLEDeviceCharacteristics, { deviceId, serviceId: p.SERVICE });
    const ids = chars.characteristics.map(c => c.uuid.toUpperCase());
    if (!ids.includes(p.PHONE_TX) || !ids.includes(p.PHONE_RX)) throw new Error('门锁不支持手机服务');
    await call(wx.notifyBLECharacteristicValueChange, {
      deviceId, serviceId: p.SERVICE, characteristicId: p.PHONE_TX, state: true, type: 'notification',
    });
    const ch = p.parseChallenge(await q.expect(p.PH_CHALLENGE, 5000, log));
    if (!ch || ch.eui !== eui) throw new Error('蓝牙设备与授权门锁不符');
    // Avoid immediately writing after enabling notifications on Android.
    await sleep(80);
    const send = async bytes => {
      await call(wx.writeBLECharacteristicValue, {
        deviceId, serviceId: p.SERVICE, characteristicId: p.PHONE_RX,
        value: bytes.slice().buffer, writeType: 'writeNoResponse',
      }, 2500);
      return q.next(2500);
    };
    if (probe) {
      const reply = await send(probe);
      if (reply.length !== 10 || reply[0] !== 12) throw new Error('主板未确认现场操作');
      return p.bytesToHex(reply);
    }
    const nonceP = await randomBytes(8);
    const login = (maintenance ? p.maintAuth : p.phoneOpen)(kph, eui, pub, ch.nonceL, nonceP);
    let id = 1;
    const r = p.checkResult(await packet.exchange(send, login, id, small, capacity), kph, eui, ch.nonceL, nonceP);
    if (!r) throw new Error('门锁回执格式不符');
    if (!maintenance) return r;
    if (!r.verified || r.code !== 0) throw new Error('维修认证失败，请检查工单和锁时间');
    const receipts = [];
    for (const cmd of key.messages) {
      const down = p.hexToBytes(cmd.relay_down);
      if (down.length > 128 || down[0] !== 5) throw new Error('维修指令格式不符');
      log(cmd.name);
      const up = await packet.exchange(send, down, ++id, small, capacity);
      if (up.length < 22 || up[0] !== 6 || up[5] !== 0x80 ||
          new DataView(up.buffer, up.byteOffset).getUint32(6, true) !== cmd.msg_id) {
        throw new Error('回执与工单不匹配');
      }
      receipts.push(p.bytesToHex(up));
    }
    return receipts;
  } finally {
    q.close();
    try { await call(wx.closeBLEConnection, { deviceId }, 2000); } catch (_) { /* already closed */ }
  }
}

const openDoor = (device, key, log) => transact(device, key, log, false);
const maintain = (device, pkg, log) => transact(device, pkg, log, true);
const prove = (device, challenge, log) => transact(device, challenge, log, true);

module.exports = { openAdapter, closeAdapter, startScan, findLock, findServiceBoard, openDoor, maintain, prove, sleep };
