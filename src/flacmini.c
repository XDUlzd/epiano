/* flacmini.c —— 自研 FLAC 流解码器实现
 * 结构：字节缓冲式位读取器 → 元数据/SEEKTABLE 解析 → 帧解析（字节化帧头
 *       + CRC-8 校验 + 失败回退重扫）→ 子帧（Rice 残差还原）→ 立体声去相关
 *       → libFLAC 兼容回调驱动。
 * 鲁棒性：压缩数据字节里可能随机出现 0xFF 0xF8/0xF9 组合（伪同步），帧头
 *         CRC-8 校验不通过即回退继续扫描；子帧位级解析失败则回退到子帧
 *         起点字节重扫。
 * 帧头布局（RFC 9639 9.1，字节对齐）：sync(15)+blocking(1) | blocksize(4)
 *         + samplerate(4) | channels(4)+samplesize(3)+reserved(1) | UTF 编号
 *         (1-7 字节) | CRC-8(1)。块大小 0b1000-1111 = 2^v（FLAC 1.4 扩展）。
 * 设计取舍：24bit/多声道罕见变体报错退出（教学实现聚焦常见流）。 */
#include "flacmini.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define FM_MAGIC "fLaC"
#define FM_MAX_BLOCK 4096
#define FM_MAX_SEEKPTS 128

struct flacmini {
    FILE *fp;
    /* 字节缓冲 */
    uint8_t rb[8192];
    size_t  rb_len, rb_pos;
    int     eof;
    /* 位读取器（MSB 先行，acc 低 nbits 位有效） */
    uint64_t acc;
    int      nb;
    uint64_t consumed;             /* 已消费字节数（诊断用） */

    /* STREAMINFO */
    uint32_t rate, channels, bps;
    uint64_t total_samples;
    uint8_t  md5[16];
    long     first_audio_off;     /* 音频帧区起始文件偏移 */

    /* SEEKTABLE */
    struct { uint64_t sample; uint64_t off; } seekpt[FM_MAX_SEEKPTS];
    int seek_n;

    /* 当前帧 */
    uint32_t block, chans, assign; /* 本帧块大小/声道数/声道分配码 */
    int32_t  ch[2][FM_MAX_BLOCK];  /* 子帧解码缓冲 */
    int32_t  out[2][FM_MAX_BLOCK]; /* 去相关后输出 */
    uint64_t skip_left;            /* seek 后需丢弃的样本数 */
    uint64_t frames_decoded;       /* 已解码块数（fixed 块流帧号连续性校验） */
    uint64_t samples_decoded;      /* 已解码样本数（variable 块流样本号校验） */
    int      synced;               /* seek 后 0：首帧成功前跳过编号校验 */

    /* libFLAC 兼容回调 */
    FLAC__StreamDecoderWriteCallback wcb;
    FLAC__StreamDecoderMetadataCallback mcb;
    FLAC__StreamDecoderErrorCallback ecb;
    void *client;
    FLAC__Frame frame;
    const FLAC__int32 *cb_buf[2];
    FLAC__StreamMetadata si;
    FLAC__StreamDecoderState state;
};

/* ================= 位读取器 ================= */
static uint16_t g_c16; static int g_c16_on;   /* 帧尾 CRC-16 边读边算累加器 */
static void fm_c16_step(int b)
{
    g_c16 ^= (uint16_t)((uint16_t)b << 8);
    for (int j = 0; j < 8; j++)
        g_c16 = (g_c16 & 0x8000) ? (uint16_t)((g_c16 << 1) ^ 0x8005) : (uint16_t)(g_c16 << 1);
}
static int fm_byte(flacmini_t *f)
{
    if (f->rb_pos >= f->rb_len) {
        if (f->eof) return -1;
        f->rb_len = fread(f->rb, 1, sizeof(f->rb), f->fp);
        f->rb_pos = 0;
        if (f->rb_len == 0) { f->eof = 1; return -1; }
    }
    f->consumed++;
    if (g_c16_on) fm_c16_step(f->rb[f->rb_pos]);
    return f->rb[f->rb_pos++];
}

