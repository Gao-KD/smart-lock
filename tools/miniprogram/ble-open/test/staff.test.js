// node test/staff.test.js -- the button-based install and repair flows of the
// pages, with WeChat, the radio and the platform replaced by scripts.
const assert = require('assert');
const path = require('path');
const at = f => require.resolve(path.join(__dirname, '..', f));
require(at('config.js')).origin = 'https://lock.example';

const NEAR = '5a00000000010101';
const MINE = '5a00000000010202';
const USED = '5a00000000010303';
const later = new Date(Date.now() + 600000).toISOString();
const KEY = 'sl_' + 'k'.repeat(40);

const ble = require(at('utils/ble.js'));
let pressed = [];
let beeps = [];
Object.assign(ble, {
  findPressed: async () => pressed.map((eui, i) => ({ eui, deviceId: eui, rssi: -40 - i, small: true, setup: true, phone: true })),
  findLock: async eui => ({ eui, deviceId: eui, small: true }),
  prove: async (device, q) => { assert.strictEqual(q.lock, device.eui); beeps.push(device.eui); return 'proof-' + device.eui; },
  maintain: async (_, pkg) => ['done-' + pkg.lock],
  closeAdapter: async () => {},
});

let answers = {}; // path -> body or function
let calls = [];
let mine = MINE; // the door the installer stands at
const store = {};
let app = {};
let opened = '';
global.getApp = () => app;
global.wx = {
  getStorageSync: k => store[k], setStorageSync: (k, v) => { store[k] = v; }, removeStorageSync: k => { delete store[k]; },
  navigateTo: ({ url }) => { opened = url; }, navigateBack: () => { opened = 'back'; },
  showModal: ({ content, success }) => success({ confirm: !/尾号/.test(content) || content.includes(mine.slice(-8)) }),
  request: ({ url, data, header, success }) => {
    const p = url.replace('https://lock.example', '');
    calls.push([p, data, header.Authorization]);
    let a = answers[p];
    if (typeof a === 'function') a = a(data);
    if (a === undefined) return success({ statusCode: 403, data: 'no' });
    success(a.code ? { statusCode: a.code, data: a.text } : { statusCode: 200, data: a });
  },
};
function page(file) {
  let def;
  global.Page = d => { def = d; };
  delete require.cache[at(file)];
  require(at(file));
  const p = Object.assign({}, def, { data: Object.assign({}, def.data) });
  p.setData = d => Object.assign(p.data, d);
  return p;
}
const settle = async p => { do { await new Promise(r => setTimeout(r, 5)); } while (p.data.busy); };
const tap = data => ({ currentTarget: { dataset: data } });
const called = p => calls.filter(c => c[0] === p);
const reset = () => { calls = []; beeps = []; opened = ''; };

