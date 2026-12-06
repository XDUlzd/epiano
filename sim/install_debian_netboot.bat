@echo off
REM ============================================================
REM install_debian_netboot.bat —— 网络安装 Debian 12 (Bookworm) 到虚拟机
REM 无需下载 ISO！安装器内核/initrd 已预取（netboot 目录），软件包安装时从 TUNA 拉取。
REM 前置：QEMU 11.1.0 已安装（C:\Program Files\qemu）
REM 工作目录：D:\epiano_sim（虚拟机磁盘 ~8GB 也在此处，不占 C 盘）
REM ============================================================
set QEMU_BIN=C:\Program Files\qemu
set WORK=D:\epiano_sim\
set EFI=%QEMU_BIN%\share\edk2-aarch64-code.fd

REM 首次运行：创建 qcow2 虚拟磁盘（8GB，动态增长）
if not exist "%WORK%debian12-arm64.qcow2" (
  "%QEMU_BIN%\qemu-img.exe" create -f qcow2 "%WORK%debian12-arm64.qcow2" 8G
)

echo Starting Debian installer (ramfb window) ...
"%QEMU_BIN%\qemu-system-aarch64.exe" ^
  -M virt -cpu cortex-a72 -smp 4 -m 2048 ^
  -bios "%EFI%" ^
  -device ramfb ^
  -device nec-usb-xhci -device usb-kbd -device usb-tablet ^
  -device intel-hda -device hda-duplex ^
  -kernel "%WORK%netboot\linux" ^
  -initrd "%WORK%netboot\initrd.gz" ^
  -drive if=none,file="%WORK%debian12-arm64.qcow2",format=qcow2,id=hd0 ^
  -device virtio-blk-pci,drive=hd0 ^
  -nic user,hostfwd=tcp::2222-:22,hostfwd=tcp::8080-:8080 ^
  -accel tcg,thread=multi

echo.
echo Installer exited. If this window closes too fast to read errors,
echo run this .bat from a cmd window instead of double-clicking.
pause
