#!/usr/bin/env python3
"""Production-line provisioning ("写号") for smart-lock gateways and locks.

Every unit gets the same firmware image; this tool gives it its identity over
the factory serial port, then writes one row per unit to an import file for
the platform and one QR label. Flow and formats: docs/manufacturing.md.

  slprov.py gateway --port /dev/ttyACM0 --pubkey import.pub --out batch.csv \
      --tenant school-a --broker 10.0.0.5:1883 [--ntp 10.0.0.5] [--mqtt-random]
  slprov.py lock    --port /dev/ttyACM0 --pubkey import.pub --out batch.csv
  slprov.py labels  --in batch.csv --html labels.html

Per unit: read the chip ID (`devid`) as the EUI, generate fresh random keys,
write them, `save`, wait for the restart, check `info` says provisioned and
`kcv` matches the keys (the device never prints a key, only its check value),
then append the row. Keys exist in clear only in this process's memory and
on the wire to the device; the import file holds them encrypted to the
platform's import public key (X25519 + HKDF-SHA256 + AES-256-GCM), so neither
the file nor the factory PC can give them back. Nothing secret is logged.
"""
import argparse
import base64
import csv
import datetime as dt
import html
import json
import os
import re
import secrets
import sys
import time

from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PrivateKey, X25519PublicKey
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from cryptography.hazmat.primitives.kdf.hkdf import HKDF
from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat

COLUMNS = ["kind", "eui", "model", "hw", "fw", "id", "tenant", "ble_addr", "addr_type", "batch", "created_at", "secret"]
IMPORT_INFO = b"smart-lock import v1"
LABEL_PREFIX = {"lock": "SL1:L:", "gateway": "SL1:G:"}


class ProvError(Exception):
    pass


# ---------------------------------------------------------------- crypto

def kcv(key: bytes) -> str:
    """Key check value: AES-128(key, 16 x 0x00), first 3 bytes, hex."""
    enc = Cipher(algorithms.AES(key), modes.ECB()).encryptor()
    return (enc.update(bytes(16)) + enc.finalize())[:3].hex()


def load_pubkey(path: str) -> X25519PublicKey:
    with open(path) as f:
        raw = bytes.fromhex(f.read().strip())
    if len(raw) != 32:
        raise ProvError(f"{path}: want 64 hex digits (platform importkey)")
    return X25519PublicKey.from_public_bytes(raw)


def seal_secret(pub: X25519PublicKey, kind: str, eui: str, plain: bytes) -> str:
    eph = X25519PrivateKey.generate()
    eph_pub = eph.public_key().public_bytes(Encoding.Raw, PublicFormat.Raw)
    pub_raw = pub.public_bytes(Encoding.Raw, PublicFormat.Raw)
    shared = eph.exchange(pub)
    key = HKDF(algorithm=hashes.SHA256(), length=32, salt=eph_pub + pub_raw, info=IMPORT_INFO).derive(shared)
    nonce = secrets.token_bytes(12)
    ct = AESGCM(key).encrypt(nonce, plain, f"SLIMP1|{kind}|{eui}".encode())
    return base64.b64encode(eph_pub + nonce + ct).decode()


# ---------------------------------------------------------------- serial

def is_error(line):
    """Error answer of the factory console: 'err <reason>' (19.1), or '?' from
    older firmware."""
    return line.startswith("err ") or line == "err" or line.startswith("?")


