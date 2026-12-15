#!/usr/bin/env python3
import sys

CAP = 0x800000
EXPECTED = {
    "nvs": ("data", "nvs", 0x9000, 0x5000),
    "otadata": ("data", "ota", 0xE000, 0x2000),
    "app0": ("app", "ota_0", 0x10000, 0x300000),
    "app1": ("app", "ota_1", 0x310000, 0x300000),
    "spiffs": ("data", "spiffs", 0x610000, 0x1D8000),
    "esp_secure_cert": ("data", "esp_secure_cert", 0x7E8000, 0x2000),
    "fctry": ("data", "nvs", 0x7EA000, 0x6000),
    "coredump": ("data", "coredump", 0x7F0000, 0x10000),
}


def fail(msg):
    print(f"error: {msg}")
    sys.exit(1)


def size_of(text):
    return int(text[:-1], 0) * 1024 if text.endswith("K") else int(text, 0)


rows = {}
end = None
for line in open(sys.argv[1]):
    cols = [c.strip() for c in line.split("#", 1)[0].split(",")]
    if len(cols) < 5 or not cols[0]:
        continue
    name, ptype, sub, off, size = cols[0], cols[1], cols[2], cols[3], size_of(cols[4])
    offset = int(off, 0) if off else end
    if offset is None:
        fail(f"{name} has no offset and no partition before it")
    rows[name] = (ptype, sub, offset, size)
    end = offset + size

if set(rows) != set(EXPECTED):
    fail(f"partitions are {sorted(rows)}, expected {sorted(EXPECTED)}")
for name, want in EXPECTED.items():
    if rows[name] != want:
        fail(f"{name} is {tuple(hex(v) if isinstance(v, int) else v for v in rows[name])}, expected {tuple(hex(v) if isinstance(v, int) else v for v in want)}")

spans = sorted((o, o + s, n) for n, (_, _, o, s) in rows.items())
for (_, a_end, a), (b_start, _, b) in zip(spans, spans[1:]):
    if b_start < a_end:
        fail(f"{a} and {b} overlap")
if spans[-1][1] > CAP:
    fail(f"the table ends at {hex(spans[-1][1])}, past the 8 MB flash at {hex(CAP)}")
for name in ("app0", "app1"):
    if rows[name][2] % 0x10000:
        fail(f"{name} is not 64 KB aligned")
print(f"partition table: {len(rows)} entries, ends at {hex(spans[-1][1])} of {hex(CAP)}")
