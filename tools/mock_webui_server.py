# -*- coding: utf-8 -*-
"""mock_webui_server.py —— 前端视觉开发用 mock 服务器（纯本地，无音频输出）

提供 webui.html 所需的全部假 API：
  /              返回 webui.html
  /api/status    假状态：示范曲 1 "播放中"，进度匀速推进（驱动 piano roll 渲染）
  /api/songs     4 首示范曲歌单
  /api/score     卡农风格的示例乐谱（D 大调和弦琶音，音域跨度大便于检查彩虹着色）
  其余 POST      返回 ok（note/music/volume/wave/seek 等全部静默）

用法：python tools/mock_webui_server.py [端口]   （默认 8899，浏览器开 http://127.0.0.1:8899）
"""
import json, sys, time
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HTML = (ROOT / "webui.html").read_bytes()

T0 = time.time()
DUR_MS = 256000          # 假曲长 4:16
SONG_NAMES = ["花之舞", "卡农", "致爱丽丝", "克罗地亚狂想曲"]

def canon_notes():
    """卡农和弦琶音示例谱：D A Bm F#m G D G A，每和弦 2s，内部 0.5s 琶音
    时间单位与后端 /api/score 一致：0.1ms（rate=10000 单位/秒）"""
    chords = [
        [50, 54, 57, 62], [45, 49, 52, 57], [47, 50, 54, 59], [42, 46, 49, 54],
        [43, 47, 50, 55], [50, 54, 57, 62], [43, 47, 50, 55], [45, 49, 52, 57],
    ]
    notes = []
    t = 0
    for rep in range(3):          # 重复 3 遍约 48s
        for ch in chords:
            for k in range(4):    # 每和弦 4 个琶音音
                n = ch[k % len(ch)] + (12 if k >= len(ch) else 0)
                notes.append({"n": n, "t": t, "d": 4600})
                t += 5000         # 500ms = 5000 个 0.1ms
    return notes

SCORES = {i: {"name": SONG_NAMES[i], "notes": canon_notes()} for i in range(4)}

class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def _send(self, code, body, ctype):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        p = self.path.split("?")[0]
        if p == "/":
            return self._send(200, HTML, "text/html; charset=utf-8")
        if p == "/api/status":
            prog = int((time.time() - T0) * 1000) % DUR_MS
            voices = 2 + int(2 + 2 * abs(((time.time() - T0) % 6) - 3))
            s = {"wave": "Piano", "voices": voices, "volume": 100,
                 "cpu_percent": 6.4, "latency_ms": 0.51, "xruns": 0,
                 "song": 1, "song_name": SONG_NAMES[1],
                 "progress_ms": prog, "duration_ms": DUR_MS, "paused": 0,
                 "music": 0, "music_pos": 0, "music_dur": 0}
            return self._send(200, json.dumps(s).encode(), "application/json")
        if p == "/api/songs":
            d = {"songs": [{"i": i, "name": n} for i, n in enumerate(SONG_NAMES)]}
            return self._send(200, json.dumps(d).encode(), "application/json")
        if p == "/api/score":
            i = int(self.path.split("i=")[-1]) if "i=" in self.path else 0
            return self._send(200, json.dumps(SCORES.get(i, SCORES[0])).encode(),
                              "application/json")
        return self._send(404, b"{}", "application/json")

    def do_POST(self):
        cl = int(self.headers.get("Content-Length") or 0)
        if cl:
            self.rfile.read(cl)
        return self._send(200, b"ok", "text/plain")

if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8899
    print("mock server http://127.0.0.1:%d" % port)
    HTTPServer(("127.0.0.1", port), H).serve_forever()
