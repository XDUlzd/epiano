# -*- coding: utf-8 -*-
"""
midi2song.py —— MIDI 转电子琴示范曲乐谱（批量模式）

用法: python midi2song.py songs.json
songs.json 格式:
[
  {"file":"flower_dance.mid","sym":"song_flower","name":"花之舞",
   "start":0.0,"end":263.0,"bpm":96.6},
  ...
]
输出: ../song_data.h（全部曲目数组 + 曲目元信息表 g_songs[]）
"""
import sys, json, struct

def parse_vlq(data, pos):
    """MIDI 变长数量（variable-length quantity）"""
    val = 0
    for _ in range(4):
        b = data[pos]; pos += 1
        val = (val << 7) | (b & 0x7F)
        if not (b & 0x80):
            break
    return val, pos

def parse_midi(path):
    data = open(path, 'rb').read()
    assert data[:4] == b'MThd', 'not a MIDI file: ' + path
    fmt, ntrk, div = struct.unpack('>HHH', data[8:14])
    pos = 14
    events = []
    tempo_map = [(0, 500000)]
    for trk in range(ntrk):
        while pos < len(data):
            if data[pos:pos+4] == b'MTrk':
                break
            pos += 1
        if pos >= len(data):
            break
        length = struct.unpack('>I', data[pos+4:pos+8])[0]
        end = pos + 8 + length
        p = pos + 8
        tick = 0
        running = 0
        while p < end:
            delta, p = parse_vlq(data, p)
            tick += delta
            b = data[p]
            if b & 0x80:
                running = b; p += 1
            else:
                b = running
            hi = b & 0xF0
            if hi == 0x90 or hi == 0x80:
                note, vel = data[p], data[p+1]; p += 2
                typ = 'on' if (hi == 0x90 and vel > 0) else 'off'
                events.append((tick, typ, note, vel, trk))
            elif hi in (0xA0, 0xB0, 0xE0):
                p += 2
            elif hi in (0xC0, 0xD0):
                p += 1
            elif b == 0xFF:
                mt = data[p]; p += 1
                ln, p = parse_vlq(data, p)
                if mt == 0x51 and ln == 3:
                    tempo_us = (data[p] << 16) | (data[p+1] << 8) | data[p+2]
                    tempo_map.append((tick, tempo_us))
                p += ln
            elif b >= 0xF0:
                running = 0
                p += 1
        pos = end
    events.sort(key=lambda e: (e[0], 0 if e[1] == 'off' else 1))
    return fmt, div, tempo_map, events

def tick_to_sec(tick, tempo_map, div):
    sec = 0.0
    last_tick, last_us = 0, tempo_map[0][1]
    for t, us in tempo_map:
        if t >= tick:
            break
        sec += (t - last_tick) * last_us / div / 1e6
        last_tick, last_us = t, us
    sec += (tick - last_tick) * last_us / div / 1e6
    return sec

NAMES = ['C', 'C#', 'D', 'D#', 'E', 'F', 'F#', 'G', 'G#', 'A', 'A#', 'B']
def nn(n): return '%s%d' % (NAMES[n % 12], n // 12 - 1)

def build_events(path, t0, t1, bpm):
    fmt, div, tempo_map, events = parse_midi(path)
    if bpm > 0:
        tempo_map = [(0, 60e6 / bpm)]
    sel = []
    for tick, typ, note, vel, trk in events:
        s = tick_to_sec(tick, tempo_map, div)
        if t0 <= s <= t1:
            sel.append((s, typ, note, vel))
    # delta 用 0.1ms 单位（uint16 上限 6.5s，超长间隔拆分为空转事件 on=2）
    out = []
    prev = sel[0][0] if sel else 0.0
    for s, typ, note, vel in sel:
        d = int(round((s - prev) * 10000.0))
        while d > 65000:
            out.append((65000, 60, 2))
            d -= 65000
        out.append((d, note, 1 if typ == 'on' else 0))
        prev = s
    return out, sel

def main():
    # 体检模式：python midi2song.py --info xxx.mid（挑版本用，不生成文件）
    if sys.argv[1] == '--info':
        fmt, div, tm, ev = parse_midi(sys.argv[2])
        last = max(e[0] for e in ev)
        notes = [e[2] for e in ev if e[1] == 'on']
        tempos = sorted(set(round(60e6 / u) for t, u in tm)) or [120]
        print('轨道数:', len(set(e[4] for e in ev)), ' 事件数:', len(ev))
        print('音域:', nn(min(notes)), '~', nn(max(notes)),
              '（双手版通常跨 C3~C6 以上）')
        print('内嵌速度(BPM):', tempos)
        for bpm in tempos[:3]:
            print('  按 %3d BPM 全曲约 %.0f 秒（%.0f 分 %.0f 秒）'
                  % (bpm, last * 60e6 / bpm / div / 1e6,
                     last * 60e6 / bpm / div / 1e6 // 60,
                     last * 60e6 / bpm / div / 1e6 % 60))
        return

    jobs = json.load(open(sys.argv[1], encoding='utf-8'))
    f = open('../song_data.h', 'w', encoding='utf-8')
    f.write('/* 由 tools/midi2song.py 从 songs.json 批量生成——勿手改 */\n')
    f.write('typedef struct { unsigned short d; unsigned char n, on; } song_ev_t;\n\n')
    defs = []
    for job in jobs:
        ev, sel = build_events(job['file'], job['start'], job['end'], job.get('bpm', 0))
        sym = job['sym']
        dur = (sel[-1][0] - sel[0][0]) if sel else 0
        f.write('/* 《%s》 %.1f~%.1fs @%sbpm，%d 事件，时长 %.0fs */\n'
                % (job['name'], job['start'], job['end'], job.get('bpm', 0), len(ev), dur))
        f.write('static const song_ev_t %s[] = {\n' % sym)
        for d, n, on in ev:
            f.write('{%d,%d,%d},\n' % (d, n, on))
        f.write('};\n\n')
        defs.append((job['name'], sym, len(ev)))
    f.write('typedef struct { const char *name; const song_ev_t *ev; int len; } song_def_t;\n')
    f.write('#define SONG_COUNT %d\n' % len(defs))
    f.write('static const song_def_t g_songs[SONG_COUNT] = {\n')
    for name, sym, n in defs:
        f.write('    {"%s", %s, (int)(sizeof %s / sizeof %s[0])},\n' % (name, sym, sym, sym))
    f.write('};\n')
    f.close()
    for name, sym, n in defs:
        print('%-12s -> %-12s %d events' % (name, sym, n))
    print('song_data.h written: %d songs' % len(defs))

if __name__ == '__main__':
    main()
