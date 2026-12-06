@echo off
REM ============================================================
REM qemu_start.bat —— 一键启动仿真虚拟机 + 自动打开 Web 控制台
REM 虚拟机内 epiano 已注册 systemd 自启（首次需先跑 setup_autostart.sh）
REM 流程：检查是否已在运行 -> 后台启动 QEMU -> 轮询等待服务就绪 -> 开浏览器
REM ============================================================
set QEMU_BIN=C:\Program Files\qemu
set EFI=%QEMU_BIN%\share\edk2-aarch64-code.fd

tasklist /fi "imagename eq qemu-system-aarch64.exe" | find /i "qemu-system-aarch64" >nul
if not errorlevel 1 (
  echo [!] QEMU 已在运行，直接打开 Web 控制台。
  start http://localhost:8081/
  pause
  exit /b 0
)

echo [1/2] 后台启动 QEMU 虚拟机（服务就绪约需 30~60 秒）...
start "ePiano-QEMU" /min "%QEMU_BIN%\qemu-system-aarch64.exe" ^
  -M virt -cpu cortex-a72 -smp 2 -m 2560 ^
  -bios "%EFI%" ^
  -device ramfb ^
  -device nec-usb-xhci -device usb-kbd ^
  -device intel-hda -device hda-duplex ^
  -drive if=none,file="D:\epiano_sim\debian12-arm64.qcow2",format=qcow2,id=hd0 ^
  -device virtio-blk-pci,drive=hd0 ^
  -nic user,hostfwd=tcp::2222-:22,hostfwd=tcp::8081-:8080 ^
  -accel tcg,thread=multi

echo [2/2] 等待虚拟机内 Web 服务就绪（每 3 秒探测一次，最长约 3 分钟）...
set /a n=0
:wait
timeout /t 3 >nul
curl -s -m 2 http://localhost:8081/api/status >nul 2>&1
if not errorlevel 1 goto ready
set /a n+=1
if %n% lss 60 goto wait
echo [FAIL] 3 分钟内服务未就绪：请恢复最小化的 QEMU 窗口查看虚拟机屏幕状态
echo        （正常情况下 epiano 已配置开机自启，无需手动干预）
pause
exit /b 1

:ready
echo 就绪！正在打开浏览器...
start http://localhost:8081/
echo 提示：QEMU 在后台最小化窗口运行；关闭虚拟机请运行 qemu_stop.bat
pause
