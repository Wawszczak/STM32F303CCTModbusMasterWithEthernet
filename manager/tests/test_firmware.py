import asyncio
import datetime as dt
import struct
import zlib

import pytest

from gwman import firmware, logs
from gwman.firmware import FirmwareError
from tests.test_web import CFG_A, CFG_B, MAC, MAC_B, client, configured, csrf  # noqa: F401 (fixture)


def make_fw(version="v1.2-3-gabc", size=4096, sp=0x2000A000, pc=0x08001101) -> bytes:
    """What tools/mkfw.py writes."""
    image = struct.pack("<II", sp, pc) + bytes(range(256)) * (size // 256)
    image = image[:size]
    head = struct.pack("<IHHII44s", firmware.MAGIC, 1, 0xFFFF, len(image), zlib.crc32(image),
                       version.encode().ljust(44, b"\0"))
    return head + struct.pack("<I", zlib.crc32(head)) + image


def test_inspect_matches_the_gateway_checks():
    good = make_fw()
    info = firmware.inspect(good)
    assert info.ok and info.version == "v1.2-3-gabc" and info.length == 4096
    assert "magic" in firmware.inspect(b"X" + good[1:]).error
    assert "header CRC" in firmware.inspect(good[:20] + b"Z" + good[21:]).error
    assert "damaged" in firmware.inspect(good[:-1] + b"\x00" if good[-1] else good[:-1] + b"\x01").error
    assert "bytes, the header says" in firmware.inspect(good[:-10]).error
    assert "0x08001000" in firmware.inspect(make_fw(pc=0x08000101)).error     # linked for the old layout
    assert "RAM" in firmware.inspect(make_fw(sp=0x08000000)).error
    assert "too short" in firmware.inspect(b"abc").error


def test_save_names_and_overwrite(tmp_path):
    fw = make_fw()
    (tmp_path / "sub").mkdir()
    assert firmware.save(tmp_path, "gw-1.2.fw", fw).version == "v1.2-3-gabc"
    firmware.save(tmp_path, "gw-1.2.fw", fw)                                  # same file again: fine
    with pytest.raises(FirmwareError, match="other contents"):
        firmware.save(tmp_path, "gw-1.2.fw", make_fw("v9"))
    assert firmware.save(tmp_path / "sub", "../x.fw", fw).name == "x.fw"           # only the base name counts
    assert (tmp_path / "sub" / "x.fw").exists() and not (tmp_path / "x.fw").exists()
    (tmp_path / "sub" / "x.fw").unlink()
    for bad in ("a b.fw", "x.bin", ".hidden.fw", "x" * 45 + ".fw", "..\\..\\x.bin"):
        with pytest.raises(FirmwareError):
            firmware.save(tmp_path, bad, fw)
    assert not (tmp_path / "x.bin").exists()
    with pytest.raises(FirmwareError, match="CRC"):
        firmware.save(tmp_path, "bad.fw", fw[:-1] + b"\x07")
    assert [f.name for f in firmware.list_files(tmp_path)] == ["gw-1.2.fw"]
    firmware.delete(tmp_path, "gw-1.2.fw")
    assert firmware.list_files(tmp_path) == []


def test_firmware_page_upload_and_delete(client):
    token = csrf(client, "/firmware")
    r = client.post("/firmware/upload", data={"csrf": token}, files={"fw": ("gw-2.fw", make_fw("v2"), "application/octet-stream")})
    assert r.status_code == 200 and "version v2" in r.text
    assert (client.core.opt.tftp_dir / "gw-2.fw").exists()
    r = client.post("/firmware/upload", data={"csrf": token}, files={"fw": ("bad.fw", b"nonsense" * 20, "application/octet-stream")})
    assert "Not stored" in r.text and not (client.core.opt.tftp_dir / "bad.fw").exists()
    r = client.post("/firmware/delete", data={"csrf": token, "name": "gw-2.fw"})
    assert "deleted" in r.text and not (client.core.opt.tftp_dir / "gw-2.fw").exists()


# ---------------------------------------------------------------- update runs
class FakeGateways:
    """Answers cmd/update like the firmware, then 'reboots' with a boot log."""

    def __init__(self, core, fail=(), boot_version=None, silent=(), info_only=False):
        self.core, self.fail, self.boot_version, self.silent = core, set(fail), boot_version, set(silent)
        self.info_only = info_only
        self.sent = []
        core.mqtt.command = self.command

    async def command(self, prefix, name, payload, timeout=5.0, want_reply=True):
        self.sent.append((prefix, name, payload))
        if prefix in self.silent:
            return {"result": "no answer", "error": f"no reply within {timeout:g} s"}
        if prefix in self.fail:
            return {"file": payload, "result": "error", "error": "file not found on the TFTP server"}
        info = firmware.inspect((self.core.opt.tftp_dir / payload).read_bytes())
        mac = next(g.mac for g, _ in self.core.registry.all() if self.core.prefix(g.mac) == prefix)
        asyncio.get_running_loop().call_later(0.05, self.boot, mac, self.boot_version or info.version)
        return {"file": payload, "result": "ok", "version": info.version, "bytes": info.length, "ms": 900}

    def boot(self, mac, version):
        if self.info_only:                          # boot log to another syslog server: only MQTT
            self.core.registry.on_info(mac, {"mac": mac, "fw": version})
            return
        host = "stm32-" + mac.replace("-", "")
        now = dt.datetime.now().astimezone()
        for msg in ("[0.006] [BOOT] RST: SFT", f"[0.300] [BOOT] Firmware: {version} (built x)"):
            self.core.registry.on_log(logs.Entry(now, "10.0.0.5", host, "modbus-gw", "info", msg))


def start(client, macs, file="gw-3.fw", confirm=None):
    token = csrf(client, "/firmware")
    data = {"csrf": token, "file": file, "mac": macs, "confirm": file if confirm is None else confirm}
    return client.post("/firmware/update", data=data)


def wait_run(client):
    upd = client.core.updater
    for _ in range(200):
        if upd.run and not upd.run.running:
            return upd.run
        client.get("/health")                       # let the app's loop run the task
        asyncio.run(asyncio.sleep(0.02))
    raise AssertionError("run did not end")


@pytest.fixture()
def two(client):
    configured(client, MAC, CFG_A, "T1")
    configured(client, MAC_B, CFG_B, "T2")
    firmware.save(client.core.opt.tftp_dir, "gw-3.fw", make_fw("v3"))
    client.core.updater.poll = 0.02
    client.core.updater.return_timeout = 1.0
    return client


def test_update_two_gateways(two):
    gws = FakeGateways(two.core)
    r = start(two, [MAC, MAC_B])
    assert "Updating 2 gateway(s) to v3" in r.text
    run = wait_run(two)
    assert [t.state for t in run.targets] == ["done", "done"]
    assert gws.sent == [("modbus/T1", "update", "gw-3.fw"), ("modbus/T2", "update", "gw-3.fw")]
    assert two.core.registry.get(MAC).version == "v3"
    page = two.get("/firmware").text
    assert "runs v3" in page and 'data-running="0"' in page
    assert two.get("/api/firmware/run").json()["targets"][1]["state"] == "done"
    # already on v3: skipped, nothing sent
    gws.sent.clear()
    start(two, [MAC])
    assert wait_run(two).targets[0].state == "skipped" and gws.sent == []


def test_update_failure_stops_the_rest(two):
    gws = FakeGateways(two.core, fail={"modbus/T1"})
    start(two, [MAC, MAC_B])
    run = wait_run(two)
    assert [t.state for t in run.targets] == ["failed", "not started"]
    assert "file not found" in run.targets[0].detail and len(gws.sent) == 1


def test_update_bootloader_refused_and_no_answer(two):
    FakeGateways(two.core, boot_version="v1-old")          # restarts with the old version
    start(two, [MAC])
    t = wait_run(two).targets[0]
    assert t.state == "failed" and "did not install" in t.detail
    FakeGateways(two.core, silent={"modbus/T2"})
    start(two, [MAC_B])
    t = wait_run(two).targets[0]
    assert t.state == "failed" and "support updates over the network" in t.detail


def test_update_needs_confirmation_and_a_valid_file(two):
    gws = FakeGateways(two.core)
    assert "type the file name" in start(two, [MAC], confirm="nope").text
    assert "choose a valid firmware file" in start(two, [MAC], file="missing.fw").text
    assert "choose at least one gateway" in start(two, []).text
    assert gws.sent == [] and two.core.updater.run is None


def test_update_confirmed_by_info_without_boot_log(two):
    two.core.registry.on_info(MAC, {"fw": "v1"})          # retained info from before the update
    FakeGateways(two.core, info_only=True)
    start(two, [MAC])
    t = wait_run(two).targets[0]
    assert t.state == "done" and t.from_version == "v1"
    assert "v3" in two.get("/firmware").text
    start(two, [MAC])                                     # same file again: skipped
    assert wait_run(two).targets[0].state == "skipped"
