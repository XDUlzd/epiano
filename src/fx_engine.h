/* fx_engine.h —— 音效引擎（全局生效）
 *
 * 链路：EQ（每声道最多 FX_EQ_MAX 节双二阶滤波）→ 立体声加宽（M/S）→ 混响
 *      （Freeverb 结构：8 路并联梳状 + 4 节串联全通，左右声道延迟长度不同，
 *        单声道的琴声也能得到立体声混响）。
 *
 * - 输入输出为 int32 交织缓冲（32768 = 满幅），"关闭"预置直通、零开销。
 * - 预置只是参数表；切换时新旧两条链并行处理，按块线性交叉渐变，无咔声。
 * - 全部计算在渲染线程内完成；Web 线程只写 g_fx_req（与 g_web_volume 同模式）。
 * - 纯 C、不依赖程序其它符号，可被离线测试程序（tools/fx_test.cpp）直接包含。 */
#ifndef FX_ENGINE_H
#define FX_ENGINE_H

#include <stdint.h>
#include <string.h>
#include <math.h>

#define FX_EQ_MAX     6      /* 每声道最多 EQ 节数 */
#define FX_COMB_N     8      /* 混响梳状滤波器路数 */
#define FX_AP_N       4      /* 混响全通节数 */
#define FX_COMB_LEN   2440   /* 最长梳状延迟线：基础 1617 × 厅堂缩放 1.3 × 右声道扩展 1.05 */
#define FX_AP_LEN     760    /* 最长全通延迟线：基础 556 × 1.3 × 1.05 */
#define FX_XF_BLOCKS  3      /* 预置切换的交叉渐变块数 */
#define FX_MAX_FRAMES 4096   /* 单块最大帧数 */

typedef struct { float b0, b1, b2, a1, a2, x1, x2, y1, y2; } fxbq_t;
typedef struct { int type; float f0, q, gdb; } fxeq_t;   /* type：0 低搁架 1 高搁架 2 峰值 */

typedef struct {
    const char *name;
    int     n_eq;
    fxeq_t  eq[FX_EQ_MAX];
    float   width;    /* 立体声宽度，1.0 = 不变 */
    float   room;     /* 混响房间大小 0..1，0 = 无混响 */
    float   damp;     /* 混响阻尼 0..1（越大高频衰减越快） */
    float   wet;      /* 混响湿声电平（线性） */
    float   gain;     /* 整体补偿增益（线性），抵消 EQ 提升带来的响度变化 */
} fx_preset_t;

/* 预置表：0 号必须是"关闭"。参数依据 tools/fx_test.cpp 的离线测量校准 */
static const fx_preset_t g_fx_presets[] = {
    { "关闭",       0, { {0,    0, 0, 0} },                          1.0f, 0.0f,  0.0f, 0.0f, 1.00f },
    { "超重低音",   2, { {0,   90, 0.8f,  7.0f}, {2,   55, 1.0f,  2.5f} }, 1.0f, 0.0f,  0.0f, 0.0f, 0.80f },
    { "清澈人声",   3, { {2,  300, 1.0f, -3.0f}, {2, 3200, 1.0f,  4.0f},
                         {1, 8000, 0.7f,  2.5f} },                    1.0f, 0.0f,  0.0f, 0.0f, 0.92f },
    { "超嗨DJ",     3, { {0,  100, 0.8f,  6.0f}, {2, 1000, 0.8f, -2.5f},
                         {1, 8000, 0.7f,  5.0f} },                    1.5f, 0.0f,  0.0f, 0.0f, 0.82f },
    { "中国风",     3, { {2,  500, 1.0f, -1.5f}, {2, 2500, 1.2f,  3.0f},
                         {1, 9000, 0.7f,  2.0f} },                    1.2f, 0.25f, 0.5f, 0.90f, 0.86f },
    { "现场律动",   2, { {0,  110, 0.8f,  3.5f}, {2, 3500, 1.0f,  2.0f} }, 1.4f, 0.45f, 0.4f, 1.50f, 0.70f },
    { "虚拟音乐厅", 2, { {2,  400, 1.0f, -1.5f}, {1, 7000, 0.7f,  1.5f} }, 1.6f, 0.80f, 0.35f, 1.25f, 0.80f },
};
#define FX_PRESET_N ((int)(sizeof g_fx_presets / sizeof g_fx_presets[0]))

