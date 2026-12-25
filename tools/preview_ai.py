# AI 用量屏 / Hermes-WorkBuddy 屏排版预览
# 复用固件里的 16px 点阵宽度规则（CJK 步进 12、ASCII 查表）与 12px 提示字库，
# 1:1 还原 240x320 画面，用来检查板块布局、是否重叠/越界。
# 用法：python tools/preview_ai.py
import re
import sys
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

ROOT = Path(r"C:\Users\llw\Desktop\MYprogram\unihiker_k10\screen play")

# 主题（与 include/theme.h 第一套一致：深空蓝）
BG = (0x0B, 0x10, 0x20)
PANEL = (0x15, 0x1D, 0x33)
TEXT = (0xE8, 0xEE, 0xFF)
SUB = (0x8F, 0xA3, 0xC8)
ACCENT = (0x00, 0xE5, 0xFF)
WARN = (0xFF, 0xB7, 0x4D)
THIRD = tuple((a + b) // 2 for a, b in zip(ACCENT, WARN))
DANGER = (0xFF, 0x5C, 0x5C)   # 与 include/theme.h 的 danger 一致


def ai_pct(s):
    """与固件 aiPct() 一致：解析纯百分比数字，失败返回 -1。"""
    v, any_ = 0, False
    for ch in str(s):
        if ch.isdigit():
            v = v * 10 + int(ch); any_ = True
        elif ch == "%":
            break
        elif any_:
            break
    if not any_:
        return -1
    return min(100, v)


def ai_color_5h(pct):
    """5h 剩余：越少越告急。<20% 红 / <60% 黄 / 否则正常色。"""
    if pct < 0:
        return TEXT
    if pct < 20:
        return DANGER
    if pct < 60:
        return WARN
    return TEXT


def ai_color_week(pct):
    """周窗口：同样是剩余口径，剩余越少越告急。<20% 红 / <40% 黄 / 否则强调色。"""
    if pct < 0:
        return ACCENT
    if pct < 20:
        return DANGER
    if pct < 40:
        return WARN
    return ACCENT

F16 = ImageFont.truetype(r"C:\Windows\Fonts\simsun.ttc", 16)

# ---- 16px 宽度规则（与 main.cpp fontW16 一致）----
ASCII_W = {}
_src = (ROOT / "src" / "main.cpp").read_text(encoding="utf-8")


def ascii_width(ch: str) -> int:
    """ASCII 近似宽度：库里 ASCII_12_A 表不可直接读，这里用常见 12px 半角宽度近似。
    仅用于预览估算，误差不影响越界判断。"""
    if ch in ASCII_W:
        return ASCII_W[ch]
    # 实测值（设备启动自检 [w16]）：ASCII_12_A 间隔表
    # 'Token 48k'=59  '模型 MiniMax M2.7'=104  'HERMES'=48  'WORKBUDDY'=76
    # '待办 3'=34  →  空格4 / 数字6 / 大写8 / 小写7 / 点号4
    if ch == " ":
        w = 4
    elif ch == ".":
        w = 4
    elif ch.isdigit():
        w = 6
    elif ch.isupper():
        w = 8
    elif ch.islower():
        w = 7
    else:
        w = 7
    ASCII_W[ch] = w
    return w


def tw16(s: str) -> int:
    w = 0
    for ch in s:
        w += ascii_width(ch) if ord(ch) < 0x80 else 12
    return w


img = Image.new("RGB", (240, 320), BG)
d = ImageDraw.Draw(img)


def draw16(s, x, y, color):
    """按固件的 16px 字体画文本（CJK 步进 12）。"""
    d.text((x, y), s, font=F16, fill=color)
    return tw16(s)


def block(top, hgt, bar):
    d.rectangle([4, top, 4 + 232, top + hgt], fill=PANEL)
    d.rectangle([4, top, 4 + 3, top + hgt], fill=bar)


def even_row(segs, y, color, max_gap=0):
    """一行 n 段均分（与固件 drawEvenRow 一致）：段间距相等，整行居中。
    max_gap>0 时限制最大间距并整体靠左。"""
    L, R = 10, 240 - 8
    ws = [tw16(s) for s in segs]
    n = len(segs)
    total = sum(ws)
    avail = R - L
    gap = max(0, (avail - total) // (n - 1))
    if max_gap > 0:
        gap = min(gap, max_gap)
    if total + gap * (n - 1) > avail:
        over = total + gap * (n - 1) - avail
        for i in range(0, n - 1):
            if over <= 0:
                break
            cut = min(over, ws[i])
            ws[i] -= cut
            over -= cut
        if over > 0:
            cut = min(over, ws[n - 1])
            ws[n - 1] -= cut
        total = sum(ws)
        gap = 0
    slack = avail - total - gap * (n - 1)
    x = L + (0 if max_gap > 0 else slack // 2)
    for s, w in zip(segs, ws):
        draw16(s, x, y, color)
        x += w + gap


def render_ai(ai):
    # 上半屏：标题 + 大时间（简化为占位）+ 温度/体感（简化为占位）
    draw16("AI 用量", 8, 3, SUB)
    d.rectangle([0, 24, 239, 103], fill=BG)
    d.text((40, 40), "19:05", font=ImageFont.truetype(r"C:\Windows\Fonts\arialbd.ttf", 56),
           fill=TEXT)
    d.text((60, 116), "10°C", font=ImageFont.truetype(r"C:\Windows\Fonts\arialbd.ttf", 28), fill=SUB)
    d.text((5, 144), "体感 8°  污染 中度污染  丙午年冬月初一  大雪",
           font=F16, fill=SUB)

    tops = [162, 222, 260]
    heights = [56, 34, 34]
    names = ["MINIMAX", "DEEPSEEK", "GEMINI"]
    colors = [ACCENT, WARN, THIRD]
    for i in range(3):
        top, hgt = tops[i], heights[i]
        p = ai[i]
        block(top, hgt, colors[i])
        draw16(names[i], 12, top + 3, colors[i])
        if i == 0:
            # 与固件一致：百分号单独绘制（printf 里必须写成 %%，否则被吞）
            # 告警色：两个窗口都是「剩余」口径，剩余越少越告急
            p5 = ai_pct(p["win5h"])
            pw = ai_pct(p["winWeek"])
            c5 = ai_color_5h(p5)
            cw = ai_color_week(pw)
            s = f"剩余 {p['win5h']}%"
            x0 = 240 - 10 - tw16(s)
            w1 = draw16("剩余 ", x0, top + 3, SUB)
            w2 = draw16(p["win5h"], x0 + w1, top + 3, c5)
            draw16("%", x0 + w1 + w2, top + 3, c5)
            draw16(f"5h窗口  重置 {p['reset5h']}", 12, top + 20, SUB)
            x1 = 12
            wA = draw16("周窗口 ", x1, top + 37, SUB)
            wB = draw16(p["winWeek"], x1 + wA, top + 37, cw)
            wC = draw16("%", x1 + wA + wB, top + 37, cw)
            wD = draw16("  重置 ", x1 + wA + wB + wC, top + 37, SUB)
            draw16(p["resetWeek"], x1 + wA + wB + wC + wD, top + 37, ACCENT)
        else:
            s = f"余额 {p['balance']}"
            draw16(s, 240 - 10 - tw16(s), top + 3, TEXT)
            draw16(f"今日 {p['today']}  请求 {p['requests']}  Token {p['tokens']}",
                   12, top + 19, SUB)
    draw16("A切换", 0, 302, SUB)
    draw16("长A主题", 39, 302, SUB)
    draw16("双B静音", 90, 302, SUB)
    draw16("双AB音量", 141, 302, SUB)
    d.text((198, 302), "音量50%", font=F16, fill=SUB)


def render_status():
    draw16("Hermes/WorkBuddy", 8, 3, SUB)
    d.rectangle([0, 24, 239, 103], fill=BG)
    d.text((40, 40), "19:50", font=ImageFont.truetype(
        r"C:\Windows\Fonts\arialbd.ttf", 56), fill=TEXT)
    d.text((60, 116), "10\u00b0C", font=ImageFont.truetype(
        r"C:\Windows\Fonts\arialbd.ttf", 28), fill=SUB)
    d.text((5, 144), "\u4f53\u611f 8\u00b0  \u6c61\u67d3 \u4e2d\u5ea6\u6c61\u67d3  "
                     "\u4e19\u5348\u5e74\u51ac\u6708\u521d\u4e00  \u5927\u96ea",
           font=F16, fill=SUB)

    block(162, 58, ACCENT)
    draw16("HERMES", 12, 165, ACCENT)
    t = "\u6a21\u578b MiniMax M3.1"
    draw16(t, 240 - 10 - tw16(t), 165, TEXT)
    draw16("\u4f1a\u8bdd 446  \u6d88\u606f 138095", 12, 183, SUB)
    draw16("\u8fde\u7eed 0 \u5929  CLI 78  \u5e93 1108MB", 12, 201, SUB)

    block(224, 72, WARN)
    draw16("WORKBUDDY", 12, 227, WARN)
    t = "\u5728\u7ebf \u8fdb\u884c\u4e2d"
    draw16(t, 240 - 10 - tw16(t), 227, TEXT)
    draw16("\u4efb\u52a1 K10 \u5c4f\u5e55\u663e\u793a\u5f00\u53d1", 12, 244, SUB)
    even_row(["\u5f85\u529e 3", "\u8fdb\u884c 1", "\u5b8c\u6210 8", "\u4f1a\u8bdd 6"], 261, SUB)
    even_row(["Token 48k", "\u6a21\u578b MiniMax M2"], 277, SUB, 14)

    draw16("A\u5207\u6362", 0, 302, SUB)
    draw16("\u957fA\u4e3b\u9898", 39, 302, SUB)
    draw16("\u53ccB\u9759\u97f3", 90, 302, SUB)
    draw16("\u53ccAB\u97f3\u91cf", 141, 302, SUB)
    d.text((198, 302), "\u97f3\u91cf50%", font=F16, fill=SUB)


AI = [
    dict(balance="85%", today="--", requests="--", tokens="--",
         win5h="85", winWeek="95", reset5h="44m", resetWeek="4d4h"),
    dict(balance="31.44 CNY", today="0.00 CNY", requests="12", tokens="45.2k",
         win5h="--", winWeek="--", reset5h="--", resetWeek="--"),
    dict(balance="--", today="0.05 CNY", requests="9", tokens="3.1k",
         win5h="--", winWeek="--", reset5h="--", resetWeek="--"),
]

out = ROOT / "docs" / "preview"
out.mkdir(parents=True, exist_ok=True)

render_ai(AI)
img.save(out / "ai_usage.png")

img = Image.new("RGB", (240, 320), BG)
d = ImageDraw.Draw(img)
render_status()
img.save(out / "hermes_workbuddy.png")

print("saved:", out / "ai_usage.png", out / "hermes_workbuddy.png")
