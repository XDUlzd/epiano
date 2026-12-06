@echo off
REM ============================================================
REM qemu_stop.bat —— 优雅关闭仿真虚拟机
REM 优先走 SSH 关机（已配免密则全自动；否则提示输一次密码），
REM 超时未退出再强制结束（qcow2 有日志文件系统，强杀安全但最后手段）。
REM ============================================================
echo 正在通知虚拟机关机...
ssh -p 2222 -o ConnectTimeout=4 -o BatchMode=yes user@localhost "sudo poweroff" 2>nul
if errorlevel 1 (
  echo [!] SSH 免密不可用（可能未配置或需输密码），10 秒后无响应将强制结束。
)

set /a n=0
:wait
timeout /t 2 >nul
tasklist /fi "imagename eq qemu-system-aarch64.exe" | find /i "qemu-system-aarch64" >nul
if errorlevel 1 goto done
set /a n+=1
if %n% lss 10 goto wait

echo 优雅关机超时，强制结束 QEMU...
taskkill /f /im qemu-system-aarch64.exe >nul 2>&1
:done
echo 虚拟机已关闭（epiano 亦随之停止）。
pause
