/*
 * encoder.c/h —— EC11 旋转编码器四倍频状态机（实物树莓派用，libgpiod）
 *
 * EC11 输出两路相位差 90° 的方波（A/B 相），正转序列 A 超前 B。
 * 状态机对 A/B 电平组合（Gray 码）每次变化查转移表，正转 +1、反转 -1、
 * 毛刺回到原状态 +0 —— 天然四倍频（每圈 24 脉冲 -> 96 计数）且抗抖动。
 *
 * 仿真环境（QEMU）不用本文件：编码器增量由键盘注入（左右键），见 main_epiano.c。
 */
#ifndef ENCODER_H
#define ENCODER_H

#include <stdint.h>

/* 状态机句柄（每个编码器一个） */
typedef struct {
    int      last_ab;      /* 上次 A/B 电平组合 0~3 */
    int32_t  count;        /* 累计计数（四倍频） */
} encoder_t;

void encoder_init(encoder_t *e, int initial_a, int initial_b);

/* 输入当前 A/B 电平（0/1），返回本步增量（-1/0/+1）并累计到 count */
int encoder_step(encoder_t *e, int a, int b);

#endif
