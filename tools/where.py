"""Which source line an address from the log is (crash.h).

  python tools/where.py <firmware.elf> 0x0800A1C4 [0x08009F31 ...]

For "[BOOT] Crash E<n> pc ... lr ..." and "[LWIP] Assert at ...". The ELF
must be the one of the firmware version that printed the address: keep the
ELF of every image you install (it is next to the .fw after tools/build.ps1).
Needs arm-none-eabi-addr2line on PATH or in STM32CubeIDE (the same search as
tools/build.ps1).
"""
import glob
import os
import shutil
import subprocess
import sys


def addr2line():
    tool = shutil.which("arm-none-eabi-addr2line")
    if tool:
        return tool
    hits = sorted(glob.glob(r"C:\ST\STM32CubeIDE_*\STM32CubeIDE\plugins\*gnu-tools-for-stm32*"
                            r"\tools\bin\arm-none-eabi-addr2line.exe"))
    if hits:
        return hits[-1]
    sys.exit("arm-none-eabi-addr2line not found (PATH or C:\\ST\\STM32CubeIDE_*)")


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    elf = sys.argv[1]
    if not os.path.isfile(elf):
        sys.exit(f"no such ELF: {elf}")
    addrs = [a if a.lower().startswith("0x") else "0x" + a for a in sys.argv[2:]]
    out = subprocess.run([addr2line(), "-e", elf, "-f", "-C", "-i", "-p", *addrs],
                         capture_output=True, text=True, check=True).stdout
    for line in out.splitlines():
        print(line.replace(os.sep, "/"))


if __name__ == "__main__":
    main()
