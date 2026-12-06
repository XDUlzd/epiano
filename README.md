# ePiano —— 基于树莓派的嵌入式 Linux 实时多音色电子琴

在 Raspberry Pi 3B+（Raspberry Pi OS / Debian 系 64 位 ARM）上实现的实时多音色电子琴：自研参数化合成引擎 + Linux ALSA 音频子系统 + 多页面 Web 控制台 + Android 客户端，开机自启、独立运行，手机/电脑浏览器接入即可演奏。

```
浏览器 / Android App ──HTTP──▶ cpp-httplib 服务线程
                                     │ 演奏事件环形队列
                                     ▼
              渲染线程（SCHED_FIFO，逐块合成）
   参数化合成引擎（3 音色 / 16 复音）＋ FLAC/MP3 音乐播放 ＋ 音效引擎（EQ/加宽/混响）
                                     │  2048 帧/块
                                     ▼
        ALSA ─▶ PCM5102 I2S DAC ─▶ PAM8403 功放 ─▶ 音箱
                  （或 USB 声卡 / 蓝牙耳机 A2DP，可运行时切换）
```

## 功能特性

- **实时合成演奏**：参数化加法合成（基频 + 3 次谐波分音叠加、三段包络、动态低通模拟音色明暗变化），内置钢琴/弦乐/管风琴 3 种音色、16 复音语音池（低包络优先的复音偷取）、软限幅防削波；2048 点查表正弦 + 线性插值替代 libm `sin()`，渲染 CPU 占用降低约 60%
- **示范曲自动演奏**：内置 4 首 MIDI 转换曲目（《花之舞》《卡农》《致爱丽丝》《克罗地亚狂想曲》，合计约一万个音符事件），支持播放/暂停/进度跳播，可与手动弹奏实时混合发声
- **无损音乐播放**：自研 `flacmini` 轻量 FLAC 解码器（直接链 libFLAC 的精简封装）与 `minimp3` 单头 MP3 解码；任意采样率线性插值重采样至 44.1 kHz；24 bit 音源按位深右移缩放防截断；Hi-Res 母带块级 AGC + 切歌增益复位
- **实时音效引擎**：EQ（RBJ 双二阶）→ M/S 立体声加宽 → Freeverb 混响（8 梳状 + 4 全通）链路，7 种预置（超重低音/清澈人声/超嗨 DJ/中国风/现场律动/虚拟音乐厅/关闭）；切换时新旧双链按块交叉渐变，无咔声
- **多页面 Web 控制台**：主页（状态总览）、演奏页（25 键双八度，鼠标/电脑键盘/触摸弹奏）、播放器页（曲库流式点播、进度拖动），移动端自适应排版；页面以 zlib 压缩内嵌于二进制，树莓派零文件依赖
- **Android 客户端**（`android/`）：UDP 广播自动发现树莓派、远程演奏、音乐点播（HTTP Range 流式拉取）、落键音游（设备出声模式）、设置同步
- **OLED 本机状态屏**：SSD1306 边车进程实时显示音色/复音/块耗时/CPU/断流计数，与 Web 状态完全一致
- **多输出设备**：板载 PCM5102 I2S DAC、USB 声卡、蓝牙耳机（bluez-alsa A2DP）三通道，Web/App 运行时切换，蓝牙连接自动切换、断开自动回退
- **设置持久化**：音量/音效/输出设备/播放模式重启不丢（`settings.json`，损坏自动回默认）
- **一键联网**：`connect` 命令免密连接手机热点并显示访问地址（UDP 广播服务发现，App 零配置接入）
- **GPIO 键盘驱动（预留）**：4×4 矩阵键盘与 EC11 编码器驱动已实现（Linux GPIO 字符设备 uAPI v2，未接线，保留为本地物理输入扩展）

## 目录结构

