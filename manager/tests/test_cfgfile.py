"""cfgfile: the same rules as the firmware's config_parser.c (synthetic data only)."""
import pytest

from gwman import cfgfile
from gwman.cfgfile import GatewayConfig, SlaveLine, parse, parse_interval

GOOD = "mqtt_broker=192.0.2.10\nmqtt_topic_prefix=modbus/T1\nslave=10,3,16,4,,100ms\n"


def errs(text):
    return " | ".join(parse(text).errors())


@pytest.mark.parametrize("text,ms", [
    ("250", 250), ("250ms", 250), ("5s", 5000), ("2min", 120000), ("20Hz", 50), ("3hz", 333),
    ("10", 10), ("60min", 3600000), ("100Hz", 10)])
def test_interval_ok(text, ms):
    assert parse_interval(text) == ms


@pytest.mark.parametrize("text", ["9", "9ms", "61min", "3601s", "0Hz", "150Hz", "5 s", "1.5s", "-5", "5h", ""])
def test_interval_refused(text):
    assert parse_interval(text) is None


def test_good_file():
    c = parse(GOOD)
    assert c.errors() == [] and c.warnings() == []


@pytest.mark.parametrize("line,why", [
    ("slave=10,3,16,61", "count 1-60"),
    ("slave=10,1,0,33", "count 1-32 for coils"),
    ("slave=10,3,16,0", "count 1-60"),
    ("slave=0,3,16,1", "slave id"),
    ("slave=248,3,16,1", "slave id"),
    ("slave=10,5,16,1", "function 1-4"),
    ("slave=10,3,65535,2", "past 65535"),
    ("slave=10,3,16,4,70000", "deadband"),
    ("slave=10,3,16,4,,5ms", "interval"),
    ("slave=10,3,16,4,,,float64", "type"),
    ("slave=10,3,16,3,,,float32", "even count"),
    ("slave=10,1,16,2,,,float32_swap", "FC3 or FC4"),
    ("slave=10,3,16,4,0.5", "a decimal only on float32"),
    ("slave=10,3,16,4,0.5,,int32", "a decimal only on float32"),
    ("slave=10,3,16,4,1e3,,float32", "not slave="),
    ("slave=10,3,16,4,-1,,float32", "not slave="),
    ("slave=10,1,16,4,,,int32", "FC3 or FC4"),
    ("slave=10,3,16,3,,,int32_swap", "even count"),
    ("slave=10,3,16", "not slave="),
    ("slave=10,3,16,4,,,,,extra", "not slave="),
    ("slave=10,3,16,4,,,,extra", "mode: report"),
    ("slave=10,3,-1,4", "not slave="),
    ("slave=0x10,3,16,4", "not slave="),
])
def test_slave_line_refused(line, why):
    assert why in errs("mqtt_broker=192.0.2.10\nslave=1,3,0,1\n" + line + "\n")


def test_slave_line_limits_ok():
    c = parse("mqtt_broker=192.0.2.10\nslave=247,4,65528,8,65535,60min,INT32_swap\nslave=1,2,0,8\n")
    assert c.errors() == []


def test_globals():
    assert "mqtt_broker: required" in errs("slave=1,3,0,1\n")
    assert "IPv4" in errs("mqtt_broker=broker.lan\nslave=1,3,0,1\n")
    assert "modbus_poll_interval" in errs(GOOD + "modbus_poll_interval=2 s\n")
    assert "modbus_timeout_ms: not a number" in errs(GOOD + "modbus_timeout_ms=fast\n")
    assert "syslog_server" in errs(GOOD + "syslog_server=192.0.2.1:99999\n")
    assert errs(GOOD + "syslog_server=192.0.2.1:1514\n") == ""
    assert errs(GOOD + "syslog_server=off\nmodbus_parity=even\n") == ""
    assert parse(GOOD + "modbus_parity=even\n").modbus_parity == "E"
    assert "mqtt_topic_prefix" in errs("mqtt_broker=192.0.2.10\nslave=1,3,0,1\nmqtt_topic_prefix=" + "a" * 64 + "\n")


def test_line_count_and_size():
    many = "mqtt_broker=192.0.2.10\n" + "".join(f"slave={i},3,16,1\n" for i in range(1, 66))
    assert "65 slave lines, at most 64" in errs(many)
    # 64 lines and comments up to 8192 B with LF; the same file with CRLF is longer
    lines = "".join(f"slave={100 + i},3,16,4,,100ms\n" for i in range(64))
    pad = ""
    while parse("mqtt_broker=192.0.2.10\n" + pad + "# " + "x" * 100 + "\n" + lines).size() <= 8192:
        pad += "# " + "x" * 100 + "\n"
    body = "mqtt_broker=192.0.2.10\n" + pad + lines
    lf = parse(body)
    assert 8100 <= lf.size() <= 8192 and lf.errors() == []
    crlf = parse(body.replace("\n", "\r\n"))
    assert crlf.crlf and crlf.size() == lf.size() + len(crlf.render().splitlines())
    assert crlf.render().count("\r\n") == len(crlf.render().splitlines())
    assert "at most 8192" in " ".join(crlf.errors())


def test_long_line():
    assert "longer than 127" in errs(GOOD + "note=" + "x" * 130 + "\n")
    assert errs(GOOD + "# " + "x" * 200 + "\n") == ""          # the gateway skips it either way


