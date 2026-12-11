"""Packet capture on the switch mirror port with Wireshark's dumpcap."""
from __future__ import annotations

import os
import re
import subprocess
import time

WIRESHARK_DIR = r"C:\Program Files\Wireshark"


def tool(name: str) -> str:
    p = os.path.join(WIRESHARK_DIR, name)
    if not os.path.isfile(p):
        raise RuntimeError(f"{name} not found in {WIRESHARK_DIR} (install Wireshark with Npcap)")
    return p


def interfaces() -> list[tuple[str, str]]:
    """(device, friendly name) as listed by dumpcap -D."""
    out = subprocess.run([tool("dumpcap.exe"), "-D"], capture_output=True, text=True,
                         encoding="utf-8", errors="replace").stdout
    res = []
    for line in out.splitlines():
        m = re.match(r"\s*\d+\.\s+(\S+)(?:\s+\((.*)\))?", line)
        if m:
            res.append((m.group(1), m.group(2) or ""))
    return res


def resolve_interface(name: str) -> str:
    """Accept a dumpcap device path or the Windows adapter name (e.g. 'Ethernet')."""
    if name.startswith("\\Device\\"):
        return name
    for dev, friendly in interfaces():
        if friendly == name:
            return dev
    raise RuntimeError(f"capture interface '{name}' not found; dumpcap sees: "
                       f"{[f for _, f in interfaces()]}")


class Capture:
    def __init__(self, interface: str, outfile: str, bpf: str | None = None):
        self.outfile = outfile
        cmd = [tool("dumpcap.exe"), "-i", resolve_interface(interface), "-w", outfile, "-q"]
        if bpf:
            cmd += ["-f", bpf]
        self.proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        for _ in range(50):                          # wait until dumpcap really captures
            if os.path.exists(outfile) or self.proc.poll() is not None:
                break
            time.sleep(0.1)
        if self.proc.poll() is not None:
            err = self.proc.stderr.read().decode(errors="replace")
            raise RuntimeError(f"dumpcap exited: {err.strip()}")

    def stop(self) -> str:
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        return self.outfile
