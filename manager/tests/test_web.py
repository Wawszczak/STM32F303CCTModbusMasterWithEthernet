import datetime as dt
import json
import re

import pytest
from fastapi.testclient import TestClient

from gwman import logs
from gwman.settings import Options, prepare_data_dir
from gwman.web import create_app

MAC = "02-2B-00-24-00-03"


# ---------------------------------------------------------------- logs glue
def ev(app, msg, host="stm32-022B00240003", ip="10.0.0.5"):
    return json.dumps({"t": dt.datetime.now().astimezone().isoformat(), "ip": ip, "host": host,
                       "app": app, "level": "info", "msg": msg})


def test_feed_parsing():
    e = logs.entry_from_json(ev("dnsmasq-tftp", "file /data/tftp/02-2B-00-24-00-03.cfg not found for 10.0.0.5"))
    assert logs.tftp_request(e) == ("10.0.0.5", "02-2B-00-24-00-03.cfg", False)
    e = logs.entry_from_json(ev("dnsmasq-tftp", "sent /data/tftp/gw.fw to 10.0.0.5"))
    assert logs.tftp_request(e) == ("10.0.0.5", "gw.fw", True)
    e = logs.entry_from_json(ev("modbus-gw", "[6.3] [BOOT] Firmware: x (built y)"))
    assert logs.tftp_request(e) is None and e.host == "stm32-022B00240003"
    assert logs.entry_from_json("not json") is None


def test_forward_conf():
    assert "no forwarding" in logs.forward_conf("")
    c = logs.forward_conf("10.1.2.3:1514")
    assert 'syslog("10.1.2.3" transport("udp") port(1514))' in c and "source(s_gw)" in c
    with pytest.raises(ValueError):
        logs.forward_conf('x"; }; log { evil')


# ---------------------------------------------------------------- panel
@pytest.fixture()
def client(tmp_path):
    opt = Options(data=tmp_path, auth="none", feed_port=0)
    prepare_data_dir(opt)
    app = create_app(opt)
    with TestClient(app) as c:
        c.core = app.state.core
        yield c


def csrf(c, url="/"):
    return re.search(r'name="csrf" value="([^"]+)"', c.get(url).text).group(1)


def test_bare_gateway_to_configured(client):
    core = client.core
    core.logs.add(logs.entry_from_json(ev("dnsmasq-tftp", f"file /data/tftp/{MAC}.cfg not found for 10.0.0.5")))
    r = client.get("/")
    assert MAC in r.text and "new, no config" in r.text and f"/gw/{MAC}/setup" in r.text

    form = client.get(f"/gw/{MAC}/setup").text
    assert 'name="mqtt_topic_prefix" value="modbus/022b00240003"' in form
    token = csrf(client)
    bad = client.post(f"/gw/{MAC}/setup", data={"csrf": token, "mqtt_broker": "broker.lan",
                                                 "modbus_baud": "115200"})
    assert "IPv4" in bad.text and not core.cfg_path(MAC).exists()

    ok = client.post(f"/gw/{MAC}/setup", follow_redirects=False, data={
        "csrf": token, "name": "Test bench", "mqtt_broker": "10.0.0.2", "mqtt_port": "1883",
        "mqtt_topic_prefix": "modbus/022b00240003", "mqtt_qos": "1", "mqtt_retain": "1",
        "syslog_server": "10.0.0.3", "modbus_baud": "115200", "modbus_parity": "N",
        "modbus_stop_bits": "1", "modbus_poll_delay_ms": "10", "modbus_timeout_ms": "50"})
    assert ok.status_code == 303
    text = core.cfg_path(MAC).read_text()
    assert "mqtt_broker=10.0.0.2" in text and "modbus_poll_delay_ms=10" in text
    assert core.registry.get(MAC).name == "Test bench"
    assert "configured" in client.get("/").text


def test_csrf_required(client):
    r = client.post("/settings", data={"advertised_ip": "10.0.0.9"})
    assert r.status_code == 403


def test_runtime_from_log_and_live_buffer(client):
    core = client.core
    core.logs.add(logs.entry_from_json(ev("dnsmasq-tftp", f"file /data/tftp/{MAC}.cfg not found for 10.0.0.5")))
    for m in ("[0.006] [BOOT] RST: IWDG", "[6.311] [BOOT] Firmware: ota-test-3 (built Dec 12 2026)"):
        core.logs.add(logs.entry_from_json(ev("modbus-gw", m)))
    page = client.get(f"/gw/{MAC}").text
    assert "ota-test-3" in page and "IWDG" in page and "[BOOT] RST: IWDG" in page


def test_settings_save_forward(client, tmp_path):
    token = csrf(client, "/settings")
    r = client.post("/settings", data={"csrf": token, "syslog_forward": "10.0.0.50",
                                       "log_retention_days": "14", "topic_root": "modbus"})
    assert r.status_code == 200 and "Saved" in r.text
    assert "10.0.0.50" in (tmp_path / "syslog-ng" / "forward.conf").read_text()
    assert client.core.settings.value.log_retention_days == 14


# ---------------------------------------------------------------- bus load and plans
def configured(client, mac, text, name):
    core = client.core
    core.logs.add(logs.entry_from_json(ev("dnsmasq-tftp", f"file /data/tftp/{mac}.cfg not found for 10.0.0.5")))
    core.cfg_path(mac).write_bytes(text.encode())
    core.registry.rename(mac, name)


CFG_A = ("mqtt_broker=192.0.2.10\nmqtt_topic_prefix=modbus/T1\nmodbus_poll_delay_ms=10\n"
         + "".join(f"slave={i},3,16,4,,100ms\n" for i in range(1, 6)))
CFG_B = "mqtt_broker=192.0.2.10\nmqtt_topic_prefix=modbus/T2\nmodbus_poll_delay_ms=10\nslave=20,3,16,4,,1s\n"
MAC_B = "02-00-00-00-00-02"


def test_gateway_page_load_and_check(client):
    configured(client, MAC, CFG_A + "slave=6,3,16,61\nmodbus_timout_ms=5\n", "T1")
    client.core.logs.add(logs.entry_from_json(ev("modbus-gw", "[70.1] [MB] Stats 60 s: 48 polls/s (ok 2880, "
                                                 "timeout 3, uart err 0, bad 0), slots missed 7, writes ok 0 failed 0, silent lines 0")))
    page = client.get(f"/gw/{MAC}").text
    assert "Bus load" in page and "89 %" in page and "115200 8N1" in page
    assert "48 polls/s" in page and "slots missed 7" in page
    assert "count 1-60" in page and "unknown key, ignored by the gateway: modbus_timout_ms" in page
    assert "89 %" in client.get("/").text
    # newer firmware: the JSON report wins over the log line
    client.core.registry.on_stats(MAC, {"interval": 60, "uptime": 90061, "polls": 1800, "ok": 1800, "heap_free": 1120, "heap_min": 912, "stack_free": 608})
    page = client.get(f"/gw/{MAC}").text
    assert "30 polls/s" in page and "1 d 01:01" in page and "lowest 912 B" in page and "stack 608 B" in page
    assert "noisy" not in page and " noisy</span>" not in client.get("/").text     # not reported
    client.core.registry.on_stats(MAC, {"interval": 60, "polls": 1800, "ok": 1800, "noisy": 90})
    assert "noisy 90 (5 %)" in client.get(f"/gw/{MAC}").text
    home = client.get("/").text
    assert "90 noisy" in home and "noise in 90 transactions (5 %), check the wiring" in home
    # a slower device: reply time set on the gateway page counts in the model
    client.post(f"/gw/{MAC}/response", data={"csrf": csrf(client), "slave": "1", "ms": "26"})
    assert client.core.settings.value.response_ms == {"modbus/T1:1": 26.0}
    assert "109 %" in client.get(f"/gw/{MAC}").text


