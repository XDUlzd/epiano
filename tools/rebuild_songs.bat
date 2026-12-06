@echo off
rem 一键更新示范曲歌单：新增曲目后（改好 songs.json 并放入 .mid）双击本文件
cd /d "%~dp0"
echo [1/3] 由 songs.json 生成乐谱数据...
python midi2song.py songs.json
if errorlevel 1 ( echo [FAIL] 数据生成失败，检查 songs.json 与 .mid 文件 & pause & exit /b 1 )
echo [2/3] 重新编译...
cd ..
taskkill /f /im epiano_sim.exe >nul 2>&1
timeout /t 1 >nul
g++ -O2 -std=c++17 -Wall -I. -o epiano_sim.exe main_epiano.cpp synth.c -lws2_32 -lwinmm -lole32 -luuid -lpthread -static
if errorlevel 1 ( echo [FAIL] 编译失败 & pause & exit /b 1 )
echo [3/3] 重启电子琴...
start "ePiano" /b epiano_sim.exe --sim
timeout /t 2 >nul
start http://localhost:8080/
echo 歌单已更新，浏览器将自动打开
pause
