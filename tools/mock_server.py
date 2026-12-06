# -*- coding: utf-8 -*-
"""mock_server.py —— 三页面前端开发/验证用 mock 服务器
提供 /、/piano、/player 三个页面及全部假 API（无音频输出）
用法：python mock_server.py [端口]  默认 8899"""
import json, sys, time, random
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent
PAGES = {
    "/":       (ROOT / "webui_home.html").read_bytes(),
    "/piano":  (ROOT / "webui.html").read_bytes(),
    "/player": (ROOT / "webui_player.html").read_bytes(),
}
T0 = time.time()
DUR_MS = 260000
SONG_NAMES = ["雨爱", "晴天", "七里香", "稻香", "夜曲"]

def music_list():
    files = []
    for n in SONG_NAMES:
        files.append({"name": n + ".flac", "size_mb": round(random.uniform(20, 40), 1)})
    return {"files": files}

class H(BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def _send(self, code, body, ctype):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        p = self.path.split("?")[0]
        if p in PAGES:
            return self._send(200, PAGES[p], "text/html; charset=utf-8")
        if p == "/api/status":
            prog = int((time.time() - T0) * 1000) % DUR_MS
            s = {"wave": "Piano", "voices": 3, "volume": 100,
                 "cpu_percent": 5.2, "latency_ms": 0.51, "xruns": 0,
                 "song": 1, "song_name": "花之舞",
                 "progress_ms": prog, "duration_ms": DUR_MS, "paused": 0,
                 "music": 1, "music_pos": prog, "music_dur": DUR_MS}
            return self._send(200, json.dumps(s).encode(), "application/json")
        if p == "/api/music/list":
            return self._send(200, json.dumps(music_list()).encode(), "application/json")
        if p == "/api/songs":
            return self._send(200, json.dumps({"songs": [
                {"i": i, "name": n} for i, n in enumerate(SONG_NAMES)]}).encode(), "application/json")
        if p == "/api/score":
            notes = [{"n": 60 + (k % 24), "t": k * 2000, "d": 1800} for k in range(120)]
            return self._send(200, json.dumps({"name": "花之舞", "notes": notes}).encode(), "application/json")
        return self._send(404, b"{}", "application/json")

    def do_POST(self):
        cl = int(self.headers.get("Content-Length") or 0)
        if cl: self.rfile.read(cl)
        return self._send(200, b"ok", "text/plain")

if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8899
    print(f"mock server http://127.0.0.1:{port}  /  /piano  /  /player")
    HTTPServer(("127.0.0.1", port), H).serve_forever()
