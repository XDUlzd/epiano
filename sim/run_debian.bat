@echo off
REM ============================================================
REM run_debian.bat —— 日常启动（系统装好后用这个，从磁盘 EFI 引导）
REM 端口转发：宿主 2222 -> 虚机 22 (SSH)；宿主 8080 -> 虚机 8080 (Web 控制台)
REM 9p 共享：PC 代码目录直通虚拟机 /mnt/host（改码即编译，免拷贝）
REM ============================================================
set QEMU_BIN=C:\Program Files\qemu
set WORK=D:\epiano_sim\
set EFI=%QEMU_BIN%\share\edk2-aarch64-code.fd
REM 9p 共享的 PC 侧目录（按需修改）
set SHARE=C:\Users\李志东\Desktop\嵌入式综合工程设计

"%QEMU_BIN%\qemu-system-aarch64.exe" ^
  -M virt -cpu cortex-a72 -smp 4 -m 2048 ^
  -bios "%EFI%" ^
  -device ramfb ^
  -device nec-usb-xhci -device usb-kbd ^
  -device intel-hda -device hda-duplex ^
  -drive if=none,file="%WORK%debian12-arm64.qcow2",format=qcow2,id=hd0 ^
  -device virtio-blk-pci,drive=hd0 ^
  -virtfs local,path="%SHARE%",mount_tag=hostsrc,security_model=none,id=hostsrc ^
  -nic user,hostfwd=tcp::2222-:22,hostfwd=tcp::8080-:8080 ^
  -accel tcg,thread=multi

echo.
echo QEMU exited. If this window closes too fast to read errors,
echo run this .bat from a cmd window instead of double-clicking.
pause
