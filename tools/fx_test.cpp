/* tools/fx_test.cpp —— 音效引擎离线测量（不依赖音频设备）
 *
 * 编译（在 epiano 目录下）：
 *   g++ -O2 -std=c++17 -I. -o fx_test.exe tools/fx_test.cpp
 * 运行：fx_test.exe
 *
 * 对每个预置输出：
 *   1) 纯 EQ 频响（关闭混响后测，含该预置的补偿增益）与响度（粉红噪声 A 计权）
 *   2) 混响：衰减时间 RT60 估计、停音后 20ms 内的湿声电平
 *   3) 加宽：仅左声道输入时右声道串入量
 *   4) 余量：链路最坏电平三音叠加输入时的最大输出电平
 *   5) 切换平滑度：经 fx_apply 切入/切出该预置时，样本间最大跳变
 *      相对正弦本身自然跳变的倍数（应接近 1，无明显尖峰）；以及渐变
 *      期间连续切换的情况 */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <vector>
#include "fx_engine.h"

static const double FS = 44100.0;

static double rms_ch(const std::vector<int32_t> &v, long f0, long f1, int ch)
{
    double s = 0; long n = 0;
    for (long i = f0; i < f1; i++) { double x = v[2 * i + ch] / 32768.0; s += x * x; n++; }
    return n ? sqrt(s / n) : 0;
}
static double db(double x) { return x > 1e-12 ? 20.0 * log10(x) : -240.0; }

/* 生成正弦交织 int32。mode：0 = L/R 同相；1 = 仅 L；2 = 60/1000/7000Hz 三音叠加 */
static void gen(std::vector<int32_t> &v, long frames, double f, double amp, int mode)
{
    v.assign((size_t)frames * 2, 0);
    for (long i = 0; i < frames; i++) {
        double a, b;
        if (mode == 0)      { a = b = amp * sin(2 * FX_PI * f * i / FS); }
        else if (mode == 1) { a = amp * sin(2 * FX_PI * f * i / FS); b = 0; }
        else { a = b = amp * (sin(2 * FX_PI * f * i / FS)
                            + sin(2 * FX_PI * 1000.0 * i / FS)
                            + sin(2 * FX_PI * 7000.0 * i / FS)); }
        v[2 * i] = (int32_t)(a * 32767); v[2 * i + 1] = (int32_t)(b * 32767);
    }
}
/* 生成左右独立的伪随机噪声（测混响用：单频正弦在梳状滤波器的某些频点上
 * 会因相位叠加忽高忽低，不能代表混响的整体电平） */
static void gen_noise(std::vector<int32_t> &v, long frames, double amp)
{
    v.assign((size_t)frames * 2, 0);
    uint32_t s = 12345u;
    for (long i = 0; i < frames; i++) {
        s = s * 1664525u + 1013904223u; double a = (double)(int32_t)(s & 0xFFFF) - 32768.0;
        s = s * 1664525u + 1013904223u; double b = (double)(int32_t)(s & 0xFFFF) - 32768.0;
        v[2 * i] = (int32_t)(a / 32768.0 * amp * 32767); v[2 * i + 1] = (int32_t)(b / 32768.0 * amp * 32767);
    }
}
/* 生成左右独立的粉红噪声（-3dB/倍频程，接近音乐的平均频谱），测响度用。
 * 滤波器为 Paul Kellet 的经典近似 */
static void gen_pink(std::vector<int32_t> &v, long frames, double amp)
{
    v.assign((size_t)frames * 2, 0);
    uint32_t s = 777u;
    double b[2][7] = {{0}}, ps = 0;
    for (long i = 0; i < frames; i++) {
        double o[2];
        for (int c = 0; c < 2; c++) {
            s = s * 1664525u + 1013904223u;
            double w = (double)(int32_t)(s & 0xFFFF) / 32768.0;
            b[c][0] = 0.99886 * b[c][0] + w * 0.0555179;
            b[c][1] = 0.99332 * b[c][1] + w * 0.0750759;
            b[c][2] = 0.96900 * b[c][2] + w * 0.1538520;
            b[c][3] = 0.86650 * b[c][3] + w * 0.3104856;
            b[c][4] = 0.55000 * b[c][4] + w * 0.5329522;
            b[c][5] = -0.7616 * b[c][5] - w * 0.0168980;
            o[c] = b[c][0] + b[c][1] + b[c][2] + b[c][3] + b[c][4] + b[c][5] + b[c][6] + w * 0.5362;
            b[c][6] = w * 0.115926;
            ps += o[c] * o[c];
        }
        v[2 * i] = (int32_t)o[0]; v[2 * i + 1] = (int32_t)o[1];
        (void)amp;
    }
    /* 归一化到指定 RMS（左右合计） */
    double rms = sqrt(ps / (2.0 * frames)), g = amp * 32767.0 / rms;
    for (size_t i = 0; i < v.size(); i++) v[i] = (int32_t)(v[i] * g);
}
/* A 计权滤波器（人耳灵敏度的粗略近似），响度测量用。
 * 模拟原型 k·s^4 / ((s+w1)^2 (s+w2)(s+w3)(s+w4)^2)，w1..w4 对应
 * 20.6 / 107.7 / 737.9 / 12194 Hz；双线性变换后为 6 个一阶节的级联
 * （前 4 节分子 2fs(1-z^-1)，后 2 节分子 (1+z^-1)），k 使 1kHz 处增益为 1。
 * 只用于测量，不属于音效引擎 */
