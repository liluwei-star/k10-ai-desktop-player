#!/usr/bin/env python3
"""把 pc/push_quote_ai.py 打包成单文件可执行 exe。

产物：pc/dist/K10PushQuoteAI.exe（约 15~25MB，含 requests/urllib3/certifi）
中间产物：pc/build/pyi/（可随时删）
密钥不打包：exe 从同级（或 --config 指定目录）读 config.json / secrets.json。

用法：
  C:/Python/Python311/python.exe tools/build_push_exe.py
"""
from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PC = ROOT / "pc"
ENTRY = PC / "push_quote_ai.py"
DIST = PC / "dist"
WORK = PC / "build" / "pyi"
NAME = "K10PushQuoteAI"


def main() -> int:
    if not ENTRY.is_file():
        print(f"[build] 找不到入口脚本: {ENTRY}")
        return 1

    # 清理上一轮中间产物，避免缓存串味
    if WORK.exists():
        shutil.rmtree(WORK, ignore_errors=True)
    DIST.mkdir(parents=True, exist_ok=True)

    cmd = [
        sys.executable, "-m", "PyInstaller",
        "--onefile",                 # 单文件，方便直接复制/双击
        "--console",                 # 保留控制台，方便看推送日志
        "--clean",
        "--name", NAME,
        "--distpath", str(DIST),
        "--workpath", str(WORK),
        "--specpath", str(WORK),
        # 密钥/配置不进包
        "--exclude-module", "tkinter",
        "--exclude-module", "unittest",
        "--exclude-module", "pydoc",
        "--exclude-module", "numpy",
        "--exclude-module", "PIL",
        # k10_discovery 是在 main() 里动态 import 的，PyInstaller 静态分析看不到，
        # 必须显式声明 hidden-import，否则 exe 跑到自动发现那步会 ImportError。
        "--hidden-import", "k10_discovery",
        "--paths", str(PC),
        str(ENTRY),
    ]
    print("[build]", " ".join(cmd))
    rc = subprocess.call(cmd)
    if rc != 0:
        print(f"[build] PyInstaller 失败 rc={rc}")
        return rc

    exe = DIST / f"{NAME}.exe"
    if not exe.is_file():
        print(f"[build] 未生成 exe: {exe}")
        return 1
    size_mb = exe.stat().st_size / 1024 / 1024
    print(f"[build] 完成: {exe}  ({size_mb:.1f} MB)")
    print("[build] 用法: exe 放磁盘任何位置双击都行，配置固定在 %APPDATA%\\K10Push\\，然后:")
    print(f"        {exe.name}                  # 双击 = 常驻推送（每 60 秒一轮）")
    print(f"        {exe.name} --once           # 只推一次")
    print(f"        {exe.name} --loop 60        # 每 60 秒推一次")
    return 0


if __name__ == "__main__":
    sys.exit(main())
