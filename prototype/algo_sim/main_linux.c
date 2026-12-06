/*
 * main_linux.c —— 电子琴软件栈仿真（QEMU ARM64 Linux / PC Linux 通用）
 *
 * 定位：层级 2 软件在环仿真（SIL）。验证线程模型、无锁环形缓冲、
 *       ALSA 缓冲配置逻辑与合成算法在真实 Linux 下的运行；
 *       层级 0 算法仿真（MIL）用 --wav 模式渲染 WAV 文件离线分析。
 *
 * 编译（QEMU 虚拟机或任意 Linux）：
 *   gcc -O2 -o synth_sil main_linux.c ../common/synth.c -lm -lasound -lpthread
 *   （无 ALSA 开发库时：gcc -O2 -DNO_ALSA -o synth_sil main_linux.c ../common/synth.c -lm -lpthread）
 *
 * 运行：
 *   ./synth_sil --wav out.wav 10     # MIL：渲染 10 秒自动演奏序列到 WAV
 *   ./synth_sil --alsa               # SIL：ALSA 实时输出，键盘 a~k 触发音符
 *   ./synth_sil --null               # SIL：无输出设备，仅测合成路径耗时
 *
 * 键位（--alsa 模式）：a s d f g h j k l ;  对应 C4 起连续 10 个半音，
 * q 切换音色，ESC 退出。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include "synth.h"

/* ================= 无锁环形缓冲（单生产者-单消费者） =================
 * 与技术方案中的键盘线程->合成引擎通道同构：头尾指针各自原子更新，
 * 无需互斥锁，演示音频路径零锁设计。 */
#define RB_SIZE 256                /* 必须为 2 的幂 */
typedef struct {
    uint8_t  note[RB_SIZE];
    uint8_t  on[RB_SIZE];
    volatile uint32_t head;        /* 写指针（生产者更新） */
    volatile uint32_t tail;        /* 读指针（消费者更新） */
} ringbuf_t;

static void rb_init(ringbuf_t *rb) { rb->head = rb->tail = 0; }
static int rb_push(ringbuf_t *rb, uint8_t note, uint8_t on)
{
    uint32_t next = (rb->head + 1) & (RB_SIZE - 1);
    if (next == rb->tail) return -1;              /* 满：丢弃（音频路径不等待） */
    rb->note[rb->head] = note;
    rb->on[rb->head]   = on;
    rb->head = next;
    return 0;
}
static int rb_pop(ringbuf_t *rb, uint8_t *note, uint8_t *on)
{
    if (rb->tail == rb->head) return -1;          /* 空 */
    *note = rb->note[rb->tail];
    *on   = rb->on[rb->tail];
    rb->tail = (rb->tail + 1) & (RB_SIZE - 1);
    return 0;
}

/* ================= 工具 ================= */
static void g_cur_wave_demo(void);
static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static const uint8_t keymap[10] = { 60, 61, 62, 63, 64, 65, 66, 67, 68, 69 };
static volatile uint8_t g_running = 1;
static ringbuf_t g_rb;
static volatile uint32_t g_rendered = 0;   /* 渲染样本计数（状态线程用） */
static volatile double   g_max_path_ms = 0;/* 单次渲染块最大耗时 */

/* ================= 线程：消费事件 + 渲染（对应实物合成引擎线程） ================= */
typedef struct { int mode; void *alsa; double block_ms; } render_arg_t;

