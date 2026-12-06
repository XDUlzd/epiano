#!/bin/bash
# USB 声卡一键切换脚本：编译新代码 + 配置默认音频输出到 USB 声卡 + 重启服务
cd /home/epiano-sim/epiano || exit 1

echo "=== [1/3] 编译新版（ALSA 输出改为 default 设备） ==="
make rpi || { echo "编译失败"; exit 1; }

echo "=== [2/3] 配置默认音频输出 → USB 声卡 ==="
# 按卡名引用而不是卡号：USB 声卡的编号随枚举顺序变化（插上后是 card 2，card 1 是 HDMI）
printf 'pcm.!default {\n    type plug\n    slave.pcm "hw:CARD=Device"\n}\n' | sudo tee /etc/asound.conf

echo "=== [3/3] 重启电子琴服务 ==="
sudo systemctl restart epiano.service
sleep 2
systemctl is-active epiano.service

echo "=== 完成：音频输出已切换到 USB 声卡 ==="
