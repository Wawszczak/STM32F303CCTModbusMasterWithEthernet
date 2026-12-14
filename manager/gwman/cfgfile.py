"""The gateway's config file (<MAC>.cfg): read, check and write.

Mirrors ModbusMasterWithEthernet/Core/Inc/config_parser.h -- keep the two in step.
"""
from __future__ import annotations

import ipaddress
import re
from dataclasses import dataclass, field

MAC_RE = re.compile(r"^([0-9A-F]{2})-([0-9A-F]{2})-([0-9A-F]{2})-([0-9A-F]{2})-([0-9A-F]{2})-([0-9A-F]{2})$")
BAUDS = (1200, 2400, 4800, 9600, 14400, 19200, 38400, 57600, 115200, 230400)
TYPES = ("uint16", "int16", "int32", "uint32", "int32_swap", "uint32_swap")
MAX_SLAVE_LINES = 64        # MODBUS_MAX_SLAVES in the firmware
CONFIG_FILE_MAX = 2048      # CONFIG_FILE_MAX in the firmware


def norm_mac(mac: str) -> str | None:
    """'02:2b:00:24:00:03', '022B00240003', ... -> '02-2B-00-24-00-03'."""
    hexs = re.sub(r"[^0-9A-Fa-f]", "", mac or "").upper()
    if len(hexs) != 12:
        return None
    return "-".join(hexs[i:i + 2] for i in range(0, 12, 2))


def cfg_name(mac: str) -> str:
    return f"{norm_mac(mac)}.cfg"


def mac_from_filename(name: str) -> str | None:
    if not name.lower().endswith(".cfg"):
        return None
    stem = name[:-4].upper()
    return stem if MAC_RE.match(stem) else None


@dataclass
class SlaveLine:
    slave: int
    func: int
    start: int
    count: int
    deadband: int | None = None
    interval: str = ""
    type: str = ""
    comment: str = ""

    def render(self) -> str:
        parts = [str(self.slave), str(self.func), str(self.start), str(self.count)]
        tail = ["" if self.deadband is None else str(self.deadband), self.interval, self.type]
        while tail and tail[-1] == "":
            tail.pop()
        return "slave=" + ",".join(parts + tail)


