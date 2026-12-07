"""MQTT 旁路订阅器。

板子除了用 UDP 直连后端，还会把同一份 JSON 发布到 MQTT broker。
这个模块负责：
  1. 订阅 station/gw/state，把报文交给 app.store_sample() 入库（与 UDP 走同一条写库路径）
  2. 提供 publish_cmd()，让网页下发的命令可以经 broker 送到网关

两条链路互不影响：MQTT 断了，UDP 照常；MQTT 收到重复报文时，
数据库上的 (node, ts) 唯一约束会自动挡掉。
"""

from __future__ import annotations

import json
import os
import threading
import time
from typing import Any, Callable, Dict

import paho.mqtt.client as mqtt

BROKER = os.environ.get("MQTT_BROKER", "192.168.43.234")
PORT = int(os.environ.get("MQTT_PORT", "1883"))
TOPIC_STATE = os.environ.get("MQTT_TOPIC_STATE", "station/gw/state")
TOPIC_CMD = os.environ.get("MQTT_TOPIC_CMD", "station/gw/cmd")
CLIENT_ID = os.environ.get("MQTT_CLIENT_ID", "station-server")
ENABLED = os.environ.get("MQTT_DISABLE", "") not in ("1", "true", "yes")

_client: Any = None
_hooks: Dict[str, Any] = {}
_stats = {"connected": False, "rx": 0, "last_ts": 0.0,
          "broker": f"{BROKER}:{PORT}", "topic": TOPIC_STATE}
_lock = threading.Lock()


def _on_connect(client, userdata, flags, rc):  # noqa: ANN001
    ok = rc == 0
    _stats["connected"] = ok
    if ok:
        client.subscribe(TOPIC_STATE, qos=0)
        print(f"[MQTT] 已连接 {BROKER}:{PORT}，订阅 {TOPIC_STATE}")
    else:
        print(f"[MQTT] 连接被拒 rc={rc}")


def _on_disconnect(client, userdata, rc):  # noqa: ANN001
    _stats["connected"] = False
    print(f"[MQTT] 断开 rc={rc}，paho 会自动重连")


def _on_message(client, userdata, msg):  # noqa: ANN001
    raw = msg.payload.decode("utf-8", "ignore").strip()
    try:
        sample = json.loads(raw)
    except Exception:
        print(f"[MQTT] 非 JSON 报文，忽略：{raw[:80]!r}")
        return
    sample.setdefault("ts", time.time())
    sample.setdefault("node", "GW")
    sample["src"] = f"mqtt:{msg.topic}"
    _stats["rx"] += 1
    _stats["last_ts"] = time.time()

    store = _hooks.get("store")
    if store is None:
        return
    try:
        stored = store(sample)
    except Exception as exc:  # noqa: BLE001
        print(f"[MQTT] 入库异常：{exc}")
        return
    if stored:
        hub = _hooks.get("hub")
        if hub is not None:
            hub.broadcast_threadsafe({"type": "sample", "data": sample})
        if _stats["rx"] % 12 == 1:
            print(f"[MQTT] <- {msg.topic} {raw[:140]}")


def start(store: Callable[[Dict[str, Any]], bool], hub: Any) -> None:
    """启动订阅线程。store=写库函数，hub=WebSocket 广播器。"""
    global _client
    if not ENABLED:
        print("[MQTT] 已禁用（环境变量 MQTT_DISABLE=1）")
        return

    _hooks["store"] = store
    _hooks["hub"] = hub

    try:
        # paho-mqtt 2.x 需要显式声明回调版本；1.x 没有这个参数，退回旧写法
        client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION1, client_id=CLIENT_ID)
    except (AttributeError, TypeError):
        client = mqtt.Client(client_id=CLIENT_ID)

    client.on_connect = _on_connect
    client.on_disconnect = _on_disconnect
    client.on_message = _on_message
    client.reconnect_delay_set(min_delay=2, max_delay=30)

    _client = client
    try:
        client.connect_async(BROKER, PORT, keepalive=30)
        client.loop_start()
        print(f"[MQTT] 正在连接 {BROKER}:{PORT}（断线自动重试）")
    except Exception as exc:  # noqa: BLE001
        print(f"[MQTT] 启动失败：{exc}")


def publish_cmd(cmd: str) -> bool:
    """把命令发布到 station/gw/cmd。未连接时返回 False，调用方回退 UDP。"""
    if _client is None or not _stats["connected"]:
        return False
    try:
        info = _client.publish(TOPIC_CMD, cmd, qos=0)
        return info.rc == 0
    except Exception:  # noqa: BLE001
        return False


def status() -> Dict[str, Any]:
    with _lock:
        return dict(_stats)
