<p align="center">
  <img src="docs/img/banner.png" alt="ePiano banner" width="960">
</p>

<h3 align="center">基于树莓派的嵌入式 Linux 实时多音色电子琴</h3>

<p align="center">
  自研参数化合成引擎 · FLAC/MP3 播放 · 实时音效引擎 · Web 控制台 · Android 客户端 · OLED 状态屏
</p>

<p align="center">
  <img src="https://img.shields.io/badge/platform-Raspberry%20Pi%203B%2B-C51A4A?logo=raspberrypi&logoColor=white" alt="platform">
  <img src="https://img.shields.io/badge/OS-Debian%20ARM64%20(Linux)-6C8EBF?logo=linux&logoColor=white" alt="os">
  <img src="https://img.shields.io/badge/language-C%2B%2B17%20%2F%20C-00599C?logo=cplusplus&logoColor=white" alt="lang">
  <img src="https://img.shields.io/badge/audio-ALSA%20%C2%B7%20I2S%20DAC%20%C2%B7%20A2DP-3B9E63" alt="audio">
  <img src="https://img.shields.io/badge/app-Kotlin%20%2F%20Jetpack%20Compose-7F52FF?logo=android&logoColor=white" alt="app">
  <img src="https://img.shields.io/badge/%E9%9F%B3%E8%89%B2-3%20%E7%A7%8D%20%C2%B7%20%E5%A4%8D%E9%9F%B3%2016-F0A202" alt="tones">
  <img src="https://img.shields.io/badge/%E9%9F%B3%E6%95%88-7%20%E7%A7%8D%E9%A2%84%E7%BD%AE%20EQ%2F%E5%8A%A0%E5%AE%BD%2F%E6%B7%B7%E5%93%8D-8E44AD" alt="fx">
</p>

---

在 Raspberry Pi 3B+（Raspberry Pi OS / Debian 系 64 位 ARM）上实现的实时多音色电子琴：自研参数化合成引擎 + Linux ALSA 音频子系统 + 多页面 Web 控制台 + Android 客户端，开机自启、独立运行，手机/电脑浏览器接入即可演奏。

<p align="center">
  <img src="docs/img/fig_overall.png" alt="系统总体架构" width="860"><br>
  <sub>系统总体架构：四线程并行、事件队列解耦、多通道输出</sub>
</p>

## ✨ 功能特性

| 模块 | 说明 |
|:---|:---|
| 🎹 **实时合成演奏** | 参数化加法合成（基频 + 3 次谐波分音叠加、三段包络、动态低通塑造音色明暗），钢琴/弦乐/管风琴 3 种音色、16 复音语音池（低包络优先复音偷取）、软限幅防削波；2048 点查表正弦 + 线性插值替代 `sin()`，渲染 CPU 占用降低约 60% |
| 🎼 **示范曲自动演奏** | 内置 4 首 MIDI 转换曲目（《花之舞》《卡农》《致爱丽丝》《克罗地亚狂想曲》，约一万个音符事件），支持播放/暂停/进度跳播，可与手动弹奏实时混合发声 |
| 💿 **无损音乐播放** | 自研 `flacmini` 轻量 FLAC 解码 + `minimp3` MP3 解码；任意采样率线性插值重采样；24 bit 音源位深右移缩放；Hi-Res 母带块级 AGC + 切歌增益复位 |
| 🎛️ **实时音效引擎** | RBJ EQ → M/S 立体声加宽 → Freeverb 混响，7 种预置一键切换，双链按块交叉渐变无咔声 |
| 🌐 **Web 控制台** | 主页/演奏页/播放器页三页面，移动端自适应；页面 zlib 压缩内嵌于二进制，树莓派零文件依赖 |
| 📱 **Android 客户端** | UDP 广播自动发现、远程演奏、音乐点播（HTTP Range 流式）、落键音游、设置同步 |
| 🖥️ **OLED 状态屏** | SSD1306 边车进程实时显示音色/复音/块耗时/CPU/断流计数 |
| 🔊 **多输出通道** | PCM5102 I2S DAC / USB 声卡 / 蓝牙耳机 A2DP，运行时切换，蓝牙自动切换回退 |
| ⚙️ **设置持久化** | 音量/音效/输出设备/播放模式重启不丢，损坏自动回默认 |
| 📡 **一键联网** | `connect` 命令免密连热点并显示访问地址，配合 UDP 广播发现，App 零配置接入 |

<p align="center">
  <img src="docs/img/fig_web_piano.png" alt="Web 演奏页" width="420">&nbsp;&nbsp;
  <img src="docs/img/fig_web_player_mobile.png" alt="移动端播放器" height="330"><br>
  <sub>Web 演奏页（25 键双八度，鼠标/电脑键盘/触摸弹奏）与移动端播放器页</sub>
</p>

## 🔊 声音是怎么合成的

<p align="center">
  <img src="docs/img/fig_signal_chain.png" alt="渲染块信号链" width="860"><br>
  <sub>渲染块信号链：合成 → 混音 → AGC → 音量 → 陷波 → 音效 → 软限幅 → 16 bit 输出</sub>
