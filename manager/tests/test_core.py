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
