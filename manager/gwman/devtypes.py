"""Device types (profiles/*.json) and the register requests the panel sends (cmd/read, cmd/write).

A profile is general manufacturer data only: a name, a reply time for the bus
load model, register presets for reading, and the ranges that drive outputs
(relays), which the write form flags with an extra warning.
"""
from __future__ import annotations

import json
from dataclasses import dataclass, field
from pathlib import Path

HERE = Path(__file__).parent / "profiles"

FUNCTIONS = {1: "1 · Read coils", 2: "2 · Read discrete inputs",
             3: "3 · Read holding registers", 4: "4 · Read input registers"}
WRITE_FUNCTIONS = {5: "5 · Write single coil", 6: "6 · Write single register"}
READ_MAX = {1: 64, 2: 64, 3: 16, 4: 16}        # firmware diag.c: 64 bits or 16 registers


@dataclass
class Profile:
    id: str
    name: str
    note: str = ""
    response_ms: float = 6.0
    reads: list[dict] = field(default_factory=list)
    outputs: list[dict] = field(default_factory=list)
    lines: list[dict] = field(default_factory=list)     # slave= lines a new device of this type gets

    def output_at(self, fc: int, addr: int) -> str:
        """Label of the output a write would drive, '' if none."""
        for o in self.outputs:
            if o["fc"] == fc and o["addr"] <= addr < o["addr"] + o.get("count", 1):
                return o["label"]
        return ""

    def as_dict(self) -> dict:
        return {"id": self.id, "name": self.name, "note": self.note, "reads": self.reads,
                "outputs": self.outputs, "lines": self.lines}


def load_profiles(folder: Path = HERE) -> dict[str, Profile]:
    out = {}
    for f in sorted(folder.glob("*.json")):
        d = json.loads(f.read_text(encoding="utf-8"))
        out[f.stem] = Profile(id=f.stem, name=d["name"], note=d.get("note", ""),
                              response_ms=float(d.get("response_ms", 6)),
                              reads=d.get("reads", []), outputs=d.get("outputs", []),
                              lines=d.get("lines", []))
    return out


class RequestError(ValueError):
    pass


def _int(v, name: str, lo: int, hi: int) -> int:
    s = str(v).strip()
    if not s.lstrip("-").isdigit():
        raise RequestError(f"{name}: a number please")
    n = int(s)
    if not lo <= n <= hi:
        raise RequestError(f"{name} must be {lo}-{hi}")
    return n


def read_request(slave, fc, addr, count) -> str:
    """The cmd/read payload "slave,fc,addr,count", checked like the firmware does."""
    sl = _int(slave, "slave", 1, 247)
    f = _int(fc, "function", 1, 4)
    a = _int(addr, "address", 0, 65535)
    n = _int(count or 1, "count", 1, READ_MAX[f])
    if a + n > 65536:
        raise RequestError("address + count past 65535")
    return f"{sl},{f},{a},{n}"


def write_request(slave, fc, addr, value) -> str:
    """The cmd/write payload "slave,fc,addr,value": coil 0/1, register 0-65535 or -32768..-1."""
    sl = _int(slave, "slave", 1, 247)
    f = _int(fc, "function", 5, 6)
    a = _int(addr, "address", 0, 65535)
    v = _int(value, "value", 0, 1) if f == 5 else _int(value, "value", -32768, 65535)
    return f"{sl},{f},{a},{v}"
