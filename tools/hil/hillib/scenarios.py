"""HIL scenarios. Each returns nothing and records checks on the Session."""
from __future__ import annotations

import ipaddress
import json
import os
import statistics
import time

from .pcap import analyze

# Boot milestones in the debug UART log: (name, regex, timeout from previous milestone, s)
BOOT_MILESTONES = [
    ("boot banner",    r"^\[BOOT\] RST:",                 5),
    ("KSZ8851 found",  r"^\[KSZ\] CIDER=0x887",          5),
    ("SPI clock",      r"^\[KSZ\] SPI clock (\d+) Hz",    5),
    ("DHCP bound",     r"^\[NET\] DHCP bound",            40),
    ("config loaded",  r"^\[CFG\] Loaded",                30),
    ("Modbus polling", r"^\[MB\] polling",                  5),
    ("MQTT connected", r"^\[MQTT\] Connected",            20),
]
def reset_flags(boot_line: str) -> set[str]:
    """'[BOOT] RST: POR PIN' -> {'POR', 'PIN'}"""
    return set(boot_line.split("RST:", 1)[-1].split())


FATAL = r"FAILED|\[ASSERT\]|\[OVERFLOW\]|HardFault|Halting|resetting"


class Session:
    def __init__(self, cfg: dict, outdir: str, stlink, uart, mqtt=None, log=print):
        self.cfg, self.outdir, self.st, self.uart, self.mqtt, self.log = cfg, outdir, stlink, uart, mqtt, log
        self.checks: list[tuple[str, bool, str]] = []
        self.notes: list[str] = []

    def check(self, name: str, ok: bool, detail: str = "") -> bool:
        self.checks.append((name, ok, detail))
        self.log(f"  {'PASS' if ok else 'FAIL'}  {name}" + (f"  ({detail})" if detail else ""))
        return ok

    @property
    def ok(self) -> bool:
        return all(c[1] for c in self.checks)

    # ------------------------------------------------------------ helpers
    def wait_boot(self, since: int, label: str = "") -> dict[str, float]:
        """Follow the boot milestones; returns {milestone: t}."""
        times: dict[str, float] = {}
        idx = since
        for name, rx, tmo in BOOT_MILESTONES:
            hit = self.uart.wait_for(rx, tmo, since=idx)
            if not hit:
                self.check(f"{label}{name}", False, f"not seen within {tmo} s")
                return times
            t, line, m = hit
            times[name] = t
            idx = self.uart.lines.index((t, line)) + 1
            if name == "SPI clock":
                note = f"SPI clock {int(m.group(1)) / 1e6:.1f} MHz"
                if note not in self.notes:
                    self.notes.append(note)
        t0 = times.get("boot banner", 0.0)
        self.check(f"{label}boot to MQTT connected", True,
                   ", ".join(f"{k} +{v - t0:.2f}s" for k, v in times.items()))
        return times

    def no_fatal(self, since: int) -> None:
        bad = self.uart.grep(FATAL, since)
        self.check("no assert / overflow / self-reset messages", not bad,
                   "; ".join(l for _, l in bad[:3]))

    def mqtt_checks(self, since: int) -> None:
        if not self.mqtt:
            if "MQTT watch skipped (mqtt_broker not set)" not in self.notes:
                self.notes.append("MQTT watch skipped (mqtt_broker not set)")
            return
        st = self.mqtt.wait_for("/status", "online", 20, since=since)
        self.check("broker sees <prefix>/status = online", st is not None)
        info = self.mqtt.wait_for("/info", None, 20, since=since)
        try:
            ok = info is not None and "mac" in json.loads(info[2]) and "fw" in json.loads(info[2])
        except ValueError:
            ok = False
        self.check("broker sees <prefix>/info (JSON with mac, fw)", ok, info[2] if info else "")
        val = self.mqtt.wait_for(None, None, 30, since=since)
        self.check("value published (<prefix>/<slave>/<table>/<reg>)", val is not None,
                   f"{val[1]} = {val[2]}" if val else "no value topic within 30 s")

    def pcap_checks(self, pcap: str, mac: str | None) -> None:
        r = analyze(pcap, mac)
        with open(os.path.join(self.outdir, "pcap_summary.txt"), "w", encoding="utf-8") as f:
            f.write("\n".join(r.summary()) + "\n")
        for line in r.summary():
            self.log("    " + line)
        self.check("pcap: DHCP bound", r.dhcp_bound_s is not None,
                   f"{r.dhcp_bound_s:.2f} s, {r.discovers} DISCOVER" if r.dhcp_bound_s is not None else "")
        if self.cfg.get("device_subnet") and r.ip:
            net = ipaddress.ip_network(self.cfg["device_subnet"], strict=False)
            self.check(f"pcap: DHCP lease inside {net}", ipaddress.ip_address(r.ip) in net, r.ip)
        if self.cfg.get("expect_tftp", True):
            self.check("pcap: config fetched by TFTP", any(op == "RRQ" for _, op, _ in r.tftp) and r.tftp_errors == 0,
                       next((d for _, op, d in r.tftp if op == "RRQ"), "no RRQ"))
        self.check("pcap: MQTT CONNACK accepted", r.mqtt_connack_rc == "0", f"rc={r.mqtt_connack_rc}")
        if r.arp_requests_for_us:
            mx = max(r.arp_reply_ms) if r.arp_reply_ms else None
            self.check("pcap: ARP requests for us answered (< 50 ms)",
                       r.arp_replies == r.arp_requests_for_us and mx is not None and mx < 50,
                       f"{r.arp_replies}/{r.arp_requests_for_us}, max {mx:.1f} ms" if mx is not None
                       else f"{r.arp_replies}/{r.arp_requests_for_us}")
        self.check("pcap: no TCP retransmissions from device", r.tcp_retransmissions == 0,
                   f"{r.tcp_retransmissions}")
        with open(os.path.join(self.outdir, "pcap_report.json"), "w", encoding="utf-8") as f:
            json.dump(r.__dict__, f, indent=1, default=str)