typedef struct { double b0[6], b1[6], a1[6], x1[6], y1[6], k; } aw_t;
static void aw_init(aw_t *w, double fs)
{
    static const double F[6] = { 20.598997, 20.598997, 107.65265, 737.86223, 12194.217, 12194.217 };
    double w0 = 2 * FX_PI * 1000.0;
    w->k = 1.0;
    for (int i = 0; i < 6; i++) {
        double om = 2 * FX_PI * F[i], a0 = 2 * fs + om, c = (i < 4) ? 2 * fs : 1.0;
        w->b0[i] = c / a0; w->b1[i] = (i < 4) ? -c / a0 : c / a0; w->a1[i] = (om - 2 * fs) / a0;
        w->x1[i] = w->y1[i] = 0.0;
        w->k *= sqrt(w0 * w0 + om * om);
    }
    w->k /= w0 * w0 * w0 * w0;
}
static double aw_run(aw_t *w, double x)
{
    for (int i = 0; i < 6; i++) {
        double y = w->b0[i] * x + w->b1[i] * w->x1[i] - w->a1[i] * w->y1[i];
        w->x1[i] = x; w->y1[i] = y; x = y;
    }
    return x * w->k;
}
/* 矢量经 A 计权后的左右合计 RMS（f0 起算） */
static double rms_aw(const std::vector<int32_t> &v, long f0, long f1)
{
    aw_t w[2]; aw_init(&w[0], FS); aw_init(&w[1], FS);
    double s = 0; long n = 0;
    for (long i = 0; i < f1; i++) for (int c = 0; c < 2; c++) {
        double y = aw_run(&w[c], v[2 * i + c] / 32768.0);
        if (i >= f0) { s += y * y; n++; }
    }
    return n ? sqrt(s / n) : 0;
}

/* 用给定状态把 in 处理到 out（状态跨调用延续） */
static void proc(fx_state_t *st, const std::vector<int32_t> &in, std::vector<int32_t> &out)
{
    out.resize(in.size());
    for (size_t i = 0; i < in.size(); i += 2) {
        float l = in[i] / 32768.0f, r = in[i + 1] / 32768.0f;
        fx_state_process(st, &l, &r, 1);
        out[i] = (int32_t)lrintf(l * 32768.0f); out[i + 1] = (int32_t)lrintf(r * 32768.0f);
    }
}