def test_plan_flow(client):
    configured(client, MAC, CFG_A, "T1")
    configured(client, MAC_B, CFG_B, "T2")
    token = csrf(client, "/plans")
    r = client.post("/plans", data={"csrf": token, "name": "Two buses"}, follow_redirects=False)
    url = r.headers["location"]
    assert url == "/plans/two-buses"
    page = client.get(url).text
    assert "T1" in page and "T2" in page and "89 %" in page
    client.post(url + "/move", data={"csrf": token, "slave": "5", "src": "t1", "dst": "t2"})
    page = client.get(url).text
    assert "slave 5 (1 lines): T1 -&gt; T2" in page and "71 %" in page
    cfg = client.get(url + "/bus/t2.cfg")
    assert "slave=5,3,16,4,,100ms" in cfg.text and MAC_B in cfg.headers["content-disposition"]
    # the gateways' own files are untouched
    assert "slave=5," in client.core.cfg_path(MAC).read_text()
    # a 9600 bus cannot take a 115200 device
    client.post(url + "/bus", data={"csrf": token, "name": "Attic", "modbus_baud__mode": "set", "modbus_baud": "9600",
                                       "mqtt_topic_prefix__mode": "set"})
    r = client.post(url + "/move", data={"csrf": token, "slave": "4", "src": "t1", "dst": "attic"})
    assert "9600" in r.text and "err=" in str(r.url)
    assert client.get(url + "/bus/attic.cfg").text.count("mqtt_topic_prefix=modbus/Attic") == 1
    client.post(url + "/bus/attic/delete", data={"csrf": token})
    assert 'id="bus-attic"' not in client.get(url).text
    client.post(url + "/delete", data={"csrf": token})
    assert client.get(url).status_code == 404


def test_line_ends_kept(client):
    configured(client, MAC, CFG_A.replace("\n", "\r\n"), "T1")
    page = client.get(f"/gw/{MAC}").text
    crlf_size = len(CFG_A.replace("\n", "\r\n").encode())
    assert f"{crlf_size}/8192 B" in page and "/384 slots" in page
    # the edit box comes back with CRLF from any browser: the file keeps its own ends
    configured(client, MAC_B, CFG_B, "T2")
    client.post(f"/gw/{MAC_B}/cfg", data={"csrf": csrf(client), "text": CFG_B.replace("\n", "\r\n")})
    assert b"\r" not in client.core.cfg_path(MAC_B).read_bytes()
    client.post(f"/gw/{MAC}/cfg", data={"csrf": csrf(client), "text": CFG_A})
    raw = client.core.cfg_path(MAC).read_bytes()
    assert raw.count(b"\r\n") == raw.count(b"\n") > 0


# ---------------------------------------------------------------- dashboard, registers, lines
def fake_mqtt(client):
    sent = []

    async def command(prefix, name, payload, timeout=5.0, want_reply=True):
        sent.append((prefix, name, payload))
        vals = [1, 0, 65535, 7][:int(payload.split(",")[3])] if name == "read" else None
        return {"req": payload, "result": "ok", "values": vals, "ms": 7} if vals else {"req": payload, "result": "ok"}
    client.core.mqtt.command = command
    return sent


def test_dashboard(client):
    configured(client, MAC, CFG_A, "T1")
    configured(client, MAC_B, CFG_B.replace("modbus/T2", "modbus/T1"), "T2")
    page = client.get("/").text
    assert "Gateways online" in page and "Buses without errors" in page and "no Stats yet" in page
    assert "line modbus/T1 is in 2 config files" in page and "T1: model bus load 89 %" in page
    # with a Stats line, errors lead: 30 failed of 3000, one line silent
    client.core.logs.add(logs.entry_from_json(ev("modbus-gw", "[9.100] [MB] Slave 3 fc3 reg 16 silent (3 polls without a reply): now read every 10 s until it answers")))
    client.core.logs.add(logs.entry_from_json(ev("modbus-gw", "[70.1] [MB] Stats 60 s: 50 polls/s (ok 2970, "
                                                 "timeout 30, uart err 0, bad 0), slots missed 0, writes ok 0 failed 0, silent lines 1")))
    page = client.get("/").text
    assert "▲ 1 % errors" in page and "30 failed" in page and "1 silent" in page
    assert "silent 3 fc3 reg 16" in page and "model 89 %" in page
    client.core.logs.add(logs.entry_from_json(ev("modbus-gw", "[80.100] [MB] Slave 3 answering again after 4 failures")))
    assert client.core.registry.get(MAC).silent == []


def test_read_form(client):
    configured(client, MAC, CFG_A, "T1")
    sent = fake_mqtt(client)
    page = client.get(f"/gw/{MAC}").text
    assert 'id="readform"' in page and "3 · Read holding registers" in page and "F&amp;F MR-RO-4" in page
    r = client.post(f"/api/gw/{MAC}/read", data={"csrf": csrf(client), "slave": "5", "fc": "3", "addr": "16", "count": "4"})
    assert r.json()["values"] == [1, 0, 65535, 7] and sent == [("modbus/T1", "read", "5,3,16,4")]
    r = client.post(f"/api/gw/{MAC}/read", data={"csrf": csrf(client), "slave": "5", "fc": "3", "addr": "16", "count": "17"})
    assert r.status_code == 400 and "count must be 1-16" in r.json()["error"] and len(sent) == 1
    r = client.post(f"/api/gw/{MAC}/read", data={"csrf": csrf(client), "req": "5,1,0,64"})
    assert sent[-1][2] == "5,1,0,64"
    assert all(n == "read" for _, n, _ in sent)


def test_write_needs_confirmation(client):
    configured(client, MAC, CFG_A, "T1")
    sent = fake_mqtt(client)
    d = {"csrf": csrf(client), "slave": "5", "fc": "6", "addr": "100", "value": "3"}
    r = client.post(f"/api/gw/{MAC}/write", data=d)
    assert r.status_code == 400 and r.json()["result"] == "not confirmed" and sent == []
    r = client.post(f"/api/gw/{MAC}/write", data=d | {"confirm": "5,6,100,4"})       # other value
    assert r.status_code == 400 and sent == []
    r = client.post(f"/api/gw/{MAC}/write", data=d | {"fc": "5", "value": "2", "confirm": "5,5,100,2"})
    assert r.status_code == 400 and sent == []
    r = client.post(f"/api/gw/{MAC}/write", data=d | {"confirm": "5,6,100,3"})
    assert r.json()["result"] == "ok" and sent == [("modbus/T1", "write", "5,6,100,3")]


