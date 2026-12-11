"""Debug UART (USART2, 115200 8N1) reader with timestamps and pattern waits."""
from __future__ import annotations

import re
import threading
import time

import serial
from serial.tools import list_ports

# USB-UART bridges and the ST-LINK virtual COM port, by USB vendor ID
KNOWN_UART_VIDS = {0x0403: "FTDI", 0x10C4: "Silicon Labs CP210x", 0x1A86: "WCH CH340",
                   0x067B: "Prolific PL2303", 0x0483: "ST-LINK VCP"}


def candidate_ports() -> list[tuple[str, str]]:
    """(port, description) of serial ports that look like USB-UART adapters."""
    out = []
    for p in list_ports.comports():
        if p.vid in KNOWN_UART_VIDS:
            out.append((p.device, f"{KNOWN_UART_VIDS[p.vid]} {p.description} (VID {p.vid:04X})"))
    return out


def resolve_port(configured: str) -> str:
    if configured and configured.lower() != "auto":
        return configured
    c = candidate_ports()
    non_st = [x for x in c if "ST-LINK" not in x[1]]
    pick = non_st or c
    if len(pick) != 1:
        raise RuntimeError("cannot pick the debug UART automatically; candidates: "
                           f"{pick or 'none'} -- set uart_port in tools/hil/config.json")
    return pick[0][0]


class UartLog:
    def __init__(self, port: str, baud: int, logfile: str):
        self.ser = serial.serial_for_url(port, baudrate=baud, timeout=0.2)   # also loop:// for self-tests
        self.t0 = time.monotonic()
        self.lines: list[tuple[float, str]] = []
        self.cond = threading.Condition()
        self.f = open(logfile, "w", encoding="utf-8", newline="\n")
        self._stop = False
        self._buf = b""
        self.th = threading.Thread(target=self._reader, daemon=True)
        self.th.start()

    def now(self) -> float:
        return time.monotonic() - self.t0

    def _reader(self) -> None:
        while not self._stop:
            try:
                chunk = self.ser.read(256)
            except serial.SerialException as e:
                self._append(f"[hil] UART read error: {e}")
                return
            if not chunk:
                continue
            self._buf += chunk
            while b"\n" in self._buf:
                raw, self._buf = self._buf.split(b"\n", 1)
                line = raw.decode("utf-8", errors="replace").strip("\r\x00 ")
                if line:
                    self._append(line)

    def _append(self, line: str) -> None:
        t = self.now()
        with self.cond:
            self.lines.append((t, line))
            self.f.write(f"{t:9.3f}  {line}\n")
            self.f.flush()
            self.cond.notify_all()

    def note(self, text: str) -> None:
        """Mark a harness action in the log (e.g. '[hil] reset')."""
        self._append(f"[hil] {text}")

    def mark(self) -> int:
        with self.cond:
            return len(self.lines)

    def wait_for(self, pattern: str, timeout: float, since: int = 0):
        """First line (index >= since) matching regex; returns (t, line, match) or None."""
        rx = re.compile(pattern)
        deadline = time.monotonic() + timeout
        idx = since
        with self.cond:
            while True:
                while idx < len(self.lines):
                    t, line = self.lines[idx]
                    idx += 1
                    if line.startswith("[hil]"):
                        continue
                    m = rx.search(line)
                    if m:
                        return t, line, m
                left = deadline - time.monotonic()
                if left <= 0:
                    return None
                self.cond.wait(left)

    def grep(self, pattern: str, since: int = 0) -> list[tuple[float, str]]:
        rx = re.compile(pattern)
        with self.cond:
            return [(t, l) for t, l in self.lines[since:] if rx.search(l) and not l.startswith("[hil]")]

    def close(self) -> None:
        self._stop = True
        self.th.join(timeout=2)
        self.ser.close()
        self.f.close()
