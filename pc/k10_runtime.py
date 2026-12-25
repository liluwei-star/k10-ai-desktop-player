# -*- coding: utf-8 -*-
"""K10 歌词服务 —— 运行时路径与资源解析（源码模式 / 单文件 exe 模式通用）。

★★★ 为什么要这个模块 ★★★
  PyInstaller 单文件模式下：
    · `__file__` 指向【临时解压目录】（%TEMP%\_MEIxxxxxx），进程结束即删
    → 任何「往 exe 同目录写文件」的行为都会失败或写到临时目录
    · `sys.executable` 才是 exe 本身的路径
    · `sys._MEIPASS` 指向本次解压的资源目录（可读）

  所以本模块统一提供三个概念：
    ① APP_DIR   —— 【可写】的工作目录（放日志、锁文件、ffmpeg 解压缓存）
    ② RES_DIR   —— 【只读】的随包资源目录（ffmpeg.exe 等）
    ③ data_dir()—— 用户配置目录 %APPDATA%\\K10Lyrics

  目录约定（与 K10PushQuoteAI.exe 保持同风格）：
    源码模式：APP_DIR = exe/py 所在目录（pc/）
    exe 模式：APP_DIR = %LOCALAPPDATA%\\K10Lyrics\\runtime
              （不写在 exe 旁边 → 避免「Program Files 无写权限」
                和「exe 被移动/删除后数据丢失」）
"""
from __future__ import annotations

import os
import shutil
import struct
import sys
import zipfile
from pathlib import Path

APP_NAME = "K10Lyrics"

# ★★★ 尾部归档（self-extracting tail archive）★★★
#   ★ 实际布局（实测）★
#     [PyInstaller bootloader + PKG][我的 zip 数据][PyInstaller 追加的尾部]
#   注意：PyInstaller 在 "Fixing EXE headers" 阶段会在文件【末尾】再写一段
#   它自己的尾巴（cookie / 大小表），所以我追加的 zip 并【不在文件最末尾】。
#   → 因此不能从文件尾往前读固定长度，必须【从尾往前扫描魔数】。
#
#   格式（我追加的那段）：
#     [zip 数据][magic "K10T"(4B)][归档长度(4B, 小端)]
#   → 从文件末尾往前逐段找 magic，读出长度后即可定位归档起点。
#
#   ★ 为什么不用 PyInstaller 的 --add-binary ★
#     onefile 模式每次启动都会把随包文件解压到 %TEMP%\_MEIxxxxxx。
#     ffmpeg.zip 有 83MB → 每次启动都要写 83MB 临时文件，
#     启动慢 + 极易触发杀软行为扫描（上一轮 rc=5 的嫌疑之一）。
#     改成尾部归档后：ffmpeg 只在【首次】运行时解压到固定缓存目录，
#     之后永久复用 → 启动回到秒开。
TAIL_MAGIC = b"K10T"
TAIL_ARCHIVE_NAME = "ffmpeg.zip"


def is_frozen() -> bool:
    """是否运行在 PyInstaller 打包环境里。"""
    return bool(getattr(sys, "frozen", False))


def res_dir() -> Path:
    """随包资源目录（只读）。"""
    if is_frozen():
        # PyInstaller 6.x: sys._MEIPASS
        p = getattr(sys, "_MEIPASS", None)
        if p:
            return Path(p)
        return Path(sys.executable).resolve().parent
    return Path(__file__).resolve().parent


def app_dir() -> Path:
    """可写的工作目录（保证存在）。"""
    if is_frozen():
        base = os.environ.get("LOCALAPPDATA") or os.environ.get("APPDATA")
        d = Path(base) / APP_NAME / "runtime" if base else \
            Path.home() / f".{APP_NAME}"
    else:
        d = Path(__file__).resolve().parent
    try:
        d.mkdir(parents=True, exist_ok=True)
    except Exception:
        pass
    return d


def data_dir() -> Path:
    """用户配置目录 %APPDATA%\\K10Lyrics（与 K10PushQuoteAI 同风格）。"""
    appdata = os.environ.get("APPDATA") or os.environ.get("XDG_CONFIG_HOME")
    if appdata:
        d = Path(appdata) / APP_NAME
    else:
        d = Path.home() / ".config" / APP_NAME
    try:
        d.mkdir(parents=True, exist_ok=True)
    except Exception:
        pass
    return d


def resource_path(name: str) -> Path:
    """取随包资源的绝对路径（不保证存在）。"""
    return res_dir() / name


