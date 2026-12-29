"""Web panel (FastAPI, server-rendered pages)."""
from __future__ import annotations

import asyncio
import contextlib
import datetime as dt
import json
import logging
import re
from pathlib import Path
from urllib.parse import urlencode, urlsplit

import httpx
from fastapi import Depends, FastAPI, File, Form, HTTPException, Request, UploadFile
from fastapi.responses import (HTMLResponse, JSONResponse, RedirectResponse, Response,
                               StreamingResponse)
from fastapi.staticfiles import StaticFiles
from fastapi.templating import Jinja2Templates

from . import busform, busload, cfgfile, devtypes, firmware, lines, logs
from .auth import COOKIE, OH_REFRESH_KEY, OH_SESSION_COOKIE, Auth, AuthError, Session
from .mqttc import Mqtt
from .plans import PlanError, PlanStore
from .registry import Registry
from .settings import Options, SettingsStore

log = logging.getLogger("gwman.web")
HERE = Path(__file__).parent
PUBLIC = ("/auth/", "/static/", "/health")
RECENT_HOURS = 12                       # dashboard: warnings older than this are history


def _ts(iso: str) -> dt.datetime | None:
    try:
        return dt.datetime.fromisoformat(iso)
    except (TypeError, ValueError):
        return None


class App:
    """Everything the pages need."""

    def __init__(self, opt: Options):
        self.opt = opt
        self.settings = SettingsStore(opt.data)
        self.registry = Registry(opt.data, opt.tftp_dir)
        self.logs = logs.LogStore(opt.log_dir)
        self.auth = Auth(opt)
        self.mqtt = Mqtt(self._on_status, self._on_info, self._on_stats)
        self.heard: dict[str, dict] = {}     # prefix -> last "status", "info" and the "mac" that info names
        self.plans = PlanStore(opt.data)
        self.updater = firmware.Updater(self.mqtt, self.registry)
        self.profiles = devtypes.load_profiles()
        self.logs.listeners.add(self._on_log)

    def _on_log(self, e: logs.Entry) -> None:
        rq = logs.tftp_request(e)
        if rq:
            self.registry.on_tftp(*rq)
            mac = cfgfile.mac_from_filename(rq[1])
            if mac and not rq[2]:            # it starts without a config: no prefix of ours
                self.registry.set_live_prefix(mac, "")
        else:
            self.registry.on_log(e)

    # -- config files ---------------------------------------------------
    def cfg_path(self, mac: str) -> Path:
        return self.opt.tftp_dir / cfgfile.cfg_name(mac)

    def read_cfg(self, mac: str) -> cfgfile.GatewayConfig | None:
        p = self.cfg_path(mac)
        return cfgfile.parse(self.cfg_text(mac)) if p.exists() else None

    def cfg_text(self, mac: str) -> str:
        """The file as it is: bytes decoded, line ends kept (CRLF counts in the size)."""
        return self.cfg_path(mac).read_bytes().decode("utf-8", "replace")

    def write_cfg(self, mac: str, cfg: cfgfile.GatewayConfig) -> None:
        p = self.cfg_path(mac)
        before = self.prefix(mac) if p.exists() else ""
        self.keep_live(mac)
        if p.exists():                      # one step back, for mistakes
            p.with_suffix(".cfg.bak").write_bytes(p.read_bytes())
        tmp = p.with_suffix(".tmp")
        tmp.write_bytes(cfg.render().encode("utf-8"))
        tmp.replace(p)
        after = self.prefix(mac)
        if before and before != after:
            self.move_devices(before, after, keep=before in lines.lines(self.opt.tftp_dir).values())
        self.refresh_prefixes()

    PER_SLAVE = ("device_names", "device_types", "response_ms")     # settings by "<prefix>:<slave>"

    def move_devices(self, src: str, dst: str, slaves: set[int] | None = None, keep: bool = False) -> int:
        """Names, types and reply times go along when a bus gets another prefix. What is already
        there under the new one stays; keep: leave the old entries (another gateway uses them)."""
        changes, n = {}, 0
        for kind in self.PER_SLAVE:
            d = dict(getattr(self.settings.value, kind))
            for sl, v in self._per_slave(d, src).items():
                if (slaves is None or sl in slaves) and f"{dst}:{sl}" not in d:
                    d[f"{dst}:{sl}"] = v
                    n += 1
                    if not keep:
                        del d[f"{src}:{sl}"]
            changes[kind] = d
        if n:
            self.settings.save(**changes)
        return n

    def lost_devices(self, mac: str, cfg: cfgfile.GatewayConfig) -> dict[str, list[str]]:
        """Entries under prefixes that no config file has any more, for slaves of this config
        that lack them: prefix -> what each is ("1 hall")."""
        used, mine = set(lines.lines(self.opt.tftp_dir).values()), self.prefix(mac)
        slaves, names = {str(s.slave) for s in cfg.slaves}, self.settings.value.device_names
        out: dict[str, set[int]] = {}
        for kind in self.PER_SLAVE:
            d = getattr(self.settings.value, kind)
            for k in d:
                p, _, sl = k.rpartition(":")
                if p and p not in used and sl in slaves and f"{mine}:{sl}" not in d:
                    out.setdefault(p, set()).add(int(sl))
        return {p: [f"{sl} {names.get(f'{p}:{sl}', '')}".strip() for sl in sorted(v)]
                for p, v in sorted(out.items())}

    @staticmethod
    def _per_slave(d: dict, prefix: str) -> dict[int, object]:
        out = {}
        for k, v in d.items():
            p, _, sl = k.rpartition(":")
            if p == prefix and sl.isdigit():
                out[int(sl)] = v
        return out

    def device_types(self, prefix: str) -> dict[int, str]:
        return {k: v for k, v in self._per_slave(self.settings.value.device_types, prefix).items()
                if v in self.profiles}

    def device_names(self, prefix: str) -> dict[int, str]:
        return {k: str(v) for k, v in self._per_slave(self.settings.value.device_names, prefix).items() if v}

    def responses(self, prefix: str) -> dict[int, float]:
        """Reply time per slave: its own value, else its device type's."""
        out = {sl: self.profiles[t].response_ms for sl, t in self.device_types(prefix).items()}
        out.update({sl: float(v) for sl, v in self._per_slave(self.settings.value.response_ms, prefix).items()})
        return out

    def bus_load(self, mac: str, cfg: cfgfile.GatewayConfig | None = None) -> busload.BusLoad | None:
        cfg = cfg or self.read_cfg(mac)
        if not cfg or not cfg.slaves:
            return None
        prefix = cfg.mqtt_topic_prefix or self.prefix(mac)
        return busload.compute(cfg, self.responses(prefix), self.settings.value.default_response_ms)

    def prefix(self, mac: str) -> str:
        cfg = self.read_cfg(mac)
        if cfg and cfg.mqtt_topic_prefix:
            return cfg.mqtt_topic_prefix
        return "stm32/" + mac.replace("-", "")          # the firmware's fallback

    def topic(self, mac: str) -> str:
        """The prefix to talk to the gateway under: the one it runs with. Its file may hold
        another, which it reads only at its next start."""
        g = self.registry.get(mac)
        return (g.live_prefix if g else "") or self.prefix(mac)

    def keep_live(self, mac: str) -> None:
        """Before its file changes: until the restart the gateway runs with what the file has now."""
        g = self.registry.get(mac)
        if g and not g.live_prefix and self.registry.has_cfg(g.mac):
            p = self.prefix(g.mac)
            if not any(o.live_prefix == p for o, _ in self.registry.all()):
                self.registry.set_live_prefix(g.mac, p)

    def _bak_prefix(self, mac: str) -> str:
        """The prefix before the last change of the file, for a gateway not heard on MQTT yet."""
        p = self.cfg_path(mac).with_suffix(".cfg.bak")
        try:
            return cfgfile.parse(p.read_bytes().decode("utf-8", "replace")).mqtt_topic_prefix
        except OSError:
            return ""

    def refresh_prefixes(self, owner: str = "") -> None:
        """Whose topics are whose: first who runs with a prefix, then whose file has it. Two
        config files may hold one prefix (a gateway with a new MAC and the old file still
        there): the topics belong to `owner`, else to the gateway heard last; the others have
        no MQTT status of their own."""
        rows = sorted((g for g, st in self.registry.all() if st != "bare"),
                      key=lambda g: (g.mac == owner, g.last_seen))
        prefixes = {b: g.mac for g in rows if not g.live_prefix and (b := self._bak_prefix(g.mac))}
        prefixes.update({self.prefix(g.mac): g.mac for g in rows})
        prefixes.update({self.topic(g.mac): g.mac for g in rows})
        for g in rows:
            if prefixes[self.topic(g.mac)] != g.mac:
                self.registry.on_mqtt_status(g.mac, "")
        self.heard = {p: h for p, h in self.heard.items() if p in prefixes}
        self.mqtt.set_prefixes(prefixes)

    def _runs_with(self, mac: str, prefix: str) -> None:
        """The gateway was heard under this prefix."""
        g = self.registry.get(mac)
        if not g or g.live_prefix == prefix:
            return
        lost = self.registry.set_live_prefix(mac, prefix)
        for m in [mac, *lost]:
            self.registry.on_mqtt_status(m, self.heard.get(self.topic(m), {}).get("status", ""))
        h = self.heard.get(prefix, {})
        if h.get("mac") == mac:
            self.registry.on_info(mac, h["info"])
        self.refresh_prefixes(owner=mac)

    def _on_status(self, mac: str, status: str, prefix: str, live: bool) -> None:
        h = self.heard.setdefault(prefix, {})
        h["status"] = status
        # A gateway says "offline" before a restart (its LWT does otherwise), so "online" under a
        # prefix means that it is there now, also when the message is a retained one.
        if status == "online" and (h.get("mac") == mac or (not h.get("mac") and prefix == self.prefix(mac))):
            self._runs_with(mac, prefix)
        if prefix == self.topic(mac):
            self.registry.on_mqtt_status(mac, status)

    def _on_info(self, mac: str, info: dict, prefix: str, live: bool) -> None:
        """<prefix>/info names its sender: trust that over our guess from the config files."""
        real = cfgfile.norm_mac(str(info.get("mac", "")))
        h = self.heard.setdefault(prefix, {})
        h["mac"], h["info"] = real, info
        now_there = live or h.get("status") == "online"
        if real and real != mac and self.registry.get(real):
            if self.topic(real) == prefix:
                self.refresh_prefixes(owner=real)
            elif not now_there:
                return                       # left by a gateway that has moved on
            mac = real
        if real == mac and now_there:
            self._runs_with(mac, prefix)
        if prefix == self.topic(mac):
            self.registry.on_info(mac, info)

    def _on_stats(self, mac: str, stats: dict, prefix: str, live: bool) -> None:
        if prefix == self.topic(mac):
            self.registry.on_stats(mac, stats)

    def start_mqtt(self) -> None:
        s = self.settings.value
        self.heard.clear()
        self.mqtt.start(asyncio.get_running_loop(), s.mqtt_broker, s.mqtt_port, s.mqtt_user, s.mqtt_password)
        self.refresh_prefixes()


