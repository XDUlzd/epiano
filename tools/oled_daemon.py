#!/usr/bin/env python3
# oled_daemon.py —— OLED 边车进程（实物树莓派上运行）
# 读取主程序每 500ms 写入的 /tmp/epiano_status.json，
# 用 luma.oled 在 SSD1306 (I2C 0x3C) 上显示 4 行状态，
# 版式与 Web 控制台的"虚拟 OLED"完全一致。
#
# 安装（Bookworm，apt 版避开 venv）：sudo apt install -y python3-luma.oled
# 运行：python3 oled_daemon.py &
import json, time, os, socket
from luma.core.interface.serial import i2c
from luma.oled.device import ssd1306
from luma.core.render import canvas

STATUS = "/tmp/epiano_status.json"

serial = i2c(port=1, address=0x3C)
device = ssd1306(serial, width=128, height=64)

def get_ip():
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("10.153.62.1", 80))   # 不实际发包，仅让系统选择路由出口 IP
        ip = s.getsockname()[0]
        s.close()
        return ip
    except Exception:
        return "?"

def read_status():
    try:
        with open(STATUS) as f:
            return json.load(f)
    except Exception:
        return {}

def render(st):
    with canvas(device) as d:
        d.text((0,  0), st.get("wave", "Piano"), fill=255)
        d.text((0, 14), "poly:%d" % st.get("voices", 0), fill=255)
        d.text((0, 28), "lat:%.1fms" % st.get("latency_ms", 0), fill=255)
        d.text((0, 42), "cpu:%d%% xrun:%d" % (st.get("cpu_percent", 0),
                                              st.get("xruns", 0)), fill=255)
        d.text((0, 56), "IP:%s" % get_ip(), fill=255)

print("oled daemon started (i2c1 @0x3C)")
while True:
    st = read_status()
    if st:
        try:
            render(st)
        except Exception as e:
            print("render error:", e)
    time.sleep(0.5)
