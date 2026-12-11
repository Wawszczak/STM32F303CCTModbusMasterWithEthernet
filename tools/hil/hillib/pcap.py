"""Offline analysis of a mirror-port capture with tshark: what the device did on
the wire (DHCP, ARP, TFTP, MQTT), with timings. Works on any pcap/pcapng."""
from __future__ import annotations

import subprocess
from dataclasses import dataclass, field

from .capture import tool

DHCP_TYPES = {1: "DISCOVER", 2: "OFFER", 3: "REQUEST", 4: "DECLINE", 5: "ACK", 6: "NAK", 7: "RELEASE", 8: "INFORM"}
MQTT_TYPES = {1: "CONNECT", 2: "CONNACK", 3: "PUBLISH", 4: "PUBACK", 8: "SUBSCRIBE", 9: "SUBACK",
              12: "PINGREQ", 13: "PINGRESP", 14: "DISCONNECT"}


def tshark(pcap: str, display_filter: str, fields: list[str], prefs: list[str] = ()) -> list[list[str]]:
    cmd = [tool("tshark.exe"), "-r", pcap, "-Y", display_filter, "-T", "fields",
           "-E", "separator=\t", "-E", "aggregator=|", "-E", "occurrence=a"]
    for p in prefs:
        cmd += ["-o", p]
    for f in fields:
        cmd += ["-e", f]
    p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if p.returncode != 0:
        raise RuntimeError(f"tshark failed: {p.stderr.strip()}")
    rows = []
    for line in p.stdout.splitlines():
        cols = line.split("\t")
        rows.append(cols + [""] * (len(fields) - len(cols)))
    return rows


@dataclass
class Report:
    mac: str | None = None
    ip: str | None = None
    dhcp: list[tuple[float, str, str]] = field(default_factory=list)     # (t, type, detail)
    dhcp_bound_s: float | None = None          # first DISCOVER -> ACK
    discovers: int = 0
    declines: int = 0
    opt66: str = ""
    opt67: str = ""
    arp_probes: int = 0
    arp_announce: int = 0
    arp_requests_for_us: int = 0
    arp_replies: int = 0
    arp_reply_ms: list[float] = field(default_factory=list)
    tftp: list[tuple[float, str, str]] = field(default_factory=list)     # (t, op, detail)
    tftp_errors: int = 0
    mqtt_connect_t: float | None = None
    mqtt_connack_rc: str | None = None
    mqtt_publishes: int = 0
    mqtt_topics: dict[str, str] = field(default_factory=dict)            # topic -> last payload
    tcp_retransmissions: int = 0
    tcp_resets: int = 0
    first_t: float | None = None

    def summary(self) -> list[str]:
        s = [f"device MAC {self.mac or '?'}  IP {self.ip or '?'}"]
        if self.dhcp_bound_s is not None:
            s.append(f"DHCP: bound {self.dhcp_bound_s:.3f} s after first DISCOVER "
                     f"({self.discovers} DISCOVER, {self.declines} DECLINE), opt66={self.opt66 or '-'} opt67={self.opt67 or '-'}")
        else:
            s.append(f"DHCP: not bound ({self.discovers} DISCOVER)")
        s.append(f"ARP: {self.arp_probes} probes, {self.arp_announce} announcements, "
                 f"{self.arp_replies}/{self.arp_requests_for_us} requests for us answered"
                 + (f", reply avg {sum(self.arp_reply_ms)/len(self.arp_reply_ms):.2f} ms max {max(self.arp_reply_ms):.2f} ms"
                    if self.arp_reply_ms else ""))
        if self.tftp:
            s.append("TFTP: " + "; ".join(f"{op} {d}" for _, op, d in self.tftp[:4])
                     + (f" ... ({len(self.tftp)} packets)" if len(self.tftp) > 4 else "")
                     + (f", {self.tftp_errors} ERROR" if self.tftp_errors else ""))
        else:
            s.append("TFTP: none")
        if self.mqtt_connect_t is not None:
            s.append(f"MQTT: CONNECT at {self.mqtt_connect_t:.3f} s, CONNACK rc={self.mqtt_connack_rc}, "
                     f"{self.mqtt_publishes} PUBLISH, {len(self.mqtt_topics)} topics")
        else:
            s.append("MQTT: no CONNECT seen")
        s.append(f"TCP from device: {self.tcp_retransmissions} retransmissions, {self.tcp_resets} RST")
        return s


def _f(x: str) -> float:
    return float(x) if x else 0.0


def detect_mac(pcap: str) -> str | None:
    """First DHCP client with a locally administered MAC (the firmware uses 02:xx...)."""
    for t, mac in tshark(pcap, "dhcp.option.dhcp == 1", ["frame.time_relative", "dhcp.hw.mac_addr"]):
        if mac and int(mac.split(":")[0], 16) & 0x02:
            return mac.lower()
    return None