def cookie_values(header: str, name: str) -> list[str]:
    """All values of one cookie name, in the order the browser sent them."""
    out = []
    for part in header.split(";"):
        k, _, v = part.strip().partition("=")
        if k == name and v:
            out.append(v.strip('"'))
    return out


class StripBasePath:
    """Serves the panel under a path prefix (GWMAN_BASE_PATH), e.g. https://openhab.example/gwman/
    next to openHAB: the routes stay at "/" and the prefix is taken off here. A request
    without the prefix is served too, so a proxy may strip it or not."""

    def __init__(self, app, base: str):
        self.app, self.base = app, base

    async def __call__(self, scope, receive, send):
        if scope["type"] in ("http", "websocket"):
            path = scope["path"]
            if path == self.base or path.startswith(self.base + "/"):
                rest = path[len(self.base):] or "/"
                scope = dict(scope, path=rest, raw_path=rest.encode())
        await self.app(scope, receive, send)


def create_app(opt: Options) -> FastAPI:
    core = App(opt)
    B = opt.base_path                                     # "" or "/gwman": prefix of every URL we give out

    async def check_csrf(request: Request):
        """Every POST outside /auth/ carries the session's token (form field or header)."""
        if request.method != "POST" or request.url.path.startswith(PUBLIC):
            return
        form = await request.form()                       # cached: the route reads it again
        token = form.get("csrf") or request.headers.get("x-csrf", "")
        if token != request.state.session.csrf:
            raise HTTPException(403, "Form expired: reload the page.")

    @contextlib.asynccontextmanager
    async def lifespan(_app):
        web.state.feed = await core.logs.serve(port=core.opt.feed_port)
        core.start_mqtt()
        tasks = [asyncio.create_task(housekeeping()), asyncio.create_task(pruning())]
        try:
            yield
        finally:
            for t in tasks:
                t.cancel()
            web.state.feed.close()
            core.registry.save()
            core.mqtt.stop()

    web = FastAPI(title="gwman", docs_url=None, redoc_url=None, lifespan=lifespan,
                  dependencies=[Depends(check_csrf)])
    tpl = Jinja2Templates(directory=str(HERE / "templates"))
    web.mount("/static", StaticFiles(directory=str(HERE / "static")), name="static")
    web.state.core = core

    async def housekeeping():
        while True:
            core.registry.save()
            await asyncio.sleep(10)

    async def pruning():
        while True:
            n = core.logs.prune(core.settings.value.log_retention_days)
            if n:
                log.info("deleted %d old log files", n)
            await asyncio.sleep(6 * 3600)

    # -- sessions and login ----------------------------------------------
    @web.middleware("http")
    async def session_mw(request: Request, call_next):
        # Every gwman_sid the browser sends: an old one with another path (e.g. "/" from before
        # GWMAN_BASE_PATH was set) must not hide the current one. request.cookies keeps only one.
        sids = cookie_values(request.headers.get("cookie", ""), COOKIE)
        sid, s = core.auth.session(sids)
        request.state.sid, request.state.session = sid, s
        path = request.url.path
        public = core.auth.redirect_uri("")[:-len("/auth/callback")] if core.opt.public_url else ""
        if (public and not s.logged_in and request.method == "GET"
                and (path == "/auth/login" or not path.startswith(PUBLIC + ("/api/",)))
                and request.url.netloc != urlsplit(public).netloc):
            # Opened at another address (e.g. http://<ip>:8080): the login has to start where it
            # ends, at public_url, or the callback there cannot find this browser's login state.
            q = f"?{request.url.query}" if request.url.query else ""
            return RedirectResponse(public + path + q, status_code=303)
        if not s.logged_in and not path.startswith(PUBLIC):
            if path.startswith("/api/"):
                resp = JSONResponse({"error": "login needed"}, status_code=401)
            else:
                s.next_url = path
                resp = RedirectResponse(B + "/auth/login", status_code=303)
        else:
            resp = await call_next(request)
        resp.set_cookie(COOKIE, sid, httponly=True, samesite="lax", path=B or "/",
                        secure=request.url.scheme == "https", max_age=12 * 3600)
        if B and len(sids) > 1:
            resp.delete_cookie(COOKIE, path="/")                # a leftover from before the prefix
        return resp

    def asset_v() -> str:
        """Changes with the static files, so a browser never keeps an old app.js."""
        return str(int(max(f.stat().st_mtime for f in (HERE / "static").iterdir())))

    def page(request: Request, name: str, **ctx):
        s: Session = request.state.session
        ctx.update(request=request, base=B, user=s.user, csrf=s.csrf, opt=core.opt, asset_v=asset_v(),
                   mqtt_ok=core.mqtt.connected, mqtt_error=core.mqtt.error)
        return tpl.TemplateResponse(request, name, ctx)

    @web.get("/auth/login")
    async def login(request: Request, sso: str = ""):
        if core.opt.auth == "openhab" and sso != "0":
            # first try the openHAB UI session of this browser (same origin), see Auth.sso
            return tpl.TemplateResponse(request, "sso.html", {"base": B, "asset_v": asset_v(),
                                                              "refresh_key": OH_REFRESH_KEY})
        try:
            url = await core.auth.login_url(request.state.session, str(request.base_url))
        except AuthError as ex:
            return page(request, "error.html", message=str(ex))
        return RedirectResponse(url, status_code=303)

    @web.post("/auth/sso")
    async def sso(request: Request, refresh_token: str = Form("")):
        # A custom header: a page of another site cannot send it without a CORS preflight,
        # so nobody can log this browser in with their own openHAB session.
        if request.headers.get("x-gwman-sso") != "1":
            raise HTTPException(403, "missing header")
        s = request.state.session
        origin = core.opt.public_url or str(request.base_url).rstrip("/")
        origin = "/".join(origin.split("/")[:3])               # scheme://host[:port]
        try:
            await core.auth.sso(s, refresh_token, request.cookies.get(OH_SESSION_COOKIE, ""), origin)
        except (AuthError, httpx.HTTPError) as ex:
            log.info("login from the openHAB session failed: %s", ex)
            return JSONResponse({"error": str(ex)}, status_code=401)
        return {"next": B + (s.next_url or "/")}

    @web.get("/auth/callback")
    async def callback(request: Request, code: str = "", state: str = "", error: str = ""):
        s = request.state.session
        if error:
            return page(request, "error.html", message=f"Login refused: {error}")
        try:
            await core.auth.callback(s, code, state)
        except AuthError as ex:
            return page(request, "error.html", message=str(ex))
        return RedirectResponse(B + (s.next_url or "/"), status_code=303)

    @web.post("/auth/logout")
    async def logout(request: Request):
        core.auth.logout(request.state.sid)
        return RedirectResponse(B + "/", status_code=303)

    @web.get("/health")
    async def health():
        return {"ok": True}

    # -- gateways ---------------------------------------------------------
    @web.get("/", response_class=HTMLResponse)
    async def index(request: Request):
        rows = core.registry.all()
        cfgs = {g.mac: core.read_cfg(g.mac) for g, st in rows if st != "bare"}
        loads = {m: core.bus_load(m, c) if c else None for m, c in cfgs.items()}
        measured = {g.mac: busload.measured(g.stats, g.bus_stats) for g, _ in rows}
        healths = {m: busload.health(c, loads.get(m), measured.get(m),
                                     len(core.registry.get(m).silent)) for m, c in cfgs.items()}
        prefixes = {m: core.prefix(m) for m in cfgs}
        counts = {k: sum(1 for _, st in rows if st == k) for k in ("online", "offline", "configured", "bare")}
        attention = []
        for line, macs in lines.collisions(core.opt.tftp_dir).items():
            attention.append(("error", None, f"line {line} is in {len(macs)} config files: " + ", ".join(macs)))
        for g, st in rows:
            who = g.name or g.mac
            if st == "bare":
                attention.append(("warn", g, f"{who}: new gateway, no config"))
            elif st == "offline":
                attention.append(("error", g, f"{who}: offline"))
            h, l = healths.get(g.mac), loads.get(g.mac)
            if h and h.level in ("warn", "error"):
                attention.append((h.level, g, f"{who}: " + ", ".join(h.reasons)))
            m = measured.get(g.mac)
            if m and m.restore_held:
                attention.append(("error", g, f"{who}: restoring outputs is on hold on {m.restore_held} line"
                                  f"{'s' if m.restore_held > 1 else ''} after too many tries: check the module's power"))
            c = cfgs.get(g.mac)
            if c and c.restore_refusal(g.version):
                attention.append(("error", g, f"{who}: {c.restore_refusal(g.version)}"))
            if g.silent:
                attention.append(("error", g, f"{who}: silent " + "; ".join(g.silent)))
            if l and l.problems:
                attention.append(("error", g, f"{who}: " + "; ".join(l.problems)))
            elif l and l.notes and not (h and h.real_pct is not None):
                attention.append(("warn", g, f"{who}: model " + "; ".join(l.notes)))
        attention.sort(key=lambda a: a[0] != "error")
        names = {g.host: g.name or g.mac for g, _ in rows}
        # what still matters: the last 12 h, and for a gateway only its current run
        cutoff = dt.datetime.now().astimezone() - dt.timedelta(hours=RECENT_HOURS)
        since = {g.host: max(_ts(g.booted_at) or cutoff, cutoff) for g, _ in rows}
        events = sorted((e for q in core.logs.recent.values() for e in q
                         if e.level in ("warning", "warn", "err", "crit", "alert", "emerg")
                         and e.received >= since.get(e.host, cutoff)),
                        key=lambda e: e.received)[-10:][::-1]
        hs = list(healths.values())
        known = [h for h in hs if h.level != "unknown"]
        polls = sum(m.ok + m.failed for m in measured.values() if m)
        failed = sum(m.failed for m in measured.values() if m)
        busiest = max(((h.real_pct if h.real_pct is not None else h.model_pct or 0, h, mac)
                       for mac, h in healths.items()), default=None, key=lambda x: x[0])
        return page(request, "index.html", rows=rows, loads=loads, measured=measured, prefixes=prefixes,
                    noisy_warn=busload.NOISY_WARN_PCT,
                    healths=healths, counts=counts, attention=attention, names=names,
                    events=[e.as_dict() for e in events],
                    total=dict(buses=len(hs), clean=sum(1 for h in known if h.level == "ok"),
                               warn=sum(1 for h in known if h.level == "warn"),
                               bad=sum(1 for h in known if h.level == "error"),
                               unknown=len(hs) - len(known),
                               error_pct=100.0 * failed / polls if polls else None, failed=failed,
                               silent=sum(h.silent for h in hs),
                               busiest=busiest, busiest_gw=core.registry.get(busiest[2]) if busiest else None,
                               devices=sum(len(l.devices) for l in loads.values() if l)))

    def profiles_json() -> str:
        return json.dumps({k: p.as_dict() for k, p in core.profiles.items()}).replace("</", "<\\/")

    def gateway_or_404(mac: str):
        g = core.registry.get(mac)
        if not g:
            raise HTTPException(404, "unknown gateway")
        return g

    @web.get("/gw/{mac}", response_class=HTMLResponse)
    async def gateway(request: Request, mac: str):
        g = gateway_or_404(mac)
        cfg_text = core.cfg_text(g.mac) if core.registry.has_cfg(g.mac) else ""
        recent = [e.as_dict() for e in list(core.logs.recent.get(g.host, []))[-200:]]
        cfg = cfgfile.parse(cfg_text) if cfg_text else None
        prefix = core.prefix(g.mac)
        types = core.device_types(prefix)
        names = core.device_names(prefix)
        slaves = sorted({s.slave for s in cfg.slaves}) if cfg else []
        devices = [dict(slave=sl, type=types.get(sl, ""),
                        lines=sum(1 for s in cfg.slaves if s.slave == sl)) for sl in slaves]
        all_lines = lines.lines(core.opt.tftp_dir)
        others = [(m, ln, core.registry.get(m)) for m, ln in all_lines.items() if m != g.mac]
        twins = [m for m, ln in all_lines.items() if m != g.mac and cfg_text and ln == prefix]
        return page(request, "gateway.html", g=g, state=g.state(bool(cfg_text)), cfg_text=cfg_text,
                    prefix=prefix, running_as=core.topic(g.mac), recent=recent,
                    lost=core.lost_devices(g.mac, cfg) if cfg else {}, cfg=cfg, devices=devices, types=types, names=names, others=others, twins=twins,
                    profiles=core.profiles, functions=devtypes.FUNCTIONS,
                    profiles_json=profiles_json(),
                    write_functions=devtypes.WRITE_FUNCTIONS, read_max=devtypes.READ_MAX,
                    msg=request.query_params.get("msg", ""), err=request.query_params.get("err", ""),
                    cfg_errors=cfg.errors() if cfg else [], cfg_warnings=cfg.warnings(g.version or "") if cfg else [],
                    load=core.bus_load(g.mac, cfg) if cfg else None,
                    measured=busload.measured(g.stats, g.bus_stats), noisy_warn=busload.NOISY_WARN_PCT)

    @web.post("/gw/{mac}/response")
    async def gw_response(mac: str, slave: int = Form(...), ms: str = Form("")):
        """Reply time of one device, for the bus load model."""
        g = gateway_or_404(mac)
        key = f"{core.prefix(g.mac)}:{slave}"
        rs = dict(core.settings.value.response_ms)
        try:
            v = float(ms.replace(",", ".")) if ms.strip() else None
        except ValueError:
            v = None
        if v is None or not 0 <= v <= 5000:
            rs.pop(key, None)
        else:
            rs[key] = v
        core.settings.save(response_ms=rs)
        return RedirectResponse(f"{B}/gw/{g.mac}#load", status_code=303)

    @web.post("/gw/{mac}/type")
    async def gw_type(mac: str, slave: int = Form(...), type: str = Form(""), name: str = Form("")):
        """Name and device type of one slave (type: presets for reads, output warnings for writes,
        reply time)."""
        g = gateway_or_404(mac)
        key = f"{core.prefix(g.mac)}:{slave}"
        ts, ns = dict(core.settings.value.device_types), dict(core.settings.value.device_names)
        if type in core.profiles:
            ts[key] = type
        else:
            ts.pop(key, None)
        name = " ".join(name.split())[:60]
        if name:
            ns[key] = name
        else:
            ns.pop(key, None)
        core.settings.save(device_types=ts, device_names=ns)
        return RedirectResponse(f"{B}/gw/{g.mac}#devices", status_code=303)

    @web.post("/gw/{mac}/recover")
    async def gw_recover(mac: str, src: str = Form(...)):
        """Take the names, types and reply times left under a prefix that no config has any more."""
        g = gateway_or_404(mac)
        cfg = core.read_cfg(g.mac)
        if not cfg or src not in core.lost_devices(g.mac, cfg):
            return gw_back(g.mac, err=f"nothing to take over from {src}", anchor="#load")
        n = core.move_devices(src, core.prefix(g.mac), {s.slave for s in cfg.slaves})
        return gw_back(g.mac, msg=f"{n} device settings taken over from {src}", anchor="#load")

    def gw_back(mac: str, msg: str = "", err: str = "", anchor: str = ""):
        q = urlencode({k: v for k, v in (("msg", msg), ("err", err)) if v})
        return RedirectResponse(f"{B}/gw/{mac}" + (f"?{q}" if q else "") + anchor, status_code=303)

    @web.post("/gw/{mac}/line")
    async def gw_line(mac: str, src: str = Form(...), mode: str = Form("move"), overwrite: str = Form("")):
        """Assign another config's line to this gateway: move (old board goes bare) or copy."""
        g = gateway_or_404(mac)
        core.keep_live(g.mac)
        try:
            other = core.read_cfg(src) if cfgfile.norm_mac(src) else None
            refusal = other.restore_refusal(g.version) if other else ""
            if refusal:
                raise lines.LineError(refusal)
            op = lines.copy if mode == "copy" else lines.move
            msg = op(core.opt.tftp_dir, src, g.mac, overwrite=bool(overwrite))
        except lines.LineError as ex:
            return gw_back(g.mac, err=str(ex), anchor="#line")
        core.refresh_prefixes()
        return gw_back(g.mac, msg=msg + ". Restart the gateway to load it.", anchor="#line")

    @web.post("/gw/{mac}/name")
    async def rename(mac: str, name: str = Form("")):
        core.registry.rename(mac, name)
        return RedirectResponse(f"{B}/gw/{cfgfile.norm_mac(mac)}", status_code=303)

    @web.get("/gw/{mac}/setup", response_class=HTMLResponse)
    async def setup_form(request: Request, mac: str):
        g = gateway_or_404(mac)
        s = core.settings.value
        cfg = core.read_cfg(g.mac) or cfgfile.GatewayConfig(
            mqtt_broker=s.mqtt_broker, mqtt_port=s.mqtt_port,
            mqtt_topic_prefix=f"{s.topic_root}/{g.mac.replace('-', '').lower()}",
            syslog_server=s.advertised_ip, modbus_poll_delay_ms=10, modbus_timeout_ms=100,
            stats_interval_s=300)
        return page(request, "setup.html", g=g, cfg=cfg, errors=[], bauds=cfgfile.BAUDS)

    @web.post("/gw/{mac}/setup", response_class=HTMLResponse)
    async def setup_save(request: Request, mac: str):
        g = gateway_or_404(mac)
        f = await request.form()
        cfg = core.read_cfg(g.mac) or cfgfile.GatewayConfig()

        def num(k, empty=None):
            v = str(f.get(k, "")).strip()
            return int(v) if v.lstrip("-").isdigit() else empty

        cfg.mqtt_broker = str(f.get("mqtt_broker", "")).strip()
        cfg.mqtt_port = num("mqtt_port", 1883)
        cfg.mqtt_topic_prefix = str(f.get("mqtt_topic_prefix", "")).strip()
        cfg.mqtt_qos = 1 if f.get("mqtt_qos") == "1" else 0
        cfg.mqtt_retain = 1 if f.get("mqtt_retain") else 0
        cfg.syslog_server = str(f.get("syslog_server", "")).strip()
        cfg.modbus_baud = num("modbus_baud", 0)
        cfg.modbus_parity = str(f.get("modbus_parity", "N"))
        cfg.modbus_stop_bits = num("modbus_stop_bits", 1)
        cfg.modbus_poll_interval = str(f.get("modbus_poll_interval", "")).strip()
        cfg.modbus_poll_delay_ms = num("modbus_poll_delay_ms")
        cfg.modbus_timeout_ms = num("modbus_timeout_ms")
        cfg.stats_interval_s = num("stats_interval_s")
        errors = cfg.errors()
        if errors:
            return page(request, "setup.html", g=g, cfg=cfg, errors=errors, bauds=cfgfile.BAUDS)
        if f.get("name"):
            core.registry.rename(g.mac, str(f.get("name")))
        core.write_cfg(g.mac, cfg)
        return RedirectResponse(f"{B}/gw/{g.mac}?saved=1", status_code=303)

    @web.post("/gw/{mac}/cfg", response_class=HTMLResponse)
    async def cfg_save(request: Request, mac: str, text: str = Form(...)):
        g = gateway_or_404(mac)
        cfg = cfgfile.parse(text)
        errors = cfg.errors() + [x for x in [cfg.restore_refusal(g.version)] if x]
        if errors:
            return page(request, "error.html", message="Config not saved: " + "; ".join(errors))
        old = core.read_cfg(g.mac)          # a browser always sends CRLF: keep the file's own line ends
        cfg.crlf = old.crlf if old else False
        core.write_cfg(g.mac, cfg)
        return RedirectResponse(f"{B}/gw/{g.mac}?saved=1", status_code=303)

    @web.post("/gw/{mac}/reboot")
    async def reboot(mac: str):
        g = gateway_or_404(mac)
        try:
            await core.mqtt.command(core.topic(g.mac), "reboot", "reboot", want_reply=False)
        except RuntimeError as ex:
            raise HTTPException(503, str(ex))
        return RedirectResponse(f"{B}/gw/{g.mac}?rebooting=1", status_code=303)

    @web.post("/api/gw/{mac}/read")
    async def read_reg(mac: str, slave: str = Form(""), fc: str = Form("3"), addr: str = Form("0"),
                       count: str = Form("1"), req: str = Form("")):
        """Read registers through the gateway (cmd/read): never writes to the bus."""
        g = gateway_or_404(mac)
        try:
            payload = devtypes.read_request(*(req.split(",") + ["1"])[:4]) if req else \
                devtypes.read_request(slave, fc, addr, count)
        except devtypes.RequestError as ex:
            return JSONResponse({"result": "bad request", "error": str(ex)}, status_code=400)
        try:
            return await core.mqtt.command(core.topic(g.mac), "read", payload, timeout=5)
        except RuntimeError as ex:
            return JSONResponse({"result": "error", "req": payload, "error": str(ex)}, status_code=503)

    @web.post("/api/gw/{mac}/write")
    async def write_reg(mac: str, slave: str = Form(""), fc: str = Form("6"), addr: str = Form(""),
                        value: str = Form(""), confirm: str = Form("")):
        """Write one coil or register (cmd/write). Sent only with confirm = the exact request,
        which the page asks for in a dialog that shows slave, function, address and value."""
        g = gateway_or_404(mac)
        try:
            payload = devtypes.write_request(slave, fc, addr, value)
        except devtypes.RequestError as ex:
            return JSONResponse({"result": "bad request", "error": str(ex)}, status_code=400)
        if confirm != payload:
            return JSONResponse({"result": "not confirmed", "req": payload,
                                 "error": "the write was not confirmed"}, status_code=400)
        log.warning("write %s on %s (%s)", payload, g.mac, core.topic(g.mac))
        try:
            return await core.mqtt.command(core.topic(g.mac), "write", payload, timeout=5)
        except RuntimeError as ex:
            return JSONResponse({"result": "error", "req": payload, "error": str(ex)}, status_code=503)

    @web.post("/gw/{mac}/forget")
    async def forget(mac: str):
        g = gateway_or_404(mac)
        if g.state(core.registry.has_cfg(g.mac)) == "online":      # it would start bare next time
            q = urlencode({"err": "this gateway is online and needs its config: disconnect it first"})
            return RedirectResponse(f"{B}/gw/{g.mac}?{q}", status_code=303)
        try:
            kept = lines.retire(core.opt.tftp_dir, g.mac)
        except OSError as ex:
            q = urlencode({"err": f"cannot remove the config file: {ex.strerror}"})
            return RedirectResponse(f"{B}/gw/{g.mac}?{q}", status_code=303)
        core.registry.forget(g.mac)
        core.refresh_prefixes()
        msg = f"{g.name or g.mac} removed" + (f"; its config is off TFTP, kept as {kept}" if kept else "")
        return RedirectResponse(f"{B}/?{urlencode({'msg': msg})}", status_code=303)

    # -- bus plans -----------------------------------------------------------
    def plan_or_404(pid: str):
        try:
            plan = core.plans.load(pid)
        except PlanError:
            raise HTTPException(404, "no such plan")
        plan_follow_macs(plan)
        return plan

    def back(pid: str, msg: str = "", err: str = ""):
        q = urlencode({k: v for k, v in (("msg", msg), ("err", err)) if v})
        return RedirectResponse(f"{B}/plans/{pid}" + (f"?{q}" if q else ""), status_code=303)

    @web.get("/plans", response_class=HTMLResponse)
    async def plans_page(request: Request):
        return page(request, "plans.html", plans=core.plans.list())

    @web.post("/plans")
    async def plan_new(name: str = Form("")):
        """A new plan starts as a copy of every gateway's current config."""
        plan = core.plans.new(name or "plan")
        s = core.settings.value
        plan.default_response_ms = s.default_response_ms
        for g, st in core.registry.all():
            if st != "bare":
                plan_bring(plan, g)
        core.plans.save(plan)
        return back(plan.id)

    def plan_bring(plan, g):
        """Copy a gateway's current config into the plan as a bus."""
        cfg = core.read_cfg(g.mac)
        if cfg is None:
            return None
        prefix = core.prefix(g.mac)
        b = plan.add_bus(g.name or cfg.mqtt_topic_prefix or g.mac, cfg, g.mac)
        for sl, ms in core.responses(prefix).items():
            plan.response_ms[f"{b.id}:{sl}"] = ms
        for sl, t in core.device_types(prefix).items():
            plan.device_types[f"{b.id}:{sl}"] = t
        for sl, n in core.device_names(prefix).items():
            plan.device_names[f"{b.id}:{sl}"] = n
        return b

    def plan_missing(plan) -> list:
        """Gateways with a config that came after the plan was made."""
        macs = {b.mac for b in plan.buses}
        prefixes = {b.config().mqtt_topic_prefix for b in plan.buses}
        return [g for g, st in core.registry.all()
                if st != "bare" and g.mac not in macs and core.prefix(g.mac) not in prefixes]

    def plan_follow_macs(plan) -> None:
        """A bus whose gateway lost its config file (new MAC, file renamed) goes to the
        gateway that has the same topic prefix now."""
        for b in plan.buses:
            if b.mac and not core.registry.has_cfg(b.mac):
                prefix = b.config().mqtt_topic_prefix
                now = [g.mac for g, st in core.registry.all()
                       if prefix and st != "bare" and core.prefix(g.mac) == prefix]
                if len(now) == 1:
                    b.mac = now[0]

    @web.post("/plans/{pid}/bring")
    async def plan_bring_gateway(pid: str, mac: str = Form(...)):
        plan = plan_or_404(pid)
        g = core.registry.get(mac)
        if not g or g.mac not in {m.mac for m in plan_missing(plan)}:
            return back(pid, err="that gateway has no config or is in the plan already")
        b = plan_bring(plan, g)
        plan.log.append(f"{b.name}: copied from gateway {g.mac}")
        core.plans.save(plan)
        return back(pid, msg=f"{b.name} added to the plan")

    @web.get("/plans/{pid}", response_class=HTMLResponse)
    async def plan_page(request: Request, pid: str, msg: str = "", err: str = ""):
        plan = plan_or_404(pid)
        measured = {}
        for b in plan.buses:
            g = core.registry.get(b.mac) if b.mac else None
            if g:
                measured[b.id] = busload.measured(g.stats, g.bus_stats)
        gws = [(g, st) for g, st in core.registry.all()]
        return page(request, "plan.html", plan=plan, rows=plan.evaluate(), measured=measured, gws=gws,
                    missing=plan_missing(plan),
                    types={b.id: plan_meta(plan, b)[0] for b in plan.buses},
                    names={b.id: plan_meta(plan, b)[1] for b in plan.buses},
                    restoring={b.id: {s.slave for s in b.config().restore_lines()} for b in plan.buses},
                    gw_names={g.mac: g.name or g.mac for g, _ in gws},
                    gw_lines={g.mac: core.prefix(g.mac) for g, _ in gws},
                    profiles=core.profiles, functions=devtypes.FUNCTIONS, data_types=cfgfile.TYPES,
                    msg=msg, err=err, bauds=cfgfile.BAUDS, warn_pct=busload.WARN_PCT,
                    error_pct=busload.ERROR_PCT, max_lines=cfgfile.MAX_SLAVE_LINES)

    def plan_meta(plan, b) -> tuple[dict[int, str], dict[int, str]]:
        """Device types and names on a bus of the plan; a plan made before they were kept takes
        the gateway's."""
        mine = any(k.startswith(b.id + ":") for k in (*plan.device_types, *plan.device_names))
        if mine or not b.mac:
            t, n = plan.types(b.id), plan.names(b.id)
        else:
            prefix = b.config().mqtt_topic_prefix or core.prefix(b.mac)
            t, n = core.device_types(prefix), core.device_names(prefix)
        return {sl: v for sl, v in t.items() if v in core.profiles}, n

    def plan_meta_keep(plan, b) -> None:
        """Before a change: the types and names shown so far become the plan's own."""
        t, n = plan_meta(plan, b)
        for sl, v in t.items():
            plan.device_types.setdefault(f"{b.id}:{sl}", v)
        for sl, v in n.items():
            plan.device_names.setdefault(f"{b.id}:{sl}", v)

    @web.post("/plans/{pid}/move")
    async def plan_move(pid: str, slave: int = Form(...), src: str = Form(...), dst: str = Form(...)):
        plan = plan_or_404(pid)
        try:
            msg = plan.move(slave, src, dst)
        except PlanError as ex:
            return back(pid, err=str(ex))
        core.plans.save(plan)
        return back(pid, msg=msg)

    def bus_page(request: Request, plan, bus, st: dict, name: str, err: str = ""):
        s = core.settings.value
        hints = {}
        if s.mqtt_broker:
            hints["mqtt_broker"] = f"The manager's broker: {s.mqtt_broker}."
        if s.advertised_ip:
            hints["syslog_server"] = f"The manager's syslog: {s.advertised_ip}."
        action = f"{B}/plans/{plan.id}/bus" + (f"/{bus.id}/settings" if bus else "")
        r = page(request, "bus.html", plan=plan, bus=bus, st=st, bus_name=name, err=err, action=action,
                 fields=busform.FIELDS, groups=busform.GROUPS, hints=hints, topic_root=s.topic_root)
        r.status_code = 400 if err else 200
        return r

    def bus_save(cfg: cfgfile.GatewayConfig, st: dict) -> str:
        """Apply the form to cfg; the problems the gateway would have with it, "" if none.
        A missing broker is allowed in a draft."""
        bad = busform.apply(st, cfg)
        bad += [e for e in cfg.errors() if e != "mqtt_broker: required"
                and not e.startswith(("slave=", "line longer", "the slave lines", "file is"))]
        return "; ".join(bad)

    @web.get("/plans/{pid}/bus/new", response_class=HTMLResponse)
    async def plan_new_bus(request: Request, pid: str):
        plan = plan_or_404(pid)
        return bus_page(request, plan, None, busform.initial(core.settings.value), "")

    @web.post("/plans/{pid}/bus")
    async def plan_add_bus(request: Request, pid: str):
        plan = plan_or_404(pid)
        f = await request.form()
        st, name = busform.read(f), str(f.get("name", "")).strip()
        pfx = st["mqtt_topic_prefix"]
        if pfx["mode"] == busform.SET and not pfx["value"]:          # the page fills it in from the name
            pfx["value"] = busform.prefix_for(core.settings.value, name)
        cfg = cfgfile.GatewayConfig()
        err = bus_save(cfg, st)
        if err:
            return bus_page(request, plan, None, st, name, err)
        b = plan.add_bus(name, cfg)
        plan.log.append(f"{b.name}: new bus ({busload.BusParams.of(cfg).label})")
        core.plans.save(plan)
        return back(pid, msg=f"added bus {b.name}")

    @web.get("/plans/{pid}/bus/{bid}/settings", response_class=HTMLResponse)
    async def plan_bus_settings(request: Request, pid: str, bid: str):
        plan = plan_or_404(pid)
        try:
            b = plan.bus(bid)
        except PlanError:
            raise HTTPException(404, "no such bus")
        return bus_page(request, plan, b, busform.state(b.config()), b.name)

    @web.post("/plans/{pid}/bus/{bid}/settings")
    async def plan_bus_settings_save(request: Request, pid: str, bid: str):
        plan = plan_or_404(pid)
        try:
            b = plan.bus(bid)
        except PlanError:
            raise HTTPException(404, "no such bus")
        f = await request.form()
        st, name = busform.read(f), str(f.get("name", "")).strip()
        cfg = b.config()
        before = busload.BusParams.of(cfg).label
        err = bus_save(cfg, st)
        after = busload.BusParams.of(cfg).label
        if err:
            return bus_page(request, plan, b, st, name or b.name, err)
        plan_meta_keep(plan, b)              # found by the old prefix, which may change now
        b.cfg, b.name = cfg.render(), (name[:40] or b.name)
        plan.log.append(f"{b.name}: bus settings changed" + (f", {before} -> {after}" if after != before else ""))
        core.plans.save(plan)
        note = f"; the devices on it must be set to {after} too" if cfg.slaves and after != before else ""
        return back(pid, msg=f"saved the settings of {b.name}{note}")

    @web.post("/plans/{pid}/bus/{bid}/device")
    async def plan_add_device(request: Request, pid: str, bid: str):
        """A device that is new on the bus: lines from its type, or one line typed in."""
        plan = plan_or_404(pid)
        f = await request.form()
        try:
            slave = int(str(f.get("slave", "")).strip())
        except ValueError:
            return back(pid, err="slave address: a number 1-247")
        prof = core.profiles.get(str(f.get("type", "")))
        dev_name = " ".join(str(f.get("name", "")).split())[:60]
        comment = dev_name
        try:
            if prof and prof.lines:
                lns = [cfgfile.SlaveLine(slave, d["fc"], d["addr"], d["count"], interval=d.get("interval", ""),
                                         type=d.get("type", ""), comment="") for d in prof.lines]
            else:
                lns = [cfgfile.SlaveLine(slave, int(f.get("fc") or 3), int(f.get("addr") or 0),
                                         int(f.get("count") or 1), interval=str(f.get("interval") or "").strip(),
                                         type=str(f.get("dtype") or "").strip())]
        except ValueError:
            return back(pid, err="function, address and count: numbers")
        lns[0].comment = comment or (f"{prof.name}" if prof and prof.id != "generic" else "")
        try:
            msg = plan.add_device(bid, lns, prof.name if prof else "")
            plan_meta_keep(plan, plan.bus(bid))
            if prof and prof.id != "generic":
                plan.set_type(bid, slave, prof.id)
            plan.set_name(bid, slave, dev_name)
            if prof and prof.response_ms != plan.default_response_ms:
                plan.set_response(bid, slave, prof.response_ms)
        except PlanError as ex:
            return back(pid, err=str(ex))
        core.plans.save(plan)
        return back(pid, msg=msg)

    def device_page(request: Request, plan, b, slave: int, rows: list[dict], addr: str, type_id: str,
                    reply: str, dev_name: str, err: str = ""):
        model = core.profiles[type_id].response_ms if type_id in core.profiles else plan.default_response_ms
        g = core.registry.get(b.mac) if b.mac else None
        r = page(request, "device.html", plan=plan, bus=b, slave=slave, rows=rows, addr=addr, type_id=type_id,
                 reply=reply, reply_model=model, dev_name=dev_name, err=err, profiles=core.profiles, functions=devtypes.FUNCTIONS, data_types=cfgfile.TYPES,
                 max_regs=cfgfile.MAX_REGS, max_bits=cfgfile.MAX_BITS,
                 gw=g, gw_restore=cfgfile.has_restore(g.version) if g else None,
                 profiles_json=profiles_json())
        r.status_code = 400 if err else 200
        return r

    def line_row(s: cfgfile.SlaveLine | None) -> dict:
        if s is None:
            return dict(fc="3", start="", count="", deadband="", interval="", type="", comment="", mode="")
        return dict(fc=str(s.func), start=str(s.start), count=str(s.count),
                    deadband="" if s.deadband is None else str(s.deadband), interval=s.interval,
                    type=s.type, comment=s.comment.replace("\n", " "), mode=s.mode.lower())

    @web.get("/plans/{pid}/bus/{bid}/device/{slave}", response_class=HTMLResponse)
    async def plan_device(request: Request, pid: str, bid: str, slave: int):
        plan = plan_or_404(pid)
        try:
            b = plan.bus(bid)
        except PlanError:
            raise HTTPException(404, "no such bus")
        mine = [s for s in b.config().slaves if s.slave == slave]
        if not mine:
            raise HTTPException(404, "no such device")
        rows = [line_row(s) for s in mine] + [line_row(None)]
        reply = plan.response_ms.get(f"{b.id}:{slave}")
        types, names = plan_meta(plan, b)
        return device_page(request, plan, b, slave, rows, str(slave), types.get(slave, ""),
                           "" if reply is None else f"{reply:g}", names.get(slave, ""))

    @web.post("/plans/{pid}/bus/{bid}/device/{slave}")
    async def plan_device_save(request: Request, pid: str, bid: str, slave: int):
        plan = plan_or_404(pid)
        try:
            b = plan.bus(bid)
        except PlanError:
            raise HTTPException(404, "no such bus")
        f = await request.form()
        n = int(f.get("rows") or 0)
        rows = [{k: str(f.get(f"{k}_{i}", "")).strip()
                 for k in ("fc", "start", "count", "deadband", "interval", "type", "comment", "mode", "del")}
                for i in range(n)]
        addr, type_id = str(f.get("addr", "")).strip(), str(f.get("devtype", ""))
        reply = str(f.get("reply_ms", "")).strip().replace(",", ".")
        dev_name = str(f.get("name", "")).strip()
        lns, err = [], ""
        try:
            new = int(addr)
            for i, rw in enumerate(rows, 1):
                if rw["del"] or (not rw["start"] and not rw["count"]):
                    continue
                try:
                    lns.append(cfgfile.SlaveLine(
                        new, int(rw["fc"]), int(rw["start"]), int(rw["count"]),
                        cfgfile.parse_deadband(rw["deadband"]) if rw["deadband"] else None,
                        rw["interval"], rw["type"], rw["comment"], rw["mode"]))
                except ValueError:
                    raise ValueError(f"line {i}: address and count are whole numbers, deadband a number")
            try:
                ms = float(reply) if reply else None
            except ValueError:
                raise PlanError("reply time: a number of milliseconds")
            if ms is not None and not 0 <= ms <= 5000:
                raise PlanError("reply time 0-5000 ms")
            prof = core.profiles.get(type_id)
            for i, ln in enumerate(lns, 1):
                bad = prof.restore_problem(ln) if prof else ""
                if bad:
                    raise PlanError(f"line {i}: {bad}")
            plan_meta_keep(plan, b)
            msg = plan.set_device(bid, slave, lns)
            plan.set_name(bid, new, dev_name)
            plan.set_response(bid, new, ms)
            plan.set_type(bid, new, type_id if type_id in core.profiles else "")
        except PlanError as ex:                  # a ValueError too: first
            err = str(ex)
        except ValueError as ex:
            err = str(ex) if str(ex).startswith("line") else "slave address: a number 1-247"
        if err:
            return device_page(request, plan, b, slave, rows, addr, type_id, reply, dev_name, err)
        core.plans.save(plan)
        return back(pid, msg=msg)

    @web.post("/plans/{pid}/bus/{bid}/remove")
    async def plan_remove_device(pid: str, bid: str, slave: int = Form(...)):
        plan = plan_or_404(pid)
        try:
            msg = plan.remove_device(bid, slave)
        except PlanError as ex:
            return back(pid, err=str(ex))
        core.plans.save(plan)
        return back(pid, msg=msg)

    @web.post("/plans/{pid}/bus/{bid}/cfg")
    async def plan_edit_cfg(pid: str, bid: str, text: str = Form(...)):
        plan = plan_or_404(pid)
        try:
            msg = plan.set_config(bid, text)
        except PlanError as ex:
            return back(pid, err=f"not saved: {ex}")
        core.plans.save(plan)
        return back(pid, msg=msg)

    @web.post("/plans/{pid}/bus/{bid}/delete")
    async def plan_del_bus(pid: str, bid: str):
        plan = plan_or_404(pid)
        try:
            plan.remove_bus(bid)
        except PlanError as ex:
            return back(pid, err=str(ex))
        core.plans.save(plan)
        return back(pid)

    @web.get("/plans/{pid}/bus/{bid}.cfg")
    async def plan_cfg(pid: str, bid: str):
        plan = plan_or_404(pid)
        try:
            b = plan.bus(bid)
        except PlanError:
            raise HTTPException(404, "no such bus")
        fname = f"{b.mac}.cfg" if b.mac else f"{b.id}.cfg"
        return Response(b.cfg, media_type="text/plain; charset=utf-8",
                        headers={"Content-Disposition": f'attachment; filename="{fname}"'})

    @web.post("/plans/{pid}/bus/{bid}/apply")
    async def plan_apply(pid: str, bid: str, mac: str = Form(...), overwrite: str = Form("")):
        """Write a bus of the plan to a gateway as its <MAC>.cfg (the old file kept as .bak)."""
        plan = plan_or_404(pid)
        try:
            b = plan.bus(bid)
        except PlanError:
            raise HTTPException(404, "no such bus")
        g = core.registry.get(mac)
        if not g:
            return back(pid, err="unknown gateway")
        line = b.config().mqtt_topic_prefix
        for o, st in core.registry.all():
            if line and o.mac != g.mac and st == "online" and line in (core.prefix(o.mac), core.topic(o.mac)):
                return back(pid, err=f"{b.name} not assigned to {g.name or g.mac}: {o.name or o.mac} ({o.mac}) is online "
                                     f"with its line {line}, and two gateways would publish under it")
        c = b.config()
        if c.restore_refusal(g.version):
            return back(pid, err=f"{b.name} not assigned to {g.name or g.mac}: {c.restore_refusal(g.version)}")
        core.keep_live(g.mac)
        try:
            lines.install(core.opt.tftp_dir, g.mac, b.cfg, overwrite=bool(overwrite))
        except lines.LineError as ex:
            return back(pid, err=str(ex))
        b.mac = g.mac
        prefix = c.mqtt_topic_prefix or core.prefix(g.mac)
        types, names = plan_meta(plan, b)
        slaves = {s.slave for s in c.slaves}
        mine = lambda k: k.rpartition(":")[0] == prefix and k.rpartition(":")[2] in {str(x) for x in slaves}
        ts = {k: v for k, v in core.settings.value.device_types.items() if not mine(k)}
        ts.update({f"{prefix}:{sl}": t for sl, t in types.items() if sl in slaves})
        ns = {k: v for k, v in core.settings.value.device_names.items() if not mine(k)}
        ns.update({f"{prefix}:{sl}": n for sl, n in names.items() if sl in slaves})
        rs = dict(core.settings.value.response_ms)
        for sl, ms in plan.responses(b.id).items():
            model = core.profiles[types[sl]].response_ms if sl in types else core.settings.value.default_response_ms
            if sl in slaves and ms != model:
                rs.setdefault(f"{prefix}:{sl}", ms)     # a time set on the gateway page stays
        core.settings.save(device_types=ts, device_names=ns, response_ms=rs)
        old = g.name
        core.registry.rename(g.mac, b.name)  # the gateway now runs this bus
        plan.log.append(f"bus {b.name} written to {old or g.mac}")
        core.plans.save(plan)
        core.refresh_prefixes()
        note = ""
        if c.restore_lines() and cfgfile.has_restore(g.version) is None:
            note = ". Its firmware version is not known: older firmware skips the lines set to restore"
        return back(pid, msg=f"{b.name} written as {g.mac}.cfg; restart the gateway to load it{note}")

    @web.post("/plans/{pid}/delete")
    async def plan_delete(pid: str):
        plan_or_404(pid)
        core.plans.delete(pid)
        return RedirectResponse(B + "/plans", status_code=303)

    # -- logs ---------------------------------------------------------------
    @web.get("/logs", response_class=HTMLResponse)
    async def logs_page(request: Request, host: str = "", day: str = ""):
        hosts = core.logs.hosts()
        host = host or (hosts[0] if hosts else "")
        days = core.logs.days(host) if host else []
        day = day or (days[0] if days else "")
        lines = core.logs.read_day(host, day) if host and day else []
        return page(request, "logs.html", hosts=hosts, host=host, days=days, day=day, lines=lines,
                    names={g.host: g.name for g, _ in core.registry.all()})

    @web.get("/api/logs/stream")
    async def stream(request: Request, host: str = ""):
        q: asyncio.Queue = asyncio.Queue(maxsize=500)

        def listener(e: logs.Entry):
            if not host or e.host == host:
                try:
                    q.put_nowait(e.as_dict())
                except asyncio.QueueFull:
                    pass
        core.logs.listeners.add(listener)

        async def events():
            try:
                while not await request.is_disconnected():
                    try:
                        d = await asyncio.wait_for(q.get(), 15)
                        yield f"data: {json.dumps(d)}\n\n"
                    except asyncio.TimeoutError:
                        yield ": keep-alive\n\n"
            finally:
                core.logs.listeners.discard(listener)
        return StreamingResponse(events(), media_type="text/event-stream")

    # -- firmware -----------------------------------------------------------
    def fw_targets():
        """Gateways that can be updated: with a config, so they have an MQTT prefix."""
        out = []
        for g, st in core.registry.all():
            if st != "bare":
                out.append((g, st, core.topic(g.mac)))
        return out

    @web.get("/firmware", response_class=HTMLResponse)
    async def firmware_page(request: Request, msg: str = ""):
        files = await asyncio.to_thread(firmware.list_files, core.opt.tftp_dir)
        run = core.updater.run
        return page(request, "firmware.html", files=files, gateways=fw_targets(), msg=msg,
                    run=run.as_dict() if run else None, max_image=firmware.MAX_IMAGE)

    @web.post("/firmware/upload")
    async def firmware_upload(request: Request, fw: UploadFile = File(...)):
        data = await fw.read(firmware.HEADER + firmware.MAX_IMAGE + 1)
        try:
            info = await asyncio.to_thread(firmware.save, core.opt.tftp_dir, fw.filename or "", data)
            msg = f"{info.name}: version {info.version}, {info.length} B, ready"
        except firmware.FirmwareError as ex:
            msg = f"Not stored: {ex}"
        return RedirectResponse(f"{B}/firmware?{urlencode({'msg': msg})}", status_code=303)

    @web.post("/firmware/delete")
    async def firmware_delete(request: Request):
        name = str((await request.form()).get("name", ""))
        if core.updater.run and core.updater.run.running and core.updater.run.file == name:
            msg = f"{name} is being installed"
        else:
            try:
                firmware.delete(core.opt.tftp_dir, name)
                msg = f"{name} deleted"
            except firmware.FirmwareError as ex:
                msg = str(ex)
        return RedirectResponse(f"{B}/firmware?{urlencode({'msg': msg})}", status_code=303)

    @web.post("/firmware/update")
    async def firmware_update(request: Request):
        f = await request.form()
        name, macs = str(f.get("file", "")), [str(m) for m in f.getlist("mac")]
        info = next((i for i in firmware.list_files(core.opt.tftp_dir) if i.name == name), None)
        known = {g.mac: (g, p) for g, _st, p in fw_targets()}
        try:
            if not info or not info.ok:
                raise firmware.FirmwareError("choose a valid firmware file")
            if str(f.get("confirm", "")) != name:
                raise firmware.FirmwareError("type the file name to confirm")
            targets = [firmware.Target(mac=m, name=known[m][0].name, prefix=known[m][1],
                                       from_version=known[m][0].version) for m in macs if m in known]
            for t in targets:                # e.g. a step back to an older version
                c = core.read_cfg(t.mac)
                if c and c.restore_refusal(info.version):
                    raise firmware.FirmwareError(f"{t.name or t.mac}: {c.restore_refusal(info.version)}")
            core.updater.start(name, info.version, targets)
            msg = f"Updating {len(targets)} gateway(s) to {info.version}"
        except firmware.FirmwareError as ex:
            msg = f"Not started: {ex}"
        return RedirectResponse(f"{B}/firmware?{urlencode({'msg': msg})}#run", status_code=303)

    @web.post("/firmware/stop")
    async def firmware_stop(request: Request):
        core.updater.request_stop()
        return RedirectResponse(f"{B}/firmware#run", status_code=303)

    @web.get("/api/firmware/run")
    async def firmware_run():
        run = core.updater.run
        return run.as_dict() if run else {}

    # -- settings -----------------------------------------------------------
    @web.get("/settings", response_class=HTMLResponse)
    async def settings_page(request: Request, msg: str = ""):
        return page(request, "settings.html", s=core.settings.value, msg=msg)

    @web.post("/settings")
    async def settings_save(request: Request):
        f = await request.form()
        cur = core.settings.value
        try:
            forward = str(f.get("syslog_forward", "")).strip()
            logs.forward_conf(forward)                       # validate before saving
            changes = dict(
                advertised_ip=str(f.get("advertised_ip", "")).strip(),
                log_retention_days=max(1, int(f.get("log_retention_days") or 30)),
                syslog_forward=forward,
                mqtt_broker=str(f.get("mqtt_broker", "")).strip(),
                mqtt_port=int(f.get("mqtt_port") or 1883),
                mqtt_user=str(f.get("mqtt_user", "")).strip(),
                topic_root=str(f.get("topic_root", "modbus")).strip().strip("/") or "modbus",
                default_response_ms=min(5000.0, max(0.0, float(str(f.get("default_response_ms") or cur.default_response_ms).replace(",", ".")))),
            )
        except ValueError as ex:
            return RedirectResponse(f"{B}/settings?msg=Not saved: {ex}", status_code=303)
        if f.get("mqtt_password"):                           # empty field keeps the stored one
            changes["mqtt_password"] = str(f.get("mqtt_password"))
        if f.get("openhab_token"):
            changes["openhab_token"] = str(f.get("openhab_token"))
        mqtt_changed = any(changes.get(k, getattr(cur, k)) != getattr(cur, k)
                           for k in ("mqtt_broker", "mqtt_port", "mqtt_user", "mqtt_password"))
        fwd_changed = forward != cur.syslog_forward
        core.settings.save(**changes)
        msg = "Saved."
        if fwd_changed:
            msg += " " + await asyncio.to_thread(logs.apply_forward, core.opt.data, forward)
        if mqtt_changed:
            core.start_mqtt()
        return RedirectResponse(f"{B}/settings?msg={msg}", status_code=303)

    if B:
        web.add_middleware(StripBasePath, base=B)          # outermost: before the session check
    return web