typedef struct {
    fxbq_t eq[2][FX_EQ_MAX];
    float  comb[2][FX_COMB_N][FX_COMB_LEN];
    int    clen[2][FX_COMB_N], cidx[2][FX_COMB_N];
    float  clp[2][FX_COMB_N];          /* 阻尼低通状态 */
    float  ap[2][FX_AP_N][FX_AP_LEN];
    int    alen[2][FX_AP_N], aidx[2][FX_AP_N];
    float  fb, damp1, damp2, wet;
    const fx_preset_t *p;
    int    preset;                     /* 预置号 */
} fx_state_t;

/* RBJ Audio EQ Cookbook 双二阶（低搁架/高搁架/峰值） */
#define FX_PI 3.14159265358979323846
static void fxbq_design(fxbq_t *b, const fxeq_t *e, double fs)
{
    double A   = pow(10.0, e->gdb / 40.0);
    double w0  = 2.0 * FX_PI * e->f0 / fs;
    double cw  = cos(w0), sw = sin(w0);
    double al  = sw / (2.0 * e->q);
    double b0, b1, b2, a0, a1, a2;
    if (e->type == 0) {                /* 低搁架 */
        double sa = 2.0 * sqrt(A) * al;
        b0 = A * ((A + 1) - (A - 1) * cw + sa);  b1 =  2.0 * A * ((A - 1) - (A + 1) * cw);
        b2 = A * ((A + 1) - (A - 1) * cw - sa);
        a0 = (A + 1) + (A - 1) * cw + sa;        a1 = -2.0 * ((A - 1) + (A + 1) * cw);
        a2 = (A + 1) + (A - 1) * cw - sa;
    } else if (e->type == 1) {         /* 高搁架 */
        double sa = 2.0 * sqrt(A) * al;
        b0 = A * ((A + 1) + (A - 1) * cw + sa);  b1 = -2.0 * A * ((A - 1) + (A + 1) * cw);
        b2 = A * ((A + 1) + (A - 1) * cw - sa);
        a0 = (A + 1) - (A - 1) * cw + sa;        a1 =  2.0 * ((A - 1) - (A + 1) * cw);
        a2 = (A + 1) - (A - 1) * cw - sa;
    } else {                           /* 峰值 */
        b0 = 1.0 + al * A;  b1 = -2.0 * cw;  b2 = 1.0 - al * A;
        a0 = 1.0 + al / A;  a1 = -2.0 * cw;  a2 = 1.0 - al / A;
    }
    b->b0 = (float)(b0 / a0); b->b1 = (float)(b1 / a0); b->b2 = (float)(b2 / a0);
    b->a1 = (float)(a1 / a0); b->a2 = (float)(a2 / a0);
    b->x1 = b->x2 = b->y1 = b->y2 = 0.0f;
}

static void fx_state_init(fx_state_t *s, int preset, double fs)
{
    const fx_preset_t *p = &g_fx_presets[preset];
    memset(s, 0, sizeof *s);
    s->p = p; s->preset = preset;
    for (int c = 0; c < 2; c++)
        for (int k = 0; k < p->n_eq; k++)
            fxbq_design(&s->eq[c][k], &p->eq[k], fs);
    if (p->room <= 0.0f) return;
    static const int CT[FX_COMB_N] = { 1116, 1188, 1277, 1356, 1422, 1491, 1557, 1617 };
    static const int AT[FX_AP_N]   = { 556, 441, 341, 225 };
    double rs = fs / 44100.0;               /* 基础延迟长度按 44.1k 给出 */
    double cs = 0.55 + 0.75 * p->room;      /* 房间越大延迟线越长 */
    double as = 0.70 + 0.50 * p->room;
    s->fb    = 0.62f + 0.30f * p->room;     /* 反馈量决定衰减时间 */
    s->damp1 = p->damp * 0.4f;
    s->damp2 = 1.0f - s->damp1;
    s->wet   = p->wet;
    for (int c = 0; c < 2; c++) {
        double sp = c ? 1.045 : 1.0;        /* 右声道延迟线略长 → 去相关的立体声混响 */
        for (int k = 0; k < FX_COMB_N; k++) {
            int L = (int)(CT[k] * cs * sp * rs);
            s->clen[c][k] = (L < 8) ? 8 : (L > FX_COMB_LEN ? FX_COMB_LEN : L);
        }
        for (int k = 0; k < FX_AP_N; k++) {
            int L = (int)(AT[k] * as * sp * rs);
            s->alen[c][k] = (L < 8) ? 8 : (L > FX_AP_LEN ? FX_AP_LEN : L);
        }
    }
}

