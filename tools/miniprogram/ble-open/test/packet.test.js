const assert = require('assert').strict;
const { exchange } = require('../utils/packet');
const ble = require('../utils/ble');
const proto = require('../utils/proto');

async function transfer(n, replySize) {
  const id = 9;
  const payload = Uint8Array.from({ length: n }, (_, i) => i + 5);
  const received = [];
  const response = Uint8Array.from({ length: replySize }, (_, i) => i + 6);
  let reads = 0;
  const reply = await exchange(async frame => {
    assert(frame.length <= 20);
    assert.equal(frame[1], id);
    if (frame[0] === 9) {
      assert.equal(frame[2], received.length);
      assert.equal(frame[3], n);
      received.push(...frame.slice(4));
      if (received.length < n) return Uint8Array.of(10, id, received.length);
    } else assert.deepEqual(frame, Uint8Array.of(10, id, reads));
    if (response.length <= 20) return response;
    const part = Uint8Array.of(9, id, reads, replySize, ...response.slice(reads, reads + 16));
    reads += part.length - 4;
    return part;
  }, payload, id, true, 20);
  assert.deepEqual(received, [...payload]);
  assert.deepEqual(reply, response);
}

async function scans() {
  const room = '5a00000000010101', spare = '5a00000000010102';
  const adv = (eui, flags, rssi) => ({
    deviceId: 'id-' + eui, RSSI: rssi,
    advertisData: Uint8Array.of(1, flags, ...proto.euiToLE(eui), ...new Uint8Array(8)).buffer,
  });
  let found, devices = [adv(room, 0xe0, -89), adv(spare, 0xe0, -15)];
  let stops = 0;
  global.wx = {
    openBluetoothAdapter: o => o.success(),
    closeBluetoothAdapter: o => o.success(),
    onBluetoothDeviceFound: listener => { found = listener; },
    offBluetoothDeviceFound: listener => { assert.equal(found, listener); found = null; },
    startBluetoothDevicesDiscovery: o => { o.success(); found({ devices }); },
    stopBluetoothDevicesDiscovery: o => { stops++; o.success(); },
  };
  // Nearest first, both kept: which one is at this door is asked later.
  assert.deepEqual((await ble.findPressed(1)).map(d => d.eui), [spare, room]);
  devices = [adv(room, 0x60, -20), adv(spare, 0xe0, -20)]; // only one button pressed
  assert.deepEqual((await ble.findPressed(1)).map(d => d.eui), [spare]);
  assert.equal(stops, 2);
  await ble.closeAdapter();
  let closed = false;
  global.wx = {
    getDeviceInfo: () => ({ platform: 'android' }),
    createBLEConnection: o => o.success(),
    onBLECharacteristicValueChange: () => {},
    setBLEMTU: o => o.success(),
    getBLEMTU: o => o.success({ mtu: 23 }),
    closeBLEConnection: o => { closed = true; o.success(); },
  };
  await assert.rejects(ble.openDoor({ deviceId: 'legacy' },
    { lock:room, phone_key:'00'.repeat(16), token_pub:'00'.repeat(9) }, () => {}), /20 字节/);
  assert(closed);
}

(async () => {
  for (const n of [18, 20, 21, 26, 32, 127, 128]) {
    for (const up of [6, 20, 21, 25, 32, 128]) await transfer(n, up);
  }
  const data = new Uint8Array(26);
  for (const bad of [[10, 7, 16], [10, 1, 15], [10, 1], [9, 1, 0, 128]]) {
    await assert.rejects(exchange(async () => Uint8Array.from(bad), data, 1, true, 20), /分包/);
  }
  await assert.rejects(exchange(async () => {}, new Uint8Array(129), 1, true, 20), /分包/);
  await assert.rejects(exchange(async () => {}, data, 1, false, 20), /容量不足/);
  await scans();
  console.log('BLE packet boundaries, board selection and legacy MTU ok');
})().catch(e => { console.error(e); process.exitCode = 1; });
