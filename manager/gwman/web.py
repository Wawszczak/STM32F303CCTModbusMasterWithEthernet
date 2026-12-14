"""Web panel (FastAPI, server-rendered pages)."""
from __future__ import annotations

import asyncio
import contextlib
import json
import logging
from pathlib import Path

from fastapi import Depends, FastAPI, Form, HTTPException, Request
from fastapi.responses import HTMLResponse, JSONResponse, RedirectResponse, StreamingResponse
from fastapi.staticfiles import StaticFiles
from fastapi.templating import Jinja2Templates

from . import cfgfile, logs
from .auth import COOKIE, Auth, AuthError, Session
from .mqttc import Mqtt
from .registry import Registry
from .settings import Options, SettingsStore

log = logging.getLogger("gwman.web")
HERE = Path(__file__).parent
PUBLIC = ("/auth/", "/static/", "/health")


class App:
    """Everything the pages need."""

    def __init__(self, opt: Options):
        self.opt = opt
        self.settings = SettingsStore(opt.data)
        self.registry = Registry(opt.data, opt.tftp_dir)
        self.logs = logs.LogStore(opt.log_dir)
        self.auth = Auth(opt)
        self.mqtt = Mqtt(self.registry.on_mqtt_status)
        self.logs.listeners.add(self._on_log)

    def _on_log(self, e: logs.Entry) -> None:
        rq = logs.tftp_request(e)
        if rq:
            self.registry.on_tftp(*rq)
        else:
            self.registry.on_log(e)

    # -- config files ---------------------------------------------------
    def cfg_path(self, mac: str) -> Path:
        return self.opt.tftp_dir / cfgfile.cfg_name(mac)

    def read_cfg(self, mac: str) -> cfgfile.GatewayConfig | None:
        p = self.cfg_path(mac)
        return cfgfile.parse(p.read_text(encoding="utf-8")) if p.exists() else None

    def write_cfg(self, mac: str, cfg: cfgfile.GatewayConfig) -> None:
        p = self.cfg_path(mac)
        if p.exists():                      # one step back, for mistakes
            p.with_suffix(".cfg.bak").write_text(p.read_text(encoding="utf-8"), encoding="utf-8")
        tmp = p.with_suffix(".tmp")
        tmp.write_text(cfg.render(), encoding="utf-8")
        tmp.replace(p)
        self.refresh_prefixes()

    def prefix(self, mac: str) -> str:
        cfg = self.read_cfg(mac)
        if cfg and cfg.mqtt_topic_prefix:
            return cfg.mqtt_topic_prefix
        return "stm32/" + mac.replace("-", "")          # the firmware's fallback

    def refresh_prefixes(self) -> None:
        self.mqtt.set_prefixes({self.prefix(g.mac): g.mac for g, st in self.registry.all() if st != "bare"})

    def start_mqtt(self) -> None:
        s = self.settings.value
        self.mqtt.start(asyncio.get_running_loop(), s.mqtt_broker, s.mqtt_port, s.mqtt_user, s.mqtt_password)
        self.refresh_prefixes()


