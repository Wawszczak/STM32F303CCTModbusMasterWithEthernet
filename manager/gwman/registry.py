"""Known gateways: who they are, what they last said, kept in /data/gateways.json.

A gateway is learned from three sources:
  * TFTP: it asks for <MAC>.cfg at every start (the only sign of a bare gateway);
  * syslog: host name stm32-<MAC>, boot lines carry version, IP, reset cause;
  * MQTT: <prefix>/status online/offline (mqttc.py).
"""
from __future__ import annotations

import datetime as dt
import json
import os
import re
import threading
from dataclasses import asdict, dataclass, field
from pathlib import Path

from . import cfgfile
from .logs import Entry

HOST_RE = re.compile(r"^stm32-([0-9A-Fa-f]{12})$")
SILENT_RE = re.compile(r"^\[MB\] Slave (\d+) fc(\d+) reg (\d+) silent")
AGAIN_RE = re.compile(r"^\[MB\] Slave (\d+) answering again")
UPTIME_RE = re.compile(r"^\[(\d+)\.(\d{3})\] ")
IP_RE = re.compile(r"\[IP\] (\d+\.\d+\.\d+\.\d+)$")
# How much an address says about the gateway itself: anyone can ask TFTP for <MAC>.cfg
# (a laptop testing the server) or send a line as stm32-<MAC>; only the boot log line is
# the gateway's own word. A weaker source never replaces a stronger one.
IP_RANK = {"": 0, "tftp": 1, "syslog": 2, "boot": 3}
LINE_FACTS = [
    # firmware from 2026-12-17 on says just "Firmware: <version>"
    (re.compile(r"\[BOOT\] Firmware: (.+?)(?: \(built (.+)\))?$"), ("version", "built")),
    (re.compile(r"\[BOOT\] RST: (.+)$"), ("reset_cause",)),
    (re.compile(r"\[MASK\] (\S+)$"), ("netmask",)),
    (re.compile(r"\[GW\] (\S+)$"), ("gateway",)),
    (re.compile(r"\[NET\] TFTP server from \S+ \S+: (\S+)$"), ("tftp_server",)),
    (re.compile(r"\[MB\] Stats (\d+ s: .+)$"), ("bus_stats",)),
    (re.compile(r"\[CFG\] Loaded: (.+)$"), ("config_summary",)),
]


def now() -> dt.datetime:
    return dt.datetime.now().astimezone()


@dataclass
class Gateway:
    mac: str
    name: str = ""
    ip: str = ""
    ip_from: str = ""                   # boot (its own [IP] line) > syslog (sender) > tftp (requester)
    first_seen: str = ""
    last_seen: str = ""
    last_cfg_request: str = ""
    cfg_missing: bool = False           # asked for its config and there was none
    version: str = ""
    built: str = ""
    reset_cause: str = ""
    booted_at: str = ""
    netmask: str = ""
    gateway: str = ""
    tftp_server: str = ""
    bus_stats: str = ""
    stats: dict = field(default_factory=dict)    # last <prefix>/stats (newer firmware)
    stats_at: str = ""
    info_at: str = ""                  # last <prefix>/info: sent on every MQTT connect
    config_summary: str = ""
    mqtt_status: str = ""               # online / offline, from <prefix>/status
    mqtt_status_at: str = ""
    live_prefix: str = ""               # the topic prefix it runs with; its file may hold a new one
    silent: list = field(default_factory=list)   # "slave fcN reg R" lines that stopped answering
    extra: dict = field(default_factory=dict)

    @property
    def host(self) -> str:
        return "stm32-" + self.mac.replace("-", "")

    def state(self, has_cfg: bool) -> str:
        if not has_cfg:
            return "bare"
        if self.mqtt_status == "online":
            return "online"
        if self.mqtt_status == "offline":
            return "offline"
        return "configured"