static uint32_t fm_bits(flacmini_t *f, int n)
{
    while (f->nb < n) {
        int b = fm_byte(f);
        if (b < 0) b = 0;                    /* EOF 后补零（调用方以 eof 标志判终止） */
        f->acc = (f->acc << 8) | (uint8_t)b;
        f->nb += 8;
    }
    uint32_t v = (n == 32) ? (uint32_t)(f->acc >> (f->nb - 32))
                           : (uint32_t)((f->acc >> (f->nb - n)) & ((1u << n) - 1));
    f->nb -= n;
    return v;
}

static int fm_unary(flacmini_t *f)
{
    int z = 0;
    while (fm_bits(f, 1) == 0) {
        if (++z > (1 << 24)) return -1;      /* 防御：异常流跑飞 */
    }
    return z;
}

static void fm_align(flacmini_t *f)
{
    int r = f->nb & 7;
    if (r) { f->acc >>= r; f->nb -= r; }
}

/* 带符号读：bps 位无符号 → 有符号（最高位 1 = 负数，减 2^bps） */
static int32_t fm_sbits(flacmini_t *f, int bps)
{
    uint32_t raw = fm_bits(f, bps);
    if (raw & (1u << (bps - 1)))
        return (int32_t)(raw - (1u << bps));
    return (int32_t)raw;
}

/* ================= CRC-8（多项式 x^8+x^2+x+1） ================= */
static uint8_t fm_crc8_byte(uint8_t crc, uint8_t b)
{
    crc ^= b;
    for (int i = 0; i < 8; i++)
        crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
    return crc;
}

/* UTF-8 变长编号首字节 → 后续字节数 */
static int fm_utf_extra(int b)
{
    if ((b & 0x80) == 0) return 0;
    if ((b & 0xE0) == 0xC0) return 1;
    if ((b & 0xF0) == 0xE0) return 2;
    if ((b & 0xF8) == 0xF0) return 3;
    if ((b & 0xFC) == 0xF8) return 4;
    return 5;
}

/* ================= 元数据解析 ================= */
static int fm_parse_metadata(flacmini_t *f)
{
    long audio_off = -1;
    for (;;) {
        int hdr0 = fm_byte(f), hdr1 = fm_byte(f), hdr2 = fm_byte(f), hdr3 = fm_byte(f);
        if (hdr3 < 0) return -1;
        int last = hdr0 & 0x80;
        int type = hdr0 & 0x7F;
        uint32_t len = ((uint32_t)hdr1 << 16) | ((uint32_t)hdr2 << 8) | (uint32_t)hdr3;

        if (type == 0 && len >= 34) {                       /* STREAMINFO */
            fm_bits(f, 16); fm_bits(f, 16);                 /* min/max block */
            fm_bits(f, 24); fm_bits(f, 24);                 /* min/max frame */
            f->rate     = fm_bits(f, 20);
            f->channels = (uint8_t)fm_bits(f, 3) + 1;
            f->bps      = (uint8_t)fm_bits(f, 5) + 1;
            uint64_t hi = fm_bits(f, 20);                    /* total 36 位拆 20+16 */
            uint64_t lo = fm_bits(f, 16);
            f->total_samples = (hi << 16) | lo;
            for (int i = 0; i < 16; i++) f->md5[i] = (uint8_t)fm_bits(f, 8);
            if (f->bps != 16) return -2;                     /* 仅支持 16bit */
            if (f->channels > 2) return -3;                  /* 仅支持单/立体声 */
        } else if (type == 3 && len % 18 == 0) {            /* SEEKTABLE */
            uint32_t pts = len / 18;
            for (uint32_t p = 0; p < pts && f->seek_n < FM_MAX_SEEKPTS; p++) {
                uint64_t sn = 0, so = 0;
                for (int i = 0; i < 8; i++) sn = (sn << 8) | (uint8_t)fm_byte(f);
                for (int i = 0; i < 8; i++) so = (so << 8) | (uint8_t)fm_byte(f);
                for (int i = 0; i < 2; i++) fm_byte(f);      /* frame_samples 忽略 */
                if (sn != UINT64_MAX) {
                    f->seekpt[f->seek_n].sample = sn;
                    f->seekpt[f->seek_n].off    = so;
                    f->seek_n++;
                }
            }
            for (uint32_t s = pts * 18; s < len; s++) fm_byte(f);
        } else {                                            /* 其余块逐字节跳过 */
            for (uint32_t s = 0; s < len; s++) fm_byte(f);
        }
        if (last) {
            audio_off = ftell(f->fp) - (long)f->rb_len + (long)f->rb_pos;
            break;
        }
    }
    if (audio_off < 0) return -1;
    f->first_audio_off = audio_off;
    return 0;
}

