// Phone side of the resident BLE key (docs/ble/lock-protocol.md 11.3-11.4).
// Same algorithm as tools/maint/slmaint.py open and common/slpgo/ble.
const { expandKey, encryptBlock } = require('./aes.js');

const SERVICE = '5A1B0001-8F2C-4B6E-9D3A-6C0E5B7A1F00';
const PHONE_RX = '5A1B0004-8F2C-4B6E-9D3A-6C0E5B7A1F00'; // phone -> lock, write without response
const PHONE_TX = '5A1B0005-8F2C-4B6E-9D3A-6C0E5B7A1F00'; // lock -> phone, notify

const PH_CHALLENGE = 0x01;
const PH_OPEN = 0x02;
const PH_RESULT = 0x03;
const PH_TIME = 0x0d;
const PH_TIME_RSP = 0x0e;
const ADV_FLAG_PHONE = 0x20;

// lock-protocol.md 20.3
const RESULTS = {
  0: 'OK', 1: 'EXPIRED', 2: 'DUPLICATE', 3: 'DENIED', 8: 'DOUBLE_LOCKED',
  9: 'LOCKED_OUT', 10: 'FROZEN', 11: 'SCHEDULE',
};
const RESULT_TEXT = {
  0: '开门成功', 1: '钥匙过期（看锁和手机的时间是否对上）', 2: '重复', 3: '拒绝（钥匙不对或不是这把锁）',
  8: '室内反锁，外面打不开', 9: '锁定中（错误次数太多）', 10: '已冻结', 11: '不在允许的时段',
};

function hexToBytes(h) {
  h = h.replace(/[^0-9a-fA-F]/g, '');
  if (h.length % 2) throw new Error('bad hex');
  const b = new Uint8Array(h.length / 2);
  for (let i = 0; i < b.length; i++) b[i] = parseInt(h.substr(2 * i, 2), 16);
  return b;
}

function bytesToHex(b) {
  let s = '';
  for (let i = 0; i < b.length; i++) s += (b[i] < 16 ? '0' : '') + b[i].toString(16);
  return s;
}

function concat(...parts) {
  let n = 0;
  parts.forEach((p) => { n += p.length; });
  const out = new Uint8Array(n);
  let o = 0;
  parts.forEach((p) => { out.set(p, o); o += p.length; });
  return out;
}

function ascii(s) {
  return Uint8Array.from(s, (c) => c.charCodeAt(0));
}

// EUI as 16 hex chars (big-endian, as the platform writes it) <-> 8 bytes little endian on air.
function euiToLE(euiHex) {
  return hexToBytes(euiHex.padStart(16, '0')).reverse();
}
function euiFromLE(b) {
  return bytesToHex(Uint8Array.from(b).reverse());
}

// slp_app_mac: AES-CCM with empty plaintext, msg as AAD, 8-byte tag,
// nonce = EUI (big endian) | ffffffff | 0x26 (13 bytes, so L = 2).
function appMac(key, euiHex, msg) {
  const rk = expandKey(key);
  const nonce = concat(hexToBytes(euiHex.padStart(16, '0')), Uint8Array.of(0xff, 0xff, 0xff, 0xff, 0x26));
  // B0: flags = Adata | ((M-2)/2)<<3 | (L-1) = 0x40 | 0x18 | 0x01, payload length 0.
  const b0 = concat(Uint8Array.of(msg.length ? 0x59 : 0x19), nonce, Uint8Array.of(0, 0));
  let x = encryptBlock(rk, b0);
  if (msg.length >= 0xff00) throw new Error('AAD too long');
  const a = msg.length ? concat(Uint8Array.of(msg.length >> 8, msg.length & 0xff), msg) : new Uint8Array(0);
  for (let off = 0; off < a.length; off += 16) {
    const blk = new Uint8Array(16);
    blk.set(a.subarray(off, off + 16));
    for (let i = 0; i < 16; i++) blk[i] ^= x[i];
    x = encryptBlock(rk, blk);
  }
  const s0 = encryptBlock(rk, concat(Uint8Array.of(0x01), nonce, Uint8Array.of(0, 0)));
  const tag = new Uint8Array(8);
  for (let i = 0; i < 8; i++) tag[i] = x[i] ^ s0[i];
  return tag;
}

