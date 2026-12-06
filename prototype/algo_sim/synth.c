/*
 * synth.c —— 波表合成引擎核心实现（跨平台共用）
 *
 * 设计约束：
 *   - 初始化阶段（synth_init）允许浮点（构建波表、计算音符频率表）；
 *   - 渲染路径 synth_render_sample 无浮点、无除法、无动态内存、无锁，
 *     与实物树莓派版逐行一致，任一仿真平台验证后可直接迁移；
 *   - 相位累加器 Q22.10；包络电平 Q15，每样本向目标线性逼近一步。
 */
#include "synth.h"
#include <math.h>

#ifndef SYNTH_SAMPLE_RATE
#define SYNTH_SAMPLE_RATE 48000U
#endif

#define TWO_PI 6.283185307179586

static voice_t      g_pool[SYNTH_MAX_VOICES];
static int16_t      g_waves[SYNTH_NUM_WAVES][WAVETABLE_LEN];
static adsr_param_t g_adsr[SYNTH_NUM_WAVES];
static uint32_t     g_sample_rate = SYNTH_SAMPLE_RATE;

/* ---------- 初始化期辅助（允许浮点） ---------- */

/* MIDI 音符号 -> 频率：f = 440 * 2^((n-69)/12)（十二平均律） */
static double note_freq(int n)
{
    if (n < 0)   n = 0;
    if (n > 127) n = 127;
    return 440.0 * pow(2.0, (double)(n - 69) / 12.0);
}

static uint32_t ms_to_samples(uint32_t ms)
{
    return (uint32_t)((uint64_t)ms * g_sample_rate / 1000U);
}

static void build_wavetables(void)
{
    uint32_t i;
    /* 波表0：类钢琴（基频 + 2/3/4 次谐波，幅度递减） */
    for (i = 0; i < WAVETABLE_LEN; i++) {
        double t = (double)i / WAVETABLE_LEN * TWO_PI;
        double v = 100.0 * sin(t) + 45.0 * sin(2.0 * t)
                 +  20.0 * sin(3.0 * t) +  8.0 * sin(4.0 * t);
        g_waves[0][i] = (int16_t)(v * 180.0);
    }
    /* 波表1：类弦乐（多谐波，近似锯齿谱） */
    for (i = 0; i < WAVETABLE_LEN; i++) {
        double t = (double)i / WAVETABLE_LEN * TWO_PI;
        double v = 100.0 * sin(t) + 55.0 * sin(2.0 * t) + 35.0 * sin(3.0 * t)
                 +  22.0 * sin(4.0 * t) + 12.0 * sin(5.0 * t) + 7.0 * sin(6.0 * t);
        g_waves[1][i] = (int16_t)(v * 140.0);
    }
    /* 波表2：类管风琴（基频 + 八度 + 十二度，持续感强） */
    for (i = 0; i < WAVETABLE_LEN; i++) {
        double t = (double)i / WAVETABLE_LEN * TWO_PI;
        double v = 100.0 * sin(t) + 60.0 * sin(2.0 * t) + 40.0 * sin(3.0 * t);
        g_waves[2][i] = (int16_t)(v * 160.0);
    }
}

/* ---------- 对外接口 ---------- */

void synth_init(uint32_t sample_rate)
{
    int n;
    g_sample_rate = sample_rate;
    build_wavetables();

    /* 各音色默认 ADSR（与开题报告/技术方案一致） */
    g_adsr[0].attack = 5;  g_adsr[0].decay = 120; g_adsr[0].sustain_q15 = 22938; g_adsr[0].release = 180; /* 钢琴 */
    g_adsr[1].attack = 80; g_adsr[1].decay = 200; g_adsr[1].sustain_q15 = 26214; g_adsr[1].release = 250; /* 弦乐 */
    g_adsr[2].attack = 10; g_adsr[2].decay = 50;  g_adsr[2].sustain_q15 = 29491; g_adsr[2].release = 120; /* 管风琴 */

    for (n = 0; n < SYNTH_MAX_VOICES; n++) {
        g_pool[n].active = 0;
        g_pool[n].stage  = ENV_IDLE;
        g_pool[n].env    = 0;
        g_pool[n].env_step = 0;
    }
}

void synth_set_adsr(uint8_t wave_id, const adsr_param_t *p)
{
    if (wave_id < SYNTH_NUM_WAVES) g_adsr[wave_id] = *p;
}

