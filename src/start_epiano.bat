@echo off
cd /d "%~dp0"
rem 先结束旧实例：避免新旧实例同时发声、或端口被旧实例占用
rem 导致浏览器连到旧代码（旧音色/旧噪声）
taskkill /f /im epiano_sim.exe >nul 2>&1
timeout /t 1 >nul
start "ePiano" /b epiano_sim.exe --sim
timeout /t 2 >nul
start http://localhost:8080/
echo ePiano started (WASAPI). If it makes sound, you are hearing the NEW code.
echo Normal exit: press X in the console, or run stop_epiano.bat
pause
