"""Lines: a line is a config's mqtt_topic_prefix (e.g. modbus/F2); the file on TFTP is <MAC>.cfg.

Assigning a line to a gateway moves (or copies) the file to the new MAC's name.
A moved file stays as <old MAC>.cfg.moved, which TFTP does not serve, so the old
board starts bare and does not publish under the same line.
"""
from __future__ import annotations

from collections import defaultdict
from pathlib import Path

from . import cfgfile


class LineError(ValueError):
    pass


def _prefix(p: Path) -> str:
    cfg = cfgfile.parse(p.read_bytes().decode("utf-8", "replace"))
    mac = cfgfile.mac_from_filename(p.name) or ""
    return cfg.mqtt_topic_prefix or "stm32/" + mac.replace("-", "")


def lines(tftp_dir: Path) -> dict[str, str]:
    """MAC -> line, for every <MAC>.cfg."""
    out = {}
    for f in sorted(tftp_dir.glob("*.cfg")) if tftp_dir.exists() else []:
        mac = cfgfile.mac_from_filename(f.name)
        if mac:
            out[mac] = _prefix(f)
    return out


def collisions(tftp_dir: Path) -> dict[str, list[str]]:
    """Line -> MACs, for lines that two or more config files use."""
    by = defaultdict(list)
    for mac, line in lines(tftp_dir).items():
        by[line].append(mac)
    return {k: v for k, v in by.items() if len(v) > 1}


def _paths(tftp_dir: Path, src: str, dst: str) -> tuple[Path, Path]:
    s, d = cfgfile.norm_mac(src), cfgfile.norm_mac(dst)
    if not s or not d:
        raise LineError("bad MAC address")
    if s == d:
        raise LineError("the same gateway")
    sp, dp = tftp_dir / cfgfile.cfg_name(s), tftp_dir / cfgfile.cfg_name(d)
    if not sp.is_file():
        raise LineError(f"{s} has no config")
    return sp, dp


def _put(dp: Path, data: bytes, overwrite: bool) -> None:
    if dp.exists():
        if not overwrite:
            raise LineError(f"{dp.name} exists: confirm replacing it")
        dp.with_suffix(".cfg.bak").write_bytes(dp.read_bytes())
    tmp = dp.with_suffix(".tmp")
    tmp.write_bytes(data)
    tmp.replace(dp)


def move(tftp_dir: Path, src: str, dst: str, overwrite: bool = False) -> str:
    sp, dp = _paths(tftp_dir, src, dst)
    line = _prefix(sp)
    _put(dp, sp.read_bytes(), overwrite)
    sp.replace(sp.with_suffix(".cfg.moved"))
    return f"line {line} moved from {sp.stem} to {dp.stem}"


def copy(tftp_dir: Path, src: str, dst: str, overwrite: bool = False) -> str:
    sp, dp = _paths(tftp_dir, src, dst)
    line = _prefix(sp)
    _put(dp, sp.read_bytes(), overwrite)
    return f"line {line} copied from {sp.stem} to {dp.stem}: both gateways now publish under it"


def retire(tftp_dir: Path, mac: str) -> str:
    """Take a config off TFTP: it stays beside as <MAC>.cfg.removed, which TFTP does not serve.
    Returns the new file name, "" when there was no config."""
    m = cfgfile.norm_mac(mac)
    if not m:
        raise LineError("bad MAC address")
    p = tftp_dir / cfgfile.cfg_name(m)
    if not p.is_file():
        return ""
    return p.replace(p.with_suffix(".cfg.removed")).name


def install(tftp_dir: Path, mac: str, text: str, overwrite: bool = False) -> None:
    """Write a config (e.g. from a plan) as <MAC>.cfg."""
    m = cfgfile.norm_mac(mac)
    if not m:
        raise LineError("bad MAC address")
    _put(tftp_dir / cfgfile.cfg_name(m), text.encode("utf-8"), overwrite)
