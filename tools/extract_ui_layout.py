# -*- coding: utf-8 -*-
"""
从 Arduino 版 main.cpp 自动提取「屏幕元素一比一坐标」，
输出 docs/屏幕布局规格.md（人读规格）与 docs/屏幕布局规格.json（机读，供 ESP-IDF 复刻）。

用法： python tools/extract_ui_layout.py
"""
import re, json, os, collections

ROOT = r"C:\Users\llw\Desktop\MYprogram\unihiker_k10\screen play"
SRC = os.path.join(ROOT, "src", "main.cpp")
THEME = os.path.join(ROOT, "include", "theme.h")

text = open(SRC, "rb").read().decode("utf-8")
lines = text.split("\n")

# ---------- 1. 切出函数体 ----------
func_re = re.compile(r'^\s*(?:static\s+)?[\w\*&:<>,\s]+?\b(\w+)\s*\([^)]*\)\s*\{')
funcs = []          # (name, start_line, end_line)
cur = None
depth = 0
for i, l in enumerate(lines):
    if cur is None:
        m = func_re.match(l)
        if m and not l.strip().startswith('//'):
            cur = {"name": m.group(1), "start": i + 1, "depth": 0}
            depth = 0
    if cur is not None:
        depth += l.count('{') - l.count('}')
        if depth <= 0 and i > cur["start"]:
            cur["end"] = i + 1
            funcs.append(cur)
            cur = None

def func_of(lineno):
    for f in funcs:
        if f["start"] <= lineno <= f["end"]:
            return f["name"]
    return "<global>"

# ---------- 2. 抽取绘制调用 ----------
# 记录：调用原语、坐标参数、颜色参数、所在函数
CALLS = [
    ("canvasText",   r'canvasText\(\s*([^,]+?),\s*([^,]+?),\s*([^,]+?),\s*([^,]+?),\s*([^,]+?),\s*([^,]+?),\s*(\w+)\)'),
    ("canvasDrawBitmap", r'canvasDrawBitmap\(\s*([^,]+?),\s*([^,]+?),\s*([^,]+?),\s*([^,]+?),\s*([^)]+?)\)'),
    ("drawText16",   r'drawText16\(\s*([^,]+?),\s*([^,]+?),\s*([^,]+?),\s*([^)]+?)\)'),
    ("drawText16Clip", r'drawText16Clip\(\s*([^,]+?),\s*([^,]+?),\s*([^,]+?),\s*([^,]+?),\s*([^)]+?)\)'),
    ("fillBitmap",   r'fillBitmap\(\s*([^,]+?),\s*([^,]+?),\s*([^,]+?),\s*([^,]+?),\s*([^)]+?)\)'),
    ("drawLine",     r'drawLine\(\s*([^,]+?),\s*([^,]+?),\s*([^,]+?),\s*([^,]+?),\s*([^)]+?)\)'),
    ("drawDisc",     r'drawDisc\(\s*([^,]+?),\s*([^,]+?),\s*([^,]+?),\s*([^)]+?)\)'),
]
# 每个原语的参数含义
ARG_MEANING = {
    "canvasText":        ["text", "x", "y", "color", "font", "maxWidth", "wrap"],
    "canvasDrawBitmap":  ["x", "y", "w", "h", "buf"],
    "drawText16":        ["text", "x", "y", "color"],
    "drawText16Clip":    ["text", "x", "y", "color", "maxW"],
    "fillBitmap":        ["x", "y", "w", "h", "color"],
    "drawLine":          ["x1", "y1", "x2", "y2", "color"],
    "drawDisc":          ["cx", "cy", "r", "color"],
}

items = []
for idx, l in enumerate(lines):
    code = l.strip()
    if code.startswith('//'):
        continue
    for name, pat in CALLS:
        for m in re.finditer(pat, l):
            args = [a.strip() for a in m.groups()]
            items.append({
                "line": idx + 1,
                "func": func_of(idx + 1),
                "prim": name,
                "args": dict(zip(ARG_MEANING[name], args)),
                "raw": code,
            })

# ---------- 3. 主题颜色 ----------
themes = []
if os.path.exists(THEME):
    tt = open(THEME, "rb").read().decode("utf-8")
    tm = re.search(r'Theme\s+THEMES\[THEME_COUNT\]\s*=\s*\{(.*?)\n\};', tt, re.S)
    if tm:
        body = tm.group(1)
        # 每款主题形如 {"深空蓝", 0x0B1020, ..., 0xFF5C5C,\n     {crt 六色}},
        #   —— 跨两行，且含一层嵌套大括号。
        # ★ 2026-12-24：Theme 增加了嵌套的 CrtColors 子结构，
        #   原来的 `\{([^\n{}]*)\}` 匹配不到（内层 {} 会截断）。
        #   改用【支持一层嵌套】的匹配，再拆内外两层。
        for row in re.finditer(r'\{([^{}]*(?:\{[^{}]*\}[^{}]*)*)\}', body):
            inner = row.group(1)
            # 内层 crt 子结构（在本主题末尾）
            crt_parts = []
            cm = re.search(r'\{([^{}]*)\}\s*$', inner)
            if cm:
                crt_parts = [x.strip() for x in cm.group(1).split(',') if x.strip()]
                inner = inner[:cm.start()]
            parts = [x.strip() for x in inner.split(',') if x.strip()]
            if len(parts) >= 8:
                t = {
                    "name": parts[0].strip('"'),
                    "bg": parts[1], "panel": parts[2], "text": parts[3],
                    "sub": parts[4], "accent": parts[5], "warn": parts[6], "danger": parts[7],
                }
                if len(crt_parts) >= 6:
                    t["crt-bg"] = crt_parts[0]
                    t["crt-trace"] = crt_parts[5]
                themes.append(t)

