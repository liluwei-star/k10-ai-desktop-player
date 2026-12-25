# 首页排版预览：用固件里真实的点阵表 + 16px 点阵宽度规则，1:1 还原 240x320 的画面。
# 用途：不用上机就能检查对齐、间距、是否重叠。
import re
import sys
from PIL import Image, ImageDraw, ImageFont

ROOT = r"C:\Users\llw\Desktop\MYprogram\unihiker_k10\screen play"


def parse_table(path, prefix, arr_prefix):
    src = open(path, encoding="utf-8").read()
    h = int(re.search(r"#define\s+%s_H\s+(\d+)" % prefix, src).group(1))
    arrays = {}
    for m in re.finditer(r"%s_(\d+)\[(\d+)\]\s*=\s*\{(.*?)\};" % arr_prefix, src, re.S):
        idx = int(m.group(1))
        arrays[idx] = [int(v, 16) for v in re.findall(r"0x([0-9A-Fa-f]{2})", m.group(3))]
    return h, arrays


BIG_H, BIG = parse_table(ROOT + r"\include\bigdigits.h", "BIGDIGIT", "BIGDIGIT")
TMP_H, TMP = parse_table(ROOT + r"\include\tempdigits.h", "TEMPDIGIT", "TEMP")
BIGW = [39, 19, 39, 40, 44, 38, 38, 37, 42, 38, 10]
BIGADV = [44] * 10 + [26]
TEMPW = [17, 14, 15, 15, 17, 15, 16, 16, 16, 16]

FG = (0xE8, 0xEE, 0xFF)
SUB = (0x8F, 0xA3, 0xC8)
ACC = (0x00, 0xE5, 0xFF)
WARN = (0xFF, 0xB7, 0x4D)
BG = (0x0B, 0x10, 0x20)

img = Image.new("RGB", (240, 320), BG)
d = ImageDraw.Draw(img)
F16 = ImageFont.truetype(r"C:\Windows\Fonts\simsun.ttc", 16)

TEMP_C, AQI, HUM, WIND, PRES, POP = 5, 139, 77, 2.4, 966, 0
HOURS = [(8, 5), (9, 6), (10, 7), (11, 9), (12, 10), (13, 11)]


def tw16(s):
    w = 0
    for ch in s:
        w += 8 if ord(ch) < 0x80 else 16
    return w


def text16(s, x, y, color):
    cx = x
    for ch in s:
        d.text((cx, y), ch, font=F16, fill=color)
        cx += 8 if ord(ch) < 0x80 else 16


def right16(s, y, color):
    text16(s, 234 - tw16(s), y, color)


def glyph(img_d, x, y, w, h, data, color, bg=BG):
    stride = (w + 7) // 8
    for py in range(h):
        for px in range(w):
            if data[py * stride + (px >> 3)] & (0x80 >> (px & 7)):
                img_d.point((x + px, y + py), color)


def clock(s, y):
    total = sum(BIGADV[10] if c == ":" else BIGADV[int(c)] for c in s)
    x = (240 - total) // 2
    for c in s:
        idx = 10 if c == ":" else int(c)
        w, adv = BIGW[idx], BIGADV[idx]
        glyph(d, x + (adv - w) // 2, y, w, BIG_H, BIG[idx], FG)
        x += adv


def temp_num(v, x, y):
    for ch in ("%d" % v):
        idx = int(ch)
        w = TEMPW[idx]
        glyph(d, x, y, w, TMP_H, TMP[idx], FG)
        x += w + 1
    d.ellipse([x + 4 - 3, y + 6 - 3, x + 4 + 3, y + 6 + 3], outline=FG, width=2)
    return x + 10


def disc(cx, cy, r, color):
    d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=color)


def sun(x, y):
    cx, cy = x + 13, y + 11
    disc(cx, cy, 7, WARN)
    d.rectangle([cx - 13, cy - 1, cx - 10, cy], fill=WARN)
    d.rectangle([cx + 10, cy - 1, cx + 14, cy], fill=WARN)
    d.rectangle([cx - 1, cy - 13, cx, cy - 10], fill=WARN)
    d.rectangle([cx - 1, cy + 10, cx, cy + 13], fill=WARN)