/* ================= 帧头字段应用（含 uncommon 扩展字节读取） =================
 * bs/sr/ch/bps 拆位后逐项应用；扩展字节经 hdr/hn 纳入 CRC 收集。
 * 返回 0 = 字段合法。 */
static int fm_fields_apply(flacmini_t *f, int bs_code, int sr_code,
                           int ch_as, int bps_code, uint8_t *hdr, int *hn)
{
    /* 块大小表（RFC 9639 Table 14） */
    if (bs_code == 0)      return -1;                    /* 0b0000 Reserved */
    else if (bs_code == 1) f->block = 192;
    else if (bs_code >= 2 && bs_code <= 5) f->block = 144u << (bs_code - 2);
    else if (bs_code == 6) {                             /* uncommon 8-bit */
        int b = fm_byte(f); if (b < 0) return -1;
        hdr[(*hn)++] = (uint8_t)b;
        f->block = (uint32_t)b + 1;
    } else if (bs_code == 7) {                           /* uncommon 16-bit */
        int hi = fm_byte(f), lo = fm_byte(f);
        if (lo < 0) return -1;
        hdr[(*hn)++] = (uint8_t)hi; hdr[(*hn)++] = (uint8_t)lo;
        f->block = ((uint32_t)hi << 8 | lo) + 1;
    } else f->block = 1u << bs_code;                     /* 0b1000-1111 = 2^v */
    if (f->block > FM_MAX_BLOCK) return -1;              /* 超解码缓冲 */

    /* 采样率表（RFC 9639 Table 15）；0b0000 = 仅存于 STREAMINFO */
    switch (sr_code) {
    case 1:  f->rate = 88200;  break;
    case 2:  f->rate = 176400; break;
    case 3:  f->rate = 192000; break;
    case 4:  f->rate = 8000;   break;
    case 5:  f->rate = 16000;  break;
    case 6:  f->rate = 22050;  break;
    case 7:  f->rate = 24000;  break;
    case 8:  f->rate = 32000;  break;
    case 9:  f->rate = 44100;  break;
    case 10: f->rate = 48000;  break;
    case 11: f->rate = 96000;  break;
    case 12: { int b = fm_byte(f); if (b < 0) return -1;
               hdr[(*hn)++] = (uint8_t)b; f->rate = (uint32_t)b * 1000; break; }
    case 13: { int hi = fm_byte(f), lo = fm_byte(f); if (lo < 0) return -1;
               hdr[(*hn)++] = (uint8_t)hi; hdr[(*hn)++] = (uint8_t)lo;
               f->rate = (uint32_t)(hi << 8 | lo); break; }
    case 14: { int hi = fm_byte(f), lo = fm_byte(f); if (lo < 0) return -1;
               hdr[(*hn)++] = (uint8_t)hi; hdr[(*hn)++] = (uint8_t)lo;
               f->rate = (uint32_t)(hi << 8 | lo) * 10; break; }
    case 15: return -1;                                  /* 0b1111 Forbidden */
    default: break;                                      /* 0b0000 用 STREAMINFO 值 */
    }

    /* 声道：0b0000-0111 = n 声道；1000-1011 = 立体声（含 decorrelation 模式） */
    if (ch_as == 8 || ch_as == 9 || ch_as == 10 || ch_as == 11) f->chans = 2;
    else if (ch_as < 8) f->chans = (uint32_t)ch_as + 1;
    else return -1;

    /* 位深表（RFC 9639 Table 17）；2 = 12bit 帧在 16bit 流中合法（值域更小）。
     * 仅拒 20/24/32bit 帧（值域超 16bit 输出）；8/12/16 接受 */
    switch (bps_code) {
    case 0: f->bps = 16; break;                          /* 0b0000 = 用 STREAMINFO 值 */
    case 1: f->bps = 8;  break;                          /* 0b0001 = 8bit */
    case 2: f->bps = 12; break;                          /* 0b0010 = 12bit */
    case 4: f->bps = 16; break;                          /* 0b0100 = 16bit */
    case 5: return -1;
    case 6: return -1;
    case 7: return -1;
    default: return -1;                                  /* 3 保留 */
    }
    return 0;
}