def test_device_type(client):
    configured(client, MAC, CFG_A, "T1")
    client.post(f"/gw/{MAC}/type", data={"csrf": csrf(client), "slave": "1", "type": "mr-di-4"})
    assert client.core.settings.value.device_types == {"modbus/T1:1": "mr-di-4"}
    assert client.core.device_types("modbus/T1") == {1: "mr-di-4"}
    assert client.core.responses("modbus/T1") == {1: 6.0}
    client.post(f"/gw/{MAC}/type", data={"csrf": csrf(client), "slave": "1", "type": "nonsense"})
    assert client.core.settings.value.device_types == {}


def test_assign_line(client):
    configured(client, MAC, CFG_A, "T1")
    new = "02-00-00-00-00-09"
    client.core.logs.add(logs.entry_from_json(ev("dnsmasq-tftp", f"file /data/tftp/{new}.cfg not found for 10.0.0.9")))
    page = client.get(f"/gw/{new}").text
    assert "Take the line of" in page and "modbus/T1 · T1" in page
    r = client.post(f"/gw/{new}/line", data={"csrf": csrf(client), "src": MAC, "mode": "move"})
    assert "moved" in str(r.url)
    assert not client.core.cfg_path(MAC).exists() and client.core.cfg_path(new).read_bytes() == CFG_A.encode()
    assert (client.core.opt.tftp_dir / f"{MAC}.cfg.moved").exists()
    # copying onto a gateway that has a config needs the overwrite box
    configured(client, MAC_B, CFG_B, "T2")
    r = client.post(f"/gw/{MAC_B}/line", data={"csrf": csrf(client), "src": new, "mode": "copy"})
    assert "confirm+replacing" in str(r.url) and client.core.cfg_path(MAC_B).read_bytes() == CFG_B.encode()
    client.post(f"/gw/{MAC_B}/line", data={"csrf": csrf(client), "src": new, "mode": "copy", "overwrite": "1"})
    assert client.core.cfg_path(MAC_B).read_bytes() == CFG_A.encode()
    assert (client.core.opt.tftp_dir / f"{MAC_B}.cfg.bak").read_bytes() == CFG_B.encode()
    assert "uses the same line" in client.get(f"/gw/{MAC_B}").text


def test_plan_assign_bus(client):
    configured(client, MAC, CFG_A, "T1")
    configured(client, MAC_B, CFG_B, "T2")
    token = csrf(client, "/plans")
    url = client.post("/plans", data={"csrf": token, "name": "p"}, follow_redirects=False).headers["location"]
    client.post(url + "/move", data={"csrf": token, "slave": "5", "src": "t1", "dst": "t2"})
    assert "Assign T2 to gateway" in client.get(url).text
    r = client.post(url + "/bus/t2/apply", data={"csrf": token, "mac": MAC_B, "overwrite": "1"})
    assert "written" in str(r.url)
    # the gateway takes the bus name
    assert client.core.registry.get(MAC_B).name == client.core.plans.load(url.rsplit("/", 1)[1]).bus("t2").name
    assert "slave=5,3,16,4,,100ms" in client.core.cfg_path(MAC_B).read_text()
    assert client.core.opt.tftp_dir.joinpath(f"{MAC_B}.cfg.bak").read_bytes() == CFG_B.encode()
    client.core.registry.rename(MAC_B, "")
    client.post(url + "/bus/t2/apply", data={"csrf": token, "mac": MAC_B, "overwrite": "1"})
    assert client.core.registry.get(MAC_B).name


def test_plan_edit_devices(client):
    configured(client, MAC, CFG_A, "T1")
    token = csrf(client, "/plans")
    url = client.post("/plans", data={"csrf": token, "name": "e"}, follow_redirects=False).headers["location"]
    bus = url + "/bus/t1"
    r = client.post(bus + "/device", data={"csrf": token, "slave": "40", "type": "mr-ro-4", "name": "new  relays"})
    assert "added" in str(r.url)
    assert client.core.plans.load("e").names("t1") == {40: "new relays"} and "<b>new relays</b>" in client.get(url).text
    cfg = client.get(bus + ".cfg").text
    assert "# new relays\nslave=40,3,16,1,,2s" in cfg and "slave=40,3,64,1,,2s" in cfg
    r = client.post(bus + "/device", data={"csrf": token, "slave": "40", "type": ""})
    assert "already+used" in str(r.url)
    r = client.post(bus + "/device", data={"csrf": token, "slave": "41", "fc": "1", "addr": "0", "count": "33"})
    assert "count+1-32" in str(r.url) and "slave=41" not in client.get(bus + ".cfg").text
    client.post(bus + "/device", data={"csrf": token, "slave": "41", "fc": "4", "addr": "10", "count": "2",
                                       "dtype": "int32", "interval": "5s"})
    assert "slave=41,4,10,2,,5s,int32" in client.get(bus + ".cfg").text
    client.post(bus + "/remove", data={"csrf": token, "slave": "1"})
    assert "slave=1," not in client.get(bus + ".cfg").text and "removed from T1" in client.get(url).text
    text = client.get(bus + ".cfg").text.replace("slave=41,4,10,2,,5s,int32", "slave=41,4,10,2,,1s,int32")
    client.post(bus + "/cfg", data={"csrf": token, "text": text.replace("\n", "\r\n")})
    assert "slave=41,4,10,2,,1s,int32" in client.get(bus + ".cfg").text
    r = client.post(bus + "/cfg", data={"csrf": token, "text": text + "slave=0,3,0,1\n"})
    assert "not+saved" in str(r.url)
    # the gateway's own file is untouched by all of it
    assert client.core.cfg_path(MAC).read_bytes() == CFG_A.encode()


# ---------------------------------------------------------------- behind a reverse proxy
@pytest.fixture()
def proxied(tmp_path):
    opt = Options(data=tmp_path, auth="none", feed_port=0, base_path="/gwman")
    prepare_data_dir(opt)
    app = create_app(opt)
    with TestClient(app) as c:
        c.core = app.state.core
        yield c


def test_base_path_links_and_redirects(proxied):
    page = proxied.get("/gwman/").text
    assert 'href="/gwman/static/app.css' in page and 'href="/gwman/plans"' in page
    assert 'window.BASE = "/gwman"' in page and 'href="/plans"' not in page
    assert proxied.get("/gwman").status_code == 200                 # no trailing slash
    assert proxied.get("/gwman/static/app.js").status_code == 200
    assert proxied.get("/plans").status_code == 200                 # a proxy that strips the prefix
    token = csrf(proxied, "/gwman/plans")
    r = proxied.post("/gwman/plans", data={"csrf": token, "name": "P"}, follow_redirects=False)
    assert r.status_code == 303 and r.headers["location"].startswith("/gwman/plans/")
    assert "Path=/gwman;" in r.headers["set-cookie"]


