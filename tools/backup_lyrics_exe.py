#!/usr/bin/env python3
"""把 K10 歌词推送工程的【当前工作状态】打包成带时间戳的 ZIP 备份。

备份名：K10_歌词推送exe_<时间戳>.zip

★★★ 打包策略（有意取舍）★★★
  【全量包含】
    · src/ include/ tasks/ assets/ lib/ docs/     设备端固件源码
    · pc/*.py                                     PC 端全部 Python 源码
    · tools/*.py                                  全部工具脚本
    · pc/dist/K10Lyrics.exe                       最终产物（单 EXE）
    · pc/config.json pc/secrets.json              配置
    · 顶层 *.log / logs/                          运行日志（诊断线索）

  【排除】
    · tools/ffmpeg.exe (217MB)  —— 可从 gyan.dev 重新下载，
                                  且已压缩进 exe 尾部归档
    · tools/ffmpeg*.zip (83MB×2)—— 同上（构建时重新生成）
    · pc/build/                  —— PyInstaller 中间缓存，可重建
    · pc/__pycache__/            —— Python 缓存
    · backups/                   —— 历史备份（避免递归套娃）
    · pc/dist/K10Lyrics_old*.exe —— 旧版本产物
    · 大体积日志（>2MB 的 *.log）

用法：
  C:/Python/Python311/python.exe tools/backup_lyrics_exe.py
  C:/Python/Python311/python.exe tools/backup_lyrics_exe.py --out "D:/某目录"
"""
from __future__ import annotations

import argparse
import datetime as _dt
import os
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# ---- 排除规则 ----
EXCLUDE_DIRS = {
    "backups",          # 历史备份，避免递归
    "__pycache__",
    ".git",
    "build",            # PyInstaller 中间缓存
    ".pio",             # PlatformIO 构建缓存（可重建）
    ".vscode",
}
EXCLUDE_FILES = {
    "ffmpeg.exe",       # 217MB，可重新下载
    "ffmpeg.zip",
    "ffmpeg_bundle.zip",
}
EXCLUDE_SUFFIX = (".exe.old",)
MAX_LOG = 2 * 1024 * 1024   # 单个日志超过 2MB 就跳过


def _should_skip_dir(name: str) -> bool:
    return name in EXCLUDE_DIRS


def _should_skip_file(p: Path) -> bool:
    if p.name in EXCLUDE_FILES:
        return True
    if p.name.endswith(EXCLUDE_SUFFIX):
        return True
    # 旧的 exe 产物（K10Lyrics_old*.exe）
    if p.name.startswith("K10Lyrics_old"):
        return True
    # 顶层超大日志
    if p.suffix == ".log" and p.stat().st_size > MAX_LOG:
        return True
    return False


def _safe_arcname(rel: Path) -> str | None:
    """把相对路径转成 zip 内部可用的名字。

    工程里存在一个 GBK 误解码的 .md 文件名（含 U+DCxx 代理项），
    这类路径在 zipfile 里会直接抛 UnicodeEncodeError。
    → 检测到 surrogate 就返回 None，由调用方改名。
    """
    s = str(rel)
    try:
        s.encode("utf-8")
        return s
    except UnicodeEncodeError:
        return None


def collect() -> list[tuple[Path, Path]]:
    """返回 [(磁盘路径, zip 内相对路径)] 列表。"""
    out: list[tuple[Path, Path]] = []
    for dirpath, dirnames, filenames in os.walk(ROOT):
        d = Path(dirpath)
        # 就地裁剪目录
        dirnames[:] = [x for x in dirnames if not _should_skip_dir(x)]
        for fn in filenames:
            p = d / fn
            try:
                if _should_skip_file(p):
                    continue
                rel = p.relative_to(ROOT)
            except Exception:
                continue
            out.append((p, rel))
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="", help="输出目录（默认放工程同级）")
    ap.add_argument("--name", default="", help="ZIP 文件名（不含 .zip）")
    args = ap.parse_args()

    ts = _dt.datetime.now().strftime("%Y%m%d_%H%M%S")
    base = args.name or f"K10_歌词推送exe_{ts}"

    outdir = Path(args.out) if args.out else ROOT.parent
    outdir.mkdir(parents=True, exist_ok=True)
    zpath = outdir / f"{base}.zip"

    items = collect()
    print(f"[backup] 待打包 {len(items)} 个文件 → {zpath}")

    n = 0
    total = 0
    with zipfile.ZipFile(zpath, "w", zipfile.ZIP_DEFLATED,
                         compresslevel=6) as z:
        for p, rel in items:
            # ★ zip 内部路径必须是合法 UTF-8；
            #   工程里有个 GBK 误解码的 md 文件名（含 surrogate），
            #   直接 write 会抛 UnicodeEncodeError。
            #   → 这类文件统一改名成 <原名>.txt 的安全形式。
            arc = _safe_arcname(rel)
            if arc is None:
                try:
                    arc = (str(rel).encode("utf-8", "replace")
                           .decode("utf-8", "replace"))
                except Exception:
                    arc = "unreadable_name"
            try:
                z.write(p, arc)
                n += 1
                total += p.stat().st_size
            except Exception as exc:
                # ★ 同上：异常信息本身也可能含乱码 → 绝不能直接 print
                try:
                    print(f"  [skip] {type(exc).__name__}")
                except Exception:
                    pass
        # 附带一份说明
        try:
            z.writestr("备份说明.txt",
                       f"备份时间: {_dt.datetime.now():%Y-%m-%d %H:%M:%S}\n"
                       f"工程根目录: {ROOT}\n"
                       f"文件数: {n}\n"
                       f"原始体积: {total/1024/1024:.1f} MB\n\n"
                       f"排除项（可重建/可重新下载）:\n"
                       f"  tools/ffmpeg.exe (217MB)、tools/ffmpeg*.zip (83MB)\n"
                       f"  pc/build/ (PyInstaller 中间缓存)、pc/__pycache__/\n"
                       f"  backups/ (历史备份)、pc/dist/K10Lyrics_old*.exe\n"
                       f"  >2MB 的 *.log\n")
        except Exception:
            pass

    size_mb = zpath.stat().st_size / 1024 / 1024
    print(f"[backup] 完成: {zpath.name}  ({size_mb:.1f} MB, {n} 个文件)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
