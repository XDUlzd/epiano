/*
 * synth.h —— 合成引擎核心（浮点渲染版，与 Web 验证版同款算法）
 *
 * 音色链路逐项对照 Web Audio 版（ ElectronicPiano/ ）：
 *   4 分音振荡器（三角波基频 + 2/3/4 次正弦谐波）
 *   → 5ms 快速起音 + 指数衰减包络（钢琴式自然余音，无恒定 sustain）
 *   → 每语音动态低通（起音明亮、余音温润）
 *   → 混音软压限（复音叠加不破音）
 *
 * 平台说明：渲染路径使用 double 浮点（树莓派 Cortex-A72 / STM32F407
 * 均带硬件 FPU，实测渲染负载 < 10% 单核）。旧定点实现备份于
 * synth_fixed_backup.c，需要无 FPU 平台时可回退对比。
 */
#ifndef SYNTH_H
#define SYNTH_H

#include <stdint.h>

#define SYNTH_MAX_VOICES  16          /* 最大复音数 */
#define SYNTH_NUM_WAVES   3           /* 音色数：钢琴/弦乐/管风琴 */

/* 包络阶段 */
typedef enum {
    ENV_IDLE = 0,
    ENV_ATTACK,
    ENV_DECAY,                        /* 指数衰减（按键保持时持续衰减到无声） */
    ENV_RELEASE
} env_stage_t;

/* 单个语音（Voice） */
typedef struct {
    int         active;
    uint8_t     note;                  /* MIDI 音符号 0~127 */
    uint8_t     wave_id;
    double      vel_gain;              /* 力度增益 0.3~1.0 */
    double      freq;                  /* 基频 Hz */
    double      phase_inc[4];          /* 各分音相位增量（周期/样本） */
    double      phase[4];              /* 各分音相位 0..1 */
    env_stage_t stage;
    double      env;                   /* 包络电平 0..0.85 */
    double      attack_step;           /* 起音每样本步进（约 5ms 线性到峰值） */
    double      decay_k, release_k;    /* 每样本指数衰减系数（<1） */
    double      lp;                    /* 动态低通状态 */
    double      lp_a;                  /* 低通系数（每 256 样本向目标滑落） */
    int         lp_blk;                /* 低通系数更新计数器 */
    double      age;                   /* 音符已播放秒数 */
} voice_t;

/* 初始化合成引擎。sample_rate: 采样率(Hz)。 */
void synth_init(uint32_t sample_rate);

/* 音符事件 */
void synth_note_on(uint8_t midi_note, uint8_t velocity, uint8_t wave_id);
void synth_note_off(uint8_t midi_note);   /* 进入 RELEASE 段 */

/* 渲染一个样本（立体声同源，调用方写入左右声道）。浮点渲染，
 * 内部完成：分音振荡 → 包络 → 动态低通 → 混音 → 软压限。 */
int16_t synth_render_sample(void);

/* 调试信息：当前活跃语音数 */
int synth_active_voices(void);

/* 全部静音（Web"释放全部"等场景） */
void synth_all_off(void);

#endif /* SYNTH_H */