def test_base_path_openhab_login(tmp_path):
    from gwman.settings import norm_base_path
    assert norm_base_path("gwman/") == "/gwman" and norm_base_path("/") == ""
    opt = Options(data=tmp_path, auth="openhab", feed_port=0, base_path="/gwman",
                  public_url="https://openhab.example", openhab_url="https://openhab.example")
    prepare_data_dir(opt)
    with TestClient(create_app(opt), base_url="http://192.0.2.194:8080") as c:
        # opened at the container's own address: go to public_url first, where the login ends
        r = c.get("/logs?level=err", follow_redirects=False)
        assert r.status_code == 303 and r.headers["location"] == "https://openhab.example/gwman/logs?level=err"
        assert c.get("/auth/login", follow_redirects=False).headers["location"] == "https://openhab.example/gwman/auth/login"
        assert c.get("/health").status_code == 200 and c.get("/api/firmware/run").status_code == 401
    with TestClient(create_app(opt), base_url="https://openhab.example") as c:
        r = c.get("/gwman/plans", follow_redirects=False)
        assert r.status_code == 303 and r.headers["location"] == "/gwman/auth/login"
        r = c.get("/gwman/auth/login?sso=0", follow_redirects=False)
        loc = r.headers["location"]
        # same origin as openHAB: its login page accepts the redirect without a prompt
        assert loc.startswith("https://openhab.example/auth?")
        assert "redirect_uri=https%3A%2F%2Fopenhab.example%2Fgwman%2Fauth%2Fcallback" in loc
        # openHAB 5.2.3+: client_id must equal redirect_uri
        assert "client_id=https%3A%2F%2Fopenhab.example%2Fgwman%2Fauth%2Fcallback&" in loc


def test_old_root_cookie_does_not_hide_session(tmp_path):
    """A gwman_sid with Path=/ from before GWMAN_BASE_PATH comes after the current one."""
    from gwman.web import cookie_values
    assert cookie_values('a=1; gwman_sid=X; gwman_sid="Y"', "gwman_sid") == ["X", "Y"]
    opt = Options(data=tmp_path, auth="openhab", feed_port=0, base_path="/gwman",
                  public_url="https://openhab.example", openhab_url="https://openhab.example")
    prepare_data_dir(opt)
    app = create_app(opt)
    from gwman.auth import AuthError

    async def no_openhab(*_a, **_k):
        raise AuthError("no openHAB here")
    app.state.core.auth._post = no_openhab
    with TestClient(app, base_url="https://openhab.example") as c:
        r = c.get("/gwman/auth/login?sso=0", follow_redirects=False)
        sid = re.search(r"gwman_sid=([^;]+)", r.headers["set-cookie"]).group(1)
        state = re.search(r"state=([^&]+)", r.headers["location"]).group(1)
        c.cookies.clear()
        r = c.get(f"/gwman/auth/callback?code=x&state={state}", follow_redirects=False,
                  headers={"cookie": f"gwman_sid={sid}; gwman_sid=stale-from-root"})
        # the state matched (the code exchange then fails: no openHAB here), and the stale cookie is dropped
        assert "login state does not match" not in r.text and "no openHAB here" in r.text
        assert any("Path=/;" in h and "gwman_sid=" in h for h in r.headers.get_list("set-cookie"))


# ---------------------------------------------------------------- login from the openHAB UI session
@pytest.fixture()
def oh(tmp_path):
    opt = Options(data=tmp_path, auth="openhab", feed_port=0, base_path="/gwman",
                  public_url="https://openhab.example/gwman", openhab_url="https://openhab.example")
    prepare_data_dir(opt)
    app = create_app(opt)
    calls = []
    roles = {"value": ["administrator", "user"]}

    async def fake_post(url, form, oh_cookie=""):
        calls.append((url, dict(form), oh_cookie))
        return {"access_token": "AT", "refresh_token": form.get("refresh_token", "RT"), "expires_in": 3600,
                "user": {"name": "anna", "roles": roles["value"]}}
    app.state.core.auth._post = fake_post
    with TestClient(app, base_url="https://openhab.example") as c:
        c.core, c.calls, c.roles = app.state.core, calls, roles
        yield c


def test_sso_page_then_login_from_openhab_session(oh):
    r = oh.get("/gwman/plans", follow_redirects=False)
    assert r.headers["location"] == "/gwman/auth/login"
    page = oh.get("/gwman/auth/login").text
    assert "openhab.ui:refreshToken" in page and "/auth/login?sso=0" in page
    # without the header (e.g. a form on another site) nothing happens
    assert oh.post("/gwman/auth/sso", data={"refresh_token": "UIRT"}).status_code == 403
    oh.cookies.set("X-OPENHAB-SESSIONID", "UISESSION", domain="openhab.example", path="/")
    r = oh.post("/gwman/auth/sso", data={"refresh_token": "UIRT"}, headers={"X-Gwman-Sso": "1"})
    assert r.status_code == 200 and r.json()["next"] == "/gwman/plans"
    url, form, cookie = oh.calls[-1]
    assert url == "https://openhab.example/rest/auth/token" and cookie == "UISESSION"
    assert form == {"grant_type": "refresh_token", "refresh_token": "UIRT", "client_id": "https://openhab.example"}
    assert "anna" in oh.get("/gwman/plans").text
    # the later refresh of the openHAB token goes with the same UI session cookie
    s = next(s for s in oh.core.auth.sessions.values() if s.user == "anna")
    s.token_expires = 0
    import asyncio
    assert asyncio.run(oh.core.auth.openhab_token(s)) == "AT"
    assert oh.calls[-1][2] == "UISESSION" and oh.calls[-1][1]["grant_type"] == "refresh_token"


def test_sso_refused_for_non_admin_and_without_session(oh):
    oh.roles["value"] = ["user"]
    r = oh.post("/gwman/auth/sso", data={"refresh_token": "UIRT"}, headers={"X-Gwman-Sso": "1"})
    assert r.status_code == 401 and "not an administrator" in r.json()["error"]
    r = oh.post("/gwman/auth/sso", data={"refresh_token": ""}, headers={"X-Gwman-Sso": "1"})
    assert r.status_code == 401
    assert oh.get("/gwman/plans", follow_redirects=False).status_code == 303   # still logged out


def test_dashboard_warnings_of_the_current_run_only(client):
    import datetime as dt
    configured(client, MAC, CFG_A, "T1")
    host = "stm32-" + MAC.replace("-", "")
    now = dt.datetime.now().astimezone()
    add = lambda t, msg: client.core.logs.add(logs.Entry(t, "10.0.0.5", host, "modbus-gw", "warning", msg))
    add(now - dt.timedelta(hours=14), "[3.1] [LOG] 120 bytes of log lost")       # old: history
    add(now - dt.timedelta(minutes=30), "[5.0] [LOG] 7 bytes of log lost")        # before the boot below
    client.core.registry.on_log(logs.Entry(now - dt.timedelta(minutes=10), "10.0.0.5", host, "modbus-gw",
                                           "info", "[0.006] [BOOT] RST: SFT"))
    add(now - dt.timedelta(minutes=5), "[290.0] [MB] UART err 0x8")
    page = client.get("/").text
    assert "UART err 0x8" in page and "bytes of log lost" not in page


