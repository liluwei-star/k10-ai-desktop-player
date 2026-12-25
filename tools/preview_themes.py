#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""按 include/theme.h 里的实际配色，渲染每款主题的配色样张 + AI 屏模拟图。

用途：
    · 主题配色是「肉眼判断」的设计项，光看十六进制很容易选出刺眼/看不清的配色；
      本脚本把每款主题的真实配色渲成 PNG，可以直接看效果再定稿。
    · 配色直接从 include/theme.h 解析（唯一权威来源），不会出现脚本与固件不同步。

用法：
    python tools/preview_themes.py            # 全部主题
    python tools/preview_themes.py 15 16 17   # 只看指定序号（0 起）
输出：
    docs/preview/themes_sheet.png     配色样张（每款一行色块）
    docs/preview/theme_<idx>_<name>.png  该主题的 AI 屏模拟（240x320）
"""
import re
import sys
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
THEME_H = ROOT / "include" / "theme.h"
OUT = ROOT / "docs" / "preview"

F16 = ImageFont.truetype(r"C:\Windows\Fonts\simsun.ttc", 16)
FB = ImageFont.truetype(r"C:\Windows\Fonts\arialbd.ttf", 30)
F12 = ImageFont.truetype(r"C:\Windows\Fonts\simsun.ttc", 12)


def load_themes():
    """解析 include/theme.h 的 THEMES[] → [(name, bg, panel, text, sub, accent, warn, danger, crt[6])]"""
    src = THEME_H.read_text(encoding="utf-8")
    body = src[src.index("static const Theme THEMES"):]
    out = []
    for m in re.finditer(r"\{([^{}]*(?:\{[^{}]*\}[^{}]*)*)\}", body):
        inner = m.group(1)
        cm = re.search(r"\{([^{}]*)\}\s*$", inner)
        crt = [int(x.strip(), 16) for x in cm.group(1).split(",")] if cm else []
        inner = inner[: cm.start()] if cm else inner
        parts = [x.strip() for x in inner.split(",") if x.strip()]
        if len(parts) >= 8:
            out.append(
                (
                    parts[0].strip('"'),
                    [int(x, 16) for x in parts[1:8]],
                    crt,
                )
            )
    return out


def rgb(h):
    return ((h >> 16) & 255, (h >> 8) & 255, h & 255)


def mix(a, b):
    """与固件 midColor() 一致：逐通道取平均"""
    return tuple((x + y) // 2 for x, y in zip(a, b))


def render_ai_screen(theme):
    """按固件 AI 用量屏的结构，用该主题配色渲染一张 240x320 模拟图。"""
    name, c, crt = theme
    bg, panel, text, sub, accent, warn, danger = [rgb(x) for x in c]
    third = mix(accent, warn)
    img = Image.new("RGB", (240, 320), bg)
    d = ImageDraw.Draw(img)

    d.text((8, 3), "AI 用量", font=F16, fill=sub)
    d.rectangle([0, 24, 239, 103], fill=bg)
    d.text((40, 40), "19:05", font=FB, fill=text)
    d.text((60, 116), "10°C", font=FB, fill=sub)
    d.text((5, 144), "体感 8°  污染 中度污染  丙午年冬月初一  大雪", font=F16, fill=sub)

    blocks = [
        (162, 56, accent, "MINIMAX", "剩余 85%", "5h窗口  重置 44m", "周窗口 95%  重置 4d4h"),
        (222, 34, warn, "DEEPSEEK", "余额 31.44 CNY", "今日 0.00 CNY  请求 12  Token 45.2k", ""),
        (260, 34, third, "GEMINI", "余额 --", "今日 0.05 CNY  请求 9  Token 3.1k", ""),
    ]
    for top, hgt, bar, title, right, line2, line3 in blocks:
        d.rectangle([4, top, 236, top + hgt], fill=panel)
        d.rectangle([4, top, 7, top + hgt], fill=bar)
        d.text((12, top + 3), title, font=F16, fill=bar)
        d.text((240 - 10 - len(right) * 7, top + 3), right, font=F16, fill=text)
        d.text((12, top + 20), line2, font=F16, fill=sub)
        if line3:
            d.text((12, top + 37), line3, font=F16, fill=sub)

    d.text((0, 302), "A切换  长A主题  双B静音  双AB音量  音量50%", font=F12, fill=sub)
    return img


def render_sheet(themes):
    """配色样张：每款一行，8 个语义色 + 6 个 CRT 色 + 名称 + 序号"""
    rowh = 34
    w = 240 * 8 + 150
    h = rowh * len(themes) + 30
    img = Image.new("RGB", (w, h), (24, 24, 28))
    d = ImageDraw.Draw(img)
    labels = ["bg", "panel", "text", "sub", "accent", "warn", "danger", "crt-bg"]
    d.text((6, 6), "主题配色样张（include/theme.h）", font=F16, fill=(235, 235, 235))
    for i, (name, c, crt) in enumerate(themes):
        y = 30 + i * rowh
        d.text((4, y + 8), f"{i:2d} {name}", font=F16, fill=(240, 240, 240))
        cols = [rgb(x) for x in c] + [rgb(crt[0]) if crt else (0, 0, 0)]
        for j, col in enumerate(cols):
            x = 120 + j * 32
            d.rectangle([x, y, x + 30, y + 28], fill=col)
            d.text((x + 2, y + 30), labels[j], font=F12, fill=(200, 200, 200))
        # CRT 六色小条
        for j, hx in enumerate(crt):
            x = 120 + 8 * 32 + j * 12
            d.rectangle([x, y + 4, x + 11, y + 24], fill=rgb(hx))
    return img


def main():
    themes = load_themes()
    OUT.mkdir(parents=True, exist_ok=True)
    idxs = [int(a) for a in sys.argv[1:]] if len(sys.argv) > 1 else list(range(len(themes)))
    for i in idxs:
        if not (0 <= i < len(themes)):
            print(f"跳过越界序号 {i}")
            continue
        name, c, crt = themes[i]
        p = OUT / f"theme_{i}_{name}.png"
        render_ai_screen(themes[i]).save(p)
        print("saved:", p)
    sheet = OUT / "themes_sheet.png"
    render_sheet(themes).save(sheet)
    print("saved:", sheet)


if __name__ == "__main__":
    main()
