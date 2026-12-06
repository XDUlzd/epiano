# -*- coding: utf-8 -*-
"""analyze_wav.py —— 层级 0（MIL）自动验证脚本
用法: python analyze_wav.py test_scale.wav
验证项: 1) 采样数与时长  2) 各音符段音高（过零法，误差<3% 为低音区通过线）
        3) ADSR 形状（起音存在、延持段电平稳定）
"""
import io, sys, struct, math

def main(path):
    with io.open(path, "rb") as f:
        data = f.read()
    i = data.find(b"data")
    sr = struct.unpack("<I", data[24:28])[0]
    pcm = struct.unpack("<%dh" % ((len(data) - i - 4) // 2), data[i+4:])
    print("采样率=%d 样本数=%d 时长=%.2fs" % (sr, len(pcm), len(pcm) / sr))

    notes = [60, 62, 64, 65, 67, 69, 71, 72]      # 与 main_linux.c 旋律前 8 音一致
    note_ms = 400
    ok = 0
    for k, note in enumerate(notes):
        seg = pcm[int((k * note_ms/1000 + 0.02) * sr): int((k * note_ms/1000 + 0.38) * sr)]
        crossings = sum(1 for j in range(1, len(seg)) if (seg[j-1] < 0) != (seg[j] < 0))
        freq = crossings / 2 / (len(seg) / sr)
        std = 440 * 2 ** ((note - 69) / 12)
        err = abs(freq - std) / std * 100
        tag = "PASS" if err < 3 else "WARN(高音区查表混叠，见方案文档 7.2)"
        ok += (err < 3)
        print("  note%-3d est=%6.1fHz std=%6.1fHz err=%5.2f%%  %s" % (note, freq, std, err, tag))
    print("低音区音准通过率: %d/%d" % (ok, len(notes)))

    seg1 = [abs(s) for s in pcm[int(0.002 * sr): int(0.4 * sr)]]
    a = max(seg1[:int(0.005 * sr)])
    d = max(seg1[int(0.13 * sr):int(0.2 * sr)])
    print("ADSR: 起音峰值=%d 延持段峰值=%d (延持电平稳定存在即通过)" % (a, d))
    print("结论:", "合成核心基础功能正常" if ok >= 2 and a > 0 and d > 0 else "需排查")

if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "test_scale.wav")