```
epiano/
├── README.md                        本文件
├── src/                             主程序（核心代码）
│   ├── main_epiano.cpp              ★ 主程序：四线程调度、事件队列、HTTP 服务、音乐播放、
│   │                                  输出设备选择、设置持久化、状态发布（单文件，含 Web API 路由）
│   ├── synth.c / synth.h            ★ 合成引擎：分音叠加、包络、动态低通、语音池、软限幅
│   ├── fx_engine.h                  ★ 音效引擎（纯头文件实现）：RBJ EQ → M/S 加宽 → Freeverb 混响，
│   │                                  7 预置参数表、双链交叉渐变，可被离线测试程序直接包含
│   ├── flacmini.c / flacmini.h      FLAC 解码封装：基于 libFLAC 的逐帧流式解码、位深缩放、
│   │                                  元数据/时长解析（含独立单元测试 tools/flacmini_test.c）
│   ├── minimp3.h                    MP3 解码（第三方单头库 [minimp3](https://github.com/lieff/minimp3)）
│   ├── encoder.c / encoder.h        EC11 旋转编码器四倍频解码驱动（实物预留，未接线）
│   ├── httplib.h                    HTTP 服务（第三方单头库 cpp-httplib，版本固定入库）
│   ├── song_data.h                  示范曲数据：4 首曲目约一万音符事件（由 tools/midi2song.py 生成）
│   ├── webui.html                   演奏页源文件（25 键、音色/音量/八度切换、状态区）
│   ├── webui_home.html              主页源文件（状态总览、设备选择、音效试听）
│   ├── webui_player.html            播放器页源文件（曲库列表、进度条、流式播放）
│   ├── Makefile                     三模式构建：make win / sim / rpi（见下文）
│   └── start_epiano.bat / stop_epiano.bat   Windows 仿真模式启停脚本
│
├── tools/                           开发与诊断工具
│   ├── midi2song.py                 ★ MIDI → song_data.h 转换器（解析音轨/变长数/tempo）
│   ├── xivmidi_scan.py              MIDI 文件结构检查辅助
│   ├── rebuild_songs.bat            一键重新生成全部示范曲数据
│   ├── canon.mid / flower_dance.mid / fur_elise.mid / croatian.mid    四首示范曲的 MIDI 源
│   ├── fx_test.cpp                  音效引擎离线测量程序（预置参数校准，输出频响/混响时间）
│   ├── flacmini_test.c              FLAC 解码器单元测试（解码往返比对、位深/采样率覆盖）
│   ├── extract_webui.py             从二进制中反向提取内嵌 Web UI（内嵌链调试）
│   ├── embed_webui.py / embed_home.py / embed_player.py   Web UI → zlib 压缩 C 数组生成器
│   ├── check_flac.py                FLAC 文件规格检查（采样率/位深/时长）
│   ├── mock_server.py / mock_webui_server.py   Web 服务模拟器（前端脱离树莓派联调）
│   ├── probe.c                      ALSA/WASAPI 设备探测小程序（列设备与实际协商参数）
│   ├── render_diag.cpp              渲染诊断：逐块输出峰值统计、断流复现（XRUN 定位用）
│   └── verify_autorelease.cpp       音符自动释放验证（防漏 release 导致挂音）
│
├── deploy/                          树莓派部署（实物机即装即用）
│   ├── epiano.service              systemd 服务：开机自启（基础版）
│   ├── epiano-v2.service           systemd 服务：实时调优版（SCHED_FIFO 90 + memlock + CPU3 亲和）
│   ├── oled.service                systemd 服务：OLED 状态显示边车
│   ├── oled_daemon.py              OLED 显示守护（luma.oled 读状态文件渲染 4 行状态）
│   ├── connect                     ★ 一键连热点脚本（nmcli + rfkill 自恢复，装到 /usr/local/bin）
│   ├── halt                        安全关机脚本（先停服务再 shutdown）
│   ├── sudoers-connect             connect 免密提权配置（装到 /etc/sudoers.d/）
│   ├── sudoers-epiano-halt         halt/systemctl 免密提权配置
│   ├── settings.json.example       设置持久化文件示例（volume/fx/out_sel/mode）
│   ├── install_usb_audio.sh        USB 声卡接入与默认设备配置脚本
│   └── bringup/                     首次点亮与自检（项目 bring-up 阶段）
│       ├── 01_bringup.md           系统烧写→引导修复→音频点亮→自检的分步手册
│       ├── config.txt.additions     /boot/firmware/config.txt 增量（hifiberry-dac、I2C）
│       ├── selftest.sh              通电自检脚本（逐项验证音频/网络/服务）
│       ├── oled_status.py           OLED 点亮最小试验（bring-up 用）
│       └── keypad_gpiod.c           GPIO 按键最小试验（键盘中断路径验证）
│
├── android/                         Android 客户端（Kotlin + Jetpack Compose，工程名 MusicClient）
│   └── app/src/main/java/com/epiano/musicclient/
│       ├── MainActivity.kt          入口与底部导航（演奏/曲库/音游/设置四页）
│       ├── Discovery.kt             UDP 广播自动发现树莓派
│       ├── PlayerScreen.kt 等       演奏页/播放页/音游页/设置页（HTTP API 全覆盖）
│       └── ...                      UI 主题与状态管理
│
├── sim/                             QEMU Linux 仿真环境（实物部署前的中间验证层）
│   ├── hal.h                       硬件抽象层头（仿真/实物条件编译切换说明）
│   ├── qemu_start.bat / qemu_stop.bat / run_debian.bat / start_raspi.bat   QEMU 启停脚本
│   ├── install_debian_netboot.bat   Debian ARM64 netboot 安装引导
│   ├── setup_autostart.sh          仿真环境内自启动配置
│   └── efi_boot_fix.py / efi_boot2.py    UEFI 引导修复（GRUB 回退安装，解决偶发进 UEFI Shell）
│
├── prototype/                       早期验证原型（体现演进过程，非最终架构）
│   ├── webaudio/                    Web Audio 浏览器原型：合成算法与琴键交互的最初验证
│   └── algo_sim/                    算法原型：C 合成核心（common/synth）+ Linux 频谱分析 +
│                                                                       STM32 可行性试验（项目规划期）
│
└── docs/                            工程文档
    ├── SYSTEM_ARCHITECTURE.md      系统架构设计文档（开发期文档，个别参数以 README 为准）
    ├── FLACMINI-开发进度.md        FLAC 播放链路的开发记录（24bit 发声问题定位全过程）
    └── img/                        Web 控制台三页面实拍（桌面+移动端）
```