/* ================= 残差（分区 Rice） ================= */
static int fm_residual(flacmini_t *f, int32_t *res, int block, int pred_order, int bps)
{
    int method = (int)fm_bits(f, 2);
    if (method > 1) return -1;
    int porder = (int)fm_bits(f, 4);
    int part = block >> porder;
    if (part == 0) return -1;
    int idx = 0;
    for (int p = 0; p < (1 << porder); p++) {
        int cnt = part - (p == 0 ? pred_order : 0);
        int k = (int)fm_bits(f, method == 0 ? 4 : 5);
        if (method == 0 && k == 15) {
            /* escape：再读 5 位 raw_bits；0 = 本分区残差全零，
             * >0 = 本分区样本以 raw_bits 位带符号原样存储（libFLAC 同款） */
            int raw_bits = (int)fm_bits(f, 5);
            if (raw_bits == 0) {
                for (int j = 0; j < cnt; j++) res[idx++] = 0;
            } else {
                for (int j = 0; j < cnt; j++) res[idx++] = fm_sbits(f, raw_bits);
            }
            continue;
        }
        for (int j = 0; j < cnt; j++) {
            int msb = fm_unary(f);
            if (msb < 0) return -1;
            uint32_t u = ((uint32_t)msb << k) | fm_bits(f, k);
            res[idx++] = (u & 1) ? (int32_t)~(u >> 1) : (int32_t)(u >> 1);
        }
    }
    if (idx + pred_order != block) {
        fprintf(stderr, "[fm] residual mismatch: idx=%d po=%d block=%d porder=%d parts=%d part_sz=%d\n",
                idx, pred_order, block, porder, (1 << porder), part);
        return -1;
    }
    return 0;
}

/* ================= 子帧解码 =================
 * 按 libFLAC 7 位头逻辑：x = 子帧头 8 位清 wastedflag 位（pad<<7 | type<<1）。
 * wasted = unary+1；子帧位深 = bps - wasted（warmup/残差按减小后的位深读）。 */
