import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import slmaint  # noqa: E402

# docs/ble/lock-protocol.md 22.2 N4
EUI = 0x5A00000000010203


class N4(unittest.TestCase):
    def test_maint_auth(self):
        kph = bytes.fromhex("a09f7bb22ab6e919c1971995b70b33b3")
        pub = bytes.fromhex("915f0100809c2e6910")
        nl = bytes(range(0xA0, 0xA8))
        np = bytes(range(0xB0, 0xB8))
        self.assertEqual(slmaint.maint_auth(kph, EUI, pub, nl, np).hex(),
                         "04915f0100809c2e6910b0b1b2b3b4b5b6b7aa95b3847d592dc6")
        self.assertEqual(slmaint.result_mac(kph, EUI, 0, nl, np).hex(), "1256abe9")

    def test_phone_open(self):
        # Same inputs as N4, OPEN instead of MAINT_AUTH (label "BKO"); value
        # from the Go reference common/slpgo/ble.PhoneOpen.
        kph = bytes.fromhex("a09f7bb22ab6e919c1971995b70b33b3")
        pub = bytes.fromhex("915f0100809c2e6910")
        nl = bytes(range(0xA0, 0xA8))
        np = bytes(range(0xB0, 0xB8))
        self.assertEqual(slmaint.phone_open(kph, EUI, pub, nl, np).hex(),
                         "02915f0100809c2e6910b0b1b2b3b4b5b6b767b899a70dd4045e")

    def test_phone_key(self):
        # K_ph = app_mac(K_app, EUI, "BK1"|pub) || app_mac(K_app, EUI, "BK2"|pub)
        ka = b"fedcba9876543210"
        pub = bytes.fromhex("915f0100809c2e6910")
        kph = slmaint.app_mac(ka, EUI, b"BK1" + pub) + slmaint.app_mac(ka, EUI, b"BK2" + pub)
        self.assertEqual(kph.hex(), "a09f7bb22ab6e919c1971995b70b33b3")


if __name__ == "__main__":
    unittest.main()
