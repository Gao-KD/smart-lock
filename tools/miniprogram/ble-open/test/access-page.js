// Run with Node. Mock WeChat's view, HTTPS and radio boundaries, not the page.
const assert = require('node:assert/strict');
const config = require('../config');
const ble = require('../utils/ble');
const origin = 'https://school.example';
const lock = '5a00000000000001', spare = '5a00000000000002';
const future = new Date(Date.now() + 600000).toISOString().replace('Z', '987654Z');
const identity = { account: 'account-token', valid_to: future, user_id: 45 };
const door = { id: 'door1', role: 'student', room: '一号楼 · 107', action: 'open', lock, valid_to: future, phone_only: true };
const status = { ...door, id: 'status', role: 'warden', action: 'status', room: '二号楼 · 308', lock: spare };
const job = { ...door, id: 'job1', role: 'technician', action: 'replace', spares: [spare] };
const token = 'session-token';
const requests = [], expected = [], replies = [], operations = [], confirmations = [];
let current, clockLost = false;

function page(campusLogin = true, host = origin) {
  if (current) current.onUnload();
  Object.assign(config, { campusLogin, origin: host });
  global.Page = view => {
    current = view;
    view.setData = changes => {
      assert.doesNotMatch(JSON.stringify(changes), /phone_key|session-token|account-token/);
      Object.assign(view.data, changes);
    };
  };
  delete require.cache[require.resolve('../pages/access/access')];
  delete require.cache[require.resolve('../utils/api')];
  require('../pages/access/access');
  current.onLoad();
  current.onShow();
  return current;
}

global.getApp = () => ({});
global.wx = {
  login: o => o.success({ code: 'wx-code' }),
  scanCode: o => o.success({ result: 'A'.repeat(26) }),
  showModal: o => {
    operations.push(o.confirmText);
    o.success({ confirm: confirmations.shift() });
  },
  request: o => {
    requests.push([o.method, o.url, o.header, o.data]);
    const next = replies.shift();
    if (!next || !next.statusCode) return o.fail({});
    o.success(next);
  },
};

ble.findLock = async eui => ({ eui, small: true });
ble.openDoor = async (device, key, log, signTime) => {
  if (clockLost) {
    clockLost = false;
    assert.equal((await signTime('0001020304050607')).time, 'signed');
  }
  operations.push('open ' + device.eui);
  return { verified: key.lock === device.eui, code: 0 };
};
// Both boards announce a pressed button; the page must pick the right one.
ble.findPressed = async () => [lock, spare, '5a0000000000dead'].map(eui => ({ eui }));
ble.prove = async device => 'proof-' + device.eui;
ble.maintain = async device => {
  operations.push('maintain ' + device.eui);
  return ['receipt-' + device.eui];
};

function reply(path, auth, payload, data, statusCode = 200) {
  expected.push(['POST', origin + '/mobile/v1/' + path, auth ? { Authorization: 'Bearer ' + auth } : {}, payload]);
  replies.push({ statusCode, data });
}
const login = items => {
  reply('login', null, { code: 'wx-code' }, identity);
  reply('grants', identity.account, {}, { grants: items });
};
const select = (item, extra = {}) => reply('select', identity.account, { id: item.id }, { ...item, session: token, ...extra });
const choose = (p, item) => p.choose({ currentTarget: { dataset: { id: item.id } } });
function key(user = 45) {
  const pub = Buffer.alloc(9);
  pub.writeUInt32LE(user);
  pub.writeUInt32LE(Math.floor(Date.now() / 1000) + 300, 4);
  reply('key', token, { lock }, { lock, phone_key: 'f'.repeat(32), token_pub: pub.toString('hex') });
}
function verify() {
  assert.deepEqual(requests.splice(0), expected.splice(0));
  assert.equal(replies.length, 0);
}

