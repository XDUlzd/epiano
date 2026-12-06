/*
 * keypad_gpiod.c —— 4x4 矩阵键盘 bring-up 测试程序（树莓派实物用）
 *
 * API：libgpiod 1.6（Bookworm 自带 libgpiod-dev 即此版本；若为 2.x 见文末注释）
 * 编译：gcc -O2 -Wall -o keypad_test keypad_gpiod.c -lgpiod
 * 运行：./keypad_test
 *
 * 接线（与 bring-up 手册一致）：
 *   行 R1-R4（输出）: GPIO5  GPIO6  GPIO13 GPIO16
 *   列 C1-C4（输入）: GPIO17 GPIO22 GPIO23 GPIO24
 *   列线启用内部上拉；逐行拉低扫描，10ms 消抖（连续 5 次 2ms 一致）
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <gpiod.h>
#include <unistd.h>

#define CHIP_NAME      "gpiochip0"
#define N_ROW 4
#define N_COL 4
static const unsigned row_pins[N_ROW] = { 5, 6, 13, 16 };
static const unsigned col_pins[N_COL] = { 17, 22, 23, 24 };

/* 键位 -> MIDI 音符号（C4 起 16 个半音），与仿真版一致 */
static const int key_midi[N_ROW][N_COL] = {
    { 60, 61, 62, 63 },
    { 64, 65, 66, 67 },
    { 68, 69, 70, 71 },
    { 72, 73, 74, 75 },
};
static const char *const key_name[N_ROW][N_COL] = {
    { "C4", "C#4", "D4", "D#4" },
    { "E4", "F4", "F#4", "G4" },
    { "G#4", "A4", "A#4", "B4" },
    { "C5", "C#5", "D5", "D#5" },
};

int main(void)
{
    struct gpiod_chip *chip = gpiod_chip_open_by_name(CHIP_NAME);
    struct gpiod_line *rows[N_ROW], *cols[N_COL];
    int r, c;

    if (!chip) { perror("open gpiochip0"); return 1; }
    for (r = 0; r < N_ROW; r++) {
        rows[r] = gpiod_chip_get_line(chip, row_pins[r]);
        if (!rows[r] || gpiod_line_request_output(rows[r], "keypad", 1)) {
            fprintf(stderr, "row GPIO%u request failed\n", row_pins[r]); return 1;
        }
    }
    for (c = 0; c < N_COL; c++) {
        cols[c] = gpiod_chip_get_line(chip, col_pins[c]);
        if (!cols[c] ||
            gpiod_line_request_input_flags(cols[c], "keypad",
                                           GPIOD_LINE_REQUEST_FLAG_BIAS_PULL_UP)) {
            fprintf(stderr, "col GPIO%u request failed\n", col_pins[c]); return 1;
        }
    }

    printf("keypad test: press keys (Ctrl+C to quit)\n");

    static int  stable[N_ROW][N_COL];   /* 消抖后状态 */
    static int  last_raw[N_ROW][N_COL];
    static int  cnt[N_ROW][N_COL];

    for (;;) {
        int changed = 0;
        for (r = 0; r < N_ROW; r++) {
            gpiod_line_set_value(rows[r], 0);          /* 当前行拉低 */
            usleep(50);                                /* 线路稳定 */
            for (c = 0; c < N_COL; c++) {
                int pressed = (gpiod_line_get_value(cols[c]) == 0);
                if (pressed == last_raw[r][c]) {
                    if (++cnt[r][c] >= 5 && pressed != stable[r][c]) {
                        stable[r][c] = pressed;
                        changed = 1;
                        printf("[%s] R%dC%d -> MIDI %d (%s)\n",
                               pressed ? "ON " : "OFF",
                               r + 1, c + 1, key_midi[r][c], key_name[r][c]);
                    }
                } else {
                    last_raw[r][c] = pressed;
                    cnt[r][c] = 0;
                }
            }
            gpiod_line_set_value(rows[r], 1);          /* 恢复高 */
            usleep(50);
        }
        (void)changed;
        usleep(2000);                                  /* 2ms 扫描周期 */
    }
}

/*
 * 备注：若系统为 libgpiod 2.x（API 更名 gpiod_chip_open / gpiod_line_request 等），
 * 本程序的 1.6 调用需按官方迁移指南改名；判断方法：dpkg -l libgpiod-dev
 * Bookworm 官方源当前为 1.6.x，正常情况下无需改动。
 * （行输出/列上拉输入/消抖逻辑与仿真版 synth 项目的 main_stm32.c 完全一致）
 */