带 ★ 的为本项目的自研核心代码。

## 构建

依赖：`g++`（C++17）、Linux 上 `libasound2-dev`、实物模式 `libflac-dev`，httplib/minimp3/flacmini 已入库无需另取。

```bash
cd src

# Windows 仿真模式（MinGW：stdin 注入 + waveOut 输出，用于日常开发与听感验证）
make win && start_epiano.bat        # 浏览器打开 http://127.0.0.1:8080

# Linux 仿真模式（QEMU/任意 Linux：stdin 注入 + ALSA default 设备）
make sim && ./epiano

# 实物模式（树莓派：ALSA hw:sndrpihifiberry + GPIO 驱动编译进二进制）
make rpi && ./epiano
```

Windows 仿真模式支持运行时切换音色/音效/播放示范曲，与实物行为一致（音频后端经条件编译替换，合成引擎同一份源码）。

## 树莓派部署

假设用户为 `epiano-sim`，程序目录 `~/epiano`，音乐库 `~/music`（FLAC/MP3 任意采样率与位深）。

```bash
# 1. 编译（在树莓派上）
cd ~/epiano && make rpi

# 2. 音频设备树：把 deploy/bringup/config.txt.additions 追加到 /boot/firmware/config.txt
#    （启用 dtoverlay=hifiberry-dac 与 I2C），重启后 aplay -l 应出现 sndrpihifiberry 卡

# 3. OLED：sudo apt install -y python3-luma.oled

# 4. systemd 开机自启
sudo cp deploy/epiano.service /etc/systemd/system/        # 实时调优场景用 epiano-v2.service
sudo cp deploy/oled.service  /etc/systemd/system/
sudo systemctl enable --now epiano oled

# 5. 一键联网（首次先存热点：sudo nmcli dev wifi connect "热点名" password "密码"）
sudo cp deploy/connect /usr/local/bin/connect && sudo chmod +x /usr/local/bin/connect
sudo cp deploy/halt    /usr/local/bin/halt    && sudo chmod +x /usr/local/bin/halt
sudo cp deploy/sudoers-connect /etc/sudoers.d/connect     && sudo chmod 440 /etc/sudoers.d/connect
sudo cp deploy/sudoers-epiano-halt /etc/sudoers.d/epiano-halt && sudo chmod 440 /etc/sudoers.d/epiano-halt

# 6. 连接手机热点后按提示用浏览器/App 访问
connect
```

