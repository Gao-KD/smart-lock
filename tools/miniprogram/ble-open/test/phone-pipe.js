// Mock only WeChat transport. The real JS BLE client talks to the C node
// using the messages issued by the Go HTTP tests. No board or radio needed.
const { spawn } = require('child_process');
const { randomBytes } = require('crypto');
const readline = require('readline');
const p = require('../utils/proto');
const client = require('../utils/ble');
const lock = spawn(process.env.SL_BLE_TEST, ['--phone-pipe'], { stdio: ['pipe', 'pipe', 'inherit'] });
const replies = readline.createInterface({ input: lock.stdout })[Symbol.asyncIterator]();
let receive;
async function send(s) {
  lock.stdin.write(s + '\n');
  const { value, done } = await replies.next();
  if (done) throw new Error('C lock exited');
  if (value && value.length > 40) throw new Error('MTU 23 exceeded by notification');
  if (value) receive({ deviceId: 'test', characteristicId: p.PHONE_TX, value: p.hexToBytes(value).buffer });
}
global.wx = {
  getRandomValues: ({ length, success }) => success({ randomValues: randomBytes(length) }),
  createBLEConnection: o => o.success(),
  getBLEDeviceServices: o => o.success(),
  getBLEDeviceCharacteristics: o => o.success({ characteristics: [p.PHONE_RX, p.PHONE_TX].map(uuid => ({ uuid })) }),
  onBLECharacteristicValueChange: fn => { receive = fn; },
  notifyBLECharacteristicValueChange: o => send('connect').then(o.success, o.fail),
  writeBLECharacteristicValue: o => {
    if (o.value.byteLength > 20) throw new Error('MTU 23 exceeded');
    return send(p.bytesToHex(new Uint8Array(o.value))).then(o.success, o.fail);
  },
  closeBLEConnection: o => send('disconnect').then(o.success, o.fail),
};
(async () => {
  const input = readline.createInterface({ input: process.stdin })[Symbol.asyncIterator]();
  const signTime = async nonce => { // the test asks the platform, as the page does
    console.log(JSON.stringify({ sign: nonce }));
    return JSON.parse((await input.next()).value);
  };
  for (let line = await input.next(); !line.done; line = await input.next()) {
    const key = JSON.parse(line.value);
    if (key.clock !== undefined) await send('clock ' + key.clock);
    if (key.probe) await send('setup');
    const call = key.probe ? client.prove : key.messages ? client.maintain : client.openDoor;
    console.log(JSON.stringify(await call({deviceId:'test', small:true, setup:!!key.probe}, key, () => {}, signTime)));
  }
})().catch(err => { console.error(err); process.exitCode = 1; }).finally(() => lock.stdin.end());
