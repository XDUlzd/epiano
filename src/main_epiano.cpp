/*
 * main_epiano.cpp —— 电子琴整合主程序（QEMU 仿真 / 树莓派实物通用）最终版
 *
 * 四线程模型：
 *   输入线程     : 实物(-DUSE_GPIOD)=libgpiod 键盘+编码器；仿真(--sim)=stdin 注入
 *   合成引擎线程 : SCHED_FIFO 90 + mlockall（配额允许时），渲染块写音频后端
 *   状态线程     : 500ms 周期写状态 JSON（OLED 边车与 Web 虚拟屏共用）
 *   Web 线程     : cpp-httplib，状态/音符/音色 API
 *
 * 音频后端（编译期选择）：
 *   Windows : waveOut 双缓冲 + CALLBACK_EVENT 事件驱动（demo 版）
 *   Linux   : ALSA 双缓冲（实物同款低延迟路径）
 *
 * 编译见 Makefile（sim / rpi）。运行：./epiano --sim（仿真）/ ./epiano（实物）
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <mutex>
#include <ctype.h>
#include <cmath>
#include <dirent.h>

#ifdef __linux__
#include <sys/resource.h>
#include <sys/mman.h>
#endif

#include "synth.h"
#include "song_data.h"   /* 示范曲乐谱（tools/midi2song.py 由 MIDI 自动生成） */
#include "fx_engine.h"   /* 音效引擎：EQ + 立体声加宽 + 混响，预置切换 */

/* ================= 输出设备切换（音箱 USB / 蓝牙耳机） =================
 * Web /api/audio-out 写 g_out_req；ALSA 渲染线程在 audio_write 中检测到
 * 与当前设备不一致时关流重开（对播放无感，切换耗时约一个缓冲周期）。
 * 蓝牙链路失效（耳机断开/离开范围）时自动回退 default 防持续 XRUN。
 * 非实机后端（Windows/无音频）请求被接受但实际输出不变。 */
static char       g_out_req[128] = "default";
static char       g_out_cur[128] = "default";
static volatile int g_out_sel = 0;     /* 输出选择（用户意图）：0 音箱 1 蓝牙耳机；耳机未连着时暂由音箱发声 */
static volatile int g_bt_fallback = 0; /* 蓝牙流中断已回退音箱：监视线程据此延后重试 */
static std::mutex g_out_mtx;
static void audio_request_output(const char *dev)
{
    std::lock_guard<std::mutex> lk(g_out_mtx);
    snprintf(g_out_req, sizeof g_out_req, "%.*s", (int)sizeof g_out_req - 1, dev);
}
static void audio_query_output(char *buf, size_t n)
{
    std::lock_guard<std::mutex> lk(g_out_mtx);
    snprintf(buf, n, "%s", g_out_cur);
}
#ifdef __linux__
/* 判断 s 处是否为完整的 17 字符 MAC（XX:XX:XX:XX:XX:XX） */
static int bt_mac_at(const char *s)
{
    for (int g = 0; g < 6; g++) {
        if (!isxdigit((unsigned char)s[g*3]) || !isxdigit((unsigned char)s[g*3+1]))
            return 0;
        if (g < 5 && s[g*3+2] != ':') return 0;
    }
    if (s[17] && isxdigit((unsigned char)s[17])) return 0;   /* 后随 hex：非边界 */
    return 1;
}
/* 查询当前已连接的 A2DP 蓝牙音频设备（bluealsa 注册表，取列表首个）
 * 返回 true 时填充 MAC 与设备名。
 * bluealsa-aplay -l 行形如：
 *   hci0: B4:E7:B3:1E:DD:C0 [EDIFIER W820NB经典版], trusted audio-headset
 * MAC 带前缀，需在行内搜索完整 MAC 模式 */
static bool bt_get_connected(char *mac, size_t nmac, char *name, size_t nname)
{
    mac[0] = name[0] = 0;
    FILE *pp = popen("bluealsa-aplay -l 2>/dev/null", "r");
    if (!pp) return false;
    char line[512];
    bool found = false;
    while (fgets(line, sizeof line, pp) && !found) {
        for (const char *s = line; s + 17 <= line + strlen(line); s++) {
            if (!bt_mac_at(s)) continue;
            unsigned a, b, c, d, e, f;
            sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x", &a, &b, &c, &d, &e, &f);
            snprintf(mac, nmac, "%02X:%02X:%02X:%02X:%02X:%02X",
                     a, b, c, d, e, f);
            found = true;
            break;
        }
    }
    pclose(pp);
    if (!found) return false;
    /* 设备名：bluetoothctl devices 的 "Device <MAC> <名字>" 行（格式简单可靠） */
    {
        char cmd[160];
        snprintf(cmd, sizeof cmd,
                 "bluetoothctl devices 2>/dev/null | grep -i %s", mac);
        FILE *p2 = popen(cmd, "r");
        if (p2) {
            char l2[512];
            while (fgets(l2, sizeof l2, p2)) {
                const char *p = strstr(l2, mac);
                if (p) {
                    p += strlen(mac);
                    while (*p == ' ') p++;
                    size_t L = 0;
                    while (p[L] && p[L] != '\n' && p[L] != '\r' && L + 1 < nname) {
                        name[L] = (p[L] == '"' || p[L] == '\\') ? ' ' : p[L];
                        L++;
                    }
                    name[L] = 0;
                    break;
                }
            }
            pclose(p2);
        }
        if (!name[0]) snprintf(name, nname, "蓝牙耳机");
    }
    return true;
}
/* 把输出切到指定的蓝牙音频设备（A2DP），并记为当前的输出选择 */
static void bt_request_output(const char *mac)
{
    char pcmdev[160];
    /* plug 层包裹：系统管线 44.1k 与 A2DP 48k 之间自动重采样 */
    snprintf(pcmdev, sizeof pcmdev, "plug:'bluealsa:DEV=%s,PROFILE=a2dp'", mac);
    g_out_sel = 1;
    audio_request_output(pcmdev);
}
#endif

/* ================= 音频后端 ================= */
#ifdef _WIN32
/* ---- Windows 音频：WASAPI 共享模式（首选） + waveOut 四缓冲（备用） ----
 * 噪声历史与本次根治：winmm(waveOut) 的队列 DONE 标志时序在本机异常
 * （缓冲排队即提前 DONE），多缓冲等待形同虚设，写入仍会撕裂播放中的
 * 缓冲——这就是持续杂音的根因（架构文档记载的历史"双缓冲杂音"同源）。
 * WASAPI 是 Chrome 播放 Web Audio 的同款底层管线：共享模式由系统管理
 * 缓冲队列，渲染循环按"缓冲水位"同步节拍，彻底绕开 winmm 队列语义。 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmsystem.h>
#define SAMPLE_RATE 48000
#define AUDIO_FRAMES 256                  /* 5.33ms @48kHz */
#define WIN_BUF_COUNT 4
#define WASAPI_BUF_MS 40                  /* WASAPI 缓冲时长：水位同步 + 抗调度抖动 */

/* ---- WASAPI（首选路径） ---- */
static IAudioClient       *g_wasapi = 0;
static IAudioRenderClient *g_render = 0;
static WAVEFORMATEX       *g_mixfmt = 0;
static UINT32  g_wasapi_buf = 0;
static int     g_wasapi_ready = 0;
static int     g_out_float = 0;         /* 混音格式：1=float32（常见）0=int16 */
static int     g_out_ch = 2;
static HANDLE  g_wasapi_ev = 0;         /* 引擎事件：每处理周期置位（内核唤醒，无轮询） */
static FILE    *g_dump = 0;             /* 诊断：送声卡数据采集（前 400 块） */
static int      g_dump_blocks = 0;
static const GUID g_guid_float = {0x00000003,0x0000,0x0010,{0x80,0x00,0x00,0xaa,0x00,0x38,0x9b,0x71}};

/* ---- waveOut（备用路径） ---- */
static HWAVEOUT g_hwo;
static WAVEHDR  g_hdr[WIN_BUF_COUNT];
static int16_t  g_wbuf[WIN_BUF_COUNT][AUDIO_FRAMES * 2];
static int      g_widx = 0;
static HANDLE   g_wave_event = 0;
static int      g_audio_mode = 2;        /* 1=waveOut 2=静音（WASAPI 不计） */

static void waveout_write(const int16_t *buf, int frames);
static int  waveout_init(void);

/* 返回实际采样率（>0 成功，0 失败）。优先 WASAPI，失败回退 waveOut。 */
static int audio_init(void)
{
    CoInitializeEx(0, COINIT_MULTITHREADED);   /* COM：WASAPI 枚举/接口（MTA，幂等） */
    /* 注：不再调用 timeBeginPeriod(1)——提升系统定时器频率会在部分板载
     * 声卡上耦合出可闻噪声；WASAPI 的节拍由声卡时钟/内核事件驱动，无需它 */
    HRESULT hr;
    IMMDeviceEnumerator *enumr = 0;
    IMMDevice *dev = 0;
    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), 0, CLSCTX_ALL,
                          __uuidof(IMMDeviceEnumerator), (void **)&enumr);
    if (SUCCEEDED(hr)) hr = enumr->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
    if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, 0, (void **)&g_wasapi);
    if (SUCCEEDED(hr)) hr = g_wasapi->GetMixFormat(&g_mixfmt);
    if (SUCCEEDED(hr)) {
        /* 识别混音格式（通常为 48kHz float32 立体声） */
        WORD tag = g_mixfmt->wFormatTag;
        g_out_ch = g_mixfmt->nChannels;
        if (tag == 3 /* WAVE_FORMAT_IEEE_FLOAT */) g_out_float = 1;
        else if (tag == WAVE_FORMAT_EXTENSIBLE &&
                 (g_mixfmt->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))) {
            GUID sub = ((WAVEFORMATEXTENSIBLE *)g_mixfmt)->SubFormat;
            g_out_float = (memcmp(&sub, &g_guid_float, sizeof(GUID)) == 0);
        } else if (tag == WAVE_FORMAT_PCM) g_out_float = 0;
        else hr = E_FAIL;
    }
    if (SUCCEEDED(hr)) {
        /* 缓冲 40ms：演奏延迟可控，且足以吸收非实时调度的抖动。
           事件驱动（AUDCLNT_STREAMFLAGS_EVENTCALLBACK）：引擎每处理完一个
           周期置位事件，渲染线程由内核唤醒填数据——与 Chrome 同款模式，
           渲染线程在无事件时完全沉睡，零轮询 CPU 活动 */
        g_wasapi_ev = CreateEvent(0, FALSE, FALSE, 0);
        hr = g_wasapi->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                  AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                  (REFERENCE_TIME)WASAPI_BUF_MS * 10000, 0, g_mixfmt, 0);
    }
    if (SUCCEEDED(hr)) hr = g_wasapi->SetEventHandle(g_wasapi_ev);
    if (SUCCEEDED(hr)) hr = g_wasapi->GetBufferSize(&g_wasapi_buf);
    if (SUCCEEDED(hr)) hr = g_wasapi->GetService(__uuidof(IAudioRenderClient), (void **)&g_render);
    if (SUCCEEDED(hr)) hr = g_wasapi->Start();
    if (SUCCEEDED(hr)) {
        g_wasapi_ready = 1;
        g_dump = fopen("wasapi_dump.raw", "wb");   /* 诊断采集（可删） */
        printf("[audio] WASAPI shared: %luHz %uch %s, %ums buffer\n",
               (unsigned long)g_mixfmt->nSamplesPerSec, g_out_ch, g_out_float ? "float32" : "int16",
               (unsigned)WASAPI_BUF_MS);
        return (int)g_mixfmt->nSamplesPerSec;
    }
    fprintf(stderr, "[audio] WASAPI init failed (hr=0x%lx), falling back to waveOut\n",
            (unsigned long)hr);
    if (g_render)  { g_render->Release();  g_render = 0; }
    if (g_wasapi)  { g_wasapi->Release();  g_wasapi = 0; }
    if (g_mixfmt)  { CoTaskMemFree(g_mixfmt); g_mixfmt = 0; }
    if (enumr)     enumr->Release();
    if (dev)       dev->Release();
    if (waveout_init() == 0) return SAMPLE_RATE;
    return 0;
}

/* 提交一块到 WASAPI 缓冲。调用前提：调用方已确认有可用空间
 * （事件驱动模式下由渲染线程按水位保证），故此处无等待循环。 */
static void wasapi_submit(const int16_t *buf, int frames)
{
    UINT32 pad = 0;
    if (FAILED(g_wasapi->GetCurrentPadding(&pad))) return;
    if (pad + (UINT32)frames > g_wasapi_buf) return;   /* 水位波动保险：放弃本块 */
    BYTE *p = 0;
    if (FAILED(g_render->GetBuffer(frames, &p))) return;
    if (g_out_float) {
        float *d = (float *)p;
        for (int i = 0; i < frames; i++) {
            float s = (float)buf[2 * i] / 32768.0f;
            for (int c = 0; c < g_out_ch; c++) d[(size_t)i * g_out_ch + c] = (c < 2) ? s : 0.0f;
        }
    } else {
        int16_t *d = (int16_t *)p;
        for (int i = 0; i < frames; i++)
            for (int c = 0; c < g_out_ch; c++)
                d[(size_t)i * g_out_ch + c] = (c < 2) ? buf[2 * i + c] : 0;
    }
    /* 诊断采集：实际送声卡的帧数据（仅启动后前 400 块） */
    if (g_dump && g_dump_blocks < 400) {
        fwrite(p, 1, (size_t)frames * g_out_ch * (g_out_float ? 4 : 2), g_dump);
        g_dump_blocks++;
    }
    g_render->ReleaseBuffer(frames, 0);
}

/* ---- waveOut 备用路径（四缓冲：先等播放完成再覆盖数据） ---- */
static int waveout_init(void)
{
    WAVEFORMATEX wfx;
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = SAMPLE_RATE;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = 4;
    wfx.nAvgBytesPerSec = SAMPLE_RATE * 4;
    timeBeginPeriod(1);                     /* 仅 waveOut 备用路径需要（事件等待粒度） */
    g_wave_event = CreateEvent(0, FALSE, FALSE, 0);
    if (waveOutOpen(&g_hwo, WAVE_MAPPER, &wfx,
                    (DWORD_PTR)g_wave_event, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR)
        return -1;
    memset(g_hdr, 0, sizeof g_hdr);
    g_audio_mode = 1;
    printf("[audio] waveOut opened (48kHz/16bit/stereo, %d-buffered event)\n", WIN_BUF_COUNT);
    return 0;
}

static void waveout_write(const int16_t *buf, int frames)
{
    if (g_audio_mode != 1) return;
    int idx = g_widx;
    WAVEHDR *h = &g_hdr[idx];
    /* 先等该缓冲上一轮播放完成，再覆盖数据（顺序不可颠倒——颠倒即撕裂杂音） */
    if (h->dwFlags & WHDR_PREPARED) {
        int guard = 0;
        while (!(h->dwFlags & WHDR_DONE)) {
            DWORD w = WaitForSingleObject(g_wave_event, 100);
            if (w == WAIT_TIMEOUT && ++guard > 50) {
                printf("[waveout] wait timeout, drop block\n");
                return;
            }
        }
        waveOutUnprepareHeader(g_hwo, h, sizeof(WAVEHDR));
    }
    memcpy(g_wbuf[idx], buf, (size_t)frames * 4);
    h->lpData = (LPSTR)g_wbuf[idx];
    h->dwBufferLength = (DWORD)frames * 4;
    waveOutPrepareHeader(g_hwo, h, sizeof(WAVEHDR));
    waveOutWrite(g_hwo, h, sizeof(WAVEHDR));
    g_widx = (g_widx + 1) % WIN_BUF_COUNT;
}

static void audio_write(const int16_t *buf, int frames)
{
    if (g_wasapi_ready) { wasapi_submit(buf, frames); return; }
    waveout_write(buf, frames);   /* 未启用时内部直接返回（静音模式靠补偿睡眠节拍） */
}

static void audio_close(void)
{
    if (g_wasapi_ready) {
        g_wasapi->Stop();
        if (g_render) g_render->Release();
        if (g_wasapi) g_wasapi->Release();
        if (g_mixfmt) CoTaskMemFree(g_mixfmt);
        if (g_wasapi_ev) CloseHandle(g_wasapi_ev);
        if (g_dump) { fclose(g_dump); g_dump = 0; }
        g_wasapi_ready = 0;
        return;
    }
    if (g_audio_mode == 1) {
        waveOutReset(g_hwo);
        waveOutClose(g_hwo);
        CloseHandle(g_wave_event);
        timeEndPeriod(1);
    }
}
#elif defined(WITH_ALSA)
/* ---- Linux：ALSA 多缓冲（实物低延迟路径） ----
 * 缓冲 4 个 period（约 21ms 余量）：SCHED_FIFO 被拒或被抢占时仍能吸收
 * 调度抖动，显著降低 XRUN 爆音概率；演奏延迟不受影响（首音进入空队列
 * 立即播出）。打开失败时 g_alsa_ready=0，audio_write 仅空跑防崩溃。 */
#include <alsa/asoundlib.h>
#define SAMPLE_RATE 44100   /* 44.1k：实物 I2S 杜邦飞线验证的稳定采样率（48k 飞线信号完整性不足，Windows 版仍 48k） */
#define AUDIO_FRAMES 2048                 /* 46.4ms 块：TCG 仿真摊薄每块固定开销（Windows 版 256） */
static snd_pcm_t *g_pcm;
static int      g_alsa_ready = 0;
static int      g_xruns = 0;
static int      g_audio_mode = 0;          /* 0=ALSA */

/* 配置 PCM 参数并 prepare；rate_out 返回协商后的采样率。
 * 蓝牙 A2DP（bluealsa）对 period/buffer 的约束与本地声卡不同：
 * 不做定制缓冲，用设备默认分块（bluealsa 内部已处理），失败即报错 */
static int audio_config_pcm(snd_pcm_t *pcm, const char *dev, unsigned *rate_out)
{
    snd_pcm_hw_params_t *hw;
    int err, dir = 0;
    unsigned rate = SAMPLE_RATE;
    snd_pcm_uframes_t period = AUDIO_FRAMES, buffer = AUDIO_FRAMES * 8;

    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(pcm, hw);
    snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(pcm, hw, 2);
    snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, &dir);
    snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, &dir);
    snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer);
    if ((err = snd_pcm_hw_params(pcm, hw)) < 0) {
        fprintf(stderr, "[alsa] hw_params: %s\n", snd_strerror(err));
        return err;
    }
    snd_pcm_hw_params_get_period_size(hw, &period, &dir);
    snd_pcm_hw_params_get_buffer_size(hw, &buffer);
    /* 启动阈值 = 整个缓冲：underrun 恢复后攒满缓冲才重新开播，
     * 避免"只写 1 块 -> 立即消费 -> 又断流"的低水位循环锁定 */
    {
        snd_pcm_sw_params_t *sw;
        snd_pcm_sw_params_alloca(&sw);
        snd_pcm_sw_params_current(pcm, sw);
        snd_pcm_sw_params_set_start_threshold(pcm, sw, buffer);
        snd_pcm_sw_params(pcm, sw);
    }
    printf("[alsa] %s rate=%u period=%lu buffer=%lu (%.2f/%.2f ms)\n",
           dev, rate, (unsigned long)period, (unsigned long)buffer,
           1000.0 * period / rate, 1000.0 * buffer / rate);
    snd_pcm_prepare(pcm);
    if (rate_out) *rate_out = rate;
    return 0;
}
static int audio_init(const char *dev)
{
    unsigned rate = SAMPLE_RATE;
    int err;
    if ((err = snd_pcm_open(&g_pcm, dev, SND_PCM_STREAM_PLAYBACK, 0)) < 0) {
        fprintf(stderr, "[alsa] open %s: %s\n", dev, snd_strerror(err));
        return 0;
    }
    if (audio_config_pcm(g_pcm, dev, &rate) < 0) {
        snd_pcm_close(g_pcm);
        return 0;
    }
    g_alsa_ready = 1;
    return (int)rate;                       /* 返回实际采样率（set_rate_near 后） */
}
static void audio_write(const int16_t *buf, int frames)
{
    {   /* 输出切换检查：Web 线程写 g_out_req，这里关流重开新设备。
         * 置于就绪检查之前——初次 init 失败（如声卡暂缺）时，
         * 之后任何一次切换尝试成功即可救活输出 */
        std::lock_guard<std::mutex> lk(g_out_mtx);
        if (strcmp(g_out_req, g_out_cur) != 0) {
            snd_pcm_t *np = NULL;
            unsigned nrate = SAMPLE_RATE;
            if (snd_pcm_open(&np, g_out_req, SND_PCM_STREAM_PLAYBACK, 0) >= 0 &&
                audio_config_pcm(np, g_out_req, &nrate) == 0) {
                if (g_alsa_ready) {
                    snd_pcm_drain(g_pcm);
                    snd_pcm_close(g_pcm);
                }
                g_pcm = np;
                snprintf(g_out_cur, sizeof g_out_cur, "%s", g_out_req);
                g_alsa_ready = 1;
                printf("[alsa] output -> %s rate=%u\n", g_out_cur, nrate);
            } else {
                fprintf(stderr, "[alsa] switch to %s failed, keep %s\n",
                        g_out_req, g_out_cur);
                snprintf(g_out_req, sizeof g_out_req, "%s", g_out_cur);
                if (np) snd_pcm_close(np);
            }
        }
    }
    if (!g_alsa_ready) return;              /* 音频未启用：仅空跑，渲染循环以 nanosleep 节拍 */
    {   /* 诊断 dump（验证后移除）：EPIANO_DUMP=1 时记录全部输出样本 */
        static FILE *df = NULL;
        if (!df) {
            const char *p = getenv("EPIANO_DUMP");
            if (p && p[0]) df = fopen(p, "wb");
        }
        if (df) fwrite(buf, 2, (size_t)frames * 2, df);
    }
    int err = snd_pcm_writei(g_pcm, buf, frames);
    if (err < 0) {
        g_xruns++;
        if (g_xruns % 100 == 1)
            fprintf(stderr, "\n[alsa] xrun #%d: %s\n", g_xruns, snd_strerror(err));
        snd_pcm_prepare(g_pcm);
        err = snd_pcm_writei(g_pcm, buf, frames);
        if (err < 0 && strcmp(g_out_cur, "default") != 0) {
            /* 蓝牙链路失效（耳机断开/超范围）：连续失败约 0.7s 自动回退默认输出 */
            static int bt_fail = 0;
            if (++bt_fail >= 15) {
                bt_fail = 0;
                fprintf(stderr, "[alsa] bt output broken, fallback to default\n");
                audio_request_output("default");
                g_bt_fallback = 1;
            }
        }
    }
}
static void audio_close(void)
{
    if (g_alsa_ready) snd_pcm_close(g_pcm);
}
#else
/* 无音频后端（纯 Web/状态验证）：offline 节拍自催 */
#define SAMPLE_RATE 48000
#define AUDIO_FRAMES 256
static int g_audio_mode = 2;
static void audio_write(const int16_t *buf, int frames) { (void)buf; (void)frames; }
static void audio_close(void) {}
#endif

/* ================= 命令环形缓冲（互斥锁保护） =================
 * 生产者有两个：stdin 注入线程与 Web 线程（消费者为渲染线程），
 * 原无锁 SPSC 假设被双生产者打破，head 竞争会导致命令丢失，
 * 因此 push/pop 全部走同一把互斥锁。 */
#define RB_SIZE 256
typedef struct {
    uint8_t note[RB_SIZE], on[RB_SIZE];
    volatile uint32_t head, tail;
} ringbuf_t;
static ringbuf_t g_rb;
static std::mutex g_rb_mtx;
static void rb_init(ringbuf_t *rb) { rb->head = rb->tail = 0; }
static int  rb_push(ringbuf_t *rb, uint8_t note, uint8_t on)
{
    std::lock_guard<std::mutex> lk(g_rb_mtx);
    uint32_t next = (rb->head + 1) & (RB_SIZE - 1);
    if (next == rb->tail) {
        printf("[rb] push FULL n=%u on=%u\n", note, on);
        return -1;
    }
    rb->note[rb->head] = note; rb->on[rb->head] = on;
    rb->head = next;
    printf("[rb] push n=%u on=%u ok\n", note, on);
    return 0;
}
static int  rb_pop(ringbuf_t *rb, uint8_t *note, uint8_t *on)
{
    std::lock_guard<std::mutex> lk(g_rb_mtx);
    if (rb->tail == rb->head) return -1;
    *note = rb->note[rb->tail]; *on = rb->on[rb->tail];
    rb->tail = (rb->tail + 1) & (RB_SIZE - 1);
    return 0;
}

/* ================= 共享状态 ================= */
typedef struct {
    char   wave[16];
    int    voices;
    int    volume;             /* 软件音量百分比（100 = 1.0 倍，编码器可调） */
    double cpu_percent;
    double latency_ms;
    int    xruns;
    int    wave_id;
    int    song;               /* 示范曲状态：0=停止，否则为曲目号+1 */
    char   song_name[24];      /* 播放中的曲目名（停止时为空串） */
    int    progress_ms;        /* 播放进度（毫秒） */
    int    duration_ms;        /* 当前曲目总时长（毫秒） */
    int    paused;             /* 暂停中 */
    int    music;              /* 音乐文件播放状态：0 停止 1 播放 2 暂停 */
    int    music_pos;          /* 音乐播放位置（秒） */
    int    music_dur;          /* 音乐总时长（秒） */
    int    fx;                 /* 当前音效预置号（0 = 关闭，见 g_fx_presets） */
    int    out_bt;             /* 实际输出：1 蓝牙耳机 0 音箱 */
    int    out_sel;            /* 输出选择：1 蓝牙耳机 0 音箱（见 g_out_sel） */
} status_t;

static status_t g_status = { "Piano", 0, 100, 0, 0, 0, 0, 0, "", 0, 0, 0, 0, 0 };
static pthread_mutex_t g_status_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile uint8_t g_running = 1;
/* 编码器增量：输入线程累加、渲染线程消费（单写单读，对齐 32 位访问原子） */
static volatile int32_t g_volume_step = 0;
/* Web 音量设置（Q8 绝对值）：Web 线程单写、渲染线程单读消费，-1 = 无新值 */
static volatile int32_t g_web_volume = -1;
/* 示范曲跳播目标（毫秒）：Web 线程单写、渲染线程单读消费，-1 = 无请求 */
static volatile int32_t g_song_seek_ms = -1;
/* ---- 音乐文件播放器（WAV 44.1k/16bit/立体声，流式混入渲染输出）----
 * 命令经 g_music_cmd 传递（1 播放 2 停止 3 暂停切换），seek 走 g_music_seek_ms；
 * 文件读写只在渲染线程，Web 线程仅写命令变量，避免竞争 */
#define MUSIC_DIR_DEFAULT "/home/epiano-sim/music"
#define MUSIC_OUT_RATE 44100   /* 声卡输出采样率（FLAC 源非 44.1k 时线性重采样到此） */
#ifdef __linux__
#include <FLAC/stream_decoder.h>
#include <mpg123.h>
/* FLAC 解码待播队列：解码回调写入、渲染循环消费（单生产者单消费者） */
#define FLAC_PEND_MAX 65536
static FLAC__StreamDecoder *g_flac = NULL;
static int        g_flac_rate = 44100;  /* FLAC 源采样率（元数据回填） */
static uint32_t   g_flac_total = 0;     /* FLAC 总样本数（每声道，元数据回填） */
static int16_t    g_flac_pend[FLAC_PEND_MAX]; /* 待播队列（交织 L/R） */
static int        g_flac_pend_n = 0;    /* 队列样本数 */
static int        g_flac_pend_r = 0;    /* 已消费指针 */
static double     g_flac_resamp_acc = 0;
static int32_t    g_music_gain = 256;   /* 音乐路块级 AGC 的 Q8 增益，跨块维持 */
static int        g_music_gain_new = 1; /* 新曲起始：首个非空块的增益直接到位，不走斜坡 */
/* ---- 多格式音乐解码器（FLAC + MP3） ---- */
#define MUSIC_DIR "/home/epiano-sim/music"
static int        g_music_fmt = 0;      /* 0=FLAC 1=MP3 */
static mpg123_handle *g_mpg = NULL;     /* mpg123 解码器（输出协商为 44100Hz 立体声 s16） */
/* 线性重采样源位置累积 */
#endif
static volatile int g_music_on = 0;      /* 播放中 */
static volatile int g_music_paused = 0;  /* 暂停中 */
static volatile int g_music_cmd = 0;     /* Web 命令：0 无 1 播放 2 停止 3 暂停切换 */
static volatile int g_music_mode = 0;    /* 播放模式：0 列表循环 1 顺序 2 随机 3 单曲循环 */
static volatile int32_t g_music_seek_ms = -1; /* 跳播目标毫秒 */
static char        g_music_fn[256] = ""; /* 当前文件名（不含路径，Web 路由写入） */
static uint32_t   g_music_frame_pos = 0; /* 当前帧位置（供进度显示） */
static uint32_t   g_music_frames = 0;    /* 总帧数 */
static int16_t    g_music_blk[AUDIO_FRAMES * 2]; /* 块级交织样本缓冲 L/R */
static int        g_music_blk_n = 0;     /* 本块有效交织样本数 */
static int        g_music_blk_i = 0;     /* 已消费样本索引 */
static double  g_max_block_ms = 0;
static uint32_t g_rendered = 0;
static const char *WAVE_NAMES[3] = { "Piano", "Strings", "Organ" };