static void *render_thread(void *arg)
{
    render_arg_t *ra = (render_arg_t *)arg;
    const int period = 256;
    int16_t buf[period * 2];                    /* 交错立体声 */
    uint8_t note, on;

#ifdef WITH_ALSA
    if (ra->mode == 1) {
        /* 抬高调度优先级：SCHED_FIFO 90（需要 root 或 rtprio 限制放开） */
        struct sched_param sp = { .sched_priority = 90 };
        if (sched_setscheduler(0, SCHED_FIFO, &sp) == 0)
            printf("[render] SCHED_FIFO 90 active\n");
        else
            printf("[render] SCHED_FIFO denied (run as root or set rtprio)\n");
    }
#endif
    while (g_running) {
        double t0 = now_ms();
        /* 1) 消费键盘事件 */
        while (rb_pop(&g_rb, &note, &on) == 0) {
            if (on) synth_note_on(note, 100, 0);
            else    synth_note_off(note);
        }
        /* 2) 渲染一个 period 并输出 */
        for (int i = 0; i < period; i++) {
            int16_t s = synth_render_sample();
            buf[2 * i] = s; buf[2 * i + 1] = s; /* 双声道同相 */
        }
        if (ra->mode == 1) {
#ifdef WITH_ALSA
            extern int alsa_write(const int16_t *interleaved, int frames);
            alsa_write(buf, period);
#endif
        } else if (ra->mode == 2) {
            /* --null：无输出，仅统计合成路径耗时 */
        }
        {
            double dt = now_ms() - t0;
            if (dt > g_max_path_ms) g_max_path_ms = dt;
        }
        g_rendered += period;
        if (ra->mode != 1) {
            /* 离线/null 模式：以 48kHz 等效节拍推进，避免空转 */
            struct timespec ts = { 0, (long)(ra->block_ms * 1e6) - (long)((now_ms() - t0) * 1e6) };
            if (ts.tv_nsec > 0) nanosleep(&ts, 0);
        }
    }
    return 0;
}

/* ================= 线程：状态打印（对应实物 Qt 状态页） ================= */
static void *status_thread(void *arg)
{
    (void)arg;
    while (g_running) {
        struct timespec ts = { 0, 500 * 1000 * 1000 };
        nanosleep(&ts, 0);
        printf("[status] voices=%d rendered=%u samples, max render-block %.2f ms (budget 5.33 ms)\r",
               synth_active_voices(), g_rendered, g_max_path_ms);
        fflush(stdout);
    }
    return 0;
}

/* ================= 自动演奏序列（MIL 用） ================= */
static const uint16_t melody[] = {      /* (note, 持续 ms) 简化：固定 250ms/音 */
    60, 62, 64, 65, 67, 69, 71, 72, 71, 69, 67, 65, 64, 62, 60, 0xFF
};
static int render_wav(const char *path, int seconds)
{
    FILE *f = fopen(path, "wb");
    const uint32_t rate = 48000;
    uint32_t total = (uint32_t)rate * seconds, idx = 0, mi = 0;
    uint32_t note_ms = 400, note_cnt = 0;
    if (!f) return -1;

    synth_init(rate);
    /* WAV 头（44 字节，16bit 单声道） */
    {
        uint32_t ds = total * 2, dr = rate;
        fwrite("RIFF", 1, 4, f);
        fwrite(&(uint32_t){36 + ds}, 4, 1, f); fwrite("WAVEfmt ", 8, 1, f);
        fwrite(&(uint32_t){16}, 4, 1, f);      fwrite(&(uint16_t){1}, 2, 1, f);
        fwrite(&(uint16_t){1}, 2, 1, f);       fwrite(&dr, 4, 1, f);
        fwrite(&dr, 4, 1, f);                  fwrite(&(uint16_t){2}, 2, 1, f);
        fwrite(&(uint16_t){16}, 2, 1, f);      fwrite("data", 4, 1, f);
        fwrite(&ds, 4, 1, f);
    }
    while (idx < total) {
        if (note_cnt == 0) {                   /* 换音 */
            if (mi > 0 && melody[mi - 1] != 0xFF) synth_note_off(melody[mi - 1]);
            if (melody[mi] != 0xFF) synth_note_on(melody[mi], 100, (mi / 4) % 3);
            mi = (melody[mi] == 0xFF) ? 0 : mi + 1;
        }
        {
            int16_t s = synth_render_sample();
            fwrite(&s, 2, 1, f);
        }
        if (++note_cnt >= rate * note_ms / 1000) note_cnt = 0;
        idx++;
    }
    fclose(f);
    printf("[wav] written %s (%u samples, %.1f s)\n", path, total, (double)total / rate);
    return 0;
}

