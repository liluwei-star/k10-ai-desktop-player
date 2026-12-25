# -*- coding: utf-8 -*-
"""可靠地停止所有 K10 歌词服务实例（Windows）。

★ 为什么需要这个 ★
  本轮踩过的坑：僵尸服务实例持续拉流 → CDN 限流 → 新实例起不来。
  而 ps -W 的列位在不同环境下不一致，用 awk 取 PID 经常取错，
  导致「以为杀掉了，其实没杀掉」。
  → 这里用 PowerShell CIM 精确匹配命令行，含 ffmpeg 子进程。

用法：
  /c/Python/Python311/python pc/k10_stop_service.py
"""
from __future__ import annotations

import subprocess
import sys

PS = (
    "$procs = Get-CimInstance Win32_Process | Where-Object { "
    "  ($_.Name -eq 'python.exe' -and $_.CommandLine -like '*k10_stream_lyrics*') -or "
    "  ($_.Name -eq 'ffmpeg.exe' -and $_.CommandLine -like '*qtfm.cn*') -or "
    "  ($_.Name -eq 'ffmpeg.exe' -and $_.CommandLine -like '*cnr.cn*') -or "
    "  ($_.Name -eq 'ffmpeg.exe' -and $_.CommandLine -like '*xmcdn.com*') }; "
    "$procs | ForEach-Object { Write-Output $_.ProcessId }"
)


def find_pids() -> list[int]:
    try:
        r = subprocess.run(["powershell", "-NoProfile", "-Command", PS],
                           capture_output=True, text=True, errors="replace",
                           timeout=60)
        return [int(x) for x in (r.stdout or "").split()
                if x.strip().isdigit()]
    except Exception as exc:
        print(f"枚举进程失败: {type(exc).__name__}: {exc}")
        return []


def main() -> int:
    pids = find_pids()
    if not pids:
        print("没有正在运行的歌词服务/ffmpeg 实例")
        return 0
    for pid in pids:
        try:
            subprocess.run(["taskkill", "/PID", str(pid), "/F"],
                           capture_output=True, timeout=30)
            print(f"已终止 PID {pid}")
        except Exception as exc:
            print(f"终止 PID {pid} 失败: {exc}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
