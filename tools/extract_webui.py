# -*- coding: utf-8 -*-
"""extract_webui.py —— 把 main_epiano.cpp 里内嵌的三个页面导出成磁盘上的 html 文件

页面现在直接在 main_epiano.cpp 中维护：page_home / page_piano / page_player 三段字符串字面量，
加上三页共用的 OUT_CSS / OUT_HTML / OUT_JS 宏。本脚本把它们原样还原成
webui_home.html / webui.html / webui_player.html，供阅读和对比用。

改页面仍然改 main_epiano.cpp，改完跑一遍本脚本保持同步。
C 的相邻字符串字面量拼接时中间没有换行，所以导出时只在安全的位置换行
（脚本和样式里在字符串、注释之外的 ; { } 之后，HTML 里在相邻标签之间），
一行被拆成多个字面量的地方保持相连，保证导出的 html 也能直接打开运行。
带上 --check <地址> 时会向运行中的程序取回三个页面，核对与导出结果去掉换行后完全一致。

用法（在 epiano 目录下）：
    python tools/extract_webui.py                          导出
    python tools/extract_webui.py --check 127.0.0.1:8080   导出并核对
"""
import io
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PAGES = [('page_home', 'webui_home.html', '/'),
         ('page_piano', 'webui.html', '/piano'),
         ('page_player', 'webui_player.html', '/player')]

TOKEN = re.compile(r'/\*.*?\*/|"(?:[^"\\]|\\.)*"|\bOUT_(?:CSS|HTML|JS)\b|;', re.S)
SIMPLE_ESC = {'n': '\n', 't': '\t', 'r': '\r', 'a': '\a', 'b': '\b',
              'f': '\f', 'v': '\v', '\\': '\\', '"': '"', "'": "'", '?': '?'}
KEYWORDS = {'return', 'typeof', 'instanceof', 'in', 'of', 'case', 'delete', 'void',
            'new', 'do', 'else', 'yield', 'await'}


def c_unescape(body):
    """还原 C 字符串字面量的转义"""
    out, i = [], 0
    while i < len(body):
        c = body[i]
        if c != '\\':
            out.append(c)
            i += 1
            continue
        n = body[i + 1]
        if n in SIMPLE_ESC:
            out.append(SIMPLE_ESC[n])
            i += 2
        elif n in 'xuU':
            width = 2 if n == 'x' else (4 if n == 'u' else 8)
            out.append(chr(int(body[i + 2:i + 2 + width], 16)))
            i += 2 + width
        elif n in '01234567':
            j = i + 1
            while j < len(body) and j < i + 3 and body[j] in '01234567':
                j += 1
            out.append(chr(int(body[i + 1:j], 8)))
            i = j
        else:
            raise SystemExit('未知的转义：\\' + n)
    return ''.join(out)


def collect(src, text, parts, depth=0):
    """把一段 C 源码里的字面量和宏展开进 parts；遇到分号为止"""
    for m in TOKEN.finditer(text):
        t = m.group(0)
        if t == ';':
            return
        if t.startswith('/*'):
            continue                               # C 注释不属于页面内容
        if t.startswith('"'):
            parts.append(c_unescape(t[1:-1]))
            continue
        assert depth < 4, '宏嵌套过深'
        a = src.index('#define ' + t + ' \\')
        b = a
        while src[b] != '\n' or src[b - 1] == '\\':
            b += 1                                # 宏体：每行以反斜杠续行，直到不含续行符的那一行
        collect(src, src[a + len('#define ' + t):b], parts, depth + 1)   # 跳过宏名，避免又匹配到自己
    return


def regex_start(text, i, last):
    """脚本里的 / 是正则还是除号：前一个记号是运算符、左括号或关键字时才是正则"""
    if last == '' or last in '(,=:[!&|?+-*/%<>;{~^':
        return True
    m = re.search(r'[A-Za-z_$][A-Za-z0-9_$]*\s*$', text[:i])
    return bool(m) and m.group(0).strip() in KEYWORDS