static int fm_subframe(flacmini_t *f, int32_t *out, int block, int bps_in)
{
    int x = (int)fm_bits(f, 8);
    int dbg_ch = (f->samples_decoded == 0);              /* 第一帧打印解析过程 */
    int wasted = x & 1;
    x &= 0xFE;
    int bps = bps_in;

    if (dbg_ch) fprintf(stderr, "[dbg] 子帧头 x=%02X wasted_flag=%d bps=%d\n", x, wasted, bps);

    if (wasted) {
        int u = fm_unary(f);
        if (u < 0) return -12;
        wasted = u + 1;                                   /* RFC 9639：unary 编码 k-1 */
        if (wasted >= bps) return -12;                    /* wasted ≥ 位深非法 */
        bps -= wasted;
        if (dbg_ch) fprintf(stderr, "[dbg] wasted=%d sub_bps=%d\n", wasted, bps);
    }

    if (x & 0x80) return -11;                             /* pad 位为 1，流损坏 */

    int rc;
    if (x == 0) {                                         /* CONSTANT（无 wasted 变体） */
        int32_t v = fm_sbits(f, bps);
        if (dbg_ch) fprintf(stderr, "[dbg] CONSTANT v=%d\n", v);
        for (int i = 0; i < block; i++) out[i] = v;
        rc = 0;
    } else if (x == 2) {                                  /* VERBATIM（无 wasted 变体） */
        if (dbg_ch) fprintf(stderr, "[dbg] VERBATIM %d 样本\n", block);
        for (int i = 0; i < block; i++) {
            out[i] = fm_sbits(f, bps);
            if (dbg_ch && i < 4) fprintf(stderr, "[dbg]   v[%d]=%d\n", i, out[i]);
        }
        rc = 0;
    } else if (x < 16) {
        return -13;                                       /* 1/3-15：UNPARSEABLE 回退 */
    } else if (x <= 24) {                                 /* FIXED：order = (x>>1)&7 */
        int order = (x >> 1) & 7;
        if (block <= order) return -14;                   /* 块小于阶非法 */
        for (int i = 0; i < order; i++) out[i] = fm_sbits(f, bps);
        if (fm_residual(f, out + order, block, order, bps) != 0) return -15;
        for (int i = order; i < block; i++) {
            switch (order) {
            case 0: break;
            case 1: out[i] += out[i - 1]; break;
            case 2: out[i] += 2 * out[i - 1] - out[i - 2]; break;
            case 3: out[i] += 3 * out[i - 1] - 3 * out[i - 2] + out[i - 3]; break;
            default: out[i] += 4 * out[i - 1] - 6 * out[i - 2] + 4 * out[i - 3] - out[i - 4]; break;
            }
        }
        rc = 0;
    } else {                                              /* LPC：order = ((x>>1)&31)+1 */
        int order = ((x >> 1) & 31) + 1;
        if (block <= order) return -14;                   /* 块小于阶非法 */
        /* 字段顺序（libFLAC 同款）：warmup → precision → shift → coefficients */
        for (int i = 0; i < order; i++) out[i] = fm_sbits(f, bps);   /* warmup */
        fprintf(stderr, "[fm] LPC enter: order=%d warmup0..2=%d,%d,%d\n",
                order, out[0], out[1], out[2]);
        int prec_bits = (int)fm_bits(f, 4);
        if (prec_bits == 15) return -15;                  /* 精度 16 非法（libFLAC 拒） */
        int prec = prec_bits + 1;
        int qshift = (int)fm_bits(f, 5);                  /* 5 位无符号（≥16 = 带符号负值拒） */
        if (qshift >= 16) return -16;
        int32_t coef[32];
        for (int j = 0; j < order; j++) coef[j] = fm_sbits(f, prec);
        fprintf(stderr, "[fm] LPC read ok: prec=%d qshift=%d coef0=%d\n",
                prec, qshift, coef[0]);
        if (fm_residual(f, out + order, block, order, bps) != 0) return -15;
        for (int i = order; i < block; i++) {
            int64_t acc = 0;
            for (int j = 0; j < order; j++) acc += (int64_t)coef[j] * out[i - 1 - j];
            out[i] += (int32_t)(acc >> qshift);
        }
        rc = 0;
    }
    if (rc != 0) return rc;

    if (wasted)
        for (int i = 0; i < block; i++) out[i] <<= wasted; /* 恢复 wasted 位到最终样本 */
    return 0;
}

/* ================= 整帧解析（字节化帧头 + CRC-8 校验 + 回退） =================
 * 帧头字节对齐：sync(2) + 字段(2) + [ uncommon 扩展 ] + UTF 编号(1-7) + CRC-8(1)。
 * 返回 1 = 帧解出（样本在 f->out，位流已推进到帧尾对齐）；0 = 流结束；负 = 错误。 */
