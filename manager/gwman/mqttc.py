"""MQTT side: gateway status, and commands with their replies (diag.h in the firmware).

  <prefix>/status            online / offline (retained, LWT)
  <prefix>/info              {"mac", "fw", "ip", "cfg"} (retained)
  <prefix>/stats             bus report, JSON, every stats_interval_s (retained)
  <prefix>/cmd/<name>        read, reboot, update
  <prefix>/reply/<name>      JSON answer
"""
from __future__ import annotations

import asyncio
import json
import logging
import threading
from typing import Callable

import paho.mqtt.client as mqtt

log = logging.getLogger("gwman.mqtt")


class Mqtt:
    """The callbacks get (mac, payload, prefix, live): live is False for a retained message the
    broker repeats when we subscribe, which may be left from a gateway that has moved on."""

    def __init__(self, on_status: Callable[[str, str, str, bool], None],
                 on_info: Callable[[str, dict, str, bool], None] | None = None,
                 on_stats: Callable[[str, dict, str, bool], None] | None = None):
        self.on_status = on_status              # payload "online"/"offline"
        self.on_info = on_info                  # payload: the <prefix>/info JSON
        self.on_stats = on_stats                # payload: the <prefix>/stats JSON
        self.client: mqtt.Client | None = None
        self.loop: asyncio.AbstractEventLoop | None = None
        self.prefixes: dict[str, str] = {}      # prefix -> mac; a gateway may have two (file, running)
        self.subscribed: set[str] = set()
        self.waiting: dict[str, list[asyncio.Future]] = {}   # reply topic -> futures
        self.locks: dict[str, asyncio.Lock] = {}               # one command at a time per gateway
        self.connected = False
        self.error = ""
        self.broker = ""
        self._mu = threading.Lock()

    # -- connection -----------------------------------------------------
    def start(self, loop, broker: str, port: int = 1883, user: str = "", password: str = "") -> None:
        self.stop()
        self.loop, self.broker = loop, f"{broker}:{port}"
        if not broker:
            self.error = "no MQTT broker set (Settings)"
            return
        c = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="", clean_session=True)
        if user:
            c.username_pw_set(user, password)
        c.on_connect = self._on_connect
        c.on_disconnect = self._on_disconnect
        c.on_message = self._on_message
        c.reconnect_delay_set(1, 30)
        self.client = c
        c.connect_async(broker, port, keepalive=30)
        c.loop_start()

    def stop(self) -> None:
        if self.client:
            self.client.loop_stop()
            self.client.disconnect()
            self.client = None
        self.connected = False
        self.subscribed.clear()

    def _on_connect(self, c, _u, _f, rc, _p=None):
        self.connected = not rc.is_failure
        self.error = "" if self.connected else str(rc)
        log.info("MQTT %s: %s", self.broker, "connected" if self.connected else rc)
        with self._mu:
            self.subscribed.clear()
        self._sync_subscriptions()

    def _on_disconnect(self, c, _u, _f, rc, _p=None):
        self.connected = False
        self.error = f"disconnected ({rc})"

    # -- gateways -------------------------------------------------------
    def set_prefixes(self, prefixes: dict[str, str]) -> None:
        with self._mu:
            # a prefix that now belongs to another gateway: subscribe again, so that the
            # broker repeats the retained status, info and stats for the new owner
            for p, mac in prefixes.items():
                if self.prefixes.get(p, mac) != mac:
                    self.subscribed -= {f"{p}/status", f"{p}/info", f"{p}/stats"}
            self.prefixes = dict(prefixes)
        self._sync_subscriptions()

    def _sync_subscriptions(self) -> None:
        if not (self.client and self.connected):
            return
        with self._mu:
            want = ({f"{p}/status" for p in self.prefixes} | {f"{p}/info" for p in self.prefixes}
                    | {f"{p}/stats" for p in self.prefixes}
                    | {f"{p}/reply/+" for p in self.prefixes})
            for t in want - self.subscribed:
                self.client.subscribe(t, qos=1)
            for t in self.subscribed - want:
                self.client.unsubscribe(t)
            self.subscribed = want

    def _on_message(self, _c, _u, msg):
        topic, payload = msg.topic, msg.payload.decode("utf-8", "replace")
        live = not getattr(msg, "retain", False)
        if topic.endswith("/status"):
            prefix = topic[:-len("/status")]
            mac = self.prefixes.get(prefix)
            if mac and payload in ("online", "offline"):
                self.on_status(mac, payload, prefix, live)
            return
        for end, cb in (("/info", self.on_info), ("/stats", self.on_stats)):
            if topic.endswith(end):
                prefix = topic[:-len(end)]
                mac = self.prefixes.get(prefix)
                try:
                    d = json.loads(payload)
                except ValueError:
                    return
                if mac and cb and isinstance(d, dict):
                    cb(mac, d, prefix, live)
                return
        if "/reply/" in topic and self.loop:
            self.loop.call_soon_threadsafe(self._deliver, topic, payload)

    def _deliver(self, topic: str, payload: str) -> None:
        for fut in self.waiting.pop(topic, []):
            if not fut.done():
                fut.set_result(payload)

    # -- commands -------------------------------------------------------
    async def command(self, prefix: str, name: str, payload: str, timeout: float = 5.0,
                      want_reply: bool = True) -> dict | None:
        """Send <prefix>/cmd/<name>; return the JSON on <prefix>/reply/<name>.

        The firmware answers one request at a time, so requests to one gateway
        are queued here."""
        if not (self.client and self.connected):
            raise RuntimeError(self.error or "MQTT not connected")
        lock = self.locks.setdefault(prefix, asyncio.Lock())
        async with lock:
            fut = None
            if want_reply:
                fut = asyncio.get_running_loop().create_future()
                self.waiting.setdefault(f"{prefix}/reply/{name}", []).append(fut)
            self.client.publish(f"{prefix}/cmd/{name}", payload, qos=1, retain=False)
            if not fut:
                return None
            try:
                raw = await asyncio.wait_for(fut, timeout)
            except asyncio.TimeoutError:
                return {"result": "no answer", "error": f"no reply within {timeout:g} s"}
            try:
                return json.loads(raw)
            except ValueError:
                return {"result": "bad answer", "raw": raw}
