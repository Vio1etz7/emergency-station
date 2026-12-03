#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""模拟网关上报，用于没有板子的联调（开发用，不属于交付物）。

用法：
  python sim_gateway.py --server 192.168.43.234 --port 9000
命令（交互）：
  t 35      设定温度
  h 80      设定湿度
  l 10      设定光照
  box 1     物资告警 / box 0 恢复正常
  stop      停止上报（用来测“节点离线”）
  quit      退出
"""
from __future__ import annotations

import argparse
import json
import random
import socket
import time

STATE = {"temp": 24.2, "humi": 49.0, "lux": 199.0, "box": "正常", "on": True, "nodes": 3}


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=9000)
    ap.add_argument("--period", type=float, default=1.0)
    a = ap.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    print(f"[SIM] 发送到 {a.server}:{a.port}，输入 t/h/l/box/stop/quit")

    import threading

    def repl() -> None:
        while True:
            try:
                line = input().strip()
            except (EOFError, KeyboardInterrupt):
                return
            parts = line.split()
            if not parts:
                continue
            if parts[0] == "quit":
                print("[SIM] bye")
                raise SystemExit(0)
            if parts[0] == "stop":
                STATE["on"] = False
                print("[SIM] 已停止上报")
                continue
            if parts[0] in ("t", "h", "l", "box") and len(parts) > 1:
                if parts[0] == "t":
                    STATE["temp"] = float(parts[1])
                elif parts[0] == "h":
                    STATE["humi"] = float(parts[1])
                elif parts[0] == "l":
                    STATE["lux"] = float(parts[1])
                else:
                    STATE["box"] = "告警" if parts[1] == "1" else "正常"
                print(f"[SIM] 当前 {STATE}")

    threading.Thread(target=repl, daemon=True).start()

    seq = 0
    while True:
        if STATE["on"]:
            seq += 1
            payload = {
                "node": "GW",
                "ts": round(time.time(), 3),
                "temp": round(STATE["temp"] + random.uniform(-0.2, 0.2), 1),
                "humi": round(STATE["humi"] + random.uniform(-0.5, 0.5), 1),
                "lux": round(STATE["lux"] + random.uniform(-3, 3), 0),
                "fan": 1 if STATE["temp"] > 32 else 0,
                "led": 1 if STATE["lux"] < 20 else 0,
                "ir": 0,
                "box": STATE["box"],
                "nodes": STATE["nodes"],
                "seq": seq,
            }
            sock.sendto(json.dumps(payload, ensure_ascii=False).encode(), (a.server, a.port))
        time.sleep(a.period)


if __name__ == "__main__":
    main()
