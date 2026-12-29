"""The gateway's config file (<MAC>.cfg): read, check and write.

Mirrors ModbusMasterWithEthernet/Core/Inc/config_parser.h -- keep the two in step.
"""
from __future__ import annotations

import ipaddress
import re
from dataclasses import dataclass, field

MAC_RE = re.compile(r"^([0-9A-F]{2})-([0-9A-F]{2})-([0-9A-F]{2})-([0-9A-F]{2})-([0-9A-F]{2})-([0-9A-F]{2})$")
BAUDS = (1200, 2400, 4800, 9600, 14400, 19200, 38400, 57600, 115200, 230400)
TYPES = ("uint16", "int16", "int32", "uint32", "int32_swap", "uint32_swap", "float32", "float32_swap")
MAX_SLAVE_LINES = 64        # MODBUS_MAX_SLAVES in the firmware
MAX_REGS = 60               # MODBUS_MAX_REGS: registers one FC3/FC4 slave= line reads
MAX_BITS = 32               # MODBUS_MAX_BITS: coils or inputs one FC1/FC2 slave= line reads
POOL_SLOTS = 384            # MODBUS_POOL_SLOTS: registers + coils + inputs of all accepted lines
OLD_MAX_REGS = 8            # firmware before the register pool skips lines reading more
CONFIG_FILE_MAX = 8192      # CONFIG_FILE_MAX in the firmware (streamed parsing)
LINE_MAX = 127              # longer lines are skipped by the firmware (char line[128])
TOPIC_PREFIX_MAX = 63       # MQTT_TOPIC_MAXLEN - 1
INTERVAL_MIN_MS, INTERVAL_MAX_MS = 10, 3600000
DEFAULT_INTERVAL_MS = 1000  # MODBUS_INTERVAL_DEFAULT_MS
DEFAULT_POLL_DELAY_MS = 5   # MODBUS_POLL_DELAY_DEFAULT_MS
DEFAULT_TIMEOUT_MS = 500    # MODBUS_TIMEOUT_DEFAULT_MS
DEFAULT_RESTORE_DELAY_MS = 250    # MODBUS_RESTORE_DELAY_DEFAULT_MS
RESTORE_DELAY_MIN_MS, RESTORE_DELAY_MAX_MS = 50, 10000
RESTORE_MAX = 32            # a restore line has at most this many values (32-bit mask)
RESTORE_SINCE = ""          # first firmware version with the 8th slave= field; "": none released yet
WIDE_TYPES = ("int32", "uint32", "int32_swap", "uint32_swap", "float32", "float32_swap")
FLOAT_TYPES = ("float32", "float32_swap")
_DECIMAL_RE = re.compile(r"^(?=\.?\d)\d{0,9}(\.\d*)?$")   # parse_decimal(): "0.5", ".25", "100"
_DATE_VERSION_RE = re.compile(r"^\d\d-\d\d-\d\d\.\d\d-\d\d$")
_INTERVAL_RE = re.compile(r"^(\d+)(ms|s|min|hz)?$", re.I)


