# 生成 12px 提示行点阵字体（include/hintfont.h）。
# 库内中文字体只有 16/24 两档，提示行需要更小的字号，故自建 12px 点阵。
# ASCII 半宽 6px，CJK 全宽 12px；每字形固定 24 字节（stride=2, 12 行）。
import io
from PIL import Image, ImageDraw, ImageFont

ROOT = r"C:\Users\llw\Desktop\MYprogram\unihiker_k10\screen play"
FONT_PATH = r"C:\Windows\Fonts\simhei.ttf"
OUT = ROOT + r"\include\hintfont.h"

# 提示行用到的全部字符（含空格与数字）
# ★ 2026-12-18：电台页提示行新增「三AB管理」（三击 A/B 调台单顺序），
#   补进「三管理」三字 —— 缺字时 hintNext() 返回 -1，那几个字会整个画不出来。
# ★ 2026-12-24：AI 屏环形用量表的环心标签「用量」曾试过用 12 号字体，
#   故补了「用」字。实测 12px 字框与 16px 百分比行重叠 → 环心「用量」已回退 16px。
#   「用」字仍保留在字库里（末尾追加，既有字符下标不变），备用。
CHARS = "A B切页换循环诊断长按主题双击音量静说明播放台三管理0123456789%用"

font = ImageFont.truetype(FONT_PATH, 12)

glyphs = {}
for ch in CHARS:
    if ch == " ":
        glyphs[ch] = (6, bytes(24))
        continue
    img = Image.new("L", (12, 12), 0)
    d = ImageDraw.Draw(img)
    d.text((0, 0), ch, font=font, fill=255)
    w = 12 if ord(ch) > 0x7F else 6
    data = bytearray(24)
    stride = (w + 7) // 8          # 与固件 drawGlyphCell 的 stride 一致
    for y in range(12):
        for x in range(w):
            if img.getpixel((x, y)) > 96:
                data[y * stride + (x >> 3)] |= 0x80 >> (x & 7)
    glyphs[ch] = (w, bytes(data))

out = []
out.append("// 自动生成：12px 提示行点阵字体（tools/gen_hintfont.py），勿手改。")
out.append("#pragma once")
out.append("#include <stdint.h>")
out.append("")
out.append("static const char kHINT_CHARS[] = \"%s\";" % CHARS)
out.append("")
out.append("// kHINT_W[i] = 第 i 个字符的墨迹宽（空格/ASCII 6，CJK 12）")
out.append("static const uint8_t kHINT_W[] = {")
for ch in CHARS:
    out.append("    %3d,   // %s" % (glyphs[ch][0], ch))
out.append("};")
out.append("")
out.append("// kHINT_T：每字形固定 24 字节（stride=2，12 行），按 kHINT_CHARS 下标取")
out.append("static const uint8_t kHINT_T[] = {")
rows = []
for ch in CHARS:
    row = ", ".join("0x%02X" % b for b in glyphs[ch][1])
    rows.append("    " + row + ",")
out.extend(rows)
out.append("};")
out.append("")
io.open(OUT, "w", encoding="utf-8", newline="").write("\n".join(out) + "\n")
print("written", OUT)
