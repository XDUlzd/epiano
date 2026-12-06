/* render_diag —— 离线渲染任意音符组合用于频谱分析
 * 用法: render_diag <输出.wav> <秒数> <midi1> [midi2 ...] */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "synth.h"

int main(int argc, char **argv)
{
    if (argc < 4) { printf("usage: %s out.wav seconds midi1 [midi2...]\n", argv[0]); return 1; }
    synth_init(48000);
    for (int k = 3; k < argc; k++) synth_note_on((uint8_t)atoi(argv[k]), 100, 0);

    int total = (int)(48000.0 * atof(argv[2]));
    FILE *f = fopen(argv[1], "wb");
    fwrite("RIFF____WAVEfmt \x10\0\0\0\1\0\1\0", 1, 24, f);
    uint32_t fs = 48000, br = 96000; uint16_t ch = 1, bits = 16;
    fwrite(&fs, 4, 1, f); fwrite(&br, 4, 1, f); fwrite(&ch, 2, 1, f); fwrite(&bits, 2, 1, f);
    fwrite("data____", 1, 8, f);
    long data_start = ftell(f);
    int peak = 0;
    for (int i = 0; i < total; i++) {
        int16_t s = synth_render_sample();
        int a = s < 0 ? -s : s; if (a > peak) peak = a;
        fwrite(&s, 2, 1, f);
    }
    long data_end = ftell(f);
    fseek(f, 4, SEEK_SET); { uint32_t v = (uint32_t)data_end - 8; fwrite(&v, 4, 1, f); }
    fseek(f, data_start - 4, SEEK_SET); { uint32_t v = (uint32_t)(data_end - data_start); fwrite(&v, 4, 1, f); }
    fclose(f);
    printf("peak=%d wrote %s\n", peak, argv[1]);
    return 0;
}
