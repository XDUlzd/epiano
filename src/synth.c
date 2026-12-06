/*
 * synth.c —— 合成引擎核心实现（浮点渲染版，算法与 Web Audio 验证版逐项一致）
 *
 * 对照关系（Web 版 → 本实现）：
 *   分音振荡器  [1 三角波×0.5, 2 正弦×0.22, 3 正弦×0.10, 4 正弦×0.05] → partials
 *   起音/衰减   linearRamp 5ms → 0.85，exponentialRamp → 0.0006        → ATTACK/DECAY
 *   释放        setTargetAtTime(τ=0.09)                                → RELEASE
 *   动态低通    fc: min(7f,9.5k) → min(2.2f,3.8k)，指数滑落             → lp/lp_a
 *   压限        DynamicsCompressor(-16dB,5:1)                           → 软膝限幅(0.75,4:1)
 */
#include "synth.h"
#include <math.h>
#include <stdio.h>

#ifndef SYNTH_SAMPLE_RATE
#define SYNTH_SAMPLE_RATE 48000U
#endif

#define TWO_PI     6.283185307179586
#define ENV_PEAK   0.85             /* 起音峰值（Web 版同款） */
#define ENV_FLOOR  0.0006           /* 低于此电平关闭语音 */
#define MIX_GAIN   0.9              /* 混音输出增益 */
#define LP_BLK     256              /* 低通系数更新周期（样本） */

/* 查表正弦：2048 点 + 线性插值。libm sin() 在每样本 4 次分音调用下是
 * 渲染循环最大热点（QEMU TCG 模拟中尤甚）；查表后理论信噪比 >90dB，
 * 听感与 libm 版不可分辨 */
#define SIN_TAB_SIZE 2048
static double sin_tab[SIN_TAB_SIZE + 1];

static voice_t g_pool[SYNTH_MAX_VOICES];
static uint32_t g_sample_rate = SYNTH_SAMPLE_RATE;

/* 每分音：倍频、增益、是否三角波 */
typedef struct { double mult, gain; int tri; } partial_t;
/* 音色定义：分音表 + 起音秒数 + 衰减/释放时间常数（秒）+ 低通滑落参数 */
typedef struct {
    partial_t p[4];
    double attack_s, decay_tau, release_tau;
    double lp_start_mult, lp_end_mult, lp_tau;
} tone_def_t;

static tone_def_t g_tones[SYNTH_NUM_WAVES] = {
    /* 钢琴（Web 版同款参数）：正弦基频+衰减谐波，快速起音、自然余音。
       基频用正弦而非分段线性三角：分段线性含无限次谐波，采样后产生
       非谐波混叠分量（Web 版振荡器是带限合成，无此问题） */
    { {{1,0.55,0},{2,0.22,0},{3,0.10,0},{4,0.05,0}}, 0.005, 0.49, 0.09, 7.0, 2.2, 0.55 },
    /* 弦乐：慢起音、长余音、谐波更丰满 */
    { {{1,0.45,0},{2,0.28,0},{3,0.12,0},{4,0.06,0}}, 0.080, 1.30, 0.25, 5.0, 2.0, 0.90 },
    /* 管风琴：立即起音、极长持续（八度+十二度和声） */
    { {{1,0.50,0},{2,0.25,0},{3,0.15,0},{4,0.08,0}}, 0.010, 8.00, 0.06, 6.0, 3.0, 1.50 },
};

/* ---------- 工具 ---------- */

/* MIDI 音符号 -> 频率：f = 440 * 2^((n-69)/12)（十二平均律） */
static double note_freq(int n)
{
    if (n < 0)   n = 0;
    if (n > 127) n = 127;
    return 440.0 * pow(2.0, (double)(n - 69) / 12.0);
}

/* 三角波（Web Audio triangle 同款分段线性），p 归一化到 [0,1) */
static double osc_tri(double p)
{
    p -= floor(p);
    return (p < 0.5) ? (4.0 * p - 1.0) : (3.0 - 4.0 * p);
}
static double osc_sin(double p)
{
    double x;
    int i;
    p -= floor(p);
    x = p * SIN_TAB_SIZE;
    i = (int)x;
    return sin_tab[i] + (sin_tab[i + 1] - sin_tab[i]) * (x - i);
}

void synth_init(uint32_t sample_rate)
{
    int n, i;
    g_sample_rate = sample_rate;
    for (i = 0; i <= SIN_TAB_SIZE; i++)
        sin_tab[i] = sin(TWO_PI * i / SIN_TAB_SIZE);
    for (n = 0; n < SYNTH_MAX_VOICES; n++) {
        g_pool[n].active = 0;
        g_pool[n].stage  = ENV_IDLE;
        g_pool[n].env    = 0;
        g_pool[n].lp     = 0;
    }
}

/* 根据音符时长设置动态低通系数：fc 从 min(7f,9.5k) 指数滑向 min(2.2f,3.8k) */
static void lp_update(voice_t *v)
{
    tone_def_t *t = &g_tones[v->wave_id];
    double fc_s = v->freq * t->lp_start_mult, fc_e = v->freq * t->lp_end_mult;
    if (fc_s > 9500.0) fc_s = 9500.0;
    if (fc_e > 3800.0) fc_e = 3800.0;
    if (fc_e < 60.0)  fc_e = 60.0;
    if (fc_s < fc_e)  fc_s = fc_e;
    double fc = fc_e + (fc_s - fc_e) * exp(-v->age / t->lp_tau);
    v->lp_a = 1.0 - exp(-TWO_PI * fc / (double)g_sample_rate);
}

