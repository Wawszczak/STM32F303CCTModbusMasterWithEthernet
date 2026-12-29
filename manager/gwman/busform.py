"""The bus settings form: every global key of a gateway config, each either left to the
firmware default (or DHCP) or set to a value.

One list of fields drives the page, the prefill and the parsing, so a new config key is
added in one place.
"""
from __future__ import annotations

import re
from dataclasses import dataclass

from . import cfgfile

DEFAULT, SET, DHCP = "default", "set", "dhcp"


@dataclass(frozen=True)
class Field:
    key: str                      # GatewayConfig attribute and config key
    label: str
    group: str
    default: object = None        # the firmware's value when the key is missing; None: required
    default_text: str = ""        # how the default is shown
    choices: tuple = ()           # a select instead of a text input
    number: tuple | None = None   # (min, max) for a number input
    placeholder: str = ""
    help: str = ""
    dhcp: bool = False            # missing key: the gateway takes it from DHCP

    @property
    def required(self) -> bool:
        return self.default is None and not self.dhcp


FIELDS = (
    Field("mqtt_broker", "Broker", "MQTT", placeholder="IPv4, e.g. 192.0.2.10",
          help="An IPv4 address: the gateway has no DNS."),
    Field("mqtt_port", "Port", "MQTT", 1883, "1883", number=(1, 65535)),
    Field("mqtt_topic_prefix", "Topic prefix", "MQTT", "", "stm32/<MAC>",
          placeholder="e.g. modbus/DI-B", help="Letters, digits, _ - /, at most 63 characters."),
    Field("mqtt_qos", "QoS", "MQTT", 1, "1", choices=(0, 1)),
    Field("mqtt_retain", "Retain", "MQTT", 1, "1", choices=(0, 1),
          help="1: the broker keeps the last values, so openHAB has them right after a restart."),
    Field("mqtt_log", "Log to <prefix>/log", "MQTT", 0, "0", choices=(0, 1),
          help="1: the gateway also publishes its log over MQTT; it goes to syslog either way."),
    Field("syslog_server", "Syslog server", "Log", "", "option 7", dhcp=True,
          placeholder="IPv4[:port] or off", help="'off' turns syslog off."),
    Field("stats_interval_s", "Stats period (s)", "Log", 60, "60", number=(10, 3600)),
    Field("modbus_baud", "Baud", "Modbus", 115200, "115200", choices=cfgfile.BAUDS),
    Field("modbus_parity", "Parity", "Modbus", "N", "N", choices=("N", "E", "O")),
    Field("modbus_stop_bits", "Stop bits", "Modbus", 1, "1", choices=(1, 2)),
    Field("modbus_poll_interval", "Default period", "Modbus", "", "1s",
          placeholder="e.g. 500ms, 2s, 20Hz", help="Lines without their own period are read this often."),
    Field("modbus_poll_delay_ms", "Gap between requests (ms)", "Modbus", 5, "5", number=(2, 60000)),
    Field("modbus_timeout_ms", "Reply timeout (ms)", "Modbus", 500, "500", number=(10, 5000)),
    Field("modbus_restore_delay_ms", "Gap between restored outputs (ms)", "Modbus", cfgfile.DEFAULT_RESTORE_DELAY_MS,
          str(cfgfile.DEFAULT_RESTORE_DELAY_MS), number=(cfgfile.RESTORE_DELAY_MIN_MS, cfgfile.RESTORE_DELAY_MAX_MS),
          help="Only for lines set to restore: outputs are put back one after another, at least this far apart."),
)
# Optional numbers are None in GatewayConfig when missing; show their firmware default anyway.
_OPTIONAL_NONE = set(cfgfile.OPTIONAL_NUMBERS)
GROUPS = ("MQTT", "Log", "Modbus")


def _missing(f: Field):
    return None if f.key in _OPTIONAL_NONE else f.default


def state(cfg: cfgfile.GatewayConfig) -> dict[str, dict]:
    """{key: {"mode": default|set|dhcp, "value": str}} of a config, for the form."""
    out = {}
    for f in FIELDS:
        v = getattr(cfg, f.key)
        unset = v in ("", None) or (f.key not in _OPTIONAL_NONE and v == f.default)
        mode = SET if f.required or not unset else (DHCP if f.dhcp else DEFAULT)
        out[f.key] = {"mode": mode, "value": "" if v is None else str(v)}
    return out


def initial(settings, name: str = "") -> dict[str, dict]:
    """A new bus: the manager's own broker and syslog filled in, the rest firmware defaults."""
    cfg = cfgfile.GatewayConfig(mqtt_broker=settings.mqtt_broker, mqtt_port=settings.mqtt_port,
                                syslog_server=settings.advertised_ip, modbus_poll_delay_ms=10)
    st = state(cfg)
    st["mqtt_topic_prefix"] = {"mode": SET, "value": prefix_for(settings, name)}
    for f in FIELDS:                       # a value to start from when the user picks "set"
        if not st[f.key]["value"] and f.default not in (None, ""):
            st[f.key]["value"] = str(f.default)
    return st


def prefix_for(settings, name: str) -> str:
    root = settings.topic_root or "modbus"
    return f"{root}/{re.sub(r'[^A-Za-z0-9_-]+', '-', name.strip())}"[:63] if name.strip() else ""


def read(form) -> dict[str, dict]:
    """The posted form as state() gives it (to show it again after an error)."""
    out = {}
    for f in FIELDS:
        mode = str(form.get(f.key + "__mode") or (SET if f.required else DEFAULT))
        if mode not in (DEFAULT, SET, DHCP):
            mode = SET
        out[f.key] = {"mode": mode, "value": str(form.get(f.key, "")).strip()}
    return out


def apply(st: dict[str, dict], cfg: cfgfile.GatewayConfig) -> list[str]:
    """Write the form's values into cfg (its slave lines and other keys stay). Returns the
    values that are not numbers; cfg.errors() checks the rest."""
    bad = []
    for f in FIELDS:
        s = st[f.key]
        if s["mode"] != SET:
            setattr(cfg, f.key, _missing(f))
            continue
        v = s["value"]
        if isinstance(f.default, int):
            if not v.isdigit():
                bad.append(f"{f.label}: a whole number")
                continue
            setattr(cfg, f.key, int(v))
        elif f.key == "modbus_parity":
            setattr(cfg, f.key, cfgfile.PARITY_NAMES.get(v.lower(), v))
        else:
            setattr(cfg, f.key, v)
    return bad
