/*
 * hal.h —— 硬件抽象层（HAL）接口定义
 *
 * 仿真与实物共用同一套业务代码，仅 HAL 实现不同：
 *   实物 build：hal_rpi.c   （libgpiod / I2C / GPIO20 / ALSA hw:sndrpihifiberry）
 *   仿真 build：hal_sim.c   （stdin 注入 / Web 虚拟 OLED / ALSA default 或 null）
 * 业务层（合成引擎、线程模型、状态管理）对下层实现零感知 —— 这正是
 * Linux 仿真能成立的结构前提：把"不可仿真"的硬件触点收敛到 5 个接口。
 *
 * 接口一览（实物实现 -> 仿真实现）：
 *   hal_audio_open/close/write   ALSA hw:sndrpihifiberry,0 -> ALSA default(HDA) / null
 *   hal_keypad_poll              libgpiod 行列扫描       -> stdin 字符注入
 *   hal_encoder_read             GPIO 中断状态机         -> 键盘左右键注入
 *   hal_oled_render              I2C SSD1306 刷新        -> 状态 JSON 推给 Web 页面
 *   hal_latency_trigger          GPIO20 电平翻转         -> 高精度时间戳打印
 */
#ifndef HAL_H
#define HAL_H

#include <stdint.h>

/* ---- 音频输出（唯一在仿真中保留"真 ALSA"的接口） ----
 * dev 由启动参数传入：
 *   实物：hw:sndrpihifiberry,0
 *   仿真：default（virt 机型 HDA 声卡）
 * 缓冲参数（period/buffer）两个环境用同一组值，验证配置逻辑。 */
int  hal_audio_open(const char *alsa_dev, unsigned rate, unsigned period_frames);
int  hal_audio_write(const int16_t *interleaved, int frames);  /* 返回写入帧数，<0 为 XRUN */
void hal_audio_close(void);

/* ---- 演奏输入 ----
 * 事件结构两种环境完全一致；
 * 仿真环境下由 stdin 线程合成事件（a..; 按下、A..; 松开、q 切音色）。 */
typedef struct {
    uint8_t note;      /* MIDI 音符号 */
    uint8_t on;        /* 1=按下 0=松开 */
    uint8_t velocity;
} hal_key_event_t;

/* 一次批量读取（非阻塞）：返回读到的事件数（0=无）。
 * 实物：扫描一轮矩阵键盘；仿真：从注入队列取。 */
int hal_keypad_poll(hal_key_event_t *out, int max_events);

/* 编码器增量：+1/-1/0（四倍频后一圈约 +/-96），sw=按压沿 */
int  hal_encoder_read(int enc_id, int *delta, int *sw_pressed);

/* ---- OLED 状态渲染 ----
 * 业务层把四行状态文本交给 HAL；
 * 实物：送 SSD1306；仿真：写入状态快照，Web 页面以 128x64 虚拟屏展示。 */
typedef struct {
    char line[4][40];  /* 4 行状态文本（与实物 OLED 版式一致） */
} hal_oled_frame_t;

void hal_oled_render(const hal_oled_frame_t *f);

/* ---- 延迟测量触发 ----
 * 实物：按键事件时刻翻转 GPIO20（接示波器 CH1）；
 * 仿真：打印 CLOCK_MONOTONIC 时间戳（供脚本对账）。 */
void hal_latency_trigger(int note_on);

#endif /* HAL_H */
