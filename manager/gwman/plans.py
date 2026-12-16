"""Bus plans: draft copies of the gateways' configs to try moving devices between buses.

A plan never touches the TFTP directory: it is kept in /data/plans/<id>.json and its
configs can be downloaded. A device is a slave id on one bus, with all its slave= lines.
"""
from __future__ import annotations

import datetime as dt
import json
import os
import re
import threading
from dataclasses import asdict, dataclass, field
from pathlib import Path

from . import busload, cfgfile

ID_RE = re.compile(r"^[a-z0-9][a-z0-9-]{0,47}$")


class PlanError(ValueError):
    pass


@dataclass
class Bus:
    id: str
    name: str
    cfg: str                       # the config text
    mac: str = ""                  # the gateway it was copied from, "" for a new bus

    def config(self) -> cfgfile.GatewayConfig:
        return cfgfile.parse(self.cfg)


@dataclass
class Plan:
    id: str
    name: str
    created: str = ""
    buses: list[Bus] = field(default_factory=list)
    response_ms: dict[str, float] = field(default_factory=dict)    # "<bus id>:<slave>" -> ms
    default_response_ms: float = busload.DEFAULT_RESPONSE_MS
    device_types: dict[str, str] = field(default_factory=dict)    # "<bus id>:<slave>" -> profile id
    device_names: dict[str, str] = field(default_factory=dict)    # "<bus id>:<slave>" -> name
    size_limit: int = cfgfile.CONFIG_FILE_MAX                       # 0: no limit
    log: list[str] = field(default_factory=list)                    # what was moved

    # -- lookups ---------------------------------------------------------
    def bus(self, bus_id: str) -> Bus:
        for b in self.buses:
            if b.id == bus_id:
                return b
        raise PlanError(f"no bus {bus_id}")

    def responses(self, bus_id: str) -> dict[int, float]:
        out = {}
        for k, v in self.response_ms.items():
            b, _, s = k.rpartition(":")
            if b == bus_id:
                out[int(s)] = v
        return out

    def names(self, bus_id: str) -> dict[int, str]:
        return self._per_slave(self.device_names, bus_id)

    def set_name(self, bus_id: str, slave: int, name: str) -> None:
        self.bus(bus_id)
        name = " ".join(name.split())[:60]
        if name:
            self.device_names[f"{bus_id}:{slave}"] = name
        else:
            self.device_names.pop(f"{bus_id}:{slave}", None)

    def types(self, bus_id: str) -> dict[int, str]:
        return self._per_slave(self.device_types, bus_id)

    @staticmethod
    def _per_slave(d: dict, bus_id: str) -> dict:
        out = {}
        for k, v in d.items():
            b, _, s = k.rpartition(":")
            if b == bus_id:
                out[int(s)] = v
        return out

    def set_type(self, bus_id: str, slave: int, type_id: str) -> None:
        self.bus(bus_id)
        if type_id:
            self.device_types[f"{bus_id}:{slave}"] = type_id
        else:
            self.device_types.pop(f"{bus_id}:{slave}", None)

    def _rekey(self, old: str, new: str) -> None:
        for d in (self.response_ms, self.device_types, self.device_names):
            if old in d:
                d[new] = d.pop(old)

    def evaluate(self) -> list[tuple[Bus, busload.BusLoad, list[str]]]:
        rows = []
        for b in self.buses:
            c = b.config()
            rows.append((b, busload.compute(c, self.responses(b.id), self.default_response_ms,
                                            self.size_limit or None), c.errors()))
        return rows

    # -- changes ---------------------------------------------------------
    def add_bus(self, name: str, cfg: cfgfile.GatewayConfig, mac: str = "") -> Bus:
        name = name.strip()[:40] or f"bus {len(self.buses) + 1}"
        base = re.sub(r"[^a-z0-9]+", "-", name.lower()).strip("-") or "bus"
        bid, n = base, 2
        while any(b.id == bid for b in self.buses):
            bid, n = f"{base}-{n}", n + 1
        b = Bus(bid, name, cfg.render(), mac)
        self.buses.append(b)
        return b

    def remove_bus(self, bus_id: str) -> None:
        b = self.bus(bus_id)
        if b.config().slaves:
            raise PlanError(f"{b.name} still has devices: move them first")
        self.buses.remove(b)

    def move(self, slave: int, src_id: str, dst_id: str) -> str:
        """Move a device with all its lines. Refused across bus speeds/framing and onto
        a bus where that address is taken. Lines that relied on the source's default
        period get it written out, so they keep their rate on the new bus."""
        if src_id == dst_id:
            raise PlanError("source and target are the same bus")
        src, dst = self.bus(src_id), self.bus(dst_id)
        sc, dc = src.config(), dst.config()
        mine = [s for s in sc.slaves if s.slave == slave]
        if not mine:
            raise PlanError(f"{src.name} has no slave {slave}")
        sp, dp = busload.BusParams.of(sc), busload.BusParams.of(dc)
        if (sp.baud, sp.parity, sp.stop_bits) != (dp.baud, dp.parity, dp.stop_bits):
            raise PlanError(f"slave {slave} talks {sp.label}, {dst.name} runs at {dp.label}")
        if any(s.slave == slave for s in dc.slaves):
            raise PlanError(f"address {slave} is already used on {dst.name}")
        # comments above a moved line describe the group: leave them with the next line
        keep: list[cfgfile.SlaveLine] = []
        carry = ""
        for s in sc.slaves:
            if s.slave == slave:
                carry = "\n".join(x for x in (carry, s.comment) if x)
                continue
            if carry:
                s.comment = "\n".join(x for x in (carry, s.comment) if x)
                carry = ""
            keep.append(s)
        if carry:
            sc.unknown += [f"# {c}" for c in carry.splitlines()]
        sc.slaves = keep
        src_default = cfgfile.parse_interval(sc.modbus_poll_interval) or cfgfile.DEFAULT_INTERVAL_MS
        dst_default = cfgfile.parse_interval(dc.modbus_poll_interval) or cfgfile.DEFAULT_INTERVAL_MS
        for s in mine:
            s.comment = ""
            if not s.interval and src_default != dst_default:
                s.interval = sc.modbus_poll_interval or "1s"
            dc.slaves.append(s)
        src.cfg, dst.cfg = sc.render(), dc.render()
        self._rekey(f"{src_id}:{slave}", f"{dst_id}:{slave}")
        msg = f"slave {slave} ({len(mine)} lines): {src.name} -> {dst.name}"
        self.log.append(msg)
        return msg

    def add_device(self, bus_id: str, lines: list[cfgfile.SlaveLine], what: str = "") -> str:
        """A new device on a bus: its slave= lines, checked like the firmware does."""
        b = self.bus(bus_id)
        if not lines:
            raise PlanError("no slave= lines for the device")
        sl = lines[0].slave
        c = b.config()
        if any(s.slave == sl for s in c.slaves):
            raise PlanError(f"address {sl} is already used on {b.name}: edit its lines in the config instead")
        for ln in lines:
            bad = ln.problems()
            if bad:
                raise PlanError(f"{ln.render()}: " + "; ".join(bad))
        c.slaves += lines
        b.cfg = c.render()
        msg = f"slave {sl}{' (' + what + ')' if what else ''}, {len(lines)} lines: added to {b.name}"
        self.log.append(msg)
        return msg

    def remove_device(self, bus_id: str, slave: int) -> str:
        b = self.bus(bus_id)
        c = b.config()
        mine = [s for s in c.slaves if s.slave == slave]
        if not mine:
            raise PlanError(f"{b.name} has no slave {slave}")
        keep, carry = [], ""
        for s in c.slaves:                       # comments stay with the next line, as in move()
            if s.slave == slave:
                carry = "\n".join(x for x in (carry, s.comment) if x)
                continue
            if carry:
                s.comment = "\n".join(x for x in (carry, s.comment) if x)
                carry = ""
            keep.append(s)
        c.slaves = keep
        b.cfg = c.render()
        self.response_ms.pop(f"{bus_id}:{slave}", None)
        self.device_types.pop(f"{bus_id}:{slave}", None)
        self.device_names.pop(f"{bus_id}:{slave}", None)
        msg = f"slave {slave} ({len(mine)} lines): removed from {b.name}"
        self.log.append(msg)
        return msg

    def set_device(self, bus_id: str, slave: int, lines: list[cfgfile.SlaveLine]) -> str:
        """Replace the slave= lines of one device (its address may change: lines carry it).
        The new lines take the place of the first old one; checked like the firmware does."""
        b = self.bus(bus_id)
        if not lines:
            raise PlanError("a device needs at least one line: remove it from the bus instead")
        new = lines[0].slave
        c = b.config()
        if not any(s.slave == slave for s in c.slaves):
            raise PlanError(f"{b.name} has no slave {slave}")
        if new != slave and any(s.slave == new for s in c.slaves):
            raise PlanError(f"address {new} is already used on {b.name}")
        for ln in lines:
            bad = ln.problems()
            if bad:
                raise PlanError(f"{ln.render()}: " + "; ".join(bad))
        out, done = [], False
        for s in c.slaves:
            if s.slave != slave:
                out.append(s)
            elif not done:
                out += lines
                done = True
        c.slaves = out
        b.cfg = c.render()
        if new != slave:
            self._rekey(f"{bus_id}:{slave}", f"{bus_id}:{new}")
        msg = f"slave {slave}{' -> ' + str(new) if new != slave else ''}: {len(lines)} lines on {b.name}"
        self.log.append(msg)
        return msg

    def set_config(self, bus_id: str, text: str) -> str:
        """Replace a bus's config text (any edit). Refused if the gateway would refuse it;
        a missing broker is allowed in a draft."""
        b = self.bus(bus_id)
        c = cfgfile.parse(text.replace("\r\n", "\n"))
        bad = [e for e in c.errors() if not e.startswith("mqtt_broker")]
        if bad:
            raise PlanError("; ".join(bad))
        c.crlf = b.config().crlf
        b.cfg = c.render()
        msg = f"{b.name}: config edited ({len(c.slaves)} lines)"
        self.log.append(msg)
        return msg

    def set_response(self, bus_id: str, slave: int, ms: float | None) -> None:
        self.bus(bus_id)
        key = f"{bus_id}:{slave}"
        if ms is None or ms == self.default_response_ms:
            self.response_ms.pop(key, None)
        elif not 0 <= ms <= 5000:
            raise PlanError("response time 0-5000 ms")
        else:
            self.response_ms[key] = ms