def test_bus_settings_page(client):
    s = client.core.settings.value
    s.mqtt_broker, s.advertised_ip = "192.0.2.10", "192.0.2.20"
    configured(client, MAC, CFG_A, "T1")
    token = csrf(client, "/plans")
    url = client.post("/plans", data={"csrf": token, "name": "P"}, follow_redirects=False).headers["location"]
    assert f'href="{url}/bus/new"' in client.get(url).text
    page = client.get(url + "/bus/new").text
    # the manager's own addresses are filled in, firmware defaults are named
    assert 'name="mqtt_broker" value="192.0.2.10"' in page and 'name="syslog_server" value="192.0.2.20"' in page
    assert "default: 115200" in page and "from DHCP (option 7)" in page and "default: 500" in page
    form = {"csrf": token, "name": "DI-B", "mqtt_broker": "192.0.2.10",
            "mqtt_topic_prefix__mode": "set", "mqtt_topic_prefix": "modbus/DI-B",
            "syslog_server__mode": "dhcp", "syslog_server": "192.0.2.20",
            "modbus_baud__mode": "set", "modbus_baud": "19200", "modbus_parity__mode": "set", "modbus_parity": "E",
            "modbus_timeout_ms__mode": "default", "modbus_timeout_ms": "50",
            "modbus_poll_delay_ms__mode": "set", "modbus_poll_delay_ms": "10"}
    r = client.post(url + "/bus", data=form, follow_redirects=False)
    assert r.status_code == 303
    text = client.get(url + "/bus/di-b.cfg").text
    assert text == ("mqtt_broker=192.0.2.10\nmqtt_topic_prefix=modbus/DI-B\nmodbus_baud=19200\n"
                    "modbus_parity=E\nmodbus_poll_delay_ms=10\n")
    # a bad value shows the form again with what was typed
    r = client.post(url + "/bus", data=dict(form, name="X", modbus_timeout_ms__mode="set", modbus_timeout_ms="5"))
    assert r.status_code == 400 and "modbus_timeout_ms: 10-5000" in r.text and 'value="X"' in r.text
    # editing keeps the devices; the page shows what is set and what is left to the firmware
    page = client.get(url + "/bus/t1/settings").text
    assert 'value="set" class="mode" checked' in page
    r = client.post(url + "/bus/t1/settings", data={
        "csrf": token, "name": "T1", "mqtt_broker": "192.0.2.10", "mqtt_topic_prefix__mode": "set",
        "mqtt_topic_prefix": "modbus/T1", "syslog_server__mode": "set", "syslog_server": "off",
        "modbus_baud__mode": "set", "modbus_baud": "9600"}, follow_redirects=False)
    assert "must+be+set+to+9600" in r.headers["location"]
    text = client.get(url + "/bus/t1.cfg").text
    assert "syslog_server=off" in text and "modbus_baud=9600" in text and "slave=4," in text
    assert "modbus_poll_delay_ms" not in text          # "default" was posted for it (not sent: default)


def test_plan_device_types_and_edit(client):
    configured(client, MAC, CFG_A, "T1")
    configured(client, MAC_B, CFG_B, "T2")
    client.post(f"/gw/{MAC}/type", data={"csrf": csrf(client), "slave": "1", "type": "mr-di-4"})
    token = csrf(client, "/plans")
    url = client.post("/plans", data={"csrf": token, "name": "P"}, follow_redirects=False).headers["location"]
    page = client.get(url).text
    # the bus leads to its gateway (restart after assigning), the device row shows its type
    assert f'href="/gw/{MAC}"' in page and ">Gateway page<" not in page
    # the bus page only shows: type as text, edit/move/remove as icons, move in a popup
    assert "F&amp;F MR-DI-4" in page and 'name="type" onchange' not in page and 'name="ms"' not in page
    assert f'href="{url}/bus/t1/device/2"' in page and 'popovertarget="mv-t1-2"' in page
    r = client.post(url + "/bus/t1/device/2", data={
        "csrf": token, "rows": "1", "addr": "2", "devtype": "mr-ro-4", "reply_ms": "12.5",
        "fc_0": "3", "start_0": "16", "count_0": "4", "interval_0": "100ms"}, follow_redirects=False)
    assert r.status_code == 303
    plan = client.core.plans.load("p")
    assert plan.types("t1") == {1: "mr-di-4", 2: "mr-ro-4"} and plan.response_ms["t1:2"] == 12.5
    assert 'name="reply_ms" type="number" step="0.5" min="0" max="5000" value="12.5"' in client.get(url + "/bus/t1/device/2").text
    # moving a device takes its type along
    client.post(url + "/move", data={"csrf": token, "slave": "2", "src": "t1", "dst": "t2"})
    assert client.core.plans.load("p").types("t2") == {2: "mr-ro-4"}

    page = client.get(url + "/bus/t1/device/3").text
    assert 'name="start_0" type="number" min="0" max="65535" value="16"' in page and 'name="rows" value="2"' in page
    base = {"csrf": token, "rows": "3", "addr": "3", "devtype": "mr-di-4", "name": "hall switches"}
    one = {"fc_0": "3", "start_0": "16", "count_0": "4", "deadband_0": "", "interval_0": "100ms", "type_0": "",
           "comment_0": "inputs"}
    # one more line, a float32 one with a decimal deadband
    form = dict(base, **one, fc_1="4", start_1="0", count_1="60", deadband_1="0.5", interval_1="1s",
                type_1="float32", comment_1="", fc_2="3", start_2="", count_2="")
    r = client.post(url + "/bus/t1/device/3", data=form, follow_redirects=False)
    assert r.status_code == 303
    text = client.get(url + "/bus/t1.cfg").text
    assert "# inputs\nslave=3,3,16,4,,100ms\nslave=3,4,0,60,0.5,1s,float32\nslave=4," in text
    # a bad line shows the page again; nothing changes
    r = client.post(url + "/bus/t1/device/3", data=dict(form, count_1="61"))
    assert r.status_code == 400 and "count 1-60" in r.text and 'value="61"' in r.text
    # new address (taken, then free), a line removed
    r = client.post(url + "/bus/t1/device/3", data=dict(form, addr="4"))
    assert "address 4 is already used" in r.text
    r = client.post(url + "/bus/t1/device/3", data=dict(form, addr="30", del_1="1"), follow_redirects=False)
    text = client.get(url + "/bus/t1.cfg").text
    assert "slave=3," not in text and "slave=30,3,16,4,,100ms\nslave=4," in text and "float32" not in text
    assert client.core.plans.load("p").types("t1") == {1: "mr-di-4", 30: "mr-di-4"}
    assert client.core.plans.load("p").names("t1") == {30: "hall switches"}
    # assigning the bus hands its device types to the gateway
    client.post(url + "/bus/t1/apply", data={"csrf": token, "mac": MAC, "overwrite": "1"})
    assert client.core.device_types("modbus/T1") == {1: "mr-di-4", 30: "mr-di-4"}
    assert client.core.device_names("modbus/T1") == {30: "hall switches"}
    assert 'name="name" value="hall switches"' in client.get(f"/gw/{MAC}").text
    # named on the gateway page too
    client.post(f"/gw/{MAC}/type", data={"csrf": token, "slave": "1", "type": "mr-di-4", "name": "stairs"})
    assert client.core.device_names("modbus/T1") == {1: "stairs", 30: "hall switches"}


