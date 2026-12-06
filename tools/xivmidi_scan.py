# -*- coding: utf-8 -*-
"""xivmidi_scan.py —— 翻页列出 xivmidi 曲目（uuid + 标题）"""
import re, subprocess, sys, json

def fetch(url, tries=3):
    for i in range(tries):
        r = subprocess.run(['curl', '-sL', '--max-time', '15', url],
                           capture_output=True, text=True)
        if r.stdout and len(r.stdout) > 1000:
            return r.stdout
    return ''

def extract(html):
    out = []
    # 每个条目卡片：href="/files/<uuid>" ... 附近第一条非空文本
    for m in re.finditer(r'href="(/files/[0-9a-f-]{36})"', html):
        seg = html[m.end():m.end() + 2000]
        t = re.search(r'class="[^"]*title[^"]*"[^>]*>([^<]{2,90})<', seg)
        if not t:
            t = re.search(r'<h[1-6][^>]*>([^<]{2,90})<', seg)
        if not t:
            t = re.search(r'>\s*([^<>"]{4,90})\s*</a>', seg)
        if t:
            out.append((m.group(1), t.group(1).strip()))
    return out

pages = int(sys.argv[1]) if len(sys.argv) > 1 else 5
kw = (sys.argv[2] if len(sys.argv) > 2 else '').lower()
total = 0
for p in range(1, pages + 1):
    html = fetch('https://xivmidi.com/files?page=%d' % p)
    items = extract(html)
    total += len(items)
    for u, t in items:
        mark = ' <-- HIT' if kw and kw in t.lower() else ''
        print('p%d %s | %s%s' % (p, u[:8], t[:60], mark))
    if not items:
        print('p%d: empty, skip' % p)
        continue
print('TOTAL', total, file=sys.stderr)
