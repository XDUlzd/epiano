/* probe.c —— 环境三项检查：文件写入 / pthread / waveOut */
#include <stdio.h>
#include <pthread.h>
#include <windows.h>
#include <mmsystem.h>
#include <math.h>
#include <stdint.h>

static void *thread_fn(void *x) { (void)x; printf("  [2] pthread thread ran OK\n"); return 0; }

int main(void)
{
    /* 1. 文件写入 */
    FILE *f = fopen("probe_test.txt", "w");
    if (f) { fprintf(f, "test"); fclose(f); printf("[1] fopen/write OK\n"); }
    else printf("[1] fopen FAILED\n");

    /* 2. pthread */
    pthread_t t;
    int e = pthread_create(&t, 0, thread_fn, 0);
    pthread_join(t, 0);
    printf("  [2] pthread_create e=%d\n", e);

    /* 3. waveOut：打开+播放 0.5 秒正弦 */
    WAVEFORMATEX wfx;
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = 48000;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = 4;
    wfx.nAvgBytesPerSec = 48000 * 4;
    HWAVEOUT hwo;
    MMRESULT rc = waveOutOpen(&hwo, WAVE_MAPPER, &wfx, 0, 0, 0);
    printf("  [3] waveOutOpen rc=%u\n", rc);
    if (rc == MMSYSERR_NOERROR) {
        static int16_t buf[48000];   /* 0.5s 双声道 */
        for (int i = 0; i < 24000; i++) {
            int16_t s = (int16_t)(12000.0 * sin(2 * 3.14159265 * 440.0 * i / 48000));
            buf[2 * i] = s; buf[2 * i + 1] = s;
        }
        WAVEHDR h; memset(&h, 0, sizeof h);
        h.lpData = (LPSTR)buf; h.dwBufferLength = 24000 * 4;
        waveOutPrepareHeader(hwo, &h, sizeof h);
        waveOutWrite(hwo, &h, sizeof h);
        while (!(h.dwFlags & WHDR_DONE)) Sleep(10);
        printf("  [3] waveOut played OK (flags=0x%lx)\n", (unsigned long)h.dwFlags);
        waveOutClose(hwo);
    }
    return 0;
}
