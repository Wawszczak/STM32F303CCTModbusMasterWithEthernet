import datetime as dt

from gwman import cfgfile, logs
from gwman.registry import Registry

EXAMPLE = """# Touch panels
mqtt_broker=192.0.2.10
mqtt_topic_prefix=modbus/022b00240003
syslog_server=192.0.2.20
modbus_baud=115200
modbus_poll_delay_ms=10
modbus_timeout_ms=50
# MR-DI-4 inputs 16-19
slave=111,3,16,4,,100ms
slave=112,3,16,4,,100ms
slave=101,3,18,6,,30s,int32_swap
"""


# ---------------------------------------------------------------- cfgfile
def test_cfg_round_trip():
    c = cfgfile.parse(EXAMPLE)
    assert c.mqtt_broker == "192.0.2.10" and c.modbus_poll_delay_ms == 10
    assert [s.slave for s in c.slaves] == [111, 112, 101]
    assert c.slaves[0].interval == "100ms" and c.slaves[0].comment == "MR-DI-4 inputs 16-19"
    assert c.slaves[2].type == "int32_swap"
    assert c.errors() == []
    again = cfgfile.parse(c.render())
    assert again.render() == c.render()
    assert "slave=101,3,18,6,,30s,int32_swap" in c.render()


def test_cfg_errors():
    c = cfgfile.GatewayConfig(mqtt_broker="broker.local", modbus_baud=12345, modbus_parity="X")
    c.slaves.append(cfgfile.SlaveLine(300, 3, 0, 1))
    e = " ".join(c.errors())
    assert "mqtt_broker" in e and "modbus_baud" in e and "modbus_parity" in e and "slave id 1-247" in e


def test_mac_names():
    assert cfgfile.norm_mac("02:2b:00:24:00:03") == "02-2B-00-24-00-03"
    assert cfgfile.mac_from_filename("02-2b-00-24-00-03.cfg") == "02-2B-00-24-00-03"
    assert cfgfile.mac_from_filename("firmware.cfg") is None


# ---------------------------------------------------------------- registry
def test_registry_learns(tmp_path):
    tftp = tmp_path / "tftp"
    tftp.mkdir()
    r = Registry(tmp_path, tftp)
    r.on_tftp("10.0.0.5", "02-2B-00-24-00-03.cfg", False)
    g = r.get("022b00240003")
    assert g and g.cfg_missing and r.all()[0][1] == "bare"
    now = dt.datetime.now().astimezone()
    for msg in ("[0.006] [BOOT] RST: SFT PIN", "[6.128] [IP] 10.0.0.5",
                "[6.311] [BOOT] Firmware: ota-test-2 (built Dec 12 2026 19:10:17)"):
        r.on_log(logs.Entry(now, "10.0.0.5", "stm32-022B00240003", "modbus-gw", "info", msg))
    assert (g.version, g.reset_cause, g.ip) == ("ota-test-2", "SFT PIN", "10.0.0.5")
    (tftp / "02-2B-00-24-00-03.cfg").write_text(EXAMPLE)
    r.on_mqtt_status("02-2B-00-24-00-03", "online")
    assert r.all()[0][1] == "online"
    r.save()
    r2 = Registry(tmp_path, tftp)
    assert r2.get("02-2B-00-24-00-03").version == "ota-test-2"


def test_registry_ip_sources(tmp_path):
    """A laptop asking TFTP for a gateway's config, or sending a line as that gateway,
    does not replace the address the gateway reported itself."""
    tftp = tmp_path / "tftp"
    tftp.mkdir()
    r = Registry(tmp_path, tftp)
    mac, host = "02-2B-00-24-00-03", "stm32-022B00240003"
    now = dt.datetime.now().astimezone()
    line = lambda ip, msg: r.on_log(logs.Entry(now, ip, host, "modbus-gw", "info", msg))
    r.on_tftp("10.0.0.5", f"{mac}.cfg", True)
    assert (r.get(mac).ip, r.get(mac).ip_from) == ("10.0.0.5", "tftp")
    line("10.0.0.5", "[6.128] [IP] 10.0.0.5")
    assert r.get(mac).ip_from == "boot"
    r.on_tftp("172.16.9.9", f"{mac}.cfg", True)          # the laptop testing the TFTP server
    line("172.16.9.9", "[9.000] [MB] test")               # or sending a test line
    assert r.get(mac).ip == "10.0.0.5"
    line("10.0.0.7", "[6.128] [IP] 10.0.0.7")             # a new DHCP lease, reported by the gateway
    assert r.get(mac).ip == "10.0.0.7"
    # an entry saved by an older version (no ip_from) is corrected by the next real line
    r.gw[r.get(mac).mac].ip, r.gw[r.get(mac).mac].ip_from = "172.16.9.9", ""
    line("10.0.0.7", "[70.1] [MB] Stats 60 s")
    assert r.get(mac).ip == "10.0.0.7"