def extract_bundled(name: str, dest_dir: Path | None = None) -> Path:
    """把随包资源【解压/复制】到可写目录，返回可用路径。

    ★ 为什么需要 ★
      ffmpeg 有 200MB+，PyInstaller onefile 会在每次启动时把它
      解压到临时目录 —— 每次启动多花好几秒。
      → 改成【首次解压到固定缓存目录】，之后直接复用，
        启动速度回到「秒开」。

    ★ 使用顺序 ★
      1. 缓存目录里已有且大小一致 → 直接用（秒启）
      2. 否则从资源目录复制过去 → 用
      3. 复制失败 → 回退用资源目录里的原件（临时目录，可读可执行）
    """
    src = resource_path(name)
    if not src.exists():
        return src
    if not is_frozen():
        return src                       # 源码模式：直接用原文件
    if dest_dir is None:
        dest_dir = app_dir() / "bin"
    try:
        dest_dir.mkdir(parents=True, exist_ok=True)
    except Exception:
        return src
    dst = dest_dir / name
    try:
        if dst.exists() and dst.stat().st_size == src.stat().st_size:
            return dst                   # ★ 缓存命中 → 秒启
    except Exception:
        pass
    # 解压：优先用 PyInstaller 提供的 _MEIPASS（已是解压态）
    try:
        tmp = dst.with_suffix(dst.suffix + ".part")
        shutil.copy2(src, tmp)
        os.replace(tmp, dst)
        return dst
    except Exception:
        try:
            if dst.exists():
                dst.unlink()
        except Exception:
            pass
        return src                       # 兜底：直接用临时目录里的原件


# ================================================================
#  尾部归档：自解压资源（替代 PyInstaller --add-binary）
# ================================================================

def _exe_path() -> Path:
    """exe 自身路径（源码模式下就是脚本路径）。"""
    if is_frozen():
        return Path(sys.executable).resolve()
    return Path(__file__).resolve()


def read_tail_archive() -> Path | None:
    """定位 exe 尾部的 zip 归档，返回其缓存文件路径；没有则返回 None。

    ★ 原理 ★
      构建时把 zip 追加到 exe 末尾，格式：
          [zip 数据][magic "K10T"(4B)][归档长度(4B, 小端)]
      但 PyInstaller 会在之后再追加自己的尾部 → 归档不在文件最末尾。
      → ① 先看文件最后 8 字节是不是 magic+长度；
        ② 不匹配就往前扫描找 magic。
    """
    exe = _exe_path()
    try:
        size = exe.stat().st_size
        if size < 8:
            return None

        def _locate(abs_pos: int) -> bytes | None:
            """在 abs_pos 处读 magic+长度，并回读归档数据。

            ★ 偏移公式 ★
              布局是 [zip 数据][magic(4B)][长度(4B)]
              → magic 在 abs_pos，长度在 abs_pos+4
              → 数据起点 = abs_pos - alen
              （注意：不是 abs_pos + 8 - alen，那是【数据在前】的布局，
                会导致切出的 zip 整体偏移 8 字节 → header_offset 变负数
                → zipfile 读取时报 OSError: Invalid argument）
            """
            try:
                with exe.open("rb") as f:
                    f.seek(abs_pos)
                    head = f.read(8)
                    if len(head) < 8 or head[:4] != TAIL_MAGIC:
                        return None
                    alen = struct.unpack("<I", head[4:])[0]
                    if not (0 < alen <= size):
                        return None
                    start = abs_pos - alen
                    if start < 0:
                        return None
                    f.seek(start)
                    data = f.read(alen)
                return data if len(data) == alen else None
            except Exception:
                return None

        # ① 最直接：文件最后 8 字节
        data = _locate(size - 8)
        # ② 兜底：PyInstaller 追加了自己的尾巴 → 往前扫描
        if data is None:
            window = 65536
            start = max(0, size - window)
            with exe.open("rb") as f:
                f.seek(start)
                blob = f.read(size - start)
            pos = blob.rfind(TAIL_MAGIC)
            while pos >= 0:
                data = _locate(start + pos)
                if data is not None:
                    break
                blob = blob[:pos]
                pos = blob.rfind(TAIL_MAGIC)
        if data is None:
            return None

        cache = app_dir() / "cache"
        cache.mkdir(parents=True, exist_ok=True)
        zp = cache / TAIL_ARCHIVE_NAME
        if not (zp.exists() and zipfile.is_zipfile(zp)):
            tmp = zp.with_suffix(".zip.part")
            tmp.write_bytes(data)
            os.replace(tmp, zp)
        return zp
    except Exception:
        return None


def extract_tail_member(member: str, out_name: str | None = None,
                        dest_dir: Path | None = None) -> Path | None:
    """从尾部归档里取出某个文件，解压到缓存目录，返回路径。

    ★ 幂等 ★
      目标已存在且大小一致 → 直接返回（秒启）。
    """
    zp = read_tail_archive()
    if zp is None or not zp.exists():
        return None
    if dest_dir is None:
        dest_dir = app_dir() / "bin"
    dest_dir.mkdir(parents=True, exist_ok=True)
    out_name = out_name or member
    dst = dest_dir / out_name
    try:
        with zipfile.ZipFile(zp) as z:
            try:
                info = z.getinfo(member)
            except KeyError:
                return None
            # 缓存命中：大小一致直接复用
            try:
                if dst.exists() and dst.stat().st_size == info.file_size:
                    return dst
            except Exception:
                pass
            tmp = dst.with_suffix(dst.suffix + ".part")
            with z.open(info) as src, tmp.open("wb") as out:
                shutil.copyfileobj(src, out, 1024 * 1024)
            os.replace(tmp, dst)
            return dst
    except Exception:
        try:
            if dst.exists():
                dst.unlink()
        except Exception:
            pass
        return None
