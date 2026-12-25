#!/usr/bin/env python3
"""把 pc/k10_lyric_main.py 打包成单文件可执行 exe（K10Lyrics.exe）。

★★★ 产物特性 ★★★
  · 单文件：拷到磁盘任何位置双击即可，不依赖相邻文件
  · 不依赖固定路径：配置 %APPDATA%\\K10Lyrics\\，
                    日志/锁/ffmpeg %LOCALAPPDATA%\\K10Lyrics\\runtime\\
  · 秒开：ffmpeg 走【尾部归档按需解压】，不随 PyInstaller 每次启动解压

★★★ 为什么 ffmpeg 不用 --add-binary ★★★
  PyInstaller onefile 每次启动都会把随包文件解压到 %TEMP%\\_MEIxxxxxx。
  ffmpeg 有 200MB+ → 每次启动写 200MB 临时文件 →
  ① 启动要十几秒  ② 极易触发杀软行为扫描（本项目 rc=5 的嫌疑之一）。

  → 改成：构建时把 ffmpeg.zip 追加到 exe 末尾（尾部归档），
    运行时【首次】才解压到固定缓存目录，之后永久复用。

用法：
  C:/Python/Python311/python.exe tools/build_lyrics_exe.py
  C:/Python/Python311/python.exe tools/build_lyrics_exe.py --skip-ffmpeg
"""
from __future__ import annotations

import os
import shutil
import struct
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PC = ROOT / "pc"
ENTRY = PC / "k10_lyric_main.py"
DIST = PC / "dist"
WORK = PC / "build" / "pyi_lyrics"
NAME = "K10Lyrics"
TAIL_MAGIC = b"K10T"

# ffmpeg 来源优先级：essentials（体积小，功能够）> 本地 full_build
FFMPEG_ESS_ZIP = ROOT / "tools" / "ffmpeg_ess.zip"
FFMPEG_LOCAL = ROOT / "tools" / "ffmpeg.exe"
FFMPEG_WINGET = Path(
    "C:/Users/<username>/AppData/Local/Microsoft/WinGet/Packages/"
    "Gyan.FFmpeg_Microsoft.Winget.Source_8wekyb3d8bbwe/"
    "ffmpeg-8.1.1-full_build/bin/ffmpeg.exe")


def _log(msg: str) -> None:
    print(f"[build] {msg}", flush=True)


def _prepare_ffmpeg() -> Path | None:
    """准备 ffmpeg.zip（返回 zip 路径）；失败返回 None。"""
    # ① 已有 essentials zip
    if FFMPEG_ESS_ZIP.is_file():
        try:
            with zipfile.ZipFile(FFMPEG_ESS_ZIP) as z:
                names = [n for n in z.namelist()
                         if n.lower().endswith("ffmpeg.exe")
                         and "ffplay" not in n.lower()
                         and "ffprobe" not in n.lower()]
            if names:
                _log(f"使用 essentials 包: {FFMPEG_ESS_ZIP.name}")
                return FFMPEG_ESS_ZIP
        except Exception as exc:
            _log(f"essentials zip 不可用: {exc}")

    # ② 本地 full_build → 自己打 zip
    src = FFMPEG_LOCAL if FFMPEG_LOCAL.is_file() else FFMPEG_WINGET
    if src.is_file():
        out = ROOT / "tools" / "ffmpeg_bundle.zip"
        _log(f"打包本地 ffmpeg: {src} ({src.stat().st_size/1048576:.0f} MB)")
        with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
            z.write(src, "ffmpeg.exe")
        _log(f"→ {out.name} ({out.stat().st_size/1048576:.0f} MB)")
        return out

    _log("找不到 ffmpeg，跳过尾部归档（exe 将从 PATH 找 ffmpeg）")
    return None


def _append_tail(exe: Path, zpath: Path) -> None:
    """把 zip 追加到 exe 末尾（尾部归档格式）。

    ★ 格式 ★
      [zip 数据][magic "K10T"(4B)][归档长度(4B, 小端)]
    ★ 为什么魔数放【数据后面】★
      PyInstaller 在 "Fixing EXE headers" 阶段会在文件【末尾】再写一段
      它自己的尾巴（cookie / 大小表），所以追加的 zip 不在文件最末尾。
      → 运行时从尾往前【扫描】魔数定位，而不是假设它在文件末尾。
      → 魔数在数据后面，扫描时先命中它，再据长度回推数据起点。
    """
    data = zpath.read_bytes()
    with exe.open("ab") as f:
        f.write(data)
        f.write(TAIL_MAGIC)
        f.write(struct.pack("<I", len(data)))
    _log(f"已追加尾部归档: {len(data)/1048576:.1f} MB")


