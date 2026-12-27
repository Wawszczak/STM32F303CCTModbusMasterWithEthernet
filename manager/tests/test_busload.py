"""Bus load model and bus plans (synthetic configs only)."""
import pytest

from gwman import busload, cfgfile
from gwman.plans import Plan, PlanError, PlanStore

HEAD = "mqtt_broker=192.0.2.10\nmodbus_baud=115200\nmodbus_poll_delay_ms=10\n"


def load(text, **kw):
    return busload.compute(cfgfile.parse(text), **kw)


def test_one_line_by_hand():
    # FC3, 4 regs: 8 + 13 = 21 B x 10 bits / 115200 = 1.823 ms, + 6 ms reply + 10 ms gap
    r = load(HEAD + "slave=1,3,16,4,,100ms\n")
    t = 21 * 10 / 115.2 + 6 + 10
    assert r.pct == pytest.approx(t * 10 / 10)          # 10 polls/s -> t*10 ms per s
    assert r.polls_per_s == pytest.approx(10)


def test_five_inputs_at_10hz_is_about_89_percent():
    # checked on a gateway: model 89 %, measured about 85 %
    r = load(HEAD + "".join(f"slave={i},3,16,4,,100ms\n" for i in range(1, 6)))
    assert r.pct == pytest.approx(89.1, abs=0.1) and r.level == "warn"
    assert r.polls_per_s == pytest.approx(50)


def test_coils_parity_and_slow_bus():
    # FC1, 8 coils: reply 5 + 1 = 6 B; 9600 8E1: 11 bits; t3.5 = 4.01 ms > 2 ms gap
    r = load("mqtt_broker=192.0.2.10\nmodbus_baud=9600\nmodbus_parity=E\nmodbus_poll_delay_ms=2\n"
             "slave=1,1,816,8,,1s\n")
    char = 11 / 9.6
    assert r.pct == pytest.approx(((8 + 6) * char + 6 + 3.5 * char) / 10)
    assert r.bus.label == "9600 8E1"


def test_default_periods_and_gap():
    # no interval anywhere: the firmware's 1 s; no modbus_poll_delay_ms: 5 ms
    r = load("mqtt_broker=192.0.2.10\nslave=1,3,0,1\n")
    assert r.polls_per_s == pytest.approx(1.0)
    assert r.pct == pytest.approx(((8 + 7) * 10 / 115.2 + 6 + 5) / 10)
    r2 = load("mqtt_broker=192.0.2.10\nmodbus_poll_interval=2s\nslave=1,3,0,1\nslave=1,3,8,1,,500ms\n")
    assert r2.polls_per_s == pytest.approx(0.5 + 2)
    assert len(r2.devices) == 1 and r2.devices[0].lines == 2


def test_response_time_per_device():
    text = HEAD + "slave=1,3,0,2,,1s\nslave=2,3,0,2,,1s\n"
    base = load(text)
    slow = load(text, response_ms={2: 56.0})
    assert slow.pct - base.pct == pytest.approx(5.0)        # 50 ms more, once a second
    assert [d.response_ms for d in slow.devices] == [6.0, 56.0]


def test_limits_and_levels():
    busy = load(HEAD + "".join(f"slave={i},3,0,8,,50ms\n" for i in range(1, 6)))
    assert busy.level == "error" and "over 90" in busy.problems[0]
    many = load(HEAD + "".join(f"slave={i},3,0,1,,1min\n" for i in range(1, 66)))
    assert many.level == "error" and any("65 slave lines" in p for p in many.problems)
    assert load(HEAD + "slave=1,3,0,1\n").level == "ok"
    big = HEAD + "".join(f"#{'x' * 100}\n" for _ in range(82)) + "slave=1,3,0,1\n"
    assert any("B, the firmware takes 8192" in p for p in load(big).problems)
    pool = load(HEAD + "".join(f"slave={i},3,0,60,,1min\n" for i in range(1, 8)))     # 420 slots
    assert pool.slots == 420 and any("420 register slots" in p for p in pool.problems)
    assert load(big, size_limit=None).level == "ok"           # streaming parser: no file limit


def test_stats_line():
    m = busload.parse_stats("60 s: 50 polls/s (ok 3000, timeout 2, uart err 0, bad 1), slots missed 4, "
                            "writes ok 0 failed 0, silent lines 0")
    assert (m.period_s, m.polls_per_s, m.ok, m.timeout, m.bad, m.slots_missed) == (60, 50, 3000, 2, 1, 4)
    assert busload.parse_stats("") is None and busload.parse_stats("garbage") is None


# ---------------------------------------------------------------- plans
A = HEAD + "modbus_poll_interval=2s\n# relays\nslave=10,3,16,1\nslave=10,3,18,6,,30s,int32_swap\n# inputs\nslave=11,3,16,4,,100ms\nslave=12,3,16,4,,100ms\n"
B = HEAD + "slave=20,3,16,4,,100ms\n"
SLOW = "mqtt_broker=192.0.2.10\nmodbus_baud=9600\nslave=1,3,0,10\n".replace(",10\n", ",8\n")


def plan():
    p = Plan("p", "test")
    for name, text in (("A", A), ("B", B), ("Slow", SLOW)):
        p.add_bus(name, cfgfile.parse(text))
    return p