def test_mqtt_topics_follow_a_changed_mac(client):
    """New firmware, new MAC, the old config file left behind: two files, one prefix."""
    from types import SimpleNamespace
    core = client.core
    configured(client, MAC, CFG_A, "T1")
    reg, m = core.registry, core.mqtt
    reg.get(MAC).last_seen = "2026-12-20T10:00:00+01:00"
    core.refresh_prefixes()
    msg = lambda t, p: m._on_message(None, None, SimpleNamespace(topic="modbus/T1/" + t, payload=p.encode()))
    msg("status", "online")
    assert reg.get(MAC).mqtt_status == "online"

    configured(client, MAC_B, CFG_A, "T1 new")
    reg.get(MAC_B).last_seen = "2026-12-24T21:00:00+01:00"
    sent = []
    m.client, m.connected = SimpleNamespace(subscribe=lambda t, qos: sent.append(t), unsubscribe=lambda t: None), True
    m.subscribed = {f"modbus/T1/{t}" for t in ("status", "info", "stats", "reply/+")}
    core.refresh_prefixes()
    assert sorted(sent) == ["modbus/T1/info", "modbus/T1/stats", "modbus/T1/status"]   # retained ones again
    msg("status", "online")
    assert (reg.get(MAC).mqtt_status, reg.get(MAC_B).mqtt_status) == ("", "online")

    # the guess was wrong: the sender names itself in <prefix>/info
    msg("info", '{"mac": "%s", "fw": "v9"}' % MAC)
    msg("status", "online")
    assert (reg.get(MAC).mqtt_status, reg.get(MAC_B).mqtt_status) == ("online", "")
    assert reg.get(MAC).version == "v9" and reg.get(MAC_B).version != "v9"
    m.client, m.connected = None, False


def test_plan_brings_in_a_later_gateway_and_follows_a_new_mac(client):
    core = client.core
    configured(client, MAC, CFG_A, "T1")
    token = csrf(client, "/plans")
    url = client.post("/plans", data={"csrf": token, "name": "p"}, follow_redirects=False).headers["location"]
    assert "not in this plan" not in client.get(url).text
    configured(client, MAC_B, CFG_B, "T2")                          # came after the plan
    assert "Add T2" in client.get(url).text
    core.settings.save(device_names={"modbus/T2:20": "boiler"})
    client.post(url + "/bring", data={"csrf": token, "mac": MAC_B})
    page = client.get(url).text
    assert 'id="bus-t2"' in page and "boiler" in page and "not in this plan" not in page
    assert "already" in str(client.post(url + "/bring", data={"csrf": token, "mac": MAC_B}).url)
    # T2 gets a new MAC, its file is renamed: the bus of the plan follows, no second T2
    mac_c = "02-00-00-00-00-03"
    configured(client, mac_c, CFG_B, "T2")
    core.cfg_path(MAC_B).unlink()
    page = client.get(url).text
    assert f"/gw/{mac_c}" in page and f'/gw/{MAC_B}"' not in page and "not in this plan" not in page


def test_remove_gateway_takes_its_config_off_tftp(client):
    core = client.core
    configured(client, MAC, CFG_A, "old T1")
    configured(client, MAC_B, CFG_A, "T1")                          # the same board with its new MAC
    token = csrf(client, f"/gw/{MAC}")
    page = client.get(f"/gw/{MAC}").text
    assert f"confirm('Remove this gateway and take {MAC}.cfg off TFTP?" in page.replace("&#39;", "'")
    # online: refused, nothing changes
    core.registry.on_mqtt_status(MAC_B, "online")
    r = client.post(f"/gw/{MAC_B}/forget", data={"csrf": token})
    assert "is online and needs its config" in r.text and core.cfg_path(MAC_B).exists()
    # the old entry goes with its file
    r = client.post(f"/gw/{MAC}/forget", data={"csrf": token})
    assert f"kept as {MAC}.cfg.removed" in r.text
    assert core.registry.get(MAC) is None and not core.cfg_path(MAC).exists()
    assert core.opt.tftp_dir.joinpath(f"{MAC}.cfg.removed").read_bytes() == CFG_A.encode()
    assert core.mqtt.prefixes == {"modbus/T1": MAC_B}
    from gwman.registry import Registry
    assert Registry(core.opt.data, core.opt.tftp_dir).get(MAC) is None      # not back after a restart


# ---------------------------------------------------------------- a changed topic prefix
def mqtt_msg(core, topic, payload, retain=False):
    from types import SimpleNamespace
    core.mqtt._on_message(None, None, SimpleNamespace(topic=topic, payload=payload.encode(), retain=retain))


def sent_commands(core, monkeypatch):
    sent = []

    async def command(prefix, name, payload, **kw):
        sent.append((prefix, name))
        return {"result": "ok"}
    monkeypatch.setattr(core.mqtt, "command", command)
    return sent


def info(mac, fw="v1"):
    return json.dumps({"mac": mac, "fw": fw, "ip": "10.0.0.5", "cfg": f"{mac}.cfg"})


def test_commands_use_the_prefix_the_gateway_runs_with(client, monkeypatch):
    core = client.core
    configured(client, MAC, CFG_A, "T1")
    core.refresh_prefixes()
    mqtt_msg(core, "modbus/T1/status", "online", True)
    mqtt_msg(core, "modbus/T1/info", info(MAC), True)
    sent, token = sent_commands(core, monkeypatch), csrf(client)
    assert "Still running as" not in client.get(f"/gw/{MAC}").text

    client.post(f"/gw/{MAC}/cfg", data={"csrf": token, "text": CFG_A.replace("modbus/T1", "modbus/F1")})
    assert core.prefix(MAC) == "modbus/F1"
    page = client.get(f"/gw/{MAC}").text                               # still online, under the old one
    assert '<span class="state online">' in page and "Still running as" in page
    client.post(f"/gw/{MAC}/reboot", data={"csrf": token})
    client.post(f"/api/gw/{MAC}/read", data={"csrf": token, "slave": "1", "addr": "16"})
    assert sent == [("modbus/T1", "reboot"), ("modbus/T1", "read")]
    from gwman.registry import Registry
    core.registry.save()                                               # known after a panel restart too
    assert Registry(core.opt.data, core.opt.tftp_dir).get(MAC).live_prefix == "modbus/T1"

    # the restart: offline under the old prefix, online under the new; the old topics stay retained
    mqtt_msg(core, "modbus/T1/status", "offline")
    assert core.registry.get(MAC).mqtt_status == "offline"
    mqtt_msg(core, "modbus/F1/status", "online")
    mqtt_msg(core, "modbus/F1/info", info(MAC, "v2"))
    mqtt_msg(core, "modbus/T1/info", info(MAC), True)
    mqtt_msg(core, "modbus/T1/status", "offline", True)
    g = core.registry.get(MAC)
    assert (g.mqtt_status, g.version, core.topic(MAC)) == ("online", "v2", "modbus/F1")
    assert core.mqtt.prefixes == {"modbus/F1": MAC}
    client.post(f"/gw/{MAC}/reboot", data={"csrf": token})
    assert sent[-1] == ("modbus/F1", "reboot") and "Still running as" not in client.get(f"/gw/{MAC}").text

    # and back again: the retained leftovers of the first prefix do not count
    client.post(f"/gw/{MAC}/cfg", data={"csrf": token, "text": CFG_A})
    mqtt_msg(core, "modbus/T1/info", info(MAC), True)
    mqtt_msg(core, "modbus/T1/status", "offline", True)
    assert core.topic(MAC) == "modbus/F1" and core.registry.get(MAC).mqtt_status == "online"


