# -*- coding: utf-8 -*-
"""embed_player.py —— 把 webui_player.html 转义后嵌入 main_epiano.cpp 的 page_player 段

注意：页面现在直接在 main_epiano.cpp 中维护。本脚本会把三页共用的 OUT_* 宏和段内注释丢掉，
所以检测到页面里用了 OUT_* 宏时会直接中止，不改动任何文件。
改页面请直接改 main_epiano.cpp，再用 tools/extract_webui.py 导出 html。"""
html = open('webui_player.html', encoding='utf-8').read()
lines = html.replace('\r\n', '\n').rstrip('\n').split('\n')

cpp = []
for ln in lines:
    esc = ln.replace('\\', '\\\\').replace('"', '\\"')
    cpp.append('    "' + esc + '"')
body = '\n'.join(cpp) + ';'

s = open('main_epiano.cpp', encoding='utf-8').read()
a = s.find('static const char *page_player =')
assert a >= 0, 'player page start not found'
b = s.find('\n;', a)
assert b > a, 'player page end not found'
assert 'OUT_' not in s[a:b], 'page_player 已改为在 main_epiano.cpp 中直接维护（使用了共用 OUT_* 宏），请直接修改 .cpp'
s = s[:a] + 'static const char *page_player =\n' + body + s[b:]
open('main_epiano.cpp', 'w', encoding='utf-8').write(s)
print('embedded player page: %d lines, cpp %d chars' % (len(cpp), len(s)))