async function student() {
  const disabled = page(true, '');
  await disabled.login();
  assert.equal(disabled.data.configured, false);
  assert.equal(requests.length, 0);
  const p = page();
  reply('login', null, { code: 'wx-code' }, { binding_code: 'ABCD12345678', expires_at: future });
  await p.login();
  assert.equal(p.data.binding, 'ABCD12345678');
  assert.equal(p.data.user, 0);
  login([door]);
  select(door);
  key();
  await p.login();
  assert.equal(p.data.binding, '');
  assert.equal(p.data.action, 'open');
  assert.ok(p.data.expiry);
  assert.deepEqual(operations, []);
  // A double tap must use one cached key and only send one BLE command.
  await Promise.all([p.operate(), p.operate()]);
  assert.equal(p.data.status, '开门成功');
  assert.deepEqual(operations.splice(0), ['open ' + lock]);
  clockLost = true; // battery changed: the same tap sets the clock and opens
  reply('time', token, { lock, nonce: '0001020304050607' }, { lock, time: 'signed' });
  await p.operate();
  assert.equal(p.data.status, '开门成功');
  assert.deepEqual(operations.splice(0), ['open ' + lock]);
  p.expires = Date.now() - 1;
  p.onShow();
  assert.equal(p.data.expiry, '');
  key(99);
  await p.operate();
  assert.equal(p.data.error, true);
  assert.deepEqual(operations, []);
  reply('key', token, { lock }, null, 401);
  await p.operate();
  assert.equal(p.data.action, '');
  assert.equal(p.session, null);
  reply('logout', identity.account, {}, null, 204);
  await p.logout();
  assert.equal(p.data.user, 0);
  assert.equal(p.account, null);
  verify();
}

async function multiple() {
  const p = page();
  login([]);
  await p.login();
  assert.ok(p.data.loaded && !p.data.grants.length);
  reply('grants', identity.account, {}, { grants: [door, status] });
  await p.refresh();
  p.search({ detail: { value: '308' } });
  assert.deepEqual(p.data.grants.map(g => g.id), ['status']);
  select(status, { lock });
  await choose(p, status);
  assert.ok(p.data.error && !p.data.action);
  select(status);
  await choose(p, status);
  reply('status', token, { lock: spare }, { lock: spare, phone_only: false, link_up: true, battery_mv: 5123 });
  await p.operate();
  assert.match(p.data.status, /5123 mV/);
  assert.deepEqual(operations, []);
  await p.back();
  reply('grants', identity.account, {}, null, 401);
  await p.refresh();
  assert.ok(!p.data.user && !p.data.grants.length);
  verify();
}

async function technician() {
  const p = page();
  login([job]);
  await p.login();
  select(job);
  await choose(p, job);
  confirmations.push(true, false, true, true);
  reply('field', token, { lock: spare }, { lock: spare });
  reply('prepare', token, { lock: spare, proof: 'proof-' + spare }, null, 0);
  await p.operate();
  assert.ok(p.data.error && !p.data.replacement);
  reply('prepare', token, { lock: spare, proof: 'proof-' + spare }, { prepared: spare });
  await p.operate();
  assert.equal(p.data.replacement, spare);
  await p.back();
  select(job, { prepared: spare });
  await choose(p, job);
  assert.equal(p.data.replacement, spare);
  reply('field', token, { lock }, { lock });
  await p.operate(); // Declining destruction must not issue a package.
  assert.deepEqual(operations.splice(0), ['是这把', '确认清除']);
  reply('field', token, { lock }, { lock });
  reply('package', token, { lock, proof: 'proof-' + lock }, { lock });
  const receipt = { lock, relay_up: ['receipt-' + lock] };
  reply('receipts', token, receipt, null, 0);
  await p.operate();
  assert.ok(p.data.pending && p.data.error);
  reply('receipts', token, receipt, { ...job, action: 'activate', lock: spare, completed: false });
  await p.operate();
  assert.equal(p.data.lock, spare);
  assert.equal(p.data.action, 'activate');
  assert.deepEqual(operations.splice(0), ['确认清除', 'maintain ' + lock]);
  reply('field', token, { lock: spare }, { lock: spare });
  reply('package', token, { lock: spare, proof: 'proof-' + spare }, { lock: spare });
  reply('receipts', token, { lock: spare, relay_up: ['receipt-' + spare] }, { completed: true });
  await p.operate();
  assert.deepEqual(operations.splice(0), ['是这把', 'maintain ' + spare]);
  assert.equal(p.data.done, true);
  reply('grants', identity.account, {}, { grants: [] });
  await p.back();
  assert.deepEqual(p.data.grants, []);
  verify();
}

async function lab() {
  const p = page();
  reply('login', null, { code: 'wx-code' }, null, 501);
  await p.login();
  assert.match(p.data.status, /扫描/); // no WeChat login here: the code still works
  reply('exchange', null, { ticket: 'A'.repeat(26) }, { ...door, session: token });
  key();
  await p.scan();
  assert.equal(p.data.action, 'open');
  p.scopeUntil = Date.now() - 1;
  p.onShow();
  assert.ok(!p.session && !p.key && !p.data.action);
  verify();
}

(async () => {
  try {
    await student();
    await multiple();
    await technician();
    await lab();
    console.log('access page ok');
  } finally {
    if (current) current.onUnload();
  }
})().catch(error => { console.error(error); process.exitCode = 1; });
