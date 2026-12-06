@echo off
REM ============================================================
REM start_raspi.bat —— raspi3b 机型（树莓派部署流程预演）
REM 用途：验证"树莓派启动链 + config.txt + 部署脚本"——与实物相同的
REM       系统镜像在仿真的树莓派 3 上启动。注意：此机型无声卡、无 GPIO，
REM       只做部署预演，不替代 virt 机型的功能仿真。
REM
REM 前置文件（与本脚本同目录）：
REM   2024-xx-raspios-bookworm-arm64-lite.img   Raspberry Pi Imager 烧录用镜像
REM     （用 Imager 预配置 SSH/WiFi 后，再从烧录好的 SD 卡根目录拷出）
REM   kernel8.img + bcm2710-rpi-3-b.dtb
REM     从烧录好的 SD 卡 boot 分区直接拷贝（保证与镜像版本配套）
REM
REM 已知问题排错：
REM   卡在启动 logo：追加 earlycon=pl011,0x3f201000 看串口输出定位
REM   root 找不到：确认 root=/dev/mmcblk0p2 与镜像分区一致（部分镜像为 p2）
REM   新版镜像内核 6.12+ 在 raspi3b 上若异常：换 2024-05-03 版 Bookworm 镜像
REM ============================================================
set QEMU_BIN=C:\Program Files\qemu
set WORK=%~dp0

"%QEMU_BIN%\qemu-system-aarch64.exe" ^
  -M raspi3b -m 1024 ^
  -kernel "%WORK%kernel8.img" ^
  -dtb "%WORK%bcm2710-rpi-3-b.dtb" ^
  -drive file="%WORK%raspios-bookworm-arm64-lite.img",format=raw,if=sd ^
  -append "rw earlycon=pl011,0x3f201000 console=ttyAMA0 root=/dev/mmcblk0p2 rootwait" ^
  -serial stdio -usb -device usb-kbd ^
  -nic user,hostfwd=tcp::2223-:22

REM 登录后与实物树莓派操作完全一致（SSH: ssh -p 2223 pi@localhost）：
REM   验证 config.txt 解析、apt 安装、部署脚本执行
REM   （无声卡/GPU/USB 外设模型 —— 验证范围仅限部署链）
