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
    ("slave=10,3,16,9", "count 1-8"),
    ("slave=10,1,0,9", "count 1-8"),
    ("slave=10,3,16,0", "count 1-8"),
    ("slave=0,3,16,1", "slave id"),
    ("slave=248,3,16,1", "slave id"),
    ("slave=10,5,16,1", "function 1-4"),
    ("slave=10,3,65535,2", "past 65535"),
    ("slave=10,3,16,4,70000", "deadband"),
    ("slave=10,3,16,4,,5ms", "interval"),
    ("slave=10,3,16,4,,,float32", "type"),
    ("slave=10,1,16,4,,,int32", "FC3 or FC4"),
    ("slave=10,3,16,3,,,int32_swap", "even count"),
    ("slave=10,3,16", "not slave="),
    ("slave=10,3,16,4,,,,extra", "not slave="),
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
    # 64 lines fit in 2048 B with LF; the same file with CRLF is 64 bytes longer
    lines = "".join(f"slave={100 + i},3,16,4,,100ms\n" for i in range(64))
    base = parse("mqtt_broker=192.0.2.10\n#\n" + lines).size()
    body = "mqtt_broker=192.0.2.10\n#" + "x" * (2040 - base) + "\n" + lines
    lf = parse(body)
    assert 2030 <= lf.size() <= 2048 and lf.errors() == []
    crlf = parse(body.replace("\n", "\r\n"))
    assert crlf.crlf and crlf.size() == lf.size() + len(crlf.render().splitlines())
    assert crlf.render().count("\r\n") == len(crlf.render().splitlines())
    assert "at most 2048" in " ".join(crlf.errors())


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