class PlanStore:
    def __init__(self, data: Path):
        self.dir = data / "plans"
        self._lock = threading.Lock()

    def path(self, plan_id: str) -> Path:
        if not ID_RE.match(plan_id or ""):
            raise PlanError("bad plan id")
        return self.dir / f"{plan_id}.json"

    def list(self) -> list[Plan]:
        if not self.dir.exists():
            return []
        out = []
        for p in sorted(self.dir.glob("*.json")):
            try:
                out.append(self.load(p.stem))
            except (PlanError, ValueError, KeyError, TypeError):
                continue
        return sorted(out, key=lambda p: p.created, reverse=True)

    def load(self, plan_id: str) -> Plan:
        p = self.path(plan_id)
        if not p.exists():
            raise PlanError("no such plan")
        d = json.loads(p.read_text(encoding="utf-8"))
        d["buses"] = [Bus(**b) for b in d.get("buses", [])]
        known = {k: v for k, v in d.items() if k in Plan.__dataclass_fields__}
        if known.get("size_limit") == 2048:             # the firmware's limit before streamed parsing
            known["size_limit"] = cfgfile.CONFIG_FILE_MAX
        return Plan(**known)

    def save(self, plan: Plan) -> None:
        with self._lock:
            self.dir.mkdir(parents=True, exist_ok=True)
            p = self.path(plan.id)
            tmp = p.with_suffix(".tmp")
            tmp.write_text(json.dumps(asdict(plan), indent=1), encoding="utf-8")
            os.replace(tmp, p)

    def delete(self, plan_id: str) -> None:
        self.path(plan_id).unlink(missing_ok=True)

    def new(self, name: str) -> Plan:
        base = re.sub(r"[^a-z0-9]+", "-", name.lower()).strip("-")[:40] or "plan"
        pid, n = base, 2
        while self.path(pid).exists():
            pid, n = f"{base}-{n}", n + 1
        return Plan(pid, name.strip()[:60] or pid,
                    created=dt.datetime.now().astimezone().isoformat(timespec="seconds"))