# ---------------------------------------------------------------- scenarios
def boot(s: Session, flash_elf: str | None, settle_s: float = 10) -> None:
    """Flash (optional) + reset, follow boot to MQTT, check broker and wire."""
    mark, mq = s.uart.mark(), (s.mqtt.mark() if s.mqtt else 0)
    if flash_elf:
        s.uart.note(f"flash {os.path.basename(flash_elf)}")
        t = time.monotonic()
        s.st.flash(flash_elf)
        s.check("flash + verify", True, f"{time.monotonic() - t:.1f} s, connect mode {s.st.mode}")
    else:
        s.uart.note("reset")
        s.st.reset()
    s.wait_boot(mark)
    s.mqtt_checks(mq)
    time.sleep(settle_s)
    s.no_fatal(mark)


def reset_loop(s: Session, count: int) -> None:
    """Reset N times; every boot must reach MQTT. Reports boot-time spread."""
    durations = []
    for i in range(count):
        mark = s.uart.mark()
        s.uart.note(f"reset {i + 1}/{count}")
        s.st.reset()
        times = s.wait_boot(mark, label=f"#{i + 1} ")
        if "MQTT connected" in times:
            durations.append(times["MQTT connected"] - times["boot banner"])
    if durations:
        s.notes.append(f"boot->MQTT over {len(durations)} resets: min {min(durations):.2f} s, "
                       f"median {statistics.median(durations):.2f} s, max {max(durations):.2f} s")
    s.check(f"{count} resets reached MQTT", len(durations) == count, f"{len(durations)}/{count}")


def watchdog(s: Session) -> None:
    """Halt the core over SWD so PB5 stops toggling and no task refreshes the IWDG.
    Step 1: IWDG running -> expect an IWDG reset after ~0.4 s.
    Step 2: IWDG frozen in debug halt -> only the SP706 is left; expect a reset-pin
    reset after ~1.6 s. Each time the firmware must come back up by itself."""
    for freeze, cause, window in ((False, "IWDG", (0.2, 1.2)), (True, "PIN", (1.0, 2.5))):
        who = "SP706" if freeze else "IWDG"
        mark = s.uart.mark()
        s.uart.note(f"halt core, IWDG {'frozen' if freeze else 'running'} ({who} test)")
        t = s.uart.now()
        s.st.halt(freeze_iwdg=freeze)
        hit = s.uart.wait_for(r"^\[BOOT\] RST:", 6, since=mark)
        if not s.check(f"{who} resets a halted MCU", hit is not None,
                       f"after {hit[0] - t:.2f} s: {hit[1]}" if hit else "no reboot within 6 s"):
            s.notes.append(f"{who}: no reboot -- the CLI may resume the core on disconnect"
                           + (", or WDI is not wired to PB5" if freeze else ""))
            s.st.reset()
            s.wait_boot(s.uart.mark(), label=f"recovery after {who}: ")
            continue
        # the halt command itself takes a while; the delay is only an upper bound
        flags = reset_flags(hit[1])
        # an internal reset (IWDG, software) also drives NRST, so PIN accompanies IWDG;
        # the SP706 is the only source here that gives PIN *without* IWDG
        ok = "IWDG" in flags if cause == "IWDG" else ("PIN" in flags and "IWDG" not in flags)
        s.check(f"{who}: reset cause {'IWDG' if cause == 'IWDG' else 'PIN only'}", ok, hit[1])
        s.notes.append(f"{who}: reboot seen {hit[0] - t:.2f} s after the halt command was issued "
                       f"(expected window {window[0]}-{window[1]} s plus CLI latency)")
        s.wait_boot(s.uart.lines.index((hit[0], hit[1])), label=f"after {who}: ")


