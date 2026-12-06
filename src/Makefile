# Makefile —— epiano 整合主程序
# Windows（MinGW g++）上运行 make win；Linux（QEMU 虚拟机 / 树莓派）上运行 make sim / make rpi。
# 前置：httplib.h 已在本目录（从 jsdelivr CDN 下载）
#
# 目标：
#   make win      Windows 仿真：stdin 注入 + waveOut 四缓冲（本机演示）
#   make sim      仿真模式：stdin 注入 + ALSA default（QEMU virt 验证用）
#   make rpi      实物模式：libgpiod 键盘/编码器 + ALSA hw:sndrpihifiberry
#   make clean
#
# 实时权限（运行前一次性配置，见 bringup 手册阶段 6）：
#   /etc/security/limits.d/audio.conf:  @audio - rtprio 95 / @audio - memlock unlimited

CXX      = g++
CXXFLAGS = -O2 -std=c++17 -Wall -I.
SRCS     = main_epiano.cpp synth.c

win: $(SRCS) synth.h httplib.h
	$(CXX) $(CXXFLAGS) -o epiano_sim.exe $(SRCS) -lws2_32 -lwinmm -lole32 -luuid -lpthread

sim: $(SRCS) synth.h httplib.h
	$(CXX) $(CXXFLAGS) -DWITH_ALSA -o epiano $(SRCS) -lasound -lpthread

rpi: $(SRCS) encoder.c synth.h httplib.h
	$(CXX) $(CXXFLAGS) -DWITH_ALSA -DUSE_GPIOD -o epiano main_epiano.cpp synth.c encoder.c -lasound -lFLAC -lpthread

clean:
	rm -f epiano epiano_sim.exe *.o /tmp/epiano_status.json

.PHONY: win sim rpi clean