def test_move_device_with_its_lines():
    p = plan()
    before = {b.id: l.pct for b, l, _ in p.evaluate()}
    p.move(10, "a", "b")
    a, b = p.bus("a").config(), p.bus("b").config()
    assert [s.slave for s in a.slaves] == [11, 12]
    moved = [s for s in b.slaves if s.slave == 10]
    # the line that used A's 2 s default keeps it on B (whose default is 1 s); its own 30 s stays
    assert [s.interval for s in moved] == ["2s", "30s"]
    after = {b.id: l.pct for b, l, _ in p.evaluate()}
    assert after["a"] + after["b"] == pytest.approx(before["a"] + before["b"])
    assert "# relays" in p.bus("a").cfg          # the group comment stays on A
    assert p.log == ["slave 10 (2 lines): A -> B"]


def test_move_refused():
    p = plan()
    with pytest.raises(PlanError, match="9600"):
        p.move(10, "a", "slow")
    p.add_bus("B2", cfgfile.parse(HEAD + "slave=11,3,0,1\n"))
    with pytest.raises(PlanError, match="already used"):
        p.move(11, "a", "b2")
    with pytest.raises(PlanError, match="no slave 99"):
        p.move(99, "a", "b")
    with pytest.raises(PlanError, match="still has devices"):
        p.remove_bus("b")


def test_response_time_follows_the_device(tmp_path):
    p = plan()
    p.set_response("a", 11, 40)
    p.move(11, "a", "b")
    assert p.response_ms == {"b:11": 40}
    store = PlanStore(tmp_path)
    store.save(p)
    again = store.load("p")
    assert again.response_ms == {"b:11": 40} and [b.id for b in again.buses] == ["a", "b", "slow"]
    assert {d.slave: d.response_ms for d in again.evaluate()[1][1].devices}[11] == 40
    with pytest.raises(PlanError):
        store.load("../secret")


def test_stats_tail_and_health():
    from gwman import busload, cfgfile
    old = busload.parse_stats("60 s: 50 polls/s (ok 3000, timeout 0, uart err 0, bad 0), slots missed 0")
    assert old.silent_lines is None and old.error_pct == 0
    m = busload.parse_stats("60 s: 50 polls/s (ok 2970, timeout 20, uart err 5, bad 5), slots missed 2, "
                            "writes ok 1 failed 0, silent lines 2")
    assert (m.failed, m.silent_lines, m.writes_ok) == (30, 2, 1) and abs(m.error_pct - 1.0) < 1e-9
    cfg = cfgfile.parse("mqtt_broker=1.2.3.4\nmodbus_poll_delay_ms=10\nmodbus_timeout_ms=50\n"
                        + "".join(f"slave={i},3,16,4,,100ms\n" for i in range(1, 6)))
    load = busload.compute(cfg)
    h = busload.health(cfg, load, m)
    assert h.level == "error" and h.silent == 2 and "2 silent lines (no reply)" in h.reasons
    # 2970 good at the model's ~17.8 ms + 30 failed at ~50.7 ms (request + timeout + gap) in 60 s
    ok_ms = load.pct * 10 / load.polls_per_s
    assert abs(h.real_pct - (2970 * ok_ms + 30 * (8 * 10000 / 115200 + 50 + 10)) / 600) < 0.01
    clean = busload.parse_stats("60 s: 50 polls/s (ok 3000, timeout 0, uart err 0, bad 0), slots missed 0, "
                                "writes ok 0 failed 0, silent lines 0")
    assert busload.health(cfg, load, clean).level == "warn"        # really 89 % busy
    assert busload.health(cfg, load, None).level == "unknown"
    one = cfgfile.parse("mqtt_broker=1.2.3.4\nslave=1,3,16,4\n")
    assert busload.health(one, busload.compute(one), clean).level == "ok"


def test_stats_json_report():
    d = {"interval": 60, "uptime": 3600, "polls": 3000, "ok": 2998, "timeout": 2, "uart_err": 0, "bad": 0,
         "missed": 1, "writes_ok": 1, "writes_failed": 0, "lines": 5, "silent": 0}
    m = busload.measured(d, "")
    assert (m.period_s, m.polls_per_s, m.ok, m.failed, m.slots_missed, m.writes_ok, m.silent_lines) == \
        (60, 50, 2998, 2, 1, 1, 0)
    line = "60 s: 40 polls/s (ok 2400, timeout 0, uart err 0, bad 0), slots missed 0"
    assert busload.measured({}, line).polls_per_s == 40           # older firmware: the log line
    assert busload.measured(None, "") is None


def test_noisy_transactions():
    old = "60 s: 50 polls/s (ok 3000, timeout 0, uart err 0, bad 0), slots missed 4, writes ok 1 failed 2, silent lines 0"
    new = old.replace("), slots", "), noisy 45, slots") + ", stack free 608 B"
    assert busload.parse_stats(old).noisy is None
    m = busload.parse_stats(new)
    assert (m.noisy, m.slots_missed, m.writes_ok, m.writes_failed, m.silent_lines, m.failed) == (45, 4, 1, 2, 0, 0)
    d = {"interval": 60, "polls": 3000, "ok": 3000}
    assert busload.from_json(d).noisy is None                      # older firmware does not count it
    assert busload.from_json(d | {"noisy": 0}).noisy == 0
    cfg = cfgfile.parse("mqtt_broker=192.0.2.10\nslave=1,3,16,4\n")
    h = lambda n: busload.health(cfg, busload.compute(cfg), busload.from_json(d | {"noisy": n}))
    assert (h(29).level, h(29).noisy, h(29).reasons) == ("ok", 29, [])
    assert h(30).level == "warn" and h(30).failed == 0 and "noise in 30 transactions (1 %)" in h(30).reasons[0]
    assert busload.from_json({"interval": 60, "noisy": 3}).noisy_pct == 0.0     # no polls at all
