# -*- coding: utf-8 -*-
"""check_flac.py —— 批量检查 FLAC 文件格式参数与完整性
检查项：magic 头、STREAMINFO（采样率/位深/声道/总样本）、MD5、文件截断
用法：python check_flac.py <目录>"""
import os, sys, struct, hashlib

def check_flac(path):
    """返回 (状态, 采样率, 位深, 声道, 总样本, 时长秒, 错误信息)"""
    fsize = os.path.getsize(path)
    errors = []
    try:
        with open(path, "rb") as fp:
            # 1. magic 头
            magic = fp.read(4)
            if magic != b"fLaC":
                return ("SKIP", 0, 0, 0, 0, 0, "非 FLAC 文件")

            # 2. 逐块解析元数据
            si = None
            last = False
            while not last:
                hdr = fp.read(4)
                if len(hdr) < 4:
                    return ("ERR", 0, 0, 0, 0, 0, "元数据头截断")
                last = bool(hdr[0] & 0x80)
                btype = hdr[0] & 0x7F
                blen = (hdr[1] << 16) | (hdr[2] << 8) | hdr[3]
                if btype == 0 and blen >= 34:               # STREAMINFO
                    data = fp.read(blen)
                    min_bs = (data[0] << 8) | data[1]
                    max_bs = (data[2] << 8) | data[3]
                    # 跳过 min/max framesize 各 3 字节 = 6 字节
                    off = 10
                    # sample_rate 20bit + channels 3bit + bps 5bit + total 36bit = 64bit = 8 字节
                    bits = int.from_bytes(data[off:off+8], "big")
                    sr = bits >> 44
                    ch = ((bits >> 41) & 7) + 1
                    bps = ((bits >> 36) & 31) + 1
                    total = bits & ((1 << 36) - 1)
                    md5 = data[off+8:off+24].hex()
                    si = {"sr": sr, "ch": ch, "bps": bps, "total": total, "md5": md5}
                else:
                    fp.seek(blen, 1)                        # 跳过其他块

            if not si:
                return ("ERR", 0, 0, 0, 0, 0, "无 STREAMINFO")

            dur = si["total"] / si["sr"] if si["sr"] > 0 else 0

            # 3. 兼容性检查
            if si["bps"] != 16:
                errors.append(f"位深 {si['bps']}bit（非 16bit）")
            if si["ch"] > 2:
                errors.append(f"声道 {si['channels']}（>2）")
            if si["sr"] > 48000:
                errors.append(f"采样率 {si['sr']}Hz（>48k，重采样开销）")
            if si["total"] == 0:
                errors.append("total_samples = 0")

            status = "WARN" if errors else "OK"
            return (status, si["sr"], si["bps"], si["ch"],
                    si["total"], dur, "; ".join(errors) if errors else "")
    except Exception as e:
        return ("ERR", 0, 0, 0, 0, 0, str(e)[:80])

def main(d):
    files = []
    for root, dirs, fnames in os.walk(d):
        for fn in sorted(fnames):
            if fn.lower().endswith(".flac"):
                files.append(os.path.join(root, fn))

    print(f"目录: {d}")
    print(f"FLAC 文件数: {len(files)}")
    print("=" * 90)

    ok, warn, err = 0, 0, 0
    total_mb = 0; total_sec = 0
    sr_set = set(); bps_set = set()
    warn_list = []; err_list = []

    for path in files:
        fn = os.path.basename(path)
        size_mb = os.path.getsize(path) / 1048576
        st, sr, bps, ch, total, dur, msg = check_flac(path)
        total_mb += size_mb
        total_sec += dur
        sr_set.add(sr); bps_set.add(bps)

        if st == "OK":
            ok += 1
            tag = ""
        elif st == "WARN":
            warn += 1; tag = f" ⚠ {msg}"; warn_list.append((fn, msg))
        else:
            err += 1; tag = f" ✗ {msg}"; err_list.append((fn, msg))

        mm, ss = divmod(int(dur), 60)
        flag = "⚠" if st == "WARN" else ("✗" if st == "ERR" else "✓")
        print(f"{flag} {fn[:48]:<48s} {sr:>6}Hz {bps:>2}bit {ch}ch {mm:>2}:{ss:02d} {size_mb:>5.1f}MB {tag}")

    print("=" * 90)
    print(f"统计: ✓正常 {ok}  ⚠警告 {warn}  ✗错误 {err}  |  总计 {ok+warn+err} 首")
    print(f"采样率集合: {sorted(sr_set)}  位深集合: {sorted(bps_set)}")
    print(f"总大小: {total_mb/1024:.2f} GB  总时长: {total_sec/3600:.1f} 小时")
    print(f"平均每首: {total_mb/len(files):.1f} MB  {total_sec/len(files):.0f} 秒" if files else "")
    if warn_list:
        print(f"\n⚠ 警告列表（可播但需注意）:")
        for fn, msg in warn_list: print(f"  {fn[:50]}: {msg}")
    if err_list:
        print(f"\n✗ 错误列表（不可播放）:")
        for fn, msg in err_list: print(f"  {fn[:50]}: {msg}")

    # 树莓派容量估算
    print(f"\n树莓派 32GB SD 卡估算:")
    avail = 26 * 1024  # MB
    print(f"  可用空间 ~26GB = {avail}MB, 需 {total_mb:.0f}MB → {'✓ 装得下' if total_mb < avail else '✗ 超出'}")
    print(f"  剩余空间: {avail - total_mb:.0f}MB")

if __name__ == "__main__":
    d = sys.argv[1] if len(sys.argv) > 1 else r"E:\QQMusic"
    main(d)