def test_warnings():
    c = parse("mqtt_broker=192.0.2.10\nmodbus_timout_ms=50\nslave=1,1,0,8,5\n")
    w = " | ".join(c.warnings())
    assert "unknown key, ignored by the gateway: modbus_timout_ms" in w and "deadband is ignored" in w
    assert "no slave= lines" in " ".join(parse("mqtt_broker=192.0.2.10\n").warnings())


def test_comments_kept():
    text = ("# Header\n\nmqtt_broker=192.0.2.10\n# about the bus\nmodbus_baud=9600\n"
            "# group A\n# first device\nslave=1,3,0,1\nslave=2,3,0,1\n")
    c = parse(text)
    assert c.slaves[0].comment == "group A\nfirst device"
    out = c.render()
    for s in ("# Header", "# about the bus", "# group A\n# first device\nslave=1,3,0,1"):
        assert s in out
    assert parse(out).render() == out


def test_register_pool():
    head = "mqtt_broker=192.0.2.10\n"
    six = head + "".join(f"slave={i},3,0,60\n" for i in range(1, 7)) + "slave=9,1,0,24\n"   # 360 + 24
    c = parse(six)
    assert c.pool_used() == 384 and c.errors() == []
    assert any("firmware without the register pool" in w for w in c.warnings())
    over = parse(six + "slave=10,4,0,2,,,int32\n")
    assert "read 386 registers/coils, at most 384" in errs(six + "slave=10,4,0,2,,,int32\n")
    assert over.pool_used() == 386
    # a refused line takes no slot
    assert parse(head + "slave=1,3,0,61\nslave=2,3,0,8\n").pool_used() == 8
    assert parse(head + "slave=1,3,0,8\n").warnings() == []


def test_float32_lines():
    c = parse("mqtt_broker=192.0.2.10\nslave=201,4,0,60,,1s,float32\nslave=201,3,0,4,0.5,,float32_swap\n"
              "slave=201,3,8,2,.25,,FLOAT32\nslave=201,3,10,2,70000,,float32\n")
    assert c.errors() == []
    assert c.slaves[1].deadband == "0.5" and c.slaves[3].deadband == 70000
    assert "slave=201,3,0,4,0.5,,float32_swap" in c.render()


def test_big_line_warning_follows_the_gateway_version():
    c = parse("mqtt_broker=192.0.2.10\nslave=1,3,0,20\n")
    assert any("firmware without the register pool" in w for w in c.warnings())
    assert any("firmware without the register pool" in w for w in c.warnings(""))
    assert any("this gateway's firmware (1.4.2)" in w for w in c.warnings("1.4.2"))
    assert not any("more than 8" in w for w in c.warnings("26-12-16.11-54"))


# ---------------------------------------------------------------- mode: report / restore
@pytest.mark.parametrize("line,mask", [
    ("slave=102,1,816,8,,2s,,restore", 0xFF),
    ("slave=102,1,816,8,,2s,,restore:0F", 0x0F),
    ("slave=10,3,16,1,,,,restore", 1),
    ("slave=10,1,0,32,,,,restore:80000000", 0x80000000),
    ("slave=10,3,16,1,,,int16,RESTORE", 1),
    ("slave=10,3,16,1,,,,report", 0),
    ("slave=10,3,16,1,,,,", 0)])
def test_restore_mode(line, mask):
    c = parse("mqtt_broker=192.0.2.10\n" + line + "\n")
    assert c.errors() == [] and c.slaves[0].restores == mask
    again = parse(c.render())
    assert again.slaves[0].restores == mask and again.render() == c.render()
    assert ("restore" in c.render()) == bool(mask) and "report" not in c.render()


@pytest.mark.parametrize("line,why", [
    ("slave=10,1,0,4,,,,restore:0", "mask 0"),
    ("slave=10,1,0,4,,,,restore:10", "past the count"),
    ("slave=10,1,0,4,,,,restore:", "mode: report"),
    ("slave=10,1,0,4,,,,restore:0x3", "mode: report"),
    ("slave=10,2,0,4,,,,restore", "FC1 or FC3"),
    ("slave=10,4,0,4,,,,restore", "FC1 or FC3"),
    ("slave=10,3,0,4,,,uint32,restore", "16-bit type"),
    ("slave=10,3,0,33,,,,restore", "count 1-32"),
    ("slave=10,3,0,999999999,,,,restore", "count 1-60")])
def test_restore_mode_refused(line, why):
    assert why in errs("mqtt_broker=192.0.2.10\n" + line + "\n")


def test_restore_needs_new_firmware(monkeypatch):
    c = parse("mqtt_broker=192.0.2.10\nmodbus_restore_delay_ms=500\nslave=10,1,0,4,,,,restore\n")
    assert "modbus_restore_delay_ms=500" in c.render() and c.errors() == []
    assert "50-10000" in errs("mqtt_broker=192.0.2.10\nmodbus_restore_delay_ms=49\n")
    assert "not know" in c.restore_refusal("26-12-27.23-13")           
    assert c.restore_refusal("26-12-29.21-02") and c.restore_refusal("26-12-29.21-03") == ""
    monkeypatch.setattr(cfgfile, "RESTORE_SINCE", "26-12-30.10-00")
    assert "not know" in c.restore_refusal("26-12-30.09-59") and "not know" in c.restore_refusal("ota-test-3")
    assert c.restore_refusal("26-12-30.10-00") == "" and c.warnings("26-12-30.10-00") == []
    assert c.restore_refusal("") == "" and "not known" in " ".join(c.warnings(""))
    assert parse(GOOD).restore_refusal("26-12-27.23-13") == ""