def test_prefix_changed_before_the_panel_kept_it(client):
    """The file was changed by an older panel: the running prefix is found through the .bak."""
    core = client.core
    configured(client, MAC, CFG_A.replace("modbus/T1", "modbus/F1"), "T1")
    core.cfg_path(MAC).with_suffix(".cfg.bak").write_text(CFG_A)
    core.refresh_prefixes()
    assert core.mqtt.prefixes == {"modbus/T1": MAC, "modbus/F1": MAC}
    mqtt_msg(core, "modbus/T1/status", "online", True)
    assert core.topic(MAC) == "modbus/F1"                              # nobody named yet
    mqtt_msg(core, "modbus/T1/info", info(MAC), True)
    assert core.topic(MAC) == "modbus/T1" and core.registry.get(MAC).mqtt_status == "online"


def test_two_gateways_swap_prefixes(client, monkeypatch):
    core = client.core
    configured(client, MAC, CFG_A, "A")
    configured(client, MAC_B, CFG_B, "B")
    core.refresh_prefixes()
    for p, m in (("modbus/T1", MAC), ("modbus/T2", MAC_B)):
        mqtt_msg(core, p + "/status", "online", True)
        mqtt_msg(core, p + "/info", info(m), True)
    core.settings.save(device_names={"modbus/T1:1": "hall", "modbus/T2:20": "boiler"})
    token, sent = csrf(client), sent_commands(core, monkeypatch)
    client.post(f"/gw/{MAC}/cfg", data={"csrf": token, "text": CFG_A.replace("/T1", "/T3")})
    client.post(f"/gw/{MAC_B}/cfg", data={"csrf": token, "text": CFG_B.replace("/T2", "/T1")})
    client.post(f"/gw/{MAC}/reboot", data={"csrf": token})
    client.post(f"/gw/{MAC_B}/reboot", data={"csrf": token})
    assert sent == [("modbus/T1", "reboot"), ("modbus/T2", "reboot")]  # never to the other one
    mqtt_msg(core, "modbus/T1/status", "offline")
    mqtt_msg(core, "modbus/T1/status", "online")                       # B took T1 over
    mqtt_msg(core, "modbus/T1/info", info(MAC_B))
    mqtt_msg(core, "modbus/T3/status", "online")
    mqtt_msg(core, "modbus/T3/info", info(MAC))
    assert (core.topic(MAC), core.topic(MAC_B)) == ("modbus/T3", "modbus/T1")
    assert [core.registry.get(m).mqtt_status for m in (MAC, MAC_B)] == ["online", "online"]
    assert core.settings.value.device_names == {"modbus/T3:1": "hall", "modbus/T1:20": "boiler"}


def test_names_types_and_times_follow_the_prefix(client):
    core = client.core
    configured(client, MAC, CFG_A, "T1")
    core.settings.save(device_names={"modbus/T1:1": "hall", "modbus/T1:2": "stairs", "modbus/F1:2": "kept"},
                       device_types={"modbus/T1:1": "mr-di-4"}, response_ms={"modbus/T1:1": 26.0, "modbus/T10:1": 9.0})
    token = csrf(client)
    client.post(f"/gw/{MAC}/cfg", data={"csrf": token, "text": CFG_A.replace("modbus/T1", "modbus/F1")})
    s = core.settings.value
    assert core.device_names("modbus/F1") == {1: "hall", 2: "kept"}    # nothing overwritten
    assert s.device_types == {"modbus/F1:1": "mr-di-4"} and s.response_ms == {"modbus/F1:1": 26.0, "modbus/T10:1": 9.0}
    # another config file still has the old prefix: it keeps its entries
    configured(client, MAC_B, CFG_A.replace("modbus/T1", "modbus/F1"), "twin")
    client.post(f"/gw/{MAC}/cfg", data={"csrf": token, "text": CFG_A.replace("modbus/T1", "modbus/F9")})
    assert core.device_names("modbus/F9") == core.device_names("modbus/F1") == {1: "hall", 2: "kept"}


def test_recover_devices_of_an_old_prefix(client):
    core = client.core
    configured(client, MAC, CFG_A, "F1")
    configured(client, MAC_B, CFG_B, "B")
    core.settings.save(device_names={"modbus/old:1": "hall", "modbus/old:2": "x", "modbus/T1:2": "stairs",
                                     "modbus/old:77": "elsewhere", "modbus/T2:3": "B's"},
                       response_ms={"modbus/old:2": 30.0})
    page = client.get(f"/gw/{MAC}").text
    assert '<option value="modbus/old">' in page and '<option value="modbus/T2">' not in page
    token = csrf(client)
    assert "nothing" in client.post(f"/gw/{MAC}/recover", data={"csrf": token, "src": "modbus/T2"}).text
    client.post(f"/gw/{MAC}/recover", data={"csrf": token, "src": "modbus/old"})
    assert core.device_names("modbus/T1") == {1: "hall", 2: "stairs"}
    assert core.settings.value.response_ms == {"modbus/T1:2": 30.0}
    assert core.device_names("modbus/old") == {2: "x", 77: "elsewhere"} and core.device_names("modbus/T2") == {3: "B's"}
    assert '<option value="modbus/old">' not in client.get(f"/gw/{MAC}").text


def test_plan_with_a_new_prefix_keeps_devices_and_commands(client):
    core = client.core
    configured(client, MAC, CFG_A, "T1")
    core.settings.save(device_names={"modbus/T1:1": "hall"}, response_ms={"modbus/T1:1": 26.0})
    token = csrf(client, "/plans")
    url = client.post("/plans", data={"csrf": token, "name": "p"}, follow_redirects=False).headers["location"]
    plan = core.plans.load("p")
    plan.bus("t1").cfg = CFG_A.replace("modbus/T1", "modbus/F1")
    core.plans.save(plan)
    client.post(url + "/bus/t1/apply", data={"csrf": token, "mac": MAC, "overwrite": "1"})
    assert core.prefix(MAC) == "modbus/F1" and core.topic(MAC) == "modbus/T1"
    assert core.device_names("modbus/F1") == {1: "hall"} and core.responses("modbus/F1") == {1: 26.0}


