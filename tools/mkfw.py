#!/usr/bin/env python3
"""Make a firmware update file (.fw) from the application binary.

    python -I tools/mkfw.py <app.bin> <out.fw> [version]

app.bin: objcopy -O binary of the application ELF, linked for 0x08001000
(tools/build.ps1 writes it next to the ELF). version defaults to the build
time, local, as YY-MM-DD.HH-MM (e.g. 26-12-16.11-26): when the ELF next to
app.bin was linked, else when app.bin was written. The layout and checks mirror
Core/Inc/fw_image.h; tests/host/test_fw_image.c can run the result:
    test_fw_image <out.fw>
Put the .fw file on the TFTP server and send its name to <prefix>/cmd/update.
"""
import os
import struct
import sys
import time
import zlib

MAGIC = 0x5747424D          # "MBGW"
FORMAT = 1
PENDING = 0xFFFF
VERSION_LEN = 44
APP_ADDR, APP_SIZE = 0x08001000, 0x1F000
MAX_IMAGE = 0x1F000 - 2048
RAM_START, RAM_END = 0x20000000, 0x2000A000


def build_time_version(bin_path: str) -> str:
    """The version users see: when the image was built, not a commit id."""
    elf = os.path.splitext(bin_path)[0] + ".elf"
    built = os.path.getmtime(elf if os.path.isfile(elf) else bin_path)
    return time.strftime("%y-%m-%d.%H-%M", time.localtime(built))


def main() -> int:
    if len(sys.argv) not in (3, 4):
        print(__doc__)
        return 2
    image = open(sys.argv[1], "rb").read()
    version = sys.argv[3] if len(sys.argv) == 4 else build_time_version(sys.argv[1])
    if not 8 <= len(image) <= MAX_IMAGE:
        sys.exit(f"image is {len(image)} bytes, must be 8..{MAX_IMAGE} (only the -Os build fits)")
    sp, pc = struct.unpack_from("<II", image, 0)
    if not (RAM_START < sp <= RAM_END):
        sys.exit(f"stack pointer 0x{sp:08X} is not in RAM: not an application binary")
    if not (pc & 1 and APP_ADDR <= pc < APP_ADDR + APP_SIZE):
        sys.exit(f"reset vector 0x{pc:08X} is outside slot A: the binary is not linked for 0x08001000")
    v = version.encode("ascii", "replace")[:VERSION_LEN - 1]
    head = struct.pack("<IHHII44s", MAGIC, FORMAT, PENDING, len(image),
                       zlib.crc32(image) & 0xFFFFFFFF, v.ljust(VERSION_LEN, b"\0"))
    head += struct.pack("<I", zlib.crc32(head) & 0xFFFFFFFF)
    assert len(head) == 64
    with open(sys.argv[2], "wb") as f:
        f.write(head + image)
    print(f"{sys.argv[2]}: version {v.decode()}, image {len(image)} B "
          f"({len(image) * 100 // MAX_IMAGE}% of {MAX_IMAGE}), crc 0x{zlib.crc32(image) & 0xFFFFFFFF:08X}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
