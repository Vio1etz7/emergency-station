#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""应急物资站 · 假网关（路灯节点联调工具）

作用：主控板不在手边时，先在电脑上扮演网关，验证路灯节点的
      ① 组网发现（WHO=GW）② 定期上报（NODE=LAMP）③ 命令执行（CMD=LIGHT,LED=x）
      ④ 断网自治（停掉本工具，节点应在 60 秒后自己接管）。

用法：
    python tools/mock_gateway.py                          # 只收，监听 8888，并应答 WHO=GW
    python tools/mock_gateway.py --node 192.168.0.170     # 收的同时用 stdin 给路灯发命令
    python tools/mock_gateway.py --node 1.2.3.4 --send "CMD=LIGHT,LED=1"   # 发一条就退出

stdin 里（给了 --node 后）：
    直接回车        = CMD=LIGHT,LED=1（开灯）
    off            = CMD=LIGHT,LED=0（关灯）
    auto           = CMD=LIGHT,AUTO=1（交回自治）
    ping           = CMD=PING=1（要求立即回报）
    其它内容        = 原样发出
    q              = 退出

前提：电脑和开发板连同一个 2.4G Wi-Fi。Windows 第一次运行会弹防火墙窗口，点「允许」。
"""

import argparse
import os
import socket
import sys
import threading
import time


def parse(payload):
    """NODE=LAMP,L=156,LED=0  ->  {'NODE':'LAMP','L':'156','LED':'0'}"""
    fields = {}
    for part in payload.split(","):
        part = part.strip()
        if "=" in part:
            key, value = part.split("=", 1)
            fields[key.strip().upper()] = value.strip()
    return fields


def fmt_report(text):
    fields = parse(text)
    if text.startswith("NODE="):
        if fields.get("NODE") == "LAMP":
            lux = fields.get("L", "?")
            led = fields.get("LED", "?")
            hb = " (心跳)" if fields.get("HB") == "1" else ""
            return "<= 路灯: %s lux, 灯%s%s" % (lux, "亮" if led == "1" else "灭", hb)
        return "<= 节点 %s 上报" % fields.get("NODE", "?")
    if text.startswith("CMD="):
        return "<= 命令 %s" % fields.get("CMD", "?")
    return ""


def local_ip_towards(sock, peer):
    """借一个临时 socket 'connect' 一下对端，问出本机在这张网卡上的地址"""
    probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        probe.connect(peer)
        return probe.getsockname()[0]
    except OSError:
        return "0.0.0.0"
    finally:
        probe.close()


def input_loop(sock, node, port):
    print("[GW] 回车=开灯   off=关灯   auto=交回自治   ping=要求回报   q=退出", flush=True)
    while True:
        try:
            line = input()
        except EOFError:
            return
        line = line.strip()
        low = line.lower()
        if low in ("q", "quit", "exit"):
            print("[GW] bye", flush=True)
            os._exit(0)
        if low == "":
            cmd = "CMD=LIGHT,LED=1"
        elif low == "off":
            cmd = "CMD=LIGHT,LED=0"
        elif low == "auto":
            cmd = "CMD=LIGHT,AUTO=1"
        elif low == "ping":
            cmd = "CMD=PING=1"
        else:
            cmd = line
        sock.sendto(cmd.encode("utf-8"), (node, port))
        print("[GW] -> %s:%d  %s" % (node, port, cmd), flush=True)


def main():
    ap = argparse.ArgumentParser(description="应急物资站 · 假网关（路灯节点联调）")
    ap.add_argument("--bind", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=8888, help="监听端口，默认 8888")
    ap.add_argument("--node", default=None, help="路灯板 IP（要发命令才需要）")
    ap.add_argument("--node-port", type=int, default=8890, help="路灯板监听端口，默认 8890")
    ap.add_argument("--send", default=None, help="只发这一条命令，发完退出")
    args = ap.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        sock.bind((args.bind, args.port))
    except OSError as exc:
        print("[GW] 绑定 %s:%d 失败：%s" % (args.bind, args.port, exc))
        print("     端口被占用？换 --port，或先关掉占着它的程序。")
        return 2

    if args.send:
        if not args.node:
            print("[GW] --send 需要同时给 --node <路灯板IP>")
            return 2
        sock.sendto(args.send.encode("utf-8"), (args.node, args.node_port))
        print("[GW] -> %s:%d  %s" % (args.node, args.node_port, args.send), flush=True)
        return 0

    print("[GW] 监听 udp %s:%d，等节点上报……（Ctrl+C 退出）" % (args.bind, args.port), flush=True)
    print("[GW] 同时会应答组网发现：收到 WHO=GW 就回 GWA=<本机IP>,%d" % args.port, flush=True)

    if args.node:
        threading.Thread(target=input_loop, args=(sock, args.node, args.node_port), daemon=True).start()

    stats = {}
    try:
        while True:
            data, addr = sock.recvfrom(2048)
            text = data.decode("utf-8", "replace").strip()

            # 组网发现：节点上电广播 WHO=GW，回自己的实际出口地址
            if text.startswith("WHO=GW"):
                me = local_ip_towards(sock, addr)
                reply = "GWA=%s,%d" % (me, args.port)
                sock.sendto(reply.encode("utf-8"), addr)
                ts = time.strftime("%H:%M:%S")
                print("[%s] %s:%d  WHO=GW    => 已回复 %s" % (ts, addr[0], addr[1], reply), flush=True)
                continue

            ts = time.strftime("%H:%M:%S")
            tip = fmt_report(text)
            print("[%s] %s:%d  %s    %s" % (ts, addr[0], addr[1], text, tip), flush=True)
            src = text.split(",", 1)[0]
            stats[src] = stats.get(src, 0) + 1
    except KeyboardInterrupt:
        print("\n[GW] 收工，统计：%s" % (stats if stats else "一条都没收到"))
        print("     一条都没收到就检查：板子真烧进去了吗 / 同一个 2.4G Wi-Fi 吗 / GATEWAY_IP / 防火墙放行")
        return 0


if __name__ == "__main__":
    sys.exit(main())
