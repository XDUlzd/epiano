#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include "synth.h"

#define FS 48000

int main(void)
{
    synth_init(FS);
    const int total = FS * 2;              /* 2 秒 */
    int16_t *buf = (int16_t *)malloc(sizeof(int16_t) * total);
    if (!buf) return 1;

    const double AUTO_RELEASE = 0.600;     /* 与 main_epiano.cpp 的 600ms 一致 */
    double note_on_t = 0.0;
    int note_on = 0;

    double env_peak[20];
    for (int i = 0; i < 20; i++) env_peak[i] = 0;

    for (int i = 0; i < total; i++) {
        double t = (double)i / FS;
        if (i == 0) {                      /* 按下 C4 */
            synth_note_on(60, 100, 0);
            note_on = 1;
            note_on_t = t;
        }
        if (note_on && (t - note_on_t) >= AUTO_RELEASE) {
            synth_note_off(60);            /* 模拟渲染线程的自动释放 */
            note_on = 0;
        }
        int16_t s = synth_render_sample();
        buf[i] = s;
        int w = i / (FS / 10);
        if (w < 20) {
            int a = s < 0 ? -s : s;
            if (a > env_peak[w]) env_peak[w] = a;
        }
    }

    printf("active voices at end: %d\n", synth_active_voices());
    printf("peak per 100ms window:\n");
    for (int i = 0; i < 20; i++)
        printf("  %3d-%3dms: %6d\n", i * 100, i * 100 + 100, (int)env_peak[i]);

    FILE *f = fopen("verify_autorelease.wav", "wb");
    int data_bytes = total * 2;
    uint32_t u32; uint16_t u16;
    fwrite("RIFF", 1, 4, f); u32 = 36 + data_bytes; fwrite(&u32, 4, 1, f);
    fwrite("WAVE", 1, 4, f);
    fwrite("fmt ", 1, 4, f); u32 = 16; fwrite(&u32, 4, 1, f);
    u16 = 1; fwrite(&u16, 2, 1, f);           /* PCM */
    u16 = 1; fwrite(&u16, 2, 1, f);           /* mono */
    u32 = FS; fwrite(&u32, 4, 1, f);
    u32 = FS * 2; fwrite(&u32, 4, 1, f);
    u16 = 2; fwrite(&u16, 2, 1, f);
    u16 = 16; fwrite(&u16, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&data_bytes, 4, 1, f);
    fwrite(buf, 2, total, f);
    fclose(f);
    free(buf);
    printf("wrote verify_autorelease.wav\n");
    return 0;
}
