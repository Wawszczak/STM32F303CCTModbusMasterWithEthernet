"""RS-485 bus load from a gateway's config: how much of the bus time the polling takes.

Model (checked on a test gateway: 5 x MR-DI-4 every 100 ms, model 89 %, measured about 85 %):

    transaction = (request 8 B + reply) x bits per character / baud
                  + device response time
                  + max(modbus_poll_delay_ms, t3.5)
    reply       = 5 + 2n B for FC3/FC4, 5 + ceil(n/8) B for FC1/FC2
    bits/char   = 10 for 8N1, 11 with parity or 2 stop bits
    t3.5        = max(3.5 characters, 1.75 ms)
    load        = sum(transaction / line period) x 100 %

A line's period is its own interval, else modbus_poll_interval, else the firmware's 1 s.
The model is a little pessimistic: it does not overlap the gap with anything.
"""
from __future__ import annotations

import math
import re
from dataclasses import dataclass, field

from . import cfgfile

DEFAULT_RESPONSE_MS = 6.0       # F&F MR-* and SDM-16RO, from cmd/read timings
WARN_PCT, ERROR_PCT = 80.0, 90.0
NOISY_WARN_PCT = 1.0            # transactions with the noise flag: a warning from here on
STATS_RE = re.compile(
    r"(?P<period>\d+) s: (?P<polls>\d+) polls/s \(ok (?P<ok>\d+), timeout (?P<timeout>\d+), "
    r"uart err (?P<uart>\d+), bad (?P<bad>\d+)\)(?:, noisy (?P<noisy>\d+))?, slots missed (?P<missed>\d+)")
TAIL_RE = re.compile(r"^, writes ok (\d+) failed (\d+), silent lines (\d+)")


@dataclass
class BusParams:
    baud: int = 115200
    parity: str = "N"
    stop_bits: int = 1

    @property
    def bits_per_char(self) -> int:
        return 10 + (self.parity != "N") + (self.stop_bits - 1)

    @property
    def label(self) -> str:
        return f"{self.baud} 8{self.parity}{self.stop_bits}"

    @classmethod
    def of(cls, cfg: cfgfile.GatewayConfig) -> "BusParams":
        return cls(cfg.modbus_baud, cfg.modbus_parity, cfg.modbus_stop_bits)


def reply_bytes(func: int, count: int) -> int:
    return 5 + (2 * count if func in (3, 4) else math.ceil(count / 8))


def line_period_ms(line: cfgfile.SlaveLine, cfg: cfgfile.GatewayConfig) -> int:
    return (cfgfile.parse_interval(line.interval)
            or cfgfile.parse_interval(cfg.modbus_poll_interval)
            or cfgfile.DEFAULT_INTERVAL_MS)


def transaction_ms(line: cfgfile.SlaveLine, cfg: cfgfile.GatewayConfig, response_ms: float) -> float:
    bus = BusParams.of(cfg)
    char_ms = bus.bits_per_char * 1000.0 / bus.baud
    wire = (8 + reply_bytes(line.func, line.count)) * char_ms
    t35 = max(3.5 * char_ms, 1.75)
    gap = cfg.modbus_poll_delay_ms if cfg.modbus_poll_delay_ms is not None else cfgfile.DEFAULT_POLL_DELAY_MS
    return wire + response_ms + max(gap, t35)


@dataclass
class DeviceLoad:
    slave: int
    lines: int = 0
    polls_per_s: float = 0.0
    pct: float = 0.0
    response_ms: float = DEFAULT_RESPONSE_MS


@dataclass
class BusLoad:
    pct: float
    polls_per_s: float
    lines: int
    size: int
    bus: BusParams
    slots: int = 0                                          # register pool used
    devices: list[DeviceLoad] = field(default_factory=list)
    problems: list[str] = field(default_factory=list)       # over the limits: error level
    notes: list[str] = field(default_factory=list)          # warning level

    @property
    def level(self) -> str:
        if self.problems:
            return "error"
        return "warn" if self.notes else "ok"


