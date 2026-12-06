/*
 * encoder.c —— EC11 四倍频状态机实现
 *
 * Gray 码转移表：行 = 上次状态 (A<<1|B)，列 = 本次状态。
 * 合法序列 +1：00 -> 01 -> 11 -> 10 -> 00（正转，A 超前 B）
 * 反向序列 -1；其余（一次跳两位，即抖动/丢步）计 0。
 */
#include "encoder.h"

static const int8_t trans[4][4] = {
    /*        to=00  to=01  to=10  to=11 */
    /* 00 */ {   0,    +1,    -1,     0 },
    /* 01 */ {  -1,     0,     0,    +1 },
    /* 10 */ {  +1,     0,     0,    -1 },
    /* 11 */ {   0,    -1,    +1,     0 },
};

void encoder_init(encoder_t *e, int initial_a, int initial_b)
{
    e->last_ab = ((initial_a & 1) << 1) | (initial_b & 1);
    e->count   = 0;
}

int encoder_step(encoder_t *e, int a, int b)
{
    int now  = ((a & 1) << 1) | (b & 1);
    int delta = trans[e->last_ab][now];
    e->last_ab = now;
    e->count += delta;
    return delta;
}