def parse_interval(text: str) -> int | None:
    """'250', '250ms', '5s', '2min', '20Hz' -> milliseconds, None if the firmware refuses it
    (parse_interval() in config_parser.c, including its rounding of Hz)."""
    m = _INTERVAL_RE.match((text or "").strip())
    if not m:
        return None
    v, unit = int(m.group(1)), (m.group(2) or "ms").lower()
    if unit == "ms":
        ms = v
    elif unit == "s":
        ms = v * 1000
    elif unit == "min":
        ms = v * 60000
    else:
        ms = (1000 + v // 2) // v if v else 0
    return ms if INTERVAL_MIN_MS <= ms <= INTERVAL_MAX_MS else None


def has_register_pool(version: str) -> bool:
    """Firmware versioned by build time (YY-MM-DD.HH-MM) came with the register pool."""
    return bool(_DATE_VERSION_RE.match(version or ""))


def has_restore(version: str) -> bool | None:
    """Does this firmware know the mode field of a slave= line? Older ones skip a line that has
    it, so its relays would not even be read. None: the version is not known."""
    if not version:
        return None
    return bool(RESTORE_SINCE and _DATE_VERSION_RE.match(version) and version >= RESTORE_SINCE)


def parse_mode(text: str, count: int) -> tuple[int, str]:
    """The mode field: (mask of the restored values, problem). "" and "report": nothing is
    restored; "restore": all values of the line; "restore:<hex>": bit 0 = its first value."""
    t = (text or "").strip().lower()
    if t in ("", "report"):
        return 0, ""
    full = (1 << max(0, min(count, MAX_REGS))) - 1
    if t == "restore":
        return full, ""
    m = re.fullmatch(r"restore:([0-9a-f]{1,8})", t)
    if not m:
        return 0, "mode: report, restore or restore:<hex mask>"
    mask = int(m.group(1), 16)
    if not mask:
        return 0, "restore mask 0: use report"
    if mask & ~full:
        return 0, "restore mask has bits past the count"
    return mask, ""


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
    deadband: int | str | None = None   # str: a decimal, allowed on float32 lines only
    interval: str = ""
    type: str = ""
    comment: str = ""
    mode: str = ""                      # "" = report; restore[:<hex mask>], see parse_mode()

    @property
    def restores(self) -> int:
        """Mask of the values the gateway puts back after the module lost power; 0: only reports."""
        return parse_mode(self.mode, self.count)[0]

    def problems(self) -> list[str]:
        """Why the firmware would skip this line (parse_slave() in config_parser.c)."""
        p = []
        if not 1 <= self.slave <= 247:
            p.append("slave id 1-247")
        if self.func not in (1, 2, 3, 4):
            p.append("function 1-4 (reads only)")
        top = MAX_BITS if self.func in (1, 2) else MAX_REGS
        if not 1 <= self.count <= top:
            p.append(f"count 1-{top}" + (" for coils and inputs" if self.func in (1, 2) else ""))
        if self.start < 0 or self.start + self.count - 1 > 65535:
            p.append("address past 65535")
        t = self.type.lower()
        if isinstance(self.deadband, str):
            if t not in FLOAT_TYPES or not _DECIMAL_RE.match(self.deadband):
                p.append("deadband: a whole number (a decimal only on float32 lines)")
        elif self.deadband is not None and t not in FLOAT_TYPES and not 0 <= self.deadband <= 65535:
            p.append("deadband 0-65535")
        if self.interval and parse_interval(self.interval) is None:
            p.append("interval: e.g. 250ms, 5s, 2min, 20Hz (10 ms - 1 h)")
        if t and t not in TYPES:
            p.append("type: " + ", ".join(TYPES))
        elif t in WIDE_TYPES:
            if self.func not in (3, 4):
                p.append("32-bit types need FC3 or FC4")
            elif self.count % 2:
                p.append("32-bit types need an even count")
        mask, bad = parse_mode(self.mode, self.count)
        if bad:
            p.append(bad)
        elif mask:
            if self.func not in (1, 3):
                p.append("restore needs FC1 or FC3 (outputs)")
            if t in WIDE_TYPES:
                p.append("restore needs a 16-bit type")
            if self.count > RESTORE_MAX:
                p.append(f"restore: count 1-{RESTORE_MAX}")
        return p

    def render(self) -> str:
        parts = [str(self.slave), str(self.func), str(self.start), str(self.count)]
        tail = ["" if self.deadband is None else str(self.deadband), self.interval, self.type,
                "" if self.mode.lower() == "report" else self.mode.lower()]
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
    modbus_restore_delay_ms: int | None = None
    stats_interval_s: int | None = None
    slaves: list[SlaveLine] = field(default_factory=list)
    header: str = ""                      # leading comment block, kept as is
    unknown: list[str] = field(default_factory=list)   # lines we do not model, kept
    bad_values: list[str] = field(default_factory=list)  # global keys with a non-number value
    source_size: int = 0                  # bytes of the parsed text (0: built in code)
    crlf: bool = False                    # the file had CRLF line ends: keep them (size!)

    GLOBAL_KEYS = ("mqtt_broker", "mqtt_port", "mqtt_topic_prefix", "mqtt_qos", "mqtt_retain",
                   "mqtt_log", "syslog_server", "modbus_baud", "modbus_parity",
                   "modbus_stop_bits", "modbus_poll_interval", "modbus_poll_delay_ms",
                   "modbus_timeout_ms", "modbus_restore_delay_ms", "stats_interval_s")
    DEFAULTS = {"mqtt_port": 1883, "mqtt_qos": 1, "mqtt_retain": 1, "mqtt_log": 0,
                "modbus_baud": 115200, "modbus_parity": "N", "modbus_stop_bits": 1}

    def errors(self) -> list[str]:
        """What makes the firmware refuse the file or skip a line (config_parser.c)."""
        e = list(self.bad_values)
        if not self.mqtt_broker:
            e.append("mqtt_broker: required")
        else:
            try:
                ipaddress.IPv4Address(self.mqtt_broker)
            except ValueError:
                e.append("mqtt_broker: an IPv4 address is needed (the gateway has no DNS)")
        if not 1 <= self.mqtt_port <= 65535:
            e.append("mqtt_port: 1-65535")
        if self.mqtt_qos not in (0, 1):
            e.append("mqtt_qos: 0 or 1")
        if self.mqtt_retain not in (0, 1):
            e.append("mqtt_retain: 0 or 1")
        if self.mqtt_log not in (0, 1):
            e.append("mqtt_log: 0 or 1")
        if self.mqtt_topic_prefix and not re.fullmatch(r"[A-Za-z0-9_\-/]{1,%d}" % TOPIC_PREFIX_MAX,
                                                        self.mqtt_topic_prefix):
            e.append(f"mqtt_topic_prefix: letters, digits, _ - /, at most {TOPIC_PREFIX_MAX} characters")
        if self.syslog_server and self.syslog_server not in ("off", "0"):
            host, _, port = self.syslog_server.partition(":")
            try:
                ipaddress.IPv4Address(host)
                if port and not (port.isdigit() and 1 <= int(port) <= 65535):
                    raise ValueError
            except ValueError:
                e.append("syslog_server: IPv4[:port] or off")
        if self.modbus_baud not in BAUDS:
            e.append(f"modbus_baud: one of {', '.join(map(str, BAUDS))}")
        if self.modbus_parity not in ("N", "E", "O"):
            e.append("modbus_parity: N, E or O")
        if self.modbus_stop_bits not in (1, 2):
            e.append("modbus_stop_bits: 1 or 2")
        if self.modbus_poll_interval and parse_interval(self.modbus_poll_interval) is None:
            e.append("modbus_poll_interval: e.g. 500ms, 2s, 20Hz (10 ms - 1 h)")
        if self.modbus_poll_delay_ms is not None and not 2 <= self.modbus_poll_delay_ms <= 60000:
            e.append("modbus_poll_delay_ms: 2-60000")
        if self.modbus_timeout_ms is not None and not 10 <= self.modbus_timeout_ms <= 5000:
            e.append("modbus_timeout_ms: 10-5000")
        if self.modbus_restore_delay_ms is not None and \
                not RESTORE_DELAY_MIN_MS <= self.modbus_restore_delay_ms <= RESTORE_DELAY_MAX_MS:
            e.append(f"modbus_restore_delay_ms: {RESTORE_DELAY_MIN_MS}-{RESTORE_DELAY_MAX_MS}")
        if self.stats_interval_s is not None and not 10 <= self.stats_interval_s <= 3600:
            e.append("stats_interval_s: 10-3600")
        if len(self.slaves) > MAX_SLAVE_LINES:
            e.append(f"{len(self.slaves)} slave lines, at most {MAX_SLAVE_LINES}")
        for s in self.slaves:
            p = s.problems()
            if p:
                e.append(f"{s.render()}: {'; '.join(p)}")
        for line in self.unknown:
            if line.split("=", 1)[0].strip() == "slave":
                e.append(f"{line}: not slave=<id>,<fc>,<start>,<count>[,<deadband>[,<interval>[,<type>[,<mode>]]]]")
        for line in self.render().splitlines():
            if len(line) > LINE_MAX and not line.lstrip().startswith("#"):   # comments: harmless
                e.append(f"line longer than {LINE_MAX} characters: {line[:40]}...")
        used = self.pool_used()
        if used > POOL_SLOTS:
            e.append(f"the slave lines read {used} registers/coils, at most {POOL_SLOTS} are supported")
        size = self.size()
        if size > CONFIG_FILE_MAX:
            e.append(f"file is {size} bytes, at most {CONFIG_FILE_MAX}")
        return e

    def pool_used(self) -> int:
        """Slots of the firmware's register pool: one per register, coil or input of an accepted line."""
        return sum(s.count for s in self.slaves[:MAX_SLAVE_LINES] if not s.problems())

    def restore_lines(self) -> list[SlaveLine]:
        return [s for s in self.slaves if s.restores]

    def restore_refusal(self, fw: str) -> str:
        """Why this config must not go to a gateway with this firmware; "" when it may."""
        n = len(self.restore_lines())
        if not n or has_restore(fw) is not False:
            return ""
        return (f"{n} slave line(s) use restore, which this gateway's firmware ({fw}) does not know: it would "
                "skip them and stop reading those outputs. Update the firmware first or set them to report")

    def warnings(self, fw: str | None = None) -> list[str]:
        """Accepted by the firmware, but probably not what was meant.
        fw: the version the gateway reports ("" unknown); None: no gateway in view."""
        w = []
        if not self.slaves:
            w.append("no slave= lines: the current firmware refuses such a file and restarts")
        for line in self.unknown:
            key = line.split("=", 1)[0].strip()
            if key == "slave" or line.startswith("#"):
                continue
            if "=" not in line:
                w.append(f"ignored by the gateway (no '='): {line}")
            else:
                w.append(f"unknown key, ignored by the gateway: {key}")
        big = [s for s in self.slaves if s.count > OLD_MAX_REGS and not s.problems()]
        if big and not has_register_pool(fw or ""):
            who = f"this gateway's firmware ({fw})" if fw else "firmware without the register pool"
            w.append(f"{len(big)} slave line(s) read more than {OLD_MAX_REGS}: {who} skips them")
        n = len(self.restore_lines())
        if n and fw is not None and not has_restore(fw):
            w.append(self.restore_refusal(fw) or f"{n} slave line(s) use restore and the gateway's firmware version "
                     "is not known: older firmware skips such lines")
        for s in self.slaves:
            if s.deadband and s.func in (1, 2):
                w.append(f"{s.render()}: deadband is ignored for coils and discrete inputs")
        return w

    def size(self) -> int:
        """Bytes of the file as written (CRLF counts two)."""
        return len(self.render().encode())

    def render(self) -> str:
        out = [self.header.rstrip("\n")] if self.header.strip() else []
        for k in self.GLOBAL_KEYS:
            v = getattr(self, k)
            if v in ("", None) or self.DEFAULTS.get(k) == v and k != "modbus_baud":
                continue
            out.append(f"{k}={v}")
        out += self.unknown
        for s in self.slaves:
            out += [f"# {c}" for c in s.comment.splitlines()]
            out.append(s.render())
        nl = "\r\n" if self.crlf else "\n"
        return nl.join(out) + nl


PARITY_NAMES = {"n": "N", "none": "N", "e": "E", "even": "E", "o": "O", "odd": "O"}


# None when the key is missing
OPTIONAL_NUMBERS = ("modbus_poll_delay_ms", "modbus_timeout_ms", "modbus_restore_delay_ms", "stats_interval_s")


def _uint(text: str) -> int:
    """Digits only, like parse_uint() in the firmware ('+5', '-1', '0x10' are refused)."""
    if not text.isdigit():
        raise ValueError(text)
    return int(text)


def parse_deadband(text: str) -> int | str:
    """A whole number, or the decimal text as written (problems() decides if the type allows it)."""
    if text.isdigit():
        return int(text)
    if _DECIMAL_RE.match(text):
        return text
    raise ValueError(text)


def parse(text: str) -> GatewayConfig:
    cfg = GatewayConfig(crlf="\r\n" in text, source_size=len(text.encode()))
    header, in_header, pending = [], True, []
    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            in_header = False
            continue
        if line.startswith("#"):
            if in_header:
                header.append(raw)
            else:
                pending.append(line.lstrip("#").strip())
            continue
        in_header = False
        key, _, val = line.partition("=")
        key, val = key.strip(), val.strip()
        if key == "slave":
            f = [x.strip() for x in val.split(",")]
            try:
                if not 4 <= len(f) <= 8:
                    raise ValueError
                cfg.slaves.append(SlaveLine(
                    _uint(f[0]), _uint(f[1]), _uint(f[2]), _uint(f[3]),
                    parse_deadband(f[4]) if len(f) > 4 and f[4] else None,
                    f[5] if len(f) > 5 else "", f[6] if len(f) > 6 else "",
                    "\n".join(pending), f[7] if len(f) > 7 else ""))
            except ValueError:
                cfg.unknown += [f"# {c}" for c in pending] + [line]
            pending = []
            continue
        cfg.unknown += [f"# {c}" for c in pending]     # a comment above a setting: keep it
        pending = []
        if key in GatewayConfig.GLOBAL_KEYS:
            cur = getattr(cfg, key)
            if key == "modbus_parity":
                val = PARITY_NAMES.get(val.lower(), val)
            if isinstance(cur, int) or key in OPTIONAL_NUMBERS:
                try:
                    setattr(cfg, key, _uint(val))
                except ValueError:
                    cfg.bad_values.append(f"{key}: not a number: {val}")
            else:
                setattr(cfg, key, val)
        else:
            cfg.unknown.append(line)
    cfg.unknown += [f"# {c}" for c in pending]
    cfg.header = "\n".join(header)
    return cfg