# 标题
text16("成都天气", 8, 3, FG)
_logo = Image.open(r"C://Users//<username>//tools//logo_78x21.png").convert("RGB")
import numpy as _np
_la = _np.asarray(_logo).astype(int)
_la[_la.max(axis=2) < 40] = list(BG)          # LOGO 底色 → 主题底色
img.paste(Image.fromarray(_la.astype("uint8")), (162, 3))
# 大时钟
clock("08:16", 34)
# 第二行：温度 + 图标 + 日期 + 星期（与固件同一套等间距居中算法）
dstr, wstr = "12月09日", "星期三"
temp_w = 10 + TEMPW[int(str(TEMP_C)[0])] + 1
g1, g2, g3 = 12, 32, 6
icon_w = 28
total = temp_w + g1 + icon_w + g2 + tw16(dstr) + g3 + tw16(wstr)
x0 = max(8, (240 - total) // 2)
temp_num(TEMP_C, x0, 121)
icon_x = x0 + temp_w + g1
sun(icon_x, 121)
date_x = icon_x + icon_w + g2
text16(dstr, date_x, 125, FG)
text16(wstr, date_x + tw16(dstr) + g3, 125, ACC)
# 体感 / AQI
# 体感/AQI/污染等级：三段大间距整体居中
feel, aq, pol = "体感 2°", "AQI 139", "轻度污染"
w1, w2, w3 = tw16(feel), tw16(aq), tw16(pol)
gapA, gapB = 16, 28
total = w1 + gapA + w2 + gapB + w3
x0 = max(4, (240 - total) // 2)
text16(feel, x0, 148, ACC)
text16(aq, x0 + w1 + gapA, 148, ACC)
text16(pol, x0 + w1 + gapA + w2 + gapB, 148, ACC)
# 四要素
text16("湿度 : %d%%" % HUM, 10, 174, FG)
text16("风速 : %.1fkm/h" % WIND, 118, 174, FG)
text16("气压 : %dhPa" % PRES, 10, 194, FG)
text16("降水概率 : %d%%" % POP, 118, 194, FG)
# 今日/明日气象行（12px 点阵，与固件 weatherfont.h 同一套数据）
import re as _re2
wx_src = open(ROOT + r"\include\weatherfont.h", encoding="utf-8").read()
wx_chars = _re2.search(r'kWX_CHARS\[\]="([^"]*)"', wx_src).group(1)
wx_data = [int(v,16) for v in _re2.findall(r"0x([0-9A-Fa-f]{2})", wx_src.split("kWX_T[] = {")[1].split("};")[0])]
wx_w = [int(v) for v in _re2.findall(r"^\s+(\d+),\s*//", wx_src, _re2.M)][:len(wx_chars)]
wx_stride = {}
for i,ch in enumerate(wx_chars):
    wx_stride[i] = (wx_w[i]+7)//8
def _wx_off(i):
    off=0
    for j in range(i): off += wx_stride[j]*12
    return off
def wx_draw(s, x, y, color):
    for ch in s:
        i = wx_chars.find(ch) if ch in wx_chars else wx_chars.find(' ')
        w = wx_w[i]; stride = wx_stride[i]; off = _wx_off(i)
        for py in range(12):
            for px in range(w):
                if wx_data[off+py*stride+(px>>3)] & (0x80>>(px&7)):
                    d.point((x+px, y+py), color)
        x += w
    return x
wx_draw("今日 8°/2° 降水0.0mm 日出07:32 日落18:05", 10, 215, SUB)
wx_draw("明日 9°/3° 降水0.0mm 日出07:33 日落18:04", 10, 232, SUB)
# 鸡汤行
text16("不积跬步，无以至千里。", 10, 268, FG)
# 12px 提示行点阵（与固件 hintfont.h 同一份数据）
import re as _re
_hint_src = open(ROOT + r"\include\hintfont.h", encoding="utf-8").read()
_hint_chars = _re.search(r'kHINT_CHARS\[\] = "([^"]*)"', _hint_src).group(1)
_hint_data = [int(v, 16) for v in _re.findall(r"0x([0-9A-Fa-f]{2})", _hint_src.split("kHINT_T[] = {")[1].split("};")[0])]
_hint_w = [int(v) for v in _re.findall(r"^\s+(\d+),\s*//", _hint_src, _re.M)][:len(_hint_chars)]


def hw(c):
    i = _hint_chars.find(c)
    return _hint_w[i] if i >= 0 else 6


def hdraw(s, x, y, color):
    for c in s:
        i = _hint_chars.find(c) if c in _hint_chars else _hint_chars.find(" ")
        w = _hint_w[i]
        stride = (w + 7) // 8
        for py in range(12):
            for px in range(w):
                if _hint_data[i * 24 + py * stride + (px >> 3)] & (0x80 >> (px & 7)):
                    d.point((x + px, y + py), color)
        x += w
    return x


# 12px 提示行（与固件同一套等间距算法）
def hint_line(fg, bg=BG):
    left = "A 切页"
    right = "音量50%"
    m = ["B诊断", "长按A主题", "双击A音量"]
    leftW = sum(hw(c) for c in left)
    rightW = sum(hw(c) for c in right)
    midW = [sum(hw(c) for c in s) for s in m]
    gap = max(2, (236 - 4 - leftW - rightW - sum(midW)) // 4)
    x = 4
    x = hdraw(left, x, 302, fg) + gap
    for s in m:
        x = hdraw(s, x, 302, fg) + gap
    hdraw(right, 236 - rightW, 302, fg)
hint_line(SUB)


img.save(r"C:\Users\llw\tools\home_preview.png")
print("saved, temp row ends at", date_x + 64, "weekday at", 234 - 48)