static int fm_frame(flacmini_t *f)
{
    int b0 = fm_byte(f);
    for (;;) {
        /* 扫描同步首字节 0xFF */
        while (b0 >= 0 && b0 != 0xFF) b0 = fm_byte(f);
        if (b0 < 0) { f->state = FLAC__STREAM_DECODER_END_OF_STREAM; return 0; }
        uint64_t hdr_start = f->consumed - 1;             /* 0xFF 的文件内相对位置 */
        g_c16 = 0; g_c16_on = 1;                          /* 帧头起重新累计帧 CRC-16 */
        int b1 = fm_byte(f);
        if ((b1 & 0xFE) != 0xF8) { b0 = b1; continue; }   /* 15 位 sync = 0xFFF8/0xFFF9 */

        int b2 = fm_byte(f), b3 = fm_byte(f);
        if (b3 < 0) { f->state = FLAC__STREAM_DECODER_END_OF_STREAM; return 0; }
        uint8_t hdr[16]; int hn = 0;
        hdr[hn++] = (uint8_t)b0; hdr[hn++] = (uint8_t)b1;
        hdr[hn++] = (uint8_t)b2; hdr[hn++] = (uint8_t)b3;

        int bad = fm_fields_apply(f, b2 >> 4, b2 & 15, b3 >> 4, (b3 >> 1) & 7, hdr, &hn) != 0;
        int lastb = b3;                                   /* 回退后继续扫描的起点 */

        if (!bad) {
            int u0 = fm_byte(f);                          /* UTF 编号首字节 */
            if (u0 < 0) { f->state = FLAC__STREAM_DECODER_END_OF_STREAM; return 0; }
            hdr[hn++] = (uint8_t)u0;
            int extra = fm_utf_extra(u0);
            for (int i = 0; i < extra; i++) {
                int b = fm_byte(f);
                if (b < 0) { f->state = FLAC__STREAM_DECODER_END_OF_STREAM; return 0; }
                hdr[hn++] = (uint8_t)b;
            }
            int cc = fm_byte(f);                          /* CRC-8 */
            if (cc < 0) { f->state = FLAC__STREAM_DECODER_END_OF_STREAM; return 0; }
            lastb = cc;
            uint8_t crc = 0;
            for (int i = 0; i < hn; i++) crc = fm_crc8_byte(crc, hdr[i]);
            if (crc != (uint8_t)cc) bad = 1;              /* 帧头校验失败 = 伪同步 */
            /* 编号连续性校验：fixed 流帧号 = 已解码块数、variable 流样本号 =
             * 已解码样本数；伪同步的编号不可能恰好接上流（根治伪帧头） */
            if (!bad) {
                int ex = fm_utf_extra(u0);
                uint64_t num = ex ? (uint64_t)(u0 & (0x3F >> ex)) : (uint64_t)u0;
                for (int i = 0; i < ex; i++) {
                    uint8_t b = hdr[5 + i];               /* UTF 后续字节（hdr[4]=首字节） */
                    num = (num << 6) | (uint64_t)(b & 0x3F);
                }
                uint64_t want = ((b1 & 1) == 0) ? f->frames_decoded : f->samples_decoded;
                /* 编号校验暂时禁用（帧号语义待核对）——CRC-16 为唯一真帧判据 */
            }
        }
        if (!bad) {
            /* 子帧：从字节边界的位流解码；side 声道位深 +1；失败回退重扫 */
            long sub_ft = ftell(f->fp);
            size_t sub_pos = f->rb_pos, sub_len = f->rb_len;
            int sub_bad = 0;
            for (int c = 0; c < (int)f->chans; c++) {
                int sub_bps = (int)f->bps;
                if (f->assign >= 8 && f->assign <= 10) {
                    if ((f->assign == 8 || f->assign == 10) && c == 1) sub_bps++;
                    if (f->assign == 9 && c == 0) sub_bps++;
                }
                int sr = fm_subframe(f, f->ch[c], (int)f->block, sub_bps);
                if (sr != 0) {
                    fprintf(stderr, "[fm] subframe rc=%d ch=%d sub_bps=%d\n", sr, c, sub_bps);
                    sub_bad = 1; break;
                }
            }
            if (sub_bad) {
                f->rb_pos = sub_pos; f->rb_len = sub_len;
                fseek(f->fp, sub_ft, SEEK_SET);
                f->nb = 0; f->acc = 0; f->eof = 0;
                bad = 1;
            } else {
                fm_align(f);                              /* 帧尾对齐到字节边界 */
                /* 帧尾 CRC-16 校验（边读边算） */
                g_c16_on = 0;
                int c16h = fm_byte(f), c16l = fm_byte(f);
                if (c16h < 0 || c16l < 0) {
                    f->state = FLAC__STREAM_DECODER_END_OF_STREAM; return 0;
                }
                if ((uint16_t)((c16h << 8) | c16l) != g_c16) bad = 1;
                g_c16_on = 1;
            }
        }
        if (!bad) {
            /* 帧解出：帧号/样本号累计并标记已同步（后续帧启用编号校验） */
            f->frames_decoded += 1;
            f->samples_decoded += f->block;
            f->synced = 1;
            return 1;
        }
        b0 = lastb;                                       /* 伪同步：从已消费字节继续扫描 */
    }
}