/* 音色读/切统一走锁内访问器：g_cur_wave 曾被 Web/stdin/渲染三线程无同步读写 */
static uint8_t wave_get(void)
{
    pthread_mutex_lock(&g_status_mu);
    uint8_t w = (uint8_t)g_status.wave_id;
    pthread_mutex_unlock(&g_status_mu);
    return w;
}
static void wave_advance(void)
{
    pthread_mutex_lock(&g_status_mu);
    g_status.wave_id = (g_status.wave_id + 1) % 3;
    snprintf(g_status.wave, sizeof g_status.wave, "%s", WAVE_NAMES[g_status.wave_id]);
    pthread_mutex_unlock(&g_status_mu);
}
static status_t status_copy(void)
{
    pthread_mutex_lock(&g_status_mu);
    status_t s = g_status;
    pthread_mutex_unlock(&g_status_mu);
    return s;
}
static void status_publish(void)
{
    pthread_mutex_lock(&g_status_mu);
    status_t s = g_status;
    pthread_mutex_unlock(&g_status_mu);

    const char *final_path, *tmp_path;
#ifdef _WIN32
    final_path = "epiano_status.json";
    tmp_path   = "epiano_status.json.tmp";
#else
    final_path = "/tmp/epiano_status.json";
    tmp_path   = "/tmp/epiano_status.json.tmp";
#endif
    /* 先写临时文件再原子替换：OLED 边车/Web 不会读到写了一半的 JSON */
    FILE *f = fopen(tmp_path, "w");
    if (!f) return;
    fprintf(f, "{\"wave\":\"%s\",\"voices\":%d,\"volume\":%d,\"cpu_percent\":%.1f,"
               "\"latency_ms\":%.2f,\"xruns\":%d,\"song\":%d,\"song_name\":\"%s\","
               "\"progress_ms\":%d,\"duration_ms\":%d,\"paused\":%d,"
               "\"music\":%d,\"music_pos\":%d,\"music_dur\":%d}\n",
            s.wave, s.voices, s.volume, s.cpu_percent, s.latency_ms, s.xruns,
            s.song, s.song_name, s.progress_ms, s.duration_ms, s.paused,
            s.music, s.music_pos, s.music_dur);
    fclose(f);
    remove(final_path);
    rename(tmp_path, final_path);
}

/* ================= Web 线程（cpp-httplib） ================= */
#include "httplib.h"
/* ================= 蓝牙设备管理（供网页“声音输出”面板使用） =================
 * 通过命令行 bluetoothctl 完成，不引入 D-Bus 依赖；MAC 参数严格校验后才拼入命令。
 * 扫描是异步的：do=scan 立即返回，后台跑约 10 秒发现，页面轮询 do=list。 */
#include <vector>
#include <algorithm>
struct bt_dev_t {
    std::string mac, name;
    bool paired = false, trusted = false, connected = false, audio = false;
};
static volatile int g_bt_scanning = 0;
static std::string bt_run(const char *cmd)
{
    std::string out;
    FILE *pp = popen(cmd, "r");
    if (!pp) return out;
    char buf[4096]; size_t n;
    while ((n = fread(buf, 1, sizeof buf, pp)) > 0) out.append(buf, n);
    pclose(pp);
    return out;
}
/* 严格的 XX:XX:XX:XX:XX:XX 校验（命令注入防线） */
static bool bt_mac_ok(const std::string &m)
{
    if (m.size() != 17) return false;
    for (size_t i = 0; i < 17; i++) {
        if (i % 3 == 2) { if (m[i] != ':') return false; }
        else if (!isxdigit((unsigned char)m[i])) return false;
    }
    return true;
}
/* 取 bluetoothctl info 输出中某字段的值（行格式 "\tKey: value"） */
static std::string bt_field(const std::string &o, const char *key)
{
    std::string k = std::string("\n\t") + key + ":";
    size_t p = o.find(k);
    if (p == std::string::npos) return "";
    p += k.size();
    size_t e = o.find('\n', p);
    std::string v = o.substr(p, (e == std::string::npos) ? std::string::npos : e - p);
    size_t a = v.find_first_not_of(" \t\r"), b = v.find_last_not_of(" \t\r");
    return (a == std::string::npos) ? "" : v.substr(a, b - a + 1);
}
/* 设备是否处于某状态（Paired / Connected / Trusted） */
static bool bt_state(const std::string &mac, const char *field)
{
    return bt_field(bt_run(("bluetoothctl info " + mac + " 2>/dev/null").c_str()), field) == "yes";
}
static std::string json_esc(const std::string &s)
{
    std::string r;
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { r += '\\'; r += (char)c; }
        else if (c == '\n' || c == '\r' || c == '\t') r += ' ';
        else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); r += b; }
        else r += (char)c;
    }
    return r;
}
/* 已知设备列表（已连接 > 已配对 > 音频 > 其它，组内按名称）。
 * 音频设备判定：设备类图标为 audio-*，或带 A2DP Audio Sink 服务 */
static void bt_list(std::vector<bt_dev_t> &v)
{
    std::string o = bt_run("bluetoothctl devices 2>/dev/null");
    size_t p = 0;
    while ((p = o.find("Device ", p)) != std::string::npos) {
        p += 7;
        size_t e = o.find('\n', p);
        std::string line = o.substr(p, (e == std::string::npos) ? std::string::npos : e - p);
        p = (e == std::string::npos) ? o.size() : e + 1;
        std::string mac = line.size() >= 17 ? line.substr(0, 17) : "";
        if (!bt_mac_ok(mac)) continue;
        bt_dev_t d;
        d.mac = mac;
        std::string info = bt_run(("bluetoothctl info " + mac + " 2>/dev/null").c_str());
        d.name = bt_field(info, "Name");
        if (d.name.empty()) {
            size_t a = line.find_first_not_of(' ', 17);
            d.name = (a == std::string::npos) ? "未命名设备 " + mac.substr(13) : line.substr(a);
        }
        d.paired    = bt_field(info, "Paired") == "yes";
        d.trusted   = bt_field(info, "Trusted") == "yes";
        d.connected = bt_field(info, "Connected") == "yes";
        std::string icon = bt_field(info, "Icon");
        d.audio = (icon.compare(0, 6, "audio-") == 0) || info.find("Audio Sink") != std::string::npos;
        v.push_back(d);
    }
    std::sort(v.begin(), v.end(), [](const bt_dev_t &a, const bt_dev_t &b) {
        auto key = [](const bt_dev_t &d) { return d.connected ? 0 : d.paired ? 1 : d.audio ? 2 : 3; };
        return key(a) != key(b) ? key(a) < key(b) : a.name < b.name;
    });
}
/* 设备表 + 输出状态的 JSON（面板轮询接口的返回） */
static std::string bt_list_json()
{
    std::vector<bt_dev_t> v;
    bt_list(v);
    char cur[128];
    audio_query_output(cur, sizeof cur);
    char name[96] = "";
    bool btUp = false;
#ifdef __linux__
    char mac[32] = "";
    btUp = bt_get_connected(mac, sizeof mac, name, sizeof name);
#endif
    bool curBt = btUp && strcmp(cur, "default") != 0;
    std::string j = "{\"ok\":1,\"scanning\":" + std::to_string(g_bt_scanning) +
        ",\"sel\":" + std::to_string((int)g_out_sel) +
        ",\"cur\":\"" + (curBt ? "bt" : "usb") + "\",\"bt\":" + (btUp ? "1" : "0") +
        ",\"cur_name\":\"" + json_esc(curBt ? name : "") + "\",\"devices\":[";
    bool first = true;
    for (const bt_dev_t &d : v) {
        if (!first) j += ',';
        first = false;
        j += "{\"mac\":\"" + d.mac + "\",\"name\":\"" + json_esc(d.name) + "\",\"paired\":" +
             (d.paired ? "1" : "0") + ",\"trusted\":" + (d.trusted ? "1" : "0") +
             ",\"connected\":" + (d.connected ? "1" : "0") + ",\"audio\":" + (d.audio ? "1" : "0") + "}";
    }
    return j + "]}";
}
/* 后台扫描线程：发现约 10 秒后停止 */
static void *bt_scan_thread(void *)
{
    bt_run("bluetoothctl --timeout 10 scan on >/dev/null 2>&1");
    bt_run("bluetoothctl scan off >/dev/null 2>&1");
    g_bt_scanning = 0;
    return NULL;
}

/* ---- 三页共用的“声音输出 / 蓝牙设备”组件 ----
 * 按钮 <button class="out-btn" id="btnOut"> 由各页按自己的布局放置；
 * 样式、浮层 DOM 与脚本用下列宏拼入每个页面（只用各页已定义的主题变量） */
#define OUT_CSS \
    "/* ===== 声音输出 / 蓝牙设备面板（三页共用） ===== */" \
    ".out-btn{appearance:none;border:1px solid var(--line);background:var(--panel);color:var(--txt);" \
    "  cursor:pointer;font-family:inherit;font-size:12px;line-height:1;height:28px;padding:0 11px;border-radius:14px;" \
    "  white-space:nowrap;display:inline-flex;align-items:center;gap:5px;transition:all .15s;}" \
    ".out-btn:hover{border-color:var(--green);color:var(--green)}" \
    ".out-btn.btb{background:var(--green-dim);border-color:var(--green);color:var(--green);font-weight:600}" \
    "#btnOut svg{width:14px;height:14px;flex:none;fill:currentColor}" \
    ".outpop{position:fixed;z-index:70;display:none;width:340px;max-width:calc(100vw - 24px);" \
    "  max-height:calc(100vh - 24px);overflow:auto;box-sizing:border-box;padding:14px;" \
    "  background:var(--panel);backdrop-filter:blur(14px);-webkit-backdrop-filter:blur(14px);" \
    "  border:1px solid var(--line);border-radius:14px;box-shadow:0 10px 34px rgba(0,0,0,.22);" \
    "  font-size:12px;line-height:1.4;color:var(--txt);text-align:left;user-select:none;}" \
    ".outpop.show{display:block}" \
    ".outttl{display:flex;align-items:center;justify-content:space-between;font-size:13px;font-weight:700;margin-bottom:10px}" \
    ".outx{color:var(--sub);text-decoration:none;font-size:13px;padding:0 4px;cursor:pointer}" \
    ".outopts{display:flex;gap:8px;margin-bottom:8px}" \
    ".outopt{flex:1;display:flex;flex-direction:column;align-items:center;justify-content:center;gap:2px;height:46px;" \
    "  border-radius:10px;border:1px solid var(--line);background:transparent;color:var(--sub);" \
    "  font-family:inherit;cursor:pointer;transition:all .15s;}" \
    ".outopt b{font-size:12.5px;font-weight:600}.outopt small{font-size:10px;font-weight:400}" \
    ".outopt:hover{border-color:var(--green)}" \
    ".outopt.sel{background:var(--green-dim);border-color:var(--green);color:var(--green)}" \
    ".outst{font-size:11.5px;color:var(--sub);line-height:1.5;margin-bottom:8px;word-break:break-all}" \
    ".outst.err{color:#e57373}" \
    ".outsec{display:flex;align-items:center;justify-content:space-between;margin:8px 0 4px;color:var(--sub);font-size:11.5px}" \
    ".outscan{appearance:none;border:1px solid var(--line);background:transparent;color:var(--green);" \
    "  font-family:inherit;font-size:11.5px;border-radius:10px;height:26px;padding:0 10px;cursor:pointer}" \
    ".outscan:disabled{opacity:.5;cursor:default}" \
    ".outdev{display:flex;align-items:center;gap:8px;padding:6px 8px;border-radius:9px}" \
    ".outdev:hover{background:rgba(128,128,128,.10)}" \
    ".outdot{width:8px;height:8px;border-radius:50%;flex:none;background:var(--dim)}" \
    ".outdot.on{background:var(--green);box-shadow:0 0 0 3px var(--green-dim)}" \
    ".outnm{flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}" \
    ".outtg{font-size:10.5px;color:var(--sub);white-space:nowrap}" \
    ".outact{appearance:none;border:1px solid var(--line);background:transparent;color:var(--txt);" \
    "  font-family:inherit;font-size:11px;border-radius:8px;height:24px;padding:0 8px;cursor:pointer;white-space:nowrap}" \
    ".outact.pri{background:var(--green);border-color:var(--green);color:#fff}" \
    ".outact:disabled{opacity:.5;cursor:default}" \
    ".outmore{font-size:11px;color:var(--dim);cursor:pointer;margin-top:4px}" \
    ".outempty{color:var(--dim);font-size:11.5px;padding:8px}" \
    ".outhint{font-size:10.5px;color:var(--dim);margin-top:10px;line-height:1.5}" \
    "@media(max-width:760px){.out-btn .out-txt{display:none}.out-btn{padding:0;width:28px;justify-content:center}}"
#define OUT_HTML \
    "<div class=\"outpop\" id=\"outpop\"></div>"
#define OUT_JS \
    "/* ===== 声音输出 / 蓝牙设备面板（三页共用） ===== */" \
    "var OUT={open:false,scanning:false,busy:false,msg:'',msgErr:false,data:null,more:false,timer:0,last:null,bound:false};" \
    "function outEl(id){return document.getElementById(id);}" \
    "function outEsc(s){return String(s==null?'':s).replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;').replace(/\\x22/g,'&quot;');}" \
    "var OUT_ISPK='<svg viewBox=\"0 0 24 24\"><path d=\"M3 9v6h4l5 5V4L7 9H3zm13.5 3a4.5 4.5 0 0 0-2.5-4.03v8.05A4.5 4.5 0 0 0 16.5 12zM14 3.23v2.06c2.89.86 5 3.54 5 6.71s-2.11 5.85-5 6.71v2.06c4.01-.91 7-4.49 7-8.77s-2.99-7.86-7-8.77z\"/></svg>';" \
    "var OUT_IBT='<svg viewBox=\"0 0 24 24\"><path d=\"M4 14v-1a8 8 0 0 1 16 0v1\" fill=\"none\" stroke=\"currentColor\" stroke-width=\"2\" stroke-linecap=\"round\"/><rect x=\"3\" y=\"13\" width=\"4\" height=\"7\" rx=\"1.8\"/><rect x=\"17\" y=\"13\" width=\"4\" height=\"7\" rx=\"1.8\"/></svg>';" \
    "function outSync(s){" \
    "  if(typeof s.out==='undefined')return;" \
    "  var bt=(s.out==='bt');if(OUT.last===bt)return;OUT.last=bt;" \
    "  var b=outEl('btnOut');if(!b)return;" \
    "  b.innerHTML=(bt?OUT_IBT:OUT_ISPK)+'<span class=\"out-txt\">'+(bt?'蓝牙':'音箱')+'</span>';" \
    "  b.classList.toggle('btb',bt);" \
    "  b.title=bt?'声音输出：蓝牙耳机':'声音输出：音箱';}" \
    "function outPlace(){" \
    "  var b=outEl('btnOut'),p=outEl('outpop');if(!b||!p)return;" \
    "  var r=b.getBoundingClientRect(),down=(r.top+r.height/2)<(window.innerHeight*0.55);" \
    "  p.style.left=p.style.top=p.style.bottom='';" \
    "  if(down)p.style.top=(r.bottom+8)+'px';else p.style.bottom=(window.innerHeight-r.top+8)+'px';" \
    "  var w=p.offsetWidth,l=r.right-w;if(l<8)l=8;if(l+w>window.innerWidth-8)l=window.innerWidth-8-w;" \
    "  p.style.left=l+'px';}" \
    "function outClose(){OUT.open=false;clearTimeout(OUT.timer);var p=outEl('outpop');if(p)p.classList.remove('show');}" \
    "function outToggle(){" \
    "  var p=outEl('outpop');if(!p)return;" \
    "  if(OUT.open){outClose();return;}" \
    "  OUT.open=true;OUT.msg='';p.classList.add('show');outPlace();outLoad();}" \
    "function outLoad(){" \
    "  clearTimeout(OUT.timer);" \
    "  fetch('/api/bt?do=list',{cache:'no-store'}).then(function(r){return r.json();}).then(function(d){" \
    "    OUT.data=d;OUT.scanning=!!d.scanning;outRender();}).catch(function(){OUT.data=null;outRender();});" \
    "  if(OUT.open)OUT.timer=setTimeout(outLoad,OUT.scanning?2000:5000);}" \
    "function outDis(){return OUT.busy?' disabled':'';}" \
    "function outBtn(act,mac,cls,txt){" \
    "  return '<button class=\"outact '+cls+'\" data-act=\"'+act+'\" data-mac=\"'+mac+'\"'+outDis()+'>'+txt+'</button>';}" \
    "function outRow(x,tag,acts){" \
    "  return '<div class=\"outdev\"><span class=\"outdot'+(x.connected?' on':'')+'\"></span>" \
    "    <span class=\"outnm\" title=\"'+outEsc(x.name)+'\">'+outEsc(x.name)+'</span><span class=\"outtg\">'+tag+'</span>'+acts+'</div>';}" \
    "function outRender(){" \
    "  var p=outEl('outpop');if(!p)return;var d=OUT.data,h='';" \
    "  h+='<div class=\"outttl\">声音输出<a class=\"outx\" data-act=\"close\">✕</a></div>';" \
    "  h+='<div class=\"outopts\">'" \
    "   +'<button class=\"outopt'+((!d||d.sel===0)?' sel':'')+'\" data-act=\"pick0\"'+outDis()+'><b>音箱</b><small>USB 声卡</small></button>'" \
    "   +'<button class=\"outopt'+((d&&d.sel===1)?' sel':'')+'\" data-act=\"pick1\"'+outDis()+'><b>蓝牙耳机</b><small>连上后自动使用</small></button>'" \
    "  +'</div>';" \
    "  var st='';" \
    "  if(!d){st='无法读取树莓派的蓝牙状态';}" \
    "  else{st=(d.cur==='bt')?('正在使用：蓝牙耳机'+(d.cur_name?(' · '+d.cur_name):'')):'正在使用：音箱（USB 声卡）';" \
    "    if(d.sel===1&&d.cur!=='bt')st+='；耳机未连接，连上后自动切换';" \
    "    if(d.sel===0&&d.bt>0&&d.cur!=='bt')st+='；耳机已连接，点“蓝牙耳机”切换';" \
    "    if(d.sel===0&&d.cur==='bt')st+='；音箱设备暂时打不开';}" \
    "  h+='<div class=\"outst\">'+outEsc(st)+'</div>';" \
    "  if(d){" \
    "    var con=[],pc=[],np=[],oth=[],i,x;" \
    "    for(i=0;i<d.devices.length;i++){x=d.devices[i];" \
    "      if(!x.audio)oth.push(x);else if(x.connected)con.push(x);else if(x.paired)pc.push(x);else np.push(x);}" \
    "    h+='<div class=\"outsec\"><span>蓝牙设备'+(OUT.scanning?'（正在扫描…）':'')+'</span>'" \
    "     +'<button class=\"outscan\" data-act=\"scan\"'+((OUT.scanning||OUT.busy)?' disabled':'')+'>'+(OUT.scanning?'扫描中…':'扫描设备')+'</button></div>';" \
    "    if(OUT.busy)h+='<div class=\"outempty\">正在配对 / 连接，可能需要几秒…</div>';" \
    "    for(i=0;i<con.length;i++)h+=outRow(con[i],'已连接',outBtn('disconnect',con[i].mac,'','断开')+outBtn('remove',con[i].mac,'','忘记'));" \
    "    for(i=0;i<pc.length;i++)h+=outRow(pc[i],'已配对',outBtn('connect',pc[i].mac,'pri','连接')+outBtn('remove',pc[i].mac,'','忘记'));" \
    "    for(i=0;i<np.length;i++)h+=outRow(np[i],'未配对',outBtn('pair',np[i].mac,'pri','配对并连接'));" \
    "    if(!con.length&&!pc.length&&!np.length)h+='<div class=\"outempty\">'+(OUT.scanning?'正在搜索附近的蓝牙音频设备…':'还没有可用的蓝牙音频设备：让耳机进入配对模式后点“扫描设备”')+'</div>';" \
    "    if(oth.length){" \
    "      h+='<div class=\"outmore\" data-act=\"more\">'+(OUT.more?'▾':'▸')+' 其它设备（'+oth.length+'，非音频）</div>';" \
    "      if(OUT.more)for(i=0;i<oth.length;i++)h+=outRow(oth[i],'非音频',outBtn('remove',oth[i].mac,'','移除'));}}" \
    "  if(OUT.msg)h+='<div class=\"outst'+(OUT.msgErr?' err':'')+'\">'+outEsc(OUT.msg)+'</div>';" \
    "  h+='<div class=\"outhint\">耳机连上后自动切换到耳机，断开后自动回到音箱。配对时请让耳机处于配对模式（指示灯快闪）。</div>';" \
    "  p.innerHTML=h;outPlace();}" \
    "function outPick(bt){" \
    "  OUT.msg='';OUT.msgErr=false;" \
    "  if(bt&&(!OUT.data||!OUT.data.bt)){OUT.msgErr=true;OUT.msg='没有已连接的蓝牙耳机：请在下面扫描并选择设备';if(!OUT.scanning)outScan();outRender();return;}" \
    "  fetch('/api/audio-out?dev='+(bt?'bt':'usb'),{cache:'no-store'}).then(function(r){return r.json();}).then(function(d){" \
    "    if(!d.ok){OUT.msgErr=true;OUT.msg=d.err||'切换失败';outRender();}outLoad();})" \
    "  .catch(function(){OUT.msgErr=true;OUT.msg='切换失败：树莓派未响应';outRender();});}" \
    "function outScan(){" \
    "  OUT.msg='';OUT.msgErr=false;OUT.scanning=true;outRender();" \
    "  fetch('/api/bt?do=scan',{cache:'no-store'}).then(function(){outLoad();})" \
    "  .catch(function(){OUT.scanning=false;OUT.msgErr=true;OUT.msg='扫描失败：树莓派未响应';outRender();});}" \
    "function outCmd(act,mac){" \
    "  if(OUT.busy)return;OUT.busy=true;OUT.msg='';outRender();" \
    "  fetch('/api/bt?do='+act+'&mac='+encodeURIComponent(mac),{cache:'no-store'}).then(function(r){return r.json();})" \
    "  .then(function(d){OUT.busy=false;OUT.msgErr=!d.ok;OUT.msg=d.ok?(d.msg||'操作成功'):(d.err||'操作失败');outLoad();})" \
    "  .catch(function(){OUT.busy=false;OUT.msgErr=true;OUT.msg='操作失败：树莓派未响应';outRender();});}" \
    "(function(){" \
    "  var b=outEl('btnOut'),p=outEl('outpop');if(!b||!p)return;" \
    "  b.addEventListener('click',function(e){e.stopPropagation();outToggle();});" \
    "  outSync({out:'usb'});" \
    "  fetch('/api/status',{cache:'no-store'}).then(function(r){return r.json();}).then(outSync).catch(function(){});" \
    "  p.addEventListener('click',function(e){var t=e.target.closest('[data-act]');if(!t)return;" \
    "    var a=t.getAttribute('data-act'),mac=t.getAttribute('data-mac')||'';" \
    "    if(OUT.busy&&a!=='close'&&a!=='more')return;" \
    "    if(a==='close')outClose();else if(a==='more'){OUT.more=!OUT.more;outRender();}" \
    "    else if(a==='scan')outScan();else if(a==='pick0'||a==='pick1')outPick(a==='pick1'?1:0);else outCmd(a,mac);});" \
    "  document.addEventListener('pointerdown',function(e){" \
    "    if(!OUT.open)return;if(!p.contains(e.target)&&!b.contains(e.target))outClose();});" \
    "  window.addEventListener('resize',function(){if(OUT.open)outPlace();});" \
    "})();"

/* 全局服务器对象：main 退出前 stop() 以解除 listen 阻塞
 * （旧版 join(web) 永远卡死——g_running 置位唤醒不了阻塞的 listen） */
static httplib::Server g_svr;

/* ---- 三页面路由变量（由 embed_3pages.py 嵌入） ---- */
static const char *page_home =
    "<!DOCTYPE html>"
    "<html lang=\"zh-CN\">"
    "<head>"
    "<meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>ePiano · 主页</title>"
    "<style>"
    "*{margin:0;padding:0;box-sizing:border-box}"
    "html,body{min-height:100%}"
    ":root{"
    "  --panel:#1a1c22; --line:rgba(255,255,255,.07);"
    "  --txt:#e6e8ec; --sub:#8f959e; --dim:#5f6570;"
    "  --green:#31c27c; --green2:#3ddc93; --green-dim:rgba(49,194,124,.14);"
    "}"
    "body{"
    "  font-family:\"Segoe UI\",system-ui,-apple-system,\"PingFang SC\",\"Microsoft YaHei\",sans-serif;"
    "  color:var(--txt);"
    "  background:radial-gradient(1100px 600px at 20% -10%,rgba(49,194,124,.10),transparent 60%),"
    "             radial-gradient(900px 500px at 90% 110%,rgba(49,194,124,.06),transparent 60%),"
    "             #121317;"
    "  min-height:100vh; display:flex; align-items:center; justify-content:center;"
    "  padding:26px 14px; overflow-x:hidden;"
    "  user-select:none; -webkit-user-select:none;"
    "}"
    ".stage{width:100%;max-width:640px;animation:fadein .5s ease}"
    "@keyframes fadein{from{opacity:0;transform:translateY(10px)}to{opacity:1;transform:none}}"
    ".card{"
    "  background:rgba(16,19,26,.68);"
    "  backdrop-filter:blur(14px) saturate(1.1); -webkit-backdrop-filter:blur(14px) saturate(1.1);"
    "  border:1px solid rgba(255,255,255,.09); border-radius:22px;"
    "  box-shadow:0 24px 70px rgba(30,50,40,.30), inset 0 1px 0 rgba(255,255,255,.06);"
    "  padding:38px 36px 30px;"
    "}"
    ".brand{display:flex;align-items:center;gap:14px;margin-bottom:10px}"
    ".logo{"
    "  width:46px;height:46px;border-radius:13px;flex:none;"
    "  background:linear-gradient(135deg,#31c27c,#1fa465);"
    "  display:flex;align-items:center;justify-content:center;"
    "  box-shadow:0 6px 18px rgba(49,194,124,.35);"
    "}"
    ".logo svg{width:24px;height:24px;fill:#fff}"
    "h1{font-size:25px;letter-spacing:2px;font-weight:700}"
    ".sub{margin-top:3px;font-size:10px;color:var(--dim);letter-spacing:2.6px}"
    ".desc{margin:12px 0 28px;font-size:12.5px;color:var(--sub);letter-spacing:.6px;line-height:1.7}"
    ".tiles{display:flex;flex-direction:column;gap:16px}"
    ".tile{"
    "  display:flex;align-items:center;gap:18px;padding:20px 22px;"
    "  border-radius:14px;cursor:pointer;text-decoration:none;color:var(--txt);"
    "  background:rgba(255,255,255,.055);border:1px solid var(--line);"
    "  transition:all .22s ease;"
    "}"
    ".tile:hover{transform:translateY(-3px);border-color:rgba(49,194,124,.45);box-shadow:0 12px 32px rgba(0,0,0,.35)}"
    ".tile:active{transform:translateY(0)}"
    ".tile .icon{"
    "  width:50px;height:50px;border-radius:12px;flex:none;"
    "  display:flex;align-items:center;justify-content:center;"
    "}"
    ".tile .icon svg{width:24px;height:24px;fill:#fff}"
    ".tile.piano .icon{background:linear-gradient(135deg,#e8a33d,#d08a25);box-shadow:0 4px 12px rgba(232,163,61,.3)}"
    ".tile.player .icon{background:linear-gradient(135deg,#31c27c,#1fa465);box-shadow:0 4px 12px rgba(49,194,124,.3)}"
    ".tile .txt{flex:1}"
    ".tile .ttl{display:block;font-size:16px;font-weight:600;letter-spacing:1px;margin-bottom:4px}"
    ".tile .dsc{display:block;font-size:11.5px;color:var(--sub);letter-spacing:.4px;line-height:1.5}"
    ".tile .arrow{font-size:20px;color:var(--dim);transition:all .22s}"
    ".tile:hover .arrow{color:var(--green);transform:translateX(4px)}"
    ".footer{margin-top:26px;text-align:center;font-size:10px;color:var(--dim);letter-spacing:1.8px;opacity:.6}"
    "@media(max-width:560px){"
    "  .card{padding:24px 18px}"
    "  .tile{padding:16px 14px}"
    "}"
    OUT_CSS
    "</style>"
    "</head>"
    "<body>"
    "<canvas id=\"bgpoem\" style=\"position:fixed;inset:0;z-index:0\"></canvas>"
    "<div class=\"stage\" style=\"position:relative;z-index:1\">"
    "<div class=\"card\">"
    "  <div class=\"brand\">"
    "    <span class=\"logo\"><svg viewBox=\"0 0 24 24\"><path d=\"M12 3v10.55A4 4 0 1 0 14 17V7h4V3h-6z\"/></svg></span>"
    "    <div><h1>ePiano</h1>"
    "    <div class=\"sub\">RASPBERRY PI · EMBEDDED LINUX · REAL-TIME SYNTH</div></div>"
    "    <button class=\"out-btn\" id=\"btnOut\" style=\"margin-left:auto\" title=\"声音输出\"><span class=\"out-txt\">音箱</span></button>"
    "  </div>"
    "  <div class=\"desc\">树莓派嵌入式实时多音色电子琴 &amp; 无损音乐播放系统</div>"
    "  <div class=\"tiles\">"
    "    <a class=\"tile piano\" href=\"/piano\">"
    "      <span class=\"icon\"><svg viewBox=\"0 0 24 24\"><path d=\"M9 18V5h12v13H9zm-6 0v-6h4v6H3zm2-4v2H5v-2H5z\"/></svg></span>"
    "      <span class=\"txt\">"
    "        <span class=\"ttl\">电子琴演奏</span>"
    "        <span class=\"dsc\">25 键实时多音色合成 · 示范曲 · 虚拟频谱</span>"
    "      </span>"
    "      <span class=\"arrow\">›</span>"
    "    </a>"
    "    <a class=\"tile player\" href=\"/player\">"
    "      <span class=\"icon\"><svg viewBox=\"0 0 24 24\"><path d=\"M20 4H4v13h3v3l4-3h9V4zm-7 7h-2v-2h2v2zm-4 0H7v-2h2v2zm10 0h-2v-2h2v2z\"/></svg></span>"
    "      <span class=\"txt\">"
    "        <span class=\"ttl\">音乐播放器</span>"
    "        <span class=\"dsc\">FLAC 无损音乐库 · 播放列表 · 高保真回放</span>"
    "      </span>"
    "      <span class=\"arrow\">›</span>"
    "    </a>"
    "  </div>"
    "  <div class=\"footer\">RASPBERRY PI 3B+ · PCM5102 I2S DAC · 44.1kHz</div>"
    "</div>"
    "</div>"
    OUT_HTML
    "<script>"
    OUT_JS
    /* 主页没有状态轮询，按钮文字靠这里的慢速轮询刷新 */
    "setInterval(function(){fetch('/api/status',{cache:'no-store'}).then(function(r){return r.json();}).then(outSync).catch(function(){});},4000);"
    "/* ===== 诗意背景：春山晨韵（丰富线条精简版） ===== */"
    "var bg=document.getElementById('bgpoem'),bctx=bg.getContext('2d');"
    "var bw_=0,bh_=0;"
    "function resizeBg(){"
    "  var d=window.devicePixelRatio||1;"
    "  bw_=window.innerWidth; bh_=window.innerHeight;"
    "  bg.width=bw_*d; bg.height=bh_*d;"
    "  bctx.setTransform(d,0,0,d,0,0);"
    "}"
    "window.addEventListener('resize',resizeBg); resizeBg();"
    "var petals=[];"
    "for(var pi=0;pi<14;pi++){"
    "  petals.push({x:Math.random()*bw_, y:Math.random()*bh_,"
    "    s:3.2+Math.random()*3.6, sp:.22+Math.random()*.4,"
    "    sw:18+Math.random()*30, ph:Math.random()*6.28,"
    "    rot:Math.random()*6.28, rs:(Math.random()-.5)*.018});"
    "}"
    "var clouds=[];"
    "for(var ci=0;ci<3;ci++){"
    "  clouds.push({x:Math.random()*bw_, y:40+Math.random()*110,"
    "    s:.6+Math.random()*.9, sp:.04+Math.random()*.06});"
    "}"
    "var MTS=["
    "  {b:.52, a:.055, k:.0046, sp:.0014, fill:'rgba(150,184,168,.30)', line:'rgba(210,228,216,.45)'},"
    "  {b:.60, a:.075, k:.0060, sp:.0025, fill:'rgba(126,163,143,.38)', line:'rgba(200,224,206,.40)'},"
    "  {b:.68, a:.095, k:.0076, sp:.0039, fill:'rgba(100,148,124,.46)', line:'rgba(186,216,196,.38)'},"
    "  {b:.77, a:.115, k:.0094, sp:.0055, fill:'rgba(74,126,100,.54)', line:'rgba(172,206,182,.36)'},"
    "  {b:.86, a:.125, k:.0112, sp:.0074, fill:'rgba(52,106,82,.62)',  line:'rgba(158,196,172,.34)'}"
    "];"
    "function ridgeY(x, m, ph){"
    "  var base = Math.sin(x*m.k+ph)*.42"
    "           + Math.sin(x*m.k*2.3+ph*1.3)*.22"
    "           + Math.sin(x*m.k*4.1+ph*2.1)*.12"
    "           + Math.sin(x*m.k*.47+ph*.5)*.55;"
    "  var ridg = 1-Math.abs(Math.sin(x*m.k*1.35+ph*.8));"
    "  return m.b*bh_ - (base*.62 + ridg*.42) * m.a*bh_;"
    "}"
    "function drawMountain(m, ph){"
    "  var pts=[];"
    "  for(var x=0;x<=bw_+8;x+=6) pts.push([x, ridgeY(x,m,ph)]);"
    "  bctx.fillStyle=m.fill;"
    "  bctx.beginPath();"
    "  bctx.moveTo(pts[0][0],pts[0][1]);"
    "  for(var i=1;i<pts.length;i++) bctx.lineTo(pts[i][0],pts[i][1]);"
    "  bctx.lineTo(bw_+8,bh_); bctx.lineTo(-8,bh_); bctx.closePath();"
    "  bctx.fill();"
    "  bctx.strokeStyle=m.line;"
    "  bctx.lineWidth=1;"
    "  bctx.beginPath();"
    "  bctx.moveTo(pts[0][0],pts[0][1]);"
    "  for(var j=1;j<pts.length;j++) bctx.lineTo(pts[j][0],pts[j][1]);"
    "  bctx.stroke();"
    "}"
    "function drawCloud(x,y,s){"
    "  bctx.fillStyle='rgba(255,255,255,.6)';"
    "  bctx.beginPath();"
    "  bctx.ellipse(x,y,46*s,15*s,0,0,6.29);"
    "  bctx.ellipse(x-26*s,y+5*s,30*s,11*s,0,0,6.29);"
    "  bctx.ellipse(x+30*s,y+4*s,32*s,12*s,0,0,6.29);"
    "  bctx.fill();"
    "}"
    "function drawPetal(x,y,s,rot){"
    "  bctx.save();"
    "  bctx.translate(x,y); bctx.rotate(rot);"
    "  bctx.fillStyle='rgba(255,162,188,.80)';"
    "  bctx.beginPath();"
    "  bctx.ellipse(0,0,s*1.5,s*.85,0,0,6.29);"
    "  bctx.fill();"
    "  bctx.restore();"
    "}"
    "function drawPoem(){"
    "  var w=bw_,h=bh_,t=Date.now();"
    "  var sky=bctx.createLinearGradient(0,0,0,h);"
    "  sky.addColorStop(0,'#c9dce9'); sky.addColorStop(.5,'#eee6d6'); sky.addColorStop(1,'#f4e2cf');"
    "  bctx.fillStyle=sky; bctx.fillRect(0,0,w,h);"
    "  var sx=w*.78, sy=h*.13, sr=Math.min(w,h)*.36;"
    "  var sun=bctx.createRadialGradient(sx,sy,0,sx,sy,sr);"
    "  sun.addColorStop(0,'rgba(255,208,140,.6)'); sun.addColorStop(1,'rgba(255,208,140,0)');"
    "  bctx.fillStyle=sun; bctx.fillRect(0,0,w,h);"
    "  for(var ci=0;ci<clouds.length;ci++){"
    "    var c=clouds[ci];"
    "    c.x+=c.sp*.5; if(c.x>w+140) c.x=-140;"
    "    drawCloud(c.x,c.y,c.s);"
    "  }"
    "  for(var mi=0;mi<MTS.length;mi++) drawMountain(MTS[mi], t*MTS[mi].sp);"
    "  var wy=h*.92;"
    "  var water=bctx.createLinearGradient(0,wy,0,h);"
    "  water.addColorStop(0,'rgba(142,178,164,.50)');"
    "  water.addColorStop(1,'rgba(96,140,120,.58)');"
    "  bctx.fillStyle=water;"
    "  bctx.fillRect(0,wy,w,h-wy);"
    "  bctx.strokeStyle='rgba(255,255,255,.32)';"
    "  bctx.lineWidth=1;"
    "  for(var li=0;li<5;li++){"
    "    var ly=wy+7+li*((h-wy-12)/5);"
    "    var lx=Math.sin(t/1600+li*1.7)*24;"
    "    var llen=w*(.16+((li*37)%23)/60);"
    "    var lxx=((li*163)%Math.max(1,w-llen))+lx;"
    "    bctx.beginPath();"
    "    bctx.moveTo(lxx,ly);"
    "    bctx.quadraticCurveTo(lxx+llen/2,ly-2.5,lxx+llen,ly);"
    "    bctx.stroke();"
    "  }"
    "  for(var pi=0;pi<petals.length;pi++){"
    "    var p=petals[pi];"
    "    p.y+=p.sp; p.rot+=p.rs;"
    "    var px=p.x+Math.sin(t/900+p.ph)*p.sw;"
    "    if(p.y>h+12){ p.y=-12; p.x=Math.random()*w; }"
    "    if(px<-20||px>w+20){ p.x=Math.random()*w; }"
    "    drawPetal(px,p.y,p.s,p.rot);"
    "  }"
    "}"
    "setInterval(drawPoem,50);"
    "</script>"
    "</body>"
    "</html>";
