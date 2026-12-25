#!/usr/bin/env python3
"""「环境及说明」覆盖屏 1:1 排版预览。

按固件 src/main.cpp 里 renderOverlayEnv() 的真实坐标与文本逐条绘制，
用于不上机就检查：行距、是否越界、上下半区是否撞车。

注意：宽度规则与固件一致 —— CJK 12px，ASCII 用固件字库步进表（这里用近似值，
固件的真值可看串口日志 [envw] 输出）。
"""
from PIL import Image, ImageDraw, ImageFont
import os

ROOT = r"C:\Users\llw\Desktop\MYprogram\unihiker_k10\screen play"
OUT = os.path.join(ROOT, "docs", "preview_env.png")

# 深空蓝主题（theme 0）
BG = (0x0B, 0x10, 0x20)
FG = (0xE8, 0xEE, 0xFF)
SUB = (0x8F, 0xA3, 0xC8)
ACC = (0x00, 0xE5, 0xFF)

W, H = 240, 320
img = Image.new("RGB", (W, H), BG)
d = ImageDraw.Draw(img)
F16 = ImageFont.truetype(r"C:\Windows\Fonts\simsun.ttc", 16)


def mid(a, b):
    return tuple((x + y) // 2 for x, y in zip(a, b))


DIM = mid(FG, SUB)
FAINT = mid(FG, SUB)


def char_w(ch, ascii_w=7, cjk_w=12):
    """单个字符的步进宽。固件用的是字库芯片里的 ASCII_12_A 表（编译期读不到），
    这里按实测反推：空格 ~4、数字 ~6、大写 ~7、小写 ~6、标点 ~5。"""
    o = ord(ch)
    if o < 0x80:
        if ch == " ":
            return 4
        if ch.isdigit():
            return 6
        if ch.isupper():
            return 7
        if ch.isalpha():
            return 6
        return 5
    return cjk_w


def text16(s, x, y, color, ascii_w=7, cjk_w=12):
    """CJK 12px、ASCII 按 char_w 估 —— 与固件 fontW16 规则一致
    （固件精确值见串口 [envw] 日志）。"""
    cx = x
    for ch in s:
        d.text((cx, y), ch, font=F16, fill=color)
        cx += char_w(ch, ascii_w, cjk_w)
    return cx


def width16(s, ascii_w=7, cjk_w=12):
    return sum(char_w(ch, ascii_w, cjk_w) for ch in s)


# ---- 标题（drawBase）----
text16("环境及说明", 8, 3, FG)
# LOGO 位置占位（右上角 78x21）
d.rectangle([W - 78, 3, W - 1, 23], outline=(0x3A, 0x44, 0x60))

# ---- 上半区：传感器信息 ----
LX, RX = 10, 130
S0, S1, S2, S3 = 32, 52, 72, 92
text16("温度  23.4C", LX, S0, FG)
text16("湿度  45.2%", LX, S1, FG)
text16("光照  128", LX, S2, DIM)
text16("芯片  ESP32-S3", RX, S0, DIM)
text16("内存  260KB", RX, S1, DIM)
text16("核心  2x240M", RX, S2, DIM)
text16("PSRAM 16MB", RX, S3, DIM)

# 分隔线
d.rectangle([10, 110, W - 11, 110], fill=DIM)

# ---- 下半区：说明 ----
text16("【怎么用】", 10, 118, ACC)
lines = [
    "1 长按A+B 进配网页填WiFi",
    "2 浏览器开 k10.local 填Key",
    "3 PC双击 K10PushQuoteAI.exe",
    "4 IP变了不用管 会自动重找",
    "5 网页填一次就够 不用重复",
]
for i, s in enumerate(lines):
    text16(s, 10, 138 + i * 18, DIM)

text16("192.168.4.1  http://k10.local/", 10, 228, FAINT)
text16("http://设备IP/setup", 10, 246, FAINT)
text16("可配WiFi/PC IP/API Key  PC推送80端口", 10, 264, FAINT)
text16("60 秒后自动返回", 10, 282, FAINT)

# 底部提示行（drawOverlayHintLine）
for i, s in enumerate(["B切换", "长A主题", "双B静音", "双AB音量"]):
    text16(s, 4 + i * 60, 302, SUB, ascii_w=7, cjk_w=12)

# 右边界参考线（x=232，屏幕宽 240 留 8px 边距）
d.line([(232, 24), (232, 300)], fill=(0x50, 0x30, 0x30))

os.makedirs(os.path.dirname(OUT), exist_ok=True)
img.save(OUT)
print("[preview] 已生成:", OUT)
print("[preview] 关键行宽（240px 屏，参考线 x=232）：")
for s in lines + ["192.168.4.1  http://k10.local/", "http://设备IP/setup",
                  "可配WiFi/PC IP/API Key  PC推送80端口", "60 秒后自动返回",
                  "芯片  ESP32-S3", "内存  260KB", "核心  2x240M", "PSRAM 16MB"]:
    w = width16(s)
    print(f"   {w:4d}px  x=10  end={10+w:3d}  {'<< 越界!' if 10 + w > 232 else 'ok'}")
for s in ["芯片  ESP32-S3", "内存  260KB", "核心  2x240M", "PSRAM 16MB"]:
    w = width16(s)
    print(f"   {w:4d}px  x=130 end={130+w:3d}  {'<< 越界!' if 130 + w > 232 else 'ok'}")