// OPEN (11.4): 02 | pub | nonce_p | app_mac(K_ph, EUI, "BKO"|pub|nonce_l|nonce_p)
function maintAuth(kph, euiHex, pub, nonceL, nonceP) {
  if (pub.length !== 9 || pub[8] !== 0x10) throw new Error('工单授权类型不匹配');
  const proof = appMac(kph, euiHex, concat(ascii('BKM'), pub, nonceL, nonceP));
  return concat(Uint8Array.of(4), pub, nonceP, proof);
}

function phoneOpen(kph, euiHex, pub, nonceL, nonceP) {
  const proof = appMac(kph, euiHex, concat(ascii('BKO'), pub, nonceL, nonceP));
  return concat(Uint8Array.of(PH_OPEN), pub, nonceP, proof);
}

// RESULT.mac = first 4 bytes of app_mac(K_ph, EUI, "BKR"|result|nonce_l|nonce_p)
function resultMac(kph, euiHex, result, nonceL, nonceP) {
  return appMac(kph, euiHex, concat(ascii('BKR'), Uint8Array.of(result), nonceL, nonceP)).subarray(0, 4);
}

// CHALLENGE: 01 | ver | EUI u64 LE | nonce_l[8]
function parseChallenge(d) {
  if (d.length !== 18 || d[0] !== PH_CHALLENGE || d[1] !== 1) return null;
  return { ver: d[1], eui: euiFromLE(d.subarray(2, 10)), nonceL: d.slice(10, 18) };
}

// RESULT: 03 | result | mac[4]
function checkResult(d, kph, euiHex, nonceL, nonceP) {
  if (d.length !== 6 || d[0] !== PH_RESULT) return null;
  const want = resultMac(kph, euiHex, d[1], nonceL, nonceP);
  let ok = true;
  for (let i = 0; i < 4; i++) if (want[i] !== d[2 + i]) ok = false;
  return { code: d[1], name: RESULTS[d[1]] || ('result ' + d[1]), text: RESULT_TEXT[d[1]] || '', verified: ok };
}

// Advertising manufacturer data (6.1): [ff ff] 01 | flags | EUI LE 8 | ctr u32 | mac[4].
// WeChat gives the manufacturer data with the company ID on both platforms;
// accept it without, too, in case a base library strips it.
function parseAdv(buf) {
  if (!buf) return null;
  let d = new Uint8Array(buf);
  if (d.length === 20 && d[0] === 0xff && d[1] === 0xff) d = d.subarray(2);
  if (d.length !== 18 || d[0] !== 0x01) return null;
  return {
    flags: d[1],
    small: (d[1] & 0x40) !== 0,
    setup: (d[1] & 0x80) !== 0,
    phone: (d[1] & ADV_FLAG_PHONE) !== 0,
    unbound: (d[1] & 0x10) !== 0,
    eui: euiFromLE(d.subarray(2, 10)),
  };
}

// pub = USER_ID u32 | VALID_TO u32 | FLAGS u8 (little endian)
function parsePub(pub) {
  const u32 = (o) => (pub[o] | (pub[o + 1] << 8) | (pub[o + 2] << 16) | (pub[o + 3] << 24)) >>> 0;
  return { userId: u32(0), validTo: u32(4), flags: pub[8] };
}

module.exports = {
  SERVICE, PHONE_RX, PHONE_TX, PH_CHALLENGE, PH_RESULT, PH_TIME, PH_TIME_RSP, RESULTS,
  hexToBytes, bytesToHex, appMac, phoneOpen, maintAuth, resultMac,
  parseChallenge, checkResult, parseAdv, parsePub, euiToLE,
};
