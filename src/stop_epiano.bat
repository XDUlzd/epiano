@echo off
rem 一键停止后台运行的 epiano_sim.exe（正常退出可在程序窗口按 x）
taskkill /f /im epiano_sim.exe 2>nul
if %errorlevel%==0 (
    echo ePiano stopped.
) else (
    echo ePiano is not running.
)
pause
