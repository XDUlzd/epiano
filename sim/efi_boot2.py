# -*- coding: utf-8 -*-
"""efi_boot2.py —— 通过双向串口 TCP 与 EFI Shell/系统交互，完成引导并装公钥"""
import socket, time, sys, threading

SER = ("127.0.0.1", 4545)
buf = b""
log = open(r"D:\epiano_sim\serial_live.log", "ab")
lock = threading.Lock()

def reader(sock):
    global buf
    while True:
        try:
            d = sock.recv(4096)
            if not d:
                break
            with lock:
                buf += d
                log.write(d)
                log.flush()
        except OSError:
            break

def wait_for(pat, timeout, quiet=False):
    """等待串口输出中出现指定模式（追加式，不丢历史）"""
    global buf
    t0 = time.time()
    start = 0
    while time.time() - t0 < timeout:
        with lock:
            data = buf
        idx = data.find(pat.encode(), start)
        if idx >= 0:
            start = idx + len(pat)
            if not quiet:
                print('  seen: %r' % pat)
            return True
        time.sleep(1)
    print('  TIMEOUT waiting for %r' % pat)
    return False

def send(s):
    s.sendall((s2 + "\r").encode() if False else s.encode())

def main():
    s = socket.create_connection(SER, timeout=5)
    t = threading.Thread(target=reader, args=(s,), daemon=True)
    t.start()
    print('[1] waiting for EFI Shell prompt (up to 120s)...')
    if not wait_for('Shell>', 120):
        sys.exit(1)
    time.sleep(8)  # 等 startup.nsh 倒计时结束
    print('[2] sending boot command...')
    s.sendall(b"fs0:\\efi\\debian\\grubaa64.efi\r")
    time.sleep(3)
    s.sendall(b"\r")  # 可能需要额外回车
    print('[3] waiting for system boot (login prompt, up to 180s)...')
    if not wait_for('login:', 180, quiet=True):
        print('last 300 bytes of serial:')
        with lock:
            print(buf[-300:].decode('utf-8', errors='replace'))
        sys.exit(2)
    print('[4] logging in...')
    time.sleep(2)
    s.sendall(b"user\r")
    wait_for('Password:', 30)
    s.sendall(b"lzd20041021\r")
    time.sleep(3)
    s.sendall(b"echo LOGIN_OK && uname -a\r")
    if wait_for('LOGIN_OK', 20, quiet=True):
        print('=== LOGGED IN, installing SSH public key ===')
        # 读取宿主机公钥并写入 authorized_keys
        import os, glob
        pubs = glob.glob(os.path.expanduser('~/.ssh/*.pub'))
        if pubs:
            pub = open(pubs[0]).read().strip()
            cmd = ("mkdir -p ~/.ssh && chmod 700 ~/.ssh && grep -qF '%s' ~/.ssh/authorized_keys 2>/dev/null "
                   "|| echo '%s' >> ~/.ssh/authorized_keys; chmod 600 ~/.ssh/authorized_keys; echo KEY_OK"
                   % (pub, pub))
            s.sendall(cmd.encode() + b"\r")
            wait_for('KEY_OK', 20, quiet=True)
            print('public key installed:', pubs[0])
        else:
            print('no local public key found; will keep using password')
    print('DONE - serial console session kept open in background')

if __name__ == '__main__':
    main()
