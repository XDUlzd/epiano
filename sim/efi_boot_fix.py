# -*- coding: utf-8 -*-
"""efi_boot_fix.py —— 经 QEMU monitor 注入键盘，从 EFI Shell 手动引导 Debian"""
import telnetlib, time, sys, socket

MON = ("127.0.0.1", 4444)
SERIAL = r"D:\epiano_sim\serial.log"
CMD = r"fs0:\efi\debian\grubaa64.efi"

# 字符 -> QEMU sendkey 键名
KEYMAP = {
    'a': 'a', 'b': 'b', 'c': 'c', 'd': 'd', 'e': 'e', 'f': 'f', 'g': 'g',
    'h': 'h', 'i': 'i', 'j': 'j', 'k': 'k', 'l': 'l', 'm': 'm', 'n': 'n',
    'o': 'o', 'p': 'p', 'q': 'q', 'r': 'r', 's': 's', 't': 't', 'u': 'u',
    'v': 'v', 'w': 'w', 'x': 'x', 'y': 'y', 'z': 'z',
    '0': '0', '1': '1', '2': '2', '3': '3', '4': '4', '5': '5',
    '6': '6', '7': '7', '8': '8', '9': '9',
    ':': 'shift-semicolon', '\\': 'backslash', '.': 'dot', '-': 'minus',
    '/': 'slash', ' ': 'spc',
}

def wait_shell(timeout=90):
    print('waiting for EFI Shell in serial log...')
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            data = open(SERIAL, 'r', errors='ignore').read()
            if 'Shell>' in data:
                print('EFI Shell prompt found')
                time.sleep(1)
                return True
        except FileNotFoundError:
            pass
        time.sleep(2)
    return False

def send_monitor(tn, cmd):
    tn.write(cmd.encode() + b'\n')
    time.sleep(0.15)

def main():
    if not wait_shell():
        print('ERROR: EFI Shell not seen'); sys.exit(1)
    # 倒计时（5 秒 startup.nsh）后才会停在 Shell> 提示符，多等一会
    time.sleep(7)
    tn = telnetlib.Telnet(*MON, timeout=5)
    time.sleep(0.5)
    tn.read_very_eager()
    print('typing boot command via monitor sendkey...')
    for ch in CMD:
        k = KEYMAP[ch]
        send_monitor(tn, 'sendkey ' + k)
    send_monitor(tn, 'sendkey ret')
    time.sleep(2)
    tn.write(b'quit\n')
    tn.close()
    print('boot command sent, watching serial for kernel output...')
    t0 = time.time()
    last_len = 0
    while time.time() - t0 < 120:
        time.sleep(5)
        try:
            data = open(SERIAL, 'r', errors='ignore').read()
        except FileNotFoundError:
            continue
        if len(data) > last_len:
            new = data[last_len:]
            last_len = len(data)
            tail = new.strip().replace('\n', ' | ')
            print('+', tail[:150])
            if 'Login:' in data or 'login:' in data:
                print('SYSTEM BOOTED (login prompt seen)')
                sys.exit(0)
    print('timeout waiting for boot (check serial log)')

if __name__ == '__main__':
    # telnetlib 在 3.13 移除，3.8 存在
    main()