;

static const char *page_piano =
    "<!DOCTYPE html>"
    "<html lang=\"zh-CN\">"
    "<head>"
    "<meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>ePiano · 树莓派嵌入式电子琴</title>"
    "<style>"
    "*{margin:0;padding:0;box-sizing:border-box}"
    "html,body{min-height:100%}"
    ":root{"
    "  --panel:rgba(255,255,255,.70); --line:rgba(35,50,45,.10);"
    "  --txt:#262b31; --sub:#5e6672; --dim:#969ca6;"
    "  --green:#17a05e; --green2:#2bb273; --green-dim:rgba(23,160,94,.12);"
    "  --gold:#d99a2b; --gold2:#e8b45a; --glow:rgba(217,154,43,.35);"
    "  --violet:#7d64d8;"
    "}"
    "body{"
    "  font-family:\"Segoe UI\",system-ui,-apple-system,\"PingFang SC\",\"Microsoft YaHei\",sans-serif;"
    "  color:var(--txt);"
    "  min-height:100vh; display:flex; align-items:center; justify-content:center;"
    "  padding:26px 14px; overflow-x:hidden;"
    "  user-select:none; -webkit-user-select:none;"
    "}"
    "#bg{position:fixed;inset:0;width:100%;height:100%;z-index:0;display:block}"
    ".stage{width:100%;max-width:940px;position:relative;z-index:1}"
    ".card{"
    "  background:rgba(255,255,255,.68);"
    "  border:1px solid rgba(255,255,255,.66); border-radius:26px;"
    "  backdrop-filter:blur(16px) saturate(1.15); -webkit-backdrop-filter:blur(16px) saturate(1.15);"
    "  box-shadow:0 24px 70px rgba(40,70,55,.16), inset 0 1px 0 rgba(255,255,255,.6);"
    "  padding:20px 24px 18px;"
    "}"
    ".hd{display:flex;align-items:center;justify-content:space-between;gap:14px;flex-wrap:wrap;margin-bottom:14px}"
    ".brand{display:flex;align-items:center;gap:12px}"
    ".mark{width:9px;height:40px;border-radius:5px;background:linear-gradient(180deg,var(--green2),var(--green));box-shadow:0 0 14px rgba(23,160,94,.35)}"
    "h1{font-size:23px;letter-spacing:5px;font-weight:700}"
    ".sub{margin-top:3px;font-size:10.5px;color:var(--dim);letter-spacing:2.4px}"
    ".hdR{display:flex;gap:8px;flex-wrap:wrap}"
    ".pill{appearance:none;border:1px solid rgba(255,255,255,.65);background:rgba(255,255,255,.55);"
    "  color:var(--txt);font-size:12.5px;padding:8px 15px;border-radius:18px;cursor:pointer;"
    "  font-family:inherit;letter-spacing:1px;transition:all .22s ease;"
    "  box-shadow:0 2px 8px rgba(60,90,75,.07)}"
    ".pill:hover{border-color:rgba(23,160,94,.45);background:rgba(255,255,255,.8)}"
    ".pill.on{border-color:rgba(23,160,94,.45);background:var(--green-dim);color:var(--green);font-weight:600}"
    ".scoreWrap{position:relative;height:170px;border-radius:16px;overflow:hidden;"
    "  background:linear-gradient(180deg,rgba(24,28,38,.92),rgba(16,20,30,.86));"
    "  border:1px solid rgba(255,255,255,.4); margin-bottom:12px;"
    "  box-shadow:inset 0 0 40px rgba(0,0,0,.30), 0 3px 14px rgba(60,90,75,.10)}"
    "#roll{position:absolute;inset:0;width:100%;height:100%;display:block}"
    ".modeTag{position:absolute;left:10px;top:8px;font:600 9.5px Consolas,monospace;"
    "  color:var(--sub);letter-spacing:2px;background:rgba(0,0,0,.42);"
    "  padding:3px 8px;border-radius:6px;z-index:3}"
    ".readout{position:absolute;right:10px;top:8px;z-index:3;"
    "  font:700 15px Consolas,'Courier New',monospace;color:var(--gold2);"
    "  letter-spacing:1px;background:rgba(0,0,0,.45);border:1px solid var(--glow);"
    "  border-radius:9px;padding:6px 13px;text-shadow:0 0 12px var(--glow);min-width:86px;text-align:center}"
    ".readout.pop{animation:pop .3s ease}"
    "@keyframes pop{0%{transform:scale(1)}35%{transform:scale(1.16)}100%{transform:scale(1)}}"
    ".transport{display:flex;align-items:center;gap:10px;margin:0 0 10px}"
    ".tbtn{appearance:none;border:1px solid rgba(23,160,94,.4);background:var(--green-dim);"
    "  color:var(--green);font-size:11px;padding:6px 12px;border-radius:16px;cursor:pointer;"
    "  font-family:inherit;flex:none;transition:background .22s}"
    ".tbtn:hover{background:rgba(23,160,94,.22)}"
    ".pt{font:600 11px Consolas,monospace;color:var(--sub);min-width:36px;text-align:center}"
    ".transport input[type=range]{flex:1;accent-color:var(--green);cursor:pointer}"
    ".music{display:flex;align-items:center;gap:10px;margin:0 0 12px}"
    ".mbtn{appearance:none;border:1px solid rgba(23,160,94,.42);background:var(--green-dim);"
    "  color:var(--green);font-size:11.5px;padding:6px 14px;border-radius:16px;cursor:pointer;"
    "  font-family:inherit;letter-spacing:1px;transition:background .22s,color .22s}"
    ".mbtn:hover{background:rgba(23,160,94,.24);color:var(--green)}"
    "/* ==================== 钢琴：琴体 + 毛毡 + 键盘（乐器本体保留深色） ==================== */"
    ".piano{"
    "  background:linear-gradient(180deg,#2a2438 0%,#1a1626 40%,#12101c 100%);"
    "  border-radius:18px;padding:12px 14px 16px;"
    "  border:1px solid rgba(255,205,120,.10);"
    "  box-shadow:inset 0 1px 0 rgba(255,255,255,.09), inset 0 -2px 6px rgba(0,0,0,.5),"
    "  0 22px 50px rgba(0,0,0,.45), 0 0 34px rgba(230,192,104,.07)}"
    ".felt{height:6px;border-radius:3px;margin-bottom:5px;"
    "  background:linear-gradient(180deg,#a62637 0%,#7c1626 62%,#5e0f1c 100%);"
    "  box-shadow:0 1px 3px rgba(0,0,0,.6), 0 0 14px rgba(166,38,55,.45);"
    "  position:relative}"
    ".felt::after{content:\"\";position:absolute;left:0;right:0;bottom:-2px;height:2px;"
    "  background:linear-gradient(90deg,transparent,var(--gold),transparent);opacity:.75}"
    ".kbd{padding-right:.8%;touch-action:none}"
    ".keys{position:relative;display:flex;height:clamp(158px,25vw,218px)}"
    ".key{position:relative;cursor:pointer;touch-action:none;-webkit-tap-highlight-color:transparent}"
    "/* 白键：象牙白 + 键肩阴影 + 前立面，按下泛音高色光 */"
    ".key.white{flex:1 1 0;z-index:1;border:1px solid #9d9682;border-top:0;border-radius:0 0 7px 7px;"
    "  background:linear-gradient(180deg,#fffdf6 0%,#f7f3e6 62%,#e2dcc8 92%,#cfc9b2 100%);"
    "  box-shadow:inset 0 4px 5px rgba(120,110,80,.28), inset 0 -9px 0 rgba(158,148,118,.36),"
    "  inset -2px 0 3px rgba(140,130,100,.20), inset 2px 0 3px rgba(255,255,255,.9),"
    "  0 5px 9px rgba(0,0,0,.45);"
    "  display:flex;flex-direction:column;align-items:center;justify-content:flex-end;"
    "  gap:2px;padding-bottom:9px;transition:background .1s,box-shadow .1s,transform .04s}"
    ".key.white.pressed{background:linear-gradient(180deg,#efe9d8 0%,#e2dbc6 70%,#cdc7ad 100%);"
    "  transform:translateY(2px);"
    "  box-shadow:inset 0 2px 4px rgba(120,110,80,.35), inset 0 -4px 0 rgba(158,148,118,.42),"
    "  0 1px 3px rgba(0,0,0,.5), 0 0 24px var(--kg,var(--glow))}"
    "/* 黑键：顶面斜光 + 侧壁，按下同样泛音高色光 */"
    ".key.black{position:absolute;top:0;z-index:2;width:7.4%;height:61%;transform:translateX(-50%);"
    "  border:1px solid #04050a;border-top:0;border-radius:0 0 6px 6px;"
    "  background:linear-gradient(180deg,#4a4d68 0%,#232539 34%,#10121f 78%,#090a12 100%);"
    "  box-shadow:inset 0 2px 2px rgba(255,255,255,.16), inset 0 -9px 0 rgba(255,255,255,.055),"
    "  inset 2px 0 5px rgba(255,255,255,.07), inset -2px 0 5px rgba(0,0,0,.65),"
    "  0 7px 13px rgba(0,0,0,.6);"
    "  display:flex;flex-direction:column;align-items:center;justify-content:flex-end;"
    "  gap:1px;padding-bottom:7px;transition:background .1s,box-shadow .1s,transform .04s}"
    ".key.black.pressed{background:linear-gradient(180deg,#363950 0%,#191b2c 55%,#07080f 100%);"
    "  transform:translateX(-50%) translateY(3px);"
    "  box-shadow:inset 0 -4px 0 rgba(255,255,255,.045), 0 2px 4px rgba(0,0,0,.65),"
    "  0 0 20px var(--kg,var(--glow))}"
    ".kb{font-size:9px;color:#9a9078;border:1px solid rgba(150,140,110,.45);border-radius:4px;"
    "  padding:1px 4px;line-height:1.25;background:rgba(255,255,255,.25)}"
    ".key.black .kb{color:#878da6;border-color:rgba(127,133,152,.35);font-size:8px;background:none}"
    ".nm{font-size:10px;font-weight:600;color:#5c5744;letter-spacing:.5px}"
    ".key.black .nm{color:#b9bdd0;font-size:8.5px}"
    ".ctrl{display:flex;align-items:center;justify-content:space-between;gap:14px;margin-top:14px;flex-wrap:wrap}"
    ".stat{font:600 11px/1.6 Consolas,monospace;color:var(--sub);letter-spacing:.8px;"
    "  background:rgba(255,255,255,.55);border:1px solid rgba(255,255,255,.6);border-radius:10px;padding:7px 13px}"
    ".vol{display:flex;align-items:center;gap:9px}"
    ".vol svg{width:19px;height:19px;fill:var(--sub);flex:none}"
    ".vol input[type=range]{width:150px;accent-color:var(--green);cursor:pointer}"
    ".oct{display:flex;align-items:center;gap:7px}"
    ".octb{appearance:none;border:1px solid rgba(255,255,255,.6);background:rgba(255,255,255,.5);"
    "  color:var(--sub);font-size:11px;padding:6px 10px;border-radius:9px;cursor:pointer;"
    "  font-family:inherit;transition:all .2s}"
    ".octb:hover{color:var(--txt);border-color:rgba(23,160,94,.45)}"
    ".octb:disabled{opacity:.35;cursor:default}"
    ".octL{font:600 11px Consolas,monospace;color:var(--txt);min-width:52px;text-align:center}"
    ".hint{margin-top:12px;font-size:11px;color:var(--sub);letter-spacing:.4px;line-height:1.75;text-align:center}"
    ".hint b{color:var(--green);font-weight:600}"
    ".pl-wrap{position:relative}"
    ".playlist{position:absolute;top:calc(100% + 10px);right:0;min-width:240px;z-index:60;"
    "  background:rgba(255,255,255,.94);border:1px solid rgba(255,255,255,.7);border-radius:16px;"
    "  padding:8px;display:none;box-shadow:0 26px 64px rgba(40,70,55,.25);"
    "  backdrop-filter:blur(12px);-webkit-backdrop-filter:blur(12px)}"
    ".playlist.open{display:block}"
    ".pl-cap{font-size:10px;letter-spacing:2px;color:var(--dim);padding:6px 12px 8px}"
    ".pl-item{display:flex;align-items:center;justify-content:space-between;gap:14px;"
    "  padding:10px 12px;border-radius:10px;cursor:pointer;color:var(--sub);font-size:13px;"
    "  transition:background .2s,color .2s}"
    ".pl-item:hover{background:rgba(23,160,94,.10);color:var(--txt)}"
    ".pl-item.active{color:#ffffff;background:linear-gradient(135deg,var(--green2),var(--green));font-weight:700}"
    ".pl-item .ico{font-size:11px}"
    "@media(max-width:640px){"
    "  .card{padding:16px 12px 14px}"
    "  .hd{justify-content:center}"
    "  .kb{display:none}"
    "}"
    OUT_CSS
    "</style>"
    "</head>"
    "<body>"
    "<canvas id=\"bg\"></canvas>"
    "<div class=\"stage\">"
    "<div class=\"card\">"
    ""
    "<header class=\"hd\">"
    "  <div class=\"brand\">"
    "    <span class=\"mark\"></span>"
    "    <div><h1>ePiano</h1>"
    "    <div class=\"sub\">RASPBERRY PI · EMBEDDED LINUX · ADDITIVE SYNTH</div></div>"
    "  </div>"
    "  <div class=\"hdR\">"
    "    <button class=\"out-btn\" id=\"btnOut\" title=\"声音输出\"><span class=\"out-txt\">音箱</span></button>"
    "    <div class=\"pl-wrap\">"
    "      <button class=\"pill\" id=\"plBtn\">♪ 示范曲歌单</button>"
    "      <div class=\"playlist\" id=\"playlist\"></div>"
    "    </div>"
    "    <button class=\"pill\" id=\"waveBtn\">音色 · Piano</button>"
    "    <button class=\"pill\" id=\"skyBtn\">◐ 背景 · 晴</button>"
    "  </div>"
    "</header>"
    ""
    "<div class=\"scoreWrap\">"
    "  <canvas id=\"roll\"></canvas>"
    "  <div class=\"modeTag\" id=\"modeTag\">STANDBY</div>"
    "  <div class=\"readout\" id=\"readout\">READY</div>"
    "</div>"
    ""
    "<div class=\"transport\">"
    "  <button class=\"tbtn\" id=\"pauseBtn\">❚❚</button>"
    "  <span class=\"pt\" id=\"tCur\">0:00</span>"
    "  <input type=\"range\" id=\"prog\" min=\"0\" max=\"1000\" value=\"0\">"
    "  <span class=\"pt\" id=\"tDur\">0:00</span>"
    "</div>"
    ""
    "<div class=\"music\">"
    "  <button class=\"mbtn\" id=\"mBtn\">▶ 播放音乐 · 雨爱</button>"
    "  <button class=\"mbtn\" id=\"mStop\">■ 停止</button>"
    "  <span class=\"pt\" id=\"mCur\">0:00</span>"
    "  <input type=\"range\" id=\"mProg\" min=\"0\" max=\"1000\" value=\"0\">"
    "  <span class=\"pt\" id=\"mDur\">0:00</span>"
    "</div>"
    ""
    "<section class=\"piano\"><div class=\"felt\"></div><div class=\"kbd\">"
    "<div class=\"keys\" id=\"keys\"></div></div></section>"
    ""
    "<footer class=\"ctrl\">"
    "  <div class=\"stat\" id=\"stat\">CONNECTING...</div>"
    "  <div class=\"oct\">"
    "    <button class=\"octb\" id=\"octDown\">▼ 低八度</button>"
    "    <span class=\"octL\" id=\"octLabel\">C4–C6</span>"
    "    <button class=\"octb\" id=\"octUp\">▲ 高八度</button>"
    "  </div>"
    "  <div class=\"vol\">"
    "    <svg viewBox=\"0 0 24 24\"><path d=\"M3 9v6h4l5 5V4L7 9H3zm13.5 3a4.5 4.5 0 0 0-2.5-4.03v8.05A4.5 4.5 0 0 0 16.5 12zM14 3.23v2.06c2.89.86 5 3.54 5 6.71s-2.11 5.85-5 6.71v2.06c4.01-.91 7-4.49 7-8.77s-2.99-7.86-7-8.77z\"/></svg>"
    "    <input type=\"range\" id=\"vol\" min=\"0\" max=\"200\" value=\"100\">"
    "  </div>"
    "</footer>"
    ""
    "<p class=\"hint\">键盘两个八度：<b>Z S X D C V G B H N J M</b> = C4~B4 ·"
    "<b>Q 2 W 3 E R 5 T 6 Y 7 U</b> = C5~B5 · <b>I</b> = C6 ·"
    "<b>▼▲</b> 切换音域（配色区分档位） · 歌单选曲后可拖动进度条跳播、暂停 ·"
    "乐谱按音高着色：<b style=\"color:#7fa0ff\">低音偏蓝</b> → <b style=\"color:#ffd27f\">高音偏暖</b> ·"
    "<b>◐</b> 可开关背景动画</p>"
    ""
    "</div>"
    "</div>"
    ""
    OUT_HTML
    "<script>"
    "'use strict';"
    OUT_JS
    "/* ==================== 工具 ==================== */"
    "function $(id){return document.getElementById(id);}"
    "function fmtT(s){s=Math.max(0,Math.floor(s));"
    "  return Math.floor(s/60)+':'+('0'+(s%60)).slice(-2);}"
    "/* 音高→色相：低音蓝紫(225°)连续过渡到高音品红(-30°=330°)，彩虹瀑布 */"
    "function hueOf(n,lo,hi){"
    "  var t=(n-lo)/Math.max(1,hi-lo);"
    "  return 225-255*Math.min(1,Math.max(0,t));"
    "}"
    "var KEYLO=36,KEYHI=96; /* 琴键全域色标（C2~C7） */"
    "/* ==================== 琴键 ==================== */"
    "var KEYSTRUCT=[[0,'Z',0],[1,'S',1],[2,'X',0],[3,'D',1],[4,'C',0],[5,'V',0],[6,'G',1],[7,'B',0],[8,'H',1],[9,'N',0],[10,'J',1],[11,'M',0],[12,'Q',0],[13,'2',1],[14,'W',0],[15,'3',1],[16,'E',0],[17,'R',0],[18,'5',1],[19,'T',0],[20,'6',1],[21,'Y',0],[22,'7',1],[23,'U',0],[24,'I',0]];"
    "var BLACKPOS={1:6.67,3:13.33,6:26.67,8:33.33,10:40,13:53.33,15:60,18:73.33,20:80,22:86.67};"
    "var NNAMES=['C','C#','D','D#','E','F','F#','G','G#','A','A#','B'];"
    "function midiName(m){return NNAMES[m%12]+(Math.floor(m/12)-1);}"
    "var CODE={KeyZ:0,KeyS:1,KeyX:2,KeyD:3,KeyC:4,KeyV:5,KeyG:6,KeyB:7,KeyH:8,KeyN:9,KeyJ:10,KeyM:11,KeyQ:12,Digit2:13,KeyW:14,Digit3:15,KeyE:16,KeyR:17,Digit5:18,KeyT:19,Digit6:20,KeyY:21,Digit7:22,KeyU:23,KeyI:24};"
    "var keysEl=$('keys'),els={},octShiftVal=0;"
    "function buildKeys(){"
    "  keysEl.innerHTML='';els={};"
    "  var base=60+octShiftVal;"
    "  for(var i=0;i<KEYSTRUCT.length;i++){"
    "    var st=KEYSTRUCT[i],m=base+st[0];"
    "    var d=document.createElement('div');"
    "    d.className=st[2]?'key black':'key white';d.dataset.m=m;"
    "    d.style.setProperty('--kg','hsl('+hueOf(m,KEYLO,KEYHI)+',85%,62%)');"
    "    d.innerHTML='<span class=\"kb\">'+st[1]+'</span><span class=\"nm\">'+midiName(m)+'</span>';"
    "    if(st[2])d.style.left=BLACKPOS[st[0]]+'%';"
    "    keysEl.appendChild(d);els[m]=d;"
    "  }"
    "  $('octLabel').textContent=midiName(base)+'–'+midiName(base+24);"
    "  $('octDown').disabled=(octShiftVal<=-24);"
    "  $('octUp').disabled=(octShiftVal>=24);"
    "}"
    "function octShift(dir){var nv=octShiftVal+dir*12;"
    "  if(nv<-24||nv>24)return;releaseAllUI();octShiftVal=nv;buildKeys();}"
    "$('octDown').addEventListener('click',function(){octShift(-1);});"
    "$('octUp').addEventListener('click',function(){octShift(1);});"
    "buildKeys();"
    "/* ==================== 弹奏（鼠标/键盘，按下发声松开止） ==================== */"
    "var readout=$('readout');"
    "function showNote(m){readout.textContent=midiName(m);"
    "  readout.style.color='hsl('+hueOf(m,KEYLO,KEYHI)+',90%,72%)';"
    "  readout.classList.remove('pop');void readout.offsetWidth;readout.classList.add('pop');}"
    "var held={},srcNote={};"
    "function press(m,src){var prev=srcNote[src];if(prev===m)return;"
    "  if(prev!==undefined)release(src);srcNote[src]=m;"
    "  var s=held[m]||(held[m]=new Set());s.add(src);"
    "  els[m].classList.add('pressed');"
    "  if(s.size===1){fetch('/api/note?n='+m+'&on=1',{cache:'no-store'});showNote(m);}}"
    "function release(src){var m=srcNote[src];if(m===undefined)return;delete srcNote[src];"
    "  var s=held[m];if(!s)return;s.delete(src);"
    "  if(s.size===0){delete held[m];els[m].classList.remove('pressed');"
    "  fetch('/api/note?n='+m+'&on=0',{cache:'no-store'});}}"
    "function releaseAllUI(){var ks=[];for(var k in srcNote)ks.push(k);"
    "  for(var i=0;i<ks.length;i++)release(ks[i]);}"
    "keysEl.addEventListener('pointerdown',function(e){"
    "  var k=e.target.closest('.key');if(!k)return;e.preventDefault();press(+k.dataset.m,'p'+e.pointerId);});"
    "keysEl.addEventListener('pointermove',function(e){var src='p'+e.pointerId;"
    "  if(!(src in srcNote))return;"
    "  var h=document.elementFromPoint(e.clientX,e.clientY);"
    "  var k=h&&h.closest('.key');if(k)press(+k.dataset.m,src);});"
    "window.addEventListener('pointerup',function(e){release('p'+e.pointerId);});"
    "window.addEventListener('pointercancel',function(e){release('p'+e.pointerId);});"
    "keysEl.addEventListener('contextmenu',function(e){e.preventDefault();});"
    "window.addEventListener('keydown',function(e){"
    "  if(e.repeat||e.ctrlKey||e.metaKey||e.altKey)return;"
    "  var r=CODE[e.code];if(r===undefined)return;e.preventDefault();press(60+octShiftVal+r,'k'+e.code);});"
    "window.addEventListener('keyup',function(e){var r=CODE[e.code];"
    "  if(r!==undefined)release('k'+e.code);});"
    "window.addEventListener('blur',releaseAllUI);"
    "document.addEventListener('visibilitychange',function(){if(document.hidden)releaseAllUI();});"
    "/* ==================== 音色 / 音乐播放器 / 歌单 ==================== */"
    "var waveBtn=$('waveBtn'),songBtn=$('plBtn'),mBtn=$('mBtn');"
    "waveBtn.addEventListener('click',function(){fetch('/api/wave',{method:'POST',cache:'no-store'});});"
    "var skyBtn=$('skyBtn'),SKY_LB=['◐ 背景 · 晴','◐ 背景 · 关'];"
    "skyBtn.addEventListener('click',function(){"
    "  skyMode=(skyMode+1)%2;bgOn=(skyMode===0);skyBtn.textContent=SKY_LB[skyMode];});"
    "$('mStop').addEventListener('click',function(){"
    "  fetch('/api/music?act=stop',{method:'POST',cache:'no-store'});});"
    "function plToggle(){var pl=$('playlist');loadSongs();pl.classList.toggle('open');}"
    "songBtn.addEventListener('click',plToggle);"
    "document.addEventListener('click',function(e){"
    "  if(!e.target.closest('.pl-wrap'))$('playlist').classList.remove('open');});"
    "var plLoaded=false,plRows=[];"
    "function loadSongs(){if(plLoaded)return;plLoaded=true;"
    "  fetch('/api/songs',{cache:'no-store'}).then(function(r){return r.json();}).then(function(d){"
    "    var pl=$('playlist'),h='<div class=\"pl-cap\">示范曲 · 歌单</div>';"
    "    for(var k=0;k<d.songs.length;k++){"
    "      h+='<div class=\"pl-item\" data-i='+d.songs[k].i+'>'"
    "        +'<span>'+d.songs[k].name+'</span><span class=\"ico\">▶</span></div>';}"
    "    pl.innerHTML=h;plRows=pl.querySelectorAll('.pl-item');"
    "    pl.addEventListener('click',function(e){var row=e.target.closest('.pl-item');"
    "      if(!row)return;"
    "      var act=row.classList.contains('active')?'stop':'play';"
    "      fetch('/api/song?on='+(act==='play'?1:0)+'&i='+row.dataset.i,{method:'POST',cache:'no-store'});"
    "      e.stopPropagation();});"
    "  }).catch(function(){});}"
    "/* ==================== 走带（示范曲） ==================== */"
    "var pauseBtn=$('pauseBtn'),progEl=$('prog'),tCur=$('tCur'),tDur=$('tDur'),"
    "dragging=false,lastDur=0,lastPlaying=false,lastPollPlayingAt=0;"
    "function togglePause(){fetch('/api/song?on=2',{method:'POST',cache:'no-store'});}"
    "pauseBtn.addEventListener('click',togglePause);"
    "progEl.addEventListener('pointerdown',function(){dragging=true;});"
    "progEl.addEventListener('input',function(){tCur.textContent=fmtT(progEl.value/1000*lastDur);});"
    "progEl.addEventListener('change',function(){dragging=false;"
    "  var t=progEl.value/1000*lastDur;"
    "  if(!lastPlaying){fetch('/api/song?on=1',{method:'POST',cache:'no-store'});}"
    "  fetch('/api/song/seek?t='+t.toFixed(2),{method:'POST',cache:'no-store'});});"
    "/* ==================== 音乐文件播放器（雨爱） ==================== */"
    "var mCur=$('mCur'),mDur=$('mDur'),mProg=$('mProg'),mDrag=false,mDurV=0;"
    "$('mBtn').addEventListener('click',function(){"
    "  fetch('/api/music?act=toggle',{method:'POST',cache:'no-store'});});"
    "mProg.addEventListener('pointerdown',function(){mDrag=true;});"
    "mProg.addEventListener('input',function(){mCur.textContent=fmtT(mProg.value/1000*mDurV);});"
    "mProg.addEventListener('change',function(){mDrag=false;"
    "  fetch('/api/music/seek?t='+(mProg.value/1000*mDurV).toFixed(2),{method:'POST',cache:'no-store'});});"
    "/* ==================== 音量 ==================== */"
    "var volEl=$('vol'),volTouched=false;"
    "volEl.addEventListener('pointerdown',function(){volTouched=true;});"
    "volEl.addEventListener('input',function(){volTouched=true;"
    "  fetch('/api/volume?v='+volEl.value,{cache:'no-store'});});"
    "/* ==================== 状态轮询（驱动全部显示与乐谱装载） ==================== */"
    "var statEl=$('stat'),beVoices=0,songCurForUI=-2;"
    "function poll(){fetch('/api/status',{cache:'no-store'}).then(function(r){return r.json();}).then(function(s){"
    "  beVoices=s.voices;waveBtn.textContent='音色 · '+s.wave;"
    "  outSync(s);"
    "  var playing=(s.song|0)-1;"
    "  for(var k=0;k<plRows.length;k++){var act=(k===playing);"
    "    plRows[k].classList.toggle('active',act);"
    "    plRows[k].querySelector('.ico').textContent=act?'❚❚':'▶';}"
    "  songBtn.textContent=playing>=0?('♪ 播放中 · '+s.song_name):'♪ 示范曲歌单';"
    "  songBtn.classList.toggle('on',playing>=0);"
    "  lastPlaying=(playing>=0&&!s.paused);"
    "  if(lastPlaying)lastPollPlayingAt=Date.now();"
    "  var dur=(s.duration_ms||0)/1000,cur=(s.progress_ms||0)/1000;"
    "  if(dur>0)lastDur=dur;"
    "  tDur.textContent=fmtT(dur);"
    "  if(!dragging){tCur.textContent=fmtT(cur);"
    "    progEl.value=(lastDur>0&&s.song)?cur/lastDur*1000:0;}"
    "  pauseBtn.textContent=s.paused?'▶':'❚❚';"
    "  var mm=(s.music|0);"
    "  var mdp=(s.music_dur||0),mpp=(s.music_pos||0);"
    "  if(mdp>0)mDurV=mdp;"
    "  mDur.textContent=fmtT(mdp);"
    "  if(!mDrag){mCur.textContent=fmtT(mpp);"
    "    mProg.value=(mdp>0&&mm>0)?mpp/mdp*1000:(mm===0?0:mProg.value);}"
    "  mBtn.textContent=mm===1?'■ 停止音乐 · 雨爱':(mm===2?'▶ 继续音乐 · 雨爱':'▶ 播放音乐 · 雨爱');"
    "  statEl.textContent='POLY '+s.voices+' · CPU '+s.cpu_percent+'% · LAT '+s.latency_ms+'ms · XRUN '+s.xruns;"
    "  if(!volTouched)volEl.value=s.volume;"
    "  /* 乐谱装载：播放曲目变化时拉取对应乐谱 */"
    "  var sc=playing;"
    "  if(sc>=0&&sc!==songCurForUI){songCurForUI=sc;loadScore(sc);}"
    "  if(playing<0)songCurForUI=-2;"
    "}).catch(function(){});}"
    "setInterval(poll,500);poll();loadSongs();"
    "/* ==================== 画布：乐谱(piano roll) / 频谱 双模式 ==================== */"
    "var cv=$('roll'),cx=cv.getContext('2d'),modeTag=$('modeTag'),"
    "rollW=0,rollH=0,"
    "noteMin=48,noteMax=84,scoreNotes=null,scoreName='',scoreI=-2,"
    "progBaseMs=0,progBaseT=0,progFrozenMs=0;"
    "function resizeRoll(){var d=window.devicePixelRatio||1;"
    "  rollW=cv.clientWidth;rollH=cv.clientHeight;"
    "  cv.width=Math.round(rollW*d);cv.height=Math.round(rollH*d);"
    "  cx.setTransform(d,0,0,d,0,0);}"
    "window.addEventListener('resize',resizeRoll);"
    "function curProgressMs(){"
    "  if(lastPlaying)return progBaseMs+(performance.now()-progBaseT);"
    "  return progFrozenMs;}"
    "/* 空闲模式：频谱律动（复音数驱动动效） */"
    "function drawSpectrum(nowMs){"
    "  var w=rollW,h=rollH;"
    "  cx.clearRect(0,0,w,h);"
    "  var BARS=64,gap=3,bw=(w-gap*(BARS+1))/BARS;"
    "  var g=cx.createLinearGradient(0,h,0,0);"
    "  g.addColorStop(0,'rgba(230,192,104,.9)');g.addColorStop(1,'rgba(230,192,104,.12)');"
    "  cx.fillStyle=g;"
    "  for(var i=0;i<BARS;i++){"
    "    var idle=0.06+0.05*Math.sin(nowMs/620+i*0.52);"
    "    var v=idle;"
    "    if(beVoices>0)v=Math.min(1,idle+0.85*(0.3+0.7*Math.abs(Math.sin(nowMs/180+i*1.3)))*beVoices/8);"
    "    var bh=Math.max(3,v*(h-8));"
    "    var x=gap+i*(bw+gap),y=h-4-bh;"
    "    cx.beginPath();"
    "    if(cx.roundRect)cx.roundRect(x,y,bw,bh,bw/2);else cx.rect(x,y,bw,bh);"
    "    cx.fill();"
    "  }"
    "}"
    "/* 乐谱模式：piano roll（音符块按音高着色+播放线+当前音白亮） */"
    "function loadScore(i){"
    "  if(scoreI===i&&scoreNotes)return;"
    "  scoreI=i;scoreNotes=null;"
    "  fetch('/api/score?i='+i,{cache:'no-store'}).then(function(r){return r.json();}).then(function(sc){"
    "    scoreNotes=sc.notes;scoreName=sc.name||('曲目 '+i);"
    "    noteMin=127;noteMax=0;"
    "    for(var k=0;k<scoreNotes.length;k++){"
    "      if(scoreNotes[k].n<noteMin)noteMin=scoreNotes[k].n;"
    "      if(scoreNotes[k].n>noteMax)noteMax=scoreNotes[k].n;}"
    "    noteMin=Math.max(0,noteMin-2);noteMax=Math.min(127,noteMax+2);"
    "    if(noteMax<=noteMin)noteMax=noteMin+1;"
    "  }).catch(function(){});}"
    "function drawRoll(nowMs){"
    "  var w=rollW,h=rollH;"
    "  cx.clearRect(0,0,w,h);"
    "  if(!scoreNotes||!scoreNotes.length)return;"
    "  var progNow=curProgressMs();"
    "  var span=12000;"
    "  var left=Math.max(0,progNow-span*0.25);"
    "  var right=left+span;"
    "  function X(tms){return (tms-left)/span*w;}"
    "  /* C 参考线 + 音名标注 */"
    "  cx.strokeStyle='rgba(255,255,255,.06)';cx.lineWidth=1;"
    "  cx.font='600 9px Consolas,monospace';cx.textAlign='right';"
    "  var lo=Math.floor(noteMin/12)*12,hi=noteMax;"
    "  for(var m=lo;m<=hi;m++){"
    "    if(m%12!==0)continue;"
    "    var gy=h-(m-noteMin)/(noteMax-noteMin)*(h-10)-5;"
    "    cx.beginPath();cx.moveTo(0,gy);cx.lineTo(w,gy);cx.stroke();"
    "    cx.fillStyle='rgba(255,255,255,.30)';"
    "    cx.fillText(NNAMES[m%12]+(Math.floor(m/12)-1),w-6,gy-4);"
    "  }"
    "  /* 音符块：按音高彩虹着色 */"
    "  var nh=(h-10)/(noteMax-noteMin);"
    "  for(var i=0;i<scoreNotes.length;i++){"
    "    var n=scoreNotes[i];"
    "    var a=n.t/10,b=(n.t+n.d)/10;"
    "    if(b<left||a>right)continue;"
    "    var y=h-(n.n-noteMin)/(noteMax-noteMin)*(h-10)-5;"
    "    var xa=X(a),xb=X(b);"
    "    var active=(a<=progNow&&progNow<b);"
    "    var hue=hueOf(n.n,noteMin,noteMax);"
    "    if(active){cx.fillStyle='#ffffff';"
    "      cx.shadowColor='rgba(255,255,255,.75)';cx.shadowBlur=8;}"
    "    else{cx.fillStyle='hsla('+hue+',85%,60%,.74)';"
    "      cx.shadowColor='hsla('+hue+',85%,60%,.5)';cx.shadowBlur=4;}"
    "    cx.beginPath();"
    "    if(cx.roundRect)cx.roundRect(xa,y-1,Math.max(2,xb-xa),nh+2,3);"
    "    else cx.rect(xa,y-1,Math.max(2,xb-xa),nh+2);"
    "    cx.fill();cx.shadowBlur=0;"
    "  }"
    "  var px=X(progNow/10);"
    "  if(px>=-2&&px<=w+2){"
    "    cx.strokeStyle='rgba(255,255,255,.9)';cx.lineWidth=1.6;"
    "    cx.shadowColor='rgba(255,255,255,.6)';cx.shadowBlur=6;"
    "    cx.beginPath();cx.moveTo(px,0);cx.lineTo(px,h);cx.stroke();"
    "    cx.shadowBlur=0;"
    "  }"
    "  modeTag.textContent='SCORE · '+scoreName+' · '+fmtT(progNow/1000);"
    "}"
    "/* ==================== 春山晨韵背景（丰富线条版，drawBG 由主循环驱动） ===================="
    " * 晨曦天空与光环 · 五重脊线远山（极缓视差+描边） · 山间雾带"
    " * 湖面波纹与涟漪 · 风线 · 柔云 · 芦苇 · 花瓣 · 飞鸟 · skyBtn 开关 */"
    "var skyMode=0,bgOn=true;"
    "var bg=$('bg'),bx=bg.getContext('2d'),BW=0,BH=0;"
    "function resizeBG(){"
    "  var d=Math.min(2,window.devicePixelRatio||1);"
    "  BW=window.innerWidth; BH=window.innerHeight;"
    "  bg.width=BW*d; bg.height=BH*d;"
    "  bx.setTransform(d,0,0,d,0,0);"
    "}"
    "window.addEventListener('resize',resizeBG); resizeBG();"
    ""
    "var petals=[];"
    "for(var pi=0;pi<18;pi++){"
    "  petals.push({x:Math.random()*BW, y:Math.random()*BH,"
    "    s:3.2+Math.random()*3.6, sp:.22+Math.random()*.4,"
    "    sw:18+Math.random()*30, ph:Math.random()*6.28,"
    "    rot:Math.random()*6.28, rs:(Math.random()-.5)*.018});"
    "}"
    "var bgClouds=[];"
    "for(var ci=0;ci<4;ci++){"
    "  bgClouds.push({x:Math.random()*BW, y:36+Math.random()*110,"
    "    s:.6+Math.random()*.9, sp:.04+Math.random()*.06});"
    "}"
    "var winds=[];"
    "for(var wi=0;wi<3;wi++){"
    "  winds.push({x:Math.random()*BW, y:90+Math.random()*140,"
    "    len:120+Math.random()*180, sp:.12+Math.random()*.1, amp:6+Math.random()*8});"
    "}"
    "var bgBirds=[]; var birdTimer=5000;"
    "function spawnBirds(){"
    "  var y=60+Math.random()*90, sp=.4+Math.random()*.3;"
    "  for(var k=0;k<3;k++) bgBirds.push({x:BW+40+k*26, y:y+(k%2)*10-5, sp:sp, k:k});"
    "}"
    "var MTS=["
    "  {b:.50, a:.055, k:.0046, sp:.0014, fill:'rgba(142,180,160,.40)', line:'rgba(206,226,212,.5)'},"
    "  {b:.58, a:.075, k:.0060, sp:.0025, fill:'rgba(116,156,134,.48)', line:'rgba(196,220,200,.45)'},"
    "  {b:.66, a:.095, k:.0076, sp:.0039, fill:'rgba(92,142,116,.56)', line:'rgba(180,212,190,.42)'},"
    "  {b:.75, a:.115, k:.0094, sp:.0055, fill:'rgba(66,120,94,.64)', line:'rgba(166,202,176,.40)'},"
    "  {b:.84, a:.125, k:.0112, sp:.0074, fill:'rgba(44,100,76,.72)',  line:'rgba(150,192,166,.38)'}"
    "];"
    "var bgReeds=[];"
    "for(var ri=0;ri<7;ri++){"
    "  bgReeds.push({x:BW*0.90+Math.random()*BW*0.09,"
    "    h:70+Math.random()*70, ph:Math.random()*6.28, w:1.6+Math.random()*1.2});"
    "}"
    "var bgRipples=[]; var rippleTimer=2000;"
    ""
    "function bgRidgeY(x, m, ph){"
    "  var base = Math.sin(x*m.k+ph)*.42"
    "           + Math.sin(x*m.k*2.3+ph*1.3)*.22"
    "           + Math.sin(x*m.k*4.1+ph*2.1)*.12"
    "           + Math.sin(x*m.k*.47+ph*.5)*.55;"
    "  var ridg = 1-Math.abs(Math.sin(x*m.k*1.35+ph*.8));"
    "  return m.b*BH - (base*.62 + ridg*.42) * m.a*BH;"
    "}"
    "function bgMountain(m, ph){"
    "  var pts=[];"
    "  for(var x=0;x<=BW+8;x+=6) pts.push([x, bgRidgeY(x,m,ph)]);"
    "  bx.fillStyle=m.fill;"
    "  bx.beginPath();"
    "  bx.moveTo(pts[0][0],pts[0][1]);"
    "  for(var i=1;i<pts.length;i++) bx.lineTo(pts[i][0],pts[i][1]);"
    "  bx.lineTo(BW+8,BH); bx.lineTo(-8,BH); bx.closePath();"
    "  bx.fill();"
    "  bx.strokeStyle=m.line;"
    "  bx.lineWidth=1;"
    "  bx.beginPath();"
    "  bx.moveTo(pts[0][0],pts[0][1]);"
    "  for(var j=1;j<pts.length;j++) bx.lineTo(pts[j][0],pts[j][1]);"
    "  bx.stroke();"
    "}"
    "function bgCloud(x,y,s){"
    "  bx.fillStyle='rgba(255,255,255,.6)';"
    "  bx.beginPath();"
    "  bx.ellipse(x,y,46*s,15*s,0,0,6.29);"
    "  bx.ellipse(x-26*s,y+5*s,30*s,11*s,0,0,6.29);"
    "  bx.ellipse(x+30*s,y+4*s,32*s,12*s,0,0,6.29);"
    "  bx.ellipse(x+4*s,y-9*s,26*s,13*s,0,0,6.29);"
    "  bx.fill();"
    "}"
    "function bgWindLine(wd){"
    "  bx.strokeStyle='rgba(255,255,255,.34)';"
    "  bx.lineWidth=1.4;"
    "  bx.beginPath();"
    "  bx.moveTo(wd.x, wd.y);"
    "  bx.bezierCurveTo(wd.x+wd.len*.35, wd.y-wd.amp,"
    "                   wd.x+wd.len*.65, wd.y+wd.amp,"
    "                   wd.x+wd.len, wd.y-wd.amp*.4);"
    "  bx.stroke();"
    "}"
    "function bgReed(r){"
    "  var sway=Math.sin(Date.now()/900+r.ph);"
    "  var tipx=r.x+sway*10, tipy=BH-r.h;"
    "  bx.strokeStyle='rgba(74,104,84,.65)';"
    "  bx.lineWidth=r.w;"
    "  bx.beginPath();"
    "  bx.moveTo(r.x,BH);"
    "  bx.quadraticCurveTo(r.x+sway*5, BH-r.h*.6, tipx, tipy);"
    "  bx.stroke();"
    "  bx.fillStyle='rgba(96,128,100,.75)';"
    "  bx.beginPath();"
    "  bx.ellipse(tipx, tipy-7, 2.6, 9, sway*.25, 0, 6.29);"
    "  bx.fill();"
    "}"
    "function bgPetal(x,y,s,rot){"
    "  bx.save();"
    "  bx.translate(x,y); bx.rotate(rot);"
    "  bx.fillStyle='rgba(255,162,188,.80)';"
    "  bx.beginPath();"
    "  bx.ellipse(0,0,s*1.5,s*.85,0,0,6.29);"
    "  bx.fill();"
    "  bx.fillStyle='rgba(255,212,222,.68)';"
    "  bx.beginPath();"
    "  bx.ellipse(s*.6,s*.4,s*.9,s*.5,0,0,6.29);"
    "  bx.fill();"
    "  bx.restore();"
    "}"
    "function bgBird(x,y,flap){"
    "  bx.strokeStyle='rgba(60,90,75,.6)';"
    "  bx.lineWidth=1.6;"
    "  var w2=6, f=flap*2.4;"
    "  bx.beginPath();"
    "  bx.moveTo(x-w2,y);"
    "  bx.quadraticCurveTo(x-w2*.5,y-f,x,y);"
    "  bx.quadraticCurveTo(x+w2*.5,y-f,x+w2,y);"
    "  bx.stroke();"
    "}"
    "function drawBG(nowMs,dt){"
    "  if(!bgOn)return;                       /* skyBtn 可关闭背景动画 */"
    "  var k=(dt||16)/16;                     /* 帧率无关的运动缩放 */"
    "  var w=BW,h=BH,t=nowMs;"
    "  var sky=bx.createLinearGradient(0,0,0,h);"
    "  sky.addColorStop(0,'#bed5e6'); sky.addColorStop(.5,'#e9dfc6'); sky.addColorStop(1,'#efd7bd');"
    "  bx.fillStyle=sky; bx.fillRect(0,0,w,h);"
    "  var sx=w*.78, sy=h*.13, sr=Math.min(w,h)*.36;"
    "  var sun=bx.createRadialGradient(sx,sy,0,sx,sy,sr);"
    "  sun.addColorStop(0,'rgba(255,208,140,.6)'); sun.addColorStop(1,'rgba(255,208,140,0)');"
    "  bx.fillStyle=sun; bx.fillRect(0,0,w,h);"
    "  bx.strokeStyle='rgba(255,210,150,.28)';"
    "  bx.lineWidth=1;"
    "  bx.beginPath(); bx.ellipse(sx,sy,sr*.42,sr*.42,0,0,6.29); bx.stroke();"
    "  bx.strokeStyle='rgba(255,210,150,.18)';"
    "  bx.beginPath(); bx.ellipse(sx,sy,sr*.62,sr*.62,0,0,6.29); bx.stroke();"
    "  for(var wi=0;wi<winds.length;wi++){"
    "    var wd=winds[wi];"
    "    wd.x-=wd.sp*k;"
    "    if(wd.x+wd.len<-20){ wd.x=w+40; wd.y=90+Math.random()*140; }"
    "    bgWindLine(wd);"
    "  }"
    "  for(var ci=0;ci<bgClouds.length;ci++){"
    "    var c=bgClouds[ci];"
    "    c.x+=c.sp*.5*k; if(c.x>w+140) c.x=-140;"
    "    bgCloud(c.x,c.y,c.s);"
    "  }"
    "  bgMountain(MTS[0], t*MTS[0].sp);"
    "  bgMountain(MTS[1], t*MTS[1].sp);"
    "  var fogx=Math.sin(t/5000)*30;"
    "  var fog=bx.createLinearGradient(0,h*.665,0,h*.665+46);"
    "  fog.addColorStop(0,'rgba(255,255,255,0)');"
    "  fog.addColorStop(.5,'rgba(255,255,255,.30)');"
    "  fog.addColorStop(1,'rgba(255,255,255,0)');"
    "  bx.fillStyle=fog;"
    "  bx.fillRect(-60+fogx,h*.665,w+120,46);"
    "  bgMountain(MTS[2], t*MTS[2].sp);"
    "  bx.fillStyle=fog;"
    "  bx.fillRect(-60-fogx,h*.75,w+120,42);"
    "  bgMountain(MTS[3], t*MTS[3].sp);"
    "  bgMountain(MTS[4], t*MTS[4].sp);"
    "  var wy=h*.90;"
    "  var water=bx.createLinearGradient(0,wy,0,h);"
    "  water.addColorStop(0,'rgba(132,172,156,.62)');"
    "  water.addColorStop(1,'rgba(84,130,110,.70)');"
    "  bx.fillStyle=water;"
    "  bx.fillRect(0,wy,w,h-wy);"
    "  bx.fillStyle='rgba(70,120,96,.35)';"
    "  bx.fillRect(0,wy+3,w,5);"
    "  bx.fillStyle='rgba(90,140,116,.28)';"
    "  bx.fillRect(0,wy+16,w,4);"
    "  bx.fillStyle='rgba(110,155,132,.22)';"
    "  bx.fillRect(0,wy+30,w,3);"
    "  bx.strokeStyle='rgba(255,255,255,.34)';"
    "  bx.lineWidth=1;"
    "  for(var li=0;li<7;li++){"
    "    var ly=wy+8+li*((h-wy-14)/7);"
    "    var lx=Math.sin(t/1600+li*1.7)*26;"
    "    var llen=w*(.16+((li*37)%23)/60);"
    "    var lxx=((li*163)%Math.max(1,w-llen))+lx;"
    "    bx.beginPath();"
    "    bx.moveTo(lxx,ly);"
    "    bx.quadraticCurveTo(lxx+llen/2,ly-2.5,lxx+llen,ly);"
    "    bx.stroke();"
    "  }"
    "  rippleTimer-=dt;"
    "  if(rippleTimer<=0){"
    "    bgRipples.push({x:Math.random()*w, y:wy+10+Math.random()*(h-wy-24), r:2, a:.5});"
    "    rippleTimer=1400+Math.random()*1600;"
    "  }"
    "  for(var ri2=bgRipples.length-1;ri2>=0;ri2--){"
    "    var rp=bgRipples[ri2];"
    "    rp.r+=.5*k; rp.a-=.008*k;"
    "    if(rp.a<=0){ bgRipples.splice(ri2,1); continue; }"
    "    bx.strokeStyle='rgba(255,255,255,'+rp.a.toFixed(3)+')';"
    "    bx.lineWidth=1;"
    "    bx.beginPath();"
    "    bx.ellipse(rp.x,rp.y,rp.r,rp.r*.32,0,0,6.29);"
    "    bx.stroke();"
    "  }"
    "  birdTimer-=dt;"
    "  if(birdTimer<=0){ spawnBirds(); birdTimer=16000+Math.random()*18000; }"
    "  for(var bi=bgBirds.length-1;bi>=0;bi--){"
    "    var b=bgBirds[bi];"
    "    b.x-=b.sp*k;"
    "    if(b.x<-60){ bgBirds.splice(bi,1); continue; }"
    "    bgBird(b.x,b.y+Math.sin(t/400+b.k)*3,Math.sin(t/130+b.k));"
    "  }"
    "  for(var pi=0;pi<petals.length;pi++){"
    "    var p=petals[pi];"
    "    p.y+=p.sp*k; p.rot+=p.rs*k;"
    "    var px=p.x+Math.sin(t/900+p.ph)*p.sw;"
    "    if(p.y>h+12){ p.y=-12; p.x=Math.random()*w; }"
    "    if(px<-20||px>w+20){ p.x=Math.random()*w; }"
    "    bgPetal(px,p.y,p.s,p.rot);"
    "  }"
    "  for(var ri3=0;ri3<bgReeds.length;ri3++) bgReed(bgReeds[ri3]);"
    "}"
    "/* ==================== 主渲染循环 ==================== */"
    "var lastFrameT=0,"
    "    tOverride=(function(){var v=new URLSearchParams(location.search).get('t');return v?+v:0;})();"
    "function frame(nowMs){"
    "  if(tOverride)nowMs=tOverride;"
    "  var dt=Math.min(50,lastFrameT?nowMs-lastFrameT:16);"
    "  lastFrameT=nowMs;"
    "  drawBG(nowMs,dt);"
    "  resizeRoll();"
    "  var showScore=scoreNotes&&scoreI>=0&&(lastPlaying||(Date.now()-lastPollPlayingAt<4000));"
    "  if(showScore)drawRoll(nowMs);"
    "  else{drawSpectrum(nowMs);modeTag.textContent='SPECTRUM';}"
    "  requestAnimationFrame(frame);"
    "}"
    "requestAnimationFrame(frame);"
    "</script>"
    "</body>"
    "</html>";