</p>

每个活动语音由 **基频与 2/3/4 次谐波分音叠加** 构成频谱骨架，**三段包络**（线性起音 → 指数衰减余音 → 指数释放）塑形时间演化，**动态低通**让声音从"敲击明亮"滑向"余音温润"，多语音求和后经软限幅防削波——三种音色只是同一参数模型的不同参数组。

<p align="center">
  <img src="docs/img/fig_fx_chain.png" alt="音效引擎链路" width="820"><br>
  <sub>音效引擎：EQ（RBJ 双二阶）→ M/S 立体声加宽 → Freeverb 混响（8 梳状 + 4 全通）</sub>
</p>

## 🖥️ 硬件与部署

<p align="center">
  <img src="docs/img/fig_pcm_wiring.png" alt="PCM5102 接线" width="760"><br>
  <sub>PCM5102 I2S 接线：两个实物调试中逐项排查定位的硬件要点（SCK 必须接地、XSMT 必须拉高）</sub>
</p>

| PCM5102 | 树莓派 3B+ | 说明 |
|---------|-----------|------|
| BCK / LRCK / DIN | GPIO18 / 19 / 21 | I2S 三线（树莓派官方音频引脚） |
| **SCK** | **GND** | **必须接地**（内部时钟基准，悬空完全无声） |
| **XSMT** | **3.3 V** | **必须拉高**（默认悬空为软静音） |

模拟输出经 3.5 mm 线路输出接 PAM8403 D 类功放驱动音箱。完整 bring-up 手册与自检脚本见 [`deploy/bringup/`](deploy/bringup/)。

<details>
<summary><b>📦 目录结构（点开查看逐文件说明）</b></summary>

```
epiano/
├── src/                             主程序（核心代码）
│   ├── main_epiano.cpp              ★ 主程序：四线程调度、事件队列、HTTP 服务、音乐播放、
│   │                                  输出设备选择、设置持久化、状态发布
│   ├── synth.c / synth.h            ★ 合成引擎：分音叠加、包络、动态低通、语音池、软限幅
│   ├── fx_engine.h                  ★ 音效引擎（纯头文件实现）：7 预置、双链交叉渐变
│   ├── flacmini.c / flacmini.h      FLAC 解码封装：逐帧流式解码、位深缩放
│   ├── minimp3.h                    MP3 解码（第三方单头库）
│   ├── encoder.c / encoder.h        EC11 编码器驱动（实物预留）
│   ├── httplib.h                    HTTP 服务（第三方单头库 cpp-httplib）
│   ├── song_data.h                  示范曲数据（tools/midi2song.py 生成）
│   ├── webui*.html                  Web 三页面源文件（演奏页/主页/播放器页）
│   ├── Makefile                     三模式构建：make win / sim / rpi
│   └── start/stop_epiano.bat        Windows 仿真启停
├── tools/                           开发与诊断工具（18 个）
│   ├── midi2song.py                 ★ MIDI → song_data.h 转换器
│   ├── fx_test.cpp                  音效预置离线校准（频响/混响时间测量）
│   ├── flacmini_test.c              FLAC 解码单元测试
│   ├── render_diag.cpp              渲染诊断：逐块峰值、断流复现
│   ├── embed_*.py / extract_webui.py   Web UI 内嵌/提取工具链
│   └── …                            设备探测、模拟服务器、验证程序、MIDI 源
├── deploy/                          树莓派部署
│   ├── epiano.service / epiano-v2.service   systemd 开机自启（基础版/实时调优版）
│   ├── oled.service + oled_daemon.py        OLED 状态显示
│   ├── connect / halt + sudoers-*           一键联网 / 安全关机 / 免密提权
│   ├── settings.json.example                设置持久化示例
│   └── bringup/                    首次点亮手册 + 通电自检脚本
├── android/                         Android 客户端（Kotlin + Compose，工程名 MusicClient）
├── sim/                             QEMU Linux 仿真环境（部署前中间验证层）
├── prototype/                       早期原型（Web Audio 原型 + C 算法仿真 + STM32 试验）
└── docs/                            架构文档、FLAC 开发记录、界面实拍图
```

带 ★ 的为自研核心代码。

</details>

<details>
<summary><b>🔨 构建与部署（点开查看）</b></summary>

**构建**（依赖 `g++` C++17；Linux 需 `libasound2-dev`，实物模式另需 `libflac-dev`）：

```bash
cd src
make win    # Windows 仿真（MinGW：stdin 注入 + waveOut）→ start_epiano.bat
make sim    # Linux 仿真（ALSA default，QEMU/任意 Linux）
make rpi    # 实物模式（树莓派：ALSA hw:sndrpihifiberry + GPIO 驱动）
```

三种模式共用同一份合成引擎源码，音频后端经条件编译替换。

**树莓派部署**（用户 `epiano-sim`，程序目录 `~/epiano`，曲库 `~/music`）：

