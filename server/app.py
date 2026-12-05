#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""应急物资站 · 服务层（单文件版）

职责：
  1. 接收网关上报（UDP 9000，一行 JSON），去重后写入 SQLite
  2. 通过 WebSocket 把最新状态推给网页看板（刷新 <= 2 s）
  3. 提供 REST 查询接口（最新状态 / 历史曲线 / 告警列表 / 命令记录）
  4. 接收网页下发的命令，用 UDP 转发给网关（8889），并记录回执

设计约束（对应 SRS C-1 ~ C-3）：
  - 本服务是旁路：它挂了，板间联动照常工作
  - 只有网关与服务通信，节点不直接连云
  - 断网期间网关自己缓存，恢复后补传，本服务按 (node, ts) 去重

运行（推荐用 app.py 自己的启动器，--gateway 只有它认）：
  python3 app.py --host 0.0.0.0 --port 8000

关于 --gateway：
  网关 IP 每次连热点都会变，服务端会在收到第一个 GW 报文时
  从源地址自动改写，因此通常不需要手动指定。
  --gateway 只作为"还没收到报文时"的初始值。

若一定要用 `python3 -m uvicorn app:app` 启动，
注意 uvicorn 不认识 --gateway（会报 No such option），
此时初始网关地址取默认值 192.168.43.181，收到报文后自动纠正。
"""
from __future__ import annotations

import argparse
import asyncio
import json
import os
import socket
import sqlite3
import threading
import time
from contextlib import asynccontextmanager
from typing import Any, Dict, Optional, Set, Tuple

from fastapi import FastAPI, HTTPException, Request, WebSocket, WebSocketDisconnect

import mqtt_bridge
from fastapi.responses import HTMLResponse, JSONResponse
from fastapi.staticfiles import StaticFiles

APP_DIR = os.path.dirname(os.path.abspath(__file__))
DB_PATH = os.path.join(APP_DIR, "station.db")
STATIC_DIR = os.path.join(APP_DIR, "static")
TOKEN = os.environ.get("STATION_TOKEN", "changeme")
RETENTION_DAYS = 7

# ----------------------------------------------------------------------------
# 数据库
# ----------------------------------------------------------------------------
_lock = threading.Lock()
_conn: Optional[sqlite3.Connection] = None


def db() -> sqlite3.Connection:
    global _conn
    if _conn is None:
        _conn = sqlite3.connect(DB_PATH, check_same_thread=False)
        _conn.row_factory = sqlite3.Row
        _conn.execute("PRAGMA journal_mode=WAL")
    return _conn


def init_db() -> None:
    with _lock:
        c = db()
        c.executescript(
            """
            CREATE TABLE IF NOT EXISTS samples (
                id     INTEGER PRIMARY KEY AUTOINCREMENT,
                ts     REAL NOT NULL,
                node   TEXT NOT NULL,
                temp   REAL, humi REAL, lux REAL,
                fan    INTEGER, led INTEGER, ir INTEGER,
                box    TEXT, nodes INTEGER,
                raw    TEXT,
                UNIQUE(node, ts)                -- 断网补传去重
            );
            CREATE INDEX IF NOT EXISTS idx_samples_ts ON samples(ts);
            CREATE TABLE IF NOT EXISTS alarms (
                id   INTEGER PRIMARY KEY AUTOINCREMENT,
                ts   REAL NOT NULL,
                kind TEXT NOT NULL,
                text TEXT NOT NULL
            );
            CREATE TABLE IF NOT EXISTS commands (
                id     INTEGER PRIMARY KEY AUTOINCREMENT,
                ts     REAL NOT NULL,
                cmd    TEXT NOT NULL,
                ok     INTEGER NOT NULL,
                detail TEXT
            );
            """
        )
        c.commit()


def purge_old() -> None:
    cutoff = time.time() - RETENTION_DAYS * 86400
    with _lock:
        c = db()
        c.execute("DELETE FROM samples WHERE ts < ?", (cutoff,))
        c.execute("DELETE FROM alarms  WHERE ts < ?", (cutoff,))
        c.commit()


# ----------------------------------------------------------------------------
# WebSocket 广播
# ----------------------------------------------------------------------------
class Hub:
    def __init__(self) -> None:
        self.clients: Set[WebSocket] = set()
        self.loop: Optional[asyncio.AbstractEventLoop] = None

    async def add(self, ws: WebSocket) -> None:
        await ws.accept()
        self.clients.add(ws)

    def drop(self, ws: WebSocket) -> None:
        self.clients.discard(ws)

    def broadcast_threadsafe(self, msg: Dict[str, Any]) -> None:
        """从 UDP 线程调用，转交事件循环广播。"""
        if not self.loop or not self.clients:
            return
        data = json.dumps(msg, ensure_ascii=False)
        asyncio.run_coroutine_threadsafe(self._send_all(data), self.loop)

    async def _send_all(self, data: str) -> None:
        dead = []
        for ws in list(self.clients):
            try:
                await ws.send_text(data)
            except Exception:
                dead.append(ws)
        for ws in dead:
            self.clients.discard(ws)


hub = Hub()


# ----------------------------------------------------------------------------
# 上报解析
# ----------------------------------------------------------------------------
ALARM_RULES = [
    ("temp", lambda s: (s.get("temp") or 0) > 32.0, "柜内温度超阈值"),
    ("humi", lambda s: (s.get("humi") or 0) > 75.0, "柜内湿度超阈值"),
    ("lux", lambda s: (s.get("lux") is not None) and s["lux"] < 20.0, "环境偏暗（触发照明）"),
    ("box", lambda s: str(s.get("box", "")).lower() in ("alarm", "告警")
                      or str(s.get("box", "")).startswith("告警"), "物资偏离基准点"),
]


def normalize(sample: Dict[str, Any]) -> Dict[str, Any]:
    """把设备侧的整数报文（×10）与开机秒数转换成服务端统一格式。"""
    for k in ("temp", "humi", "lux"):
        kx = k + "_x10"
        if sample.get(k) is None and sample.get(kx) is not None:
            v = sample[kx]
            sample[k] = None if v == -1 else v / 10.0
    ts = sample.get("ts")
    if ts is None or ts < 1_000_000_000:      # 设备没有 RTC，用它自己的开机秒数没有意义
        sample["ts"] = time.time()
    return sample


def store_sample(sample: Dict[str, Any]) -> bool:
    """写入一条上报，重复则忽略。返回是否为新数据。"""
    sample = normalize(sample)
    ts = float(sample.get("ts") or time.time())
    node = str(sample.get("node") or "GW")
    row = (
        ts, node,
        sample.get("temp"), sample.get("humi"), sample.get("lux"),
        sample.get("fan"), sample.get("led"), sample.get("ir"),
        sample.get("box"), sample.get("nodes"),
        json.dumps(sample, ensure_ascii=False),
    )
    with _lock:
        c = db()
        cur = c.execute(
            "INSERT OR IGNORE INTO samples(ts,node,temp,humi,lux,fan,led,ir,box,nodes,raw)"
            " VALUES(?,?,?,?,?,?,?,?,?,?,?)", row)
        fresh = cur.rowcount > 0
        if fresh:
            for kind, test, text in ALARM_RULES:
                try:
                    if not test(sample):
                        continue
                    # 60 秒冷却：同一类告警持续超阈值时不刷屏
                    last = c.execute(
                        "SELECT MAX(ts) FROM alarms WHERE kind=?", (kind,)).fetchone()[0]
                    if last is None or (ts - last) > 60:
                        c.execute("INSERT INTO alarms(ts,kind,text) VALUES(?,?,?)",
                                  (ts, kind, text))
                except Exception:
                    pass
        c.commit()
    return fresh


_RX = {"n": 0, "last_name": ""}


def udp_listener(port: int) -> None:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("0.0.0.0", port))
    print(f"[UDP] listening on 0.0.0.0:{port}")
    while True:
        try:
            data, addr = sock.recvfrom(2048)
        except OSError:
            break
        if data.startswith(b"WHO=SRV"):
            # 网关板不知道服务端 IP 时会广播这句，回一条即可让它记住回包源地址
            try:
                sock.sendto(b"SRA=1", addr)
                print(f"[UDP] 发现请求 <- {addr[0]}:{addr[1]}，已回复")
            except OSError:
                pass
            continue
        try:
            sample = json.loads(data.decode("utf-8", "ignore").strip())
        except Exception:
            print(f"[UDP] 非 JSON 报文，忽略：{data[:80]!r}")
            continue
        sample.setdefault("ts", time.time())
        sample.setdefault("node", "GW")
        sample["src"] = f"{addr[0]}:{addr[1]}"
        # 网关 IP 每个热点周期都会变，这里从报文源地址自动学习，
        # 免得每次重连都要改 --gateway 或改代码
        if str(sample.get("node")) == "GW" and addr[0] != STATE["gateway"]:
            print(f"[UDP] 网关地址自动更新：{STATE['gateway']} -> {addr[0]}")
            STATE["gateway"] = addr[0]
        if store_sample(sample):
            hub.broadcast_threadsafe({"type": "sample", "data": sample})
            _RX["n"] += 1
            name = str(sample.get("node"))
            # 首条、换节点、以及之后每 12 条打印一次，避免刷屏又能看见数据在流动
            if name != _RX["last_name"] or _RX["n"] % 12 == 1:
                _RX["last_name"] = name
                body = json.dumps(sample, ensure_ascii=False)
                print(f"[UDP] <- {sample['src']} {body[:140]}")


def send_command(cmd: str, gw_ip: str, gw_port: int) -> Tuple[bool, str]:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.sendto(cmd.encode("utf-8"), (gw_ip, gw_port))
        return True, f"已发往 {gw_ip}:{gw_port}"
    except Exception as exc:  # noqa: BLE001
        return False, str(exc)
    finally:
        sock.close()


# ----------------------------------------------------------------------------
# FastAPI
# ----------------------------------------------------------------------------
STATE = {"gateway": "", "gw_port": 8889, "udp_port": 9000}  # gateway 由收到的 GW 报文自动学习


@asynccontextmanager
async def lifespan(app: FastAPI):
    init_db()
    purge_old()
    hub.loop = asyncio.get_running_loop()
    t = threading.Thread(target=udp_listener, args=(STATE["udp_port"],), daemon=True)
    t.start()
    mqtt_bridge.start(store_sample, hub)
    print(f"[BOOT] UDP 收报 :{STATE['udp_port']}  网关 {STATE['gateway']}:{STATE['gw_port']}")
    print(f"[BOOT] 看板地址请以 uvicorn 启动行里的端口为准，例如 http://127.0.0.1:8000/")
    yield


app = FastAPI(title="应急物资站 · 服务层", lifespan=lifespan)
app.mount("/static", StaticFiles(directory=STATIC_DIR), name="static")


@app.get("/", response_class=HTMLResponse)
def index() -> HTMLResponse:
    with open(os.path.join(STATIC_DIR, "index.html"), encoding="utf-8") as f:
        return HTMLResponse(f.read())


@app.get("/healthz")
def healthz() -> Dict[str, Any]:
    with _lock:
        n = db().execute("SELECT COUNT(*) FROM samples").fetchone()[0]
    return {"ok": True, "samples": n, "gateway": STATE["gateway"],
            "clients": len(hub.clients), "mqtt": mqtt_bridge.status()}


@app.get("/api/latest")
def api_latest() -> Dict[str, Any]:
    with _lock:
        # 环境值取最近一条带温湿度的记录（节点上报的报文里没有环境字段）
        row = db().execute(
            "SELECT * FROM samples WHERE temp IS NOT NULL ORDER BY ts DESC LIMIT 1").fetchone()
        if row is None:
            row = db().execute("SELECT * FROM samples ORDER BY ts DESC LIMIT 1").fetchone()
        recent = db().execute(
            "SELECT node, MAX(ts) AS last FROM samples GROUP BY node").fetchall()
    now = time.time()
    nodes = [{"node": r["node"], "last": r["last"], "online": now - r["last"] < 15} for r in recent]
    return {"data": dict(row) if row else None, "nodes": nodes, "server_ts": now}


@app.get("/api/history")
def api_history(minutes: int = 10, limit: int = 300) -> Dict[str, Any]:
    since = time.time() - minutes * 60
    with _lock:
        rows = db().execute(
            "SELECT ts,temp,humi,lux,led,fan FROM samples WHERE ts>=? ORDER BY ts DESC LIMIT ?",
            (since, limit)).fetchall()
    return {"points": [dict(r) for r in reversed(rows)]}


@app.get("/api/alarms")
def api_alarms(limit: int = 50) -> Dict[str, Any]:
    with _lock:
        rows = db().execute(
            "SELECT ts,kind,text FROM alarms ORDER BY ts DESC LIMIT ?", (limit,)).fetchall()
    return {"alarms": [dict(r) for r in rows]}


@app.post("/api/cmd")
async def api_cmd(request: Request) -> JSONResponse:
    if request.headers.get("x-token") != TOKEN:
        raise HTTPException(status_code=401, detail="token 无效")
    body = await request.json()
    cmd = str(body.get("cmd", "")).strip()
    if not cmd or "\n" in cmd or len(cmd) > 64:
        raise HTTPException(status_code=400, detail="命令为空或过长")
    if not STATE["gateway"]:
        raise HTTPException(status_code=409, detail="尚未收到网关上报，不知道往哪发命令")
    # 先走 MQTT（云端旁路），broker 没连上再回退 UDP（直连兜底）
    if mqtt_bridge.publish_cmd(cmd):
        ok, detail = True, "已发往 MQTT station/gw/cmd"
    else:
        ok, detail = send_command(cmd, STATE["gateway"], STATE["gw_port"])
    with _lock:
        c = db()
        c.execute("INSERT INTO commands(ts,cmd,ok,detail) VALUES(?,?,?,?)",
                  (time.time(), cmd, 1 if ok else 0, detail))
        c.commit()
    return JSONResponse({"ok": ok, "detail": detail, "cmd": cmd})


@app.post("/api/admin/purge")
async def api_purge(request: Request) -> JSONResponse:
    """清空测试数据（演示前用），只删数据不删表。"""
    if request.headers.get("x-token") != TOKEN:
        raise HTTPException(status_code=401, detail="token 无效")
    with _lock:
        c = db()
        n_samples = c.execute("SELECT COUNT(*) FROM samples").fetchone()[0]
        n_alarms = c.execute("SELECT COUNT(*) FROM alarms").fetchone()[0]
        n_cmds = c.execute("SELECT COUNT(*) FROM commands").fetchone()[0]
        c.execute("DELETE FROM samples")
        c.execute("DELETE FROM alarms")
        c.execute("DELETE FROM commands")
        c.commit()
    print(f"[ADMIN] 已清空：samples={n_samples} alarms={n_alarms} commands={n_cmds}")
    return JSONResponse({"ok": True, "samples": n_samples,
                         "alarms": n_alarms, "commands": n_cmds})


@app.websocket("/ws")
async def ws_endpoint(ws: WebSocket) -> None:
    await hub.add(ws)
    try:
        await ws.send_text(json.dumps({"type": "hello", "gateway": STATE["gateway"]}))
        while True:
            await ws.receive_text()      # 心跳/忽略
    except WebSocketDisconnect:
        hub.drop(ws)
    except Exception:
        hub.drop(ws)


if __name__ == "__main__":
    import uvicorn

    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=8000)
    ap.add_argument("--udp-port", type=int, default=9000)
    ap.add_argument("--gateway", default=STATE["gateway"])
    ap.add_argument("--gw-port", type=int, default=STATE["gw_port"])
    a = ap.parse_args()
    STATE["gateway"], STATE["gw_port"], STATE["udp_port"] = a.gateway, a.gw_port, a.udp_port
    uvicorn.run(app, host=a.host, port=a.port, log_level="info")