def analyze(pcap: str, mac: str | None = None) -> Report:
    r = Report(mac=(mac or detect_mac(pcap) or None))
    if not r.mac:
        return r

    # ---- DHCP (client side by chaddr, so OFFER/ACK broadcasts count too)
    rows = tshark(pcap, f"dhcp.hw.mac_addr == {r.mac}",
                  ["frame.time_relative", "dhcp.option.dhcp", "dhcp.ip.your",
                   "dhcp.option.tftp_server_name", "dhcp.option.bootfile_name"])
    first_disc = None
    for t, typ, yi, o66, o67 in rows:
        t = _f(t)
        name = DHCP_TYPES.get(int(typ or 0), typ)
        r.dhcp.append((t, name, yi if yi and yi != "0.0.0.0" else ""))
        if name == "DISCOVER":
            r.discovers += 1
            first_disc = t if first_disc is None else first_disc
        if name == "DECLINE":
            r.declines += 1
        if name in ("OFFER", "ACK"):
            r.opt66 = o66 or r.opt66
            r.opt67 = o67 or r.opt67
        if name == "ACK" and r.dhcp_bound_s is None and first_disc is not None:
            r.dhcp_bound_s = t - first_disc
            r.ip = yi
    r.first_t = first_disc

    # ---- ARP
    rows = tshark(pcap, "arp", ["frame.time_relative", "arp.opcode", "arp.src.hw_mac",
                                "arp.src.proto_ipv4", "arp.dst.proto_ipv4"])
    pending: dict[str, float] = {}
    for t, op, smac, sip, dip in rows:
        t = _f(t)
        smac = smac.lower()
        if smac == r.mac and op == "1":
            if sip == "0.0.0.0":
                r.arp_probes += 1
            elif sip == dip:
                r.arp_announce += 1
        elif r.ip and op == "1" and dip == r.ip and smac != r.mac:
            r.arp_requests_for_us += 1
            pending[sip] = t
        elif r.ip and op == "2" and smac == r.mac and dip in pending:
            r.arp_replies += 1
            r.arp_reply_ms.append((t - pending.pop(dip)) * 1000)

    if not r.ip:
        return r

    # ---- TFTP
    rows = tshark(pcap, f"tftp && ip.addr == {r.ip}",
                  ["frame.time_relative", "ip.src", "tftp.opcode", "tftp.source_file", "tftp.block", "tftp.error.message"])
    ops = {"1": "RRQ", "2": "WRQ", "3": "DATA", "4": "ACK", "5": "ERROR", "6": "OACK"}
    for t, src, op, fn, blk, err in rows:
        name = ops.get(op, op)
        detail = fn or (f"block {blk}" if blk else "") or err
        r.tftp.append((_f(t), name, detail))
        if name == "ERROR":
            r.tftp_errors += 1

    # ---- MQTT (device <-> broker)
    rows = tshark(pcap, f"mqtt && ip.addr == {r.ip}",
                  ["frame.time_relative", "ip.src", "mqtt.msgtype", "mqtt.conack.val", "mqtt.topic", "mqtt.msg"],
                  prefs=["mqtt.show_msg_as_text:TRUE",                # reordered mirror frames
                         "tcp.analyze_sequence_numbers:FALSE", "tcp.desegment_tcp_streams:FALSE"])
    for t, src, types, rc, topics, msgs in rows:
        tl = types.split("|")
        topl = topics.split("|") if topics else []
        msgl = msgs.split("|") if msgs else []
        for i, typ in enumerate(tl):
            name = MQTT_TYPES.get(int(typ or 0), typ)
            if name == "CONNECT" and src == r.ip and r.mqtt_connect_t is None:
                r.mqtt_connect_t = _f(t)
            elif name == "CONNACK" and src != r.ip and rc:
                r.mqtt_connack_rc = rc.split("|")[0]
        if src == r.ip:
            for k, topic in enumerate(topl):
                r.mqtt_publishes += 1
                r.mqtt_topics[topic] = msgl[k] if k < len(msgl) else ""

    # ---- CONNACK straight from the bytes. A switch mirror port can deliver the
    # device's own frames a few ms late, so the capture may show CONNACK before
    # CONNECT; the MQTT dissector then cannot decode it (it needs CONNECT first).
    if r.mqtt_connack_rc is None:
        for (pl,) in tshark(pcap, f"ip.dst == {r.ip} && tcp.srcport == 1883 && tcp.len >= 4", ["tcp.payload"]):
            b = pl.replace(":", "")
            if b.startswith("2002") and len(b) >= 8:
                r.mqtt_connack_rc = str(int(b[6:8], 16))
                break

    # ---- TCP health from the device. tshark's retransmission analysis is fooled
    # by the mirror's reordering ("spurious retransmission"), so count only a data
    # segment the device really sent twice (same stream, sequence number, length).
    seen: set[tuple[str, str, str]] = set()
    for stream, seq, ln, rst in tshark(pcap, f"ip.src == {r.ip} && tcp",
                                       ["tcp.stream", "tcp.seq_raw", "tcp.len", "tcp.flags.reset"]):
        if ln and ln != "0":
            key = (stream, seq, ln)
            if key in seen:
                r.tcp_retransmissions += 1
            seen.add(key)
        r.tcp_resets += 1 if rst in ("1", "True") else 0
    return r