class Device:
    """Line-oriented factory console: one command, one answer line with a
    known prefix. Lines are never logged (the device echoes what is typed,
    including keys)."""

    def __init__(self, port, baud=115200, timeout=3.0, verbose=False):
        import serial  # pyserial
        self.ser = serial.Serial(port, baud, timeout=0.1)
        self.timeout = timeout
        self.verbose = verbose

    def close(self):
        self.ser.close()

    def _lines(self, deadline):
        buf = b""
        while time.monotonic() < deadline:
            chunk = self.ser.read(256)
            if not chunk:
                continue
            buf += chunk
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                yield line.decode(errors="replace").strip()

    def drain(self, quiet=0.3):
        end = time.monotonic() + 5
        last = time.monotonic()
        while time.monotonic() < end and time.monotonic() - last < quiet:
            if self.ser.read(256):
                last = time.monotonic()

    def send(self, line):
        self.ser.reset_input_buffer()
        self.ser.write(line.encode() + b"\r\n")
        self.ser.flush()

    def query(self, cmd, prefix, timeout=None):
        """Send cmd, return the first answer line starting with prefix."""
        self.send(cmd)
        deadline = time.monotonic() + (timeout or self.timeout)
        for line in self._lines(deadline):
            if line.startswith(prefix):
                return line
            if is_error(line):
                raise ProvError(f"device refused '{cmd.split()[0]}': {line}")
        raise ProvError(f"no answer to '{cmd.split()[0]}' (wrong port, firmware without the factory commands?)")

    def set(self, cmd, secret=False):
        """A setting: the lock answers '<name> ok' (docs/ble/lock-protocol.md 19.2),
        older firmware nothing; an 'err ...' or '?' line is an error."""
        self.send(cmd)
        deadline = time.monotonic() + 0.4
        name = cmd.split()[0]
        for line in self._lines(deadline):
            if is_error(line):
                raise ProvError(f"device refused '{name}'" + ("" if secret else f": {cmd}") + f" ({line})")
            if line == f"{name} ok":
                break
        if self.verbose:
            print(f"  > {name} {'***' if secret else ' '.join(cmd.split()[1:])}")


def parse_kv(line):
    return dict(re.findall(r"(\w+)=(\S+)", line))


def parse_devid(line):
    m = re.match(r"devid ([0-9a-fA-F]{16})(?: addr ([0-9a-fA-F]{12}) type (public|random))?", line)
    if not m:
        raise ProvError(f"bad devid answer: {line!r}")
    eui = m.group(1).lower()
    if eui in ("0" * 16, "f" * 16):
        raise ProvError("chip ID is blank: cannot use it as EUI")
    return eui, (m.group(2) or "").lower(), m.group(3) or ""


# ---------------------------------------------------------------- output

def append_row(path, row):
    new = not os.path.exists(path) or os.path.getsize(path) == 0
    with open(path, "a", newline="") as f:
        w = csv.DictWriter(f, fieldnames=COLUMNS)
        if new:
            w.writeheader()
        w.writerow(row)
        f.flush()
        os.fsync(f.fileno())


def existing_euis(path):
    if not os.path.exists(path):
        return set()
    with open(path, newline="") as f:
        return {r["eui"] for r in csv.DictReader(f)}


def labels_html(rows, title="smart-lock labels"):
    import qrcode
    import qrcode.image.svg
    cells = []
    for r in rows:
        code = LABEL_PREFIX[r["kind"]] + r["eui"]
        img = qrcode.make(code, image_factory=qrcode.image.svg.SvgPathImage, box_size=10, border=1)
        svg = img.to_string(encoding="unicode")
        name = "门锁" if r["kind"] == "lock" else "网关"
        cells.append(f'<div class="l" data-code="{html.escape(code)}">{svg}<div class="t">{name} {html.escape(r.get("model", ""))}</div>'
                     f'<div class="e">{html.escape(r["eui"])}</div></div>')
    return ("<!DOCTYPE html><html><head><meta charset='utf-8'><title>" + html.escape(title) + "</title><style>"
            "body{font-family:sans-serif;margin:8mm}.l{display:inline-block;width:40mm;margin:2mm;text-align:center;"
            "border:1px dashed #bbb;padding:2mm;page-break-inside:avoid}.l svg{width:30mm;height:30mm}"
            ".t{font-size:9pt}.e{font:8pt monospace}</style></head><body>" + "".join(cells) + "</body></html>")


# ---------------------------------------------------------------- units

def wait_restart(dev, role, timeout=15):
    """After save the device restarts; poll `info` until it answers prov=1."""
    time.sleep(1.0)
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        try:
            dev.drain(0.2)
            info = parse_kv(dev.query("info", "info ", timeout=1.5))
            last = info
            if info.get("role") == role and info.get("prov") == "1":
                return info
        except ProvError:
            pass
        time.sleep(0.5)
    raise ProvError(f"device did not come back provisioned after save (last info: {last})")