def compute(cfg: cfgfile.GatewayConfig, response_ms: dict[int, float] | None = None,
            default_response_ms: float = DEFAULT_RESPONSE_MS,
            size_limit: int | None = cfgfile.CONFIG_FILE_MAX) -> BusLoad:
    """Load of one bus; response_ms: slave id -> its reply time (ms), others get the default."""
    response_ms = response_ms or {}
    devs: dict[int, DeviceLoad] = {}
    for line in cfg.slaves:
        if line.problems():           # the firmware skips it
            continue
        r = response_ms.get(line.slave, default_response_ms)
        d = devs.setdefault(line.slave, DeviceLoad(line.slave, response_ms=r))
        rate = 1000.0 / line_period_ms(line, cfg)
        d.lines += 1
        d.polls_per_s += rate
        d.pct += transaction_ms(line, cfg, r) * rate / 10.0     # ms per s -> %
    total = sum(d.pct for d in devs.values())
    res = BusLoad(pct=total, polls_per_s=sum(d.polls_per_s for d in devs.values()),
                  lines=len(cfg.slaves), size=cfg.source_size or cfg.size(), bus=BusParams.of(cfg),
                  devices=sorted(devs.values(), key=lambda d: d.slave), slots=cfg.pool_used())
    if total > ERROR_PCT:
        res.problems.append(f"bus load {total:.0f} % (over {ERROR_PCT:.0f} %): polls will be late or missed")
    elif total > WARN_PCT:
        res.notes.append(f"bus load {total:.0f} % (over {WARN_PCT:.0f} %): little headroom")
    if res.lines > cfgfile.MAX_SLAVE_LINES:
        res.problems.append(f"{res.lines} slave lines, the firmware takes {cfgfile.MAX_SLAVE_LINES}")
    if res.slots > cfgfile.POOL_SLOTS:
        res.problems.append(f"{res.slots} register slots, the firmware takes {cfgfile.POOL_SLOTS}")
    if size_limit and res.size > size_limit:
        res.problems.append(f"config file {res.size} B, the firmware takes {size_limit} B")
    return res


@dataclass
class Measured:
    period_s: int
    polls_per_s: int
    ok: int
    timeout: int
    uart_err: int
    bad: int
    slots_missed: int
    writes_ok: int | None = None        # newer firmware only
    writes_failed: int | None = None
    silent_lines: int | None = None
    noisy: int | None = None            # transactions with UART noise, good replies too; None: not reported
    restored: int | None = None         # outputs put back after a module lost power
    restore_held: int | None = None     # lines whose restoring is on hold now: too many tries

    @property
    def noisy_pct(self) -> float:
        n = self.ok + self.failed
        return min(100.0, 100.0 * (self.noisy or 0) / n) if n else 0.0

    @property
    def failed(self) -> int:
        return self.timeout + self.uart_err + self.bad

    @property
    def error_pct(self) -> float:
        n = self.ok + self.failed
        return 100.0 * self.failed / n if n else 0.0


def parse_stats(text: str) -> Measured | None:
    """'60 s: 50 polls/s (ok 3000, timeout 0, uart err 0, bad 0), slots missed 0,
    writes ok 0 failed 0, silent lines 0' (the [MB] Stats log line, ModbusTask.c;
    older firmware stops after "slots missed", newer has ", noisy 0" before it)."""
    m = STATS_RE.search(text or "")
    if not m:
        return None
    g = {k: int(v) for k, v in m.groupdict().items() if v is not None}
    r = Measured(g["period"], g["polls"], g["ok"], g["timeout"], g["uart"], g["bad"], g["missed"],
                 noisy=g.get("noisy"))
    t = TAIL_RE.search(text[m.end():])
    if t:
        r.writes_ok, r.writes_failed, r.silent_lines = (int(x) for x in t.groups())
    return r


