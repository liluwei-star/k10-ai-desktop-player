#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""离线生成两个网页的 HTML 预览（不依赖设备在网）。

用途：
  * 改完 setupHtml / infoHtml 的排版后，不用把设备切进 AP 模式就能肉眼验收；
  * 出问题时能确认「是页面写错了」还是「设备没跑到这版」。

做法：直接从 src/main.cpp 里抠出 C 字符串常量，按 fillPlaceholders() 的
**同样顺序**做占位符替换，生成 docs/preview/setup_page.html 和
docs/preview/info_page.html。

用法：
    python tools/preview_setup.py
"""
import os
import re

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "src", "main.cpp")
OUT_DIR = os.path.join(ROOT, "docs", "preview")

LITERAL_RE = re.compile(r'"((?:[^"\\]|\\.)*)"')


def unescape(s):
    """把 C 字符串字面量还原成真正的字符串内容。"""
    out = []
    i = 0
    while i < len(s):
        c = s[i]
        if c == "\\" and i + 1 < len(s):
            nxt = s[i + 1]
            mapping = {"n": "\n", "t": "\t", "r": "\r", '"': '"', "\\": "\\", "0": "\0"}
            out.append(mapping.get(nxt, nxt))
            i += 2
        else:
            out.append(c)
            i += 1
    return "".join(out)


def extract_const(text, name):
    """取出 `static const char *NAME = "..." ;` 的完整内容。"""
    m = re.search(r"static const char \*%s\s*=\s*(.*?);\s*\n" % re.escape(name), text, re.S)
    if not m:
        raise SystemExit("没找到常量：%s" % name)
    body = m.group(1)
    return "".join(unescape(x) for x in LITERAL_RE.findall(body))


def fill(html, pc_form, usage, wifi_form, vals):
    """复刻 main.cpp 里 fillPlaceholders() 的替换顺序。"""
    html = html.replace("%PLACEHOLDER_PCFORM%", pc_form)
    html = html.replace("%PLACEHOLDER_USAGE%", usage)
    html = html.replace("%PLACEHOLDER_WIFIFORM%", wifi_form)
    for k, v in vals.items():
        html = html.replace(k, v)
    return html


def main():
    text = open(SRC, encoding="utf-8").read()
    setup = extract_const(text, "setupHtml")
    info = extract_const(text, "infoHtml")
    pc_form = extract_const(text, "pcConfigFormHtml")
    usage = extract_const(text, "usageBriefHtml")
    wifi_form = extract_const(text, "wifiFormHtml")

    vals = {
        "%FW_VERSION%": "1.5.1",
        "%DEVICE_IP%": "192.168.1.106",
        "%DEVICE_SSID%": "401",
        "%DEVICE_MAC%": "80:B5:4E:F7:A6:20",
        "%DEVICE_MODE%": "AP 配网模式",
        "%CFG_PCIP%": "192.168.1.100",
        "%CFG_DSKEY%": "sk-abc123...",
        "%CFG_MMKEY%": "sk-cp-def456...",
        "%CFG_GMKEY%": "",
        "%CFG_SSID%": "401",
    }

    os.makedirs(OUT_DIR, exist_ok=True)
    for fname, src, use_wifi in (("setup_page.html", setup, False),
                                 ("info_page.html", info, True)):
        page = fill(src, pc_form, usage, wifi_form if use_wifi else "", vals)
        # 预览页加个包裹，便于在浏览器里直接看（不改原页面结构）
        page = page.replace("</head>",
                            "<style>body{border-left:4px solid #2a7}</style></head>")
        path = os.path.join(OUT_DIR, fname)
        with open(path, "w", encoding="utf-8") as f:
            f.write(page)
        left = [k for k in vals if k in page]
        print("%-18s %6d bytes  未替换占位符: %s" %
              (fname, len(page.encode("utf-8")), left or "无"))


if __name__ == "__main__":
    main()