设置持久化文件 `~/epiano/settings.json` 在首次运行时自动生成，可参照 `deploy/settings.json.example`。

## 硬件接线（PCM5102 I2S DAC）

| PCM5102 | 树莓派 3B+ | 说明 |
|---------|-----------|------|
| BCK     | GPIO18    | I2S 位时钟（树莓派官方音频引脚） |
| LRCK    | GPIO19    | I2S 帧时钟 |
| DIN     | GPIO21    | I2S 数据 |
| SCK     | GND       | **必须接地**（内部时钟基准，悬空则完全无声——实物调试中逐项排查定位） |
| XSMT    | 3.3 V     | **必须拉高**（默认悬空为软静音状态） |
| VIN/GND | 3.3 V/GND | 供电 |

模拟输出经 3.5 mm 线路输出接 PAM8403 D 类功放驱动音箱。调试过程的完整记录见 `deploy/bringup/01_bringup.md` 与 `docs/FLACMINI-开发进度.md`。

## 实测数据（树莓派 3B+ 实物）

| 指标 | 实测 |
|------|------|
| 音频链路 | 44.1 kHz / 16 bit / 立体声，2048 帧/块 |
| 渲染块处理耗时 | 峰值 4.81 ms（块时长 46.4 ms，余量充足） |
| 连续播放断流 | 修复前约 45 次/s → 修复后 60 s 播放 0 次（欠载恢复策略改为一次性写满缓冲） |
| 整机 CPU 占用 | 5% ~ 20%（含 Web 服务与音乐播放） |
| 复音 | 上限 16，8~10 复音连续演奏稳定 |
| 热点链路往返 | 平均 6 ms（App 演奏事件 → 设备） |

## 已知限制

- **端到端发声延迟未达 20 ms 指标**：块驱动架构下，按键到出声稳态估算约 372~418 ms（2048 帧块边界等待 + ALSA 16384 帧缓冲排队），当前以零断流为优先；渲染块处理耗时（峰值 4.81 ms）是另一个口径。缩小 ALSA period/缓冲可压缩延迟，但需重新整定欠载风险
- **本地物理键盘未接线**：4×4 矩阵键盘与 EC11 编码器的 GPIO 驱动（uAPI v2 直写 `/dev/gpiochip0`，规避 libgpiod 2.x 不兼容）已实现并集成，实物接线保留为后续扩展
- PCM5102 杜邦飞线连接下 48 kHz 存在位时钟信号完整性问题，稳定采样率确认为 44.1 kHz

## 技术要点索引

- 合成引擎结构与复音偷取策略：`src/synth.c`
- 音效引擎与预置参数校准：`src/fx_engine.h`、`tools/fx_test.cpp`
- FLAC 解码与 24 bit 位深缩放（发声问题定位全过程）：`src/flacmini.c`、`docs/FLACMINI-开发进度.md`
- 断流“低水位循环锁定”机理与启动阈值修复：`tools/render_diag.cpp`
- 四线程模型与事件队列：`docs/SYSTEM_ARCHITECTURE.md`
- 演进过程（Web Audio 原型 → 算法仿真 → QEMU → 实物）：`prototype/`、`sim/`

## 许可与致谢

本项目为西安电子科技大学计算机科学与技术学院嵌入式方向综合工程设计课程作品（2026–2027）。
`httplib.h`（cpp-httplib）与 `minimp3.h` 遵循各自第三方许可随仓库分发。