@dataclass
class GatewayConfig:
    mqtt_broker: str = ""
    mqtt_port: int = 1883
    mqtt_topic_prefix: str = ""
    mqtt_qos: int = 1
    mqtt_retain: int = 1
    mqtt_log: int = 0
    syslog_server: str = ""
    modbus_baud: int = 115200
    modbus_parity: str = "N"
    modbus_stop_bits: int = 1
    modbus_poll_interval: str = ""
    modbus_poll_delay_ms: int | None = None
    modbus_timeout_ms: int | None = None
    stats_interval_s: int | None = None
    slaves: list[SlaveLine] = field(default_factory=list)
    header: str = ""                      # leading comment block, kept as is
    unknown: list[str] = field(default_factory=list)   # lines we do not model, kept

    GLOBAL_KEYS = ("mqtt_broker", "mqtt_port", "mqtt_topic_prefix", "mqtt_qos", "mqtt_retain",
                   "mqtt_log", "syslog_server", "modbus_baud", "modbus_parity",
                   "modbus_stop_bits", "modbus_poll_interval", "modbus_poll_delay_ms",
                   "modbus_timeout_ms", "stats_interval_s")
    DEFAULTS = {"mqtt_port": 1883, "mqtt_qos": 1, "mqtt_retain": 1, "mqtt_log": 0,
                "modbus_baud": 115200, "modbus_parity": "N", "modbus_stop_bits": 1}

    def errors(self) -> list[str]:
        e = []
        try:
            ipaddress.IPv4Address(self.mqtt_broker)
        except ValueError:
            e.append("mqtt_broker: an IPv4 address is needed (the gateway has no DNS)")
        if not 1 <= self.mqtt_port <= 65535:
            e.append("mqtt_port: 1-65535")
        if self.mqtt_topic_prefix and not re.fullmatch(r"[A-Za-z0-9_\-/]{1,63}", self.mqtt_topic_prefix):
            e.append("mqtt_topic_prefix: letters, digits, _ - /, at most 63 characters")
        if self.syslog_server and self.syslog_server != "off":
            host = self.syslog_server.split(":")[0]
            try:
                ipaddress.IPv4Address(host)
            except ValueError:
                e.append("syslog_server: IPv4[:port] or off")
        if self.modbus_baud not in BAUDS:
            e.append(f"modbus_baud: one of {', '.join(map(str, BAUDS))}")
        if self.modbus_parity not in ("N", "E", "O"):
            e.append("modbus_parity: N, E or O")
        if self.modbus_stop_bits not in (1, 2):
            e.append("modbus_stop_bits: 1 or 2")
        if self.modbus_poll_delay_ms is not None and not 2 <= self.modbus_poll_delay_ms <= 60000:
            e.append("modbus_poll_delay_ms: 2-60000")
        if self.modbus_timeout_ms is not None and not 10 <= self.modbus_timeout_ms <= 5000:
            e.append("modbus_timeout_ms: 10-5000")
        if self.stats_interval_s is not None and not 10 <= self.stats_interval_s <= 3600:
            e.append("stats_interval_s: 10-3600")
        if len(self.slaves) > MAX_SLAVE_LINES:
            e.append(f"at most {MAX_SLAVE_LINES} slave lines")
        for s in self.slaves:
            if not 1 <= s.slave <= 247 or s.func not in (1, 2, 3, 4) or s.count < 1 \
                    or s.start + s.count - 1 > 65535 or (s.type and s.type not in TYPES):
                e.append(f"bad line: {s.render()}")
        if len(self.render().encode()) > CONFIG_FILE_MAX:
            e.append(f"file over {CONFIG_FILE_MAX} bytes")
        return e

    def render(self) -> str:
        out = [self.header.rstrip("\n")] if self.header.strip() else []
        for k in self.GLOBAL_KEYS:
            v = getattr(self, k)
            if v in ("", None) or self.DEFAULTS.get(k) == v and k != "modbus_baud":
                continue
            out.append(f"{k}={v}")
        out += self.unknown
        for s in self.slaves:
            if s.comment:
                out.append(f"# {s.comment}")
            out.append(s.render())
        return "\n".join(out) + "\n"


def parse(text: str) -> GatewayConfig:
    cfg = GatewayConfig()
    header, in_header, pending_comment = [], True, ""
    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            in_header = False
            continue
        if line.startswith("#"):
            if in_header:
                header.append(raw)
            else:
                pending_comment = line.lstrip("#").strip()
            continue
        in_header = False
        key, _, val = line.partition("=")
        key, val = key.strip(), val.strip()
        if key == "slave":
            f = [x.strip() for x in val.split(",")]
            try:
                cfg.slaves.append(SlaveLine(
                    int(f[0]), int(f[1]), int(f[2]), int(f[3]),
                    int(f[4]) if len(f) > 4 and f[4] else None,
                    f[5] if len(f) > 5 else "", f[6] if len(f) > 6 else "",
                    pending_comment))
            except (ValueError, IndexError):
                cfg.unknown.append(line)
            pending_comment = ""
        elif key in GatewayConfig.GLOBAL_KEYS:
            cur = getattr(cfg, key)
            if isinstance(cur, int) or key in ("modbus_poll_delay_ms", "modbus_timeout_ms", "stats_interval_s"):
                try:
                    setattr(cfg, key, int(val))
                except ValueError:
                    cfg.unknown.append(line)
            else:
                setattr(cfg, key, val)
        else:
            cfg.unknown.append(line)
    cfg.header = "\n".join(header)
    return cfg