int main(void)
{
    static const double FR[] = { 31.5, 45, 63, 90, 125, 200, 300, 500, 800, 1000,
                                 2000, 3200, 5000, 8000, 11000, 16000 };
    const int NF = (int)(sizeof FR / sizeof FR[0]);
    std::vector<int32_t> in, on, off;
    fx_state_t st;

    printf("%-10s", "频率Hz");
    for (int k = 0; k < NF; k++) printf("%7.0f", FR[k]);
    printf("\n");

    /* A 计权滤波器自检（标准值：20Hz -50.4，100Hz -19.1，1kHz 0，4kHz +1.0 dB） */
    {
        static const double SF[4] = { 20, 100, 1000, 4000 };
        printf("A计权自检：");
        for (int k = 0; k < 4; k++) {
            gen(in, 44100, SF[k], 0.25, 0);
            printf(" %.0fHz=%+.1fdB", SF[k], db(rms_aw(in, 22050, 44100)) - db(0.25 / sqrt(2.0)));
        }
        printf("\n");
    }

    for (int p = 1; p < FX_PRESET_N; p++) {
        const fx_preset_t *pr = &g_fx_presets[p];
        printf("\n=== [%d] %s ===\n", p, pr->name);

        /* 1) 纯 EQ 频响 */
        printf("%-10s", "频响dB");
        for (int k = 0; k < NF; k++) {
            fx_state_init(&st, p, FS);
            st.wet = 0.0f;
            gen(in, 66150, FR[k], 0.25, 0);
            proc(&st, in, on);
            printf("%7.1f", db(rms_ch(on, 44100, 66150, 0)) - db(0.25 / sqrt(2.0)));
        }
        printf("\n");

        /* 1.5) 响度：粉红噪声稳态输出相对输入的 A 计权电平（预置间应接近 0dB） */
        fx_state_init(&st, p, FS);
        gen_pink(in, 88200, 0.12);
        proc(&st, in, on);
        printf("响度：粉红噪声 A计权 输出/输入 = %+.1f dB\n",
               db(rms_aw(on, 44100, 88200)) - db(rms_aw(in, 44100, 88200)));

        /* 3) 加宽（仅左声道输入） */
        fx_state_init(&st, p, FS);
        st.wet = 0.0f;
        gen(in, 44100, 1000, 0.25, 1);
        proc(&st, in, on);
        double wl = rms_ch(on, 30870, 44100, 0), wr = rms_ch(on, 30870, 44100, 1);
        printf("加宽：仅左输入时 右/左 = %.1f dB（预置宽度 %.2f）\n", db(wr) - db(wl), pr->width);

        /* 2) 混响 */
        if (pr->room > 0.0f) {
            fx_state_init(&st, p, FS);
            gen_noise(in, 44100, 0.25);
            proc(&st, in, on);
            gen(in, 132300, 1000, 0.0, 0);
            proc(&st, in, off);
            double steady = rms_ch(on, 35280, 44100, 0);
            double early  = rms_ch(off, 0, 882, 0);
            double ta = -1, tb = -1;
            /* 以混响自身起始电平为基准，取衰减 10dB → 30dB 的时间段折算 RT60
             * （不能以稳态为基准：湿声本身就低于稳态十几 dB，区间会被截短） */
            for (long t = 0; t + 882 <= 132300; t += 882) {
                double lv = db(rms_ch(off, t, t + 882, 0)) - db(early);
                if (ta < 0 && lv <= -10) ta = t / FS;
                if (tb < 0 && lv <= -30) { tb = t / FS; break; }
            }
            if (ta >= 0 && tb >= 0)
                printf("混响：RT60 约 %.2f 秒，停音后湿声电平 %.1f dB（相对稳态）\n", 3.0 * (tb - ta), db(early) - db(steady));
            else
                printf("混响：3 秒内未衰减 30dB，停音后湿声电平 %.1f dB（相对稳态）\n", db(early) - db(steady));
        } else {
            printf("混响：无\n");
        }

        /* 4) 余量：链路最坏电平——固定余量 0.38 × 编码器最大音量 2.0 倍 = 0.76 满幅，
         *    用 60/1000/7000Hz 三音各 0.25（峰值 0.75）模拟；超过 -2.5dBFS 的部分
         *    由后级软限幅（门限 24576）处理 */
        fx_state_init(&st, p, FS);
        gen(in, 132300, 60, 0.25, 2);
        proc(&st, in, on);
        double pk = 0; int bad = 0;
        for (size_t i = 44100 * 2; i < on.size(); i++) {
            double x = on[i] / 32768.0;
            if (!(x == x)) bad++;
            if (fabs(x) > pk) pk = fabs(x);
        }
        printf("余量：链路最坏电平三音输入 → 最大输出 %.1f dBFS%s\n", db(pk), bad ? "  !! 出现非有限值" : "");

        /* 5) 切换平滑度 */
        fx_init(FS);
        const int BLK = 2048, NB = 40;
        std::vector<int32_t> blk((size_t)BLK * 2), all;
        double amp = 0.5;
        long frames = (long)NB * BLK;
        gen(in, frames, 1000, amp, 0);
        for (int b = 0; b < NB; b++) {
            if (b == 5) g_fx_req = p;
            if (b == 15) g_fx_req = 0;
            for (int i = 0; i < BLK * 2; i++) blk[i] = in[(size_t)b * BLK * 2 + i];
            fx_apply(blk.data(), BLK);
            all.insert(all.end(), blk.begin(), blk.end());
        }
        double natural = 2 * FX_PI * 1000.0 / FS * amp * 32768.0;
        double md = 0;
        for (size_t i = 2; i < all.size(); i += 2) {
            double d = fabs((double)all[i] - all[i - 2]);
            if (d > md) md = d;
        }
        printf("切换：样本间最大跳变为正弦自然跳变的 %.2f 倍\n", md / natural);

        /* 5b) 渐变期间连续切换：第 5 块切入本预置，第 6 块（渐变未结束）改切
         *     其它预置，第 15 块切回关闭；请求应被挂起到渐变结束，不能有跳变 */
        fx_init(FS);
        int other = (p == 1) ? 3 : 1;
        all.clear();
        for (int b = 0; b < NB; b++) {
            if (b == 5) g_fx_req = p;
            if (b == 6) g_fx_req = other;
            if (b == 15) g_fx_req = 0;
            for (int i = 0; i < BLK * 2; i++) blk[i] = in[(size_t)b * BLK * 2 + i];
            fx_apply(blk.data(), BLK);
            all.insert(all.end(), blk.begin(), blk.end());
        }
        md = 0;
        for (size_t i = 2; i < all.size(); i += 2) {
            double d = fabs((double)all[i] - all[i - 2]);
            if (d > md) md = d;
        }
        printf("连续切换：样本间最大跳变为正弦自然跳变的 %.2f 倍\n", md / natural);
    }
    return 0;
}
