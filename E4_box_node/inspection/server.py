"""LAN demo inspection service. Python standard library only; no cloud dependency."""
import argparse
from contextlib import closing
import hashlib
import hmac
import html
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import secrets
import sqlite3
import time
from urllib.parse import parse_qs, urlsplit
from datetime import datetime, timezone

DEFAULT_DEVICE = "HDPAP00008-325JPC4X0I"

class InspectionApp:
    def __init__(self, database, device=DEFAULT_DEVICE):
        self.database = str(database)
        self.device = device
        self.secret = secrets.token_bytes(32)
        with closing(sqlite3.connect(self.database)) as db, db:
            db.execute("""CREATE TABLE IF NOT EXISTS inspections (
                id INTEGER PRIMARY KEY, created_utc TEXT NOT NULL,
                device TEXT NOT NULL, inspector TEXT NOT NULL,
                result TEXT NOT NULL, note TEXT NOT NULL, token TEXT UNIQUE NOT NULL)""")

    def token(self):
        message = str(int(time.time())) + "." + secrets.token_hex(16)
        signature = hmac.new(self.secret, (self.device + message).encode(), hashlib.sha256).hexdigest()
        return message + "." + signature

    def valid_token(self, token):
        try:
            timestamp, nonce, signature = token.split(".")
            age = time.time() - int(timestamp)
            expected = hmac.new(self.secret, (self.device + timestamp + "." + nonce).encode(),
                                hashlib.sha256).hexdigest()
            return 0 <= age < 900 and len(nonce) == 32 and hmac.compare_digest(signature, expected)
        except (ValueError, TypeError):
            return False

    def save(self, fields):
        expected = {"device", "inspector", "result", "note", "token"}
        if set(fields) != expected or any(len(value) != 1 for value in fields.values()):
            raise ValueError("提交字段不完整，请重新打开巡检页面。")
        values = {key: value[0].strip() for key, value in fields.items()}
        if values["device"] != self.device or not self.valid_token(values["token"]):
            raise ValueError("设备编号或页面凭证无效，请重新打开页面。")
        if not 1 <= len(values["inspector"]) <= 40 or len(values["note"]) > 500:
            raise ValueError("巡检人须为 1–40 字，备注最多 500 字。")
        if values["result"] not in ("normal", "abnormal"):
            raise ValueError("请选择有效的巡检结果。")
        with closing(sqlite3.connect(self.database, timeout=10)) as db, db:
            db.execute("""INSERT OR IGNORE INTO inspections
                (created_utc, device, inspector, result, note, token) VALUES (?, ?, ?, ?, ?, ?)""",
                (datetime.now(timezone.utc).isoformat(), values["device"], values["inspector"],
                 values["result"], values["note"], values["token"]))
            return db.execute("SELECT id FROM inspections WHERE token=?", (values["token"],)).fetchone()[0]

    def handler(self):
        app = self
        class Handler(BaseHTTPRequestHandler):
            def page(self, code, body):
                document = """<!doctype html><html lang="zh-CN"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Readybox 校园应急微站 · 巡检打卡</title>
<style>
  :root{
    --bg:#f4f4f5;--surface:#ffffff;--line:#e4e4e7;--text:#18181b;--muted:#71717a;
    --accent:#1d4ed8;--accent-soft:#eff6ff;
    --ink:#18181b;--ink-hover:#27272a;
    --danger:#dc2626;--danger-soft:#fef2f2;
  }
  *{box-sizing:border-box}
  body{
    margin:0;background:var(--bg);color:var(--text);
    font-family:-apple-system,BlinkMacSystemFont,"PingFang SC","Microsoft YaHei",system-ui,sans-serif;
    font-size:15px;line-height:1.55;font-variant-numeric:tabular-nums;
  }
  .banner{
    background:var(--ink);border-top:3px solid var(--danger);
    color:#ffffff;padding:22px 20px 42px;
  }
  .banner-inner{max-width:480px;margin:0 auto}
  .banner h1{margin:0;font-size:21px;font-weight:700;letter-spacing:-0.02em}
  .banner p{margin:6px 0 0;font-size:13.5px;color:#a1a1aa}
  main{
    max-width:480px;margin:-22px auto 32px;padding:24px 20px;
    background:var(--surface);border:1px solid var(--line);border-radius:12px;
    box-shadow:0 4px 16px rgba(24,24,27,0.06);
  }
  @media(max-width:520px){main{margin:-18px 12px 24px;padding:20px 16px}}
  .device-row{
    display:flex;justify-content:space-between;align-items:center;
    padding-bottom:14px;margin-bottom:16px;border-bottom:1px solid var(--line);
    font-size:14px;
  }
  .device-row span{color:var(--muted)}
  .device-row strong{font-size:14px;color:var(--text)}
  .hint{margin:0 0 18px;font-size:13px;color:var(--muted)}
  .field{margin-bottom:16px}
  .field > label{display:block;margin:0 0 6px;font-size:14px;font-weight:600;color:var(--text)}
  input[type="text"],textarea{
    width:100%;padding:10px 12px;font:inherit;color:var(--text);
    background:#ffffff;border:1px solid #d4d4d8;border-radius:8px;
    transition:border-color 160ms ease-out;
  }
  input[type="text"]:focus,textarea:focus{outline:none;border-color:var(--ink)}
  .choice-grid{display:grid;grid-template-columns:1fr 1fr;gap:10px}
  .choice input{position:absolute;opacity:0;pointer-events:none}
  .choice label{
    display:block;text-align:center;padding:11px 10px;border-radius:8px;
    border:1.5px solid #d4d4d8;background:#ffffff;cursor:pointer;
    font-weight:600;font-size:15px;color:var(--text);
    transition:border-color 160ms ease-out,background-color 160ms ease-out,color 160ms ease-out;
  }
  .choice.ok input:checked + label{border-color:var(--accent);background:var(--accent-soft);color:var(--accent)}
  .choice.bad input:checked + label{border-color:var(--danger);background:var(--danger-soft);color:var(--danger)}
  .submit-btn{
    width:100%;margin-top:8px;padding:12px 16px;border:0;border-radius:8px;
    background:var(--ink);color:#fff;font:inherit;font-size:15px;font-weight:600;cursor:pointer;
    transition:background-color 160ms ease-out;
  }
  .submit-btn:hover{background:var(--ink-hover)}
  .done-box{text-align:center;padding:12px 4px}
  .done-icon{
    width:48px;height:48px;margin:0 auto 14px;border-radius:50%;
    background:var(--accent-soft);color:var(--accent);
    display:flex;align-items:center;justify-content:center;font-size:24px;font-weight:700;
  }
  .done-box h2{margin:0 0 8px;font-size:20px}
  .done-box p{margin:6px 0;color:var(--muted);font-size:14px}
  @media(prefers-reduced-motion:reduce){*{transition:none !important}}
</style>
<div class="banner"><div class="banner-inner"><h1>Readybox 校园应急微站巡检</h1><p>现场核验物资状态并实时同步至监控大屏</p></div></div>
<main>""" + body + "</main></html>"
                payload = document.encode("utf-8")
                self.send_response(code)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(payload)))
                self.send_header("Cache-Control", "no-store")
                self.send_header("X-Content-Type-Options", "nosniff")
                self.send_header("Content-Security-Policy",
                                 "default-src 'none'; style-src 'unsafe-inline'; form-action 'self'; frame-ancestors 'none'")
                self.end_headers()
                self.wfile.write(payload)

            def do_GET(self):
                url = urlsplit(self.path)
                query = parse_qs(url.query, keep_blank_values=True)
                if url.path != "/inspect" or query != {"device": [app.device]}:
                    self.page(404, "<div class='done-box'><h2>未找到巡检设备</h2><p>请使用该设备 NFC 标签中的完整链接访问。</p></div>")
                    return
                device = html.escape(app.device, quote=True)
                token = app.token()
                self.page(200, f"""<div class="device-row"><span>设备编号</span><strong>{device}</strong></div>
<p class="hint">请核对柜内急救包、灭火器及设备外观状态后提交，仅打开此页不会产生记录。</p>
<form method="post" action="/inspect">
<input type="hidden" name="device" value="{device}"><input type="hidden" name="token" value="{token}">
<div class="field"><label for="inspector">巡检人</label><input id="inspector" type="text" name="inspector" maxlength="40" placeholder="请输入姓名" required autocomplete="name"></div>
<div class="field"><label>巡检结果</label>
<div class="choice-grid">
  <div class="choice ok"><input id="res-ok" type="radio" name="result" value="normal" required><label for="res-ok">物资正常</label></div>
  <div class="choice bad"><input id="res-bad" type="radio" name="result" value="abnormal" required><label for="res-bad">发现异常</label></div>
</div></div>
<div class="field"><label for="note">备注说明（选填）</label><textarea id="note" name="note" maxlength="500" rows="3" placeholder="例如：急救包封条完好、电量正常"></textarea></div>
<button class="submit-btn" type="submit">确认并保存巡检记录</button></form>""")

            def do_POST(self):
                if self.path != "/inspect":
                    self.page(404, "<div class='done-box'><h2>路径不存在</h2></div>"); return
                try:
                    length = int(self.headers.get("Content-Length", "0"))
                    if not 0 < length <= 8192 or self.headers.get("Transfer-Encoding"):
                        raise ValueError("请求大小不正确。")
                    if self.headers.get("Content-Type", "").split(";")[0] != "application/x-www-form-urlencoded":
                        raise ValueError("请求格式不正确。")
                    self.connection.settimeout(5)
                    raw = self.rfile.read(length)
                    if len(raw) != length:
                        raise ValueError("请求不完整。")
                    fields = parse_qs(raw.decode("utf-8"), keep_blank_values=True, max_num_fields=8)
                    record_id = app.save(fields)
                except (ValueError, UnicodeError, TimeoutError) as exc:
                    self.page(400, "<div class='done-box'><h2>提交未保存</h2><p>" + html.escape(str(exc)) + "</p></div>")
                    return
                except sqlite3.Error:
                    self.page(500, "<div class='done-box'><h2>保存失败</h2><p>请联系管理员检查数据库。</p></div>")
                    return
                self.page(200, f"<div class='done-box'><div class='done-icon'>✓</div><h2>巡检记录已保存</h2>"
                          f"<p>记录编号：<strong>#{record_id}</strong></p>"
                          "<p>记录已同步至监控大屏，重复提交不会产生重复条目。</p></div>")
        return Handler

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8080)
    parser.add_argument("--db", default=str(Path(__file__).with_name("inspections.sqlite3")))
    parser.add_argument("--device", default=DEFAULT_DEVICE)
    args = parser.parse_args()
    app = InspectionApp(args.db, args.device)
    server = ThreadingHTTPServer((args.host, args.port), app.handler())
    print(f"Inspection service: http://{args.host}:{args.port}/inspect?device={args.device}", flush=True)
    print(f"SQLite: {app.database} | LAN demo only, no login/authentication.", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()

if __name__ == "__main__":
    main()
