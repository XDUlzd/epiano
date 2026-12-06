/*
 * synth.h —— 波表合成引擎核心（跨平台共用）
 *
 * 本模块是"算法层仿真 (MIL) / Proteus+Keil 原型 (STM32F407) /
 * QEMU 软件栈仿真 (ARM64 Linux)"三层共用的同一份合成逻辑，
 * 保证任一仿真平台验证通过的算法可直接迁移到树莓派实物。
 *
 * 采样率由平台定义（STM32: 24000Hz;  Linux: 48000Hz），
 * 音符频率、ADSR 步进在初始化时一次性计算，渲染路径无浮点、无除法。
 */
#ifndef SYNTH_H
#define SYNTH_H

#include <stdint.h>

#define SYNTH_MAX_VOICES  16          /* 最大复音数（原型目标 16） */
#define WAVETABLE_LEN     1024        /* 每张波表长度（样本） */
#define SYNTH_NUM_WAVES   3           /* 波表数：钢琴类/弦乐类/管风琴类 */

/* 包络阶段 */
typedef enum {
    ENV_IDLE = 0,
    ENV_ATTACK,
    ENV_DECAY,
    ENV_SUSTAIN,
    ENV_RELEASE
} env_stage_t;

/* 单个语音（Voice） */
typedef struct {
    uint8_t       active;          /* 是否发声 */
    uint8_t       note;            /* MIDI 音符号 0~127 */
    uint8_t       velocity;        /* 力度 1~127 */
    uint8_t       wave_id;         /* 使用的波表编号 */
    const int16_t *table;          /* 波表指针 */
    uint32_t      phase;           /* Q22.10 相位累加器 */
    uint32_t      phase_inc;       /* 每样本相位增量 (Q22.10) */
    env_stage_t   stage;           /* 当前包络阶段 */
    int32_t       env;             /* 包络电平 (Q15, 32768=1.0) */
    int32_t       env_target;      /* 当前阶段目标电平 (Q15) */
    int32_t       env_step;        /* 每样本电平步进 (Q15) */
} voice_t;

/* ADSR 参数（单位：采样点数），由 synth_init 按采样率换算 */
typedef struct {
    uint32_t attack;               /* 起音时长（ms） */
    uint32_t decay;                /* 衰减时长（ms） */
    uint32_t sustain_q15;          /* 延持股电平 (Q15) */
    uint32_t release;              /* 释放时长（ms） */
} adsr_param_t;

/* 初始化合成引擎。sample_rate: 采样率(Hz)。
 * 初始化阶段允许浮点（一次性），渲染路径纯定点。 */
void synth_init(uint32_t sample_rate);

/* 选择各音色的 ADSR（wave_id: 0~SYNTH_NUM_WAVES-1） */
void synth_set_adsr(uint8_t wave_id, const adsr_param_t *p);

/* 音符事件 */
void synth_note_on(uint8_t midi_note, uint8_t velocity, uint8_t wave_id);
void synth_note_off(uint8_t midi_note);   /* 进入 RELEASE 段 */

/* 渲染一个样本（立体声和声，返回 0~4095 供 12 位 DAC，或由调用方取 int16）。
 * 内部完成：遍历语音池 -> 查表插值 -> 乘包络 -> 累加混音 -> 饱和。 */
int16_t synth_render_sample(void);

/* 调试信息：当前活跃语音数 */
int synth_active_voices(void);

/* 全部静音（切音色时调用） */
void synth_all_off(void);

#endif /* SYNTH_H */