class Registry:
    def __init__(self, data: Path, tftp_dir: Path):
        self.path = data / "gateways.json"
        self.tftp_dir = tftp_dir
        self._lock = threading.RLock()
        self.gw: dict[str, Gateway] = {}
        self.dirty = False
        if self.path.exists():
            for mac, d in json.loads(self.path.read_text(encoding="utf-8")).items():
                known = {k: v for k, v in d.items() if k in Gateway.__dataclass_fields__}
                self.gw[mac] = Gateway(**known)
        for f in tftp_dir.glob("*.cfg") if tftp_dir.exists() else []:
            mac = cfgfile.mac_from_filename(f.name)
            if mac:
                self._get(mac)

    # -- storage --------------------------------------------------------
    def save(self) -> None:
        with self._lock:
            if not self.dirty:
                return
            tmp = self.path.with_suffix(".tmp")
            tmp.write_text(json.dumps({m: asdict(g) for m, g in self.gw.items()}, indent=1),
                           encoding="utf-8")
            os.replace(tmp, self.path)
            self.dirty = False

    def _get(self, mac: str) -> Gateway:
        g = self.gw.get(mac)
        if g is None:
            g = self.gw[mac] = Gateway(mac=mac, first_seen=now().isoformat(timespec="seconds"))
            self.dirty = True
        return g

    def _ip(self, g: Gateway, ip: str, source: str) -> None:
        if ip and IP_RANK[source] >= IP_RANK.get(g.ip_from, 0):
            self._set(g, ip=ip, ip_from=source)

    def _set(self, g: Gateway, **kv) -> None:
        for k, v in kv.items():
            if getattr(g, k) != v:
                setattr(g, k, v)
                self.dirty = True

    # -- queries --------------------------------------------------------
    def has_cfg(self, mac: str) -> bool:
        return (self.tftp_dir / cfgfile.cfg_name(mac)).is_file()

    def all(self) -> list[tuple[Gateway, str]]:
        with self._lock:
            rows = [(g, g.state(self.has_cfg(g.mac))) for g in self.gw.values()]
        order = {"bare": 0, "offline": 1, "configured": 2, "online": 3}
        return sorted(rows, key=lambda r: (order[r[1]], r[0].name or r[0].mac))

    def get(self, mac: str) -> Gateway | None:
        mac = cfgfile.norm_mac(mac) or ""
        return self.gw.get(mac)

    def by_host(self, host: str) -> Gateway | None:
        m = HOST_RE.match(host)
        return self.gw.get(cfgfile.norm_mac(m.group(1))) if m else None

    # -- events ---------------------------------------------------------
    def on_tftp(self, ip: str, filename: str, found: bool) -> None:
        mac = cfgfile.mac_from_filename(filename)
        if not mac:
            return
        with self._lock:
            g = self._get(mac)
            t = now().isoformat(timespec="seconds")
            self._set(g, last_seen=t, last_cfg_request=t, cfg_missing=not found)
            self._ip(g, ip, "tftp")

    def on_log(self, e: Entry) -> None:
        m = HOST_RE.match(e.host)
        if not m:
            return
        with self._lock:
            g = self._get(cfgfile.norm_mac(m.group(1)))
            self._set(g, last_seen=e.received.isoformat(timespec="seconds"))
            up = UPTIME_RE.match(e.msg)
            body = (e.msg[up.end():] if up else e.msg).rstrip()
            own = IP_RE.search(body)
            if own:
                self._ip(g, own.group(1), "boot")
            elif e.ip:
                self._ip(g, e.ip, "syslog")
            sm, am = SILENT_RE.match(body), AGAIN_RE.match(body)
            if sm:
                key = f"{sm.group(1)} fc{sm.group(2)} reg {sm.group(3)}"
                if key not in g.silent:
                    self._set(g, silent=g.silent + [key])
            elif am:
                self._set(g, silent=[k for k in g.silent if k.split()[0] != am.group(1)])
            if up and body.startswith("[BOOT] RST"):
                self._set(g, silent=[], bus_stats="", stats={})  # Stats of the run before do not count
                ms = int(up.group(1)) * 1000 + int(up.group(2))
                self._set(g, booted_at=(e.received - dt.timedelta(milliseconds=ms))
                          .isoformat(timespec="seconds"))
            for rx, names in LINE_FACTS:
                mm = rx.search(body)
                if mm:
                    self._set(g, **{k: v or "" for k, v in zip(names, mm.groups())})

    def on_info(self, mac: str, info: dict) -> None:
        """<prefix>/info (retained): {"mac", "fw", "ip", "cfg"} from the gateway itself."""
        with self._lock:
            g = self.gw.get(mac)
            if not g:
                return
            self._set(g, info_at=now().isoformat())          # full precision: compared with the update start
            if isinstance(info.get("fw"), str) and info["fw"]:
                self._set(g, version=info["fw"][:64])
            if isinstance(info.get("ip"), str) and IP_RE.fullmatch("[IP] " + info["ip"]):
                self._ip(g, info["ip"], "boot")

    def on_stats(self, mac: str, d: dict) -> None:
        """<prefix>/stats (retained): the bus report as JSON; whole numbers only are kept."""
        with self._lock:
            g = self.gw.get(mac)
            if not g:
                return
            keep = {k[:32]: v for k, v in d.items()
                    if isinstance(v, int) and not isinstance(v, bool) and 0 <= v < 2**32}
            if keep.get("interval"):
                self._set(g, stats=keep, stats_at=now().isoformat(timespec="seconds"))

    def on_mqtt_status(self, mac: str, status: str) -> None:
        with self._lock:
            g = self.gw.get(mac)
            if g:
                self._set(g, mqtt_status=status, mqtt_status_at=now().isoformat(timespec="seconds"))

    def set_live_prefix(self, mac: str, prefix: str) -> list[str]:
        """The gateway runs with this prefix, so no other one does; returns the MACs that lost it."""
        with self._lock:
            lost = [g for g in self.gw.values() if prefix and g.mac != mac and g.live_prefix == prefix]
            for g in lost:
                self._set(g, live_prefix="")
            if mac in self.gw:
                self._set(self.gw[mac], live_prefix=prefix)
            return [g.mac for g in lost]

    def rename(self, mac: str, name: str) -> None:
        with self._lock:
            g = self.get(mac)
            if g:
                self._set(g, name=name.strip()[:64])

    def forget(self, mac: str) -> None:
        with self._lock:
            if self.gw.pop(mac, None):
                self.dirty = True