;

static const char *page_player =
    "<!DOCTYPE html>"
    "<html lang=\"zh-CN\">"
    "<head>"
    "<meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>ePiano · 音乐播放器</title>"
    "<style>"
    "*{margin:0;padding:0;box-sizing:border-box}"
    "html,body{height:100%}"
    ":root{"
    "  --panel:rgba(255,255,255,.74); --line:rgba(35,50,45,.10);"
    "  --txt:#262b31; --sub:#5e6672; --dim:#969ca6;"
    "  --green:#17a05e; --green2:#2bb273; --green-dim:rgba(23,160,94,.12);"
    "}"
    "body{"
    "  font-family:\"Segoe UI\",system-ui,\"PingFang SC\",\"Microsoft YaHei\",sans-serif;"
    "  color:var(--txt);"
    "  height:100vh; display:flex; flex-direction:column; overflow:hidden;"
    "  user-select:none;"
    "}"
    "/* ===== 背景画布（春山晨韵，铺在组件之下） ===== */"
    "#bgpoem{position:fixed;inset:0;z-index:0}"
    ".app,.playbar{position:relative;z-index:1}"
    "/* ===== 主框架：左侧导航 + 内容区 ===== */"
    ".app{flex:1;display:flex;overflow:hidden}"
    "/* ===== 侧栏 ===== */"
    ".side{"
    "  width:188px;flex:none;display:flex;flex-direction:column;"
    "  background:rgba(250,252,249,.44);"
    "  backdrop-filter:blur(12px) saturate(1.1); -webkit-backdrop-filter:blur(12px) saturate(1.1);"
    "  border-right:1px solid rgba(255,255,255,.5);padding:18px 0 14px;"
    "  box-shadow:1px 0 16px rgba(60,90,75,.08);"
    "}"
    ".brand{display:flex;align-items:center;gap:10px;padding:0 18px 18px}"
    ".brand .logo{"
    "  width:34px;height:34px;border-radius:10px;flex:none;"
    "  background:linear-gradient(135deg,#31c27c,#1fa465);"
    "  display:flex;align-items:center;justify-content:center;"
    "  box-shadow:0 4px 14px rgba(31,164,101,.30);"
    "}"
    ".brand .logo svg{width:18px;height:18px;fill:#fff}"
    ".brand .bt{font-size:15px;font-weight:700;letter-spacing:1px;color:var(--txt)}"
    ".brand .bt small{display:block;font-size:9px;color:var(--dim);letter-spacing:2px;font-weight:400;margin-top:1px}"
    ".navi{"
    "  display:flex;align-items:center;gap:10px;margin:2px 10px;padding:9px 12px;"
    "  border-radius:9px;color:var(--sub);font-size:13px;text-decoration:none;"
    "  transition:background .15s,color .15s;"
    "}"
    ".navi svg{width:16px;height:16px;fill:currentColor;flex:none}"
    ".navi:hover{background:rgba(255,255,255,.45);color:var(--txt)}"
    ".navi.active{background:rgba(255,255,255,.55);color:var(--green);font-weight:600;"
    "  box-shadow:0 2px 10px rgba(60,90,75,.10)}"
    ".side-foot{margin-top:auto;padding:12px 18px 0;font-size:10px;color:var(--dim);letter-spacing:.5px;line-height:1.6}"
    "/* ===== 内容区 ===== */"
    ".content{flex:1;display:flex;flex-direction:column;overflow:hidden}"
    ".topbar{"
    "  flex:none;display:flex;align-items:center;justify-content:space-between;"
    "  padding:16px 22px 10px;"
    "}"
    ".topbar h1{font-size:20px;font-weight:700;letter-spacing:.5px}"
    ".topbar .cnt{"
    "  font-size:11px;color:var(--green);background:rgba(255,255,255,.52);"
    "  border:1px solid rgba(23,160,94,.28);"
    "  padding:3px 10px;border-radius:12px;margin-left:12px;font-weight:600;"
    "}"
    ".search{display:flex;align-items:center;gap:8px;width:240px;"
    "  background:rgba(250,252,249,.50);border:1px solid rgba(255,255,255,.6);"
    "  box-shadow:0 2px 10px rgba(60,90,75,.08);"
    "  border-radius:18px;"
    "  padding:7px 14px;transition:border .2s,background .2s;"
    "}"
    ".search:focus-within{border-color:var(--green2);background:rgba(255,255,255,.82)}"
    ".search svg{width:14px;height:14px;fill:var(--dim);flex:none}"
    ".search input{"
    "  flex:1;appearance:none;border:none;background:none;color:var(--txt);"
    "  font-size:12px;outline:none;"
    "}"
    ".search input::placeholder{color:var(--dim)}"
    "/* ===== 频谱带 ===== */"
    ".vizwrap{position:relative;height:52px;margin:0 22px 10px;border-radius:10px;overflow:hidden;"
    "  background:rgba(250,252,249,.40);"
    "  border:1px solid rgba(255,255,255,.55);box-shadow:0 2px 10px rgba(60,90,75,.07)}"
    ".vizwrap canvas{position:absolute;inset:0;width:100%;height:100%}"
    "/* ===== 歌单 ===== */"
    ".songtable{flex:1;overflow-y:auto;margin:0 14px 14px;border-radius:12px;"
    "  background:rgba(250,252,249,.46);"
    "  backdrop-filter:blur(10px) saturate(1.1); -webkit-backdrop-filter:blur(10px) saturate(1.1);"
    "  border:1px solid rgba(255,255,255,.5);box-shadow:0 4px 18px rgba(60,90,75,.10)}"
    ".songtable::-webkit-scrollbar{width:6px}"
    ".songtable::-webkit-scrollbar-thumb{background:rgba(40,60,50,.16);border-radius:3px}"
    ".songtable::-webkit-scrollbar-thumb:hover{background:rgba(40,60,50,.28)}"
    ".sthead{"
    "  display:flex;align-items:center;padding:10px 18px;gap:14px;"
    "  font-size:11px;color:var(--dim);letter-spacing:1px;"
    "  border-bottom:1px solid var(--line);"
    "  position:sticky;top:0;background:rgba(250,252,249,.60);backdrop-filter:blur(8px);z-index:1;"
    "}"
    ".sthead .c-num{width:34px;flex:none;text-align:center}"
    ".sthead .c-name{flex:0 0 44%}"
    ".sthead .c-artist{flex:0 0 170px;margin-right:auto}"
    ".sthead .c-size{width:66px;text-align:right;flex:none}"
    ".srow{"
    "  display:flex;align-items:center;padding:0 18px;height:46px;gap:14px;"
    "  font-size:13px;color:var(--sub);cursor:pointer;"
    "  transition:background .12s,color .12s;"
    "}"
    ".srow:hover{background:rgba(255,255,255,.45);color:var(--txt)}"
    ".srow.active{background:var(--green-dim);color:var(--green)}"
    ".srow .c-num{width:34px;flex:none;text-align:center;font:600 11px Consolas,monospace;opacity:.6}"
    ".srow.active .c-num{opacity:1}"
    ".srow .c-name{flex:0 0 44%;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}"
    ".srow.active .c-name{color:var(--green);font-weight:600}"
    ".srow .c-artist{flex:0 0 170px;margin-right:auto;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}"
    ".srow .c-size{width:66px;text-align:right;font:10.5px Consolas,monospace;opacity:.65;flex:none}"
    "/* 格式徽章 */"
    ".badge{"
    "  display:inline-block;font-size:10px;font-weight:700;letter-spacing:.5px;"
    "  padding:2.5px 8px;border-radius:9px;border:1px solid;background:rgba(255,255,255,.42);"
    "}"
    ".b-flac{color:#0e8a52;border-color:rgba(23,160,94,.45)}"
    ".b-mp3{color:#b5730f;border-color:rgba(210,145,45,.55)}"
    ".b-ogg{color:#3375b8;border-color:rgba(80,140,200,.5)}"
    "/* 播放中的均衡器动画 */"
    ".srow .eq{display:none;width:15px;height:14px;align-items:flex-end;gap:2px;flex:none}"
    ".srow.active .eq{display:flex}"
    ".srow .eq span{width:3px;background:var(--green);border-radius:1.5px;animation:eq 1s ease infinite}"
    ".srow .eq span:nth-child(2){animation-delay:.15s}"
    ".srow .eq span:nth-child(3){animation-delay:.3s}"
    ".srow .eq span:nth-child(4){animation-delay:.45s}"
    "@keyframes eq{0%,100%{height:4px}50%{height:14px}}"
    "/* ===== 底部播放栏 ===== */"
    ".playbar{"
    "  height:88px;flex:none;display:flex;align-items:center;gap:18px;"
    "  padding:0 22px;"
    "  background:rgba(250,252,249,.50);"
    "  backdrop-filter:blur(14px) saturate(1.1); -webkit-backdrop-filter:blur(14px) saturate(1.1);"
    "  border-top:1px solid rgba(255,255,255,.55);"
    "  box-shadow:0 -4px 22px rgba(60,90,75,.10);"
    "}"
    ".pb-left{display:flex;align-items:center;gap:12px;width:230px;flex:none;overflow:hidden}"
    ".pb-art{"
    "  width:56px;height:56px;border-radius:10px;flex:none;position:relative;"
    "  background:linear-gradient(135deg,#3a3f4b,#262a33);"
    "  display:flex;align-items:center;justify-content:center;"
    "  box-shadow:0 4px 16px rgba(50,80,65,.22);"
    "  transition:box-shadow .3s;"
    "}"
    ".pb-art svg{width:22px;height:22px;fill:rgba(255,255,255,.9)}"
    ".pb-art.playing{animation:artpulse 2.4s ease infinite}"
    "@keyframes artpulse{"
    "  0%,100%{box-shadow:0 4px 16px rgba(50,80,65,.22),0 0 0 0 rgba(49,194,124,.0)}"
    "  50%{box-shadow:0 4px 18px rgba(50,80,65,.22),0 0 14px 0 rgba(49,194,124,.4)}"
    "}"
    ".pb-info{overflow:hidden;min-width:0}"
    ".pb-info .t{font-size:13.5px;font-weight:600;color:var(--txt);white-space:nowrap;overflow:hidden;text-overflow:ellipsis}"
    ".pb-info .a{font-size:11px;color:var(--sub);margin-top:3px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}"
    ".pb-mid{flex:1;min-width:0;display:flex;flex-direction:column;gap:6px;padding:0 6px}"
    ".pb-ctrl{display:flex;align-items:center;justify-content:center;gap:26px}"
    ".pb-btn{"
    "  appearance:none;border:none;background:none;color:var(--sub);cursor:pointer;"
    "  font-size:17px;padding:4px;transition:color .15s,transform .15s;line-height:1;"
    "}"
    ".pb-btn:hover{color:var(--txt)}"
    ".pb-btn.main{"
    "  width:42px;height:42px;border-radius:50%;"
    "  background:linear-gradient(135deg,#35cf82,#27ae6e);color:#fff;font-size:15px;"
    "  display:flex;align-items:center;justify-content:center;"
    "  box-shadow:0 4px 14px rgba(31,164,101,.4);"
    "  transition:all .18s;"
    "}"
    ".pb-btn.main:hover{transform:scale(1.08);box-shadow:0 6px 18px rgba(31,164,101,.5)}"
    ".pb-btn.main:active{transform:scale(.98)}"
    ".pb-prog{display:flex;align-items:center;gap:10px;min-width:120px}"
    ".pb-prog .pt{font:600 10px Consolas,monospace;color:var(--sub);min-width:34px;text-align:center;flex:none}"
    "input[type=range]{"
    "  -webkit-appearance:none;appearance:none;cursor:pointer;"
    "  height:4px;border-radius:2px;background:rgba(40,60,50,.14);outline:none;"
    "}"
    "input[type=range]::-webkit-slider-thumb{"
    "  -webkit-appearance:none;appearance:none;width:12px;height:12px;border-radius:50%;"
    "  background:#fff;border:1px solid rgba(0,0,0,.08);"
    "  box-shadow:0 1px 5px rgba(40,60,50,.35);"
    "  transition:transform .15s;"
    "}"
    "input[type=range]::-webkit-slider-thumb:hover{transform:scale(1.25)}"
    "input[type=range]::-moz-range-thumb{"
    "  width:12px;height:12px;border-radius:50%;background:#fff;border:none;"
    "  box-shadow:0 1px 5px rgba(40,60,50,.35);"
    "}"
    ".pb-prog input[type=range]{flex:1}"
    ".pb-right{display:flex;align-items:center;gap:10px;flex:none;justify-content:flex-end}"
    ".pb-right svg{width:15px;height:15px;fill:var(--sub);flex:none}"
    ".pb-right input[type=range]{width:86px}"
    "/* ===== 音效预置按钮与浮层（浮层须在 .playbar 之外：其 backdrop-filter 会成为 fixed 定位的包含块） ===== */"
    ".fx-btn{"
    "  appearance:none;border:1px solid var(--line);background:rgba(255,255,255,.55);color:var(--sub);"
    "  cursor:pointer;font-size:12px;line-height:1;height:28px;padding:0 11px;border-radius:14px;"
    "  white-space:nowrap;display:flex;align-items:center;gap:5px;transition:all .15s;"
    "}"
    ".fx-btn:hover{color:var(--txt);border-color:var(--green2)}"
    ".fx-btn.on{background:var(--green-dim);border-color:rgba(23,160,94,.35);color:var(--green);font-weight:600}"
    ".fxpop{"
    "  position:fixed;right:22px;bottom:100px;z-index:5;display:none;"
    "  grid-template-columns:repeat(2,minmax(0,1fr));gap:6px;padding:10px;"
    "  background:rgba(255,255,255,.86);"
    "  backdrop-filter:blur(14px); -webkit-backdrop-filter:blur(14px);"
    "  border:1px solid rgba(255,255,255,.7);border-radius:12px;"
    "  box-shadow:0 8px 28px rgba(60,90,75,.18);"
    "}"
    ".fxpop.show{display:grid}"
    ".fxopt{"
    "  appearance:none;border:none;background:none;color:var(--txt);cursor:pointer;"
    "  font-size:12.5px;height:32px;padding:0 14px;border-radius:9px;white-space:nowrap;"
    "  transition:background .15s;"
    "}"
    ".fxopt:hover{background:rgba(255,255,255,.7)}"
    ".fxopt.sel{background:var(--green);color:#fff;font-weight:600;box-shadow:0 2px 8px rgba(31,164,101,.35)}"
    "/* 窄窗口下按钮只留图标：底栏右侧占位与加入音效前（150px）相同，不挤占中间的进度条 */"
    "@media(max-width:960px){.fx-btn span:last-child{display:none}.fx-btn{padding:0;width:28px;justify-content:center}}"
    "/* ===== 手机竖屏（≤720px）：侧栏变顶栏、搜索独占一行、歌单去掉大小列、底栏分两行 ===== */"
    "@media(max-width:720px){"
    "  body{height:100dvh}"
    "  .app{flex-direction:column}"
    "  .side{width:100%;flex-direction:row;align-items:center;padding:8px 10px;border-right:none;"
    "    border-bottom:1px solid rgba(255,255,255,.5);box-shadow:0 1px 12px rgba(60,90,75,.08)}"
    "  .brand{padding:0 10px 0 2px;margin:0 auto 0 0}"
    "  .navi{margin:0 2px;padding:8px}"
    "  .navi .nt{display:none}"
    "  .side-foot{display:none}"
    "  .topbar{flex-wrap:wrap;gap:8px;padding:10px 12px 8px}"
    "  .topbar>div:first-child{flex:none}"
    "  .topbar h1,.cnt{white-space:nowrap}"
    "  .search{width:100%}"
    "  .vizwrap{margin:0 12px 8px}"
    "  .songtable{margin:0 8px 8px}"
    "  .sthead,.srow{padding:0 10px;gap:8px}"
    "  .sthead .c-size,.srow .c-size{display:none}"
    "  .sthead .c-name,.srow .c-name{flex:1 1 46%}"
    "  .sthead .c-artist,.srow .c-artist{flex:1 1 auto;margin-right:0}"
    "  .playbar{height:auto;flex-wrap:wrap;gap:8px 10px;padding:8px 12px}"
    "  .pb-left{order:1;flex:1;width:auto;min-width:0}"
    "  .pb-art{width:44px;height:44px}"
    "  .pb-right{order:2;gap:8px}"
    "  .pb-right input[type=range]{width:64px}"
    "  .pb-mid{order:3;flex-basis:100%;padding:0}"
    "  .fxpop{right:12px;bottom:140px}"
    "}"
    OUT_CSS
    "</style>"
    "</head>"
    "<body>"
    ""
    "<canvas id=\"bgpoem\"></canvas>"
    ""
    "<div class=\"app\">"
    "  <aside class=\"side\">"
    "    <div class=\"brand\">"
    "      <span class=\"logo\"><svg viewBox=\"0 0 24 24\"><path d=\"M12 3v10.55A4 4 0 1 0 14 17V7h4V3h-6z\"/></svg></span>"
    "      <div class=\"bt\">ePiano<small>MUSIC PLAYER</small></div>"
    "    </div>"
    "    <a class=\"navi active\" href=\"/player\" title=\"本地音乐\"><svg viewBox=\"0 0 24 24\"><path d=\"M20 4H4v13h3v3l4-3h9V4zm-7 7h-2v-2h2v2zm-4 0H7v-2h2v2zm10 0h-2v-2h2v2z\"/></svg><span class=\"nt\">本地音乐</span></a>"
    "    <a class=\"navi\" href=\"/piano\" title=\"电子琴演奏\"><svg viewBox=\"0 0 24 24\"><path d=\"M9 18V5h12v13H9zm-6 0v-6h4v6H3zm2-4v2H5v-2H5z\"/></svg><span class=\"nt\">电子琴演奏</span></a>"
    "    <a class=\"navi\" href=\"/\" title=\"返回主页\"><svg viewBox=\"0 0 24 24\"><path d=\"M12 3 2 12h3v8h6v-6h2v6h6v-8h3L12 3z\"/></svg><span class=\"nt\">返回主页</span></a>"
    "    <div class=\"side-foot\">嵌入式综合工程设计<br>树莓派 · ALSA · I2S</div>"
    "  </aside>"
    ""
    "  <div class=\"content\">"
    "    <header class=\"topbar\">"
    "      <div style=\"display:flex;align-items:center\">"
    "        <h1>本地音乐</h1>"
    "        <span class=\"cnt\" id=\"cnt\"></span>"
    "      </div>"
    "      <div class=\"search\">"
    "        <svg viewBox=\"0 0 24 24\"><path d=\"M15.5 14h-.79l-.28-.27a6.5 6.5 0 1 0-.7.7l.27.28v.79l5 4.99L20.49 19l-4.99-5zm-6 0A4.5 4.5 0 1 1 14 9.5 4.5 4.5 0 0 1 9.5 14z\"/></svg>"
    "        <input type=\"text\" id=\"searchBox\" placeholder=\"搜索本地歌曲\">"
    "      </div>"
    "    </header>"
    ""
    "    <div class=\"vizwrap\"><canvas id=\"viz\"></canvas></div>"
    ""
    "    <div class=\"songtable\">"
    "      <div class=\"sthead\">"
    "        <span class=\"c-num\">#</span>"
    "        <span class=\"c-name\">歌曲</span>"
    "        <span class=\"c-artist\">歌手</span>"
    "        <span class=\"c-size\">大小</span>"
    "      </div>"
    "      <div id=\"songlist\"></div>"
    "    </div>"
    "  </div>"
    "</div>"
    ""
    "<div class=\"playbar\">"
    "  <div class=\"pb-left\">"
    "    <div class=\"pb-art\" id=\"pbArt\"><svg viewBox=\"0 0 24 24\"><path d=\"M12 3v10.55A4 4 0 1 0 14 17V7h4V3h-6z\"/></svg></div>"
    "    <div class=\"pb-info\">"
    "      <div class=\"t\" id=\"pbTitle\">未播放</div>"
    "      <div class=\"a\" id=\"pbArtist\">—</div>"
    "    </div>"
    "  </div>"
    "  <div class=\"pb-mid\">"
    "    <div class=\"pb-ctrl\">"
    "      <button class=\"pb-btn\" id=\"btnMode\" title=\"播放模式\">⟳</button>"
    "      <button class=\"pb-btn\" id=\"btnPrev\" title=\"上一首\">⏮</button>"
    "      <button class=\"pb-btn main\" id=\"btnPlay\" title=\"播放/暂停\">▶</button>"
    "      <button class=\"pb-btn\" id=\"btnNext\" title=\"下一首\">⏭</button>"
    "      <button class=\"pb-btn\" id=\"btnStop\" title=\"停止\">⏹</button>"
    "    </div>"
    "    <div class=\"pb-prog\">"
    "      <span class=\"pt\" id=\"pCur\">0:00</span>"
    "      <input type=\"range\" id=\"prog\" min=\"0\" max=\"1000\" value=\"0\">"
    "      <span class=\"pt\" id=\"pDur\">0:00</span>"
    "    </div>"
    "  </div>"
    "  <div class=\"pb-right\">"
    "    <button class=\"out-btn\" id=\"btnOut\" title=\"声音输出\"><span class=\"out-txt\">音箱</span></button>"
    "    <button class=\"fx-btn\" id=\"btnFx\" title=\"音效\"><span>♬</span><span id=\"fxName\">音效</span></button>"
    "    <svg viewBox=\"0 0 24 24\"><path d=\"M3 9v6h4l5 5V4L7 9H3zm13.5 3a4.5 4.5 0 0 0-2.5-4.03v8.05A4.5 4.5 0 0 0 16.5 12zM14 3.23v2.06c2.89.86 5 3.54 5 6.71s-2.11 5.85-5 6.71v2.06c4.01-.91 7-4.49 7-8.77s-2.99-7.86-7-8.77z\"/></svg>"
    "    <input type=\"range\" id=\"vol\" min=\"0\" max=\"200\" value=\"100\">"
    "  </div>"
    "</div>"
    "<div class=\"fxpop\" id=\"fxpop\"></div>"
    OUT_HTML
    ""
    "<script>"
    "'use strict';"
    OUT_JS
    "function $(id){return document.getElementById(id)}"
    "function fmtT(s){s=Math.max(0,Math.floor(s));return Math.floor(s/60)+':'+('0'+(s%60)).slice(-2)}"
    ""
    "/* ===== 状态 ===== */"
    "var songs=[], curIdx=-1, curPlaying=false, curPaused=false;"
    "var curPos=0, curDur=0, progDrag=false;"
    "var searchQ='';"
    ""
    "/* ===== 滑块填充渲染（绿到当前位置） ===== */"
    "function paintRange(el){"
    "  var min=el.min||0, max=el.max||100, v=(el.value-min)/(max-min)*100;"
    "  el.style.background='linear-gradient(90deg,#2bb273 '+v+'%,rgba(40,60,50,.14) '+v+'%)';"
    "}"
    "function paintAll(){ paintRange($('prog')); paintRange($('vol')); }"
    ""
    "/* ===== 歌名解析：文件名“歌手 - 歌名”，无分隔则整体视为歌名 ===== */"
    "function parseSong(fn){"
    "  var base=fn.replace(/\\.(flac|mp3|ogg)$/i,'');"
    "  var i=base.indexOf(' - ');"
    "  if(i>0) return {artist:base.slice(0,i).trim(), title:base.slice(i+3).trim()};"
    "  i=base.indexOf('-');"
    "  if(i>0) return {artist:base.slice(0,i).trim(), title:base.slice(i+1).trim()};"
    "  return {artist:'—', title:base};"
    "}"
    ""
    "/* ===== 封面渐变：按歌名生成专属配色 ===== */"
    "function artGradient(name){"
    "  var h=5381;"
    "  for(var i=0;i<name.length;i++) h=((h*33)^name.charCodeAt(i))>>>0;"
    "  var h1=h%360, h2=(h/97)%360;"
    "  return 'linear-gradient(135deg,hsl('+h1+',52%,40%),hsl('+h2+',58%,26%))';"
    "}"
    ""
    "/* ===== 歌曲列表加载 ===== */"
    "function loadSongs(){"
    "  fetch('/api/music/list').then(r=>r.json()).then(d=>{"
    "    songs=d.files||[];"
    "    $('cnt').textContent=songs.length+' 首';"
    "    renderList();"
    "  }).catch(function(){ $('cnt').textContent='加载失败' });"
    "}"
    "function renderList(){"
    "  var q=searchQ.toLowerCase();"
    "  var h='';"
    "  var displayIdx=0;"
    "  for(var i=0;i<songs.length;i++){"
    "    var fn=songs[i].name;"
    "    if(q && fn.toLowerCase().indexOf(q)<0) continue;"
    "    displayIdx++;"
    "    var ps=parseSong(fn);"
    "    var active=(i===curIdx);"
    "    h+='<div class=\"srow'+(active?' active':'')+'\" data-i=\"'+i+'\">'"
    "      +'<span class=\"c-num\">'+(active?'<span class=\"eq\"><span></span><span></span><span></span><span></span></span>':displayIdx)+'</span>'"
    "      +'<span class=\"c-name\">'+ps.title+'</span>'"
    "      +'<span class=\"c-artist\">'+ps.artist+'</span>'"
    "      +'<span class=\"c-size\">'+songs[i].size_mb.toFixed(1)+' MB</span>'"
    "      +'</div>';"
    "  }"
    "  if(!h) h='<div class=\"srow\" style=\"cursor:default;justify-content:center\">没有匹配的歌曲</div>';"
    "  $('songlist').innerHTML=h;"
    "  /* 绑定点击 */"
    "  var rows=$('songlist').querySelectorAll('.srow[data-i]');"
    "  for(var j=0;j<rows.length;j++){"
    "    rows[j].addEventListener('click',function(){"
    "      var idx=parseInt(this.getAttribute('data-i'));"
    "      playSong(idx);"
    "    });"
    "  }"
    "}"
    "/* 搜索过滤 */"
    "$('searchBox').addEventListener('input',function(){searchQ=this.value;renderList()});"
    ""
    "/* ===== 播放控制 ===== */"
    "function playSong(idx){"
    "  if(idx<0||idx>=songs.length) return;"
    "  curIdx=idx;"
    "  var fn=songs[idx].name;"
    "  lastFn=fn;"
    "  fetch('/api/music?file='+encodeURIComponent(fn)+'&on=1',{method:'POST',cache:'no-store'});"
    "  updateBar(fn);"
    "}"
    "function updateBar(fn){"
    "  var ext=fn.slice(fn.lastIndexOf('.')+1).toUpperCase();"
    "  var ps=parseSong(fn);"
    "  $('pbTitle').textContent=ps.title;"
    "  $('pbArtist').textContent=(ps.artist!=='—')?ps.artist:(ext+' 音频');"
    "  $('pbArt').style.background=artGradient(ps.title);"
    "}"
    "$('btnPlay').addEventListener('click',function(){"
    "  if(curIdx<0){ if(songs.length) playSong(0); return; }"
    "  fetch('/api/music?on=2',{method:'POST',cache:'no-store'});"
    "});"
    "$('btnStop').addEventListener('click',function(){"
    "  fetch('/api/music?on=0',{method:'POST',cache:'no-store'});"
    "  curPlaying=false; curPaused=false; curIdx=-1;"
    "  lastFn='';"
    "  $('pbTitle').textContent='未播放'; $('pbArtist').textContent='—';"
    "  $('pbArt').style.background=''; renderList();"
    "  $('prog').value=0; $('pCur').textContent='0:00'; $('pDur').textContent='0:00';"
    "  $('pbArt').classList.remove('playing');"
    "  paintAll();"
    "});"
    "$('btnPrev').addEventListener('click',function(){"
    "  if(curIdx>0) playSong(curIdx-1);"
    "  else if(songs.length) playSong(songs.length-1);"
    "});"
    "$('btnNext').addEventListener('click',function(){"
    "  if(curIdx<songs.length-1) playSong(curIdx+1);"
    "  else if(songs.length) playSong(0);"
    "});"
    "$('prog').addEventListener('change',function(){"
    "  fetch('/api/music/seek?t='+(this.value/1000*curDur).toFixed(1),{method:'POST',cache:'no-store'});"
    "});"
    "$('vol').addEventListener('input',function(){"
    "  fetch('/api/volume?v='+this.value,{cache:'no-store'});"
    "  paintRange(this);"
    "});"
    ""
    "/* ===== 播放模式 ===== */"
    "var MODES=[['⟳','列表循环'],['→','顺序播放'],['⇄','随机播放'],['↻','单曲循环']];"
    "var curMode=-1, lastFn='';"
    "function setMode(m){"
    "  curMode=m;"
    "  if(m>=0&&m<MODES.length){ $('btnMode').textContent=MODES[m][0]; $('btnMode').title=MODES[m][1]; }"
    "}"
    "$('btnMode').addEventListener('click',function(){"
    "  var m=(curMode<0)?0:((curMode+1)%MODES.length);"
    "  fetch('/api/music/mode?m='+m,{method:'POST',cache:'no-store'});"
    "  setMode(m);"
    "});"
    ""
    "/* ===== 音效预置（名称表来自服务端，点选即生效，交叉渐变无咔声） ===== */"
    "var FXN=[], curFx=-1;"
    "function setFx(i){"
    "  curFx=i;"
    "  var n=(i>=0&&i<FXN.length)?FXN[i]:'音效';"
    "  $('fxName').textContent=n;"
    "  $('btnFx').classList.toggle('on',i>0);"
    "  $('btnFx').title='音效：'+n;"
    "  var ops=$('fxpop').children;"
    "  for(var k=0;k<ops.length;k++) ops[k].classList.toggle('sel',parseInt(ops[k].getAttribute('data-i'))===i);"
    "}"
    "function loadFx(){"
    "  fetch('/api/fx',{cache:'no-store'}).then(r=>r.json()).then(d=>{"
    "    if(!d.names) return;"
    "    FXN=d.names; var h='';"
    "    for(var i=0;i<FXN.length;i++) h+='<button class=\"fxopt\" data-i=\"'+i+'\">'+FXN[i]+'</button>';"
    "    $('fxpop').innerHTML=h;"
    "    var ops=$('fxpop').children;"
    "    for(var k=0;k<ops.length;k++){"
    "      ops[k].addEventListener('click',function(){"
    "        var i=parseInt(this.getAttribute('data-i'));"
    "        fetch('/api/fx?set='+i,{cache:'no-store'});"
    "        setFx(i);"
    "        $('fxpop').classList.remove('show');"
    "      });"
    "    }"
    "    setFx(d.cur|0);"
    "  }).catch(function(){});"
    "}"
    "$('btnFx').addEventListener('click',function(e){"
    "  e.stopPropagation();"
    "  $('fxpop').classList.toggle('show');"
    "});"
    "document.addEventListener('pointerdown',function(e){"
    "  if(!$('fxpop').contains(e.target) && !$('btnFx').contains(e.target))"
    "    $('fxpop').classList.remove('show');"
    "});"
    ""
    "/* ===== 轮询状态 ===== */"
    "var progDrag=false, seekHold=0;"
    "$('prog').addEventListener('pointerdown',function(){progDrag=true});"
    "window.addEventListener('pointerup',function(){progDrag=false});"
    "$('prog').addEventListener('input',function(){        /* 拖动中时间实时跟手 */"
    "  paintRange(this);"
    "  if(progDrag) $('pCur').textContent=fmtT(this.value/1000*curDur);"
    "});"
    "$('prog').addEventListener('change',function(){       /* 松手跳播 */"
    "  var t=this.value/1000*curDur;"
    "  fetch('/api/music/seek?t='+t.toFixed(1),{method:'POST',cache:'no-store'});"
    "  seekHold=Date.now()+900;                            /* 跳播生效前不接受旧进度回写 */"
    "  $('pCur').textContent=fmtT(t);"
    "});"
    "function poll(){"
    "  fetch('/api/status').then(r=>r.json()).then(s=>{"
    "    curPlaying=(s.music|0)===1; curPaused=(s.music|0)===2;"
    "    curDur=(s.music_dur||0); curPos=(s.music_pos||0);"
    "    $('pDur').textContent=fmtT(curDur);"
    "    if(!progDrag && Date.now()>seekHold){"
    "      $('pCur').textContent=fmtT(curPos);"
    "      $('prog').value=(curDur>0)?(curPos/curDur*1000):0;"
    "      paintRange($('prog'));"
    "    }"
    "    $('btnPlay').textContent=curPaused?'▶':(curPlaying?'❚❚':'▶');"
    "    $('pbArt').classList.toggle('playing',curPlaying&&!curPaused);"
    "    if(typeof s.music_mode!=='undefined' && s.music_mode!==curMode) setMode(s.music_mode|0);"
    "    if(typeof s.fx!=='undefined' && s.fx!==curFx) setFx(s.fx|0);"
    "    outSync(s);"
    "    /* 后端自动切歌（播放模式选下一曲）时同步底栏与高亮 */"
    "    if(s.music_fn && curPlaying && s.music_fn!==lastFn){"
    "      lastFn=s.music_fn;"
    "      updateBar(lastFn);"
    "      curIdx=-1;"
    "      for(var i=0;i<songs.length;i++) if(songs[i].name===lastFn){curIdx=i;break;}"
    "      renderList();"
    "    }"
    "    /* 高亮当前播放 */"
    "    var rows=$('songlist').querySelectorAll('.srow');"
    "    for(var i=0;i<rows.length;i++){"
    "      var idx=parseInt(rows[i].getAttribute('data-i'));"
    "      rows[i].classList.toggle('active',idx===curIdx&&curPlaying);"
    "    }"
    "  }).catch(function(){});"
    "}"
    "setInterval(poll,500);poll();"
    "loadSongs();"
    "loadFx();"
    ""
    "/* ===== 频谱动画（装饰） ===== */"
    "var viz=$('viz'),vctx=viz.getContext('2d');"
    "function drawViz(){"
    "  var w=viz.clientWidth,h=viz.clientHeight,d=window.devicePixelRatio||1;"
    "  viz.width=w*d;viz.height=h*d;vctx.setTransform(d,0,0,d,0,0);"
    "  vctx.clearRect(0,0,w,h);"
    "  var BARS=72,gap=3,bw=(w-gap*(BARS+1))/BARS;"
    "  var t=Date.now();"
    "  for(var i=0;i<BARS;i++){"
    "    var idle=.10+.07*Math.sin(t/500+i*.4);"
    "    var v=idle;"
    "    if(curPlaying&&!curPaused)v=idle+.45*Math.abs(Math.sin(t/300+i*1.1))*Math.sin(i/BARS*3.14);"
    "    var bh=Math.max(2,v*(h-6));"
    "    var x=gap+i*(bw+gap),y=h-3-bh;"
    "    var g=vctx.createLinearGradient(0,y,0,h-3);"
    "    g.addColorStop(0,'rgba(35,180,115,.7)');g.addColorStop(1,'rgba(49,194,124,.12)');"
    "    vctx.fillStyle=g;"
    "    vctx.beginPath();"
    "    if(vctx.roundRect)vctx.roundRect(x,y,bw,bh,bw/2);else vctx.rect(x,y,bw,bh);"
    "    vctx.fill();"
    "  }"
    "}"
    "setInterval(drawViz,50);"
    "paintAll();"
    ""
    "/* ===== 春山晨韵 · 丰富线条版 ====="
    " * 晨曦天空与光环 · 五重脊线远山（极缓视差+描边） · 山间雾带"
    " * 湖面波纹与涟漪 · 风线 · 柔云 · 芦苇 · 花瓣 · 飞鸟 */"
    "var bg=$('bgpoem'),bctx=bg.getContext('2d');"
    "var bw_=0,bh_=0;"
    "function resizeBg(){"
    "  var d=window.devicePixelRatio||1;"
    "  bw_=window.innerWidth; bh_=window.innerHeight;"
    "  bg.width=bw_*d; bg.height=bh_*d;"
    "  bctx.setTransform(d,0,0,d,0,0);"
    "}"
    "window.addEventListener('resize',resizeBg);"
    "resizeBg();"
    ""
    "var petals=[];"
    "for(var pi=0;pi<18;pi++){"
    "  petals.push({x:Math.random()*bw_, y:Math.random()*bh_,"
    "    s:3.2+Math.random()*3.6, sp:.22+Math.random()*.4,"
    "    sw:18+Math.random()*30, ph:Math.random()*6.28,"
    "    rot:Math.random()*6.28, rs:(Math.random()-.5)*.018});"
    "}"
    "var clouds=[];"
    "for(var ci=0;ci<4;ci++){"
    "  clouds.push({x:Math.random()*bw_, y:36+Math.random()*110,"
    "    s:.6+Math.random()*.9, sp:.04+Math.random()*.06});"
    "}"
    "var winds=[];"
    "for(var wi=0;wi<3;wi++){"
    "  winds.push({x:Math.random()*bw_, y:90+Math.random()*140,"
    "    len:120+Math.random()*180, sp:.12+Math.random()*.1, amp:6+Math.random()*8});"
    "}"
    "var birds=[]; var birdTimer=5000;"
    "function spawnBirds(){"
    "  var y=60+Math.random()*90, sp=.4+Math.random()*.3;"
    "  for(var k=0;k<3;k++) birds.push({x:bw_+40+k*26, y:y+(k%2)*10-5, sp:sp, k:k});"
    "}"
    "/* 山层配置：五重，视差速度极缓（约为初版的 1/3） */"
    "var MTS=["
    "  {b:.50, a:.055, k:.0046, sp:.0014, fill:'rgba(142,180,160,.40)', line:'rgba(206,226,212,.5)'},"
    "  {b:.58, a:.075, k:.0060, sp:.0025, fill:'rgba(116,156,134,.48)', line:'rgba(196,220,200,.45)'},"
    "  {b:.66, a:.095, k:.0076, sp:.0039, fill:'rgba(92,142,116,.56)', line:'rgba(180,212,190,.42)'},"
    "  {b:.75, a:.115, k:.0094, sp:.0055, fill:'rgba(66,120,94,.64)', line:'rgba(166,202,176,.40)'},"
    "  {b:.84, a:.125, k:.0112, sp:.0074, fill:'rgba(44,100,76,.72)',  line:'rgba(150,192,166,.38)'}"
    "];"
    "var reeds=[];"
    "for(var ri=0;ri<7;ri++){"
    "  reeds.push({x:bw_*0.90+Math.random()*bw_*0.09,"
    "    h:70+Math.random()*70, ph:Math.random()*6.28, w:1.6+Math.random()*1.2});"
    "}"
    "var ripples=[];"
    "var rippleTimer=2000;"
    ""
    "function ridgeY(x, m, ph){"
    "  /* 多频正弦 + 脊化成分：山脊有峰，线条丰富 */"
    "  var base = Math.sin(x*m.k+ph)*.42"
    "           + Math.sin(x*m.k*2.3+ph*1.3)*.22"
    "           + Math.sin(x*m.k*4.1+ph*2.1)*.12"
    "           + Math.sin(x*m.k*.47+ph*.5)*.55;"
    "  var ridg = 1-Math.abs(Math.sin(x*m.k*1.35+ph*.8));"
    "  return m.b*bh_ - (base*.62 + ridg*.42) * m.a*bh_;"
    "}"
    "function drawMountain(m, ph){"
    "  var pts=[];"
    "  for(var x=0;x<=bw_+8;x+=6) pts.push([x, ridgeY(x,m,ph)]);"
    "  bctx.fillStyle=m.fill;"
    "  bctx.beginPath();"
    "  bctx.moveTo(pts[0][0],pts[0][1]);"
    "  for(var i=1;i<pts.length;i++) bctx.lineTo(pts[i][0],pts[i][1]);"
    "  bctx.lineTo(bw_+8,bh_); bctx.lineTo(-8,bh_); bctx.closePath();"
    "  bctx.fill();"
    "  /* 山脊描边：沿轮廓勾浅色细线 */"
    "  bctx.strokeStyle=m.line;"
    "  bctx.lineWidth=1;"
    "  bctx.beginPath();"
    "  bctx.moveTo(pts[0][0],pts[0][1]);"
    "  for(var j=1;j<pts.length;j++) bctx.lineTo(pts[j][0],pts[j][1]);"
    "  bctx.stroke();"
    "}"
    "function drawCloud(x,y,s){"
    "  bctx.fillStyle='rgba(255,255,255,.6)';"
    "  bctx.beginPath();"
    "  bctx.ellipse(x,y,46*s,15*s,0,0,6.29);"
    "  bctx.ellipse(x-26*s,y+5*s,30*s,11*s,0,0,6.29);"
    "  bctx.ellipse(x+30*s,y+4*s,32*s,12*s,0,0,6.29);"
    "  bctx.ellipse(x+4*s,y-9*s,26*s,13*s,0,0,6.29);"
    "  bctx.fill();"
    "}"
    "function drawWindLine(wd){"
    "  bctx.strokeStyle='rgba(255,255,255,.34)';"
    "  bctx.lineWidth=1.4;"
    "  bctx.beginPath();"
    "  bctx.moveTo(wd.x, wd.y);"
    "  bctx.bezierCurveTo(wd.x+wd.len*.35, wd.y-wd.amp,"
    "                     wd.x+wd.len*.65, wd.y+wd.amp,"
    "                     wd.x+wd.len, wd.y-wd.amp*.4);"
    "  bctx.stroke();"
    "}"
    "function drawReed(r, t){"
    "  var sway=Math.sin(t/900+r.ph);"
    "  var tipx=r.x+sway*10, tipy=bh_-r.h;"
    "  bctx.strokeStyle='rgba(74,104,84,.65)';"
    "  bctx.lineWidth=r.w;"
    "  bctx.beginPath();"
    "  bctx.moveTo(r.x,bh_);"
    "  bctx.quadraticCurveTo(r.x+sway*5, bh_-r.h*.6, tipx, tipy);"
    "  bctx.stroke();"
    "  bctx.fillStyle='rgba(96,128,100,.75)';"
    "  bctx.beginPath();"
    "  bctx.ellipse(tipx, tipy-7, 2.6, 9, sway*.25, 0, 6.29);"
    "  bctx.fill();"
    "}"
    "function drawPetal(x,y,s,rot){"
    "  bctx.save();"
    "  bctx.translate(x,y); bctx.rotate(rot);"
    "  bctx.fillStyle='rgba(255,162,188,.80)';"
    "  bctx.beginPath();"
    "  bctx.ellipse(0,0,s*1.5,s*.85,0,0,6.29);"
    "  bctx.fill();"
    "  bctx.fillStyle='rgba(255,212,222,.68)';"
    "  bctx.beginPath();"
    "  bctx.ellipse(s*.6,s*.4,s*.9,s*.5,0,0,6.29);"
    "  bctx.fill();"
    "  bctx.restore();"
    "}"
    "function drawBird(x,y,flap){"
    "  bctx.strokeStyle='rgba(60,90,75,.6)';"
    "  bctx.lineWidth=1.6;"
    "  var w2=6, f=flap*2.4;"
    "  bctx.beginPath();"
    "  bctx.moveTo(x-w2,y);"
    "  bctx.quadraticCurveTo(x-w2*.5,y-f,x,y);"
    "  bctx.quadraticCurveTo(x+w2*.5,y-f,x+w2,y);"
    "  bctx.stroke();"
    "}"
    "function drawPoem(){"
    "  var w=bw_,h=bh_,t=Date.now();"
    "  /* 晨曦天空 */"
    "  var sky=bctx.createLinearGradient(0,0,0,h);"
    "  sky.addColorStop(0,'#bed5e6'); sky.addColorStop(.5,'#e9dfc6'); sky.addColorStop(1,'#efd7bd');"
    "  bctx.fillStyle=sky; bctx.fillRect(0,0,w,h);"
    "  /* 朝阳光晕 + 两圈光环线 */"
    "  var sx=w*.78, sy=h*.13, sr=Math.min(w,h)*.36;"
    "  var sun=bctx.createRadialGradient(sx,sy,0,sx,sy,sr);"
    "  sun.addColorStop(0,'rgba(255,208,140,.6)'); sun.addColorStop(1,'rgba(255,208,140,0)');"
    "  bctx.fillStyle=sun; bctx.fillRect(0,0,w,h);"
    "  bctx.strokeStyle='rgba(255,210,150,.28)';"
    "  bctx.lineWidth=1;"
    "  bctx.beginPath(); bctx.ellipse(sx,sy,sr*.42,sr*.42,0,0,6.29); bctx.stroke();"
    "  bctx.strokeStyle='rgba(255,210,150,.18)';"
    "  bctx.beginPath(); bctx.ellipse(sx,sy,sr*.62,sr*.62,0,0,6.29); bctx.stroke();"
    "  /* 风线 */"
    "  for(var wi=0;wi<winds.length;wi++){"
    "    var wd=winds[wi];"
    "    wd.x-=wd.sp;"
    "    if(wd.x+wd.len<-20){ wd.x=w+40; wd.y=90+Math.random()*140; }"
    "    drawWindLine(wd);"
    "  }"
    "  /* 柔云（极缓） */"
    "  for(var ci=0;ci<clouds.length;ci++){"
    "    var c=clouds[ci];"
    "    c.x+=c.sp*.5; if(c.x>w+140) c.x=-140;"
    "    drawCloud(c.x,c.y,c.s);"
    "  }"
    "  /* 五重山脊 */"
    "  drawMountain(MTS[0], t*MTS[0].sp);"
    "  drawMountain(MTS[1], t*MTS[1].sp);"
    "  /* 山间雾带（轻微漂移） */"
    "  var fogx=Math.sin(t/5000)*30;"
    "  var fog=bctx.createLinearGradient(0,h*.665,0,h*.665+46);"
    "  fog.addColorStop(0,'rgba(255,255,255,0)');"
    "  fog.addColorStop(.5,'rgba(255,255,255,.30)');"
    "  fog.addColorStop(1,'rgba(255,255,255,0)');"
    "  bctx.fillStyle=fog;"
    "  bctx.fillRect(-60+fogx,h*.665,w+120,46);"
    "  drawMountain(MTS[2], t*MTS[2].sp);"
    "  bctx.fillStyle=fog;"
    "  bctx.fillRect(-60-fogx,h*.75,w+120,42);"
    "  drawMountain(MTS[3], t*MTS[3].sp);"
    "  drawMountain(MTS[4], t*MTS[4].sp);"
    "  /* 湖面：淡青水面 + 山影色带 + 波纹细线 + 涟漪 */"
    "  var wy=h*.90;"
    "  var water=bctx.createLinearGradient(0,wy,0,h);"
    "  water.addColorStop(0,'rgba(132,172,156,.62)');"
    "  water.addColorStop(1,'rgba(84,130,110,.70)');"
    "  bctx.fillStyle=water;"
    "  bctx.fillRect(0,wy,w,h-wy);"
    "  bctx.fillStyle='rgba(70,120,96,.35)';"
    "  bctx.fillRect(0,wy+3,w,5);"
    "  bctx.fillStyle='rgba(90,140,116,.28)';"
    "  bctx.fillRect(0,wy+16,w,4);"
    "  bctx.fillStyle='rgba(110,155,132,.22)';"
    "  bctx.fillRect(0,wy+30,w,3);"
    "  bctx.strokeStyle='rgba(255,255,255,.34)';"
    "  bctx.lineWidth=1;"
    "  for(var li=0;li<7;li++){"
    "    var ly=wy+8+li*((h-wy-14)/7);"
    "    var lx=Math.sin(t/1600+li*1.7)*26;"
    "    var llen=w*(.16+((li*37)%23)/60);"
    "    var lxx=((li*163)%Math.max(1,w-llen))+lx;"
    "    bctx.beginPath();"
    "    bctx.moveTo(lxx,ly);"
    "    bctx.quadraticCurveTo(lxx+llen/2,ly-2.5,lxx+llen,ly);"
    "    bctx.stroke();"
    "  }"
    "  rippleTimer-=50;"
    "  if(rippleTimer<=0){"
    "    ripples.push({x:Math.random()*w, y:wy+10+Math.random()*(h-wy-24), r:2, a:.5});"
    "    rippleTimer=1400+Math.random()*1600;"
    "  }"
    "  for(var ri2=ripples.length-1;ri2>=0;ri2--){"
    "    var rp=ripples[ri2];"
    "    rp.r+=.5; rp.a-=.008;"
    "    if(rp.a<=0){ ripples.splice(ri2,1); continue; }"
    "    bctx.strokeStyle='rgba(255,255,255,'+rp.a.toFixed(3)+')';"
    "    bctx.lineWidth=1;"
    "    bctx.beginPath();"
    "    bctx.ellipse(rp.x,rp.y,rp.r,rp.r*.32,0,0,6.29);"
    "    bctx.stroke();"
    "  }"
    "  /* 飞鸟 */"
    "  birdTimer-=50;"
    "  if(birdTimer<=0){ spawnBirds(); birdTimer=16000+Math.random()*18000; }"
    "  for(var bi=birds.length-1;bi>=0;bi--){"
    "    var b=birds[bi];"
    "    b.x-=b.sp;"
    "    if(b.x<-60){ birds.splice(bi,1); continue; }"
    "    drawBird(b.x,b.y+Math.sin(t/400+b.k)*3,Math.sin(t/130+b.k));"
    "  }"
    "  /* 花瓣飘落 */"
    "  for(var pi=0;pi<petals.length;pi++){"
    "    var p=petals[pi];"
    "    p.y+=p.sp; p.rot+=p.rs;"
    "    var px=p.x+Math.sin(t/900+p.ph)*p.sw;"
    "    if(p.y>h+12){ p.y=-12; p.x=Math.random()*w; }"
    "    if(px<-20||px>w+20){ p.x=Math.random()*w; }"
    "    drawPetal(px,p.y,p.s,p.rot);"
    "  }"
    "  /* 芦苇前景（右下，随风摆） */"
    "  for(var ri3=0;ri3<reeds.length;ri3++) drawReed(reeds[ri3],t);"
    "}"
    "setInterval(drawPoem,50);"
    "drawPoem();"
    "</script>"
    "</body>"
    "</html>";
