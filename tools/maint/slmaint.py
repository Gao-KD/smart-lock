#!/usr/bin/env python3
"""Bench stand-in for the installer app: a PC with Bluetooth plays the phone
of docs/ble/lock-protocol.md 11.5 (maintenance login, then relay of
platform-sealed commands). The app is only a pipe: it never sees K_app,
and it cannot read or change the relayed messages.

  slmaint.py package --platform http://localhost:8080 --lock 5a00000000010101 \\
      --ops bind,devinfo,status > pkg.json        # platform seals the commands
  slmaint.py run --pkg pkg.json --address C0:11:22:33:44:55 \\
      [--upload http://localhost:8080]             # login, relay, upload replies

`run` needs the lock connectable for phones: install mode (not bound), or
the setup key pressed (Button 2 on the DK) within the last 3 minutes.
Needs: pip install bleak cryptography requests. Bench guide:
docs/ble/nrf54l15-dk-lock-bench.md, section 7.
"""
import argparse
import asyncio
import json
import os
import sys
import urllib.request

from cryptography.hazmat.primitives.ciphers.aead import AESCCM

UUID_PHONE_RX = "5a1b0004-8f2c-4b6e-9d3a-6c0e5b7a1f00"  # phone -> lock, write without response
UUID_PHONE_TX = "5a1b0005-8f2c-4b6e-9d3a-6c0e5b7a1f00"  # lock -> phone, notify

PH_CHALLENGE, PH_RESULT, PH_MAINT_AUTH, PH_RELAY_UP = 0x01, 0x03, 0x04, 0x06
RESULTS = {0: "OK", 1: "EXPIRED", 3: "DENIED"}


def app_mac(key: bytes, eui: int, msg: bytes) -> bytes:
    """slp_app_mac: AES-CCM, empty plaintext, msg as AAD, 8-byte tag,
    nonce = EUI (big endian) | ffffffff | 0x26."""
    nonce = eui.to_bytes(8, "big") + b"\xff\xff\xff\xff" + bytes([0x26])
    return AESCCM(key, tag_length=8).encrypt(nonce, b"", msg)


def maint_auth(kph: bytes, eui: int, pub: bytes, nonce_l: bytes, nonce_p: bytes) -> bytes:
    proof = app_mac(kph, eui, b"BKM" + pub + nonce_l + nonce_p)
    return bytes([PH_MAINT_AUTH]) + pub + nonce_p + proof


def result_mac(kph: bytes, eui: int, result: int, nonce_l: bytes, nonce_p: bytes) -> bytes:
    return app_mac(kph, eui, b"BKR" + bytes([result]) + nonce_l + nonce_p)[:4]


def post(url, body):
    req = urllib.request.Request(url, data=json.dumps(body).encode(), headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=10) as r:
        return json.loads(r.read())


def cmd_package(a):
    pkg = post(f"{a.platform.rstrip('/')}/api/locks/{a.lock}/maint-package",
               {"ops": a.ops.split(","), "hours": a.hours, "scope": a.scope})
    json.dump(pkg, sys.stdout, ensure_ascii=False, indent=1)
    print()
    return 0


async def run(a):
    from bleak import BleakClient  # imported here: `package` and the tests need no Bluetooth

    pkg = json.load(open(a.pkg))
    eui = int(pkg["lock"], 16)
    pub = bytes.fromhex(pkg["token_pub"])
    kph = bytes.fromhex(pkg["phone_key"])
    rx = asyncio.Queue()
    ups = []

    def on_notify(_, data: bytearray):
        rx.put_nowait(bytes(data))

    async def expect(op, what, timeout=5.0):
        while True:
            d = await asyncio.wait_for(rx.get(), timeout)
            if d and d[0] == op:
                return d
            print(f"  (ignored notification {d[:1].hex()})")

    async with BleakClient(a.address, timeout=20.0) as c:
        print(f"connected to {a.address}")
        await c.start_notify(UUID_PHONE_TX, on_notify)  # PHONE_TX first: "I am a phone"
        ch = await expect(PH_CHALLENGE, "CHALLENGE")
        if int.from_bytes(ch[2:10], "little") != eui:
            raise SystemExit(f"this lock is {int.from_bytes(ch[2:10], 'little'):016x}, the package is for {pkg['lock']}")
        nonce_l, nonce_p = ch[10:18], os.urandom(8)
        await c.write_gatt_char(UUID_PHONE_RX, maint_auth(kph, eui, pub, nonce_l, nonce_p), response=False)
        r = await expect(PH_RESULT, "RESULT")
        ok = r[2:6] == result_mac(kph, eui, r[1], nonce_l, nonce_p)
        print(f"maintenance login: {RESULTS.get(r[1], r[1])} (receipt {'verified' if ok else 'NOT verified'})")
        if r[1] != 0 or not ok:
            return 1
        for m in pkg["messages"]:
            await c.write_gatt_char(UUID_PHONE_RX, bytes.fromhex(m["relay"]), response=False)
            try:
                up = await expect(PH_RELAY_UP, "RELAY_UP")
            except asyncio.TimeoutError:
                print(f"  {m['name']}: no reply (lock refused the message?)")
                continue
            ups.append(up.hex())
            print(f"  {m['name']}: reply {len(up) - 1} bytes")
    if a.upload and ups:
        got = post(f"{a.upload.rstrip('/')}/api/locks/{pkg['lock']}/maint-upload", {"relay_up": ups})
        print(f"uploaded {got.get('accepted')} replies to the platform")
    elif ups:
        print(json.dumps({"relay_up": ups}))
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    k = sub.add_parser("package", help="ask the platform for a maintenance package")
    k.add_argument("--platform", required=True)
    k.add_argument("--lock", required=True, help="lock EUI, 16 hex")
    k.add_argument("--ops", default="bind,devinfo", help="bind, status, devinfo, factory-reset")
    k.add_argument("--hours", type=int, default=2)
    k.add_argument("--scope", default="all")
    r = sub.add_parser("run", help="log in at the lock and relay the package")
    r.add_argument("--pkg", required=True)
    r.add_argument("--address", required=True, help="the lock's BLE address (console: 'BLE address ...')")
    r.add_argument("--upload", help="platform URL: hand the lock's replies back")
    a = p.parse_args(argv)
    if a.cmd == "package":
        return cmd_package(a)
    return asyncio.run(run(a))


if __name__ == "__main__":
    sys.exit(main())
