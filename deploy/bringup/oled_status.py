# oled_status.py —— SSD1306 OLED 状态显示 bring-up 测试（luma.oled）
# 用法：python3 oled_status.py
# 后续整合时：本脚本的 render() 改为读取电子琴主程序的状态 JSON/共享内存
from luma.core.interface.serial import i2c
from luma.oled.device import ssd1306
from luma.core.render import canvas
from PIL import ImageFont
import time

serial = i2c(port=1, address=0x3C)
device = ssd1306(serial, width=128, height=64)

try:
    font_big = ImageFont.truetype(
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf", 22)
except Exception:
    font_big = ImageFont.load_default()

def render(lines):
    with canvas(device) as draw:
        draw.text((0, 0), lines[0], fill="white", font=font_big)
        y = 28
        for ln in lines[1:]:
            draw.text((0, y), ln, fill="white")
            y += 12

if __name__ == "__main__":
    print("OLED ready. Showing status demo for 5 s ...")
    t0 = time.time()
    while time.time() - t0 < 5:
        render(["ePiano", "wave:Piano  poly:0", "lat:--ms cpu:--%",
                             "xrun:0  net:OFF"])
        time.sleep(0.5)
    render(["ePiano", "bring-up OK", "", ""])
    print("done")