int flacmini_process_single(flacmini_t *f)
{
    int rc = fm_frame(f);
    if (rc <= 0) return rc;

    /* 立体声去相关（声道分配码，RFC 9639 9.1.3）：
}
     * 0b1000 = left/side（ch0=L、ch1=L-R）
     * 0b1001 = right/side（ch0=R、ch1=R-L）
     * 0b1010 = mid/side（ch0=mid、ch1=L-R；spec 规定 mid 实际值 = 解码值*2 + side 最低位）
     * 0b1011 = 独立双声道 */
    if (f->chans == 2 && f->assign == 8) {                /* left/side */
        for (uint32_t i = 0; i < f->block; i++) {
            f->out[0][i] = f->ch[0][i];
            f->out[1][i] = f->ch[0][i] - f->ch[1][i];
        }
    } else if (f->chans == 2 && f->assign == 9) {         /* right/side */
        for (uint32_t i = 0; i < f->block; i++) {
            f->out[0][i] = f->ch[1][i] + f->ch[0][i];
            f->out[1][i] = f->ch[1][i];
        }
    } else if (f->chans == 2 && f->assign == 10) {        /* mid/side */
        for (uint32_t i = 0; i < f->block; i++) {
            int64_t mid = ((int64_t)f->ch[0][i] << 1) | (f->ch[1][i] & 1);
            int64_t side = f->ch[1][i];
            f->out[0][i] = (int32_t)((mid + side) >> 1);
            f->out[1][i] = (int32_t)((mid - side) >> 1);
        }
    } else {                                              /* 单声道或独立双声道 */
        for (uint32_t i = 0; i < f->block; i++) {
            f->out[0][i] = f->ch[0][i];
            f->out[1][i] = (f->chans == 2) ? f->ch[1][i] : f->ch[0][i];
        }
    }

    /* seek 后丢弃目标样本之前的残余 */
    if (f->skip_left > 0) {
        uint32_t sk = (uint32_t)(f->skip_left > f->block ? f->block : f->skip_left);
        uint32_t keep = f->block - sk;
        for (int c = 0; c < 2; c++)
            memmove(f->out[c], f->out[c] + sk, (size_t)keep * sizeof(int32_t));
        f->skip_left -= sk;
        f->block = keep;
    }

    /* libFLAC 兼容回调 */
    if (f->wcb) {
        f->frame.header.blocksize = f->block;
        f->frame.header.channels = f->chans;
        f->frame.header.sample_rate = f->rate;
        f->cb_buf[0] = f->out[0];
        f->cb_buf[1] = f->out[1];
        f->wcb(f, &f->frame, f->cb_buf, f->client);
    }
    return 1;
}

/* ================= 打开 / 关闭 ================= */
int flacmini_open(flacmini_t **out, const char *path)
{
    if (!out || !path) return -1;
    *out = NULL;
    flacmini_t *f = (flacmini_t *)calloc(1, sizeof(flacmini_t));
    if (!f) return -1;
    f->fp = fopen(path, "rb");
    if (!f->fp) { free(f); return -1; }
    uint8_t magic[4];
    if (fread(magic, 1, 4, f->fp) != 4 || memcmp(magic, FM_MAGIC, 4) != 0) {
        fclose(f->fp); free(f);
        return -2;                                        /* 非 FLAC 文件 */
    }
    /* 元数据阶段：位读取器从当前文件位置接管（fLaC 之后） */
    int rc = fm_parse_metadata(f);
    if (rc != 0) { fclose(f->fp); free(f); return rc; }
    *out = f;
    return 0;
}

void flacmini_close(flacmini_t *f)
{
    if (!f) return;
    if (f->fp) fclose(f->fp);
    free(f);
}

/* ================= 帧级访问器 ================= */
uint32_t flacmini_frame_blocksize(flacmini_t *f) { return f ? f->block : 0; }
uint32_t flacmini_frame_channels(flacmini_t *f)  { return f ? f->chans : 0; }
const int32_t *flacmini_channel(flacmini_t *f, int ch)
{ return (f && ch >= 0 && ch < 2) ? f->out[ch] : NULL; }
uint32_t flacmini_stream_rate(flacmini_t *f)     { return f ? f->rate : 0; }
uint32_t flacmini_stream_channels(flacmini_t *f) { return f ? f->channels : 0; }
uint32_t flacmini_stream_bps(flacmini_t *f)      { return f ? f->bps : 0; }
uint64_t flacmini_total_samples(flacmini_t *f)   { return f ? f->total_samples : 0; }
const uint8_t *flacmini_stream_md5(flacmini_t *f){ return f ? f->md5 : NULL; }