# ---------- 4. 关键常量 ----------
consts = {}
for name in ["SCREEN_W", "SCREEN_H", "LOGO_W", "LOGO_H", "TEMPW", "TEMP_H", "BIG_H", "DIGIT_W"]:
    m = re.search(r'#define\s+%s\s+([^\n]+)' % name, text)
    if m:
        consts[name] = m.group(1).strip()
# 字体：库内置 eCNAndENFont16
consts["eCNAndENFont16"] = "16px 中英混排（CJK 步进 12px，ASCII 查 ASCII_GetInterval 表）"
# 固定锚点（用户要求"位置固定、不动"的坐标）
for m in re.finditer(r'const\s+int\s+(\w+)\s*=\s*(-?\d+)\s*;', text):
    consts[m.group(1)] = m.group(2)
# 图片资源尺寸
for h in ["logo.h", "tempdigits.h", "bigdigits.h", "weatherfont.h", "hintfont.h"]:
    hh = os.path.join(ROOT, "include", h)
    if os.path.exists(hh):
        ht = open(hh, "rb").read().decode("utf-8", "replace")
        mm = re.search(r'#define\s+(\w*W)\s+(\d+)', ht)
        wm = re.search(r'#define\s+(\w*H)\s+(\d+)', ht)
        if mm and wm:
            consts[h + " 尺寸"] = "%s x %s" % (mm.group(2), wm.group(2))

out = {
    "screen": {"w": 240, "h": 320, "colorspace": "RGB565", "note": "K10 竖屏 240x320"},
    "constants": consts,
    "themes": themes,
    "draw_calls": items,
}
os.makedirs(os.path.join(ROOT, "docs"), exist_ok=True)
with open(os.path.join(ROOT, "docs", "屏幕布局规格.json"), "w", encoding="utf-8") as f:
    json.dump(out, f, ensure_ascii=False, indent=2)

# ---------- 5. 生成人读 markdown ----------
by_func = collections.OrderedDict()
for it in items:
    by_func.setdefault(it["func"], []).append(it)

md = []
md.append("# K10 屏幕元素布局规格（ESP-IDF 复刻用）\n")
md.append("> 本文件由 `tools/extract_ui_layout.py` 从 Arduino 版 `src/main.cpp` 自动提取，")
md.append("> 坐标与源码一一对应，供 ESP-IDF 版本一比一复刻屏幕元素。\n")
md.append("## 屏幕与常量\n")
md.append("| 项 | 值 |")
md.append("|---|---|")
md.append("| 分辨率 | 240 x 320（竖屏） |")
md.append("| 像素格式 | RGB565 |")
md.append("| 主字体 | eCNAndENFont16（16px；CJK 步进 12px） |")
for k, v in consts.items():
    if k == "eCNAndENFont16":
        continue
    md.append("| %s | `%s` |" % (k, v))
md.append("")
if themes:
    md.append("## 主题配色\n")
    keys = sorted({k for t in themes for k in t})
    md.append("| 主题 | " + " | ".join(keys) + " |")
    md.append("|" + "---|" * (len(keys) + 1))
    for i, t in enumerate(themes):
        md.append("| #%d | " % i + " | ".join(t.get(k, "-") for k in keys) + " |")
    md.append("")
md.append("## 各页面元素坐标\n")
md.append("格式：`原语(参数)` —— 参数含义见括号内注释；`th.*` 为主题色，`dimText` 为 text 与 sub 的中间色。\n")
for fn, lst in by_func.items():
    if fn in ("<global>",):
        continue
    md.append("### %s（%d 处绘制）\n" % (fn, len(lst)))
    md.append("| 行号 | 元素 |")
    md.append("|---|---|")
    for it in lst:
        a = it["args"]
        if it["prim"] == "canvasText":
            desc = "标题/文字 `%s` @ x=%s y=%s（颜色 %s，字体 %s，最大宽 %s）" % (
                a["text"], a["x"], a["y"], a["color"], a["font"], a["maxWidth"])
        elif it["prim"] == "canvasDrawBitmap":
            desc = "位图 `%s` @ x=%s y=%s 尺寸 %sx%s" % (a["buf"], a["x"], a["y"], a["w"], a["h"])
        elif it["prim"] in ("drawText16", "drawText16Clip"):
            desc = "文字 `%s` @ x=%s y=%s（颜色 %s）" % (a["text"], a["x"], a["y"], a["color"])
        elif it["prim"] == "fillBitmap":
            desc = "填充矩形 @ x=%s y=%s 尺寸 %sx%s（颜色 %s）" % (a["x"], a["y"], a["w"], a["h"], a["color"])
        elif it["prim"] == "drawLine":
            desc = "直线 (%s,%s)→(%s,%s)（颜色 %s）" % (a["x1"], a["y1"], a["x2"], a["y2"], a["color"])
        elif it["prim"] == "drawDisc":
            desc = "圆盘 圆心(%s,%s) r=%s（颜色 %s）" % (a["cx"], a["cy"], a["r"], a["color"])
        else:
            desc = it["raw"]
        md.append("| %d | %s |" % (it["line"], desc))
    md.append("")
with open(os.path.join(ROOT, "docs", "屏幕布局规格.md"), "w", encoding="utf-8") as f:
    f.write("\n".join(md))
print("函数数 %d，绘制调用 %d 处" % (len(funcs), len(items)))
print("输出 docs/屏幕布局规格.md 与 docs/屏幕布局规格.json")
