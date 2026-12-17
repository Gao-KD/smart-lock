"""A fake gateway / lock factory console on a pseudo-terminal, for testing
slprov.py without hardware. Behaves like the firmware: echoes input, one
answer line per query, `save` "restarts" (prints boot lines, keeps state)."""
import os
import pty
import threading
import time
import tty

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes


def kcv(key):
    if not key:
        return "-"
    e = Cipher(algorithms.AES(key), modes.ECB()).encryptor()
    return (e.update(bytes(16)) + e.finalize())[:3].hex()


class FakeDevice:
    def __init__(self, role, devid="a1b2c3d4e5f60718", addr="c6c5c4c3c2c1", flaky_save=False):
        self.role, self.devid, self.addr = role, devid, addr
        self.flaky_save = flaky_save
        self.ram, self.flash = {}, {}
        self.master, slave = pty.openpty()
        tty.setraw(slave)
        self.path = os.ttyname(slave)
        self._slave = slave
        self.stop = False
        self.t = threading.Thread(target=self.run, daemon=True)
        self.t.start()

    def out(self, s):
        os.write(self.master, (s + "\r\n").encode())

    def ok(self, c):
        if self.role == "lock":
            self.out(f"{c} ok")  # 19.2: the lock confirms each setting

    def prov(self, st):
        need = ["id", "tenant", "eui", "kwrap", "broker"] if self.role == "gateway" else ["eui", "klink", "kapp"]
        return all(k in st for k in need)

    def handle(self, line):
        a = line.split()
        if not a:
            return
        c, r = a[0], self.ram
        if c == "info":
            extra = f" id={r.get('id', '-')}" if self.role == "gateway" else ""
            self.out(f"info role={self.role} fw=1.2.3{extra} eui={r.get('eui', '-')} prov={1 if self.prov(self.flash) else 0}")
        elif c == "devid":
            self.out(f"devid {self.devid}" + (f" addr {self.addr} type random" if self.role == "gateway" else ""))
        elif c == "kcv":
            if self.role == "gateway":
                self.out(f"kcv kwrap={kcv(r.get('kwrap'))}")
            else:
                self.out(f"kcv klink={kcv(r.get('klink'))} kapp={kcv(r.get('kapp'))}")
        elif c in ("kwrap", "klink", "kapp") and len(a) == 2 and len(a[1]) == 32:
            r[c] = bytes.fromhex(a[1])
            self.ok(c)
        elif c in ("id", "tenant", "eui", "broker", "ntp") and len(a) == 2:
            r[c] = a[1]
            self.ok(c)
        elif c in ("dhcp", "bleaddr", "mqtt", "ip", "maxconns"):
            r[c] = a[1:]
        elif c == "save":
            self.flash = dict(r)
            if self.flaky_save and "kwrap" in self.flash:
                self.flash["kwrap"] = bytes(16)
            if self.prov(self.flash):
                self.out("save ok" if self.role == "lock" else "saved, rebooting")
                time.sleep(0.3)
                self.ram = dict(self.flash)
                self.out("smart-lock fake " + self.role)
            else:
                self.out("saved; still missing")
        else:
            # lock firmware (lock-protocol.md 19.1): "err <reason>"; gateway: "? <cmd>"
            self.out(f"err unknown command {c}" if self.role == "lock" else f"? {c}")

    def run(self):
        buf = b""
        while not self.stop:
            try:
                ch = os.read(self.master, 1)
            except OSError:
                return
            if ch in (b"\r", b"\n"):
                if buf:
                    self.out("")
                    self.handle(buf.decode())
                buf = b""
            else:
                buf += ch
                os.write(self.master, ch)  # echo, keys included, like the firmware

    def close(self):
        self.stop = True
        os.close(self._slave)
        os.close(self.master)
