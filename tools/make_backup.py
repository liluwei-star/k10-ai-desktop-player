# -*- coding: utf-8 -*-
"""
K10 固件备份打包器（精确顶层清单口径）

【为什么是「精确顶层清单」而不是整工程 walk】
  历史踩坑（2026-12-23）：整工程 os.walk('.') 会把
    · tools/ffmpeg.zip         83 MB
    · tools/ffmpeg_bundle.zip  83 MB   （与上面同一份内容的副本）
    · .tmp_diff/  logs/  pc/run/ffmpeg.exe  等运行时产物
  一并打进包里 → 单个包膨胀到 216 MB。
  改成「按顶层清单精确取 + 排除运行时产物」后稳定在 ~19 MB / 1601 文件，
  与历史基线包 `K10_电台屏AI块按来源显隐_自取3分钟_20261223_184643.zip`
  （19,170,378 B / 1601 文件）逐项一致。

【口径】
  顶层固定项：.gitignore README.md docs include partitions.csv pc
              platformio.ini src tasks tools
  外加：根目录所有 *.md（开发过程记录）
  排除目录：.pio .git backups __pycache__ build dist run .tmp_diff logs
  排除后缀：.exe
  排除文件：tools/ffmpeg.zip  tools/ffmpeg_bundle.zip

用法：
  python tools/make_backup.py [包名前缀]
  例：python tools/make_backup.py K10_电台状态标志对齐
"""
import os
import sys
import zipfile
import datetime
import hashlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_DIR = os.path.join(ROOT, "backups")
STAMP = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
PREFIX = sys.argv[1] if len(sys.argv) > 1 else "K10_主页定稿"
NAME = "%s_%s.zip" % (PREFIX, STAMP)

TOP_ITEMS = [
    ".gitignore", "README.md", "docs", "include", "partitions.csv",
    "pc", "platformio.ini", "src", "tasks", "tools",
]
# 目录名黑名单（任何层级都排除）
SKIP_DIRS = {
    ".pio", ".git", "backups", "__pycache__", "build", "dist",
    "run", ".tmp_diff", "logs",
}
# 后缀黑名单
SKIP_EXT = {".exe"}
# 相对路径黑名单（顶层固定项里的构建期尾包）
SKIP_FILES = {
    "tools/ffmpeg.zip",
    "tools/ffmpeg_bundle.zip",
}


def collect():
    files = []
    for top in TOP_ITEMS:
        p = os.path.join(ROOT, top)
        if os.path.isfile(p):
            files.append(top)
            continue
        if not os.path.isdir(p):
            continue
        for dp, dns, fns in os.walk(p):
            dns[:] = [d for d in dns if d not in SKIP_DIRS]
            for fn in fns:
                full = os.path.join(dp, fn)
                rel = os.path.relpath(full, ROOT).replace("\\", "/")
                if os.path.splitext(fn)[1].lower() in SKIP_EXT:
                    continue
                if rel in SKIP_FILES:
                    continue
                files.append(rel)
    # 根目录所有 *.md（开发过程记录随包走）
    for fn in os.listdir(ROOT):
        if fn.endswith(".md") and os.path.isfile(os.path.join(ROOT, fn)):
            files.append(fn)
    return sorted(set(files))


def main():
    os.makedirs(OUT_DIR, exist_ok=True)
    out_path = os.path.join(OUT_DIR, NAME)
    files = collect()

    h = hashlib.sha256()
    with zipfile.ZipFile(out_path, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for rel in files:
            z.write(os.path.join(ROOT, rel), rel)
            with open(os.path.join(ROOT, rel), "rb") as fh:
                for chunk in iter(lambda: fh.read(65536), b""):
                    h.update(chunk)

    # 打包后自检：所有条目 CRC 正常
    with zipfile.ZipFile(out_path) as z:
        bad = z.testzip()
        if bad is not None:
            print("CRC 校验失败:", bad)
            sys.exit(1)

    print("files :", len(files))
    print("path  :", out_path)
    print("size  :", os.path.getsize(out_path), "bytes")
    print("sha256:", h.hexdigest())
    print("crc   : OK")


if __name__ == "__main__":
    main()
