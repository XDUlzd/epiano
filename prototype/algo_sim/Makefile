# Makefile —— 电子琴 SIL 仿真（QEMU ARM64 Linux / PC Linux 通用）
# 用法:
#   make          编译 synth_sil（含 ALSA 支持，需要 libasound2-dev）
#   make noalsa   编译无 ALSA 版本（仅 --wav / --null 模式）
#   make wav      编译并执行层级 0 (MIL) 验证: 渲染 8s 测试序列 + 自动分析
#   make clean

CC      = gcc
CFLAGS  = -O2 -Wall -I../common
LDLIBS  = -lm -lpthread -lasound
OBJS    = main_linux.c ../common/synth.c

all: synth_sil

synth_sil: $(OBJS) ../common/synth.h
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDLIBS)

noalsa: $(OBJS) ../common/synth.h
	$(CC) $(CFLAGS) -DNO_ALSA -o synth_sil $(OBJS) -lm -lpthread

wav: synth_sil
	./synth_sil --wav test_scale.wav 8
	python3 analyze_wav.py test_scale.wav

clean:
	rm -f synth_sil test_scale.wav out.txt
