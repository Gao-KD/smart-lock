import base64
import csv
import json
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from cryptography.hazmat.primitives import hashes  # noqa: E402
from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PrivateKey  # noqa: E402
from cryptography.hazmat.primitives.ciphers.aead import AESGCM  # noqa: E402
from cryptography.hazmat.primitives.kdf.hkdf import HKDF  # noqa: E402
from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat  # noqa: E402

import slprov  # noqa: E402
from fakedev import FakeDevice  # noqa: E402


def open_secret(priv, row):
    raw = base64.b64decode(row["secret"])
    eph = raw[:32]
    from cryptography.hazmat.primitives.asymmetric.x25519 import X25519PublicKey
    shared = priv.exchange(X25519PublicKey.from_public_bytes(eph))
    pub = priv.public_key().public_bytes(Encoding.Raw, PublicFormat.Raw)
    k = HKDF(algorithm=hashes.SHA256(), length=32, salt=eph + pub, info=b"smart-lock import v1").derive(shared)
    return json.loads(AESGCM(k).decrypt(raw[32:44], raw[44:], f"SLIMP1|{row['kind']}|{row['eui']}".encode()))


class Prov(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp()
        self.priv = X25519PrivateKey.generate()
        self.pub = os.path.join(self.dir, "import.pub")
        with open(self.pub, "w") as f:
            f.write(self.priv.public_key().public_bytes(Encoding.Raw, PublicFormat.Raw).hex() + "\n")
        self.out = os.path.join(self.dir, "batch.csv")

    def rows(self):
        with open(self.out, newline="") as f:
            return list(csv.DictReader(f))

    def test_gateway(self):
        d = FakeDevice("gateway")
        try:
            rc = slprov.main(["gateway", "--port", d.path, "--pubkey", self.pub, "--out", self.out, "--tenant", "school-a",
                              "--broker", "10.0.0.5:1883", "--mqtt-random", "--labels", os.path.join(self.dir, "l.html")])
            self.assertEqual(rc, 0)
            r = self.rows()[0]
            self.assertEqual((r["kind"], r["eui"], r["id"], r["ble_addr"], r["addr_type"], r["tenant"], r["fw"]),
                             ("gateway", "a1b2c3d4e5f60718", "gw-a1b2c3d4e5f60718", "c6c5c4c3c2c1", "random", "school-a", "1.2.3"))
            s = open_secret(self.priv, r)
            self.assertEqual(bytes.fromhex(s["k_wrap"]), d.flash["kwrap"])
            self.assertEqual(d.flash["mqtt"], ["gw-a1b2c3d4e5f60718", s["mqtt_pass"]])
            self.assertNotIn(s["k_wrap"], open(self.out).read())
            self.assertIn("SL1:G:a1b2c3d4e5f60718", open(os.path.join(self.dir, "l.html")).read())
            # a second run refuses the provisioned unit
            self.assertEqual(slprov.main(["gateway", "--port", d.path, "--pubkey", self.pub, "--out", self.out,
                                          "--tenant", "school-a", "--broker", "10.0.0.5"]), 1)
            self.assertEqual(len(self.rows()), 1)
        finally:
            d.close()

    def test_lock(self):
        d = FakeDevice("lock", devid="0011223344556677")
        try:
            self.assertEqual(slprov.main(["lock", "--port", d.path, "--pubkey", self.pub, "--out", self.out, "--batch", "PO-7"]), 0)
            r = self.rows()[0]
            s = open_secret(self.priv, r)
            self.assertEqual(bytes.fromhex(s["k_link"]), d.flash["klink"])
            self.assertEqual(bytes.fromhex(s["k_app"]), d.flash["kapp"])
            self.assertEqual(r["batch"], "PO-7")
        finally:
            d.close()

    def test_bad_flash_is_caught(self):
        d = FakeDevice("gateway", flaky_save=True)
        try:
            rc = slprov.main(["gateway", "--port", d.path, "--pubkey", self.pub, "--out", self.out, "--tenant", "t",
                              "--broker", "10.0.0.5"])
            self.assertEqual(rc, 1)
            self.assertFalse(os.path.exists(self.out))
        finally:
            d.close()

    def test_wrong_role(self):
        d = FakeDevice("lock")
        try:
            self.assertEqual(slprov.main(["gateway", "--port", d.path, "--pubkey", self.pub, "--out", self.out,
                                          "--tenant", "t", "--broker", "10.0.0.5"]), 1)
        finally:
            d.close()

    def test_lock_error_line(self):
        # lock firmware answers "err <reason>" (lock-protocol.md 19.1)
        d = FakeDevice("lock")
        dev = slprov.Device(d.path)
        try:
            dev.drain()
            with self.assertRaises(slprov.ProvError):
                dev.set("bogus 1")
            dev.set("eui 5a00000000010203")
            self.assertEqual(d.ram["eui"], "5a00000000010203")
        finally:
            dev.close()
            d.close()

    def test_kcv_doc_vector(self):
        # lock-protocol.md 19.3
        self.assertEqual(slprov.kcv(b"0123456789abcdef"), "0b9b15")
        self.assertEqual(slprov.kcv(b"fedcba9876543210"), "b62c2f")

    def test_kcv_vector(self):
        # FIPS-197 C.1: AES-128(000102..0f, 00112233..ff); KCV uses zero plaintext
        self.assertEqual(slprov.kcv(bytes(16)), "66e94b")


if __name__ == "__main__":
    unittest.main()