;



/* ---- 音乐库文件列表（动态扫描 ~/music/） ---- */
#include <vector>
#include <sys/stat.h>
struct music_entry { std::string name; double size_mb; };
static std::vector<music_entry> g_music_files;
static pthread_mutex_t g_music_list_mu = PTHREAD_MUTEX_INITIALIZER; /* 列表：web 线程写/渲染线程读 */

static void music_scan_dir(void)
{
    std::vector<music_entry> files;
    const char *dir_path = "/home/epiano-sim/music";
    DIR *dp = opendir(dir_path);
    if (!dp) return;
    struct dirent *e;
    while ((e = readdir(dp)) != NULL) {
        std::string fn = e->d_name;
        int len = fn.length();
        bool audio = false;
        if (len > 5 && fn.substr(len - 5) == ".flac") audio = true;
        if (len > 4 && (fn.substr(len - 4) == ".mp3" || fn.substr(len - 4) == ".ogg")) audio = true;
        if (!audio) continue;
        struct stat st;
        std::string full = std::string(dir_path) + "/" + fn;
        if (stat(full.c_str(), &st) != 0) continue;
        music_entry m;
        m.name = fn;
        m.size_mb = (double)st.st_size / 1048576.0;
        files.push_back(m);
    }
    closedir(dp);
    pthread_mutex_lock(&g_music_list_mu);
    g_music_files.swap(files);
    pthread_mutex_unlock(&g_music_list_mu);
}