def check_role(dev, role, force):
    dev.drain()
    info = parse_kv(dev.query("info", "info "))
    if info.get("role") != role:
        raise ProvError(f"this is a {info.get('role', '?')}, not a {role} (wrong jig?)")
    if info.get("prov") == "1" and not force:
        raise ProvError("already provisioned (use --force to give it new keys; the old ones stop working "
                        "and the platform refuses the new row until the old device is deleted)")
    return info


def provision_gateway(dev, a, pub):
    info = check_role(dev, "gateway", a.force)
    eui, addr, addr_type = parse_devid(dev.query("devid", "devid "))
    if not addr:
        raise ProvError("devid did not report the BLE address")
    if eui in existing_euis(a.out) and not a.force:
        raise ProvError(f"{eui} is already in {a.out}")
    gw_id = f"gw-{eui}"
    k_wrap = secrets.token_bytes(16)
    mqtt_pass = secrets.token_urlsafe(18) if a.mqtt_random else a.mqtt_pass
    mqtt_user = gw_id if a.mqtt_random else a.mqtt_user
    dev.set(f"id {gw_id}")
    dev.set(f"tenant {a.tenant}")
    dev.set(f"eui {eui}")
    dev.set(f"kwrap {k_wrap.hex()}", secret=True)
    dev.set(f"broker {a.broker}")
    if a.ntp:
        dev.set(f"ntp {a.ntp}")
    if a.ip:
        dev.set("ip " + " ".join(a.ip.split(",")))
    else:
        dev.set("dhcp")
    if mqtt_user:
        dev.set(f"mqtt {mqtt_user} {mqtt_pass or ''}", secret=True)
    else:
        dev.set("mqtt -")
    dev.set("bleaddr auto")
    if a.maxconns:
        dev.set(f"maxconns {a.maxconns}")
    got = parse_kv(dev.query("kcv", "kcv "))
    if got.get("kwrap") != kcv(k_wrap):
        raise ProvError("K_wrap check value differs before save (serial errors?)")
    dev.send("save")
    info = wait_restart(dev, "gateway")
    if info.get("eui") != eui or info.get("id") != gw_id:
        raise ProvError(f"after restart: {info}")
    if parse_kv(dev.query("kcv", "kcv ")).get("kwrap") != kcv(k_wrap):
        raise ProvError("K_wrap check value differs after restart (flash write failed?)")
    secret = {"k_wrap": k_wrap.hex()}
    if mqtt_pass:
        secret["mqtt_pass"] = mqtt_pass
    row = dict(kind="gateway", eui=eui, model=a.model, hw=a.hw, fw=info.get("fw", ""), id=gw_id, tenant=a.tenant,
               ble_addr=addr, addr_type=addr_type, batch=a.batch, created_at=now_iso(),
               secret=seal_secret(pub, "gateway", eui, json.dumps(secret).encode()))
    return row


def provision_lock(dev, a, pub):
    check_role(dev, "lock", a.force)
    eui, _, _ = parse_devid(dev.query("devid", "devid "))
    if eui in existing_euis(a.out) and not a.force:
        raise ProvError(f"{eui} is already in {a.out}")
    k_link, k_app = secrets.token_bytes(16), secrets.token_bytes(16)
    dev.set(f"eui {eui}")
    dev.set(f"klink {k_link.hex()}", secret=True)
    dev.set(f"kapp {k_app.hex()}", secret=True)
    want = {"klink": kcv(k_link), "kapp": kcv(k_app)}
    got = parse_kv(dev.query("kcv", "kcv "))
    if any(got.get(k) != v for k, v in want.items()):
        raise ProvError("key check values differ before save (serial errors?)")
    dev.send("save")
    info = wait_restart(dev, "lock")
    if info.get("eui") != eui:
        raise ProvError(f"after restart: {info}")
    got = parse_kv(dev.query("kcv", "kcv "))
    if any(got.get(k) != v for k, v in want.items()):
        raise ProvError("key check values differ after restart (flash write failed?)")
    secret = json.dumps({"k_link": k_link.hex(), "k_app": k_app.hex()}).encode()
    return dict(kind="lock", eui=eui, model=a.model, hw=a.hw, fw=info.get("fw", ""), id="", tenant="",
                ble_addr="", addr_type="", batch=a.batch, created_at=now_iso(),
                secret=seal_secret(pub, "lock", eui, secret))


