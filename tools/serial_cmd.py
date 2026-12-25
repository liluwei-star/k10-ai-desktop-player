#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""向 K10 发送一条串口命令并打印串口回显。

用法：
    python tools/serial_cmd.py status
    python tools/serial_cmd.py ap
    python tools/serial_cmd.py wifi MySSID MyPassword

注意：
  * ESP32-S3 在打开 USB 串口的瞬间会因为 RTS/DTR 被拉低而复位，
    这是芯片的正常行为、不是固件 bug。所以这里显式把 dtr/rts 置 False，
    避免每次调试都把设备重启一遍（那会打断正在跑的推送任务）。
  * 打开串口后先等 0.6s，避开开机日志，再发命令。
"""
import sys
import time

try:
    import serial
except ImportError:
    print("需要 pyserial：pip install pyserial")
    sys.exit(2)

PORT = "COM13"
BAUD = 115200


def main():
    cmd = " ".join(sys.argv[1:]).strip()
    if not cmd:
        print(__doc__)
        sys.exit(1)
    s = serial.Serial(PORT, BAUD, timeout=0.2)
    try:
        s.dtr = False
        s.rts = False
        time.sleep(0.8)
        s.reset_input_buffer()
        s.write((cmd + "\n").encode("utf-8"))
        s.flush()
        deadline = time.time() + 6.0
        out = []
        while time.time() < deadline:
            line = s.readline()
            if not line:
                continue
            txt = line.decode("utf-8", "replace").rstrip()
            if txt:
                print(txt)
                out.append(txt)
        if not out:
            print("(串口无回显)")
    finally:
        s.close()


if __name__ == "__main__":
    main()