/* ---- 音乐文件路径（Web 可动态修改） ---- */
static char g_music_path[512] = "/home/epiano-sim/music";

/* ---- UDP 服务发现：客户端广播 EPIANO_DISCOVER，本机应答 EPIANO_HERE ---- */
#ifdef __linux__
static void *discover_thread(void *)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return nullptr;
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof on);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(8089);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (sockaddr *)&addr, sizeof addr) != 0) { close(fd); return nullptr; }
    char buf[64];
    sockaddr_in peer{};
    socklen_t plen = sizeof peer;
    while (true) {
        ssize_t n = recvfrom(fd, buf, sizeof buf, 0, (sockaddr *)&peer, &plen);
        if (n <= 0) continue;
        if (strncmp(buf, "EPIANO_DISCOVER", 15) == 0) {
            const char *resp = "EPIANO_HERE";
            sendto(fd, resp, strlen(resp), 0, (sockaddr *)&peer, plen);
        }
    }
    return nullptr;
}
#endif

/* ================= 设置持久化（settings.json） =================
 * 音量 / 音效 / 输出选择 / 播放模式四项重启后不丢。
 *   改动处只做 settings_touch() 置脏（渲染线程的音量到达目标、编码器步进、各 API）；
 *   状态线程每 500ms 看一眼，脏了且距上次落盘 ≥2s 才整文件重写（tmp+rename 原子替换），
 *   连续拖动滑块也只落最终值——文件里始终是"已生效"的值（g_status 中的音量、g_fx_cur）。
 *   启动时读回（须在 fx_init 之后：init 会清 g_fx_req）；缺失/损坏/越界一律回默认。 */
static volatile int g_set_dirty = 0;
static volatile int g_set_since = 0;   /* 距上次"改动"的循环数（每循环 500ms）；改动时清零 */

static const char *settings_path(void)
{
#ifdef __linux__
    return "/home/epiano-sim/epiano/settings.json";   /* 与程序同目录，随项目一起备份 */
#else
    /* Windows 模拟器写到程序目录（与 epiano_status.json 同模式）。
     * 曾试写 %LOCALAPPDATA%\Temp：同一进程写相对路径正常、写该绝对路径却
     * fopen errno=13（探针进程同路径可写），原因未深究——模拟器仅用于功能自测 */
    return "epiano_settings.json";
#endif
}

static void settings_touch(void) { g_set_since = 0; g_set_dirty = 1; }   /* 先清计数再置脏：读者见脏时计数必已归零 */

static void settings_save(void)   /* 仅状态线程调用（它负责清脏标记） */
{
    char tmp[600];
    snprintf(tmp, sizeof tmp, "%s.tmp", settings_path());
    pthread_mutex_lock(&g_status_mu);
    int vol = g_status.volume, fx = g_status.fx;
    pthread_mutex_unlock(&g_status_mu);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    fprintf(f, "{\"volume\":%d,\"fx\":%d,\"out_sel\":%d,\"mode\":%d}\n",
            vol, fx, (int)g_out_sel, (int)g_music_mode);
    fclose(f);
#ifndef __linux__
    remove(settings_path());       /* Windows 的 rename 不能覆盖已存在文件 */
#endif
    rename(tmp, settings_path());
}

static int settings_get_int(const char *s, const char *key, int def)
{
    /* sscanf 的字面量从串首逐字符匹配而非搜索：先 strstr 定位键，再解析其后的数字 */
    char pat[48];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *p = strstr(s, pat);
    int v;
    if (!p) return def;
    return (sscanf(p + strlen(pat), "%d", &v) == 1) ? v : def;
}

static void settings_load(void)
{
    FILE *f = fopen(settings_path(), "rb");
    if (!f) return;                       /* 首次启动没有文件：全部默认 */
    char buf[256] = "";
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    int v = settings_get_int(buf, "volume", -1);
    if (v >= 0 && v <= 200) g_web_volume = (int32_t)v * 256 / 100;  /* 渲染线程平滑走到目标 */
    v = settings_get_int(buf, "fx", -1);
    if (v >= 0 && v < FX_PRESET_N) g_fx_req = v;
    v = settings_get_int(buf, "out_sel", -1);
    if (v == 0 || v == 1) g_out_sel = v;
    v = settings_get_int(buf, "mode", -1);
    if (v >= 0 && v <= 3) g_music_mode = v;
}

static void *web_thread(void *arg)
{
    (void)arg;
    using namespace httplib;
    Server &svr = g_svr;

    /* ---- 页面路由（禁缓存：前端迭代频繁，浏览器旧缓存会导致协议不匹配） ---- */
    svr.Get("/", [](const Request &, Response &res) {
        res.set_content(page_home, "text/html; charset=utf-8");
        res.set_header("Cache-Control", "no-store");
    });
    svr.Get("/piano", [](const Request &, Response &res) {
        res.set_content(page_piano, "text/html; charset=utf-8");
        res.set_header("Cache-Control", "no-store");
    });
    svr.Get("/player", [](const Request &, Response &res) {
        res.set_content(page_player, "text/html; charset=utf-8");
        res.set_header("Cache-Control", "no-store");
    });

    /* ---- 音乐库列表 API（动态扫描 ~/music/ 目录） ---- */
    svr.Get("/api/music/list", [](const Request &, Response &res) {
        music_scan_dir();
        pthread_mutex_lock(&g_music_list_mu);
        std::string j = "{\"files\":[";
        bool first = true;
        for (const auto &e : g_music_files) {
            if (!first) j += ",";
            first = false;
            j += "{\"name\":\"" + e.name + "\",\"size_mb\":" + std::to_string(e.size_mb) + "}";
        }
        pthread_mutex_unlock(&g_music_list_mu);
        j += "]}";
        res.set_content(j, "application/json");
    });

    /* ---- 音频流端点：供局域网/手机客户端在线播放（支持 HTTP Range 拖动） ---- */
    svr.Get("/api/stream", [](const Request &req, Response &res) {
        if (!req.has_param("file")) { res.status = 400; return; }
        std::string fn = req.get_param_value("file");
        if (fn.empty() || fn.find('/') != std::string::npos ||
            fn.find('\\') != std::string::npos || fn.find("..") != std::string::npos) {
            res.status = 400; return;
        }
        std::string path = std::string("/home/epiano-sim/music/") + fn;
        struct stat st;
        if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) { res.status = 404; return; }
        std::string ct = "application/octet-stream";
        if (fn.size() > 5 && fn.substr(fn.size() - 5) == ".flac") ct = "audio/flac";
        else if (fn.size() > 4 && fn.substr(fn.size() - 4) == ".mp3") ct = "audio/mpeg";
        else if (fn.size() > 4 && fn.substr(fn.size() - 4) == ".ogg") ct = "audio/ogg";
        size_t total = (size_t)st.st_size;
        /* provider 可能在工作线程回调：每段独立 fopen/fclose，不跨线程共享 FILE*；
         * 客户端带 Range 头时 httplib 会按 (offset,length) 分段调用，自动回 206 */
        res.set_header("Accept-Ranges", "bytes");
        res.set_content_provider(
            total, ct,
            [path](size_t offset, size_t length, DataSink &sink) -> bool {
                FILE *fp = fopen(path.c_str(), "rb");
                if (!fp) return false;
                fseek(fp, (long)offset, SEEK_SET);
                std::vector<char> buf(65536);
                size_t sent = 0;
                while (sent < length) {
                    size_t want = length - sent > buf.size() ? buf.size() : length - sent;
                    size_t got = fread(buf.data(), 1, want, fp);
                    if (got == 0) break;
                    if (!sink.write(buf.data(), got)) { fclose(fp); return false; }
                    sent += got;
                }
                fclose(fp);
                return true;
            });
    });


    svr.Get("/api/status", [](const Request &, Response &res) {
        status_t s = status_copy();
        char j[1024];   /* 歌名最长 255 字节，加上各字段后 512 已不够余量 */
        snprintf(j, sizeof j,
            "{\"wave\":\"%s\",\"voices\":%d,\"volume\":%d,\"cpu_percent\":%.1f,"
            "\"latency_ms\":%.2f,\"xruns\":%d,\"song\":%d,\"song_name\":\"%s\","
            "\"progress_ms\":%d,\"duration_ms\":%d,\"paused\":%d,"
            "\"music\":%d,\"music_pos\":%d,\"music_dur\":%d,"
            "\"music_fn\":\"%s\",\"music_mode\":%d,\"fx\":%d,\"out\":\"%s\",\"out_sel\":%d}",
            s.wave, s.voices, s.volume, s.cpu_percent, s.latency_ms, s.xruns,
            s.song, s.song_name, s.progress_ms, s.duration_ms, s.paused,
            s.music, s.music_pos, s.music_dur, g_music_fn, g_music_mode, s.fx,
            s.out_bt ? "bt" : "usb", s.out_sel);
        res.set_content(j, "application/json");
    });
    svr.Get("/api/note", [](const Request &req, Response &res) {
        printf("[note] handler hit, has_n=%d\n", (int)req.has_param("n"));
        if (req.has_param("n")) {
            int n = atoi(req.get_param_value("n").c_str());
            int on = req.has_param("on") ? atoi(req.get_param_value("on").c_str()) : 1;
            if (n == 0) {
                /* 约定 note=0 = 全部释放：走环形缓冲交给渲染线程执行，
                 * 禁止在 Web 线程直调合成器（与渲染线程竞争 g_pool） */
                rb_push(&g_rb, 0, 0);
            } else if (n >= 0 && n <= 127) {
                rb_push(&g_rb, (uint8_t)n, (uint8_t)on);
            }
        }
        res.set_content("ok", "text/plain");
    });
    svr.Post("/api/wave", [](const Request &, Response &res) {
        wave_advance();
        res.set_content("ok", "text/plain");
    });
    /* 音量设置：GET/POST 均支持（网页滑块为 GET，脚本与第三方可 POST），
     * 量程 0~200%（200% = 2.0 倍，与编码器量程一致） */
    auto volume_handler = [](const Request &req, Response &res) {
        if (req.has_param("v")) {
            int v = atoi(req.get_param_value("v").c_str());
            if (v < 0)   v = 0;
            if (v > 200) v = 200;
            g_web_volume = (int32_t)v * 256 / 100;
        }
        res.set_content("ok", "text/plain");
    };
    svr.Get("/api/volume", volume_handler);
    svr.Post("/api/volume", volume_handler);
    /* 音效预置：set=n 选择（0 = 关闭），不带参数时返回当前预置与名称表。
     * GET/POST 均支持；切换请求由渲染线程在下一音频块边界消费并交叉渐变 */
    auto fx_handler = [](const Request &req, Response &res) {
        if (req.has_param("set")) {
            int n = atoi(req.get_param_value("set").c_str());
            if (n < 0) n = 0;
            if (n >= FX_PRESET_N) n = FX_PRESET_N - 1;
            g_fx_req = n;
            settings_touch();
        }
        std::string names;
        for (int i = 0; i < FX_PRESET_N; i++) {
            if (i) names += ',';
            names += '\"';
            names += g_fx_presets[i].name;
            names += '\"';
        }
        char j[256];
        snprintf(j, sizeof j, "{\"ok\":1,\"cur\":%d,\"names\":[%s]}",
                 g_fx_req, names.c_str());
        res.set_content(j, "application/json");
    };
    svr.Get("/api/fx", fx_handler);
    svr.Post("/api/fx", fx_handler);
    /* 示范曲控制：on=1 播放曲目 i（默认 0），on=0 停止，on=2 暂停/恢复切换。
     * 走环形缓冲 note=255/252 命令，由渲染线程执行音序器 */
    svr.Post("/api/song", [](const Request &req, Response &res) {
        int on = req.has_param("on") ? atoi(req.get_param_value("on").c_str()) : 1;
        int i  = req.has_param("i")  ? atoi(req.get_param_value("i").c_str()) : 0;
        if (i < 0 || i >= SONG_COUNT) i = 0;
        if (on == 2) {
            /* 暂停/恢复切换：按当前状态发目标值（paused=1 发恢复 0，反之发暂停 1） */
            status_t s = status_copy();
            rb_push(&g_rb, 252, (uint8_t)(s.paused ? 0 : 1));
        }
        else
            rb_push(&g_rb, 255, (uint8_t)(on ? (i + 1) : 0));
        res.set_content("ok", "text/plain");
    });
    /* 跳播：t = 目标秒数。播放中立即跳；暂停中改位置；未播放等效从此处起播 */
    svr.Post("/api/song/seek", [](const Request &req, Response &res) {
        if (req.has_param("t")) {
            double t = atof(req.get_param_value("t").c_str());
            if (t < 0.0) t = 0.0;
            g_song_seek_ms = (int32_t)(t * 1000.0);
        }
        res.set_content("ok", "text/plain");
    });
    /* 乐谱数据：把编译进固件的示范曲事件流重建为绝对时间音符列表，
     * 供网页 piano roll 渲染（事件 0.1ms 单位 → 前端除以 10000 得秒）。
     * 每曲 JSON 进程内缓存一次（曲谱数据静态不变） */
    svr.Get("/api/score", [](const Request &req, Response &res) {
        static std::string cache[SONG_COUNT];
        int i = req.has_param("i") ? atoi(req.get_param_value("i").c_str()) : 0;
        if (i < 0 || i >= SONG_COUNT) i = 0;
        if (cache[i].empty()) {
            const song_ev_t *ev = g_songs[i].ev;
            int len = g_songs[i].len;
            int64_t acc = 0;                       /* 绝对时间（0.1ms 单位） */
            bool pend_open[128] = { false };
            int64_t pend_start[128] = { 0 };
            std::string j = "{\"name\":\"" + std::string(g_songs[i].name)
                          + "\",\"rate\":10000,\"notes\":[";
            bool first = true;
            for (int k = 0; k < len; k++) {
                acc += ev[k].d;
                if (ev[k].on == 1) {               /* 同音重触发：先闭合旧音 */
                    if (pend_open[ev[k].n]) {
                        j += (first ? "" : ",");
                        first = false;
                        j += "{\"t\":" + std::to_string(pend_start[ev[k].n])
                           + ",\"n\":" + std::to_string(ev[k].n)
                           + ",\"d\":" + std::to_string(acc - pend_start[ev[k].n]) + "}";
                        pend_open[ev[k].n] = false;
                    }
                    pend_open[ev[k].n] = true;
                    pend_start[ev[k].n] = acc;
                } else if (ev[k].on == 0 && pend_open[ev[k].n]) {
                    j += (first ? "" : ",");
                    first = false;
                    j += "{\"t\":" + std::to_string(pend_start[ev[k].n])
                       + ",\"n\":" + std::to_string(ev[k].n)
                       + ",\"d\":" + std::to_string(acc - pend_start[ev[k].n]) + "}";
                    pend_open[ev[k].n] = false;
                }
            }
            for (int m = 0; m < 128; m++) {        /* 尾部未闭合音：闭于最后时刻 */
                if (pend_open[m]) {
                    j += (first ? "" : ",");
                    first = false;
                    j += "{\"t\":" + std::to_string(pend_start[m])
                       + ",\"n\":" + std::to_string(m)
                       + ",\"d\":" + std::to_string(acc - pend_start[m]) + "}";
                }
            }
            j += "]}";
            cache[i] = j;
        }
        res.set_content(cache[i], "application/json");
    });