void synth_note_on(uint8_t midi_note, uint8_t velocity, uint8_t wave_id)
{
    int i, victim = -1, retrigger = 0;
    voice_t *v;

    /* 同音符已发声则重触发（复用该语音） */
    for (i = 0; i < SYNTH_MAX_VOICES; i++) {
        if (g_pool[i].active && g_pool[i].note == midi_note) { victim = i; break; }
    }
    if (victim >= 0) retrigger = 1;

    /* 找空闲语音；池满则偷取：优先释放段中电平最低者 */
    if (victim < 0) {
        double min_env = 1e9;
        for (i = 0; i < SYNTH_MAX_VOICES; i++) {
            if (!g_pool[i].active) { victim = i; break; }
            if (g_pool[i].stage == ENV_RELEASE && g_pool[i].env < min_env) {
                min_env = g_pool[i].env; victim = i;
            }
        }
    }
    if (victim < 0) {  /* 无空闲且无释放段：偷电平最低的活动语音 */
        double min_env = 1e9;
        for (i = 0; i < SYNTH_MAX_VOICES; i++) {
            if (g_pool[i].env < min_env) { min_env = g_pool[i].env; victim = i; }
        }
    }
    if (victim < 0) return;

    wave_id = (uint8_t)(wave_id % SYNTH_NUM_WAVES);
    v = &g_pool[victim];
    v->active   = 1;
    v->note     = midi_note;
    v->wave_id  = wave_id;
    v->vel_gain = 0.3 + 0.7 * ((velocity ? velocity : 100) / 127.0);
    v->freq     = note_freq(midi_note);

    {
        tone_def_t *t = &g_tones[wave_id];
        for (i = 0; i < 4; i++) {
            v->phase_inc[i] = v->freq * t->p[i].mult / (double)g_sample_rate;
            if (!retrigger) v->phase[i] = 0.0;   /* 重触发保留相位：平滑无咔哒 */
        }
        v->attack_step = ENV_PEAK / (t->attack_s * (double)g_sample_rate);
        v->decay_k     = exp(-1.0 / (t->decay_tau * (double)g_sample_rate));
        v->release_k   = exp(-1.0 / (t->release_tau * (double)g_sample_rate));
        v->age         = 0.0;
        v->lp_blk      = 0;
        if (!retrigger) { v->lp = 0.0; lp_update(v); }
    }
    if (!retrigger) v->env = 0;
    v->stage = ENV_ATTACK;
}

void synth_note_off(uint8_t midi_note)
{
    int i;
    for (i = 0; i < SYNTH_MAX_VOICES; i++) {
        voice_t *v = &g_pool[i];
        if (v->active && v->note == midi_note && v->stage != ENV_RELEASE)
            v->stage = ENV_RELEASE;
    }
}

void synth_all_off(void)
{
    int i;
    for (i = 0; i < SYNTH_MAX_VOICES; i++)
        if (g_pool[i].active) synth_note_off(g_pool[i].note);
}

int synth_active_voices(void)
{
    int i, n = 0;
    for (i = 0; i < SYNTH_MAX_VOICES; i++)
        if (g_pool[i].active) n++;
    return n;
}

/* 推进一个语音的包络一步；语音结束后自动置空闲 */
static double env_tick(voice_t *v)
{
    if (v->stage == ENV_IDLE) return 0;
    switch (v->stage) {
    case ENV_ATTACK:
        v->env += v->attack_step;                     /* ≈5ms 线性起音（Web 同款） */
        if (v->env >= ENV_PEAK) { v->env = ENV_PEAK; v->stage = ENV_DECAY; }
        break;
    case ENV_DECAY:
        v->env *= v->decay_k;                         /* 指数余音，自然衰减到无声 */
        if (v->env < ENV_FLOOR) { v->env = 0; v->stage = ENV_IDLE; v->active = 0; return 0; }
        break;
    case ENV_RELEASE:
        v->env *= v->release_k;
        if (v->env < ENV_FLOOR) { v->env = 0; v->stage = ENV_IDLE; v->active = 0; return 0; }
        break;
    default:
        break;
    }
    return v->env;
}

int16_t synth_render_sample(void)
{
    double acc = 0;
    int i, j;
    for (i = 0; i < SYNTH_MAX_VOICES; i++) {
        voice_t *v = &g_pool[i];
        if (!v->active) continue;

        double s = 0;
        for (j = 0; j < 4; j++) {
            double w = (g_tones[v->wave_id].p[j].tri ? osc_tri(v->phase[j])
                                                     : osc_sin(v->phase[j]));
            s += w * g_tones[v->wave_id].p[j].gain;
            v->phase[j] += v->phase_inc[j];
        }
        double out = s * env_tick(v) * v->vel_gain;
        out = v->lp += (out - v->lp) * v->lp_a;       /* 每语音动态低通 */
        acc += out;

        if (++v->lp_blk >= LP_BLK) {                  /* 每 256 样本滑落一次低通系数 */
            v->lp_blk = 0;
            v->age += (double)LP_BLK / (double)g_sample_rate;
            lp_update(v);
        }
    }

    /* 软压限（Web 版 Compressor 的等效简化）：膝点 75%，超出 4:1 压缩。
       浮点域混音结果在此转回 int16 电平（×32767） */
    double y = acc * MIX_GAIN * 32767.0;
    if (y >  24576.0) y =  24576.0 + (y - 24576.0) * 0.25;
    if (y < -24576.0) y = -24576.0 - (-24576.0 - y) * 0.25;
    if (y >  32767.0) y =  32767.0;
    if (y < -32768.0) y = -32768.0;
    return (int16_t)y;
}
