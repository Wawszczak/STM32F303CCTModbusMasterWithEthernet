"""Firmware update files (.fw) and updating gateways over the network.

The .fw format is FwHeader (64 B, little endian) + the application binary; the
checks mirror the firmware's Core/Src/fw_image.c and tools/mkfw.py, so a file
the panel accepts is one the gateway accepts too.

An update run goes through the chosen gateways one at a time:
  <prefix>/cmd/update <file>  ->  the gateway fetches the file over TFTP (from this
  container: DHCP option 66), checks it and answers on <prefix>/reply/update;
  then it reboots, the bootloader installs the image, and the gateway reports the
  new version in <prefix>/info when it connects to MQTT again (or, older firmware,
  in its boot log). Any failure stops the run: the rest stay as they are.
"""
from __future__ import annotations

import asyncio
import datetime as dt
import os
import re
import struct
import zlib
from dataclasses import dataclass, field
from pathlib import Path

MAGIC = 0x5747424D                      # "MBGW"
FORMAT = 1
PENDING = 0xFFFF
HEADER = 64
VERSION_LEN = 44
APP_ADDR, APP_SIZE = 0x08001000, 0x1F000
MAX_IMAGE = 0x1F000 - 2048
RAM_START, RAM_END = 0x20000000, 0x2000A000
NAME_RE = re.compile(r"^[A-Za-z0-9_-][A-Za-z0-9._-]*\.fw$")
NAME_MAX = 47                           # DIAG_PAYLOAD_MAX - 1 in the firmware


class FirmwareError(Exception):
    pass


@dataclass
class FwInfo:
    name: str = ""
    size: int = 0
    version: str = ""
    length: int = 0
    crc: int = 0
    error: str = ""                     # empty: the gateway will accept it
    mtime: str = ""

    @property
    def ok(self) -> bool:
        return not self.error


def check_name(name: str) -> str:
    if len(name) > NAME_MAX:
        return f"file name longer than {NAME_MAX} characters"
    if not NAME_RE.match(name):
        return "file name: letters, digits, '.', '_' and '-', ending in .fw"
    return ""


def inspect(data: bytes) -> FwInfo:
    """What the gateway's checks would say about this file (fw_image.c)."""
    info = FwInfo(size=len(data))
    if len(data) < HEADER:
        info.error = "too short for a firmware file"
        return info
    magic, fmt, _applied, length, crc, ver, hdr_crc = struct.unpack_from("<IHHII44sI", data, 0)
    info.length, info.crc = length, crc
    info.version = ver.split(b"\0", 1)[0].decode("ascii", "replace")
    pending = data[:4 + 2] + struct.pack("<H", PENDING) + data[8:HEADER - 4]
    if magic != MAGIC:
        info.error = "not a firmware file (magic)"
    elif fmt != FORMAT:
        info.error = "unknown file format"
    elif hdr_crc != zlib.crc32(pending) & 0xFFFFFFFF:
        info.error = "header CRC mismatch"
    elif not 8 <= length <= MAX_IMAGE:
        info.error = "image size out of range"
    elif ver[VERSION_LEN - 1] != 0:
        info.error = "version not terminated"
    elif len(data) != HEADER + length:
        info.error = f"file is {len(data)} bytes, the header says {HEADER + length}"
    elif zlib.crc32(data[HEADER:]) & 0xFFFFFFFF != crc:
        info.error = "image CRC mismatch (damaged file)"
    else:
        sp, pc = struct.unpack_from("<II", data, HEADER)
        if not RAM_START < sp <= RAM_END:
            info.error = "stack pointer not in RAM: not an application binary"
        elif not (pc & 1 and APP_ADDR <= pc < APP_ADDR + APP_SIZE):
            info.error = "not linked for 0x08001000 (reset vector outside slot A)"
    return info


def list_files(tftp_dir: Path) -> list[FwInfo]:
    out = []
    for p in sorted(tftp_dir.glob("*.fw")) if tftp_dir.exists() else []:
        info = inspect(p.read_bytes())
        info.name = p.name
        info.mtime = dt.datetime.fromtimestamp(p.stat().st_mtime).astimezone().isoformat(timespec="seconds")
        out.append(info)
    return out


def save(tftp_dir: Path, name: str, data: bytes) -> FwInfo:
    """Store an uploaded file for TFTP, only if the gateway would accept it."""
    name = os.path.basename(name or "")
    err = check_name(name)
    if err:
        raise FirmwareError(err)
    info = inspect(data)
    if info.error:
        raise FirmwareError(f"{name}: {info.error}")
    p = tftp_dir / name
    if p.exists() and p.read_bytes() != data:
        raise FirmwareError(f"{name} already exists with other contents: delete it first or rename the file")
    tmp = p.with_suffix(".fw.part")
    tmp.write_bytes(data)
    os.replace(tmp, p)
    info.name = name
    return info


def delete(tftp_dir: Path, name: str) -> None:
    if check_name(name):
        raise FirmwareError("no such file")
    p = tftp_dir / name
    if not p.is_file():
        raise FirmwareError("no such file")
    p.unlink()