#ifdef __linux__
    /* bt_get_connected 见全局定义区：查询已连接的 A2DP 蓝牙音频设备 */
#endif
    /* 音频输出选择：dev=usb → USB 声卡（asound.conf default）
     *               dev=bt  → 已连接蓝牙耳机（bluealsa A2DP）
     *               无参数  → 查询当前输出与蓝牙连接状态
     * 切换由渲染线程在下一音频帧生效；耳机断连自动回退 default */
    svr.Get("/api/audio-out", [](const Request &req, Response &res) {
        std::string dev = req.has_param("dev") ? req.get_param_value("dev") : "";
        char cur[128];
        audio_query_output(cur, sizeof cur);
        bool curIsBt = (strcmp(cur, "default") != 0);
        char mac[32] = "", name[96] = "";
        bool btUp = false;
#ifdef __linux__
        btUp = bt_get_connected(mac, sizeof mac, name, sizeof name);
#endif
        if (dev == "usb") {
            g_out_sel = 0;
            audio_request_output("default");
            settings_touch();
            res.set_content("{\"ok\":1,\"out\":\"usb\"}", "application/json");
            return;
        }
        if (dev == "bt") {
            if (!btUp) {
                res.set_content("{\"ok\":0,\"err\":\"未检测到已连接的蓝牙耳机\"}",
                                "application/json");
                return;
            }
#ifdef __linux__
            bt_request_output(mac);
#endif
            settings_touch();
            char j[192];
            snprintf(j, sizeof j, "{\"ok\":1,\"out\":\"bt\",\"name\":\"%s\"}", name);
            res.set_content(j, "application/json");
            return;
        }
        char j[320];
        snprintf(j, sizeof j,
            "{\"ok\":1,\"out\":\"%s\",\"sel\":%d,\"bt\":%d,\"mac\":\"%s\",\"name\":\"%s\"}",
            curIsBt ? "bt" : "usb", (int)g_out_sel, btUp ? 1 : 0, mac, name);
        res.set_content(j, "application/json");
    });
    /* 蓝牙设备管理（网页“声音输出”面板）：
     *   do=list（默认）设备表与输出状态
     *   do=scan              发现附近设备约 10 秒（异步，立即返回）
     *   do=pair&mac=         配对 + 信任 + 连接（耳机连上后由监视线程自动切换输出）
     *   do=connect&mac=  do=disconnect&mac=  do=remove&mac=（取消配对） */
    svr.Get("/api/bt", [](const Request &req, Response &res) {
        std::string act = req.has_param("do") ? req.get_param_value("do") : "list";
        std::string mac = req.has_param("mac") ? req.get_param_value("mac") : "";
        auto reply = [&](bool ok, const std::string &msg) {
            res.set_content(std::string("{\"ok\":") + (ok ? "1" : "0") + ",\"" +
                            (ok ? "msg" : "err") + "\":\"" + json_esc(msg) + "\"}",
                            "application/json");
        };
        if (act == "list") {
            res.set_content(bt_list_json(), "application/json");
            return;
        }
        if (act == "scan") {
            if (!g_bt_scanning) {
                g_bt_scanning = 1;
                pthread_t th;
                pthread_attr_t at;
                pthread_attr_init(&at);
                pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
                if (pthread_create(&th, &at, bt_scan_thread, NULL) != 0) g_bt_scanning = 0;
                pthread_attr_destroy(&at);
            }
            reply(true, "正在扫描附近设备");
            return;
        }
        if (!bt_mac_ok(mac)) { reply(false, "设备地址无效"); return; }
        if (act == "pair") {
            /* 耳机需处于配对模式；以配对后的实际状态判定成败，不依赖提示文字 */
            bt_run(("timeout 25 bluetoothctl pair " + mac + " >/dev/null 2>&1").c_str());
            if (!bt_state(mac, "Paired")) {
                reply(false, "配对失败：请让耳机进入配对模式（指示灯快闪）后重试");
                return;
            }
            bt_run(("bluetoothctl trust " + mac + " >/dev/null 2>&1").c_str());
        }
        if (act == "pair" || act == "connect") {
            bt_run(("timeout 20 bluetoothctl connect " + mac + " >/dev/null 2>&1").c_str());
            if (!bt_state(mac, "Connected")) {
                reply(false, act == "pair" ? "已配对，但连接失败：请点“连接”重试"
                                           : "连接失败：请确认耳机已开机并在有效范围内");
                return;
            }
            reply(true, act == "pair" ? "配对并连接成功" : "连接成功");
            return;
        }
        if (act == "disconnect") {
            bt_run(("bluetoothctl disconnect " + mac + " >/dev/null 2>&1").c_str());
            reply(true, "已断开");
            return;
        }
        if (act == "remove") {
            /* 取消配对；若它正是选用的输出设备，输出选择改回音箱 */
            char cur[128];
            audio_query_output(cur, sizeof cur);
            if (strstr(cur, mac.c_str())) {
                g_out_sel = 0;
                audio_request_output("default");
            }
            bt_run(("bluetoothctl remove " + mac + " >/dev/null 2>&1").c_str());
            reply(true, "已取消配对");
            return;
        }
        reply(false, "未知操作");
    });
    /* 音乐文件播放器：file=文件名 + on=1 播放 / on=2 暂停切换 / on=0 停止 */
    svr.Post("/api/music", [](const Request &req, Response &res) {
        if (req.has_param("file")) {
            std::string fn = req.get_param_value("file");
            /* 只接受纯文件名，防路径穿越 */
            if (!fn.empty() && fn.find('/') == std::string::npos
                && fn.find('\\') == std::string::npos && fn.find("..") == std::string::npos) {
                snprintf(g_music_path, sizeof g_music_path,
                         "/home/epiano-sim/music/%s", fn.c_str());
                snprintf(g_music_fn, sizeof g_music_fn, "%s", fn.c_str());
            }
        }
        if (req.has_param("on")) {
            std::string on = req.get_param_value("on");
            if      (on == "1") g_music_cmd = 1;   /* 播放 */
            else if (on == "2") g_music_cmd = 3;   /* 暂停切换 */
            else if (on == "0") g_music_cmd = 2;   /* 停止 */
        } else {
            std::string act = req.has_param("act") ? req.get_param_value("act") : "toggle";
            if (act == "play")      g_music_cmd = 1;
            else if (act == "stop") g_music_cmd = 2;
            else                     g_music_cmd = 3;
        }
        res.set_content("ok", "text/plain");
    });
    /* 播放模式：0 列表循环 1 顺序 2 随机 3 单曲循环 */
    svr.Post("/api/music/mode", [](const Request &req, Response &res) {
        if (req.has_param("m")) {
            int m = atoi(req.get_param_value("m").c_str());
            if (m >= 0 && m <= 3) { g_music_mode = m; settings_touch(); }
        }
        res.set_content("ok", "text/plain");
    });
    svr.Post("/api/music/seek", [](const Request &req, Response &res) {
        if (req.has_param("t")) {
            double t = atof(req.get_param_value("t").c_str());
            if (t < 0.0) t = 0.0;
            g_music_seek_ms = (int32_t)(t * 1000.0);
        }
        res.set_content("ok", "text/plain");
    });
    /* 曲目列表（前端歌单渲染用） */
    svr.Get("/api/songs", [](const Request &, Response &res) {
        std::string j = "{\"songs\":[";
        for (int k = 0; k < SONG_COUNT; k++) {
            char buf[96];
            snprintf(buf, sizeof buf, "%s{\"i\":%d,\"name\":\"%s\"}",
                     k ? "," : "", k, g_songs[k].name);
            j += buf;
        }
        j += "]}";
        res.set_content(j, "application/json");
    });

    if (!svr.bind_to_port("0.0.0.0", 8080)) {
        fprintf(stderr,
            "\n==============================================================\n"
            "[web] !! 端口 8080 被占用：极可能已有一个旧的 ePiano 实例在运行，\n"
            "[web] !! 你在浏览器里连到并听到的是那个旧实例（旧代码/旧音色）！\n"
            "[web] !! 请先运行 stop_epiano.bat 结束全部实例，再重新启动。\n"
            "==============================================================\n");
        printf("[web] bind failed - another instance is likely running\n");
        return 0;
    }
    printf("[web] http://0.0.0.0:8080\n");
    svr.listen_after_bind();   /* 阻塞服务；main 退出前 g_svr.stop() 解除 */
    return 0;
}

/* ================= 状态线程 ================= */
static void *status_thread(void *arg)
{
    (void)arg;
    while (g_running) {
        /* voices / latency 由渲染线程逐块发布（不允许跨线程直调合成器） */
        status_publish();
        /* 音量/音效的状态快照由渲染线程每秒发布一次；touch 时 g_set_since 清零，
         * 保证"改动后至少 2 秒才落盘"——快照必已刷新，存到的不会是变化途中的旧值 */
        if (g_set_dirty && g_set_since >= 4) {
            g_set_dirty = 0;   /* 先清再存：保存期间到来的新 touch 不会丢，下轮再存 */
            settings_save();
            g_set_since = 0;
        } else {
            g_set_since++;
        }
        struct timespec ts = { 0, 500 * 1000 * 1000 };
        nanosleep(&ts, 0);
    }
    return 0;
}

/* ================= 工具 ================= */
static double now_ms(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}
static long cpu_usage_ms(void)
{
#ifdef __linux__
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return -1;
    return ru.ru_utime.tv_sec * 1000 + ru.ru_utime.tv_usec / 1000
         + ru.ru_stime.tv_sec * 1000 + ru.ru_stime.tv_usec / 1000;
#else
    /* Windows：GetProcessTimes 返回 FILETIME（100ns 单位），换算为毫秒。
     * 返回 -1 会让 update_stats 跳过整块状态发布（voices/volume 永不更新） */
    FILETIME c, e, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return -1;
    ULONGLONG kr = ((ULONGLONG)k.dwHighDateTime << 32) | k.dwLowDateTime;
    ULONGLONG ur = ((ULONGLONG)u.dwHighDateTime << 32) | u.dwLowDateTime;
    return (long)((kr + ur) / 10000);
#endif
}

/* ================= 示范曲音序器 ================= */
/* 仅渲染线程触碰（启停/暂停经环形缓冲 note=255/252 命令，无锁）。
 * 时间推进单位 0.1ms：块时长 5.33ms 累加，到达事件 delta 即执行。
 * note=255 命令编码：on=0 停止；on=k+1 播放曲目 k。
 * note=252 命令编码：on=1 暂停；on=0 恢复。
 * 跳播（seek）走独立原子变量 g_song_seek_ms：Web 线程单写、渲染线程消费。 */
static int      g_song_cur = 0;    /* 当前曲目号（0..SONG_COUNT-1） */
static int      g_song_idx = -1;   /* -1 = 未播放，否则为下一事件下标 */
static uint32_t g_song_acc10 = 0;  /* 距下一事件已累计的 0.1ms 数 */
static int      g_song_paused = 0; /* 暂停中（时间不推进，已响音已释放） */
static uint32_t g_song_actual_rate = SAMPLE_RATE; /* 音频设备实际协商采样率（main 里初始化后由渲染线程更新） */

/* 每曲的事件累计时间表（0.1ms 单位，启动时构建，只读）：
 * prefix[i] = 第 i 个事件发生的时刻，供进度显示与跳播二分定位 */
static uint32_t *g_song_prefix[8];

static void song_build_prefix(void)
{
    for (int s = 0; s < SONG_COUNT && s < 8; s++) {
        int len = g_songs[s].len;
        g_song_prefix[s] = (uint32_t *)malloc(sizeof(uint32_t) * (len + 1));
        if (!g_song_prefix[s]) continue;
        uint32_t acc = 0;
        for (int i = 0; i < len; i++) {
            acc += g_songs[s].ev[i].d;
            g_song_prefix[s][i] = acc;
        }
    }
}

static void song_tick(void)
{
    /* 跳播请求：播放中立即跳；暂停中改位置；未播放时等效"从此处起播" */
    if (g_song_seek_ms >= 0) {
        int32_t t = g_song_seek_ms;
        g_song_seek_ms = -1;
        if (g_song_cur < SONG_COUNT && g_songs[g_song_cur].len > 0 &&
            g_song_prefix[g_song_cur]) {
            uint32_t *pf = g_song_prefix[g_song_cur];
            int len = g_songs[g_song_cur].len;
            uint32_t target = (uint32_t)t * 10;        /* ms -> 0.1ms */
            synth_all_off();                           /* 清掉跳转前的悬挂余音 */
            int lo = 0, hi = len - 1, i = len;         /* 二分：首个累计>=target */
            while (lo <= hi) {
                int mid = (lo + hi) / 2;
                if (pf[mid] >= target) { i = mid; hi = mid - 1; }
                else lo = mid + 1;
            }
            if (i >= len) { g_song_idx = -1; }         /* 跳过结尾：结束 */
            else { g_song_idx = i; g_song_acc10 = 0; }
        }
    }
    if (g_song_idx < 0 || g_song_paused) return;
    const song_ev_t *ev = g_songs[g_song_cur].ev;
    int len = g_songs[g_song_cur].len;
    g_song_acc10 += (uint32_t)(AUDIO_FRAMES * 10000ULL / g_song_actual_rate);
    while (g_song_idx < len && g_song_acc10 >= ev[g_song_idx].d) {
        g_song_acc10 -= ev[g_song_idx].d;
        const song_ev_t *e = &ev[g_song_idx++];
        if      (e->on == 1) synth_note_on(e->n, 100, wave_get());
        else if (e->on == 0) synth_note_off(e->n);
    }
    if (g_song_idx >= len) {               /* 播完自动结束 */
        g_song_idx = -1;
        g_song_acc10 = 0;
    }
}

/* ================= 渲染引擎线程 ================= */
/* 渲染一块：消费音符/音量事件 + 合成 256 帧（各音频后端共用） */
#ifdef __linux__
/* FLAC 解码回调：转 s16 交织写入待播队列；源采样率异于输出时线性插值重采样 */
static int32_t g_flac_last_L = 0, g_flac_last_R = 0;   /* 上一帧最后一个样本：跨帧插值用 */
static FLAC__StreamDecoderWriteStatus flac_write_cb(
    const FLAC__StreamDecoder *dec, const FLAC__Frame *frame,
    const FLAC__int32 *const buffer[], void *client)
{
    (void)dec; (void)client;
    uint32_t bs = frame->header.blocksize;
    uint32_t ch = frame->header.channels;
    int bps = frame->header.bits_per_sample;
    int shift = bps - 16;   /* 16bit=0 24bit=8 8bit=-8：统一缩放到 16bit，防截断回绕炸声 */
    double ratio = (double)g_flac_rate / (double)MUSIC_OUT_RATE;
    while (g_flac_resamp_acc < (double)bs) {
        int64_t src = (int64_t)floor(g_flac_resamp_acc);   /* 输出样本落在源帧内的位置 */
        if (src >= (int64_t)bs) break;
        double frac = g_flac_resamp_acc - (double)src;     /* 距前一个样本的小数相位 [0,1) */
        if (frac != 0.0 && src + 1 >= (int64_t)bs) break;  /* 帧末缺后一个样本：留到下一帧开头再输出 */
        int32_t L, R;
        if (src < 0) {                                      /* 落在上一帧末样本与本帧首样本之间 */
            L = g_flac_last_L; R = g_flac_last_R;
        } else {
            L = buffer[0][src];
            R = (ch > 1) ? buffer[1][src] : L;
        }
        if (frac != 0.0) {
            /* 线性插值：按小数相位在相邻两个源样本之间取值（四舍五入）。
             * 原先直接取前一个样本，相当于用随时间抖动的延时去采样，
             * 高频段有明显的粗糙调制失真 */
            int32_t nL = buffer[0][src + 1];
            int32_t nR = (ch > 1) ? buffer[1][src + 1] : nL;
            L += (int32_t)floor(frac * ((double)nL - (double)L) + 0.5);
            R += (int32_t)floor(frac * ((double)nR - (double)R) + 0.5);
        }
        if (shift >= 0) { L >>= shift; R >>= shift; }
        else            { L <<= -shift; R <<= -shift; }
        if (g_flac_pend_n + 2 > FLAC_PEND_MAX) {
            /* 队列已满：放弃本帧剩余样本，下一帧从头开始。acc 必须归零——
             * 若照常走到下面的 acc -= bs，截断帧的相位为负，下一帧将以负下标
             * 读取解码缓冲区（越界），输出垃圾样本 */
            g_flac_resamp_acc = 0;
            return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
        }
        g_flac_pend[g_flac_pend_n++] = (int16_t)L;
        g_flac_pend[g_flac_pend_n++] = (int16_t)R;
        g_flac_resamp_acc += ratio;
    }
    g_flac_last_L = buffer[0][bs - 1];
    g_flac_last_R = (ch > 1) ? buffer[1][bs - 1] : g_flac_last_L;
    g_flac_resamp_acc -= (double)bs;
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}
static void flac_error_cb(const FLAC__StreamDecoder *dec,
                          FLAC__StreamDecoderErrorStatus st, void *client)
{ (void)dec; (void)st; (void)client; /* 同步丢失等非致命问题简单忽略 */ }

static void flac_meta_cb(const FLAC__StreamDecoder *dec,
                         const FLAC__StreamMetadata *m, void *client)
{
    (void)dec; (void)client;
    if (m->type == FLAC__METADATA_TYPE_STREAMINFO) {
        g_flac_rate  = m->data.stream_info.sample_rate;
        g_flac_total = m->data.stream_info.total_samples;
        /* 换算为输出采样率域的总帧数，供进度条显示总时长 */
        if (g_flac_total > 0 && g_flac_rate > 0)
            g_music_frames = (uint32_t)((double)g_flac_total
                                        * MUSIC_OUT_RATE / (double)g_flac_rate);
    }
}

/* 打开（或重新定位到开头）FLAC 解码器 */
static char g_flac_cur_path[512] = ""; /* 当前已打开的 FLAC 文件（换歌检测） */
static void music_flac_open(void)
{
    /* 同一文件重播：仅 seek 回开头（此时元数据已处理过，seek 安全） */
    if (g_flac && strcmp(g_flac_cur_path, g_music_path) == 0) {
        FLAC__stream_decoder_seek_absolute(g_flac, 0);
        g_flac_pend_n = g_flac_pend_r = 0;
        g_flac_resamp_acc = 0;
        return;
    }
    /* 换文件或首次打开：销毁重建 decoder（init_file 只绑定一次路径） */
    if (g_flac) { FLAC__stream_decoder_delete(g_flac); g_flac = NULL; }
    if (g_mpg) { mpg123_close(g_mpg); mpg123_delete(g_mpg); g_mpg = NULL; } /* 关闭残留的 MP3 解码器 */
    g_flac = FLAC__stream_decoder_new();
    if (!g_flac) return;
    FLAC__stream_decoder_set_md5_checking(g_flac, false);
    FLAC__StreamDecoderInitStatus st = FLAC__stream_decoder_init_file(
        g_flac, g_music_path, flac_write_cb, flac_meta_cb, flac_error_cb, NULL);
    if (st != FLAC__STREAM_DECODER_INIT_STATUS_OK) {
        fprintf(stderr, "[music] FLAC open failed: %s (status=%d)\n", g_music_path, (int)st);
        FLAC__stream_decoder_delete(g_flac);
        g_flac = NULL;
        return;
    }
    snprintf(g_flac_cur_path, sizeof g_flac_cur_path, "%s", g_music_path);
    fprintf(stderr, "[music] FLAC opened: %s\n", g_music_path);
    g_flac_pend_n = g_flac_pend_r = 0;
    g_flac_resamp_acc = 0;
    /* 注意：这里不 seek_absolute——新解码器尚未读取元数据，
     * seek 会令 libFLAC 跳过元数据阶段，STREAMINFO 回调不再触发（时长拿不到） */
}
#endif

#ifdef __linux__
/* ---- MP3 解码：mpg123 直读填充队列（输出已协商 44100Hz 立体声，无需再重采样） ---- */
static void music_eof_next(void);   /* 播完选下一曲（按播放模式） */
static void music_mp3_fill(void)
{
    if (!g_mpg) return;
    while (g_flac_pend_n - g_flac_pend_r < AUDIO_FRAMES * 2) {
        size_t bytes = (size_t)(FLAC_PEND_MAX - g_flac_pend_n) * 2;   /* int16 字节数 */
        size_t done = 0;
        int err = mpg123_read(g_mpg, (unsigned char *)(g_flac_pend + g_flac_pend_n),
                              bytes, &done);
        if (err == MPG123_DONE) { music_eof_next(); return; }   /* 播完：按模式选曲 */
        if (err != MPG123_OK && err != MPG123_NEW_FORMAT) {
            fprintf(stderr, "[music] mpg123 error: %s\n", mpg123_strerror(g_mpg));
            music_eof_next(); return;
        }
        if (done == 0) { music_eof_next(); return; }            /* 无进展兜底防死循环 */
        g_flac_pend_n += (int)(done / 2);
    }
}

/* ---- 统一音乐打开（按扩展名选择解码器） ---- */
static void music_open(void)
{
    /* 新曲从单位增益起步：增益原先跨曲延续，上一首结尾很响时下一首会以 70%~95% 的
     * 音量开头、花两三秒才恢复，安静的前奏听着像被淡入 */
    g_music_gain = 256;
    g_music_gain_new = 1;
    const char *ext = strrchr(g_music_path, '.');
    if (ext && strcasecmp(ext, ".mp3") == 0) {
        g_music_fmt = 1;
        if (g_mpg) { mpg123_close(g_mpg); mpg123_delete(g_mpg); g_mpg = NULL; }
        g_mpg = mpg123_new(NULL, NULL);
        if (!g_mpg) { g_music_on = 0; return; }
        if (mpg123_open(g_mpg, g_music_path) != MPG123_OK) {
            fprintf(stderr, "[music] MP3 open failed: %s (%s)\n",
                    g_music_path, mpg123_strerror(g_mpg));
            mpg123_delete(g_mpg); g_mpg = NULL; g_music_on = 0; return;
        }
        long rate = 0; int ch = 0, enc = 0;
        mpg123_getformat(g_mpg, &rate, &ch, &enc);
        /* 输出统一协商为 44100Hz 立体声 s16：mpg123 内部做高质量重采样与声道转换 */
        mpg123_format_none(g_mpg);
        mpg123_format(g_mpg, MUSIC_OUT_RATE, MPG123_STEREO, MPG123_ENC_SIGNED_16);
        off_t len = mpg123_length(g_mpg);   /* 精确总样本数（每声道，VBR 亦准确） */
        g_music_frames = (uint32_t)(len > 0 ? len : 0);
        g_flac_rate = (int)rate;
        g_flac_pend_n = g_flac_pend_r = 0;
        g_flac_resamp_acc = 0;
        g_music_frame_pos = 0;
        fprintf(stderr, "[music] MP3 opened: %s (%ldHz %dch, total=%us)\n",
                g_music_path, rate, ch, (unsigned)(g_music_frames / MUSIC_OUT_RATE));
        return;
    }
    /* FLAC */
    g_music_fmt = 0;
    /* 仅换歌时清总帧数：同文件重播走 seek 路径，STREAMINFO 不会重新回调 */
    if (strcmp(g_music_path, g_flac_cur_path) != 0) g_music_frames = 0;
    music_flac_open();
}

/* ---- 一曲播完：按播放模式选择下一曲 ---- */
static void music_eof_next(void)
{
    if (g_music_mode == 3) {   /* 单曲循环：重开当前文件 */
        g_music_frame_pos = 0;
        music_open();
        return;
    }
    pthread_mutex_lock(&g_music_list_mu);
    int n = (int)g_music_files.size();
    int idx = 0, next = -1;
    std::string next_name;
    for (int k = 0; k < n; k++)
        if (g_music_files[k].name == g_music_fn) { idx = k; break; }
    if (n > 0) {
        if      (g_music_mode == 1) {                       /* 顺序播放：到列表尾停止 */
            if (idx + 1 >= n) { pthread_mutex_unlock(&g_music_list_mu); g_music_on = 0; return; }
            next = idx + 1;
        } else if (g_music_mode == 2) {                     /* 随机播放：避免连播同一首 */
            next = (n > 1) ? (int)(rand() % (unsigned)(n - 1)) : 0;
            if (next >= idx) next++;
        } else next = (idx + 1) % n;                        /* 列表循环 */
        if (next >= 0) next_name = g_music_files[next].name;
    }
    pthread_mutex_unlock(&g_music_list_mu);
    if (next_name.empty()) {   /* 列表为空或找不到当前曲：停止 */
        g_music_on = 0;
        return;
    }
    snprintf(g_music_path, sizeof g_music_path,
             "/home/epiano-sim/music/%s", next_name.c_str());
    snprintf(g_music_fn, sizeof g_music_fn, "%s", next_name.c_str());
    g_music_frame_pos = 0;
    fprintf(stderr, "[music] auto-next: %s\n", g_music_fn);
    music_open();
}

/* ---- 统一音乐定位（毫秒） ---- */
static void music_seek_ms(int32_t t)
{
    if (t < 0) t = 0;
    if (g_music_fmt == 1) {
        /* MP3: mpg123 精确样本定位（毫秒换算输出帧号） */
        if (!g_mpg) return;
        off_t target = (off_t)((int64_t)t * MUSIC_OUT_RATE / 1000);
        if (g_music_frames > 0 && target >= (off_t)g_music_frames)
            target = (off_t)g_music_frames - 1;
        if (target < 0) target = 0;
        if (mpg123_seek(g_mpg, target, SEEK_SET) >= 0)
            g_music_frame_pos = (uint32_t)target;
        g_flac_pend_n = g_flac_pend_r = 0;
        g_flac_resamp_acc = 0;
    } else {
        double out_frame = (double)t * MUSIC_OUT_RATE / 1000.0;
        double src_frame = out_frame * (double)g_flac_rate / (double)MUSIC_OUT_RATE;
        if (g_flac) FLAC__stream_decoder_seek_absolute(g_flac, (uint64_t)src_frame);
        g_music_frame_pos = (uint32_t)((int64_t)t * MUSIC_OUT_RATE / 1000);
    }
    g_flac_pend_n = g_flac_pend_r = 0;
    g_flac_resamp_acc = 0;
    g_music_blk_n = g_music_blk_i = 0;
}
#endif

/* ---- 电源纹波陷波（RBJ biquad） ----
 * USB 电源的低频纹波（50Hz 工频及其二次谐波 100Hz）会耦合进 DAC 输出，
 * 表现为持续的低频嗡嗡声。这两个频点落在音频带内不能低通滤除，
 * 改用各一节窄带陷波（Q=16，带宽约 ±3Hz）精确挖除，音乐低频不受影响。 */
typedef struct {
    float b0, b1, b2, a1, a2;
    float x1, x2, y1, y2;
} notch_t;
static void notch_init(notch_t *n, float f0, float fs, float Q)
{
    float w0 = 6.2831853f * f0 / fs;
    float s = sinf(w0), c = cosf(w0);
    float alpha = s / (2.0f * Q);
    float norm = 1.0f / (1.0f + alpha);
    n->b0 = norm;
    n->b1 = -2.0f * c * norm;
    n->b2 = n->b0;
    n->a1 = n->b1;
    n->a2 = (1.0f - alpha) * norm;
    n->x1 = n->x2 = n->y1 = n->y2 = 0.0f;
}
static inline float notch_run(notch_t *n, float x)
{
    float y = n->b0 * x + n->b1 * n->x1 + n->b2 * n->x2
            - n->a1 * n->y1 - n->a2 * n->y2;
    n->x2 = n->x1; n->x1 = x;
    n->y2 = n->y1; n->y1 = y;
    return y;
}
static notch_t g_notch[8];   /* L/R 各四节：50、100、150、200Hz */
static int g_notch_ready = 0;
static int32_t g_fx_tmp[2 * AUDIO_FRAMES];   /* 陷波之后、音效处理前的交织样本（满幅 32768） */