def test_plan_assign_is_hard_to_get_wrong(client):
    """The bus of one running gateway written to another by mistake: two gateways of one name."""
    from gwman import cfgfile
    core = client.core
    configured(client, MAC, CFG_A, "Climate")
    configured(client, MAC_B, CFG_B, "DI-1")
    core.registry.on_mqtt_status(MAC_B, "online")
    token = csrf(client, "/plans")
    url = client.post("/plans", data={"csrf": token, "name": "p"}, follow_redirects=False).headers["location"]
    r = client.post(url + "/bus/di-1/apply", data={"csrf": token, "mac": MAC, "overwrite": "1"})
    assert "DI-1 not assigned to Climate" in r.text and "two gateways would publish" in r.text
    assert core.registry.get(MAC).name == "Climate" and core.cfg_path(MAC).read_bytes() == CFG_A.encode()
    # to its own gateway it still goes
    assert "written" in str(client.post(url + "/bus/di-1/apply", data={"csrf": token, "mac": MAC_B, "overwrite": "1"}).url)
    # a new bus: no gateway chosen, and no button before it has a device
    plan = core.plans.load("p")
    new = "mqtt_broker=192.0.2.10\nmqtt_topic_prefix=modbus/new\nmodbus_baud=9600\n"
    plan.add_bus("Climate-9600", cfgfile.parse(new))
    core.plans.save(plan)
    part = lambda: client.get(url).text.split('id="bus-climate-9600"')[1]
    assert "Add a device to be able to assign Climate-9600" in part() and "Assign Climate-9600" not in part()
    plan.bus("climate-9600").cfg = new + "slave=1,3,0,1\n"
    core.plans.save(plan)
    assert "Assign Climate-9600 to gateway" in part() and f'{MAC}" selected' not in part() and f'{MAC_B}" selected' not in part()
    assert f">Climate · modbus/T1 · {MAC}</option>" in part()


# ---------------------------------------------------------------- restore after a power loss
CFG_RO = ("mqtt_broker=192.0.2.10\nmqtt_topic_prefix=modbus/R1\n"
          "slave=102,1,816,8,,2s\nslave=102,1,824,8,,2s\n")
NEW_FW, OLD_FW = "26-12-30.10-00", "26-12-27.23-13"


def test_restore_in_the_plan_form(client, monkeypatch):
    monkeypatch.setattr("gwman.cfgfile.RESTORE_SINCE", NEW_FW)
    core = client.core
    configured(client, MAC, CFG_RO, "R1")
    core.registry.on_info(MAC, {"fw": OLD_FW})
    token = csrf(client)
    client.post("/plans", data={"csrf": token, "name": "p"})
    url = "/plans/p/bus/r1/device/102"
    form = client.get(url).text
    assert 'name="mode_0" value=""' in form and "does not remember its outputs" in form
    assert f"runs firmware {OLD_FW}" in form
    rows = {"csrf": token, "addr": "102", "name": "relays", "devtype": "sdm-16ro", "rows": "3", "reply_ms": "",
            "fc_0": "1", "start_0": "816", "count_0": "8", "interval_0": "2s", "mode_0": "restore:f3",
            "fc_1": "1", "start_1": "824", "count_1": "8", "interval_1": "2s", "mode_1": "",
            "fc_2": "3", "start_2": "", "count_2": ""}
    bad = client.post(url, data={**rows, "start_0": "800"})
    assert bad.status_code == 400 and "is not an output of SDM-16RO" in bad.text and 'value="restore:f3"' in bad.text
    assert "mask 0" in client.post(url, data={**rows, "mode_0": "restore:0"}).text
    client.post(url, data=rows)
    b = core.plans.load("p").bus("r1")
    assert "slave=102,1,816,8,,2s,,restore:f3\n" in b.cfg and "slave=102,1,824,8,,2s\n" in b.cfg
    assert 'value="restore:f3"' in client.get(url).text and ">restore</span>" in client.get("/plans/p").text
    # an edit of the whole text and of the bus settings keep the field
    client.post("/plans/p/bus/r1/cfg", data={"csrf": token, "text": b.cfg.replace("824,8,,2s", "824,8,,5s")})
    assert "816,8,,2s,,restore:f3" in core.plans.load("p").bus("r1").cfg

    # old firmware: refused and the file untouched; new firmware: written; unknown: written with a warning
    before = core.cfg_path(MAC).read_text()
    apply = lambda: client.post("/plans/p/bus/r1/apply", data={"csrf": token, "mac": MAC, "overwrite": "1"}).text
    assert "R1 not assigned" in apply() and core.cfg_path(MAC).read_text() == before
    core.registry.get(MAC).version = ""
    assert "firmware version is not known" in apply() and "restore:f3" in core.cfg_path(MAC).read_text()
    core.registry.get(MAC).version = NEW_FW
    page = apply()
    assert "restart the gateway to load it" in page and "not known" not in page


def test_restore_refused_outside_the_plan(client, monkeypatch):
    monkeypatch.setattr("gwman.cfgfile.RESTORE_SINCE", NEW_FW)
    core = client.core
    configured(client, MAC, CFG_RO, "R1")
    core.registry.on_info(MAC, {"fw": OLD_FW})
    token = csrf(client)
    want = CFG_RO.replace("824,8,,2s", "824,8,,2s,,restore")
    r = client.post(f"/gw/{MAC}/cfg", data={"csrf": token, "text": want})
    assert "Config not saved" in r.text and "restore" not in core.cfg_path(MAC).read_text()
    # the file came another way: an error on the dashboard
    core.cfg_path(MAC).write_text(want)
    assert "does not know" in client.get("/").text
    # another board must not take the line over either
    core.logs.add(logs.entry_from_json(ev("dnsmasq-tftp", f"file /data/tftp/{MAC_B}.cfg not found for 10.0.0.6")))
    core.registry.on_info(MAC_B, {"fw": OLD_FW})
    r = client.post(f"/gw/{MAC_B}/line", data={"csrf": token, "src": MAC, "mode": "move"})
    assert "does not know" in r.text and core.cfg_path(MAC).exists() and not core.cfg_path(MAC_B).exists()
    core.registry.on_info(MAC, {"fw": NEW_FW})
    assert "does not know" not in client.get("/").text


def test_restore_counters(client):
    core = client.core
    configured(client, MAC, CFG_RO, "R1")
    stats = {"interval": 60, "polls": 60, "ok": 60}
    core.registry.on_stats(MAC, stats)
    assert "outputs restored" not in client.get(f"/gw/{MAC}").text
    core.registry.on_stats(MAC, {**stats, "restored": 3, "restore_held": 0})
    assert "outputs restored after a power loss: 3" in client.get(f"/gw/{MAC}").text and "on hold" not in client.get("/").text
    core.registry.on_stats(MAC, {**stats, "restored": 0, "restore_held": 1})
    assert "on hold on 1 line after too many tries" in client.get(f"/gw/{MAC}").text
    assert "restoring outputs is on hold on 1 line after" in client.get("/").text