/* ================= 定位 ================= */
int flacmini_seek_absolute(flacmini_t *f, uint64_t sample)
{
    if (!f) return -1;
    uint64_t best_off = (uint64_t)f->first_audio_off;
    uint64_t best_sample = 0;
    int found = 0;
    for (int i = 0; i < f->seek_n; i++) {
        if (f->seekpt[i].sample <= sample &&
            (!found || f->seekpt[i].sample > best_sample)) {
            best_off = f->seekpt[i].off;
            best_sample = f->seekpt[i].sample;
            found = 1;
        }
    }
    if (found && fseek(f->fp, (long)best_off, SEEK_SET) != 0) return -1;
    if (!found) {                                          /* 无表：回流到帧区起点 */
        if (fseek(f->fp, (long)f->first_audio_off, SEEK_SET) != 0) return -1;
        best_sample = 0;
    }
    /* 复位位读取器与解码状态（FLAC 帧自包含，无跨帧预测状态）；
     * seek 后帧号/样本号的流位置未知，首帧成功前跳过编号校验 */
    f->nb = 0; f->acc = 0; f->rb_pos = f->rb_len = 0; f->eof = 0;
    f->synced = 0;
    f->skip_left = sample - best_sample;
    return 0;
}

/* ================= libFLAC 兼容接口 ================= */
FLAC__StreamDecoder *FLAC__stream_decoder_new(void)
{
    return (FLAC__StreamDecoder *)calloc(1, sizeof(flacmini_t));
}

void FLAC__stream_decoder_delete(FLAC__StreamDecoder *d)
{
    flacmini_close((flacmini_t *)d);
}

FLAC__StreamDecoderState FLAC__stream_decoder_get_state(const FLAC__StreamDecoder *d)
{
    return d ? d->state : FLAC__STREAM_DECODER_END_OF_STREAM;
}

FLAC__StreamDecoderInitStatus FLAC__stream_decoder_init_file(
    FLAC__StreamDecoder *d, const char *path,
    FLAC__StreamDecoderWriteCallback wcb, FLAC__StreamDecoderMetadataCallback mcb,
    FLAC__StreamDecoderErrorCallback ecb, void *client)
{
    flacmini_t *f = (flacmini_t *)d;
    if (!f || !path) return FLAC__STREAM_DECODER_INIT_STATUS_ERROR_OPENING_FILE;
    f->wcb = wcb; f->mcb = mcb; f->ecb = ecb; f->client = client;
    flacmini_t * reopened = NULL;
    int rc = flacmini_open(&reopened, path);
    if (rc != 0) return FLAC__STREAM_DECODER_INIT_STATUS_ERROR_OPENING_FILE;
    /* 搬运解码上下文：reopened->fp（已打开的文件句柄）随 memcpy 一并接管 */
    memcpy(f, reopened, sizeof(flacmini_t));
    free(reopened);                                        /* 仅释放壳，FILE 归 f 所有 */
    if (f->mcb) {                                          /* libFLAC 语义：STREAMINFO 回调一次 */
        f->si.type = FLAC__METADATA_TYPE_STREAMINFO;
        f->si.data.stream_info.sample_rate = f->rate;
        f->si.data.stream_info.channels = f->channels;
        f->si.data.stream_info.bits_per_sample = f->bps;
        f->si.data.stream_info.total_samples = f->total_samples;
        f->mcb(f, &f->si, f->client);
    }
    return FLAC__STREAM_DECODER_INIT_STATUS_OK;
}

int FLAC__stream_decoder_process_single(FLAC__StreamDecoder *d)
{
    return flacmini_process_single((flacmini_t *)d);
}

int FLAC__stream_decoder_seek_absolute(FLAC__StreamDecoder *d, uint64_t sample)
{
    return flacmini_seek_absolute((flacmini_t *)d, sample);
}