/* 就地处理一块浮点样本（满幅 = 1.0） */
static void fx_state_process(fx_state_t *s, float *L, float *R, int n)
{
    const fx_preset_t *p = s->p;
    const int ne = p->n_eq;
    const float width = p->width, wet = s->wet, gain = p->gain;
    const float fb = s->fb, damp1 = s->damp1, damp2 = s->damp2;
    for (int i = 0; i < n; i++) {
        float l = L[i], r = R[i];
        for (int k = 0; k < ne; k++) {
            fxbq_t *b = &s->eq[0][k];
            float y = b->b0 * l + b->b1 * b->x1 + b->b2 * b->x2 - b->a1 * b->y1 - b->a2 * b->y2;
            b->x2 = b->x1; b->x1 = l; b->y2 = b->y1; b->y1 = y; l = y;
            b = &s->eq[1][k];
            y = b->b0 * r + b->b1 * b->x1 + b->b2 * b->x2 - b->a1 * b->y1 - b->a2 * b->y2;
            b->x2 = b->x1; b->x1 = r; b->y2 = b->y1; b->y1 = y; r = y;
        }
        float m = 0.5f * (l + r), sd = 0.5f * (l - r) * width;
        l = m + sd; r = m - sd;
        if (wet > 0.0f) {
            float in = 0.5f * (l + r) * 0.015f;
            float ol = 0.0f, orr = 0.0f;
            for (int k = 0; k < FX_COMB_N; k++) {
                for (int c = 0; c < 2; c++) {
                    int idx = s->cidx[c][k];
                    float y = s->comb[c][k][idx];
                    s->clp[c][k] = y * damp2 + s->clp[c][k] * damp1;
                    float v = in + s->clp[c][k] * fb;
                    /* 尾音低于 -360dBFS 即归零：非规格化小数在 x86/指令仿真下运算极慢 */
                    s->comb[c][k][idx] = (v > -1e-18f && v < 1e-18f) ? 0.0f : v;
                    if (++idx >= s->clen[c][k]) idx = 0;
                    s->cidx[c][k] = idx;
                    if (c == 0) ol += y; else orr += y;
                }
            }
            for (int k = 0; k < FX_AP_N; k++) {
                for (int c = 0; c < 2; c++) {
                    float x = c ? orr : ol;
                    int idx = s->aidx[c][k];
                    float y = s->ap[c][k][idx];
                    float o = -x + y;
                    s->ap[c][k][idx] = x + y * 0.5f;
                    if (++idx >= s->alen[c][k]) idx = 0;
                    s->aidx[c][k] = idx;
                    if (c == 0) ol = o; else orr = o;
                }
            }
            l += ol * wet; r += orr * wet;
        }
        L[i] = l * gain; R[i] = r * gain;
    }
}

/* ---- 运行时状态（全部归渲染线程所有，g_fx_req 除外） ---- */
static fx_state_t g_fx_st[2];
static int g_fx_cur = 0;            /* 当前预置号 */
static int g_fx_act = 0;            /* 当前链占用的状态槽 */
static int g_fx_old = -1;           /* 渐变中的旧链状态槽，-1 = 无 */
static int g_fx_xf  = 0;            /* 剩余渐变块数 */
static volatile int g_fx_req = 0;   /* Web 线程写入的预置请求 */
static double g_fx_fs = 44100.0;
static int g_fx_ready = 0;
static float g_fx_wl[FX_MAX_FRAMES], g_fx_wr[FX_MAX_FRAMES];
static float g_fx_ol[FX_MAX_FRAMES], g_fx_or[FX_MAX_FRAMES];