def create_app(opt: Options) -> FastAPI:
    core = App(opt)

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
        sid, s = core.auth.session(request.cookies.get(COOKIE))
        request.state.sid, request.state.session = sid, s
        path = request.url.path
        if not s.logged_in and not path.startswith(PUBLIC):
            if path.startswith("/api/"):
                resp = JSONResponse({"error": "login needed"}, status_code=401)
            else:
                s.next_url = path
                resp = RedirectResponse("/auth/login", status_code=303)
        else:
            resp = await call_next(request)
        resp.set_cookie(COOKIE, sid, httponly=True, samesite="lax",
                        secure=request.url.scheme == "https", max_age=12 * 3600)
        return resp

    def page(request: Request, name: str, **ctx):
        s: Session = request.state.session
        ctx.update(request=request, user=s.user, csrf=s.csrf, opt=core.opt,
                   mqtt_ok=core.mqtt.connected, mqtt_error=core.mqtt.error)
        return tpl.TemplateResponse(request, name, ctx)

    @web.get("/auth/login")
    async def login(request: Request):
        try:
            url = await core.auth.login_url(request.state.session, str(request.base_url))
        except AuthError as ex:
            return page(request, "error.html", message=str(ex))
        return RedirectResponse(url, status_code=303)

    @web.get("/auth/callback")
    async def callback(request: Request, code: str = "", state: str = "", error: str = ""):
        s = request.state.session
        if error:
            return page(request, "error.html", message=f"Login refused: {error}")
        try:
            await core.auth.callback(s, code, state)
        except AuthError as ex:
            return page(request, "error.html", message=str(ex))
        return RedirectResponse(s.next_url or "/", status_code=303)

    @web.post("/auth/logout")
    async def logout(request: Request):
        core.auth.logout(request.state.sid)
        return RedirectResponse("/", status_code=303)

    @web.get("/health")
    async def health():
        return {"ok": True}

    # -- gateways ---------------------------------------------------------
    @web.get("/", response_class=HTMLResponse)
    async def index(request: Request):
        return page(request, "index.html", rows=core.registry.all())

    def gateway_or_404(mac: str):
        g = core.registry.get(mac)
        if not g:
            raise HTTPException(404, "unknown gateway")
        return g

    @web.get("/gw/{mac}", response_class=HTMLResponse)
    async def gateway(request: Request, mac: str):
        g = gateway_or_404(mac)
        cfg_text = core.cfg_path(g.mac).read_text(encoding="utf-8") if core.registry.has_cfg(g.mac) else ""
        recent = [e.as_dict() for e in list(core.logs.recent.get(g.host, []))[-200:]]
        return page(request, "gateway.html", g=g, state=g.state(bool(cfg_text)), cfg_text=cfg_text,
                    prefix=core.prefix(g.mac), recent=recent)

    @web.post("/gw/{mac}/name")
    async def rename(mac: str, name: str = Form("")):
        core.registry.rename(mac, name)
        return RedirectResponse(f"/gw/{cfgfile.norm_mac(mac)}", status_code=303)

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
        return RedirectResponse(f"/gw/{g.mac}?saved=1", status_code=303)

    @web.post("/gw/{mac}/cfg", response_class=HTMLResponse)
    async def cfg_save(request: Request, mac: str, text: str = Form(...)):
        g = gateway_or_404(mac)
        cfg = cfgfile.parse(text)
        errors = cfg.errors()
        if errors:
            return page(request, "error.html", message="Config not saved: " + "; ".join(errors))
        core.write_cfg(g.mac, cfg)
        return RedirectResponse(f"/gw/{g.mac}?saved=1", status_code=303)

    @web.post("/gw/{mac}/reboot")
    async def reboot(mac: str):
        g = gateway_or_404(mac)
        try:
            await core.mqtt.command(core.prefix(g.mac), "reboot", "reboot", want_reply=False)
        except RuntimeError as ex:
            raise HTTPException(503, str(ex))
        return RedirectResponse(f"/gw/{g.mac}?rebooting=1", status_code=303)

    @web.post("/api/gw/{mac}/read")
    async def read_reg(mac: str, req: str = Form(...)):
        """Read registers through the gateway (cmd/read): never writes to the bus."""
        g = gateway_or_404(mac)
        try:
            return await core.mqtt.command(core.prefix(g.mac), "read", req.strip(), timeout=5)
        except RuntimeError as ex:
            return JSONResponse({"result": "error", "error": str(ex)}, status_code=503)

    @web.post("/gw/{mac}/forget")
    async def forget(mac: str):
        g = gateway_or_404(mac)
        core.registry.forget(g.mac)
        return RedirectResponse("/", status_code=303)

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
            )
        except ValueError as ex:
            return RedirectResponse(f"/settings?msg=Not saved: {ex}", status_code=303)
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
        return RedirectResponse(f"/settings?msg={msg}", status_code=303)

    return web
