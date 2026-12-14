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
