"""Logs: syslog-ng receives and writes them (docker/syslog-ng.conf); here we
  * take its live feed (JSON lines on 127.0.0.1:5515) for the registry and the live view,
  * read the daily files for history, and delete old ones,
  * write forward.conf (sending on to a central syslog server) and reload syslog-ng.
"""
from __future__ import annotations

import asyncio
import collections
import datetime as dt
import ipaddress
import json
import logging
import re
import subprocess
from dataclasses import dataclass
from pathlib import Path
from typing import Callable

log = logging.getLogger("gwman.logs")
SAFE_HOST = re.compile(r"[^A-Za-z0-9._-]")
TFTP_SENT = re.compile(r"^sent (\S+) to (\S+)$")
TFTP_MISSING = re.compile(r"^file (\S+) not found for (\S+)$")


@dataclass
class Entry:
    received: dt.datetime
    ip: str
    host: str
    app: str
    level: str
    msg: str

    def as_dict(self) -> dict:
        return {"t": self.received.isoformat(timespec="seconds"), "ip": self.ip,
                "host": self.host, "app": self.app, "level": self.level, "msg": self.msg}


def entry_from_json(line: str) -> Entry | None:
    try:
        d = json.loads(line)
        t = dt.datetime.fromisoformat(d.get("t", ""))
    except ValueError:
        return None
    return Entry(t, d.get("ip", ""), d.get("host", ""), d.get("app", ""),
                 d.get("level", "info"), d.get("msg", ""))


def tftp_request(e: Entry) -> tuple[str, str, bool] | None:
    """(client ip, file name, found) of a dnsmasq TFTP transfer, else None."""
    if e.app != "dnsmasq-tftp":
        return None
    for rx, found in ((TFTP_SENT, True), (TFTP_MISSING, False)):
        m = rx.match(e.msg.strip())
        if m:
            return m.group(2), m.group(1).rsplit("/", 1)[-1], found
    return None


class LogStore:
    def __init__(self, root: Path, keep_lines: int = 2000):
        self.root = root
        self.recent: dict[str, collections.deque[Entry]] = {}
        self.keep = keep_lines
        self.listeners: set[Callable[[Entry], None]] = set()

    # live feed --------------------------------------------------------
    def add(self, e: Entry) -> None:
        self.recent.setdefault(e.host, collections.deque(maxlen=self.keep)).append(e)
        for cb in list(self.listeners):
            try:
                cb(e)
            except Exception:
                log.exception("log listener failed")

    async def serve(self, host: str = "127.0.0.1", port: int = 5515):
        async def client(reader: asyncio.StreamReader, writer: asyncio.StreamWriter):
            try:
                while line := await reader.readline():
                    e = entry_from_json(line.decode("utf-8", "replace"))
                    if e:
                        self.add(e)
            finally:
                writer.close()
        return await asyncio.start_server(client, host, port, limit=1 << 16)

    # files ------------------------------------------------------------
    def host_dir(self, host: str) -> Path:
        return self.root / SAFE_HOST.sub("_", host)[:64]

    def hosts(self) -> list[str]:
        on_disk = {p.name for p in self.root.iterdir() if p.is_dir()} if self.root.exists() else set()
        return sorted(on_disk | set(self.recent))

    def days(self, host: str) -> list[str]:
        d = self.host_dir(host)
        return sorted((p.stem for p in d.glob("*.log")), reverse=True) if d.exists() else []

    def read_day(self, host: str, day: str, limit: int = 5000) -> list[str]:
        if not re.fullmatch(r"\d{4}-\d\d-\d\d", day):
            return []
        p = self.host_dir(host) / f"{day}.log"
        if not p.exists():
            return []
        return p.read_text(encoding="utf-8", errors="replace").splitlines()[-limit:]

    def prune(self, keep_days: int, today: dt.date | None = None) -> int:
        today = today or dt.date.today()
        n = 0
        for f in self.root.glob("*/*.log"):
            try:
                day = dt.date.fromisoformat(f.stem)
            except ValueError:
                continue
            if (today - day).days > keep_days:
                f.unlink()
                n += 1
        return n


def forward_conf(target: str, port: int = 514) -> str:
    """forward.conf for syslog-ng: gateway logs also go to target ("ip[:port]")."""
    target = (target or "").strip()
    if not target:
        return "# no forwarding\n"
    host, _, p = target.partition(":")
    ipaddress.ip_address(host)                       # ValueError: not an address
    p = int(p or port)
    if not 1 <= p <= 65535:
        raise ValueError("port 1-65535")
    return ("# written by gwman (Settings): gateway logs also go to a central server\n"
            f'destination d_forward {{ syslog("{host}" transport("udp") port({p})); }};\n'
            "log { source(s_gw); destination(d_forward); };\n")


def apply_forward(data: Path, target: str) -> str:
    """Write forward.conf and reload syslog-ng; returns a message for the panel."""
    conf = forward_conf(target)
    d = data / "syslog-ng"
    d.mkdir(parents=True, exist_ok=True)
    (d / "forward.conf").write_text(conf, encoding="utf-8")
    try:
        r = subprocess.run(["syslog-ng-ctl", "reload"], capture_output=True, text=True, timeout=10)
        return "syslog-ng reloaded" if r.returncode == 0 else f"syslog-ng reload failed: {r.stderr.strip()}"
    except FileNotFoundError:
        return "saved (syslog-ng is not running here: development mode)"
