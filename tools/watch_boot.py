#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""复位设备并持续监听串口，抓启动日志 + 崩溃检测。
用法: python tools/watch_boot.py <秒数> [命令...]
"""
import serial, sys, time, re

dur = float(sys.argv[1]) if len(sys.argv) > 1 else 120
cmds = sys.argv[2:]

s = serial.Serial('COM13', 115200, timeout=0.05)
# 触发 ESP32 复位（K10 用 RTS/DTR）
try:
    s.dtr = False
    s.rts = True
    time.sleep(0.15)
    s.rts = False
except Exception as e:
    print("[host] reset failed: %s" % e)
time.sleep(0.5)
s.reset_input_buffer()
print("[host] COM13 已复位，监听 %ds" % dur)

t0 = time.time()
crash = 0
marks = []
while time.time() - t0 < dur:
    if s.in_waiting:
        chunk = s.read(s.in_waiting).decode('utf-8', 'ignore')
        sys.stdout.write(chunk)
        sys.stdout.flush()
        if 'rst:0xc' in chunk or 'task_wdt' in chunk or 'Aborting' in chunk:
            crash += 1
            marks.append(time.time() - t0)
    time.sleep(0.05)

for c in cmds:
    s.write((c + "\n").encode())
    print("[host] → %s" % c)
    time.sleep(1.0)

s.close()
print("\n[host] 结束。崩溃次数=%d 时刻=%s" % (crash, ["%.1f" % m for m in marks]))