```bash
cd ~/epiano && make rpi                                  # 1. 编译
cat deploy/bringup/config.txt.additions | sudo tee -a /boot/firmware/config.txt  # 2. 音频设备树
sudo apt install -y python3-luma.oled                    # 3. OLED 依赖
sudo cp deploy/epiano.service deploy/oled.service /etc/systemd/system/
sudo systemctl enable --now epiano oled                  # 4. 开机自启
sudo cp deploy/connect /usr/local/bin/ && sudo chmod +x /usr/local/bin/connect
sudo cp deploy/sudoers-connect /etc/sudoers.d/ && sudo chmod 440 /etc/sudoers.d/connect
connect                                                  # 5. 连热点，按提示用浏览器/App 访问
```

</details>

<details>
<summary><b>📊 实测数据与已知限制（点开查看）</b></summary>

**实测数据（树莓派 3B+ 实物）**：

| 指标 | 实测 |
|------|------|
| 音频链路 | 44.1 kHz / 16 bit / 立体声，2048 帧/块 |
| 渲染块处理耗时 | 峰值 4.81 ms（块时长 46.4 ms，余量充足） |
| 连续播放断流 | 修复前约 45 次/s → 修复后 60 s 播放 0 次 |
| 整机 CPU 占用 | 5% ~ 20%（含 Web 服务与音乐播放） |
| 复音 | 上限 16，8~10 复音连续演奏稳定 |
| 热点链路往返 | 平均 6 ms（App 演奏事件 → 设备出声） |

**已知限制**：

- **端到端发声延迟未达 20 ms 指标**：块驱动架构下稳态估算约 372~418 ms（块边界等待 + ALSA 缓冲排队）；渲染块处理耗时（峰值 4.81 ms）是另一口径。缩小 period/缓冲可压缩但需重新整定欠载风险
- **本地物理键盘未接线**：4×4 矩阵键盘与 EC11 编码器 GPIO 驱动（uAPI v2 直写 `/dev/gpiochip0`）已实现并集成，接线保留为后续扩展
- 杜邦飞线下 48 kHz 存在位时钟信号完整性问题，稳定采样率确认为 44.1 kHz

</details>

## 🕵️ 调试故事：那些图不会说谎的 bug

真实开发中定位问题的过程，比结果更能体现工程方法。三个典型 case：

<details>
<summary><b>案例一：断流的"低水位循环锁定"（-98.5% 断流率）</b></summary>

<p align="center">
  <img src="docs/img/fig_underrun.png" alt="断流机理与修复" width="860"><br>
</p>

验证阶段出现周期性爆音且一旦出现便持续存在。逐块输出峰值诊断发现：ALSA 欠载后若每次只写一个渲染块就重新开播，缓冲区永远停在"仅一块"的低水位——消费稍快即再次欠载，形成**循环锁定**，断流率与渲染块率同量级即为其证据。修复策略为把启动阈值设为整个缓冲：欠载恢复后一次性写满再开播。对照实测：40 s 同曲播放，断流从约 45 次/s 降到 0.23 次/s（**降幅 98.5%**），实物连续 60 s 播放断流 0 次。

</details>

<details>
<summary><b>案例二：24 bit FLAC 的"炸声之谜"（位深回绕）</b></summary>

<p align="center">
  <img src="docs/img/fig_24bit.png" alt="24bit 位深缩放" width="800"><br>
</p>

16 bit FLAC 播放正常、24 bit 母带却输出强烈炸声。定位：libFLAC 按原始位深输出 int32 样本（24 bit 占低 24 位），代码直接强转 `int16_t` 截断高位导致**数值回绕**（3 000 000 → 17 864，错误值随信号跳变）。修复：按 `bps−16` 右移缩放（24 bit 源 `>> 8`，8 bit 源左移 8 位提升动态利用），16 bit 路径 `shift=0` 输出逐位一致。完整定位过程见 `docs/FLACMINI-开发进度.md`。

</details>

<details>
<summary><b>案例三：从原型到实物的演进（为什么是现在这个架构）</b></summary>

<p align="center">
  <img src="docs/img/fig_evolution.png" alt="架构演进" width="820"><br>
</p>

项目并非一步到位：Web Audio 浏览器原型验证合成算法与听感 → C 算法仿真（含 STM32 可行性试验，最终选定树莓派路线）→ QEMU ARM64 仿真验证 Linux 环境可编译可发声 → Windows 原生仿真承担日常迭代 → 树莓派实物。四层共享同一份合成引擎源码，仅在 HAL 层切换实现——这套分层仿真体系在实物部署前提前暴露了 PCM5102 的 SCK/XSMT 硬件坑，显著压低了实物调试成本。

</details>

## 📄 许可与致谢

本项目为西安电子科技大学计算机科学与技术学院嵌入式方向综合工程设计课程作品（2026–2027）。
`httplib.h`（cpp-httplib）与 `minimp3.h` 遵循各自第三方许可随仓库分发。
