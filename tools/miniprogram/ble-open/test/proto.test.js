// node test/proto.test.js -- checks the JS crypto against the vectors in
// tools/maint/test_slmaint.py (lock-protocol.md 22.2 N4) and FIPS-197.
const assert = require('assert');
const path = require('path');
const { expandKey, encryptBlock } = require(path.join(__dirname, '../utils/aes.js'));
const p = require(path.join(__dirname, '../utils/proto.js'));

const h = p.hexToBytes;
const hex = p.bytesToHex;

// FIPS-197 C.1
assert.strictEqual(hex(encryptBlock(expandKey(h('000102030405060708090a0b0c0d0e0f')),
  h('00112233445566778899aabbccddeeff'))), '69c4e0d86a7b0430d8cdb78070b4c55a');

const EUI = '5a00000000010203';
const ka = Uint8Array.from('fedcba9876543210', (c) => c.charCodeAt(0));
const pub = h('915f0100809c2e6910');
const ascii = (s) => Uint8Array.from(s, (c) => c.charCodeAt(0));
const kph = new Uint8Array([...p.appMac(ka, EUI, new Uint8Array([...ascii('BK1'), ...pub])),
  ...p.appMac(ka, EUI, new Uint8Array([...ascii('BK2'), ...pub]))]);
assert.strictEqual(hex(kph), 'a09f7bb22ab6e919c1971995b70b33b3');

const nl = h('a0a1a2a3a4a5a6a7');
const np = h('b0b1b2b3b4b5b6b7');
assert.strictEqual(hex(p.phoneOpen(kph, EUI, pub, nl, np)),
  '02915f0100809c2e6910b0b1b2b3b4b5b6b767b899a70dd4045e');
assert.strictEqual(hex(p.resultMac(kph, EUI, 0, nl, np)), '1256abe9');

const r = p.checkResult(new Uint8Array([3, 0, 0x12, 0x56, 0xab, 0xe9]), kph, EUI, nl, np);
assert.ok(r.verified && r.name === 'OK');
assert.ok(!p.checkResult(new Uint8Array([3, 0, 0x12, 0x56, 0xab, 0xe8]), kph, EUI, nl, np).verified);

// CHALLENGE and advertising parse (EUI little endian on air)
const ch = p.parseChallenge(new Uint8Array([1, 1, ...p.euiToLE('5a00000000010101'), ...nl]));
assert.strictEqual(ch.eui, '5a00000000010101');
const adv = p.parseAdv(new Uint8Array([0xff, 0xff, 1, 0x20, ...p.euiToLE('5a00000000010101'), 1, 0, 0, 0, 9, 9, 9, 9]).buffer);
assert.ok(adv.phone && adv.eui === '5a00000000010101');
assert.deepStrictEqual(p.parsePub(pub), { userId: 0x015f91, validTo: 0x692e9c80, flags: 0x10 });

assert.strictEqual(hex(p.maintAuth(kph, EUI, pub, nl, np)),
  '04915f0100809c2e6910b0b1b2b3b4b5b6b7aa95b3847d592dc6');
assert.throws(() => p.maintAuth(kph, EUI, new Uint8Array(9), nl, np));
assert.strictEqual(p.parseChallenge(new Uint8Array([1, 2, ...p.euiToLE(EUI), ...nl])), null);
console.log('ok');