# ---------------------------------------------------------------- update runs
@dataclass
class Target:
    mac: str
    name: str
    prefix: str
    from_version: str = ""
    state: str = "waiting"              # waiting, downloading, installing, done, failed, skipped, not started
    detail: str = ""
    started: str = ""
    finished: str = ""


@dataclass
class UpdateRun:
    file: str
    version: str
    targets: list[Target]
    started: str = field(default_factory=lambda: _now().isoformat(timespec="seconds"))
    finished: str = ""
    stop: bool = False

    @property
    def running(self) -> bool:
        return not self.finished

    def as_dict(self) -> dict:
        return {"file": self.file, "version": self.version, "started": self.started,
                "finished": self.finished, "running": self.running, "stop": self.stop,
                "targets": [t.__dict__ for t in self.targets]}


def _now() -> dt.datetime:
    return dt.datetime.now().astimezone()


class Updater:
    """At most one run at a time; the last run stays visible until the next."""

    download_timeout = 180.0            # TFTP fetch and check on the gateway
    return_timeout = 150.0              # reboot, bootloader copy (~6 s), start, first log lines
    poll = 1.0

    def __init__(self, mqtt, registry):
        self.mqtt, self.registry = mqtt, registry
        self.run: UpdateRun | None = None
        self.task: asyncio.Task | None = None

    def start(self, file: str, version: str, targets: list[Target]) -> UpdateRun:
        if self.run and self.run.running:
            raise FirmwareError("an update is already running")
        if not targets:
            raise FirmwareError("choose at least one gateway")
        self.run = UpdateRun(file, version, targets)
        self.task = asyncio.get_running_loop().create_task(self._go(self.run))
        return self.run

    def request_stop(self) -> None:
        if self.run and self.run.running:
            self.run.stop = True

    async def _go(self, run: UpdateRun) -> None:
        try:
            for i, t in enumerate(run.targets):
                if run.stop:
                    for rest in run.targets[i:]:
                        rest.state, rest.detail = "not started", "stopped by the user"
                    break
                ok = await self._one(run, t)
                if not ok:
                    for rest in run.targets[i + 1:]:
                        rest.state, rest.detail = "not started", f"the update of {t.name or t.mac} did not succeed"
                    break
        finally:
            run.finished = _now().isoformat(timespec="seconds")

    async def _one(self, run: UpdateRun, t: Target) -> bool:
        t.started = _now().isoformat(timespec="seconds")
        g = self.registry.get(t.mac)
        if g and g.version == run.version:
            t.state, t.detail = "skipped", f"already runs {run.version}"
            t.finished = _now().isoformat(timespec="seconds")
            return True
        t0 = _now()
        t.state, t.detail = "downloading", "the gateway fetches the file over TFTP"
        try:
            reply = await self.mqtt.command(t.prefix, "update", run.file, timeout=self.download_timeout)
        except Exception as ex:                     # MQTT down
            reply = {"result": "error", "error": str(ex)}
        reply = reply or {}
        if reply.get("result") != "ok":
            t.state = "failed"
            err = reply.get("error") or reply.get("result") or "no answer"
            if reply.get("result") == "no answer":
                err += ": is the gateway online, and does its firmware support updates over the network?"
            t.detail = err
            t.finished = _now().isoformat(timespec="seconds")
            return False
        t.state = "installing"
        t.detail = (f"file checked ({reply.get('bytes', '?')} B in {reply.get('ms', '?')} ms); "
                    "rebooting, the bootloader installs it")
        deadline = asyncio.get_running_loop().time() + self.return_timeout
        while asyncio.get_running_loop().time() < deadline:
            await asyncio.sleep(self.poll)
            g = self.registry.get(t.mac)
            # back: a fresh <prefix>/info (every MQTT connect), or a boot log line
            back = g and (_after(g.info_at, t0, 0) or _after(g.booted_at, t0))
            if back and g.version == run.version:
                t.state, t.detail = "done", f"runs {run.version}"
                t.finished = _now().isoformat(timespec="seconds")
                return True
            if back and g.version and g.version != run.version:
                t.state = "failed"
                t.detail = (f"restarted with {g.version}: the bootloader did not install the image "
                            "(see the gateway's log)")
                t.finished = _now().isoformat(timespec="seconds")
                return False
        g = self.registry.get(t.mac)
        back = g and g.mqtt_status == "online" and _after(g.mqtt_status_at, t0)
        t.state = "failed"
        t.detail = ("back online, but it reported no version (no <prefix>/info, and no boot log here)"
                    if back else f"not back within {self.return_timeout:g} s")
        t.finished = _now().isoformat(timespec="seconds")
        return False


def _after(iso: str, t0: dt.datetime, slack: float = 5) -> bool:
    try:
        return dt.datetime.fromisoformat(iso) >= t0 - dt.timedelta(seconds=slack)
    except (TypeError, ValueError):
        return False
