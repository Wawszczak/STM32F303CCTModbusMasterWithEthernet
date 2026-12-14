#!/usr/bin/env python3
"""Hardware-in-the-loop tests for the Modbus/Ethernet gateway.

  hil.py detect                 what is connected (ST-LINK, USB-UART, capture NICs, tools)
  hil.py analyze <pcap> [--mac] wire-level report of an existing capture
  hil.py run [scenarios...]     flash/reset the board and test it for real

Scenarios: boot (flash + boot to MQTT), resets[:N], watchdog, soak[:MIN],
lwt (a late "offline" on <prefix>/status is answered with "online"). Default: boot.
Settings live in tools/hil/config.json (copy config.example.json; it is git-ignored).
Results go to tools/hil/results/<timestamp>/ (git-ignored): uart.log, capture.pcapng,
pcap_summary.txt, report.txt.
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import shutil
import sys
import traceback

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, HERE)

from hillib import capture, pcap, scenarios, stlink, uart  # noqa: E402

DEFAULT_ELF = os.path.join(REPO, "ModbusMasterWithEthernet", "Debug", "ModbusMasterWithEthernet.elf")
DEFAULTS = {
    "programmer_cli": "",          # empty = auto-detect STM32CubeProgrammer
    "stlink_serial": "",           # empty = the only connected probe
    "connect_mode": "UR",          # UR needs ST-LINK NRST wired; falls back to NORMAL
    "uart_port": "auto",           # e.g. "COM9"
    "uart_baud": 115200,
    "capture_interface": "Ethernet",  # adapter on the switch mirror port
    "device_mac": "",              # empty = read the STM32 UID over SWD
    "mqtt_broker": "",             # broker IP/host reachable from the laptop (Wi-Fi is fine); empty = skip
    "mqtt_port": 1883,
    "mqtt_prefix": "",             # empty = firmware default stm32/<MAC>
    "elf": DEFAULT_ELF,
    "expect_tftp": True,
    "device_subnet": "",           # e.g. "192.0.2.0/26": DHCP lease must fall inside; empty = no check
}


def load_config(path: str) -> dict:
    cfg = dict(DEFAULTS)
    if os.path.isfile(path):
        with open(path, encoding="utf-8-sig") as f:   # tolerate the BOM PowerShell/Notepad write
            cfg.update({k: v for k, v in json.load(f).items() if not k.startswith("_")})
    return cfg


# ------------------------------------------------------------------ detect
def cmd_detect(cfg: dict, _args) -> int:
    ok = True
    print("== STM32CubeProgrammer")
    try:
        cli = stlink.find_cli(cfg["programmer_cli"] or None)
        print(f"   {cli}")
        probes = stlink.StLink(cli).probes()
        if probes:
            for p in probes:
                print(f"   ST-LINK SN {p.serial}  {p.description}")
        else:
            ok = False
            print("   no ST-LINK connected")
    except stlink.StLinkError as e:
        ok = False
        print(f"   {e}")

    print("== Serial ports (USB-UART candidates)")
    cands = uart.candidate_ports()
    for dev, desc in cands:
        print(f"   {dev}: {desc}")
    if not cands:
        print("   none -- plug in the USB-UART adapter (USART2: PA2 TX -> adapter RX, GND)")
    try:
        print(f"   debug UART -> {uart.resolve_port(cfg['uart_port'])}")
    except RuntimeError as e:
        ok = False
        print(f"   {e}")

    print("== Capture")
    try:
        dev = capture.resolve_interface(cfg["capture_interface"])
        print(f"   '{cfg['capture_interface']}' -> {dev}")
    except RuntimeError as e:
        ok = False
        print(f"   {e}")
    try:
        import subprocess
        out = subprocess.run(["powershell", "-NoProfile", "-Command",
                              f"(Get-NetAdapter -Name '{cfg['capture_interface']}').Status"],
                             capture_output=True, text=True).stdout.strip()
        print(f"   link status: {out or '?'}")
        if out and out != "Up":
            ok = False
    except OSError:
        pass

    print("== Firmware")
    print(f"   {cfg['elf']}  {'present' if os.path.isfile(cfg['elf']) else 'MISSING (run tools/build.ps1)'}")
    print("== MQTT")
    print(f"   broker: {cfg['mqtt_broker'] or '(not set -- broker checks skipped)'}")
    print("\nREADY" if ok else "\nNOT READY")
    return 0 if ok else 1


# ------------------------------------------------------------------ analyze
def cmd_analyze(cfg: dict, args) -> int:
    r = pcap.analyze(args.pcap, args.mac or cfg["device_mac"] or None)
    print("\n".join(r.summary()))
    if args.verbose:
        for t, typ, d in r.dhcp:
            print(f"   {t:9.3f}  DHCP {typ} {d}")
        for topic, val in sorted(r.mqtt_topics.items()):
            print(f"   {topic} = {val}")
    return 0 if r.mac else 1


# ------------------------------------------------------------------ run
def parse_scenarios(items: list[str]) -> list[tuple[str, str | None]]:
    out = []
    for it in items or ["boot"]:
        name, _, arg = it.partition(":")
        if name not in ("boot", "resets", "watchdog", "soak", "lwt"):
            raise SystemExit(f"unknown scenario '{name}'")
        out.append((name, arg or None))
    return out


def cmd_run(cfg: dict, args) -> int:
    plan = parse_scenarios(args.scenarios)
    report_lines: list[str] = []

    def log(msg: str = "") -> None:
        print(msg, flush=True)
        report_lines.append(msg)

    elf = None if args.no_flash else os.path.abspath(args.elf or cfg["elf"])
    if elf and not os.path.isfile(elf):
        print(f"firmware not found: {elf} (run tools/build.ps1 or pass --no-flash)")
        return 2
    # preflight: fail fast, before anything is written
    st = stlink.StLink(stlink.find_cli(cfg["programmer_cli"] or None), cfg["stlink_serial"],
                       cfg["connect_mode"], log=log)
    mac = (args.mac or cfg["device_mac"] or "").lower()
    if not mac:
        mac = st.device_mac()
    port = uart.resolve_port(cfg["uart_port"])

    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    outdir = os.path.join(HERE, "results", stamp)
    os.makedirs(outdir, exist_ok=True)
    if elf:
        shutil.copy2(elf, os.path.join(outdir, os.path.basename(elf)))
    log(f"HIL run {stamp}  device MAC {mac}  scenarios {' '.join(n + (':' + a if a else '') for n, a in plan)}")

    ulog = uart.UartLog(port, cfg["uart_baud"], os.path.join(outdir, "uart.log"))
    cap = None
    mq = None
    sess = None
    rc = 1
    try:
        if not args.no_capture:
            bpf = f"ether host {mac} or arp or (udp port 67 or udp port 68)"
            cap = capture.Capture(cfg["capture_interface"], os.path.join(outdir, "capture.pcapng"), bpf)
        if cfg["mqtt_broker"]:
            prefix = cfg["mqtt_prefix"] or "stm32/" + mac.replace(":", "").upper()
            mq = scenarios_mqtt(cfg, prefix, log)
        sess = scenarios.Session(cfg, outdir, st, ulog, mq, log=log)
        for name, arg in plan:
            log(f"\n-- {name}{':' + arg if arg else ''}")
            if name == "boot":
                scenarios.boot(sess, elf)
                elf = None                      # flash only once per run
            elif name == "resets":
                scenarios.reset_loop(sess, int(arg or 5))
            elif name == "watchdog":
                scenarios.watchdog(sess)
            elif name == "soak":
                scenarios.soak(sess, float(arg or 10))
            elif name == "lwt":
                scenarios.lwt(sess)
        if cap:
            cap.stop()
            log("\n-- wire (mirror port)")
            sess.pcap_checks(cap.outfile, mac)
            cap = None
        rc = 0 if sess.ok else 1
    except KeyboardInterrupt:
        log("interrupted")
    except Exception as e:                       # report and keep the artefacts
        log(f"ERROR: {e}")
        with open(os.path.join(outdir, "traceback.txt"), "w", encoding="utf-8") as f:
            traceback.print_exc(file=f)
    finally:
        if cap:
            cap.stop()
        if mq:
            with open(os.path.join(outdir, "mqtt.log"), "w", encoding="utf-8") as f:
                for t, topic, payload, retained in mq.since(0):
                    f.write(f"{t:9.3f}  {'R ' if retained else '  '}{topic} = {payload}\n")
            mq.close()
        ulog.close()

    if sess:
        log("\n-- notes")
        for n in sess.notes:
            log(f"   {n}")
        passed = sum(1 for c in sess.checks if c[1])
        log(f"\nRESULT: {'PASS' if rc == 0 else 'FAIL'}  ({passed}/{len(sess.checks)} checks)  -> {outdir}")
    with open(os.path.join(outdir, "report.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join(report_lines) + "\n")
    return rc


def scenarios_mqtt(cfg: dict, prefix: str, log):
    from hillib.mqttwatch import MqttWatch
    log(f"MQTT watch {cfg['mqtt_broker']}:{cfg['mqtt_port']} {prefix}/#")
    return MqttWatch(cfg["mqtt_broker"], int(cfg["mqtt_port"]), prefix)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--config", default=os.path.join(HERE, "config.json"))
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("detect")
    a = sub.add_parser("analyze")
    a.add_argument("pcap")
    a.add_argument("--mac")
    a.add_argument("-v", "--verbose", action="store_true")
    r = sub.add_parser("run")
    r.add_argument("scenarios", nargs="*", help="boot | resets[:N] | watchdog | soak[:MIN] | lwt")
    r.add_argument("--no-flash", action="store_true", help="reset only, keep the firmware on the board")
    r.add_argument("--no-capture", action="store_true")
    r.add_argument("--elf")
    r.add_argument("--mac")
    args = ap.parse_args()
    cfg = load_config(args.config)
    try:
        return {"detect": cmd_detect, "analyze": cmd_analyze, "run": cmd_run}[args.cmd](cfg, args)
    except (stlink.StLinkError, RuntimeError, OSError) as e:
        lines = [l for l in str(e).splitlines() if l.strip() and not l.strip().startswith("---")]
        print("ERROR: " + "\n       ".join(l.strip() for l in lines[:1] + [l for l in lines if "Error" in l][:2]))
        print("Run 'tools\\hil.ps1 detect' to see what is missing.")
        return 2


if __name__ == "__main__":
    sys.exit(main())