(async () => {
  Object.assign(answers, {
    '/mobile/v1/staff/me': { name: '安装一组', role: 'installer' },
    '/mobile/v1/staff/boards': b => b.locks.map(lock => ({ lock, known: true, state: lock === USED ? 'bound' : 'registered', building: 'B1', room: '101' })),
    '/mobile/v1/staff/field': b => ({ lock: b.lock, probe: '0b' }),
    '/mobile/v1/staff/install': b => ({ lock: b.lock, gateway: 'gw' }),
  });
  let s = page('pages/staff/staff.js');
  s.onLoad();
  s.data.typed = KEY;
  await s.login();
  assert.strictEqual(store['staff-key'], KEY);
  assert.deepStrictEqual(s.data.actions.map(a => a.id), ['install', 'inspect', 'activate']); // an installer replaces nothing

  // Three doors answer. The nearest is not the one, the third is in use.
  s.choose(tap({ id: 'install' }));
  Object.assign(s.data, { building: 'B1', floor: '2', room: '201' });
  pressed = [NEAR, USED, MINE];
  await s.install();
  assert.strictEqual(s.data.error, false, s.data.status);
  assert.deepStrictEqual(beeps, [NEAR, MINE]);
  assert.deepStrictEqual(called('/mobile/v1/staff/install').map(c => c[1]),
    [{ lock: MINE, proof: 'proof-' + MINE, building: 'B1', floor: 2, room: '201', phone_only: false }]);

  // With a building list the room is picked, not typed, and only free ones.
  answers['/mobile/v1/staff/buildings'] = [
    { building: 'B9', name: 'B9', listed: false, floors: [], taken: [] },
    { building: '东校区 1号楼', campus: '东校区', name: '1号楼', listed: true, taken: ['201'], floors: [{ floor: 1, rooms: ['101'] }, { floor: 2, rooms: ['201', '202', '203'] }] }];
  reset();
  await s.choose(tap({ id: 'install' }));
  assert.strictEqual(s.data.building, ''); // B1 from last time is not on the list
  s.pickBuilding({ detail: { value: '1' } });
  s.pickFloor({ detail: { value: '1' } });
  assert.deepStrictEqual(s.data.freeRooms, ['202', '203']);
  s.pickFree({ detail: { value: '0' } });
  await s.install();
  assert.strictEqual(s.data.error, false, s.data.status);
  const sent = called('/mobile/v1/staff/install')[0][1];
  assert.deepStrictEqual([sent.building, sent.floor, sent.room], ['东校区 1号楼', 2, '202']);
  assert.deepStrictEqual([s.data.room, s.data.freeRooms], ['', ['203']]);
  s.pickBuilding({ detail: { value: '0' } }); // not completed yet: typed as before
  assert.deepStrictEqual([s.data.building, s.data.floors], ['B9', []]);
  delete answers['/mobile/v1/staff/buildings'];
  s = page('pages/staff/staff.js');
  s.onLoad(); await settle(s);
  await s.choose(tap({ id: 'install' }));
  Object.assign(s.data, { building: 'B1', floor: '2' });

  // None of them is it: nothing is registered.
  reset(); pressed = [NEAR]; s.data.room = '202';
  await s.install();
  assert.ok(s.data.error && called('/mobile/v1/staff/install').length === 0);
  reset(); pressed = [USED];
  await s.install();
  assert.ok(/已登记在 B1 101/.test(s.data.status) && beeps.length === 0);

  // Without a gateway the same phone goes on to activate, without a second press.
  reset(); pressed = [MINE];
  const next = { role: 'technician', action: 'activate', lock: MINE, room: 'B1 · 202', phone_only: true, session: 'S1', valid_to: later };
  answers['/mobile/v1/staff/install'] = { lock: MINE, next };
  answers['/mobile/v1/package'] = b => ({ lock: b.lock, messages: [] });
  answers['/mobile/v1/receipts'] = { completed: true };
  await s.install();
  assert.strictEqual(opened, '/pages/access/access');
  let a = page('pages/access/access.js');
  a.onLoad(); await settle(a);
  assert.ok(a.data.done && !a.data.error, a.data.status);
  assert.deepStrictEqual(called('/mobile/v1/package')[0].slice(1), [{ lock: MINE, proof: '' }, 'Bearer S1']);
  assert.strictEqual(beeps.length, 1);
  await a.back();
  a.onUnload();
  assert.strictEqual(opened, 'back');

  // A dead board: only the new one is asked, and the room moves at once.
  reset();
  answers['/mobile/v1/staff/me'] = { name: '维修', role: 'technician' };
  answers['/mobile/v1/staff/rooms'] = [{ lock: USED, state: 'bound', building: 'B1', room: '101' }, { lock: NEAR, state: 'bound', building: 'B2', room: '101' }];
  answers['/mobile/v1/staff/locks/' + USED + '/work-orders'] = { role: 'technician', action: 'replace', lock: USED, room: 'B1 · 101', any_spare: true, old_dead: true, session: 'S2', valid_to: later };
  s = page('pages/staff/staff.js');
  s.onLoad(); await settle(s);
  s.choose(tap({ id: 'replace' })); await settle(s);
  s.search({ detail: { value: 'b1 101' } });
  assert.strictEqual(s.data.rooms.length, 1);
  s.pickRoom(tap({ index: 0 }));
  s.data.oldDead = true;
  await s.start();
  assert.ok(s.data.error); // a reason is required
  s.data.reason = '进水';
  await s.start();
  assert.deepStrictEqual(called('/mobile/v1/staff/locks/' + USED + '/work-orders')[0][1],
    { action: 'replace', keep_panel: true, old_dead: true, reason: '进水' });
  a = page('pages/access/access.js');
  a.onLoad();
  pressed = [USED, NEAR, MINE];
  answers['/mobile/v1/field'] = b => (b.lock === NEAR ? { code: 403, text: 'outside' } : { lock: b.lock, probe: '0b' });
  answers['/mobile/v1/prepare'] = { prepared: MINE, next: Object.assign({}, next, { room: 'B1 · 101', phone_only: false }) };
  await a.operate();
  assert.deepStrictEqual(beeps, [MINE]); // never the old one, nor a board of another room
  assert.ok(!a.data.error && a.data.lock === MINE && a.data.action === 'activate', a.data.status);

  a.onUnload();

  // A withdrawn key leaves the phone.
  answers['/mobile/v1/staff/rooms'] = { code: 401, text: 'unauthorized' };
  await s.loadRooms();
  assert.ok(!store['staff-key'] && !s.data.name);
  console.log('ok');
})().catch(e => { console.error(e); process.exit(1); });