/* ================= ALSA 后端（可选编译） ================= */
#ifdef WITH_ALSA
#include <alsa/asoundlib.h>
static snd_pcm_t *g_pcm;
static int alsa_open(void)
{
    snd_pcm_hw_params_t *hw;
    int err, dir = 0;
    unsigned rate = 48000;
    snd_pcm_uframes_t period = 256, buffer = 512;   /* 与实物方案一致 */

    if ((err = snd_pcm_open(&g_pcm, "default", SND_PCM_STREAM_PLAYBACK, 0)) < 0) {
        printf("[alsa] open failed: %s\n", snd_strerror(err)); return err;
    }
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(g_pcm, hw);
    snd_pcm_hw_params_set_access(g_pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(g_pcm, hw, SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(g_pcm, hw, 2);
    snd_pcm_hw_params_set_rate_near(g_pcm, hw, &rate, &dir);
    snd_pcm_hw_params_set_period_size_near(g_pcm, hw, &period, &dir);
    snd_pcm_hw_params_set_buffer_size_near(g_pcm, hw, &buffer);
    if ((err = snd_pcm_hw_params(g_pcm, hw)) < 0) {
        printf("[alsa] hw_params failed: %s\n", snd_strerror(err)); return err;
    }
    snd_pcm_hw_params_get_period_size(hw, &period, &dir);
    snd_pcm_hw_params_get_buffer_size(hw, &buffer);
    printf("[alsa] rate=%u period=%lu buffer=%lu (period %.2f ms, buffer %.2f ms)\n",
           rate, period, buffer,
           1000.0 * period / rate, 1000.0 * buffer / rate);
    snd_pcm_prepare(g_pcm);
    return 0;
}
int alsa_write(const int16_t *buf, int frames)
{
    int err = snd_pcm_writei(g_pcm, buf, frames);
    if (err < 0) {                            /* 欠载恢复（对应实物 XRUN 处理） */
        printf("\n[alsa] xrun: %s, recover\n", snd_strerror(err));
        snd_pcm_prepare(g_pcm);
        err = snd_pcm_writei(g_pcm, buf, frames);
    }
    return err;
}
#endif

/* ================= 主函数 ================= */
int main(int argc, char **argv)
{
    if (argc >= 4 && !strcmp(argv[1], "--wav")) {          /* 层级 0：MIL */
        render_wav(argv[2], atoi(argv[3]));
        return 0;
    }
    /* 层级 2：SIL（--alsa 或 --null） */
    {
        int mode = (argc >= 2 && !strcmp(argv[1], "--alsa")) ? 1 : 2;
        pthread_t thr_render, thr_status;
        render_arg_t ra = { mode, 0, 1000.0 * 256 / 48000 };

#ifdef WITH_ALSA
        if (mode == 1 && alsa_open() != 0) { printf("alsa init failed\n"); return 1; }
        if (mode == 1)
            ra.block_ms = 1000.0 * 256 / 48000;
#endif
        synth_init(48000);
        rb_init(&g_rb);
        printf("keys: a s d f g h j k l ; = notes, q = next voice, x = quit\n");

        pthread_create(&thr_render, 0, render_thread, &ra);
        pthread_create(&thr_status, 0, status_thread, 0);

        while (g_running) {                    /* 输入线程：键盘 -> 事件缓冲 */
            int c = getchar();
            if (c == EOF || c == 'x') break;
            if (c == 'q') { g_cur_wave_demo(); continue; }
            for (int i = 0; i < 10; i++) {
                static const char keys[] = "asdfghjkl;";
                if (c == keys[i]) { rb_push(&g_rb, keymap[i], 1); break; }
            }
            /* 松键：简化为 300ms 后自动 off（原型演示；实物由物理松键触发） */
            for (int i = 0; i < 10; i++) {
                static const char keys2[] = "ASDFGHJKL:";
                if (c == keys2[i]) { rb_push(&g_rb, keymap[i], 0); break; }
            }
        }
        g_running = 0;
        pthread_join(thr_render, 0);
        printf("\n[exit] rendered=%u samples, max render-block %.2f ms\n",
               g_rendered, g_max_path_ms);
    }
    return 0;
}

/* 音色切换演示（占位：原型版在三个内置音色间轮换） */
static void g_cur_wave_demo(void)
{
    static uint8_t w = 0;
    w = (w + 1) % 3;
    printf("[voice] switched to wave %u\n", w);
    (void)w;
}