def from_json(d: dict | None) -> Measured | None:
    """<prefix>/stats: {"interval", "polls", "ok", "timeout", "uart_err", "bad", "missed",
    "writes_ok", "writes_failed", "silent", ...}, newer firmware also "noisy",
    "restored" and "restore_held" (a state, not a count); counts are for the last interval."""
    if not d or not d.get("interval"):
        return None
    n = lambda k: int(d.get(k) or 0)
    return Measured(n("interval"), n("polls") // n("interval"), n("ok"), n("timeout"), n("uart_err"),
                    n("bad"), n("missed"), n("writes_ok"), n("writes_failed"), n("silent"),
                    n("noisy") if "noisy" in d else None,
                    n("restored") if "restored" in d else None,
                    n("restore_held") if "restore_held" in d else None)


def measured(stats: dict | None, line: str) -> Measured | None:
    """The JSON report when the gateway sends one, else the [MB] Stats log line."""
    return from_json(stats) or parse_stats(line)


@dataclass
class Health:
    """The bus as it really runs, from the last Stats line; the model load beside it."""
    level: str                          # ok / warn / error / unknown (no Stats line yet)
    error_pct: float = 0.0              # failed polls / all polls
    failed: int = 0
    silent: int = 0                     # lines the firmware polls only every 10 s
    slots_missed: int = 0
    real_pct: float | None = None       # bus time taken, failed polls at their full timeout
    model_pct: float | None = None
    period_s: int = 0
    reasons: list[str] = field(default_factory=list)
    noisy: int | None = None            # None: the firmware does not report it
    noisy_pct: float = 0.0


def health(cfg: cfgfile.GatewayConfig | None, load: BusLoad | None, m: Measured | None,
           silent_slaves: int = 0) -> Health:
    model = load.pct if load else None
    if m is None:
        return Health("unknown", model_pct=model, silent=silent_slaves,
                      reasons=["no [MB] Stats line in the log yet"])
    silent = m.silent_lines if m.silent_lines is not None else silent_slaves
    real = None
    if cfg is not None and load and load.polls_per_s:
        ok_ms = load.pct * 10.0 / load.polls_per_s              # average good transaction
        bus = BusParams.of(cfg)
        char_ms = bus.bits_per_char * 1000.0 / bus.baud
        gap = cfg.modbus_poll_delay_ms if cfg.modbus_poll_delay_ms is not None else cfgfile.DEFAULT_POLL_DELAY_MS
        tmo = cfg.modbus_timeout_ms or cfgfile.DEFAULT_TIMEOUT_MS
        fail_ms = 8 * char_ms + tmo + max(gap, 3.5 * char_ms, 1.75)
        real = (m.ok * ok_ms + m.failed * fail_ms) / (m.period_s * 1000.0) * 100.0
    h = Health("ok", m.error_pct, m.failed, silent, m.slots_missed, real, model, m.period_s,
               noisy=m.noisy, noisy_pct=m.noisy_pct)
    noise = m.noisy_pct >= NOISY_WARN_PCT
    if silent:
        h.reasons.append(f"{silent} silent line{'s' if silent > 1 else ''} (no reply)")
    if m.failed:
        h.reasons.append(f"{m.failed} failed polls ({m.error_pct:.2g} %)")
    if noise:
        h.reasons.append(f"noise in {m.noisy} transactions ({m.noisy_pct:.2g} %), check the wiring")
    if m.slots_missed:
        h.reasons.append(f"{m.slots_missed} slots missed")
    if real is not None and real > WARN_PCT:
        h.reasons.append(f"bus really {real:.0f} % busy")
    if silent or m.error_pct >= 1.0 or (real or 0) > ERROR_PCT:
        h.level = "error"
    elif m.failed or noise or m.slots_missed or (real or 0) > WARN_PCT:
        h.level = "warn"
    return h
