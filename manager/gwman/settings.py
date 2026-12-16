"""Process options (command line / environment) and persistent settings on /data."""
from __future__ import annotations

import argparse
import json
import os
import secrets
import threading
from dataclasses import dataclass, field
from pathlib import Path


@dataclass
class Options:
    """Fixed for the life of the process: from the command line or GWMAN_* variables."""
    data: Path
    http_port: int = 8080
    syslog_port: int = 514
    bind: str = "0.0.0.0"
    feed_port: int = 5515                  # syslog-ng -> panel, JSON lines on 127.0.0.1
    public_url: str = ""
    base_path: str = ""                    # e.g. "/gwman" behind a reverse proxy; "" = at the root
    auth: str = "openhab"                  # openhab | oidc | none
    openhab_url: str = ""
    oidc_issuer: str = ""
    oidc_client_id: str = ""
    oidc_client_secret: str = ""
    oidc_require: str = ""                 # "claim=value", e.g. "groups=<object id>"

    @property
    def tftp_dir(self) -> Path:
        return self.data / "tftp"

    @property
    def log_dir(self) -> Path:
        return self.data / "logs"


def parse_options(argv: list[str] | None = None) -> Options:
    env = os.environ.get
    p = argparse.ArgumentParser(prog="gwman", description="Modbus gateway manager")
    p.add_argument("--data", default=env("GWMAN_DATA", "/data"))
    p.add_argument("--http-port", type=int, default=int(env("GWMAN_HTTP_PORT", "8080")))
    p.add_argument("--syslog-port", type=int, default=int(env("GWMAN_SYSLOG_PORT", "514")))
    p.add_argument("--bind", default=env("GWMAN_BIND", "0.0.0.0"))
    p.add_argument("--public-url", default=env("GWMAN_PUBLIC_URL", ""))
    p.add_argument("--base-path", default=env("GWMAN_BASE_PATH", ""))
    p.add_argument("--auth", choices=["openhab", "oidc", "none"], default=env("GWMAN_AUTH", "openhab"))
    p.add_argument("--openhab-url", default=env("GWMAN_OPENHAB_URL", ""))
    a = p.parse_args(argv)
    return Options(
        data=Path(a.data), http_port=a.http_port,
        syslog_port=a.syslog_port, bind=a.bind, public_url=a.public_url.rstrip("/"), base_path=norm_base_path(a.base_path),
        auth=a.auth, openhab_url=a.openhab_url.rstrip("/"),
        oidc_issuer=env("GWMAN_OIDC_ISSUER", "").rstrip("/"),
        oidc_client_id=env("GWMAN_OIDC_CLIENT_ID", ""),
        oidc_client_secret=env("GWMAN_OIDC_CLIENT_SECRET", ""),
        oidc_require=env("GWMAN_OIDC_REQUIRE", ""),
    )


def norm_base_path(v: str) -> str:
    """"gwman", "/gwman/" -> "/gwman"; "" or "/" -> "" (the panel at the root)."""
    v = v.strip().strip("/")
    return f"/{v}" if v else ""


@dataclass
class Settings:
    """Changed from the web panel; kept in /data/settings.json."""
    # Address the gateways reach this container at: syslog_server= in the
    # generated configs. Empty: leave syslog to DHCP option 7.
    advertised_ip: str = ""
    log_retention_days: int = 30
    syslog_forward: str = ""               # "host[:port]", empty = off
    mqtt_broker: str = ""                  # default for new gateways, and our own client
    mqtt_port: int = 1883
    mqtt_user: str = ""
    mqtt_password: str = ""
    topic_root: str = "modbus"             # new gateways get <root>/<mac without dashes>
    openhab_token: str = ""                # REST API token, needed with OIDC login only
    default_response_ms: float = 6.0       # bus load model: a device's reply time
    response_ms: dict = field(default_factory=dict)   # "<topic prefix>:<slave>" -> ms
    device_types: dict = field(default_factory=dict)  # "<topic prefix>:<slave>" -> profile id
    device_names: dict = field(default_factory=dict)  # "<topic prefix>:<slave>" -> what the device does
    extra: dict = field(default_factory=dict)


def _atomic_write(path: Path, text: str) -> None:
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(text, encoding="utf-8")
    os.replace(tmp, path)


class SettingsStore:
    def __init__(self, data: Path):
        self.path = data / "settings.json"
        self._lock = threading.Lock()
        self.value = Settings()
        if self.path.exists():
            raw = json.loads(self.path.read_text(encoding="utf-8"))
            known = {k: v for k, v in raw.items() if k in Settings.__dataclass_fields__}
            self.value = Settings(**known)

    def save(self, **changes) -> Settings:
        with self._lock:
            for k, v in changes.items():
                if k not in Settings.__dataclass_fields__:
                    raise KeyError(k)
                setattr(self.value, k, v)
            _atomic_write(self.path, json.dumps(self.value.__dict__, indent=2))
            return self.value


def prepare_data_dir(opt: Options) -> bytes:
    """Create the volume layout; return the session signing key (made once)."""
    for d in (opt.data, opt.tftp_dir, opt.log_dir):
        d.mkdir(parents=True, exist_ok=True)
    key = opt.data / "secret.key"
    if not key.exists():
        _atomic_write(key, secrets.token_hex(32))
    return key.read_text(encoding="utf-8").strip().encode()