def safe_breaks(parts):
    """判断 parts 的相邻两段之间能不能插入换行，返回布尔表（最后一项无意义）

    C 拼接相邻字面量时中间什么都没有，换行只能加在"有没有都一样"的位置，
    否则会把一行脚本或样式从中间截断：脚本和样式里在字符串、注释之外并且以 ; { } 结尾处
    （模板字符串的 ${ } 里也不换），HTML 里在相邻标签之间。其余位置原样相连。"""
    text = ''.join(parts)
    bounds, pos = {}, 0
    for k, p in enumerate(parts):
        pos += len(p)
        bounds.setdefault(pos, k)
    ok, ctx, st, q, last, cls, tpl = [False] * len(parts), 'html', 'code', '', '', False, []
    i, n = 0, len(text)
    while i < n:
        if i in bounds:
            if ctx == 'html':                    # 标签之后、下一个标签（可带缩进）之前
                safe = last == '>' and re.match(r'\s*</?[A-Za-z]', text[i:]) is not None
            else:
                safe = ctx in ('script', 'style') and st == 'code' and not tpl and last in ';{}'
            ok[bounds[i]] = safe
        c = text[i]
        if ctx == 'html':
            if c == '<':
                m = re.match(r'<(script|style)(?=[\s>])', text[i:], re.I)
                if m:
                    ctx, st, q, last, tpl = m.group(1).lower(), 'code', '', '', []
                    i = text.index('>', i) + 1
                    continue
                ctx = 'tag'
            if not c.isspace():
                last = c
        elif ctx == 'tag':
            if q:
                if c == q:
                    q = ''
            elif c in '\'"':
                q = c
            elif c == '>':
                ctx, last = 'html', '>'
        elif (ctx == 'script' and text[i:i + 9].lower() == '</script>') or \
             (ctx == 'style' and text[i:i + 8].lower() == '</style>'):
            ctx, q = 'tag', ''
        elif st == 'str':                          # 脚本、样式里的字符串
            if c == '\\':
                i += 1
            elif c == q:
                st, last = 'code', q
        elif st == 'bc':
            if text.startswith('*/', i):
                st = 'code'
                i += 1
        elif st == 'lc':
            if c == '\n':
                st = 'code'
        elif st == 'tpl':
            if c == '\\':
                i += 1
            elif c == '`':
                st, last = 'code', '`'
            elif c == '$' and text[i + 1:i + 2] == '{':
                tpl.append(1)
                st, last, i = 'code', '{', i + 1
        elif st == 'regex':
            if c == '\\':
                i += 1
            elif c == '[':
                cls = True
            elif c == ']':
                cls = False
            elif c == '/' and not cls:
                st, last = 'code', '/'
        elif ctx == 'script':                      # 脚本的代码状态
            if c in '\'"':
                st, q, last = 'str', c, c
            elif c == '`':
                st, last = 'tpl', '`'
            elif text.startswith('//', i):
                st, i = 'lc', i + 1
            elif text.startswith('/*', i):
                st, i = 'bc', i + 1
            elif c == '/' and regex_start(text, i, last):
                st, cls = 'regex', False
            elif c == '}' and tpl:
                tpl.pop()
                st = 'tpl'
            elif not c.isspace():
                last = c
        elif ctx == 'style':                       # 样式的代码状态
            if c in '\'"':
                st, q, last = 'str', c, c
            elif text.startswith('/*', i):
                st, i = 'bc', i + 1
            elif not c.isspace():
                last = c
        i += 1
    return ok


def extract(src, name):
    a = src.index('static const char *%s =' % name)
    parts = []
    collect(src, src[a:], parts)
    ok = safe_breaks(parts)
    out = []
    for k, p in enumerate(parts):
        out.append(p)
        if k + 1 < len(parts) and ok[k]:
            out.append('\n')
    return ''.join(out) + '\n', ''.join(parts)


def main():
    check = None
    if len(sys.argv) >= 3 and sys.argv[1] == '--check':
        check = sys.argv[2].rstrip('/')
    src = io.open(os.path.join(ROOT, 'main_epiano.cpp'), encoding='utf-8').read()
    ok = True
    for name, fn, path in PAGES:
        html, raw = extract(src, name)
        io.open(os.path.join(ROOT, fn), 'w', encoding='utf-8', newline='\n').write(html)
        msg = '%-18s %-18s %5d 行' % (name, fn, html.count('\n'))
        if check:
            served = fetch('http://%s%s' % (check, path))
            same = served == raw
            ok = ok and same
            msg += '   与 %s 下发的页面%s' % (path, '一致' if same else '不一致！')
        print(msg)
    return 0 if ok else 1


def fetch(url):
    try:
        from urllib.request import urlopen
        with urlopen(url, timeout=5) as r:
            return r.read().decode('utf-8')
    except Exception as e:                        # 取不到页面时直接报错退出
        raise SystemExit('取页面失败 %s：%s' % (url, e))


if __name__ == '__main__':
    sys.exit(main())
