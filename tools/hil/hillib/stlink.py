"""ST-LINK access through STM32_Programmer_CLI (STM32CubeProgrammer).

Reset / flashing and the SP706 supervisor
-----------------------------------------
The board's SP706 resets the MCU ~1.6 s after the last edge on WDI (PB5).
Connecting to *running* firmware and halting it therefore resets the MCU in
the middle of programming. Connecting with a reset first (mode=UR, or
mode=NORMAL + SWrst) halts the core before the firmware configures PB5; an
unconfigured (floating) WDI disables the SP706 watchdog, so programming is
safe. mode=UR needs the ST-LINK NRST wire; if that connect fails we fall back
to mode=NORMAL (system reset over SWD) once and remember it.
"""
from __future__ import annotations

import glob
import os
import re
import struct
import subprocess
import zlib
from dataclasses import dataclass

UID_BASE = 0x1FFFF7AC          # STM32F3 96-bit unique ID
DBGMCU_APB1_FZ = 0xE0042008    # bit 12 DBG_IWDG_STOP: freeze IWDG while the core is halted
DBG_IWDG_STOP = 1 << 12
CLI_CANDIDATES = [
    r"C:\Program Files\STMicroelectronics\STM32Cube\STM32CubeProgrammer\bin\STM32_Programmer_CLI.exe",
]
CLI_PLUGIN_GLOB = (r"C:\ST\STM32CubeIDE_*\STM32CubeIDE\plugins"
                   r"\com.st.stm32cube.ide.mcu.externaltools.cubeprogrammer.*\tools\bin\STM32_Programmer_CLI.exe")


class StLinkError(RuntimeError):
    pass


def find_cli(configured: str | None = None) -> str:
    if configured:
        if not os.path.isfile(configured):
            raise StLinkError(f"programmer_cli not found: {configured}")
        return configured
    for c in CLI_CANDIDATES:
        if os.path.isfile(c):
            return c
    found = sorted(glob.glob(CLI_PLUGIN_GLOB))
    if found:
        return found[-1]
    raise StLinkError("STM32_Programmer_CLI.exe not found (install STM32CubeProgrammer "
                      "or set programmer_cli in tools/hil/config.json)")


@dataclass
class Probe:
    serial: str
    description: str


class StLink:
    def __init__(self, cli: str, serial: str | None = None, connect_mode: str = "UR", log=print):
        self.cli = cli
        self.serial = serial or None
        self.mode = connect_mode.upper()
        self.log = log

    # ------------------------------------------------------------ low level
    def _exec(self, args: list[str], timeout: float = 120) -> str:
        cmd = [self.cli] + args
        try:
            p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout,
                               encoding="utf-8", errors="replace")
        except subprocess.TimeoutExpired as e:
            raise StLinkError(f"timeout after {timeout}s: {' '.join(args)}") from e
        out = (p.stdout or "") + (p.stderr or "")
        if p.returncode != 0 or re.search(r"^\s*Error", out, re.M):
            tail = "\n".join(out.strip().splitlines()[-12:])
            raise StLinkError(f"{' '.join(args)} failed (rc={p.returncode}):\n{tail}")
        return out

    def _connect_args(self, mode: str) -> list[str]:
        reset = "HWrst" if mode == "UR" else "SWrst"
        a = ["-c", "port=SWD", f"mode={mode}", f"reset={reset}"]
        if self.serial:
            a.append(f"sn={self.serial}")
        return a

    def run(self, *ops: str, timeout: float = 120, mode: str | None = None) -> str:
        """Connect (with reset unless mode=HOTPLUG) and run CLI operations."""
        m = (mode or self.mode).upper()
        try:
            return self._exec(self._connect_args(m) + list(ops), timeout)
        except StLinkError as e:
            if m == "UR" and mode is None:
                self.log(f"[stlink] connect under reset failed, falling back to mode=NORMAL "
                         f"(is ST-LINK NRST wired?): {str(e).splitlines()[0]}")
                self.mode = "NORMAL"
                return self._exec(self._connect_args("NORMAL") + list(ops), timeout)
            raise

    # ------------------------------------------------------------ operations
    def probes(self) -> list[Probe]:
        out = self._exec(["-l", "st-link-only"], timeout=30)
        sns = re.findall(r"ST-?LINK SN\s*:\s*(\S+)", out, re.I)
        descs = re.findall(r"Board Name\s*:\s*(.+)", out, re.I) or [""] * len(sns)
        return [Probe(s, d.strip()) for s, d in zip(sns, descs + [""] * len(sns))]

    def flash(self, elf: str) -> str:
        """Program, verify, reset and run."""
        return self.run("-d", elf, "-v", "-rst", timeout=180)

    def reset(self) -> None:
        """System reset; the firmware starts from scratch (KSZ8851 is reset by the firmware)."""
        self.run("-rst", timeout=60)

    def halt(self, freeze_iwdg: bool = False) -> None:
        """Halt the running core *without* resetting it (watchdog test). PB5 stops toggling.
        The IWDG (~0.4 s) keeps counting in halt and fires before the SP706 (~1.6 s)
        unless freeze_iwdg sets DBG_IWDG_STOP. That bit survives system resets (only a
        power-on reset clears it) and has no effect while no debugger halts the core."""
        ops = ["-w32", f"0x{DBGMCU_APB1_FZ:08X}", f"0x{DBG_IWDG_STOP if freeze_iwdg else 0:08X}", "-halt"]
        self.run(*ops, timeout=60, mode="HOTPLUG")

    def read32(self, addr: int, count: int = 1) -> list[int]:
        out = self.run("-r32", f"0x{addr:08X}", str(4 * count), timeout=60, mode="HOTPLUG")
        words: list[int] = []
        for line in out.splitlines():
            m = re.match(r"\s*0x([0-9A-Fa-f]{8})\s*:\s*((?:[0-9A-Fa-f]{8}\s*)+)", line)
            if m:
                words += [int(w, 16) for w in m.group(2).split()]
        if len(words) < count:
            raise StLinkError(f"could not parse -r32 output:\n{out[-400:]}")
        return words[:count]

    def device_mac(self) -> str:
        """MAC the firmware derives from the UID (mac_uid.h, mac_from_uid)."""
        return mac_from_uid(*self.read32(UID_BASE, 3))


def mac_from_uid(uid0: int, uid1: int, uid2: int) -> str:
    h = zlib.crc32(struct.pack("<3I", uid0, uid1, uid2))
    b = [0x02, 0x4D, 0x42, (h >> 16) & 0xFF, (h >> 8) & 0xFF, h & 0xFF]
    return ":".join(f"{x:02x}" for x in b)
