"""Subscribe to the device's topics on the real broker (over the laptop's Wi-Fi,
routed to the IoT subnet) and record what arrives."""
from __future__ import annotations

import threading
import time

import paho.mqtt.client as mqtt


class MqttWatch:
    def __init__(self, host: str, port: int, prefix: str):
        self.prefix = prefix.rstrip("/")
        self.t0 = time.monotonic()
        self.msgs: list[tuple[float, str, str, bool]] = []   # (t, topic, payload, retained)
        self.cond = threading.Condition()
        self.connected = threading.Event()
        self.c = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2,
                             client_id=f"hil-{int(time.time())}", clean_session=True)
        self.c.on_connect = self._on_connect
        self.c.on_message = self._on_message
        self.c.connect(host, port, keepalive=30)
        self.c.loop_start()
        if not self.connected.wait(10):
            raise RuntimeError(f"MQTT: no CONNACK from {host}:{port} within 10 s")

    def _on_connect(self, client, userdata, flags, rc, props=None):
        if rc == 0:
            client.subscribe(self.prefix + "/#", qos=1)
            self.connected.set()

    def _on_message(self, client, userdata, msg):
        with self.cond:
            self.msgs.append((time.monotonic() - self.t0, msg.topic,
                              msg.payload.decode("utf-8", errors="replace"), bool(msg.retain)))
            self.cond.notify_all()

    def mark(self) -> int:
        with self.cond:
            return len(self.msgs)

    def wait_for(self, topic_suffix: str | None, payload: str | None, timeout: float,
                 since: int = 0, live_only: bool = True):
        """First message after `since` whose topic ends with topic_suffix (None = any value
        topic, i.e. not .../status) and payload equals `payload` (None = any)."""
        deadline = time.monotonic() + timeout
        idx = since
        with self.cond:
            while True:
                while idx < len(self.msgs):
                    m = self.msgs[idx]
                    idx += 1
                    t, topic, pl, retained = m
                    if live_only and retained:
                        continue
                    if topic_suffix is None and topic.endswith("/status"):
                        continue
                    if topic_suffix is not None and not topic.endswith(topic_suffix):
                        continue
                    if payload is not None and pl != payload:
                        continue
                    return m
                left = deadline - time.monotonic()
                if left <= 0:
                    return None
                self.cond.wait(left)

    def publish(self, topic: str, payload: str, retain: bool = False) -> None:
        self.c.publish(topic, payload, qos=1, retain=retain).wait_for_publish(5)

    def since(self, idx: int):
        with self.cond:
            return list(self.msgs[idx:])

    def close(self):
        self.c.loop_stop()
        self.c.disconnect()