static void fx_init(double fs)
{
    g_fx_fs = fs;
    memset(g_fx_st, 0, sizeof g_fx_st);
    memset(g_fx_wl, 0, sizeof g_fx_wl);   /* 预先触碰工作页，避免首次切换时缺页 */
    memset(g_fx_wr, 0, sizeof g_fx_wr);
    memset(g_fx_ol, 0, sizeof g_fx_ol);
    memset(g_fx_or, 0, sizeof g_fx_or);
    g_fx_cur = g_fx_act = 0; g_fx_old = -1; g_fx_xf = 0;
    g_fx_req = 0; g_fx_ready = 1;
}

/* 对一块交织 int32 样本施加音效（原位）。返回当前预置号。
 * 关闭态且无渐变时直接返回，输出与接入前逐样本一致 */
static int fx_apply(int32_t *buf, int n)
{
    if (!g_fx_ready || n > FX_MAX_FRAMES) return g_fx_cur;
    /* 仅在块边界、且没有渐变进行时消费切换请求：渐变中途再切会突然丢掉
     * 正在淡出的旧链造成电平跳变，挂起到渐变结束最多延迟 3 块（139ms） */
    if (g_fx_req != g_fx_cur && g_fx_xf == 0) {
        int nxt = g_fx_req;
        if (nxt < 0 || nxt >= FX_PRESET_N) nxt = 0;
        g_fx_old = g_fx_act;                      /* 旧链继续出声直到渐变结束 */
        g_fx_act = 1 - g_fx_act;
        fx_state_init(&g_fx_st[g_fx_act], nxt, g_fx_fs);
        g_fx_cur = nxt;
        g_fx_xf = FX_XF_BLOCKS;
    }
    if (g_fx_cur == 0 && g_fx_xf == 0) return 0;  /* 直通 */

    const float sc = 1.0f / 32768.0f;
    for (int i = 0; i < n; i++) {
        g_fx_wl[i] = buf[2 * i] * sc;
        g_fx_wr[i] = buf[2 * i + 1] * sc;
    }
    if (g_fx_xf > 0) {                            /* 新旧链交叉渐变 */
        memcpy(g_fx_ol, g_fx_wl, (size_t)n * sizeof(float));
        memcpy(g_fx_or, g_fx_wr, (size_t)n * sizeof(float));
        if (g_fx_st[g_fx_old].preset != 0)
            fx_state_process(&g_fx_st[g_fx_old], g_fx_ol, g_fx_or, n);
        if (g_fx_cur != 0)
            fx_state_process(&g_fx_st[g_fx_act], g_fx_wl, g_fx_wr, n);
        float g0 = (float)(FX_XF_BLOCKS - g_fx_xf) / FX_XF_BLOCKS;
        float g1 = (float)(FX_XF_BLOCKS - g_fx_xf + 1) / FX_XF_BLOCKS;
        for (int i = 0; i < n; i++) {
            float g = g0 + (g1 - g0) * (float)(i + 1) / (float)n;
            float l = g * g_fx_wl[i] + (1.0f - g) * g_fx_ol[i];
            float r = g * g_fx_wr[i] + (1.0f - g) * g_fx_or[i];
            if (!(l > -8.0f && l < 8.0f)) l = 0.0f;     /* 非有限值兜底 */
            if (!(r > -8.0f && r < 8.0f)) r = 0.0f;
            buf[2 * i]     = (int32_t)lrintf(l * 32768.0f);
            buf[2 * i + 1] = (int32_t)lrintf(r * 32768.0f);
        }
        if (--g_fx_xf == 0) g_fx_old = -1;
    } else {
        fx_state_process(&g_fx_st[g_fx_act], g_fx_wl, g_fx_wr, n);
        for (int i = 0; i < n; i++) {
            float l = g_fx_wl[i], r = g_fx_wr[i];
            if (!(l > -8.0f && l < 8.0f)) l = 0.0f;
            if (!(r > -8.0f && r < 8.0f)) r = 0.0f;
            buf[2 * i]     = (int32_t)lrintf(l * 32768.0f);
            buf[2 * i + 1] = (int32_t)lrintf(r * 32768.0f);
        }
    }
    return g_fx_cur;
}

#endif /* FX_ENGINE_H */