def lwt(s: Session) -> None:
    """A late LWT of another device on the same prefix: the broker sets the
    retained <prefix>/status to "offline" while we are connected. The firmware
    must answer with "online" at once (it subscribes to its own status topic)."""
    if not s.mqtt:
        s.notes.append("lwt skipped (mqtt_broker not set)")
        return
    topic = s.mqtt.prefix + "/status"
    mq = s.mqtt.mark()
    s.uart.note(f"publish retained 'offline' to {topic}")
    s.mqtt.publish(topic, "offline", retain=True)
    back = s.mqtt.wait_for("/status", "online", 5, since=mq)
    s.check("late 'offline' answered with 'online'", back is not None,
            f"after {back[0] - s.mqtt.since(mq)[0][0]:.2f} s" if back else "no 'online' within 5 s")
    if back is None:                            # do not leave openHAB showing it offline
        s.mqtt.publish(topic, "online", retain=True)


def soak(s: Session, minutes: float) -> None:
    """Leave it running: no reboot, MQTT stays up, values keep coming."""
    mark, mq = s.uart.mark(), (s.mqtt.mark() if s.mqtt else 0)
    s.uart.note(f"soak {minutes} min")
    end = time.monotonic() + minutes * 60
    while time.monotonic() < end:
        time.sleep(min(30, max(0.0, end - time.monotonic())))
    reboots = s.uart.grep(r"^\[BOOT\]", mark)
    s.check("no reboot during soak", not reboots, f"{len(reboots)} reboots")
    s.check("no MQTT disconnect", not s.uart.grep(r"^\[MQTT\] Disconnected", mark))
    for name, rx in [("Modbus timeouts", r"^\[MB\] Slave \d+ timeout"), ("Modbus exceptions", r"^\[MB\] Slave \d+ exception"),
                     ("KSZ SPI errors", r"^\[KSZ\] SPI error"), ("MQTT resends", r"^\[MQTT\] PUB .* resend")]:
        n = len(s.uart.grep(rx, mark))
        s.notes.append(f"{name}: {n} in {minutes} min")
    # firmware prints "[MB] Stats <n> s: N polls/s (ok A, timeout B, uart err C, bad D), slots missed E"
    import re as _re
    tot = [0, 0, 0, 0, 0]
    rates = []
    for _, l in s.uart.grep(r"^\[MB\] Stats \d+ s:", mark):
        m = _re.search(r"(\d+) polls/s \(ok (\d+), timeout (\d+), uart err (\d+), bad (\d+)\), slots missed (\d+)", l)
        if m:
            rates.append(int(m.group(1)))
            for i in range(5):
                tot[i] += int(m.group(i + 2))
    stack = [int(m.group(1)) for _, l in s.uart.grep(r"^\[MB\] Stats \d+ s:", mark)
             for m in [_re.search(r"stack free (\d+) B", l)] if m]
    if stack:
        # high-water mark since boot: the last line holds the lowest value
        s.notes.append(f"Modbus task stack free (lowest since boot): {stack[-1]} B")
        s.check("Modbus task stack keeps >= 256 B free", stack[-1] >= 256, f"{stack[-1]} B")
    if rates:
        polls = tot[0] + tot[1] + tot[2] + tot[3]
        s.notes.append(f"Modbus: {min(rates)}-{max(rates)} polls/s, ok {tot[0]}, timeout {tot[1]}, "
                       f"uart err {tot[2]}, bad {tot[3]}, slots missed {tot[4]}")
        s.check("Modbus replies OK (>= 99 %)", polls > 0 and tot[0] >= 0.99 * polls,
                f"{tot[0]}/{polls}")
        s.check("bus keeps up with the configured rates", tot[4] == 0, f"{tot[4]} slots missed")
    if s.mqtt:
        # values are published on change only: static inputs legitimately send nothing
        msgs = [m for m in s.mqtt.since(mq) if not m[1].endswith("/status")]
        s.notes.append(f"MQTT values received: {len(msgs)} ({len(msgs) / (minutes * 60):.1f}/s), "
                       f"{len({m[1] for m in msgs})} distinct topics (on change only)")
    s.no_fatal(mark)