def main() -> int:
    skip_ff = "--skip-ffmpeg" in sys.argv
    if not ENTRY.is_file():
        _log(f"找不到入口脚本: {ENTRY}")
        return 1

    if WORK.exists():
        shutil.rmtree(WORK, ignore_errors=True)
    DIST.mkdir(parents=True, exist_ok=True)

    cmd = [
        sys.executable, "-m", "PyInstaller",
        "--onefile",                 # 单文件
        "--console",                 # 保留控制台（--foreground 看日志）
        "--clean",
        "--name", NAME,
        "--distpath", str(DIST),
        "--workpath", str(WORK),
        "--specpath", str(WORK),
        # 排除不需要的大件（numpy 必须保留！音频指纹要用）
        # ⚠ pydoc / unittest 【不能排除】★
        #   scipy.ndimage → scipy._lib._array_api → scipy._lib.docscrape → pydoc
        #   scipy._lib._array_api → numpy.testing → unittest
        #   这两个是 scipy 的【真实运行时依赖】，排除后 exe 跑到识曲那一步
        #   就会直接抛 ModuleNotFoundError 崩溃（实测踩过两次）。
        #   它们都是标准库、体积很小，留着最省事。
        "--exclude-module", "tkinter",
        "--exclude-module", "PIL",
        "--exclude-module", "PyQt5",
        "--exclude-module", "PyQt6",
        "--exclude-module", "matplotlib",
        # ★★★ 必须排除的「大依赖」★★★
        #   numpy 会把 torch / numba / sympy 等【可选加速依赖】一起拖进来
        #   （实测 torch 单独就 2137 个模块、PKG 膨胀到 258MB）。
        #   本项目只用 numpy 的数组运算 + 傅里叶指纹，完全不需要这些。
        #   ⚠ scipy 【不能排除】：k10_lyrics.extract_peaks 用它的
        #     maximum_filter / uniform_filter 做星座峰提取，
        #     注释里明确记录过「手写 numpy 版本不等价 → 网易云识曲零命中」。
        "--exclude-module", "torch",
        "--exclude-module", "torchgen",
        "--exclude-module", "numba",
        "--exclude-module", "llvmlite",
        "--exclude-module", "sympy",
        "--exclude-module", "networkx",
        "--exclude-module", "sphinx",
        "--exclude-module", "docutils",
        "--exclude-module", "pytest",
        "--exclude-module", "IPython",
        "--exclude-module", "jupyter",
        "--exclude-module", "pandas",
        "--exclude-module", "sklearn",
        "--exclude-module", "setuptools",
        "--exclude-module", "pip",
        "--exclude-module", "pkg_resources",
        "--exclude-module", "mpmath",
        "--exclude-module", "elftools",
        "--exclude-module", "paramiko",
        "--exclude-module", "aiohttp",
        "--exclude-module", "cryptography",
        # 动态 import / 同目录模块，显式声明避免漏打
        "--hidden-import", "k10_lyrics",
        "--hidden-import", "k10_runtime",
        "--hidden-import", "k10_stream_lyrics",
        "--hidden-import", "k10_http",
        "--hidden-import", "k10_discovery",
        # scipy.ndimage → numpy.testing → unittest（必须显式带上）
        "--hidden-import", "unittest",
        "--hidden-import", "numpy.testing",
        "--paths", str(PC),
        str(ENTRY),
    ]
    _log(" ".join(cmd))
    rc = subprocess.call(cmd)
    if rc != 0:
        _log(f"PyInstaller 失败 rc={rc}")
        return rc

    exe = DIST / f"{NAME}.exe"
    if not exe.is_file():
        _log(f"未生成 exe: {exe}")
        return 1

    if not skip_ff:
        zp = _prepare_ffmpeg()
        if zp is not None:
            _append_tail(exe, zp)

    size_mb = exe.stat().st_size / 1024 / 1024
    _log(f"完成: {exe}  ({size_mb:.1f} MB)")
    _log(f"用法: 放磁盘任何位置双击即可；配置固定在 %APPDATA%\\{NAME}\\")
    _log(f"      {exe.name} --foreground   # 前台看日志")
    _log(f"      {exe.name} --stop         # 停止")
    _log(f"      {exe.name} --status       # 查看状态")
    return 0


if __name__ == "__main__":
    sys.exit(main())