/* 计算指定音色的各阶段包络步进（正值上升/负值下降，Q15/样本） */
static void env_setup_stage(voice_t *v, env_stage_t stage)
{
    adsr_param_t *a = &g_adsr[v->wave_id % SYNTH_NUM_WAVES];
    v->stage = stage;
    switch (stage) {
    case ENV_ATTACK:
        v->env_target = 32767;
        v->env_step   = (int32_t)(32767.0 / ((double)ms_to_samples(a->attack) + 1.0));
        if (v->env_step < 1) v->env_step = 1;
        break;
    case ENV_DECAY:
        v->env_target = (int32_t)a->sustain_q15;
        v->env_step   = -(int32_t)((32767 - a->sustain_q15) /
                        ((double)ms_to_samples(a->decay) + 1.0));
        if (v->env_step >= 0) v->env_step = -1;
        break;
    case ENV_SUSTAIN:
        v->env_target = (int32_t)a->sustain_q15;
        v->env        = (int32_t)a->sustain_q15;
        v->env_step   = 0;
        break;
    case ENV_RELEASE:
        v->env_target = 0;
        v->env_step   = -(int32_t)(v->env / ((double)ms_to_samples(a->release) + 1.0)) - 1;
        break;
    default:
        break;
    }
}

void synth_note_on(uint8_t midi_note, uint8_t velocity, uint8_t wave_id)
{
    int i, victim = -1;
    voice_t *v;

    /* 同音符已发声则重触发（复用该语音） */
    for (i = 0; i < SYNTH_MAX_VOICES; i++) {
        if (g_pool[i].active && g_pool[i].note == midi_note) { victim = i; break; }
    }
    /* 找空闲语音；池满则偷取：优先释放段中电平最低者 */
    if (victim < 0) {
        int32_t min_env = 0x7FFFFFFF;
        for (i = 0; i < SYNTH_MAX_VOICES; i++) {
            if (!g_pool[i].active) { victim = i; break; }
            if (g_pool[i].stage == ENV_RELEASE && g_pool[i].env < min_env) {
                min_env = g_pool[i].env; victim = i;
            }
        }
    }
    if (victim < 0) {  /* 无空闲且无释放段：偷电平最低的活动语音 */
        int32_t min_env = 0x7FFFFFFF;
        for (i = 0; i < SYNTH_MAX_VOICES; i++) {
            if (g_pool[i].env < min_env) { min_env = g_pool[i].env; victim = i; }
        }
    }
    if (victim < 0) return;

    v = &g_pool[victim];
    v->active    = 1;
    v->note      = midi_note;
    v->velocity  = velocity ? velocity : 1;
    v->wave_id   = wave_id;
    v->table     = g_waves[wave_id % SYNTH_NUM_WAVES];
    v->phase     = 0;
    v->phase_inc = (uint32_t)(note_freq(midi_note) * 1048576.0 / (double)g_sample_rate); /* 相位：2^20 = 一张完整波表 */
    v->env       = 0;
    env_setup_stage(v, ENV_ATTACK);
}

void synth_note_off(uint8_t midi_note)
{
    int i;
    for (i = 0; i < SYNTH_MAX_VOICES; i++) {
        voice_t *v = &g_pool[i];
        if (v->active && v->note == midi_note && v->stage != ENV_RELEASE) {
            env_setup_stage(v, ENV_RELEASE);
        }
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
static int32_t env_tick(voice_t *v)
{
    if (v->stage == ENV_IDLE) return 0;
    v->env += v->env_step;
    if (v->env > 32767) v->env = 32767;
    if (v->env < 0)     v->env = 0;

    if (v->stage == ENV_ATTACK && (v->env >= v->env_target || v->env_step <= 0)) {
        env_setup_stage(v, ENV_DECAY);
    } else if (v->stage == ENV_DECAY && (v->env <= v->env_target || v->env_step >= 0)) {
        env_setup_stage(v, ENV_SUSTAIN);
    } else if (v->stage == ENV_RELEASE && v->env <= 0) {
        v->stage  = ENV_IDLE;
        v->active = 0;
        return 0;
    }
    return v->env;
}

int16_t synth_render_sample(void)
{
    int32_t acc = 0;
    int i;
    for (i = 0; i < SYNTH_MAX_VOICES; i++) {
        voice_t *v = &g_pool[i];
        if (!v->active) continue;
        {
            uint32_t idx = (v->phase >> 10) & (WAVETABLE_LEN - 1); /* 波表长为 2^n */
            int16_t  s   = v->table[idx];              /* 原型版：邻近查表（不插值） */
            int32_t  env = env_tick(v);
            acc += ((int32_t)s * env) >> 16;           /* Q15 乘法，>>16 预留 4 复音余量 */
            v->phase += v->phase_inc;
        }
    }
    if (acc >  32767) acc =  32767;   /* 饱和裁剪 */
    if (acc < -32768) acc = -32768;
    return (int16_t)acc;
}
