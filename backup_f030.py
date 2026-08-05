"""
backup_f030.py  —  Read and save full flash image from STM32F030CCT6

Saves:
  - flash_backup/<timestamp>_<uid>.bin   full 256 KB flash image
  - flash_backup/<timestamp>_<uid>.opt   16-byte option bytes

Usage:
  python backup_f030.py
  python backup_f030.py --out-dir D:\Backups
"""

import subprocess
import re
import sys
import os
import argparse
from datetime import datetime

# -----------------------------------------------------------------------
PROGRAMMER = (
    r"C:\Program Files\STMicroelectronics\STM32Cube"
    r"\STM32CubeProgrammer\bin\STM32_Programmer_CLI.exe"
)

F030_FLASH_START  = 0x08000000
F030_FLASH_SIZE   = 0x40000     # 256 KB
F030_OPT_START    = 0x1FFFF800
F030_OPT_SIZE     = 0x10        # 16 bytes
F030_UID_ADDR     = 0x1FFFF7AC  # same location as F3 series
# -----------------------------------------------------------------------

CONNECT = ["-c", "port=SWD", "mode=UR", "freq=1000"]


def run(args, label):
    """Run programmer command; exit on failure."""
    if not os.path.isfile(PROGRAMMER):
        sys.exit(f"ERROR: Programmer not found:\n  {PROGRAMMER}")
    result = subprocess.run([PROGRAMMER] + args, capture_output=True, text=True, timeout=60)
    if result.returncode != 0:
        sys.exit(f"ERROR: {label} failed.\n{result.stdout}\n{result.stderr}")
    return result.stdout + result.stderr


def read_uid():
    output = run(CONNECT + ["-r32", f"0x{F030_UID_ADDR:08X}", "12"], "UID read")
    for line in output.splitlines():
        if '1FFFF7AC' not in line.upper() or ':' not in line:
            continue
        after_colon = line.split(':', 1)[1].strip()
        data = [int(p, 16) for p in after_colon.split()
                if re.match(r'^[0-9A-Fa-f]{8}$', p)]
        if len(data) >= 2:
            return data[0], data[1]
    # UID read failed — non-fatal, use "XXXXXXXX" placeholder
    print("WARNING: Could not read UID; filename will use placeholder.")
    return None, None


def uid_tag(uid0, uid1):
    if uid0 is None:
        return "XXXXXXXX"
    return f"{uid0:08X}{(uid1 & 0xFF):02X}"


def backup(out_dir):
    os.makedirs(out_dir, exist_ok=True)
    ts = datetime.now().strftime("%Y%m%d_%H%M%S")

    print("Reading UID...")
    uid0, uid1 = read_uid()
    tag = uid_tag(uid0, uid1)
    print(f"UID tag: {tag}")

    flash_file = os.path.join(out_dir, f"{ts}_{tag}_flash.bin")
    opt_file   = os.path.join(out_dir, f"{ts}_{tag}_opt.bin")

    print(f"Reading flash ({F030_FLASH_SIZE // 1024} KB)...")
    run(CONNECT + [
        "-u", f"0x{F030_FLASH_START:08X}", f"0x{F030_FLASH_SIZE:X}", flash_file
    ], "Flash read")
    size = os.path.getsize(flash_file)
    print(f"  Saved: {flash_file}  ({size} bytes)")

    print("Reading option bytes...")
    run(CONNECT + [
        "-u", f"0x{F030_OPT_START:08X}", f"0x{F030_OPT_SIZE:X}", opt_file
    ], "Option bytes read")
    print(f"  Saved: {opt_file}")

    print(f"\nBackup complete.")
    print(f"  Flash : {flash_file}")
    print(f"  Opts  : {opt_file}")

    if uid0 is not None:
        mac = [0x02,
               (uid0 >>  0) & 0xFF, (uid0 >>  8) & 0xFF,
               (uid0 >> 16) & 0xFF, (uid0 >> 24) & 0xFF,
               (uid1 >>  0) & 0xFF]
        print(f"  MAC   : {':'.join(f'{b:02X}' for b in mac)}")


def main():
    parser = argparse.ArgumentParser(description="Backup STM32F030CCT6 flash image")
    parser.add_argument("--out-dir", default=os.path.join(os.path.dirname(__file__), "flash_backup"),
                        help="Output directory (default: ./flash_backup)")
    args = parser.parse_args()
    backup(args.out_dir)


if __name__ == "__main__":
    main()
