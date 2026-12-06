# 实物 bring-up 操作手册（按顺序执行，每步通过再进下一步）

> 硬件平台：树莓派（4B 或 3B+ 均适用，40 针引脚与 overlay 相同）+ PCM5102 + PAM8403/喇叭
> + 4x4 矩阵键盘 + EC11×2 + SSD1306 OLED
> 系统：Raspberry Pi OS **Bookworm** Lite (64-bit)
> ⚠️ 在 Raspberry Pi Imager 里选择操作系统时用 "Choose specific release"，
>    选 Bookworm 版本——**不要装最新版（Trixie）**：本手册全部命令与 libgpiod 1.6
>    API 均按 Bookworm 核实（Trixie 的 libgpiod 为 2.x，API 不兼容）。

## 阶段 0：烧录系统与基础配置（无需任何外设）

1. PC 上用 Raspberry Pi Imager → Choose OS → Other specific-purpose OS /
   Raspberry Pi OS (other) → **Raspberry Pi OS Lite (64-bit), Bookworm 版本**
2. 烧录界面右下角"齿轮"预配置：
   - 主机名 `epiano`，启用 SSH（密码认证）
   - 用户名 `pi`，设置密码
   - Wi-Fi 名称与密码（2.4G 频段）
   - 时区 Asia/Shanghai
3. SD 卡插入树莓派，Type-C（3B+ 为 micro-USB）上电，先不接其它外设
4. PC 上 `ssh pi@epiano`（或 `ssh pi@<路由器查到的IP>`）连入
5. `sudo apt update && sudo apt full-upgrade -y && sudo reboot`

**通过标准**：SSH 可连入，`uname -m` 显示 `aarch64`。

## 阶段 1：编译环境与合成核心移植

```bash
sudo apt install -y build-essential git python3-pip libasound2-dev alsa-utils \
                    libgpiod-dev gpiod i2c-tools
# 编译并运行仿真阶段已验证的合成核心（迁移自 仿真方案/code/）
gcc -O2 -Wall -I../common -o synth_test main_linux.c ../common/synth.c -lm -lpthread -lasound
./synth_test --null 30   # 空跑 30s，确认渲染块耗时 < 5.33ms
```

**通过标准**：渲染块最大耗时 < 5.33 ms（256 帧预算）。

## 阶段 2：OLED 状态屏（I2C）

1. 断电接线：OLED VCC→3.3V(物理1)，GND→GND(9)，SDA→GPIO2/SDA1(3)，SCL→GPIO3/SCL1(5)
2. 追加 `config.txt.additions` 阶段 2 两行到 `/boot/firmware/config.txt`，`sudo reboot`
3. 验证：

```bash
i2cdetect -y 1        # 0x3C 处应出现 OLED
# Bookworm 上用 apt 安装（绕过 pip 的 venv 限制）：
sudo apt install -y python3-luma.oled
python3 oled_status.py   # 显示"ePiano Ready"
```

**通过标准**：OLED 点亮并显示文字。

## 阶段 3：I2S 音频通路（PCM5102）

1. **到手先查模块背面 4 组焊盘**（社区高频坑，未焊/焊错会无声或失真）：
   FLT=L、DEMP=L、XSMT=H、FMT=L（FMT=L 选 I2S 格式，最关键）；
   未预焊的需要补焊（一行锡桥即可）
2. 断电接线（PCM5102 模块 6 线）：
   - VIN→5V(2)，GND→GND(6)
   - BCK→GPIO18(12)，LRCK(WS)→GPIO19(35)，DIN→GPIO21(40)
   - **SCK→GND（关键！不接地=无声或严重失真**，模块靠内部 PLL 自产时钟）
   - 模块 L/R 接 GND（左声道模式）；模块蓝灯亮=供电正常
3. 追加 `dtoverlay=hifiberry-dac` 与 `dtparam=audio=off` 到
   `/boot/firmware/config.txt`，`sudo reboot`
4. 验证：

```bash
aplay -l                        # 应出现 card 0: sndrpihifiberry
speaker-test -D hw:sndrpihifiberry,0 -c 2 -r 48000 -F S16_LE -t sine
```

5. 功放 PAM8403：IN_L 接 DAC 输出 L，GND 共地，VCC 5V，接 8Ω 喇叭
   （注意：sndrpihifiberry 无硬件音量，音量由软件控制——本设计在混音器里做）

**通过标准**：扬声器发出清晰正弦音，无持续底噪（轻微底噪属正常）。

**排错顺序**（对应三大已知坑）：
① SCK 是否接地 → ② 背面焊盘 FMT 是否为 L → ③ `aplay -l` 里是否还有板载/
HDMI 声卡（audio=off 未生效则 PCM 接口被占，报 Device or resource busy）→
④ 杜邦线松动 / PAM8403 供电 5V≥1A。

## 阶段 4：矩阵键盘（GPIO）

1. 断电接线（8 线）：行 R1-R4 → GPIO5/6/13/16（物理 29/31/33/36），列 C1-C4 → GPIO17/22/23/24（物理 11/15/16/18）
2. 编译运行测试程序：

```bash
gcc -O2 -Wall -o keypad_test keypad_gpiod.c -lgpiod
./keypad_test    # 逐键按下：终端打印行列与 MIDI 音符号；同时按多键验证消鬼
```

**通过标准**：16 键一一对应，无重复触发；同列双键同按无误报（消鬼逻辑验证）。

## 阶段 5：旋转编码器（GPIO 中断）

接线：编码器1 A→GPIO25(22) B→GPIO26(37) SW→GPIO4(7)；编码器2 A→GPIO27(13) B→GPIO12(32) SW→GPIO7(26)；COM→GND。
用 `gpiomon` 验证脉冲后，整合进键盘扫描线程（A/B 状态机四倍频）。

**通过标准**：旋转一圈计数值 ±96（24 脉冲×4 倍频）量级正确，无跳数。

## 阶段 6：整机整合与实时性配置

1. SCHED_FIFO / mlockall 权限（方式一：PAM，SSH 登录会话生效，开发期推荐）：

```bash
sudo tee /etc/security/limits.d/audio.conf <<'EOF'
@audio   -   rtprio     95
@audio   -   memlock    unlimited
EOF
sudo usermod -a -G audio $USER
# 注销重新 SSH 登录后生效；nice 对实时调度无意义，无需配置
```

（方式二：systemd 服务自启动时用，验收前部署）：

```bash
sudo systemctl edit user@1000.service
#   [Service]
#   LimitRTPRIO=95
#   LimitMEMLOCK=infinity
sudo systemctl restart user@1000.service
```

2. 验证权限：`bash selftest.sh 6`（应显示 rtprio 上限 95、memlock unlimited）

3. 运行整合版电子琴（合成核心 + 键盘 + OLED + Web）：

```bash
./epiano &      # SCHED_FIFO 生效时启动日志会打印 "rtprio OK"
curl http://localhost:8080/api/status   # Web 控制台验证
```

4. 延迟标定：GPIO20 接示波器 CH1，功放输出接 CH2，按键测端到端延迟

**通过标准**：演奏延迟 ≤20ms（示波器实测）；30 分钟连续演奏无不可恢复 XRUN。

## 阶段 7：验收演示彩排

按"单音→和弦→快速乐段→音色切换→编码器调参→Web 远程控制→断网演奏"流程完整走一遍并录屏。