static void render_block(int16_t *buf, int32_t *vol_q8)
{
    uint8_t note, on;
    /* Web 音量设置（Q8 绝对值）：单写单读消费，-1 = 无新值。
     * 渐变到达：每块最多走 8 级（约 1.8dB），避免滑块跳变时的咔声 */
    if (g_web_volume >= 0) {
        int32_t cur = *vol_q8, tgt = g_web_volume;
        int32_t diff = tgt - cur;
        if (diff > 8)       *vol_q8 = cur + 8;
        else if (diff < -8) *vol_q8 = cur - 8;
        else { *vol_q8 = tgt; g_web_volume = -1; settings_touch(); }
    }
#ifdef __linux__
    /* ---- 音乐文件播放器：FLAC 直接解码 ---- */
    {
        int mcmd = g_music_cmd; g_music_cmd = 0;
        if (mcmd == 1) {   /* 播放：总是从头开始，清掉上一首的进度残留 */
            music_open();
            g_music_frame_pos = 0;
            if (g_flac || g_mpg) { g_music_on = 1; g_music_paused = 0; g_music_blk_n = g_music_blk_i = 0; }
            else g_music_on = 0;
        } else if (mcmd == 2) {   /* 停止 */
            g_music_on = 0; g_music_paused = 0; g_music_frame_pos = 0;
            if (g_flac) FLAC__stream_decoder_seek_absolute(g_flac, 0);
            g_flac_pend_n = g_flac_pend_r = 0;
            g_flac_resamp_acc = 0;
            g_music_blk_n = g_music_blk_i = 0;
            synth_all_off();
        } else if (mcmd == 3) {   /* 播放/暂停切换：未播放则视为开始播放 */
            if (g_music_on) {
                g_music_paused = !g_music_paused;
                if (g_music_paused) synth_all_off();
            } else {
                music_open();
                if (g_flac || g_mpg) { g_music_on = 1; g_music_paused = 0;
                    g_music_blk_n = g_music_blk_i = 0; }
            }
        }
        if (g_music_seek_ms >= 0) {
            int32_t t = g_music_seek_ms; g_music_seek_ms = -1;
            if (t < 0) t = 0;
            music_seek_ms(t);
        }
        /* 从解码队列填充渲染块（不足时驱动解码；EOF 循环回开头） */
        g_music_blk_n = g_music_blk_i = 0;
        if (g_music_on && !g_music_paused) {
            /* 队列压实：重采样源的每帧输出量不是块大小的整数倍，读指针永远
             * 追不上写指针（现有逻辑只在读 == 写时复位）。不回收已消费区间，
             * 写指针必然顶到队尾 → 回调截断 → 周期性杂音（每 65536 样本一次） */
            if (g_flac_pend_r > 0 && g_flac_pend_n - g_flac_pend_r < AUDIO_FRAMES * 2) {
                memmove(g_flac_pend, g_flac_pend + g_flac_pend_r,
                        (size_t)(g_flac_pend_n - g_flac_pend_r) * 2);
                g_flac_pend_n -= g_flac_pend_r;
                g_flac_pend_r = 0;
            }
            if (g_music_fmt == 1) {            /* MP3：驱动 mpg123 填充队列 */
                music_mp3_fill();
            } else if (g_flac) {               /* FLAC：驱动 libFLAC 填充队列 */
                int guard = 0;
                while (g_flac_pend_n - g_flac_pend_r < AUDIO_FRAMES * 2 && guard++ < 16) {
                    FLAC__StreamDecoderState st = FLAC__stream_decoder_get_state(g_flac);
                    if (st == FLAC__STREAM_DECODER_END_OF_STREAM) {
                        music_eof_next();   /* 播完：按模式选曲（可能重建 decoder） */
                        break;              /* 选曲后本块结束，下一块继续 */
                    }
                    if (FLAC__stream_decoder_process_single(g_flac)
                        != FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE) break;
                }
            }
            int avail = g_flac_pend_n - g_flac_pend_r;
            g_music_blk_n = (avail > AUDIO_FRAMES * 2) ? AUDIO_FRAMES * 2 : avail;
            memcpy(g_music_blk, g_flac_pend + g_flac_pend_r, (size_t)g_music_blk_n * 2);
            g_flac_pend_r += g_music_blk_n;
            g_music_frame_pos += (uint32_t)(g_music_blk_n / 2);
            if (g_flac_pend_r == g_flac_pend_n) { g_flac_pend_r = g_flac_pend_n = 0; }
            /* 音乐路峰值控制：Hi-Res 母带响度比普通 16bit 高 6~8dB，
             * 固定 0.38 输出余量压不住，峰值时刻会打爆音箱输入级（低沉炸音）。
             * 块级 AGC：增益每块最多变化 8/256（约 1.4dB）斜坡过渡——
             * 之前压制是瞬间阶跃，每次高能量段出现都产生一声波形跳变爆音 */
            {
                int32_t pk = 0;
                for (int i = 0; i < g_music_blk_n; i++) {
                    int32_t v = g_music_blk[i];
                    if (v < 0) v = -v;
                    if (v > pk) pk = v;
                }
                int32_t tgt = g_music_gain;
                if ((int64_t)pk * g_music_gain > (int64_t)22000 * 256) {
                    tgt = (int32_t)((int64_t)22000 * 256 / (pk ? pk : 1));
                } else if (g_music_gain < 256) {
                    tgt = g_music_gain + 1;          /* 释放：每块恢复 1/256（约 1.5 秒回 6dB） */
                }
                if (g_music_gain_new && g_music_blk_n > 0) {
                    /* 新曲首块直接到位：歌与歌之间没有波形连续性要保护，斜坡只会拖慢起步 */
                    g_music_gain = tgt;
                    g_music_gain_new = 0;
                } else if (g_music_gain > tgt) {     /* 压制：斜坡下降，无阶跃 */
                    g_music_gain -= 8;
                    if (g_music_gain < tgt) g_music_gain = tgt;
                } else if (g_music_gain < tgt) {
                    g_music_gain += 1;
                }
                if (g_music_gain != 256) {
                    for (int i = 0; i < g_music_blk_n; i++)
                        g_music_blk[i] = (int16_t)(((int32_t)g_music_blk[i] * g_music_gain) >> 8);
                }
            }
        }
    }
#endif
#if defined(USE_GPIOD)
    /* 消费音量编码器增量（每步 ±4 级，从无声到 2 倍共 128 步） */
    if (g_volume_step != 0) {
        *vol_q8 += g_volume_step * 4;
        if (*vol_q8 < 0)   *vol_q8 = 0;
        if (*vol_q8 > 512) *vol_q8 = 512;
        g_volume_step = 0;
        settings_touch();
    }
#endif
    while (rb_pop(&g_rb, &note, &on) == 0) {
        if (note == 0 && !on)
            synth_all_off();                              /* note=0 约定为全部释放 */
        else if (note == 255) {                           /* 示范曲命令：on=0 停止，on=k+1 播曲目 k */
            if (on == 0) {
                g_song_idx = -1;
            } else if (on - 1 < SONG_COUNT) {
                g_song_cur = on - 1;
                g_song_idx = 0;
            } else {
                g_song_idx = -1;
            }
            g_song_acc10 = 0;
            synth_all_off();                              /* 重播/停止时清掉遗留音符 */
        }
        else if (note == 252) {                           /* 暂停/恢复 */
            if (on) {
                if (!g_song_paused) {
                    g_song_paused = 1;
                    synth_all_off();                      /* 暂停时释放余音，恢复时续上 */
                }
            } else {
                g_song_paused = 0;
            }
        }
        else if (on)
            synth_note_on(note, 100, wave_get());
        else
            synth_note_off(note);
    }
    song_tick();                                          /* 示范曲时间推进 */
    for (int i = 0; i < AUDIO_FRAMES; i++) {
        int16_t s = synth_render_sample();
        int32_t L = s, R = s;
#ifdef __linux__
        /* 音乐立体声样本混入（播放中逐帧消费块缓冲） */
        if (g_music_on && !g_music_paused) {
            if (g_music_blk_i < g_music_blk_n) L += g_music_blk[g_music_blk_i++];
            if (g_music_blk_i < g_music_blk_n) R += g_music_blk[g_music_blk_i++];
        }
#endif
        /* 固定输出余量 0.38：PCM5102 满幅输出约 2.1Vrms（峰值近 3V），
         * 直连有源音箱 AUX 输入（额定约 0.5~1Vrms）会打爆输入级产生削波，
         * 校准点压到 0.38 倍后满幅峰值约 1V；响度不足用音箱旋钮/音量滑块补偿 */
        L = (L * 97) >> 8;
        R = (R * 97) >> 8;
        /* 软件音量：Q8 增益（256 = 1.0 倍），编码器与 Web 均可设置 */
        if (*vol_q8 != 256) {
            L = ((int32_t)L * *vol_q8) >> 8;
            R = ((int32_t)R * *vol_q8) >> 8;
        }
        /* 电源纹波陷波：50/100/150/200Hz 各一节窄带挖除（L/R 各四节，惰性初始化） */
        if (!g_notch_ready) {
            static const float NF[4] = { 50.0f, 100.0f, 150.0f, 200.0f };
            for (int k = 0; k < 4; k++) {
                notch_init(&g_notch[k],     NF[k], (float)SAMPLE_RATE, 16.0f);   /* L */
                notch_init(&g_notch[k + 4], NF[k], (float)SAMPLE_RATE, 16.0f);   /* R */
            }
            g_notch_ready = 1;
        }
        for (int k = 0; k < 4; k++) {
            L = (int32_t)notch_run(&g_notch[k], (float)L);
            R = (int32_t)notch_run(&g_notch[k + 4], (float)R);
        }
        g_fx_tmp[2 * i] = L; g_fx_tmp[2 * i + 1] = R;
    }
    /* 音效（EQ/加宽/混响）整块处理：关闭态不触碰缓冲，输出与接入前逐样本一致 */
    fx_apply(g_fx_tmp, AUDIO_FRAMES);
    for (int i = 0; i < AUDIO_FRAMES; i++) {
        int32_t L = g_fx_tmp[2 * i], R = g_fx_tmp[2 * i + 1];
        /* 软限幅：0.75 满幅以上 4:1 缓和压缩，替代硬削波的刺耳失真 */
        if (L >  24576) L =  24576 + ((L - 24576) >> 2);
        if (L < -24576) L = -24576 - ((-24576 - L) >> 2);
        if (R >  24576) R =  24576 + ((R - 24576) >> 2);
        if (R < -24576) R = -24576 - ((-24576 - R) >> 2);
        if (L >  32767) L =  32767;
        if (L < -32768) L = -32768;
        if (R >  32767) R =  32767;
        if (R < -32768) R = -32768;
        buf[2 * i] = (int16_t)L; buf[2 * i + 1] = (int16_t)R;
    }
}

/* 电平诊断：每 100 块打印一次峰值 */
static void level_diag(const int16_t *buf)
{
    static int dbg_cnt = 0;
    static int dbg_max = 0;
    for (int i = 0; i < AUDIO_FRAMES * 2; i++) {
        int a = buf[i] < 0 ? -buf[i] : buf[i];
        if (a > dbg_max) dbg_max = a;
    }
    if (++dbg_cnt % 100 == 0) {
        printf("[audio] block %d peak=%d\n", dbg_cnt, dbg_max);
        dbg_max = 0;
    }
}

/* 统计发布：渲染块耗时（10s 滚动窗口）/ CPU / voices / 音量 */
#ifdef __linux__
/* 蓝牙音频设备监视线程（手机式自动路由）：耳机连上即把输出切到它；用户的选择仍是
 * “蓝牙耳机”、却因断连或链路异常暂时落在音箱上时，耳机恢复后自动切回。
 * g_bt_fallback 由渲染线程在蓝牙流中断回退时置位。之后同一连接上的重试延后 15 秒，
 * 避免链路时好时坏时来回切换；观察到真正断开再连上的，只等 2 秒。 */
static void *bt_watch_thread(void *)
{
    char last[32] = "";
    double retry_ms = 0;          /* 同一连接上的下次重试时刻 */
    double fresh_ms = 0;          /* 断开后重新连上的切换时刻 */
    while (g_running) {
        char mac[32], name[96], cur[128];
        bool up = bt_get_connected(mac, sizeof mac, name, sizeof name);
        audio_query_output(cur, sizeof cur);
        double now = now_ms();
        if (g_bt_fallback) { g_bt_fallback = 0; retry_ms = now + 15000; fresh_ms = now + 2000; }
        bool fresh = up && strcmp(mac, last) != 0;
        if (up && !strstr(cur, mac) && (fresh || g_out_sel == 1) &&
            now >= (fresh ? fresh_ms : retry_ms)) {
            bt_request_output(mac);
            if (fresh) fresh_ms = now + 2000; else retry_ms = now + 10000;
            printf("[bt] %s (%s) connected -> output to bluetooth\n", mac, name);
        }
        snprintf(last, sizeof last, "%s", up ? mac : "");
        for (int i = 0; i < 20 && g_running; i++) {
            struct timespec ts = { 0, 100 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
    }
    return NULL;
}
#endif

static void update_stats(double t0, double dt_per_block, double *blk_max, double *win_t0,
                         long *last_t, long *last_u, int32_t vol_q8)
{
    /* 播放进度：每块发布（int 对齐写 + 锁内，状态线程 500ms 采样显示） */
    pthread_mutex_lock(&g_status_mu);
    if (g_song_idx >= 0 && g_song_prefix[g_song_cur]) {
        int i = g_song_idx;                       /* 已触发事件数 */
        uint32_t t10 = (i > 0) ? g_song_prefix[g_song_cur][i - 1] : 0;
        g_status.progress_ms = (int)(t10 / 10);
        int len = g_songs[g_song_cur].len;
        g_status.duration_ms = (len > 0) ? (int)(g_song_prefix[g_song_cur][len - 1] / 10) : 0;
    } else {
        g_status.progress_ms = 0;   /* duration 保留末次值：停止后前端仍显示总长 */
    }
    g_status.paused = g_song_paused;
    /* 音乐文件播放器状态 */
    g_status.music = g_music_on ? (g_music_paused ? 2 : 1) : 0;
    g_status.music_pos = (int)(g_music_frame_pos / MUSIC_OUT_RATE);
    g_status.music_dur = (int)(g_music_frames / MUSIC_OUT_RATE);
    pthread_mutex_unlock(&g_status_mu);

    /* 睡眠/挂起恢复后时钟差值可达小时级：超过块预算 20 倍视为异常丢弃 */
    if (dt_per_block > 0 && dt_per_block <= 100.0) {
        if (dt_per_block > *blk_max) *blk_max = dt_per_block;
        if (dt_per_block > g_max_block_ms) g_max_block_ms = dt_per_block;
    }
    g_rendered += AUDIO_FRAMES;
    if (t0 - *win_t0 >= 10000.0) {
        pthread_mutex_lock(&g_status_mu);
        g_status.latency_ms = *blk_max;
        pthread_mutex_unlock(&g_status_mu);
        *blk_max = 0;
        *win_t0 = t0;
    }
    long now_t = (long)(t0 / 1000);
    long now_u = cpu_usage_ms();
    if (now_u >= 0 && now_t != *last_t) {
        double cpu = (now_u - *last_u) / ((now_t - *last_t) * 10.0);
        pthread_mutex_lock(&g_status_mu);
        g_status.cpu_percent = cpu;
        /* 合成器只允许渲染线程触碰：voices 由这里发布给状态线程 */
        g_status.voices = synth_active_voices();
        g_status.volume = (int)((int64_t)vol_q8 * 100 / 256);
        g_status.song = (g_song_idx >= 0) ? (g_song_cur + 1) : 0;
        snprintf(g_status.song_name, sizeof g_status.song_name, "%s",
                 (g_song_idx >= 0) ? g_songs[g_song_cur].name : "");
        g_status.fx = g_fx_cur;   /* 音效预置号同样只在渲染线程变更 */
        g_status.out_bt = (strcmp(g_out_cur, "default") != 0);
        g_status.out_sel = g_out_sel;
#ifdef WITH_ALSA
        g_status.xruns = g_xruns;   /* XRUN 计数接入状态显示 */
#endif
        pthread_mutex_unlock(&g_status_mu);
        *last_t = now_t; *last_u = now_u;
    }
}

static void *render_thread(void *arg)
{
    (void)arg;
    int16_t buf[AUDIO_FRAMES * 2];

#ifdef _WIN32
    /* WASAPI COM 接口要求使用线程处于 MTA */
    CoInitializeEx(0, COINIT_MULTITHREADED);
#endif
#ifdef __linux__
    /* 实时调度 SCHED_FIFO 优先级 90：需 systemd LimitRTPRIO=95 授权
       （或 root 运行）；未授权时降级继续，不影响功能 */
    struct sched_param sp = { .sched_priority = 90 };
    if (sched_setscheduler(0, SCHED_FIFO, &sp) == 0) {
        struct sched_param gp;
        sched_getparam(0, &gp);
        printf("[render] SCHED_FIFO 90 OK (effective pri=%d)\n", gp.sched_priority);
    } else {
        printf("[render] SCHED_FIFO denied (need rtprio limit) -- continuing\n");
    }
    struct rlimit mlock_rl;
    if (getrlimit(RLIMIT_MEMLOCK, &mlock_rl) == 0 &&
        mlock_rl.rlim_cur == RLIM_INFINITY) {
        if (mlockall(MCL_CURRENT | MCL_FUTURE) == 0)
            printf("[render] mlockall OK\n");
        else
            printf("[render] mlockall failed -- continuing unlocked\n");
    } else {
        printf("[render] memlock limit not unlimited -- mlockall skipped\n");
    }
    /* 渲染线程钉核：环境变量 EPINO_RENDER_CORE 指定核号，
       配合内核 cmdline isolcpus=<核> 隔离（独占核，消除调度干扰）。
       未设置则不做亲和性绑定，由调度器自由放置 */
    {
        const char *cs = getenv("EPINO_RENDER_CORE");
        if (cs && *cs) {
            int core = atoi(cs);
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(core, &set);
            if (sched_setaffinity(0, sizeof(set), &set) == 0)
                printf("[render] pinned to cpu %d\n", core);
            else
                printf("[render] setaffinity to cpu %d failed -- continuing\n", core);
        }
    }
#else
    printf("[render] non-Linux build: RT scheduling skipped\n");
#endif

    /* 软件音量：编码器增量 -> Q8 增益（256=1.0 倍，上限 512=2.0 倍），定点乘移位 */
    int32_t vol_q8 = 179;   /* 默认 70%：给小功放音箱留出过载余量，Web/编码器可调 */
    long last_t = 0, last_u = 0;
    double blk_max = 0, win_t0 = now_ms();

#ifdef _WIN32
    /* ---- WASAPI：事件驱动（与 Chrome 同款架构） ----
     * 引擎每处理完一个周期置位事件，内核唤醒渲染线程，按"缓冲水位"把
     * 可用空间填满。两次唤醒之间渲染线程完全沉睡：无 Sleep 轮询、无
     * timeBeginPeriod 定时器提频——把 CPU 活动类噪声从根源上消除。 */
    if (g_wasapi_ready) {
        while (g_running) {
            double t0 = now_ms();
            if (WaitForSingleObject(g_wasapi_ev, 2000) == WAIT_TIMEOUT)
                continue;
            UINT32 pad = 0;
            if (FAILED(g_wasapi->GetCurrentPadding(&pad)))
                continue;
            int avail = (int)g_wasapi_buf - (int)pad;
            int blocks = 0;
            double fill_t0 = now_ms();
            while (avail >= AUDIO_FRAMES && g_running) {
                render_block(buf, &vol_q8);
                wasapi_submit(buf, AUDIO_FRAMES);
                avail -= AUDIO_FRAMES;
                blocks++;
                level_diag(buf);
            }
            if (blocks > 0)
                update_stats(t0, (now_ms() - fill_t0) / blocks,
                             &blk_max, &win_t0, &last_t, &last_u, vol_q8);
        }
        return 0;
    }
#endif

    /* ---- waveOut / ALSA / offline：写阻塞或补偿睡眠形成节拍 ---- */
    while (g_running) {
        double t0 = now_ms();
        render_block(buf, &vol_q8);
        /* 三个音频后端的 audio_write 均内置就绪检查（未启用时仅空跑），
           offline（无声卡）时由循环末尾的 nanosleep 补偿形成节拍 */
        audio_write(buf, AUDIO_FRAMES);
        level_diag(buf);
        double dt = now_ms() - t0;
        update_stats(t0, dt, &blk_max, &win_t0, &last_t, &last_u, vol_q8);

        /* Windows waveOut：audio_write 内部等队列空位形成节拍；Linux ALSA：
           writei 阻塞节拍；offline：靠下面的补偿睡眠节拍 */
        struct timespec sl = { 0, (long)((1000.0 * AUDIO_FRAMES / SAMPLE_RATE
                               - (now_ms() - t0)) * 1e6) };
        if (sl.tv_nsec > 0) nanosleep(&sl, 0);
    }
    return 0;
}

/* ================= 输入线程 ================= */
#ifdef USE_GPIOD
/* ---------- 实物：GPIO 字符设备(uAPI v2)矩阵键盘 + EC11 编码器 ----------
 * 直接 ioctl /dev/gpiochip0，不依赖 libgpiod——Debian 13(trixie) 的
 * libgpiod 已是 2.x，API 与 1.x 完全不兼容；直用内核 uAPI 则零外部
 * 依赖，内核 5.17+（Debian 13 为 6.12）全部稳定支持。 */
#include <linux/gpio.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include "encoder.h"
#define N_ROW 4
#define N_COL 4
static const unsigned row_pins[N_ROW] = { 5, 6, 13, 16 };
static const unsigned col_pins[N_COL] = { 17, 22, 23, 24 };
static const int      key_midi[N_ROW][N_COL] = {
    { 60, 61, 62, 63 }, { 64, 65, 66, 67 },
    { 68, 69, 70, 71 }, { 72, 73, 74, 75 } };
static const unsigned enc_pins[2][3] = { { 25, 26, 4 }, { 27, 12, 7 } };
static int g_chip_fd = -1;

/* 请求一根线：as_output=1 输出(初始低电平)；否则输入+内部上拉 */
static int gpio_line_request(int offset, int as_output)
{
    struct gpio_v2_line_request req;
    memset(&req, 0, sizeof(req));
    req.offsets[0] = offset;
    req.num_lines = 1;
    req.config.flags = as_output ? GPIO_V2_LINE_FLAG_OUTPUT
                                 : (GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_UP);
    strncpy(req.consumer, "epiano", sizeof(req.consumer) - 1);
    if (as_output) {   /* 输出初值 0 需经 line attribute 设置（6.12+ uAPI） */
        req.config.num_attrs = 1;
        req.config.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
        req.config.attrs[0].attr.values = 0;
        req.config.attrs[0].mask = 1;
    }
    if (ioctl(g_chip_fd, GPIO_V2_GET_LINE_IOCTL, &req) < 0) return -1;
    return req.fd;
}
/* 行线切回输入（浮空高阻）：软消鬼的"未选中行"状态 */
static int gpio_line_to_input(int fd)
{
    struct gpio_v2_line_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.flags = GPIO_V2_LINE_FLAG_INPUT;
    return ioctl(fd, GPIO_V2_LINE_SET_CONFIG_IOCTL, &cfg);
}
/* 行线切到输出并输出低电平：软消鬼的"选中行"状态 */
static int gpio_line_to_output0(int fd)
{
    struct gpio_v2_line_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.flags = GPIO_V2_LINE_FLAG_OUTPUT;
    cfg.num_attrs = 1;
    cfg.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
    cfg.attrs[0].attr.values = 0;
    cfg.attrs[0].mask = 1;
    return ioctl(fd, GPIO_V2_LINE_SET_CONFIG_IOCTL, &cfg);
}
static int gpio_line_get(int fd)
{
    struct gpio_v2_line_values v;
    memset(&v, 0, sizeof(v));
    v.mask = 1;
    if (ioctl(fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &v) < 0) return -1;
    return (int)(v.bits & 1);
}

static void *input_thread(void *arg)
{
    (void)arg;
    g_chip_fd = open("/dev/gpiochip0", O_RDWR | O_CLOEXEC);
    if (g_chip_fd < 0) { perror("/dev/gpiochip0"); g_running = 0; return 0; }
    int rows[N_ROW], cols[N_COL], enc_fd[2][3];
    int r, c, e, k;
    for (r = 0; r < N_ROW; r++)
        if ((rows[r] = gpio_line_request(row_pins[r], 1)) < 0) {
            perror("row line request"); g_running = 0; return 0;
        }
    for (c = 0; c < N_COL; c++)
        cols[c] = gpio_line_request(col_pins[c], 0);
    for (e = 0; e < 2; e++)
        for (k = 0; k < 3; k++)
            enc_fd[e][k] = gpio_line_request(enc_pins[e][k], 0);
    encoder_t encs[2];
    for (e = 0; e < 2; e++)
        encoder_init(&encs[e], gpio_line_get(enc_fd[e][0]),
                              gpio_line_get(enc_fd[e][1]));

    int stable[N_ROW][N_COL] = {{0}}, lastraw[N_ROW][N_COL] = {{0}},
        cnt[N_ROW][N_COL] = {{0}};
    while (g_running) {
        for (r = 0; r < N_ROW; r++) {
            /* 软消鬼（无二极管矩阵的标准做法）：未选中行全部置浮空输入，
               仅当前行输出 0。旧行线为推挽输出且恒为高，同列跨行多键同按
               会经"高行->键->列->键->低行"形成误报回路与 IO 直通电流。
               注意：上实物后需按 bringup 阶段 4 重测"同列双键同按"。 */
            for (k = 0; k < N_ROW; k++)
                if (k != r) gpio_line_to_input(rows[k]);
            gpio_line_to_output0(rows[r]);
            usleep(50);
            for (c = 0; c < N_COL; c++) {
                int pressed = (gpio_line_get(cols[c]) == 0);
                if (pressed == lastraw[r][c]) {
                    if (++cnt[r][c] >= 5 && pressed != stable[r][c]) {
                        stable[r][c] = pressed;
                        rb_push(&g_rb, (uint8_t)key_midi[r][c], (uint8_t)pressed);
                    }
                } else { lastraw[r][c] = pressed; cnt[r][c] = 0; }
            }
            gpio_line_to_input(rows[r]);
            usleep(50);
        }
        for (e = 0; e < 2; e++) {
            int a = gpio_line_get(enc_fd[e][0]);
            int b = gpio_line_get(enc_fd[e][1]);
            int d = encoder_step(&encs[e], a, b);
            if (e == 0 && d) g_volume_step += d;   /* 音量编码器：渲染线程消费并缩放混音 */
        }
        usleep(2000);
    }
    return 0;
}
#else
/* ---------- 仿真：stdin 注入 ---------- */
static void *input_thread(void *arg)
{
    (void)arg;
    printf("keys: a s d f g h j k l ; = notes | uppercase = release | q = voice | x = quit\n");
    while (g_running) {
        int c = getchar();
        if (c == EOF) {
            /* 后台/服务方式启动时 stdin 为空：保持线程存活等待 Web 注入，
               不能退出（退出会置 g_running=0 停掉整个引擎） */
            struct timespec ts = { 1, 0 };
            nanosleep(&ts, 0);
            continue;
        }
        if (c == 'x') break;
        if (c == 'q') {
            wave_advance();
            continue;
        }
        static const char keys[]  = "asdfghjkl;";
        static const char keys2[] = "ASDFGHJKL;";
        for (int i = 0; i < 10; i++) {
            if (c == keys[i])  { rb_push(&g_rb, (uint8_t)(60 + i), 1); break; }
            if (c == keys2[i]) { rb_push(&g_rb, (uint8_t)(60 + i), 0); break; }
        }
    }
    g_running = 0;
    return 0;
}
#endif

/* ================= main ================= */
int main(int argc, char **argv)
{
    setvbuf(stdout, 0, _IONBF, 0);   /* 无缓冲：崩溃前也能看到日志 */
    srand((unsigned)time(NULL));     /* 随机播放选曲用 */
#ifdef __linux__
    mpg123_init();                   /* mpg123 全局初始化 */
#endif
    int sim = (argc > 1 && !strcmp(argv[1], "--sim"));
#ifndef WITH_ALSA
    (void)sim;    /* Windows 版无 ALSA 设备选择 */
#endif

    rb_init(&g_rb);

    /* 音频后端先行初始化：合成器按后端实际采样率初始化
       （WASAPI 共享模式跟随系统混音格式，可能是 44.1kHz） */
    uint32_t rate = SAMPLE_RATE;
#ifdef WITH_ALSA
    {
        int r = audio_init("default");   /* 输出设备由 /etc/asound.conf 决定 */
        if (r > 0) rate = (uint32_t)r;
        else if (!sim) fprintf(stderr, "audio init failed; continuing without audio output\n");
    }
#endif
#ifdef _WIN32
    {
        int r = audio_init();
        if (r > 0) rate = (uint32_t)r;
    }
#endif
    synth_init(rate);
    fx_init(rate);       /* 音效引擎滤波器系数按实际采样率设计 */
    g_song_actual_rate = rate;   /* 音序器节拍用实际协商采样率（WASAPI/ALSA 协商值可能与宏不同） */
    song_build_prefix();   /* 构建各曲目的累计时间表（进度显示与跳播定位） */
    settings_load();       /* 读回上次的音量/音效/输出选择/播放模式（fx_init 已跑过，g_fx_req 不会被清） */

    pthread_t t_render, t_input, t_status, t_web;
#ifdef __linux__
    pthread_t t_disc, t_btw;
    int e5 = pthread_create(&t_disc,   0, discover_thread, 0);
    /* 蓝牙耳机连上后自动切换输出；失败不影响其它功能 */
    pthread_create(&t_btw, 0, bt_watch_thread, 0);
#endif
    int e1 = pthread_create(&t_render, 0, render_thread, 0);
    int e2 = pthread_create(&t_input,  0, input_thread,  0);
    int e3 = pthread_create(&t_status, 0, status_thread, 0);
    int e4 = pthread_create(&t_web,    0, web_thread,    0);
#ifdef __linux__
    printf("[main] threads: render=%d input=%d status=%d web=%d disc=%d\n", e1, e2, e3, e4, e5);
#else
    printf("[main] threads: render=%d input=%d status=%d web=%d\n", e1, e2, e3, e4);
#endif

    pthread_join(t_input, 0);
    g_running = 0;
    g_svr.stop();          /* 唤醒阻塞在 listen 的 Web 线程（修复退出卡死） */
    pthread_join(t_render, 0);
    pthread_join(t_status, 0);
    pthread_join(t_web, 0);
    audio_close();

    printf("\n[exit] rendered=%u samples, max render-block %.2f ms\n",
           g_rendered, g_max_block_ms);
    return 0;
}