def now_iso():
    return dt.datetime.now(dt.timezone.utc).replace(microsecond=0).isoformat().replace("+00:00", "Z")


def run_units(a, kind):
    pub = load_pubkey(a.pubkey)
    fn = provision_gateway if kind == "gateway" else provision_lock
    done = 0
    while True:
        if a.loop:
            input(f"\n接上下一台{'网关' if kind == 'gateway' else '门锁'}后按回车（Ctrl-C 结束）... ")
        try:
            dev = Device(a.port, a.baud, verbose=a.verbose)
        except Exception as e:  # pyserial errors
            print(f"FAIL cannot open {a.port}: {e}")
            if not a.loop:
                return 1
            continue
        try:
            row = fn(dev, a, pub)
            append_row(a.out, row)
            if a.labels:
                with open(a.out, newline="") as f:
                    rows = list(csv.DictReader(f))
                with open(a.labels, "w") as f:
                    f.write(labels_html(rows))
            done += 1
            print(f"OK   {kind} {row['eui']}" + (f"  ({row['id']}, BLE {row['ble_addr']} {row['addr_type']})" if kind == "gateway" else ""))
        except ProvError as e:
            print(f"FAIL {e}")
            if not a.loop:
                return 1
        finally:
            dev.close()
        if not a.loop:
            return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = p.add_subparsers(dest="cmd", required=True)

    def common(sp):
        sp.add_argument("--port", required=True, help="serial port of the jig, e.g. /dev/ttyACM0 or COM5")
        sp.add_argument("--baud", type=int, default=115200)
        sp.add_argument("--pubkey", required=True, help="platform import public key (platform importkey -> import.pub)")
        sp.add_argument("--out", required=True, help="import file (CSV, appended)")
        sp.add_argument("--labels", help="also (re)write a printable QR label page (HTML) for the whole file")
        sp.add_argument("--model", default="")
        sp.add_argument("--hw", default="")
        sp.add_argument("--batch", default="", help="production batch / order number")
        sp.add_argument("--force", action="store_true", help="re-provision a unit that already has keys")
        sp.add_argument("--loop", action="store_true", help="one unit after another until Ctrl-C")
        sp.add_argument("-v", "--verbose", action="store_true", help="list the settings written (keys masked)")

    g = sub.add_parser("gateway", help="provision a BLE gateway (nRF52840)")
    common(g)
    g.add_argument("--tenant", required=True, help="school / tenant id on the platform")
    g.add_argument("--broker", required=True, help="MQTT broker ip[:port] of that school's platform")
    g.add_argument("--ntp", help="NTP server ip")
    g.add_argument("--ip", help="static address ip,mask,gateway[,dns] (default DHCP)")
    g.add_argument("--mqtt-user", default="")
    g.add_argument("--mqtt-pass", default="")
    g.add_argument("--mqtt-random", action="store_true", help="per-gateway MQTT login: user = gateway id, random password")
    g.add_argument("--maxconns", type=int)
    lk = sub.add_parser("lock", help="provision a lock (factory serial interface of the lock protocol)")
    common(lk)
    lb = sub.add_parser("labels", help="label page from an import file")
    lb.add_argument("--in", dest="inp", required=True)
    lb.add_argument("--html", required=True)
    a = p.parse_args(argv)
    if a.cmd == "labels":
        with open(a.inp, newline="") as f:
            rows = list(csv.DictReader(f))
        with open(a.html, "w") as f:
            f.write(labels_html(rows))
        print(f"{len(rows)} labels -> {a.html}")
        return 0
    try:
        return run_units(a, a.cmd)
    except KeyboardInterrupt:
        print()
        return 0
    except ProvError as e:
        print(f"FAIL {e}")
        return 1


if __name__ == "__main__":
    sys.exit(main())
