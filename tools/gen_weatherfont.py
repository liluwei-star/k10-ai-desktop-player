# 生成 12px 气象行点阵字体（include/weatherfont.h）。
# 与 gen_hintfont.py 同一套规则：ASCII 半宽 6px，CJK 全宽 12px，
# 每字形固定 24 字节（stride=2, 12 行），下标 * 24 取数据。
# 注意：° 和 · 是 2 字节 UTF-8（U+00B0 / U+00B7），宽度按半宽 6px 处理。
import io
from PIL import Image, ImageDraw, ImageFont

ROOT = r"C:\Users\llw\Desktop\MYprogram\unihiker_k10\screen play"
FONT_PATH = r"C:\Windows\Fonts\simhei.ttf"
OUT = ROOT + r"\include\weatherfont.h"

# 气象行用到的全部字符（顺序即字模下标，勿随意插入）
CHARS = "今日明降水雨温高最低日出落°·:/ .- 0123456789muv概率风速AQIPM%hk"

font = ImageFont.truetype(FONT_PATH, 12)


def glyph_width(ch):
    if ch in ("°", "·"):
        return 6
    if ch == ":":
        return 3                    # 冒号笔画窄，单独收窄，减少左右空白
    return 12 if ord(ch) > 0x7F else 6


glyphs = {}
for ch in CHARS:
    if ch == " ":
        glyphs[ch] = (6, bytes(24))
        continue
    w = glyph_width(ch)
    img = Image.new("L", (12, 12), 0)
    d = ImageDraw.Draw(img)
    # 冒号笔画原在 x=2，3px 窄格里偏右（左边空 2px、右边紧贴）；左移 1px 到 x=1 居中
    ox = -1 if ch == ":" else 0
    d.text((ox, 0), ch, font=font, fill=255)
    data = bytearray(24)
    stride = 2                      # 与固件 drawWxLine 的 gd[py*2+...] 一致，固定 2
    for y in range(12):
        for x in range(w):
            if img.getpixel((x, y)) > 96:
                data[y * stride + (x >> 3)] |= 0x80 >> (x & 7)
    glyphs[ch] = (w, bytes(data))

out = []
out.append("// 自动生成：12px 气象行点阵字体（tools/gen_weatherfont.py），勿手改。")
out.append("#pragma once")
out.append("#include <stdint.h>")
out.append("")
out.append('static const char kWX_CHARS[] = "%s";' % CHARS)
out.append("static const int kWX_COUNT = %d;" % len(CHARS))
out.append("")
out.append("// kWX_W[i] = 第 i 个字符的步进宽（半宽 6，全宽 12）")
out.append("static const uint8_t kWX_W[] = {")
for ch in CHARS:
    out.append("    %3d,   // %s" % (glyphs[ch][0], ch))
out.append("};")
out.append("")
out.append("// kWX_T：每字形固定 24 字节（stride=2，12 行），下标 * 24 取")
out.append("static const uint8_t kWX_T[] = {")
for ch in CHARS:
    row = ", ".join("0x%02X" % b for b in glyphs[ch][1])
    out.append("    " + row + ",   // " + ch)
out.append("};")
out.append("")
io.open(OUT, "w", encoding="utf-8", newline="").write("\n".join(out) + "\n")
print("written", OUT, "chars", len(CHARS))
