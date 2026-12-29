import pytest

from gwman import devtypes, lines


def test_requests():
    assert devtypes.read_request("7", "3", "16", "") == "7,3,16,1"
    assert devtypes.read_request(7, 1, 0, 64) == "7,1,0,64"
    for bad in [(0, 3, 0, 1), (248, 3, 0, 1), (1, 5, 0, 1), (1, 4, 0, 17), (1, 2, 0, 65), (1, 3, 65535, 2), ("x", 3, 0, 1)]:
        with pytest.raises(devtypes.RequestError):
            devtypes.read_request(*bad)
    assert devtypes.write_request(1, 5, 816, 1) == "1,5,816,1"
    assert devtypes.write_request(1, 6, 10, -2) == "1,6,10,-2"
    for bad in [(1, 5, 0, 2), (1, 6, 0, 65536), (1, 3, 0, 1), (1, 6, 0, -32769)]:
        with pytest.raises(devtypes.RequestError):
            devtypes.write_request(*bad)


def test_profiles():
    ps = devtypes.load_profiles()
    assert {"generic", "mr-di-4", "mr-ro-4", "sdm-16ro"} <= set(ps)
    ro = ps["mr-ro-4"]
    assert ro.output_at(5, 3) and ro.output_at(6, 48) and not ro.output_at(6, 17) and not ro.output_at(5, 4)
    assert ps["sdm-16ro"].output_at(5, 831) and not ps["sdm-16ro"].output_at(5, 832)
    for p in ps.values():
        for r in p.reads:
            devtypes.read_request(1, r["fc"], r["addr"], r["count"])


A, B, C = "02-00-00-00-00-01", "02-00-00-00-00-02", "02-00-00-00-00-03"


def test_move_copy_collisions(tmp_path):
    (tmp_path / f"{A}.cfg").write_bytes(b"mqtt_broker=1.2.3.4\r\nmqtt_topic_prefix=modbus/F2\r\n")
    (tmp_path / f"{B}.cfg").write_bytes(b"mqtt_broker=1.2.3.4\n")
    assert lines.lines(tmp_path) == {A: "modbus/F2", B: "stm32/020000000002"}
    assert lines.collisions(tmp_path) == {}
    with pytest.raises(lines.LineError, match="exists"):
        lines.move(tmp_path, A, B)
    with pytest.raises(lines.LineError, match="no config"):
        lines.move(tmp_path, C, B)
    with pytest.raises(lines.LineError, match="bad MAC"):
        lines.move(tmp_path, A, "zz")
    lines.copy(tmp_path, A, C)
    assert lines.collisions(tmp_path) == {"modbus/F2": [A, C]}
    lines.move(tmp_path, A, B, overwrite=True)
    assert not (tmp_path / f"{A}.cfg").exists() and (tmp_path / f"{A}.cfg.moved").exists()
    assert (tmp_path / f"{B}.cfg").read_bytes().count(b"\r\n") == 2          # bytes as they were
    assert (tmp_path / f"{B}.cfg.bak").read_bytes() == b"mqtt_broker=1.2.3.4\n"
    assert lines.collisions(tmp_path) == {"modbus/F2": [B, C]}


def test_outputs_that_may_be_restored():
    from gwman.cfgfile import SlaveLine
    ps = devtypes.load_profiles()
    ro, sdm = ps["mr-ro-4"], ps["sdm-16ro"]
    assert ro.output_numbers(3) == {16: 1, 32: 2, 48: 3, 64: 4} and ro.output_numbers(1)[3] == 4
    assert sdm.output_numbers(1)[831] == 16 and sdm.output_numbers(4) == {}
    assert ro.restore_problem(SlaveLine(1, 3, 16, 1, mode="restore")) == ""
    assert "17, 18 is not an output" in ro.restore_problem(SlaveLine(1, 3, 16, 3, mode="restore"))
    assert ro.restore_problem(SlaveLine(1, 3, 16, 3, mode="restore:1")) == ""
    assert ps["mr-di-4"].restore_problem(SlaveLine(1, 3, 16, 4, mode="restore"))
    assert ps["generic"].restore_problem(SlaveLine(1, 3, 16, 4, mode="restore")) == ""
