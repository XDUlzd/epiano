#!/bin/bash
# ============================================================
# setup_autostart.sh —— 虚拟机内一次性配置（在 QEMU 虚拟机里执行）
# 用途：编译 epiano（ALSA 版）并注册 systemd 开机自启，
#       之后 QEMU 一启动，Web 控制台即自动就绪。
# 用法：scp -P 2222 -r 实物制作/epiano user@localhost:~/epiano 后，
#       在虚拟机内执行 sudo bash ~/epiano/setup_autostart.sh（脚本自动探测路径）
# ============================================================
set -e
if [ -d /mnt/host/实物制作/epiano ]; then SRC=/mnt/host/实物制作/epiano
elif [ -d ~/epiano ]; then SRC=~/epiano
elif [ -d ./main_epiano.cpp ]; then SRC=$(pwd)
else echo "找不到 epiano 源码目录"; exit 1; fi  # 若无 9p，本脚本与 epiano/ 由 scp 传入 ~/ 并自动调整

echo "[1/4] 挂载 9p 共享目录..."
mount | grep -q /mnt/host || sudo mount -a

echo "[2/4] 确认编译依赖并编译（产物落回 PC 侧 epiano/ 目录）..."
sudo apt-get install -y build-essential libasound2-dev alsa-utils curl >/dev/null
make -C "$SRC" sim

echo "[3/4] 注册 systemd 开机自启服务..."
sudo tee /etc/systemd/system/epiano.service >/dev/null <<'EOF'
[Unit]
Description=ePiano (embedded Linux, ALSA + Web console)
After=sound.target
Wants=sound.target

[Service]
WorkingDirectory=/mnt/host/实物制作/epiano
ExecStart=/mnt/host/实物制作/epiano/epiano --sim
Restart=always
RestartSec=2

[Install]
WantedBy=multi-user.target
EOF
sudo systemctl daemon-reload
sudo systemctl enable --now epiano

echo "[4/4] 验证（应输出 status JSON）..."
sleep 2
systemctl --no-pager status epiano | head -5
curl -s http://localhost:8080/api/status && echo && echo "OK: 配置完成，QEMU 启动即自动提供 Web 服务"