def test_registry_version_from_info_and_boot(tmp_path):
    tftp = tmp_path / "tftp"
    tftp.mkdir()
    r = Registry(tmp_path, tftp)
    mac, host = "02-2B-00-24-00-03", "stm32-022B00240003"
    now = dt.datetime.now().astimezone()
    line = lambda msg: r.on_log(logs.Entry(now, "10.0.0.5", host, "modbus-gw", "info", msg))
    r.on_tftp("10.0.0.5", f"{mac}.cfg", True)
    r.on_info(mac, {"mac": mac, "fw": "6a22bcb", "ip": "10.0.0.6", "cfg": f"{mac}.cfg"})
    assert (r.get(mac).version, r.get(mac).ip) == ("6a22bcb", "10.0.0.6")
    r.on_info(mac, {"fw": 5, "ip": "nonsense"})                       # ignored
    assert (r.get(mac).version, r.get(mac).ip) == ("6a22bcb", "10.0.0.6")
    line("[0.300] [BOOT] Firmware: a7338d6 (built Dec 15 2026 12:00:00)\r")   # a trailing CR
    assert r.get(mac).version == "a7338d6"
    line("[70.1] [MB] Stats 60 s: 50 polls/s (ok 2970, timeout 30, uart err 0, bad 0), slots missed 4")
    assert r.get(mac).bus_stats
    line("[0.006] [BOOT] RST: SFT")                                    # a new run: no Stats yet
    assert r.get(mac).bus_stats == ""


def test_mqtt_info_topic_reaches_the_registry():
    from types import SimpleNamespace
    from gwman.mqttc import Mqtt
    got = []
    m = Mqtt(lambda *a: None, lambda mac, info, prefix, live: got.append((mac, info)))
    m.prefixes = {"modbus/T1": "02-00-00-00-00-01"}
    msg = lambda t, p: SimpleNamespace(topic=t, payload=p.encode())
    m._on_message(None, None, msg("modbus/T1/info", '{"fw":"6a22bcb"}'))
    m._on_message(None, None, msg("modbus/T1/info", "not json"))
    m._on_message(None, None, msg("other/info", '{"fw":"x"}'))
    assert got == [("02-00-00-00-00-01", {"fw": "6a22bcb"})]


def test_registry_boot_line_without_build_date_and_stats_json(tmp_path):
    tftp = tmp_path / "tftp"
    tftp.mkdir()
    r = Registry(tmp_path, tftp)
    mac, host = "02-2B-00-24-00-03", "stm32-022B00240003"
    now = dt.datetime.now().astimezone()
    line = lambda msg: r.on_log(logs.Entry(now, "10.0.0.5", host, "modbus-gw", "info", msg))
    r.on_tftp("10.0.0.5", f"{mac}.cfg", True)
    line("[0.300] [BOOT] Firmware: a7338d6 (built Dec 15 2026 12:00:00)")
    assert (r.get(mac).version, r.get(mac).built) == ("a7338d6", "Dec 15 2026 12:00:00")
    line("[0.300] [BOOT] Firmware: 26-12-17.20-35")                    # newer firmware: no build date
    assert (r.get(mac).version, r.get(mac).built) == ("26-12-17.20-35", "")
    r.on_stats(mac, {"interval": 60, "uptime": 3600, "polls": 3000, "ok": 2998, "timeout": 2,
                     "heap_free": 1120, "odd": "text", "flag": True})
    assert r.get(mac).stats == {"interval": 60, "uptime": 3600, "polls": 3000, "ok": 2998, "timeout": 2,
                                "heap_free": 1120}
    r.on_stats(mac, {"uptime": 5})                                     # no interval: ignored
    assert r.get(mac).stats["uptime"] == 3600
    line("[0.006] [BOOT] RST: SFT")
    assert r.get(mac).stats == {}


def test_mqtt_stats_topic_reaches_the_registry():
    from types import SimpleNamespace
    from gwman.mqttc import Mqtt
    got = []
    m = Mqtt(lambda *a: None, lambda *a: None, lambda mac, d, prefix, live: got.append((mac, d)))
    m.prefixes = {"modbus/T1": "02-00-00-00-00-01"}
    m._on_message(None, None, SimpleNamespace(topic="modbus/T1/stats", payload=b'{"interval":60}'))
    assert got == [("02-00-00-00-00-01", {"interval": 60})]
