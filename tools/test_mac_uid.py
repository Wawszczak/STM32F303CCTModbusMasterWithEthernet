"""The Python copies of mac_from_uid() give the firmware's addresses.

  python tools/test_mac_uid.py

Vectors: tests/host/test_mac_uid.c, which checks the firmware's code.
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path[:0] = [ROOT, os.path.join(ROOT, "tools", "hil")]
from flash_and_label import uid_to_mac  # noqa: E402
from hillib.stlink import mac_from_uid  # noqa: E402

with open(os.path.join(ROOT, "tests", "host", "test_mac_uid.c"), encoding="utf-8") as f:
    rows = re.findall(r"check\(0x(\w{8})u, 0x(\w{8})u, 0x(\w{8})u, \(const uint8_t\[\]\)\{([^}]*)\}", f.read())
assert rows, "no vectors found"
for *uid, want in rows:
    uid = [int(u, 16) for u in uid]
    want = [int(b, 16) for b in want.split(", ")]
    assert uid_to_mac(*uid) == want, uid
    assert mac_from_uid(*uid) == ":".join(f"{b:02x}" for b in want), uid
print(f"{len(rows)} vectors OK")
