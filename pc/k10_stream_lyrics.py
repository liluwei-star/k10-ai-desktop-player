# -*- coding: utf-8 -*-
"""K10 电台歌词 —— PC 拉流模式（无需设备上传 / 无需麦克风）

原理：
  ① 轮询设备 GET /api/radio/list 拿【当前台】的 URL（cur 就是正在播的台）
  ② PC 用 ffmpeg 直接从该 URL 拉流，转成 8kHz 单声道 int16 PCM
  ③ 复用 k10_lyrics 的识曲 + 取词能力
  ④ 按歌曲进度算出【当前该显示哪几行】，POST 给设备显示

与旧的「设备上传」模式相比：
  · 设备零上传 → 彻底避开 lwIP 并发故障（实测设备上传必崩）
  · 无音频线 / 无麦克风 → 音质无损
  · 设备保持 12-17 纯净基线，只加一个 /api/lyrics 显示接口

用法：
  python pc/k10_stream_lyrics.py --device 192.168.1.102 --monitor      # 只观察，不推设备
  python pc/k10_stream_lyrics.py --device 192.168.1.102                 # 完整模式
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time
import traceback
import urllib.parse
import urllib.request
from pathlib import Path

import numpy as np

sys.path.insert(0, str(Path(__file__).parent))
import k10_lyrics as K   # noqa: E402  复用识曲/取词/缓存
import k10_runtime as RT  # noqa: E402  运行时路径（源码 / 单文件 exe 通用）


# ---------------------------------------------------------------- 配置
# ★★★ 2026-12-21 关键修复：设备地址不能再硬编码 IP ★★★
#   原来写死 "192.168.1.102"，而设备实际 IP 是 192.168.1.101
#   → 服务每 8 秒往一个【不存在的地址】推一次歌词 → 全部 "回推失败: timed out"
#   → 设备上从来没有过歌词（用户看到的「歌词推不上去」就是这个）。
#
#   现在用 mDNS 名 k10.local（设备 /api/health 里就写着 "mdns":"k10.local"），
#   IP 变了（重新配网/ DHCP 变动）也能自动跟上，不会再推错地址。
#   DEVICE_CANDIDATES 按顺序尝试，第一个能通 /api/health 的就用它。
DEVICE_IP = "k10.local"
DEVICE_CANDIDATES = ("k10.local", "192.168.1.101", "192.168.1.102",
                     "192.168.1.100", "192.168.1.106")
# ★ 轮询间隔：默认 0 = 不轮询。
#   实测：每 1.5 秒读 /api/radio/list（13.9KB / 遍历 135 台）会挤占设备
#   loopTask（WebServer 与音频链路共用），切台时直接掐断音频 → 断流/重启。
#   所以默认只在【启动时读一次】，之后 PC 只拉流，绝不主动读设备。
#   若确实需要跟随切台，用 --poll 显式开启，且间隔放宽到 30 秒。
POLL_INTERVAL = 30.0       # --poll 开启时的间隔（秒）
PCM_RATE = 8000            # 8kHz 单声道
CLIP_SEC = 3.0             # 识曲片段长度
SEG_SECONDS = 7.04         # 电台 HLS 单片时长（实测 EXTINF=7.04，解码后恒为 112640 字节）

# ★★★ 2026-12-18 时序对齐核心：设备真实滞后 ≈ 15 秒 ★★★
#   之前默认 3.5s 只算了 PCM 环（320000B/88200Bps≈3.6s），
#   漏掉了设备【已下载但还没解码】的 MP3 窗口：
#     RADIO_MP3_HIGH_WATER = 96000 字节 @ 64kbps(8000 B/s) ≈ 12 秒
#   设备扬声器正在播的内容 = 直播边缘 − (MP3窗口 12s + PCM环 3.2s)
#                        ≈ 直播边缘 − 15.2 秒
#   若 PC 端只回溯 3.5s 去识曲，取到的是「设备 12 秒之后才会唱到」的音频
#   → 电台一旦在切歌点附近，就识别到新歌、显示新歌词，而设备还在唱旧歌
#   → 用户感受到的「曲和词不是同一首歌」。
#
# ★★★ 2026-12-22 用户要求：歌词再延迟 10 秒 ★★★
#   → 15.0 + 10.0 = 25.0 秒。
#
#   ★ 方向性说明（重要，别搞反）★
#     lag_sec 越大 → PC 取的音频【越早】→ 识别出的歌内位置越靠前
#                  → 设备滚屏到那一行的时间越晚 → 歌词【整体延后】。
#     所以「让歌词晚 10 秒」= 把 lag_sec 调大 10 秒。
#
#   ★ 为什么改 PC 端而不是设备端 ★
#     用户的硬约束：「设备内存已经不足增加代码了，你要从 PC 端着手」。
#     设备端加延迟会多占一个 int32（4 字节）——虽然很小，
#     但改 PC 端零成本、零风险、随时可调（--lag 参数）。
#     设备端这次只改了【颜色】（1 行，不加任何内存）。
DEFAULT_LAG_SEC = 25.0
RECOGNIZE_MIN_GAP = 10.0   # 两次识曲最小间隔（秒）：换歌后更快跟上（原20s太慢）
#   网易云配额保护靠「命中后等到歌末」+「未命中指数退避」，不靠拉长这个最小间隔。
LYRIC_REANCHOR_INTERVAL = 60.0  # 整首歌词重发间隔（秒）：校正设备时钟漂移
# ★ 2026-12-21：同一首歌重复识曲时，允许的最大锚点偏差（ms）
#   正常偏差来自「--lag 猜错 + 识曲耗时估算误差」，实测稳定在 6~7 秒，
#   → 阈值必须放宽到 20 秒，否则会把【可吸收的系统偏差】当成误匹配丢掉。
#   超过 20 秒 → 基本可判定是误匹配（串歌/识别到别的事）。
MAX_ANCHOR_DRIFT_MS = 20000
# ★ 同一首歌的【重复识曲间隔】（秒）：
#   需要够密才能测准播放速率（两次间隔太短误差大），
#   又不能太密（网易云限流）。20 秒一轮比较合适。
SAME_SONG_RECHECK_GAP = 20.0
# ★ 2026-12-21：连续未命中多久后清空旧歌词（秒）
#   电台切歌间隙的插播只有几秒 → 保留歌词是对的；
#   但如果新台的歌网易云收录不了（一直未命中），
#   屏幕上会一直挂着上一首歌的歌词 → 用户看到「词曲不是一首歌」。
#   → 连续未命中超过 40 秒 → 判定旧歌词已失效 → 清空。
NASH_STALE_CLEAR = 40.0

# ★★★ 2026-12-21 ffmpeg 路径解析（源码 / 单文件 exe 通用）★★★
#   源码模式：优先用 PATH 里的 ffmpeg，其次用本机 WinGet 安装位置。
#   exe 模式：ffmpeg.exe 随包（217MB），首次启动解压到
#             %LOCALAPPDATA%\K10Lyrics\runtime\bin\，之后直接复用（秒启）。
_FFMPEG_CANDIDATES = (
    "ffmpeg",
    ("C:/Users/<username>/AppData/Local/Microsoft/WinGet/Packages/"
     "Gyan.FFmpeg_Microsoft.Winget.Source_8wekyb3d8bbwe/"
     "ffmpeg-8.1.1-full_build/bin/ffmpeg.exe"),
)


def _resolve_ffmpeg() -> str:
    """定位 ffmpeg 可执行文件，返回可用路径（找不到则返回 "ffmpeg"）。

    ★ 优先级 ★
      ① exe 模式：尾部归档里的 ffmpeg.zip → 首次解压到
        %LOCALAPPDATA%\\K10Lyrics\\runtime\\bin\\，之后复用（秒启）
      ② PATH
      ③ 已知安装位置
    """
    import shutil as _shutil
    # ① exe 模式：尾部归档（不随 PyInstaller 每次启动解压）
    if RT.is_frozen():
        try:
            p = RT.extract_tail_member("ffmpeg.exe")
            if p and Path(p).exists():
                return str(p)
        except Exception:
            pass
        # 兜底：随包资源目录里直接找
        try:
            p = RT.resource_path("ffmpeg.exe")
            if p and Path(p).exists():
                return str(p)
        except Exception:
            pass
    # ② PATH
    try:
        w = _shutil.which("ffmpeg")
        if w:
            return w
    except Exception:
        pass
    # ③ 已知安装位置
    for c in _FFMPEG_CANDIDATES[1:]:
        if Path(c).exists():
            return c
    return "ffmpeg"


def _working_copy_ffmpeg(src: str) -> str:
    """把 ffmpeg 复制成一个【工作副本】并返回新路径。

    ★★★ 2026-12-22 rc=5 的真凶：Defender 扫描期独占锁定 ★★★
      实测链条：
        ① 打包 180MB 备份（2422 个文件）→ Defender 开始扫描 ffmpeg.exe
        ② 服务此刻起播 → CreateProcess(ffmpeg.exe) → winerror=5
           ACCESS_DENIED → ffmpeg 0.05 秒就死
        ③ 同一时刻【手工】跑同一个 ffmpeg 完全正常
           → 排除流/CDN/参数/启动方式
        ④ 停止服务、等 25 秒后再手工跑 → 依然正常
      结论：不是流的问题，是【那个文件路径此刻被锁住】。

    修法：服务启动时把 ffmpeg 复制一份到
         %LOCALAPPDATA%\\K10Lyrics\\runtime\\run\\ffmpeg.exe
      从副本运行 → 即使原文件被扫，副本路径不受影响。

    ★ 体积代价：217MB 磁盘。可接受（缓存目录本就有解压出来的 ffmpeg）。
    ★ 幂等：目标存在且大小一致就直接复用，不重复复制。
    """
    try:
        s = Path(src)
        if not s.exists() or s.name.lower() != "ffmpeg.exe":
            return src
        dst_dir = RT.app_dir() / "run"
        dst_dir.mkdir(parents=True, exist_ok=True)
        dst = dst_dir / "ffmpeg.exe"
        if dst.exists() and dst.stat().st_size == s.stat().st_size:
            return str(dst)
        tmp = dst.with_suffix(".exe.part")
        shutil.copyfile(str(s), str(tmp))
        os.replace(str(tmp), str(dst))
        return str(dst)
    except Exception:
        return src


FFMPEG = _resolve_ffmpeg()

_opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def _detect_proxy() -> str:
    """探测可用的系统代理地址（http://host:port），没有则返回空串。

    ★ 2026-12-21：用于「直连失败 → 换代理路径重试」的自愈机制。
      只取 http/https 代理，且排除常见的本地无效值。

    ★★ 2026-12-22 关键修正：代理探测必须在【清环境变量之前】做 ★★
      启动器（k10_lyric_main.start_background）为了让 ffmpeg 直连，
      会把子进程环境里的 *_proxy 全部清掉。
      → 如果代理地址是在【清完之后】才探测，就永远探测不到
        → switch_net_mode() 形同虚设（实测它从未被调用过一次）。
      → 现在：把清掉之前的代理地址保存到 K10_PROXY_HINT 环境变量，
        由 StreamReader 优先读取。
    """
    # ① 优先用启动器传下来的「清环境前的代理快照」
    hint = (os.environ.get("K10_PROXY_HINT") or "").strip()
    if hint:
        if "://" not in hint:
            hint = "http://" + hint
        if hint.startswith("http://") or hint.startswith("https://"):
            return hint.rstrip("/")
    # ② 再看当前环境
    for k in ("HTTP_PROXY", "HTTPS_PROXY", "http_proxy", "https_proxy"):
        v = (os.environ.get(k) or "").strip()
        if not v:
            continue
        if "://" not in v:
            v = "http://" + v
        # 排除 PAC 之类不支持的写法
        if v.startswith("http://") or v.startswith("https://"):
            return v.rstrip("/")
    return ""


def _no_proxy_env() -> dict:
    """返回一个【清掉了所有代理变量】的环境字典。

    ★★ 2026-12-21 根因修复 ★★
      服务进程可能继承了会话环境的 HTTP_PROXY / HTTPS_PROXY
      （本机实测 http://127.0.0.1:58669），而 NO_PROXY 不含电台域名
      → 子进程 ffmpeg 会【走代理】拉流 → 代理转发路径与直连不同
      → 被 CDN 直接拒绝 → 进程 0.9 秒就死（rc=5，stderr 0 字节）。
      表现极具迷惑性：同一命令行手动跑完全正常，只有服务里失败。

    → 凡是本程序拉起的 ffmpeg，都显式清掉 *_proxy 环境变量，
      保证「服务里」和「手动跑」走完全相同的网络路径。
    """
    env = dict(os.environ)
    for k in list(env):
        if k.lower().endswith("_proxy"):
            env.pop(k, None)
    return env

# ★ 2026-12-21：已确认【不支持 -live_start_index -1】的流 URL 集合。
#   只在 ffmpeg 明确报 "Unrecognized option"（rc=1）时才加入。
#   ★ 按 URL 记忆而非全局布尔量：否则一台台回退后，
#     切到别的台也会跟着用默认模式（落后直播边缘 ~56 秒）→ 歌词整体错位。
_LIVE_EDGE_UNSUPPORTED: set[str] = set()


# ★★★ 2026-12-21 URL 变体轮换 ★★★
#   用途：绕过【按 URL 计数】的限流/拒绝。
#   原理：同一电台流有多种等价 URL 形式，在 CDN/中间层看来是不同的 key，
#         但返回的内容完全相同。
#   为什么安全：
#     · 分片序号与直播秒偏移是从【ffmpeg stderr 里的实际分片 URL】解析的
#       （_seg_index_from_url / _seg_live_sec_from_url），
#       不依赖【请求 URL】的形态 → 时序对齐完全不受影响。
#     · 变体只在【起播失败后】才轮换，正常路径用 idx=0（原始 URL），
#       不改变已有行为。
def _url_variant(url: str, idx: int) -> str:
    """返回同一流的第 idx 个等价 URL 形式。

    idx=0 → 原样返回。
    idx>0 → 追加一个无害的查询串（如 ?k10v=1），改变 CDN 侧的 cache key。
    """
    if idx <= 0 or not url:
        return url
    sep = "&" if "?" in url else "?"
    return f"{url}{sep}k10v={idx}"


def log(msg: str) -> None:
    print(f"[{time.strftime('%H:%M:%S')}] {msg}", flush=True)


def _force_utf8_stdout() -> None:
    """强制 stdout/stderr 用 UTF-8 写出（并对无法编码的字符降级）。

    ★★★ 2026-12-22 关键修复 ★★★
      冻结版（PyInstaller onefile）里没有继承 IDE 的 PYTHONIOENCODING=utf-8，
      → stdout 走 Windows 默认 ANSI 代码页（GBK/cp936），
      → 日志文件里是 GBK 字节；
      而启动器按 UTF-8 读日志做「服务就绪」判定
      → 永远匹配不上「单实例锁已获取」→ 每次启动都误报超时。
      （实测 12:17：exe 服务其实已正常起来，启动器却报「等待服务就绪超时」。）

      → 这里在进程最早期把 stdout/stderr 统一切到 UTF-8，
        日志文件从此固定为 UTF-8，源码模式与 exe 模式完全一致。
    """
    for _s in ("stdout", "stderr"):
        _f = getattr(sys, _s, None)
        if _f is None:
            continue
        try:
            _f.reconfigure(encoding="utf-8", errors="backslashreplace")
        except Exception:
            pass


# ★ 立即生效（必须在任何日志输出之前）
_force_utf8_stdout()


# ---------------------------------------------------------------- 停止机制
# ★★★ 2026-12-22：让「关闭窗口」也能真正停下来 ★★★
#   用户诉求：「像 K10PushQuoteAI.exe 一样，双击就能运行并推送歌词，
#             关闭就退出推送歌词」。
#   问题：Windows 关控制台窗口发的是 CTRL_CLOSE_EVENT，
#         Python 默认【不处理】它 → 进程被系统直接结束
#         → 主循环里的 finally 不执行 → ffmpeg 残留、设备歌词不落地清空。
#   方案：提供一个【线程安全】的停止事件，
#         ① 主循环每轮检查它 → 走正常的 finally 清理链；
#         ② 控制台事件处理器（k10_lyric_main 里装）也能设置它。
_STOP_EVENT = threading.Event()
# 当前活动的拉流器（供停止时立刻收掉 ffmpeg）
_ACTIVE_STREAM: "StreamReader | None" = None


def request_stop(reason: str = "") -> None:
    """请求服务停止（线程安全，可在控制台事件处理器线程里调用）。"""
    if reason:
        try:
            log(f"收到停止请求: {reason}")
        except Exception:
            pass
    _STOP_EVENT.set()
    # 立刻收掉 ffmpeg（不等主循环下一轮）
    try:
        s = _ACTIVE_STREAM
        if s is not None:
            s.stop()
    except Exception:
        pass


def is_stop_requested() -> bool:
    return _STOP_EVENT.is_set()


def reset_stop() -> None:
    _STOP_EVENT.clear()


# ★★★ 2026-12-21：歌名变体归一化（判断「是不是同一首歌」）★★★
#   实测问题：18:29:00 命中「太傻(国) - 巫启贤」，
#             18:29:27 又命中「太傻 - 巫启贤」——
#             songId 不同 + 歌名不完全相等 → 被判成【换歌】
#             → 锚点被重置 → pos 跳回歌头 → 歌词反复从头开始。
#   归一化规则（只处理【装饰性后缀】，不动正名）：
#     · 去掉中/英文括号及其内容：「太傻(国)」→「太傻」
#     · 去掉常见版本后缀：Live/现场版/电视剧版/OST/Remaster/Explicit 等
#     · 去掉首尾空白与中点、全角空格
def _normalize_title(t: str) -> str:
    s = (t or "").strip()
    # 去掉括号内容（中英文圆括号/方括号）
    s = re.sub(r"[（(\[【][^）)\]】]*[）)\]】]", "", s)
    # 去掉常见版本后缀词
    s = re.sub(r"(?i)\s*(live|现场版?|电视剧版?|影视版?|原版|官方版|"
               r"remaster(ed)?|explicit|version|ver\.?|mix|伴奏|纯音乐|"
               r"ost|主题曲|插曲|片尾曲|电影版|电影原声)\s*$", "", s)
    # 去掉中点、分隔符与多余空白
    s = s.replace("·", "").replace("・", "").replace("-", "").replace("—", "")
    s = re.sub(r"\s+", "", s)
    return s


def _same_song_title(a: str, b: str) -> bool:
    """两个歌名是否指同一首歌（忽略括号/版本后缀等装饰性差异）。"""
    if not a or not b:
        return False
    if a == b:
        return True
    na, nb = _normalize_title(a), _normalize_title(b)
    if na and nb and na == nb:
        return True
    # 一方是另一方的前缀（「太傻」 vs 「太傻(国)」归一化后已相同；
    #   这里再兜一层：「童话」 vs 「童话故事」不算同一首）
    return False


# ============================================================
# ★★★ 歌词合并排版（2026-12-21）★★★
#
# 【为什么合并】
#   设备屏幕 240px 宽，中文 16px 字库每字 12px → 一行最多 20 个汉字。
#   而一句歌词通常只有 8~14 字 → 一行只用到 144px，右侧 40% 全是空白。
#   结果：7 行 = 7 句，用户看到的「七行歌词」其实信息密度极低。
#
# 【为什么合并能缓解「不同步」】
#   歌词行距约 4 秒。设备端歌词位置误差实测 ±1~8 秒。
#   · 一行一句：偏 6 秒 = 整行错位（用户一眼看出不对 → 「完全不同步」）
#   · 一行三句：偏 6 秒 = 约 1.5 句的偏移，肉眼在连续文本流里
#     几乎察觉不到（相邻两句读起来仍然通顺）
#   → 合并 = 把「精确对齐」的苛刻要求，降级成「大致在附近」的宽松要求。
#
# 【分隔符】
#   用 2 个空格（ASCII space, 各约 6px）分隔，同一句内部不加空格。
#   ★ 不能用中文标点（如逗号）—— 用户曾反馈「歌词里空格多/意思乱」，
#     那是字库渲染的中文标点与英文空格混排导致的视觉问题，
#     纯 ASCII 空格最安全（字库原生支持，宽度可精确计算）。
#
# 【像素自适应分组】
#   不能固定「一行 N 句」：12+12+2+12 = 38 字 = 456px 会超出 240px 被裁掉。
#   → 必须按【实际像素宽度】贪心装箱：能塞下就塞，塞不下就换行。
# ============================================================

# 屏幕几何常量（与设备端 src/main.cpp 保持一致）
_LYRIC_SCREEN_W = 240      # 屏幕宽 px
_LYRIC_CN_W = 12           # 中文 16px 字库每字宽 px（CJK 步进精确 = 12）
# ★★★ 2026-12-21 字宽实测表（关键修正）★★★
#   原以为「所有 ASCII 都是 6px」→ 装箱算宽全错 → 填太满 → 设备端裁字。
#   真相：字库是【比例字体】，宽度逐字存表。
#   从设备日志实测样本反解（[envw] 'xxx' = Npx）：
#     空格 = 3px（小写 m/n/o 一类窄字也 ≈3px）
#     小写 = 6px，大写 = 8px，数字 = 7px
#     '.' = 3px，'/' = 2px，':' = 2px，'-' = 4px，'+' = 3px
#   ★ 取值宁可【偏大】宁可少放也不可超屏被裁。
_LYRIC_ASCII_W = 6         # 小写字母（默认/保守值）
_LYRIC_W_SPACE = 3         # 空格
_LYRIC_W_DIGIT = 7         # 数字
_LYRIC_W_UPPER = 8         # 大写字母
_LYRIC_W_DOT = 3           # '.'
_LYRIC_W_SLASH = 2         # '/'
_LYRIC_W_DASH = 4          # '-'
_LYRIC_W_COLON = 2         # ':'
_LYRIC_W_PLUS = 3          # '+'
# ★★★ 用户定稿：句间距「至少增大两倍」★★★
#   原来 2 个空格 = 3×2 = 6px；现在 4 个空格 = 3×4 = 12px → 正好翻倍。
#   用户原话：「每句歌词的之间间距至少增大两倍，便于区分每句」
_LYRIC_SEP = "    "        # 分隔符：4 个 ASCII 空格（=12px，是原来的 2 倍）
_LYRIC_MAX_PER_ROW = 4     # 每行最多合并几句（实际由像素装箱决定，这里只是上限保护）
_LYRIC_MAX_ROWS = 120      # 设备端 LYRIC_MAX_LINES 上限

# ★★★ 2026-12-21 关键修复：拆句 + 重装 ★★★
#   实测 LRC 原始单句宽度：
#     「天是那么大 啊 人是那么多 偏偏让我遇见你」 = 234px
#     「你是那么真 啊 你是那么好 我曾怀疑 我在做梦」 = 252px  ← 超屏
#   屏幕只有 240px → 设备端 fitText() 把句尾【裁掉】；
#   字节 57~62 也逼近设备 LYRIC_TEXT_MAX(64) → strncpy 【截断句尾】。
#   → 这正是用户反复抱怨「歌词意思很乱 / 不是完整句子」的真正原因！
#
#   所以「每行合并 3 句」从来没生效过：单句就超屏，装箱器只能让它独占一行。
#
#   ★ 修复策略（两层）★
#   ① 【拆句】把一行 LRC 按其内部空格拆成短语（每段 ≤ _LYRIC_PHRASE_MAX_PX），
#      短语的【时间戳】按该行内的字数比例线性插值 ——
#      这样拆出来的每一段都有独立且合理的触发时间。
#   ② 【重装】在【短语】粒度上做像素装箱，一行可装 2~4 段，尽量装满 240px。
_LYRIC_PHRASE_MAX_PX = 132  # 单个短语最大宽度 px（=11 个汉字）
#   ★ 为什么是 132 而不是 120 ★
#   实测《你的样子》「早谢了你的笑容我心情」= 10 字 = 120px，
#   刚好等于旧上限 → 切成「早谢了你的笑容我心」+「情」→ 双字词被拆散。
#   放宽到 11 字（132px）后，10 字整句不再被切。
#   （132px < 240px 屏宽，单段独占一行也放得下）
_LYRIC_SPLIT_ON = "[ \u3000]"  # 拆句分隔符：半角空格 或 全角空格（正则字符类）
# ★★★ 设备端缓冲上限 ★★★
#   设备 LYRIC_TEXT_MAX = 64 → strncpy(dst, src, 63) → 超过 63 字节会被【截断】，
#   句尾直接丢失（用户抱怨「意思很乱」的原因之一）。
#   → PC 端在装箱时同时约束【字节数】，保证推过去的每一行都完整。
#   ★ 这样就不用改设备固件、不用刷机（符合「设备内存不足，从 PC 端着手」的约束）。
_LYRIC_MAX_BYTES = 62       # 设备端单行字节上限（< 63，留 1 字节保险）


def _lyric_text_px(s: str) -> int:
    """估算一段文本在 16px 字库下的像素宽度。

    ★ 必须与设备端 fontW16() 语义一致 ★
      设备端：
        ASCII → ASCII_GetInterval(*p, ASCII_12_A)  ← 逐字查表（比例字体）
        CJK/全角 → 12px（精确）
      PC 端用实测反解的近似表（见上方常量）：
        空格 3 / 数字 7 / 大写 8 / 小写 6 / '.' 3 / '/' 2 / ':' 2 / '-' 4 / '+' 3
      ★ 取值偏保守（宁可少放也别超屏被裁）。
    """
    w = 0
    for ch in s:
        o = ord(ch)
        if o >= 0x80:
            w += _LYRIC_CN_W
            continue
        if ch == ' ':
            w += _LYRIC_W_SPACE
        elif ch.isdigit():
            w += _LYRIC_W_DIGIT
        elif ch.isupper():
            w += _LYRIC_W_UPPER
        elif ch == '.':
            w += _LYRIC_W_DOT
        elif ch == '/':
            w += _LYRIC_W_SLASH
        elif ch == '-':
            w += _LYRIC_W_DASH
        elif ch == ':':
            w += _LYRIC_W_COLON
        elif ch == '+':
            w += _LYRIC_W_PLUS
        else:
            w += _LYRIC_ASCII_W
    return w


def split_lyric_phrases(text: str) -> list[str]:
    """把一行 LRC 歌词拆成若干【自然短语】。

    ★ 为什么必须拆 ★
      实测 LRC 原始单句「你是那么真 啊 你是那么好 我曾怀疑 我在做梦」
      宽度 252px > 屏宽 240px → 设备端 fitText() 裁掉句尾；
      字节 61 也逼近设备 LYRIC_TEXT_MAX(64) → strncpy 截断句尾。
      → 用户看到的「意思很乱 / 不是完整句子」，根因就在这里。

    ★ 拆分原则：只在【语义边界】拆，不在词中间断 ★
      LRCLIB 的长句天然用空格分隔语义段（「天是那么大 啊 人是那么多 偏偏让我遇见你」）。
      → 先按空格切成自然段；只有自然段本身仍超宽时，才按字数硬切。
      （早期版本直接按像素硬切，出现「人是那 / 么多」这种断词，语义被毁。）

    ★ 虚词归并 ★
      「啊 / 呀 / 哦 / 吧 / 了 / 的 / 是 / 我」这类 1 字虚词单独成段太浪费，
      会把整行挤到只装 2 段。→ 短段（≤2 字）不单独占位，
      而是【粘到前一段后面】，用半角空格连接（保留原有分隔，不改语义）。
      例：「天是那么大」「啊」→ 「天是那么大 啊」
    """
    if not text:
        return []
    parts = [p for p in re.split(_LYRIC_SPLIT_ON, text) if p]
    # ---- 虚词归并：把 ≤2 字的短段粘到前一段 ----
    merged_parts: list[str] = []
    for p in parts:
        if merged_parts and len(p) <= 2:
            merged_parts[-1] = merged_parts[-1] + " " + p
        else:
            merged_parts.append(p)
    out: list[str] = []
    for p in merged_parts:
        if _lyric_text_px(p) <= _LYRIC_PHRASE_MAX_PX:
            out.append(p)
            continue
        # 自然段仍超宽 → 按【双字词边界】硬切，避免断词
        out.extend(_hard_split_cjk(p))
    return out


# 常见双字词（用于在语义边界硬切，避免断词）
_CJK_BIGRAMS = {
    "心情","情感","情怀","时间","时候","空间","世界","人生","生命","生活","未来",
    "现在","依然","仍然","以后","从前","以前","当时","自己","我们","你们","他们",
    "她们","什么","怎么","这样","那样","这里","那里","因为","所以","如果","虽然",
    "可是","但是","还是","已经","正在","将要","曾经","不能","不会","不要","没有",
    "就是","喜欢","爱过","想念","笑容","眼泪","声音","朋友","恋人","孤单","寂寞",
    "温柔","永远","一生","翅膀","天空","大地","黑夜","白天","清晨","黄昏","青春",
    "岁月","时光","爱情","故事","心里","身边","眼前","手中","心中","梦中","梦里",
    "眼里","心底","年轻","曾经","温柔","自由","选择","孤独","回来","离开","等待",
    "相遇","错过","答应","原谅","习惯","依赖","寂寞","角落","月光","影子",
    # ★ 补充：歌词里高频、容易被切断的词 ★
    "开始","结束","青春","长发","做梦","醒来","温柔","缠绵","孤单","寂寞",
    "飘来","飘去","飞来","飞絮","笑脸","安排","宿命","红尘","春去","秋来",
    "设计","提出","最早","不知道","是谁","足迹","流浪","荒漠","永久","回忆",
    "笔迹","深藏","激情","心语","吹动","牵引","枕头","空枕","难隐","隐藏",
    "光采","春雨","不眠","隔夜","曾空","独眠","的日子","冬天","夏天","秋天",
    "春天","花朵","娇艳","绽放","红颜","深藏","笑容","春光","雪花","彩云",
    "silence","dream","love","heart","baby","baby","forever","tonight",
}


def _fix_split_words(parts: list[str]) -> list[str]:
    """修整被切开的常见双字词。

    ★ 场景 ★
      DP 切分后可能出现「是深藏的激 / 情你的心语」——
      "激情"被切开。虽然不影响显示完整性，但读起来别扭。
      → 若「前块末字 + 后块首字」构成常见双字词，且把该字移到后块
        不会让后块超宽，就把字挪回去。
    """
    for _round in range(3):
        changed = False
        for k in range(len(parts) - 1):
            a, b = parts[k], parts[k + 1]
            if not a or not b:
                continue
            if (a[-1] + b[0]) in _CJK_BIGRAMS:
                # 把 b 的首字挪到 a 末尾
                na = a + b[0]
                nb = b[1:]
                if _lyric_text_px(na) <= _LYRIC_PHRASE_MAX_PX:
                    parts[k] = na
                    parts[k + 1] = nb
                    changed = True
        if not changed:
            break
    return [x for x in parts if x]


def _hard_split_cjk(p: str) -> list[str]:
    """把一段超宽的纯中文硬切成若干块，尽量在双字词边界断开。

    ★ 实测问题 ★
      「早谢了你的笑容我心情」= 10 字 = 120px，刚好到上限，
      但若上限内多塞一个字就会断成「…我心」/「情」→ 语义被毁。
      → 切完后做一次【移字修整】：若「前块末两字 + 后块首字」是常见双字词，
        把后块首字移到前块末尾，重新形成完整词。
    ★★★ 关键改进：均衡切分 + 断点打分 ★★★
      早期用【贪心】切（塞满上限就断）→ 14 字切成「10字 + 4字」，
      断点落在词中间（"…是个生" / "命的开始"）→ 语义被毁。
      现在改成：
        ① 均衡切分：算出需要几块，每块长度尽量相等
           （14 字 → 7+7，而不是 10+4）→ 断点自然落在句子中缝
        ② 断点打分：在所有候选断点里，挑【不在常见双字词内部】的那个
           （例如「生命」不能断成「生|命」）
        ③ 仍不可行时，退回贪心 + 移字修整
    """
    n = len(p)
    if n == 0:
        return []
    # 每块最多能放几个汉字
    per = max(1, _LYRIC_PHRASE_MAX_PX // _LYRIC_CN_W)
    if n <= per:
        return [p]
    nblocks = (n + per - 1) // per          # 需要几块
    # 均衡块长（前面的块多 1 字）
    base = n // nblocks
    rem = n % nblocks
    lens = [base + (1 if i < rem else 0) for i in range(nblocks)]

    # ---- 在候选断点里挑最自然的 ----
    # 断点位置 = 前 i 块长度之和；好断点 = 该处不切开双字词
    best: list[int] = []
    acc = 0
    for bl in lens[:-1]:
        acc += bl
        best.append(acc)

    def break_penalty(pos: int, blk_len: int) -> int:
        """在第 pos 字前断开的惩罚：越大越不好。

        ★ 三类惩罚 ★
          ① 切开双字词        → 重罚（语义被毁）
          ② 块太短（<4 字）  → 中罚（屏幕上出现「的」「这样」这种碎片很丑）
          ③ 块长偏离均衡值    → 轻罚（让各块长度接近）
        """
        pen = 0
        if pos <= 0 or pos >= n:
            return 999
        # ① 切开了一个双字词
        if p[pos - 1:pos + 1] in _CJK_BIGRAMS:
            pen += 60
        # ② 块太短
        if blk_len < 3:
            pen += 40
        elif blk_len < 5:
            pen += 12
        # ③ 偏离均衡块长
        pen += abs(blk_len - per // 2) * 2
        return pen

    # ---- 用动态规划找最优断点组合 ----
    # dp[i] = 切完前 i 个字所需最小惩罚
    # 约束：每块长度 ∈ [1, per]；总块数 = nblocks
    INF = float("inf")
    dp = [INF] * (n + 1)
    dp[0] = 0
    prev = [-1] * (n + 1)
    for i in range(1, n + 1):
        # 最后一块起点 j：块长 = i - j，必须 ∈ [1, per]
        # 且剩余 (n - i) 还要能在 (nblocks-1) 块内放完 → n-i ≤ (nblocks-1)*per
        # 且 n - i ≥ 0
        hi_j = i - 1
        lo_j = max(0, i - per)
        for j in range(lo_j, hi_j + 1):
            if dp[j] == INF:
                continue
            cost = dp[j] + (break_penalty(j, i - j) if j > 0 else 0)
            if cost < dp[i]:
                dp[i] = cost
                prev[i] = j
    if dp[n] == INF:
        # 退化为贪心
        out = []
        buf = ""
        for ch in p:
            if _lyric_text_px(buf + ch) > _LYRIC_PHRASE_MAX_PX and buf:
                out.append(buf)
                buf = ch
            else:
                buf += ch
        if buf:
            out.append(buf)
        return out

    # 回溯出断点
    cuts: list[int] = []
    i = n
    while i > 0 and prev[i] >= 0:
        cuts.append(prev[i])
        i = prev[i]
    cuts.reverse()
    out = []
    start = 0
    for c in cuts + [n]:
        if c > start:
            out.append(p[start:c])
        start = c
    return _fix_split_words([x for x in out if x])


def _phrase_times(ms: int, phrases: list[str],
                  next_ms: int | None) -> list[int]:
    """给拆出来的短语分配【递增且合理】的时间戳。

    LRC 一行只有一个时间戳，拆成 N 段后需要内部分配时间，
    否则所有短语共享同一个 ms → 设备端换行时整块跳变。

    ★ 按【字符数比例】线性插值 ★
      该行到下一行之间的时间，按各短语的字符数权重分配。
      这样「唱到第 2 段」的时刻大致等于该段在整句里的位置。
    """
    n = len(phrases)
    if n <= 1:
        return [ms]
    # 本行到下一行之间的时间跨度
    if next_ms is None or next_ms <= ms:
        span = 1500 * n            # 没有下一行 → 按每段 1.5 秒估算
    else:
        span = min(next_ms - ms, 8000)   # 上限 8 秒，避免长间奏导致时间戳飘太远
    total_w = sum(len(p) for p in phrases) or n
    out: list[int] = []
    acc = 0
    for p in phrases:
        acc += len(p)
        out.append(ms + int(span * acc / total_w))
    return out


def _make_strictly_increasing(phrases: list[tuple[int, str]],
                             min_gap: int = 120
                             ) -> list[tuple[int, str]]:
    """把短语时间轴改成【严格递增】，且相邻间隔不小于 min_gap。

    ★ 设备端要求 ★
      lyricTick() 扫「最后一个 ms <= pos」→ 时间戳重复会导致跳行/闪烁。
    ★ 同时保证「末段 ms < 下一行 ms」★
      避免上一行的最后一段和下一行的首段同时触发 → 视觉上跳两行。
    """
    out: list[tuple[int, str]] = []
    prev = -1
    for ms, tx in phrases:
        v = int(ms)
        if v <= prev:
            v = prev + min_gap
        out.append((v, tx))
        prev = v
    return out


def merge_lyric_lines(lines: list[tuple[int, str]],
                       max_rows: int = _LYRIC_MAX_ROWS
                       ) -> list[tuple[int, str]]:
    """把整首歌词【拆句 + 重装】成「每行多段」的排版。

    输入 lines : [(ms, text), ...]  原始歌词行（按时间升序）
    输出         : [(ms, 排好版的整行文本), ...]

    ★★ 两阶段 ★★
    ① 【拆句】split_lyric_phrases()：把超宽的 LRC 长句按空格拆成短语，
       并用 _phrase_times() 给每段分配递增时间戳。
       → 解决「句尾被设备裁掉 / 被 strncpy 截断」的根因。
    ② 【重装】在短语粒度上按像素宽度贪心装箱，一行装 2~4 段，
       尽量填满 240px（用户要求「第二七行尽量弄满」）。

    ★ 每行的 ms 取该行【最后一段】的时间戳 ★
      设备端 lyricTick() 扫行找「最后一个 ms <= pos」：
        · 取【首段】时间戳 → pos 落在行内第 1 段时就开始显示下一行 → 提前跳行；
        · 取【最后段】时间戳 → 只有唱完该行最后一段才换行
          → 当前句始终落在设备显示的那一行里（更贴合直觉）。
    """
    if not lines:
        return []
    # ---- 阶段 ①：拆句 + 分配短语时间戳 ----
    phrases: list[tuple[int, str]] = []
    for i, (ms, text) in enumerate(lines):
        tx = (text or "").strip()
        if not tx:
            continue
        ps = split_lyric_phrases(tx)
        if not ps:
            continue
        if len(ps) == 1:
            phrases.append((ms, ps[0]))
            continue
        next_ms = None
        for j in range(i + 1, len(lines)):
            if (lines[j][1] or "").strip():
                next_ms = lines[j][0]
                break
        for pms, ptx in zip(_phrase_times(ms, ps, next_ms), ps):
            phrases.append((pms, ptx))
    if not phrases:
        return []

    # ---- 阶段 ①b：时间戳严格单调化 ----
    #   ★ 为什么必须做这一步 ★
    #   _phrase_times() 里最后一段的 ms = ms + span，
    #   而 span = next_ms - ms（未截断时）→ 最后一段的 ms 恰好等于【下一行的 ms】。
    #   → 相邻两行时间戳相同 → 设备端 lyricTick() 扫「最后一个 ms <= pos」
    #     会【跳过一行】（同一个 ms 有两行，后者覆盖前者）→ 歌词跳行、闪烁。
    #   实测《你的样子》行6/行7 都是 56480，就是这个原因。
    phrases = _make_strictly_increasing(phrases)

    # ---- 阶段 ②：短语粒度像素装箱（同时约束像素宽度和字节数）----
    sep_px = _lyric_text_px(_LYRIC_SEP)
    sep_b = len(_LYRIC_SEP.encode("utf-8"))
    out: list[tuple[int, str]] = []
    cur_ms = 0
    cur_parts: list[str] = []
    cur_px = 0
    cur_b = 0

    for ms, tx in phrases:
        tx_px = _lyric_text_px(tx)
        tx_b = len(tx.encode("utf-8"))
        if tx_px > _LYRIC_SCREEN_W or tx_b > _LYRIC_MAX_BYTES:
            # 极端情况：单个短语就超屏/超字节 → 独占一行，交给设备端裁剪
            if cur_parts:
                out.append((cur_ms, _LYRIC_SEP.join(cur_parts)))
                cur_parts = []
                cur_px = 0
                cur_b = 0
            out.append((ms, tx))
            if len(out) >= max_rows:
                return out
            continue
        need = (sep_px + tx_px) if cur_parts else tx_px
        need_b = (sep_b + tx_b) if cur_parts else tx_b
        if cur_parts and (cur_px + need > _LYRIC_SCREEN_W or
                          cur_b + need_b > _LYRIC_MAX_BYTES or
                          len(cur_parts) >= _LYRIC_MAX_PER_ROW):
            out.append((cur_ms, _LYRIC_SEP.join(cur_parts)))
            if len(out) >= max_rows:
                return out
            cur_parts = []
            cur_px = 0
            cur_b = 0
        cur_ms = ms
        cur_parts.append(tx)
        cur_px += (sep_px if len(cur_parts) > 1 else 0) + tx_px
        cur_b += (sep_b if len(cur_parts) > 1 else 0) + tx_b

    if cur_parts:
        out.append((cur_ms, _LYRIC_SEP.join(cur_parts)))
    out = out[:max_rows]

    # ---- 阶段 ③：行间平衡（让每一行尽量都装满，别出现很空的头行/尾行）----
    out = _balance_rows(out, sep_px, sep_b)
    return out[:max_rows]


def _row_px(row_text: str, sep_px: int) -> int:
    """计算一行的实际像素宽度（含段间分隔符）。"""
    parts = row_text.split(_LYRIC_SEP)
    w = sum(_lyric_text_px(p) for p in parts)
    return w + sep_px * (len(parts) - 1) if len(parts) > 1 else w


def _balance_rows(rows: list[tuple[int, str]],
                  sep_px: int, sep_b: int) -> list[tuple[int, str]]:
    """行间平衡：把「过满的行」的部分内容匀给「过空的行」。

    ★ 为什么要这一步 ★
      贪心装箱（能塞就塞）会产生典型的「木桶效应」：
        行0 满(240px) 行1 满(240px) 行2 只剩 96px
      用户明确要求「第二七行尽量弄满」→ 需要把内容均匀铺开。

    ★ 算法（单次贪心再平衡）★
      反复扫描：找一个「最空」的行和一个「能借出一段」的行，
      把后者末尾的一段挪到前者前面（保持时间顺序：借的是靠前的一段）。
      最多迭代 N 次（防止死循环）。

    ★ 约束 ★
      移动后两行都必须仍满足【像素 ≤ 240】和【字节 ≤ 62】。
    """
    if len(rows) < 2:
        return rows

    def parts_of(t: str) -> list[str]:
        return t.split(_LYRIC_SEP) if _LYRIC_SEP in t else [t]

    texts = [t for _ms, t in rows]
    times = [ms for ms, _t in rows]
    # 拆回短语级
    segs: list[list[str]] = [parts_of(t) for t in texts]
    seg_ms: list[list[int]] = []
    # 重新分配每段的时间戳：行内按比例
    for i, (ms, t) in enumerate(rows):
        ps = parts_of(t)
        # 该行时间戳是「最后一段」的时间戳 → 反推每段
        # 用整首歌的时间轴做等比分配（近似：行内平均分）
        n = len(ps)
        seg_ms.append([times[i]] * n)

    # 全局短语流（带时间戳）
    flat: list[tuple[int, str]] = []
    for i, ps in enumerate(segs):
        for j, p in enumerate(ps):
            flat.append((seg_ms[i][j], p))

    # 重新装箱：目标行数 = ceil(总宽度 / 屏宽)，然后均匀分配
    n_rows = len(rows)
    total_px = sum(_row_px(t, sep_px) for t in texts)
    target_px = max(1, total_px // n_rows)

    # 贪心：逐段放入当前行，若当前行已达 target_px 则换行
    rebuilt: list[list[tuple[int, str]]] = []
    cur: list[tuple[int, str]] = []
    cur_px = 0
    cur_b = 0
    for ms, p in flat:
        p_px = _lyric_text_px(p)
        p_b = len(p.encode("utf-8"))
        need = (sep_px + p_px) if cur else p_px
        need_b = (sep_b + p_b) if cur else p_b
        if cur and (cur_px + need > _LYRIC_SCREEN_W or
                    cur_b + need_b > _LYRIC_MAX_BYTES or
                    len(cur) >= _LYRIC_MAX_PER_ROW or
                    cur_px >= target_px):
            rebuilt.append(cur)
            cur = []
            cur_px = 0
            cur_b = 0
            need = p_px
            need_b = p_b
        cur.append((ms, p))
        cur_px += need
        cur_b += need_b
    if cur:
        rebuilt.append(cur)

    # 末尾若出现很空的行，尝试与前一行合并（若合并后仍不超限）
    if len(rebuilt) >= 2:
        last = rebuilt[-1]
        prev = rebuilt[-2]
        lp = sum(_lyric_text_px(x[1]) for x in last) + sep_px * (len(last) - 1)
        pp = sum(_lyric_text_px(x[1]) for x in prev) + sep_px * (len(prev) - 1)
        lb = sum(len(x[1].encode("utf-8")) for x in last) + sep_b * (len(last) - 1)
        pb = sum(len(x[1].encode("utf-8")) for x in prev) + sep_b * (len(prev) - 1)
        if pp + sep_px + lp <= _LYRIC_SCREEN_W and pb + sep_b + lb <= _LYRIC_MAX_BYTES \
                and len(prev) + len(last) <= _LYRIC_MAX_PER_ROW:
            rebuilt[-2] = prev + last
            rebuilt.pop()

    rows = [(grp[-1][0], _LYRIC_SEP.join(x[1] for x in grp)) for grp in rebuilt]

    # ---- 平衡后必须再保证一次【时间戳严格递增】----
    #   平衡会把段重新分组到不同的行 → 两行的「最后一段时间」可能撞车
    #   （实测《海阔天空》出现 1 处重复）→ 设备端扫描会跳行/闪烁。
    rows = _make_strictly_increasing(rows, min_gap=150)
    return rows


def _parent_pid_of(pid: int) -> int:
    """取指定进程的父进程 PID（Windows）。失败返回 0。"""
    try:
        import ctypes
        k32 = ctypes.windll.kernel32
        nt = ctypes.windll.ntdll

        class PBI(ctypes.Structure):
            _fields_ = [("Reserved1", ctypes.c_void_p),
                        ("PebBaseAddress", ctypes.c_void_p),
                        ("Reserved2", ctypes.c_void_p * 2),
                        ("UniqueProcessId", ctypes.c_void_p),
                        ("InheritedFromUniqueProcessId", ctypes.c_void_p)]
        h = k32.OpenProcess(0x1000, False, pid)
        if not h:
            return 0
        pbi = PBI()
        ret = ctypes.c_ulong()
        st = nt.NtQueryInformationProcess(h, 0, ctypes.byref(pbi),
                                          ctypes.sizeof(pbi),
                                          ctypes.byref(ret))
        k32.CloseHandle(h)
        return int(pbi.InheritedFromUniqueProcessId) if st == 0 else 0
    except Exception:
        return 0


def _ancestor_pids(me: int | None = None) -> set[int]:
    """返回【当前进程 + 整条祖先链】的 PID 集合。

    ★★★ 2026-12-22 关键修复 ★★★
      起因：exe 启动器会「等子进程就绪才返回」，而服务是启动器的【孙进程】。
           → 服务扫进程表时把【祖先进程（启动器，进程名也是 K10Lyrics.exe）】
             当成「另一个服务实例」
           → 日志打印「检测到其他实例在运行 → 本进程退出」→ rc=2
           → 服务【永远起不来】（实测 11:07 启动即 rc=2，且系统里根本没实例）。
      → 只排除父进程不够（onefile 只有一层父子），
        必须沿 ParentProcessId 一路往上排除到底。
    """
    if me is None:
        me = os.getpid()
    pids: set[int] = {me}
    cur = me
    for _ in range(8):          # 最多 8 层，防环
        ppid = _parent_pid_of(cur)
        if ppid <= 0 or ppid in pids:
            break
        pids.add(ppid)
        cur = ppid
    return pids


def _find_other_instances() -> list[int]:
    """★ 2026-12-21：找出本机其它正在运行的歌词服务实例（按进程名匹配）。

    起因（本轮最深的坑）：
      锁文件可能丢失或被清理工具删掉，但旧实例进程还活着。
      旧实例每 2 秒重启一次 ffmpeg 拉同一个电台流 → CDN 持续限流 →
      之后【任何】拉流尝试（包括服务自己、手动诊断脚本）都会 rc=5。
      实测排查了近 1 小时才定位到，代价太大。
    → 现在启动时先扫一遍进程表，发现同类实例就退出。

    ★ exe 模式适配 ★
      源码模式：进程名 python.exe，命令行含 k10_stream_lyrics
      exe  模式：进程名 K10Lyrics.exe
      → 用【进程名 + 命令行】双重匹配，而不是只匹配命令行：
        只匹配命令行会误伤「执行查询的 powershell 进程自己」
        （它的命令行里含有搜索关键词），实测造成假报警；
        只匹配进程名又会匹配到本机所有 python.exe。

    ★ 性能 ★
      用 CIM 的 -Filter 让 WQL 在服务端过滤，而不是 ForEach 全表扫，
      实测 8.2 秒 → 约 1 秒。

    ★ 为什么要排除【父进程】★
      PyInstaller onefile 模式下，一个 exe 对应两个进程
      （bootloader 父进程 + Python 子进程），两个进程名都叫 K10Lyrics.exe
      → 只按名字过滤会把父进程当成「另一个实例」→ 假报警 + 拒绝启动。
    """
    me = os.getpid()
    skip = {me}
    try:
        # ★★★ 2026-12-22：排除【整条祖先链】，不只是父进程 ★★★
        #   起因：exe 启动器会「等子进程就绪才返回」，
        #        而服务是启动器的【孙进程】。
        #        → 服务扫进程表时把【祖先进程（启动器）】当成「另一个实例」
        #        → 打印「检测到其他实例在运行 → 本进程退出」→ rc=2
        #        → 服务永远起不来（实测 11:07 启动直接 rc=2）。
        #   只排除父进程不够，必须沿 ParentProcessId 一路往上排除到底。
        skip |= _ancestor_pids()
    except Exception:
        pass

    out: list[int] = []
    try:
        import subprocess as _sp
        # WQL 条件：源码模式进程 / exe 模式进程
        flt = ("(Name='python.exe' AND CommandLine LIKE '%k10_stream_lyrics%') "
               "OR Name='K10Lyrics.exe'")
        # ★★★ 2026-12-22：同时输出命令行，用于排除【守护进程】★★★
        #   冻结版守护进程也是 K10Lyrics.exe（命令行带 --watchdog），
        #   而守护进程与本服务是【兄弟关系】不是祖先链
        #   → 不排除的话，服务启动时会把它当成「另一个实例」→ rc=2 退出，
        #     表现为「服务永远起不来」。
        ps = ("Get-CimInstance Win32_Process -Filter \"" + flt + "\" | "
              "ForEach-Object { \"$($_.ProcessId)|$($_.CommandLine)\" }")
        r = _sp.run(["powershell", "-NoProfile", "-Command", ps],
                    capture_output=True, timeout=30, text=True,
                    errors="replace")
        for line in (r.stdout or "").splitlines():
            line = line.strip()
            if not line:
                continue
            pid_s, _, cmd = line.partition("|")
            pid_s = pid_s.strip()
            if "--watchdog" in (cmd or ""):
                continue          # ★ 守护进程，不算「服务实例」
            if "--reaper" in (cmd or "") or "--reaper-launch" in (cmd or ""):
                continue          # ★ 收尾哨兵 / 中转进程，不算「服务实例」
            if pid_s.isdigit():
                pid = int(pid_s)
                if pid and pid not in skip:
                    out.append(pid)
    except Exception:
        pass
    return sorted(set(out))


def _seg_live_sec_from_url(text: str) -> int | None:
    """从 ffmpeg 的 HLS 请求行里提取【该分片在直播流中的起始秒偏移】。

    形态： .../20261218/16/1801-044-192307.ts → 1801
    这是直播的绝对时间轴，能跳过电台插播造成的秒轴空洞。
    """
    import re as _re
    m = _re.search(r"/(\d+)-(\d+)-(\d+)\.[A-Za-z0-9]+", text)
    return int(m.group(1)) if m else None


def _seg_index_from_url(text: str) -> int | None:
    """从 ffmpeg 的 HLS 请求行里提取分片序号。

    形态： [in#0 @ ...] HLS request for url 'http://.../20261218/15/5110-280-336550.ts'
    取文件名里最后一段数字（实测为单调递增的直播分片序号）。
    """
    import re as _re
    m = _re.search(r"/(\d+)-(\d+)-(\d+)\.[A-Za-z0-9]+", text)
    if m:
        return int(m.group(3))
    m = _re.search(r"(\d+)\.[A-Za-z0-9]+['\"]?\s*$", text.strip())
    return int(m.group(1)) if m else None


# ---------------------------------------------------------------- HLS 直播边缘追踪
class LiveEdge:
    """追踪 HLS 直播流的【直播边缘】——即最新一个已发布的分片。

    ★ 为什么需要它 ★
      识曲 API 返回的 startMs 是「片段在歌曲内的位置」，但它**不含**
      「这段音频在直播流里的绝对时刻」。要把歌词对齐到设备屏幕上，
      必须知道 PC 识到的这段音频对应直播的哪个时刻。

      而设备端和 PC 端【拉的是同一个流】，两端的偏差就体现在
      「各自落后直播边缘多少秒」：
        · 设备端：续传直播边缘（记住 s_hlsLastSegUrl 从下一片继续），
                  落后 ≈ HLS 分片长度 + PCM 环延迟（实测 3~4 秒）
        · PC 端：ffmpeg 从直播边缘开播（-live_start_index -1），
                  落后 ≈ 分片级抖动（< 1 个分片 ≈ 7 秒）
      两者之差就是歌词必须补偿的量。

    ★ 做法 ★
      播放列表里的分片 URL 含【单调递增的序号】（实测 ...-336550.ts），
      且 #EXTINF 给出每个分片的精确时长。
      直播边缘序号 − PC 已收到序号 = 落后了几个分片
      → 落后秒数 = 分片数 × 每片时长。

    抓不到播放列表时（全失效），退化为返回 None → 调用方用默认值。
    """

    def __init__(self) -> None:
        self.url: str | None = None
        self.seg_durations: list[float] = []   # 每个分片的 EXTINF 秒数
        self.last_index: int | None = None      # 直播边缘分片的序号
        self.last_index_wall: float = 0.0       # 观察到该序号的时刻
        self.ok = False
        self._last_fetch = 0.0
        self.seg_live_sec: dict[int, int] = {}    # 分片序号 → 直播秒偏移
        self.seg_len: dict[int, float] = {}       # 分片序号 → 片长

    def set_url(self, url: str) -> None:
        self.url = url
        self.ok = False
        self.last_index = None

    def _fetch_playlist(self) -> tuple[list[float], list[str]] | None:
        """抓播放列表 → (每片时长, 分片URL列表)。"""
        if not self.url:
            return None
        try:
            with _opener.open(self.url, timeout=6) as r:
                text = r.read().decode("utf-8", errors="replace")
        except Exception:
            return None
        durs: list[float] = []
        urls: list[str] = []
        pending = 0.0
        for raw in text.splitlines():
            line = raw.strip()
            if not line:
                continue
            if line.startswith("#EXTINF:"):
                try:
                    pending = float(line[8:].split(",")[0])
                except ValueError:
                    pending = 0.0
            elif line.startswith("#"):
                continue
            else:
                durs.append(pending)
                urls.append(line)
        if not urls:
            return None
        return durs, urls

    def _build_seg_map(self, urls: list[str], durs: list[float]) -> None:
        """建立 分片序号 → (直播秒偏移, 片长) 的映射。"""
        self.seg_live_sec: dict[int, int] = {}
        self.seg_len: dict[int, float] = {}
        for u, d in zip(urls, durs):
            idx = self._seg_index(u)
            sec = self._seg_live_sec(u)
            if idx is None:
                continue
            if sec is not None:
                self.seg_live_sec[idx] = sec
            self.seg_len[idx] = d

    @staticmethod
    def _seg_index(url: str) -> int | None:
        """从分片 URL 里提取单调递增序号。

        实测形态： .../20261218/15/5110-280-336550.ts
        取最后一段数字 336550 作为序号。
        """
        name = url.rsplit("/", 1)[-1]
        stem = name.rsplit(".", 1)[0]
        parts = stem.split("-")
        for p in reversed(parts):
            if p.isdigit():
                return int(p)
        return None

    @staticmethod
    def _seg_live_sec(url: str) -> int | None:
        """从分片 URL 里提取【该分片在直播流中的起始秒偏移】。

        ★★★ 这是精确对齐直播时间轴的关键 ★★★
          实测形态： .../20261218/16/1801-044-192307.ts
          第一段数字 1801 = 该分片在直播流中的起始秒偏移。

          为什么必须用它而不是「序号差 × 片长」：
            电台直播时间轴存在【空洞】——实测同一时刻窗口内
              相邻分片「序号差=1」但「直播秒差=47」，
              说明中间插播了 47 秒的垫片/广告。
            若按「序号差 × 7.01 秒」算滞后，会在空洞处凭空多出 40 秒误差
            → 歌词整体错位 → 「曲词不是一首歌」。

          直播秒偏移是【绝对时间轴】，天然跳过空洞，精确无误。
        """
        name = url.rsplit("/", 1)[-1]
        stem = name.rsplit(".", 1)[0]
        parts = stem.split("-")
        if parts and parts[0].isdigit():
            return int(parts[0])
        return None

    def refresh(self, min_interval: float = 2.0) -> bool:
        """刷新直播边缘状态。成功返回 True。

        ★ 限流：播放列表每 ~7 秒才滑动一格，没必要高频抓；
          而且抓播放列表本身对 CDN 有压力，2 秒一次足够（误差 < 1 片）。
        """
        now = time.time()
        if now - self._last_fetch < min_interval:
            return self.ok
        self._last_fetch = now
        got = self._fetch_playlist()
        if not got:
            return False
        durs, urls = got
        self.seg_durations = durs
        self._build_seg_map(urls, durs)
        idx = self._seg_index(urls[-1])
        if idx is None:
            self.ok = False
            return False
        self.last_index = idx
        self.last_index_wall = now
        self.ok = True
        return True

    def seg_duration(self) -> float:
        """单片平均时长（秒）。"""
        if not self.seg_durations:
            return 7.0
        return sum(self.seg_durations) / len(self.seg_durations)

    def lag_behind(self, pc_seg_index: int | None) -> float | None:
        """PC 缓冲尾部落后直播边缘多少秒。

        pc_seg_index：StreamReader 追踪到的 ffmpeg 最新请求的分片序号。
        返回 None 表示还测不出来（还没收到分片 / 播放列表抓不到）。

        ★★★ 2026-12-18 实测修正：必须用【序号差 × 片长】★★★
          分片 URL 形态 .../1801-044-192307.ts 的三段数字含义：
            第一段 1801 —— 曾误以为是「直播绝对秒」，
              实测相邻分片的差值 = +7/+9/+5/+11/+4/+46，并非恒定 7.04，
              所以它【不是】可靠时间轴（可能是编码器墙钟/插入开销）。
            第三段 192307 —— 单调递增序号，相邻恒差 1，这才是可靠时间轴。
          每片解码后恒为 7.040 秒（实测字节数 112640 = 8k×2×7.04），
          → 落后秒数 = (边缘序号 − PC序号) × 7.04，再由 lag_behind_fine
            减去分片内进度得到亚片精度。
          曾按「第一段数字（直播秒）」算，在跳变处（相邻差 46/53）会
          凭空多出 40+ 秒误差 → 歌词整体错位。已废弃。
        """
        if not self.ok or self.last_index is None or pc_seg_index is None:
            return None
        diff = self.last_index - pc_seg_index
        # 边缘刚滑动、PC 尚未请求到新片时 diff=-1 → clamp 到 0（正常抖动）
        return max(0.0, diff * self.seg_duration())

    def lag_behind_fine(self, pc_seg_index: int | None,
                       pc_seg_wall: float = 0.0,
                       pc_seg_progress: float = 0.0) -> float | None:
        """更精细的滞后估计（亚分片精度）。

        ★ 2026-12-21 修正：pc_seg_index 现在是【缓冲尾真正所在】的分片序号
          （由 StreamReader.seg_state 用缓冲长度倒推），
          所以 lag_behind() 算出的 (边缘片 − 缓冲尾片) × 7.04
          【已经包含】亚分片精度的信息 —— 缓冲尾就在该片的第 progress 秒处，
          边缘片是完整的一片，两者差值就是精确滞后。
          → 这里【不再】减 pc_seg_progress，否则会重复扣一次片内进度
            （实测 14.08 秒被算成 7.12 秒，误差 7 秒）。
        """
        base = self.lag_behind(pc_seg_index)
        if base is None:
            return None
        return base


# ---------------------------------------------------------------- PC 缓冲尾滞后（内容级实测）
_pc_edge_lag_cache: float | None = None
_pc_edge_lag_at: float = 0.0


def measure_pc_edge_lag(stream: "StreamReader", url: str,
                        min_interval: float = 10.0) -> float | None:
    """★ 实测「PC 缓冲尾」相对「直播边缘」落后多少秒（内容级互相关）。

    ★★★ 为什么必须实测（2026-12-21 决定性发现）★★★
      原来的 lag_behind() 用【分片序号差 × 片长】推算，但 ffmpeg 会【提前请求】
      后面几片（还没吐进缓冲）→ 最新请求序号 ≈ 直播边缘序号 → 推算值恒为 0。
      而内容级实测（把直播边缘的分片在 PC 缓冲里做互相关定位）稳定得出
      **14.08 秒**（= 2 片 × 7.04s）。差这一个数，取片段的位置就整体偏 14 秒
      → 歌词与正在唱的差很远。

    【做法】
      ① 抓播放列表，取【最后一片】（= 直播边缘）。
      ② 下载并解码成 8kHz 单声道。
      ③ 在 PC 缓冲里做归一化互相关 → 得到该片在缓冲中的位置 pos。
      ④ 缓冲尾相对该片末尾的滞后 = 缓冲总长 − (pos + 片长)。
      ⑤ 相关峰值太低（q<0.35）说明边缘片还没进缓冲 → 本轮不算，保留上次结果。

    纯 PC 端，不碰设备。
    """
    global _pc_edge_lag_cache, _pc_edge_lag_at
    now = time.time()
    if now - _pc_edge_lag_at < min_interval:
        return _pc_edge_lag_cache
    _pc_edge_lag_at = now

    # ① 播放列表最后一片
    try:
        req = urllib.request.Request(url, headers={"User-Agent": "Mozilla/5.0"})
        with _opener.open(req, timeout=6) as r:
            text = r.read().decode("utf-8", errors="replace")
    except Exception:
        return _pc_edge_lag_cache
    segs, pend = [], 0.0
    for raw in text.splitlines():
        line = raw.strip()
        if not line:
            continue
        if line.startswith("#EXTINF:"):
            try:
                pend = float(line[8:].split(",")[0])
            except ValueError:
                pend = 0.0
        elif line.startswith("#") :
            continue
        else:
            segs.append((pend, line))
    if not segs:
        return _pc_edge_lag_cache
    dur, su = segs[-1]

    # ② 下载并解码
    full = su
    if su.startswith("//"):
        full = "http:" + su
    elif su.startswith("/"):
        p = url.split("/", 3)
        full = f"{p[0]}//{p[2]}{su}"
    elif not su.startswith("http"):
        full = url.rsplit("/", 1)[0] + "/" + su
    try:
        cmd = [FFMPEG, "-hide_banner", "-loglevel", "error", "-i", full,
               "-ar", str(PCM_RATE), "-ac", "1", "-f", "s16le", "-"]
        raw = subprocess.run(cmd, capture_output=True, timeout=40,
                             env=_no_proxy_env()).stdout
    except Exception:
        return _pc_edge_lag_cache
    if not raw or len(raw) < PCM_RATE * 2:
        return _pc_edge_lag_cache
    seg = np.frombuffer(raw, dtype="<i2").astype(np.float32) / 32768.0

    # ③ 在 PC 缓冲里定位
    with stream.lock:
        buf = np.frombuffer(bytes(stream.buf), dtype="<i2").astype(np.float32) / 32768.0
    if buf.size < seg.size + PCM_RATE:
        return _pc_edge_lag_cache
    d, b = seg - seg.mean(), buf - buf.mean()
    dn, bn = np.linalg.norm(d), np.linalg.norm(b)
    if dn < 1e-6 or bn < 1e-6:
        return _pc_edge_lag_cache
    n = 1
    while n < seg.size + buf.size:
        n *= 2
    corr = np.fft.irfft(np.fft.rfft(d, n) * np.conj(np.fft.rfft(b, n)), n)
    corr = corr[: (buf.size - seg.size + 1)]
    k = int(np.argmax(corr))
    q = float(corr[k] / (dn * bn))
    if q < 0.35:
        # 边缘片还没进缓冲（ffmpeg 还没下到）→ 本轮不可信
        return _pc_edge_lag_cache
    pos = k / float(PCM_RATE)
    lag = buf.size / float(PCM_RATE) - (pos + seg.size / float(PCM_RATE))
    _pc_edge_lag_cache = max(0.0, lag)
    log(f"  [滞后实测] 缓冲尾落后直播边缘 {_pc_edge_lag_cache:.2f}s"
        f"（边缘片在缓冲第 {pos:.2f}s, 相关 q={q:.3f}）")
    return _pc_edge_lag_cache


# ---------------------------------------------------------------- 设备当前台
# ⚠️⚠️ 设备极其脆弱：/api/radio/list 返回 13.9KB（遍历 135 个台），
#    实测一次就能把设备 WebServer 的 loopTask 压住 8 秒以上，
#    期间 /api/health、/api/current 全部超时 → 表现为「设备掉线/死机」。
#    → PC 端【绝对不要】读 /api/radio/list，只用 /api/current（82 字节）。
#    → 歌词推送 payload 也控制在几 KB 以内（实测 1.6KB，推送耗时 0.06 秒）。
def _record_device_ip(host: str) -> None:
    """把设备地址落盘，供「收尾哨兵」在父进程被强杀时读取。

    ★ 优先写 /api/health 返回的真实 IP ★
      host 可能是 "k10.local"（mDNS），哨兵收尾时再解析一次要 6 秒；
      直接落盘 "192.168.1.101" 则收尾能在一秒内完成。
    """
    ip = host
    try:
        with _opener.open(f"http://{host}/api/health", timeout=2) as r:
            import json as _json
            d = _json.loads(r.read().decode("utf-8", errors="replace"))
            if isinstance(d, dict) and d.get("ip"):
                ip = str(d["ip"])
    except Exception:
        pass
    try:
        (RT.app_dir() / "device_ip.txt").write_text(ip, encoding="utf-8")
    except Exception:
        pass


def resolve_device(preferred: str = DEVICE_IP) -> str:
    """★ 2026-12-21：自动探测设备地址，返回第一个能通的。

    起因：DEVICE_IP 曾硬编码成 192.168.1.102，而设备实际是 192.168.1.101
    → 歌词推送全部 timeout（推给了不存在的地址）。
    → 现在按 DEVICE_CANDIDATES 依次探测 /api/health，第一个 200 的即采用。

    ★★★ 2026-12-22：加「自动发现」兜底（发给任何人时必需）★★★
      候选列表里的 192.168.1.x 是【本机网络】的地址 ——
      把 exe 发给别人后，对方设备的 IP 必然不同 → 候选全不通 → 推不出去。
      → 探测顺序改为：
         ① 首选地址（k10.local，mDNS）
         ② 自动发现：UDP 广播 → mDNS → /24 网段单播扫描（★ 发给别人时的关键）
         ③ 硬编码候选（本机网络兜底）
      这样在别人机器上最多等几秒就能找到设备，
      而不是逐个等 20s 超时（原来 5 个候选 = 100 秒才轮到最后）。
    """
    # ⓪ 本机已记录的设备直连 IP（★ 2026-12-22 治断流）
    #   实测：k10.local 失败后走 find_device(cached_ip=None) 会发 UDP 广播 +
    #   /24 网段 254 个单播包，设备端出现 [WiFiUDP.cpp:185] endPacket():
    #   could not send data: 12（ENOMEM），且探测耗时约 50 秒。
    #   已记录 IP 时先直连探活，命中即返回，跳过 mDNS/UDP 冲击；
    #   发给别人时该文件不存在，仍完整走下面的自动发现链。
    cached = ""
    try:
        cached = (RT.app_dir() / "device_ip.txt").read_text(encoding="utf-8").strip()
    except Exception:
        pass
    if cached and cached != preferred:
        ip = _probe_health(cached, timeout=2)
        if ip:
            return ip
    # ① 首选
    if preferred:
        ip = _probe_health(preferred, timeout=20)
        if ip:
            return ip
    # ② 自动发现（UDP 广播 / mDNS / 网段扫描）
    try:
        import k10_discovery as _disc
        found = _disc.find_device(cached_ip=cached or None, timeout=2.5, verbose=True)
        if found:
            ip = _probe_health(str(found), timeout=8)
            if ip:
                log(f"设备地址探测: 自动发现到 {ip}")
                return ip
    except Exception as exc:
        log(f"设备地址探测: 自动发现失败: {type(exc).__name__}: {exc}")
    # ③ 硬编码候选
    for cand in DEVICE_CANDIDATES:
        if not cand or cand == preferred:
            continue
        ip = _probe_health(cand, timeout=8)
        if ip:
            log(f"设备地址探测: 使用 {cand}（首选 {preferred} 不可用）")
            return ip
    return preferred


def _probe_health(host: str, timeout: float = 8.0) -> str:
    """探一次 /api/health，通了就返回 host，不通返回空串。"""
    try:
        # ★ 超时放宽：设备 WebServer 单线程，
        #   netTask 跑 HTTPS 抓取时会被占住 8~20 秒
        #   （实测 ping 仍 3ms，只是 HTTP 排队）→ 短超时会误判「设备不存在」
        with _opener.open(f"http://{host}/api/health", timeout=timeout) as r:
            if r.status == 200:
                return host
    except Exception:
        pass
    return ""


def get_current_station(device_ip: str, timeout: float = 8.0) -> tuple[int, str, str]:
    """返回 (cur, 台名, URL)。cur 就是设备正在播放的台。

    ★ 用 /api/current（82 字节）而不是 /api/radio/list（13.9KB）：
      大响应体挤占设备 loopTask → 切台/播放时断流（实测）。
    """
    url = f"http://{device_ip}/api/current"
    with _opener.open(url, timeout=timeout) as r:
        d = json.loads(r.read())
    return int(d["cur"]), d["name"], d["url"]


# ---------------------------------------------------------------- 拉流器
class StreamReader:
    """用 ffmpeg 把电台流持续转成 8kHz 单声道 PCM，从 stdout 不断读字节。

    维护一个滚动缓冲，随时可取最近 N 秒的 PCM。切台时终止旧进程重启。
    """

    def __init__(self, ffmpeg: str):
        # ★★★ 2026-12-22：改用【工作副本】避开 Defender 扫描期独占锁定 ★★★
        #   实测：打包 180MB 备份后立刻起播 → CreateProcess 返回
        #   ERROR_ACCESS_DENIED → ffmpeg 0.05 秒就死（rc=5 连续 17 次），
        #   而同一时刻手工跑同一个文件完全正常。
        #   复制一份到 runtime\run\ffmpeg.exe 再跑 → 原文件被扫也不受影响。
        self.ffmpeg = _working_copy_ffmpeg(ffmpeg)
        self.proc: subprocess.Popen | None = None
        self.buf = bytearray()
        self.lock = threading.Lock()
        self.reader_thread: threading.Thread | None = None
        self.url: str | None = None
        self._stop = False
        # ★ 保留 40 秒：设备滞后 15s + 识曲片段 3s + ffmpeg 整片吐数据抖动余量
        #   原 20 秒在 d≈15 时几乎顶满，latest() 经常返回 None → 不识曲。
        # ★ 2026-12-21：40s → 100s。
        #   默认模式（不带 -live_start_index）落后直播边缘可达 ~56 秒，
        #   要取到「设备此刻正在播」的那一段，缓冲至少要覆盖
        #   56s(落后) + 15s(设备滞后) + 3s(片段) ≈ 74 秒。
        #   100s 缓冲 = 100s × 8kHz × 2B ≈ 1.6MB（PC 端内存，无压力）。
        self.keep_sec = 100
        self.last_data_ms = 0.0  # ★ 最后收到数据的时间（卡流检测）
        # ★ 2026-12-21：起播期宽限（-live_start_index -1 某些台要 15 秒才吐数据）
        self.started_ms = 0.0     # 本次拉流启动时刻
        self.got_data = False     # 本次拉流是否已经出过数据
        # ★★★ 世代号（generation）★★★ 2026-12-21
        #   每次 start() 递增。读/写线程只允许操作【自己世代】的共享状态。
        #   根因见 _read_loop 的说明：stop() 只 join 3 秒，旧线程可能还活着，
        #   它会把【旧流的时间戳】写进新一代的 last_data_ms
        #   → 新进程刚起 2 秒就被 alive() 判成「87 秒没数据」→ 被杀 → 重启
        #   → rc=5 → 切台后无限自我扼杀循环（实测 20500066 台必现）。
        self._gen = 0
        # ★★★ 2026-12-18：ffmpeg 请求的分片序号追踪（直播时间轴基准）★★★
        #   ffmpeg 每拉一个分片就往 stderr 打一行 "HLS request for url '.../<idx>.ts'"。
        #   分片序号单调递增，每个分片时长固定（EXTINF，实测 7.01 秒）。
        #   由此可精确算出「PC 缓冲尾部」对应直播时间轴上的哪个时刻，
        #   进而求出与设备端的真实偏差。
        self._seg_index: int | None = None     # 最新请求的分片序号
        # ★ 2026-12-21：首片序号（开播时请求的第一片）——
        #   缓冲尾片序号 = 首片序号 + 已累积的完整片数
        self._seg_first_index: int | None = None
        self.seg_index_wall: float = 0.0       # 观察到该序号的时刻
        self.seg_seq: list[tuple[int, float]] = []   # (序号, 观察时刻) 历史
        self.err_tail: list[str] = []                # ffmpeg 最近错误行
        self._err_file = None                       # 调试：stderr 落文件时的句柄
        self.stderr_thread: threading.Thread | None = None
        # 当前分片开始后已下载的音频字节数 → 推出分片内进度
        self._seg_bytes_since_base = 0
        self._seg_live_sec: int | None = None   # 最新分片的直播秒偏移
        # ★ 2026-12-21：是否用 -live_start_index -1（从直播边缘开播）
        #   某些流（cnr.cn 的 index.m3u8 等）不认这个参数 → ffmpeg 直接退出。
        #   → 起播失败时自动回退到默认模式（从窗口第一片开播），
        #     虽然内容落后，但至少能识曲。
        self.use_live_edge = True
        # ★★★ 2026-12-21 自愈：ffmpeg 网络路径可切换 ★★★
        #   "direct" = 清掉 *_proxy 环境变量，直连
        #   "proxy"  = 用 -http_proxy 明确指定系统代理
        #   实测两条路径都可能（低概率）被 CDN 拒绝 → 起播失败时轮换。
        self._net_mode = "direct"
        self._proxy_url = _detect_proxy()
        # ★★★ 2026-12-21 URL 变体轮换计数 ★★★
        #   起播失败（尤其 rc=5 / 0.05s 夭折）时递增，
        #   下次 start() 用等价 URL 的下一种形式 → 换 CDN 侧 key 绕开限流。
        self._url_var_idx = 0
        # ★ 连续失败计数（用于判定「URL 变体全试完仍不行」）
        self._fail_streak = 0

    @property
    def net_mode(self) -> str:
        """当前 ffmpeg 的网络路径模式：direct（直连）/ proxy（走代理）。"""
        return self._net_mode

    def switch_net_mode(self) -> str:
        """切换 ffmpeg 的网络路径，返回新模式。

        ★ 2026-12-21 自愈用：起播失败时调用一次，换一条路再试。
          两条路径都失败才进入长冷却退避。

        ★★ 2026-12-21 修正：没有代理时不要【假装切换】★★
          启动器会清掉 *_proxy 环境变量 → _proxy_url 为空 →
          原来这里会「切回 direct」并打日志「切换网络路径 → direct（直连）」，
          但实际根本没换路 → 纯粹空转，还让人误以为换过路径了。
          现在：没有代理就直接返回当前模式并说明原因。
        """
        if not self._proxy_url:
            self._net_mode = "direct"
            log("  ★ 无可用代理（启动时已清除 *_proxy 环境变量）"
                " → 保持直连路径，不做无意义切换")
            return self._net_mode
        if self._net_mode == "direct":
            self._net_mode = "proxy"
        else:
            self._net_mode = "direct"
        log(f"  ★ 切换网络路径 → {self._net_mode}"
            f"{'（' + self._proxy_url + '）' if self._net_mode == 'proxy' else '（直连）'}")
        return self._net_mode

    def start(self, url: str) -> bool:
        self.stop()
        self.url = url
        # ★ 2026-12-21：这个 URL 是否已确认不支持 -live_start_index？
        #   用【按 URL 记忆】而不是一个全局布尔量：
        #   之前是全局 use_live_edge，一旦某个台回退就再也回不来，
        #   切到别的台也会跟着用默认模式 → 落后 56 秒 → 歌词整体错位。
        use_edge = self.use_live_edge and (url not in _LIVE_EDGE_UNSUPPORTED)
        # ★★★ 2026-12-21 URL 变体轮换（绕过【按 URL 计数】的限流）★★★
        #   背景：实测 rc=5 (ERROR_ACCESS_DENIED) 出现时，ffmpeg 存活仅 0.05~0.11s
        #        → 进程刚创建就被系统杀掉（ffmpeg 自身失败时返回 -138/-5/大负数，
        #          绝不会返回正数 5 → 证明是外部 TerminateProcess）。
        #        而同一时刻任何独立进程起流 100% 成功
        #        （StreamReader 40/40、A/B 双 URL 12/12、detached 父上下文 40/40）。
        #   → 无论真凶是谁，CDN/中间层按【URL】计数限流是最常见的机制。
        #   → 用同一流的等价 URL 形式轮换，可在【不改变内容、不影响时序】的前提下
        #      换一个 CDN 侧 key。分片序号是从【响应内容】解析的
        #      （_seg_index_from_url 匹配 stderr 里的实际分片 URL），
        #      所以请求 URL 加查询串不影响任何时序计算。
        _real_url = _url_variant(url, self._url_var_idx)
        cmd = [
            self.ffmpeg, "-y", "-loglevel", "verbose",
            # ★★★ 2026-12-18 时序对齐关键修复 ★★★
            #   HLS 直播播放列表是【滑动窗口】(实测 8 片 × 7.01s ≈ 56 秒)。
            #   ffmpeg 默认从窗口【第一个】分片开播 → PC 端内容比直播边缘落后约 56 秒；
            #   而设备端是【续传】直播边缘(记住 s_hlsLastSegUrl 从下一片继续)，
            #   只落后约 3~4 秒。两端内容时间轴因此相差约 52 秒，
            #   表现为「识曲对上了同一首歌，但歌词行整体不对时」。
            #   -live_start_index -1 = 从【最后一个】分片开播，并持续跟随直播边缘，
            #   实测分片序号连续递增(336562→336563→336564→336565)。
            # ★ 2026-12-21：部分流可能不认这个参数 →
            #   改为「按 URL 记忆回退」，且只在 ffmpeg 明确报
            #   「Unrecognized option」时才回退（网络错误不回退）。
            *(["-live_start_index", "-1"] if use_edge else []),
            "-i", _real_url,
            # ★★★ 2026-12-21 去掉「-t 600」★★★
            #   原来给 ffmpeg 加了「最长拉 10 分钟」的上限（防止无限占资源），
            #   结果 ffmpeg 每 10 分钟就【自杀退出】，PC 端必须重启它。
            #   而实测：【重启的那一刻恰好是 CDN 拒绝的高发期】——
            #     日志证据：`起播已过=599.8s` → 紧接着 rc=5，
            #     连续 8 次低频探测（3.5 分钟）全部失败，
            #     而同一时刻【手动拉同一个流完全正常】。
            #   → 所以「每 10 分钟自杀一次」不但没起到保护作用，
            #     反而制造了一个【必然发生】的失败点。
            #
            #   资源本来就不需要担心：
            #     · ffmpeg 是【管道输出】给 Python，Python 侧只保留
            #       100 秒滚动缓冲（1.6MB），不会随时间增长；
            #     · 服务有单实例锁 + 停止脚本，不会出现多份同时拉流；
            #     · 切台时 stop() 会 terminate 旧进程。
            #   → 去掉上限，让 ffmpeg 一直跑到切台/服务停止为止。
            "-ar", str(PCM_RATE), "-ac", "1", "-f", "s16le", "pipe:1",
        ]
        try:
            # ★★ 2026-12-21 根因修复：ffmpeg 必须【绕过系统代理】★★
            #   现象：服务内 ffmpeg 起播 0.9 秒就 rc=5，stderr 【0 字节】，
            #        而【完全相同的命令行】手动跑 100 秒完全正常。
            #   根因：服务进程继承了会话环境的 HTTP_PROXY/HTTPS_PROXY
            #        （http://127.0.0.1:58669），ffmpeg 会【走这个代理】去拉流
            #        （日志实测："Successfully connected to 127.0.0.1 port 58669"），
            #        而 NO_PROXY 不含 qtfm.cn → 代理转发路径与直连不同
            #        → 被 CDN 拒绝 → 进程被立刻杀掉（rc=5，来不及输出任何日志）。
            #   注意：手动测试时用的是我自己的 shell 环境，代理行为不同，
            #        所以「手动能跑」并不能证明「服务也能跑」。
            #   修法：【清掉子进程环境里的所有 *_proxy 变量】。
            #        不额外加 -http_proxy 参数 —— 因为 ffmpeg 对不认识的选项
            #        返回 rc=1，会和「流不支持 -live_start_index」的回退逻辑
            #        混在一起，徒增不确定性。实测清掉环境变量后
            #        ffmpeg 日志里已不再出现 "connected to 127.0.0.1 port 58669"，
            #        拉流完全正常。
            #
            # ★★★ 2026-12-21 自愈：网络路径【可切换】 ★★★
            #   但实测发现【直连也会偶发被拒】（同流同命令，服务 --url 成功、
            #   --poll 切台失败；同一时刻另一进程用相同 StreamReader 又成功）
            #   → 说明两条路径都可能失败，只是概率不同。
            #   → 策略：默认【直连】（清掉 *_proxy 环境变量）；
            #     起播失败时换【代理路径】（-http_proxy 明确指定）再试，
            #     两条都失败才进入长冷却退避。代价只是几秒，收益是彻底自愈。
            _env = _no_proxy_env()
            if self._net_mode == "proxy" and self._proxy_url:
                # 走代理：环境变量已清空，改用 -http_proxy 明确指定（互斥）
                _cmd2 = list(cmd)
                _cmd2[1:1] = ["-http_proxy", self._proxy_url]
            else:
                _cmd2 = cmd
            # ★★★ 2026-12-21 根因修复：ffmpeg 子进程必须【独立进程组】★★★
            #   实测日志抓到决定性证据：
            #     [诊断] proc=3221225786 → 0xC000013A = STATUS_CONTROL_C_EXIT
            #   → ffmpeg 是被【控制台控制事件】（Ctrl+C / Break / 关窗）杀掉的，
            #     不是网络失败、不是 CDN 拒绝、不是权限问题。
            #   原因：服务用 CREATE_NEW_PROCESS_GROUP 启动后，
            #     ffmpeg 子进程【继承了服务的进程组】→ 控制台事件会连带波及它。
            #     这解释了此前所有诡异现象：
            #       · 「服务内起播 0.5 秒就 rc=5，而外部进程 100% 成功」
            #       · 「stderr 0 字节 / 无任何错误行」
            #       · 「同流同命令，服务失败的同时独立进程正常」
            #       · 「rc=5 集中出现在服务刚启动 / 刚重启的时段」
            #   修法：给 ffmpeg 也加 CREATE_NEW_PROCESS_GROUP，
            #     让它脱离服务的进程组 → 控制台事件不再波及它。
            #   ★ 只在 Windows 上生效，其它平台保持原样。
            _cflags = 0
            if os.name == "nt":
                _cflags = (subprocess.CREATE_NEW_PROCESS_GROUP
                           | subprocess.CREATE_NO_WINDOW)
            self.proc = subprocess.Popen(_cmd2, stdout=subprocess.PIPE,
                                         stderr=subprocess.PIPE, bufsize=0,
                                         stdin=subprocess.DEVNULL,
                                         env=_env,
                                         creationflags=_cflags)
            # ★★★ 2026-12-22 决定性诊断：rc=5 的两种来源 ★★★
            #   rc=5 (ERROR_ACCESS_DENIED) 有两种完全不同的成因，
            #   之前一直分不清，导致排查了近两小时：
            #     ① 【Popen 本身失败】→ 抛 OSError(winerror=5)
            #        → CreateProcess 被拒 → ffmpeg.exe 文件被【独占锁定】
            #        → 实测触发条件：Defender 正在扫描【刚被读写】的
            #           ffmpeg.exe（本轮就是打包 180MB 备份、2422 个文件
            #           之后立刻起播 → rc=5 连续 17 次；
            #           手工跑同一个 ffmpeg 完全正常 → 排除流/CDN/参数）
            #     ② 【Popen 成功但进程瞬间被杀】→ 外部 TerminateProcess
            #        → 表现为 proc.poll() 立刻返回 5
            #   现在在 Popen 成功后【立刻】检查，失败时把细节打出来，
            #   下次再遇到就能一眼定性。
            _rc0 = self.proc.poll()
            if _rc0 is not None:
                log(f"    [诊断] Popen 后【立刻】已退出 rc={_rc0} "
                    f"(0x{_rc0 & 0xFFFFFFFF:08X}) → 进程被外部杀死"
                    f"{'（疑似 Defender/安全软件扫描锁定）' if _rc0 == 5 else ''}")
                log(f"    [诊断] ffmpeg 路径 = {self.ffmpeg}")
                try:
                    import os as _os
                    _st = _os.stat(self.ffmpeg)
                    log(f"    [诊断] 文件大小={_st.st_size} mtime={_st.st_mtime}")
                except Exception:
                    pass
            # ★★★ 2026-12-21「Popen 后 0.5 秒存活」诊断 ★★★
            #   本轮做了完整对照实验，结论已经明确：
            #     · 同一流、同一命令、同一个 StreamReader 代码，
            #       在独立进程里 12/12 次起流【全部成功】；
            #     · 用启动器同样的 DETACHED 方式跑，6/6 次也【全部成功】；
            #     · 服务进程失败的同时，独立进程拉同一个流【依然成功】。
            #   → 排除了 CDN 限流、代理、启动方式、参数差异。
            #   → 剩下的是「服务进程运行到那个时刻」的偶发环境问题
            #     （刷机后设备重启、多实例残留、时序巧合等），
            #     现在靠【自动换路径 + 冷却退避 + 重试】就能自愈。
            #   → 因此这个 0.5 秒探针【只在失败时才有价值】，
            #     正常运行每次起播都白等 0.5 秒 → 改成延迟到失败时才查。
            #   （失败时的诊断信息仍会打印，见 wait_first_data 的失败分支。）
        except Exception as exc:
            log(f"ffmpeg 启动失败: {exc}")
            return False
        self._stop = False
        self.last_data_ms = time.time() * 1000
        self.started_ms = time.time() * 1000
        self.got_data = False
        self._seg_index = None
        self._seg_first_index = None   # ★ 重启拉流 → 首片重置
        self.seg_seq = []
        # ★★ 世代号递增：让旧线程立刻失效 ★★
        with self.lock:
            self._gen += 1
            _gen = self._gen
        self.reader_thread = threading.Thread(
            target=self._read_loop, args=(self.proc, _gen), daemon=True)
        self.reader_thread.start()
        self.stderr_thread = threading.Thread(
            target=self._stderr_loop, args=(self.proc, _gen), daemon=True)
        self.stderr_thread.start()
        # ★★★ 2026-12-21 退出监视器：抓 ffmpeg 退出的【精确原因】★★★
        #   现象：服务内起播 0.5 秒就 rc=5，但独立进程 100% 成功。
        #   主循环的 wait_first_data() 只能看到「已经退出了」，
        #   看不到「为什么退出」→ 只能靠这个独立监视器在退出瞬间取证。
        #   它不依赖主循环时序，且能在 stderr 管道被关闭前抢到内容。
        _watch = threading.Thread(target=self._watch_exit,
                                  args=(self.proc, _gen, url), daemon=True)
        _watch.start()
        log(f"拉流启动: {url}"
            f"{'' if use_edge else '（默认模式，非直播边缘）'}"
            f"{f' [URL变体#{self._url_var_idx}]' if self._url_var_idx else ''}")
        # ★★★ 2026-12-21 失败诊断（只在失败时才等待，正常路径零开销）★★★
        #   现象：ffmpeg 0.7~0.8 秒就 rc=5 且 stderr 管道里【0 字节】
        #         （= 进程被 CDN 立刻拒绝，ffmpeg 根本没输出）。
        #   → 失败时用 communicate() 取完整 stderr，便于区分
        #     「参数不支持」与「网络/限流」。
        if os.environ.get("K10_FFDIAG"):
            time.sleep(1.2)
            _rc = self.proc.poll() if self.proc else None
            if _rc is not None:
                log(f"    ★ ffmpeg 起播失败 rc={_rc}（{url}）")
                try:
                    _out, _err = self.proc.communicate(timeout=5)
                    _txt = (_err or b"").decode("utf-8", "replace").strip()
                    if _txt:
                        for _l in _txt.splitlines()[-12:]:
                            log(f"    [ffmpeg] {_l}")
                    else:
                        log("    [ffmpeg] stderr 为空（进程被外部终止）")
                except Exception as exc:
                    log(f"    [ffmpeg] 读取 stderr 失败: {type(exc).__name__}")
        return True

    def wait_first_data(self, timeout: float = 20.0) -> bool:
        """等待首次吐出数据。超时返回 False。

        ★★ 2026-12-21 重要修正 ★★
        之前这里被误当成「流不认 -live_start_index -1」的判据，
        但实测证明：ffmpeg 对【不认识的选项】返回 rc=1 并打印
        "Unrecognized option 'live_start_index'"；
        而【网络/限流失败】返回的是 rc=5，错误行是
        "HTTP error 403/404/503" 之类，【与参数无关】。

        实测 13:09 那次连续 rc=5 是网络类失败（后查明根因是【代理环境】与
        【线程与进程解绑】，均与参数无关），并不是流不支持该参数。
        → 盲目回退到默认模式反而更糟：默认模式从播放列表【第一片】开播，
          落后直播边缘 ~56 秒 → 歌词整体错位 56 秒。

        因此这里只负责「等数据」，【不回退】；
        回退判定改由 unsupported_option() 精确匹配错误签名。
        """
        t0 = time.time()
        while time.time() - t0 < timeout:
            if self.got_data:
                # ★ 起播成功 → 重置失败计数与 URL 变体
                if self._fail_streak:
                    log(f"    ★ 起播恢复（此前连续失败 {self._fail_streak} 次）")
                self._fail_streak = 0
                self._url_var_idx = 0
                return True
            if self.proc is None or self.proc.poll() is not None:
                # ★ 2026-12-21：失败时才做诊断（正常运行不必多等 0.5 秒）
                #   打印「创建后多久退出 / 退出码 / 网络模式 / stderr 尾部」，
                #   便于事后区分「参数不支持(rc=1)」「网络失败(rc=5)」「被杀」。
                _rc = self.proc.poll() if self.proc is not None else None
                log(f"    [诊断] ffmpeg 已退出 rc={_rc} net={self._net_mode}"
                    f"（存活 {(time.time() - t0):.1f}s）")
                if self.err_tail:
                    log(f"    [诊断] stderr 尾部: {self.err_tail[-4:]}")
                # ★★★ 2026-12-21 自动轮换 URL 变体 ★★★
                #   起播失败（尤其是 rc=5 / 夭折）→ 换一个等价 URL 形式再试，
                #   绕过「按 URL 计数」的限流。最多轮换 5 种，超出则回到原 URL。
                self._fail_streak += 1
                if self._fail_streak % 2 == 0 and self._url_var_idx < 5:
                    self._url_var_idx += 1
                    log(f"    ★ 轮换 URL 变体 → #{self._url_var_idx}"
                        f"（累计失败 {self._fail_streak} 次）")
                return False   # 进程已退出 → 立刻失败，不用等满
            time.sleep(0.5)
        return self.got_data

    def unsupported_option(self) -> bool:
        """ffmpeg 是否因为「不认识的命令行选项」而退出。

        ★ 只有这种情况才允许回退掉 -live_start_index。
          判据：ffmpeg 打印 "Unrecognized option" / "Option not found"，
          且退出码是 1（参数错误）而不是 5（网络/输入错误）。
        """
        rc = self.proc.poll() if self.proc else None
        if rc != 1:
            return False
        with self.lock:
            blob = "\n".join(self.err_tail)
        return ("Unrecognized option" in blob
                or "Option not found" in blob
                or "Invalid argument" in blob)

    def _stderr_loop(self, proc=None, gen: int = -1) -> None:
        """追踪 ffmpeg 请求的分片序号 → 建立 PC 端的直播时间轴基准。

        ★★ 2026-12-21 重写：解决「错误行被进度噪音挤掉」的诊断盲区 ★★
          ffmpeg 的进度是用 \r 刷新的（同一行反复覆盖），
          readline() 会把一整串 "size=... time=..." 进度当成【一行】返回，
          几十秒就能把 err_tail 的 60 行配额占满 → 真正的报错行被挤掉。
          现在：
            ① 按 \r 和 \n 同时切分；
            ② 进度行（以 "size=" 开头）不进入 err_tail；
            ③ 原始字节同时 tee 到 ffmpeg_stderr.log（永不丢，可事后分析）；
            ④ err_tail 保留最近 200 条【有效】行。

        ★★ 同时绑定到【具体的进程实例】★★
          旧线程不能读新进程的管道（见 _read_loop 的说明）。
        """
        proc = proc or self.proc
        if proc is None or not proc.stderr:
            return
        # ★ 世代号（见 _read_loop 的说明）：旧线程不得污染新一代的
        #   err_tail / 分片序号 —— 否则诊断时会看到【上一个台】的错误行，
        #   严重误导排查（实测「stderr 尾部显示 4915，而实际在拉 20500066」）。
        if gen < 0:
            gen = self._gen
        # ★ 2026-12-21：日志写到【可写工作目录】而不是 __file__ 所在目录
        #   （exe 模式下 __file__ 在临时解压目录，写不进去且会丢）
        _fflog_path = os.environ.get("K10_FFLOG") or str(
            RT.app_dir() / "ffmpeg_stderr.log")
        try:
            _ff = open(_fflog_path, "ab", buffering=0)
        except Exception:
            _ff = None
        buf = b""
        try:
            while True:
                chunk = proc.stderr.read(4096)
                if not chunk:
                    break
                # ★ 原始输出全量落盘（诊断用，不依赖关键词过滤）
                if _ff is not None:
                    try:
                        _ff.write(chunk)
                    except Exception:
                        pass
                buf += chunk
                # 按 \r 和 \n 都要切分：ffmpeg 进度用 \r 刷新
                parts = re.split(rb"[\r\n]+", buf)
                buf = parts[-1]                       # 最后一段可能不完整，留着
                for raw in parts[:-1]:
                    line = raw.decode("utf-8", errors="replace").rstrip()
                    if not line:
                        continue
                    # ★ 进度噪音过滤：只保留真正的日志行
                    if line.startswith("size=") or line.startswith("  "):
                        continue
                    with self.lock:
                        if gen != self._gen:
                            return   # 上一代的线程 → 不再污染新一代状态
                        self.err_tail.append(line)
                        if len(self.err_tail) > 200:
                            del self.err_tail[:-200]
                    if "HLS request for url" not in line:
                        continue
                    idx = _seg_index_from_url(line)
                    if idx is None:
                        continue
                    lsec = _seg_live_sec_from_url(line)
                    with self.lock:
                        if gen != self._gen:
                            return
                        # 分片序号变化 → 记录新分片的起点基准（缓冲长度）
                        if idx != self._seg_index:
                            self._seg_bytes_since_base = 0
                        if self._seg_first_index is None:
                            # ★ 开播后请求的第一片 = 首片（缓冲内容的起点）
                            self._seg_first_index = idx
                        self._seg_index = idx
                        if lsec is not None:
                            self._seg_live_sec = lsec
                        self.seg_index_wall = time.time()
                        self.seg_seq.append((idx, self.seg_index_wall))
                        # 只保留最近 32 个，历史太久对时序没用
                        if len(self.seg_seq) > 32:
                            del self.seg_seq[:-32]
        except Exception:
            pass
        finally:
            if _ff is not None:
                try:
                    _ff.close()
                except Exception:
                    pass

    def seg_state(self) -> tuple[int | None, float]:
        """返回 (缓冲尾【真正对应】的分片序号, 该分片内已下载的秒数)。

        ★★★ 2026-12-21 关键修正 ★★★
          原来返回的是 ffmpeg【最新请求】的分片序号 —— 这是错的：
          ffmpeg 会【提前请求】下一片（还在下载、还没吐数据），
          实测 PC 缓冲尾落后直播边缘 14.08 秒 ≈ 2 个分片，
          而用「最新请求分片」算出来 pc_edge_lag ≈ 0 →
          取样点被多回溯了 14 秒 → 歌词比实际演唱慢 14 秒。

          正确做法：用【首片序号 + 已累积秒数】推算缓冲尾。
          ffmpeg 从直播边缘开播（-live_start_index -1），
          每请求一片就往缓冲里灌 7.04 秒（实测分片序号连续递增、不跳片），
          所以：缓冲尾片序号 = 首片序号 + 已累积的完整片数。
          ★ 不能用 len(self.buf) 算 —— 缓冲被 keep_sec 截断后长度不再等于累积量。
        """
        with self.lock:
            idx = self._seg_index
            first = self._seg_first_index
            if idx is None or first is None or not self.seg_seq:
                return None, 0.0
            # 本次开播以来累积的音频秒数（从首片开始算）
            acc = (idx - first) * SEG_SECONDS + self._seg_bytes_since_base / (PCM_RATE * 2)
            full = int(acc // SEG_SECONDS)
            tail_idx = first + full
            tail_progress = acc - full * SEG_SECONDS
            return tail_idx, tail_progress


    def _read_loop(self, proc=None, gen: int = -1) -> None:
        # ★★★ 2026-12-21 关键修复：绑定到【具体的进程实例】 ★★★
        #   原来循环里用 self.proc —— 而 start() 会把 self.proc 换成新进程，
        #   旧线程醒来后读到的就是【新进程的管道】，
        #   两个线程抢同一根 stdout → 数据错乱、ffmpeg 侧写阻塞而异常退出。
        proc = proc or self.proc
        if proc is None:
            return
        assert proc.stdout
        # ★★★ 世代号（generation）★★★
        #   上面那个修复只解决了「读错管道」，但没解决【写错状态】：
        #   stop() 只 join 3 秒，Windows 上 terminate() 可能没让旧进程立刻死
        #   → 旧 _read_loop 线程仍在跑 → 它把
        #       self.got_data = True
        #       self.last_data_ms = <旧流的时间>
        #     写进【新一代】的共享状态
        #   → 新进程刚起 2 秒就被 alive() 判成「87 秒没数据」→ 被杀 → 重启
        #   → rc=5 → 无限自我扼杀循环（实测切台后必现）。
        #   修法：每次 start() 递增 self._gen；线程只允许写【自己世代】的状态。
        if gen < 0:
            gen = self._gen
        chunk_bytes = PCM_RATE * 2  # 1 秒
        while not self._stop and proc.poll() is None:
            data = proc.stdout.read(chunk_bytes)
            if not data:
                break
            with self.lock:
                if gen != self._gen:
                    # 我已经是【上一代】的线程了 → 立刻退出，不再污染状态
                    return
                self.buf.extend(data)
                self.last_data_ms = time.time() * 1000
                self.got_data = True
                # 累计【当前分片内】已下载的字节 → 亚分片精度定位
                self._seg_bytes_since_base += len(data)
                maxlen = self.keep_sec * PCM_RATE * 2
                if len(self.buf) > maxlen:
                    del self.buf[:-maxlen]

    def _watch_exit(self, proc, gen: int, url: str) -> None:
        """监视 ffmpeg 进程退出，在【退出瞬间】取证退出码与 stderr 尾部。

        ★ 为什么必须有这个线程 ★
          主循环的 wait_first_data() 只能报告「进程已退出 rc=5」，
          但取不到退出原因（stderr 管道此时可能已被关闭/读空）。
          实测「服务内 rc=5 / 独立进程 100% 成功」的诡异现象，
          靠这个监视器才能拿到第一手证据。

        ★ 退出码含义（Windows）★
          5      = ERROR_ACCESS_DENIED
          0xC000013A = STATUS_CONTROL_C_EXIT（被 Ctrl+C / 控制台事件杀）
          0xC0000005 = 访问违例（崩溃）
        """
        if proc is None:
            return
        _t0 = time.time()
        while True:
            rc = proc.poll()
            if rc is not None:
                break
            if time.time() - _t0 > 3600:
                return
            time.sleep(0.05)
        _life = time.time() - _t0
        # 退出瞬间：把 stderr 管道里剩下的内容抢出来（可能已被读线程消费）
        _tail = ""
        try:
            if proc.stderr is not None:
                proc.stderr.flush()
        except Exception:
            pass
        with self.lock:
            if gen != self._gen:
                return          # 已被新一代取代 → 不报告（正常的重启）
            _tail = "\n".join(self.err_tail[-10:])
        _code = f"0x{rc & 0xFFFFFFFF:08X}" if isinstance(rc, int) and rc >= 0 else str(rc)
        _hint = ""
        if isinstance(rc, int) and rc >= 0:
            if rc == 0xC000013A:
                _hint = " ← STATUS_CONTROL_C_EXIT（被控制台事件杀掉）"
            elif rc == 0xC0000005:
                _hint = " ← 访问违例（崩溃）"
            elif rc == 5:
                _hint = " ← ERROR_ACCESS_DENIED"
        log(f"    ★ ffmpeg 退出 rc={rc} ({_code}) 存活={_life:.2f}s{_hint}")
        log(f"      url={url}")
        if _tail.strip():
            for _l in _tail.splitlines()[-6:]:
                log(f"      | {_l}")

    def stop(self) -> None:
        # ★★★ 2026-12-21 关键修复：必须等旧线程【真正退出】再返回 ★★★
        #   原来 stop() 只 terminate 进程就返回，但：
        #     · 旧的 _read_loop 线程还阻塞在 self.proc.stdout.read() 上
        #     · 旧的 _stderr_loop 线程还阻塞在 self.proc.stderr.read() 上
        #   而 start() 紧接着就把 self.proc 换成【新进程】→ 两个旧线程
        #   醒来后读到的是【新进程的管道】→ 与新线程抢同一根管道
        #   → stderr 数据错乱/丢失（实测 rc=5 时 stderr 完全是空的）
        #   → 甚至让 ffmpeg 侧写管道阻塞而异常退出。
        #   修法：先 terminate 进程（让阻塞的 read 返回 EOF），再 join 线程。
        self._stop = True
        _old = self.proc
        if _old is not None and _old.poll() is None:
            try:
                _old.terminate()
            except Exception:
                pass
        # 等待两个线程结束（最多 3 秒）
        for _t in (self.reader_thread, self.stderr_thread):
            if _t is not None and _t.is_alive():
                try:
                    _t.join(timeout=3)
                except Exception:
                    pass
        if _old is not None:
            try:
                _old.wait(timeout=2)
            except Exception:
                pass
            # ★★ 2026-12-21：terminate 后进程可能还活着（Windows 上
            #   ffmpeg 有时会忽略 terminate）→ 必须 kill 兜底，
            #   否则旧进程继续持有 CDN 连接 + 继续往管道写数据
            #   → 新进程的管道被污染（实测「起播 2 秒就判卡流」）。
            if _old.poll() is None:
                try:
                    _old.kill()
                except Exception:
                    pass
                try:
                    _old.wait(timeout=2)
                except Exception:
                    pass
            # ★ 显式关闭管道，释放句柄（Windows 上句柄泄漏会导致
            #   后续进程继承到异常状态）
            for _s in (_old.stdout, _old.stderr, _old.stdin):
                try:
                    if _s is not None:
                        _s.close()
                except Exception:
                    pass
        self.proc = None
        self.reader_thread = None
        self.stderr_thread = None
        with self.lock:
            self.buf.clear()

    def alive(self) -> bool:
        """流是否健康。★ 不只检查进程存活，还要检查数据新鲜度：
        HLS 直播流中断后 ffmpeg 常常不退出、只是停止输出，
        此时缓冲里是旧音频 → 会一直识别到旧歌（实测中文歌却显示英文歌词）。

        ★ 2026-12-18：超时 8s → 15s。单片 7.04s，ffmpeg 按整片批量吐数据，
          片与片之间 + 播放列表刷新 + CDN 慢片，实测偶发 >8s 无数据，
          8s 判定太激进 → 频繁误杀重启（用户看到歌词反复消失）。

        ★★★ 2026-12-21：起播期不能按 15 秒判死 ★★★
          -live_start_index -1 需要先下到【直播边缘】那一片才吐数据，
          实测某些台起播要 15 秒（实测 20500066 台：14.9 秒才开始吐），
          而 ffmpeg 是整片吐（一片 7.04 秒），中间天然有 7 秒空档。
          → 原来起播 15 秒内没数据就被判「卡流」→ 无限重启
            （实测 12:29~12:31 连续重启 10 次，一首歌都没识别出来）。
          → 规则：
            ① 起播后 40 秒内不判死（给足起播 + 首片时间）；
            ② 已经出过数据后，仍按 15 秒无数据判死。
        """
        if self.proc is None or self.proc.poll() is not None:
            return False
        if not self.got_data:
            # ★ 起播期：给 40 秒宽限
            elapsed = time.time() * 1000 - self.started_ms
            if elapsed > 40000:
                return False
            return True
        if self.last_data_ms and (time.time() * 1000 - self.last_data_ms) > 15000:
            return False   # 超过 15 秒没新数据 → 判定卡流
        return True

    def latest(self, sec: float, back_sec: float = 0.0) -> np.ndarray | None:
        """取 sec 秒 PCM（float32）。

        ★ back_sec：从缓冲尾部往前偏移多少秒再取。
          具体取值由主循环按「直播边缘滞后」动态计算（见 run() 里的注释），
          目标是让取到的片段 == 设备扬声器此刻正在播的内容。
        """
        need = int(sec * PCM_RATE) * 2
        back = int(back_sec * PCM_RATE) * 2
        with self.lock:
            if len(self.buf) < need + back:
                return None
            end = len(self.buf) - back
            raw = bytes(self.buf[end - need:end])
        return np.frombuffer(raw, dtype="<i2").astype(np.float32) / 32768.0

    def buf_span_sec(self) -> float:
        """当前缓冲里已累积的音频时长（秒）。"""
        with self.lock:
            return len(self.buf) / (PCM_RATE * 2)

    @property
    def seg_index(self) -> int | None:
        """ffmpeg 最新请求的直播分片序号（None = 还没拿到）。"""
        with self.lock:
            return self._seg_index

    @property
    def seg_live_sec(self) -> int | None:
        """ffmpeg 最新请求的分片在直播流中的起始秒偏移（None = 尚未拿到）。"""
        with self.lock:
            return self._seg_live_sec


# ---------------------------------------------------------------- 歌词状态机
class LyricSession:
    """当前歌曲的识别结果 + 进度推进。"""

    def __init__(self) -> None:
        self.key: str | None = None
        self.entry: dict | None = None
        self.start_ms: int = 0       # 该片段在歌曲内的位置
        self.anchor_wall: float = 0  # 识别时刻（time.time()）
        self.title = ""
        self.artist = ""
        # ★★★ 2026-12-18 时序对齐：片段的【直播时间轴】锚点 ★★★
        #   anchor_live_pos_sec：该片段内容在直播时间轴上的位置（秒，直播边缘为 0 基准）。
        #   取片段时用了 back_sec 回溯，所以这个位置 = 直播边缘位置 − back_sec。
        #   有了它，歌词进度就能直接换算成「设备此刻正在播的那一句」。
        self.anchor_live_pos_sec: float | None = None
        # ★★★ 2026-12-21 自举速率校正（纯 PC 端，无需设备配合）★★★
        #   实测发现：电台对歌曲做了【时间压缩】播放 ——
        #   连续两次识曲的 startMs 差 / 墙钟差 = 1.149（不是 1.0）。
        #   → 歌词按原曲时间轴推进，就必然越走越偏（用户反馈「歌词进度很不同步」）。
        #
        #   纯 PC 端的解法：每次【同一首歌】重新识曲时，用两次 startMs 的差
        #   除以墙钟差，直接测出这台电台上这首歌的【实际播放速率】，
        #   之后用这个速率推进歌词位置 —— 自举校准，不猜、不依赖设备参数。
        #
        #   rate = 1.0    正常速度
        #   rate = 1.149  电台把歌曲压缩成 87% 时长播放（歌词要跑得更快）
        self.rate: float = 1.0            # 实测播放速率（歌内秒 / 墙钟秒）
        self.rate_samples: int = 0        # 速率采样次数
        self._last_anchor_ms: int | None = None   # 上次识曲的 startMs
        self._last_anchor_wall: float = 0.0       # 上次识曲的墙钟时刻

        # ★★★ 2026-12-21 行对齐速率测量（重写）★★★
        #   问题：网易云 startMs 有 ±2~3 秒的量化误差，
        #        用「两次 startMs 的差 / 墙钟差」算速率，20 秒间隔下误差可达 ±24%
        #        → 实测速率在 0.80 / 0.94 / 1.21 之间乱跳 → 歌词忽快忽慢。
        #
        #   解法：把 startMs【吸附到最近的歌词行】——歌词行时间戳是权威歌曲时间轴，
        #        吸附后误差只剩「行间距」量级（2~5 秒 → ±1~2 秒）。
        #        再用「吸附后行时间戳差 / 墙钟差」算速率，并用最小二乘累积拟合，
        #        让所有历史样本共同决定速率，比两两相减稳得多。
        #
        #   ★ 吸附必须【单调】：歌词里常见重复副歌（同一句出现多次），
        #     盲目取「最近」会跳到后面那一句 → 速率算出离谱值。
        #     所以吸附时在【上一次吸附到的行】附近搜索，且不允许倒退。
        self.anchor_pos_ms: int = 0       # ★ 设备此刻所在的【绝对歌内位置】（ms）
        self._snap_idx: int = 0           # 上次吸附到的行下标（单调用）
        self._rate_samples: list[tuple[float, float]] = []   # (墙钟秒, 行时间戳秒)

    def set(self, hit: dict, live_pos_sec: float | None = None,
            anchor_wall: float | None = None,
            keep_rate: bool = True) -> bool:
        """anchor_wall：【取音频片段的时刻】。

        ★★★ 2026-12-18 补偿识曲耗时 ★★★
          startMs 对应的是「缓冲里那段音频」在歌曲里的位置，
          而那段音频是【取片段时刻】设备正在播的内容。
          识曲 HTTP 往返实测 2~3 秒：若把锚点放在【识别完成时刻】，
          歌词会恒定滞后这 2~3 秒 → 句句对不上。
          → 调用方必须传入取片段时刻作为锚点。
        """
        # ★ 识别结果校验：startMs 必须落在歌曲时长内。
        #   网易云偶尔把片段匹配到【错误位置】（实测 startMs=1478660ms=24分钟，
        #   而歌曲只有 4 分钟）→ 若不校验，current_line 立刻判定「歌曲结束」→
        #   清空→重识别→又是错误结果→死循环（实测词曲完全不对）。
        st = int(hit.get("startMs") or 0)
        du = int(hit.get("durMs") or 0)
        if du > 0 and st >= du:
            log(f"  丢弃错误匹配: {hit.get('title')} startMs={st} >= durMs={du}")
            return False
        entry = K.song_entry(hit)
        if not entry or not entry.get("lines"):
            return False
        self.key = f"{hit.get('title')}|{hit.get('artist')}"
        self.entry = entry
        self.start_ms = int(hit.get("startMs") or 0)
        self.anchor_wall = anchor_wall if anchor_wall is not None else time.time()
        self.anchor_live_pos_sec = live_pos_sec
        self.title = hit.get("title", "")
        self.artist = hit.get("artist", "")
        # ★★★ 自举速率测量（2026-12-21 重写）★★★
        #   旧做法：r = (startMs 差) / (墙钟差)
        #        网易云 startMs 有 ±2~3 秒量化误差，20 秒间隔下速率误差可达 ±24%
        #        → 实测速率在 0.80 / 0.94 / 1.21 之间乱跳 → 歌词忽快忽慢。
        #
        #   新做法（离线仿真验证）：
        #   ① 【速率】用原始 startMs 的最小二乘拟合 —— 误差 0.0056
        #      （两点相减是 0.1012，差 18 倍）
        #      最小二乘用全部样本共同拟合，独立的量化噪声被平均掉。
        #   ② 【锚点位置】用「单调吸附到歌词行」—— 让位置天然落在歌词行上，
        #      设备端扫行时不会卡在两行之间造成「整句延迟一行」。
        #      吸附必须单调：歌词常有重复副歌，盲目取「最近」会跳到
        #      后一次出现的那句 → 锚点假跳变。
        #   keep_rate=False（真换歌）→ 清掉旧样本，重新学速率。
        if not keep_rate:
            self.rate = 1.0
            self.rate_samples = 0
            self._last_anchor_ms = None
            self._last_anchor_wall = 0.0
            self._snap_idx = 0
            self._rate_samples.clear()
            # ★ 换歌：第一次锚点【不受上次位置限制】（从头找最近的行），
            #   但同样要吸附 —— 这样锚点天然落在歌词行上。
            snap_idx, snap_ms = self._snap_to_line(self.start_ms, first=True)
            self.anchor_pos_ms = snap_ms
            self._snap_idx = snap_idx
            # 记下第一个样本（后续样本凑够 2 个才能拟合）
            self._rate_samples.append((self.anchor_wall, self.start_ms / 1000.0))
        else:
            # 同一首歌：单调吸附（相对上次位置），避免重复副歌造成跳变
            snap_idx, snap_ms = self._snap_to_line(self.start_ms)
            # ★ 速率样本用【原始 startMs】（不是吸附值）
            #   离线仿真：原始 startMs 最小二乘误差 0.0056，
            #   行对齐版本误差 0.0221（吸附的量化误差反而更大）。
            #   吸附只用于【锚点位置】，不参与速率拟合。
            self._rate_samples.append((self.anchor_wall, self.start_ms / 1000.0))
            # 只保留最近 12 个样本（一首歌的时长量级），避免跨歌污染
            if len(self._rate_samples) > 12:
                del self._rate_samples[:-12]
            r = self._fit_rate()
            if r is not None:
                self.rate = r
                self.rate_samples = len(self._rate_samples)
                log(f"  ★ 实测播放速率 = {self.rate:.4f}"
                    f"（{len(self._rate_samples)} 个样本最小二乘, 吸附行 #{snap_idx}）")
            # ★ 锚点用【吸附后的行时间戳】而不是原始 startMs ——
            #   这样 current_pos_ms() 推进出来的位置天然落在歌词行上，
            #   设备端扫行时不会卡在两行之间造成「整句延迟一行」。
            self.anchor_pos_ms = snap_ms
            self._snap_idx = snap_idx
        self._last_anchor_ms = self.start_ms
        self._last_anchor_wall = self.anchor_wall
        log(f"★ 命中: {self.title} - {self.artist} (歌内 {self.start_ms}ms"
            f"{'' if live_pos_sec is None else f', 直播轴 {live_pos_sec:+.2f}s'}"
            f"{f', 速率 {self.rate:.3f}' if self.rate_samples else ''})")
        return True

    def _line_count(self) -> int:
        lines = self.entry.get("lines") if self.entry else None
        return len(lines) if lines else 0

    def _nearest_line(self, ms: int, lo: int, hi: int) -> tuple[int, int]:
        """在 [lo, hi) 行区间内找时间戳最接近 ms 的行，返回 (下标, 时间戳)。"""
        lines = self.entry.get("lines") if self.entry else None
        if not lines:
            return 0, int(ms)
        lo = max(0, min(lo, len(lines)))
        hi = max(lo, min(hi, len(lines)))
        times = [t for t, _tx in lines]
        best_i = min(range(lo, hi), key=lambda i: abs(times[i] - ms))
        return best_i, int(times[best_i])

    def _snap_to_line(self, ms: int, first: bool = False) -> tuple[int, int]:
        """把歌内位置【单调吸附】到歌词行。

        返回 (行下标, 该行时间戳 ms)。

        first=True：换歌后的【第一次】锚定 —— 不受上次位置约束，
                    在全表里找最近的行（此时还没有"上次"可言）。

        ★ 为什么不能简单取「最近行」：
          歌词里同一句常重复出现（副歌重复两遍），
          位置 A 同时靠近「第 1 遍的副歌」和「第 2 遍的副歌」时，
          简单取最近会随机跳到后面那遍 → 两次锚点差值出现 ±30 秒的假跳变
          → 速率算成 0.3 或 2.5。
        ★ 所以：从【上次吸附到的行】之后开始找，且只允许向前。
          窗口要够宽：20 秒的识曲间隔在 rate=0.82 时约前进 16 秒，
          相当于 3~5 行（行距 4 秒左右）→ 上界给 12 行。

        ★★★ 2026-12-21 关键修正：歌词【覆盖不全】时不能吸附 ★★★
          实测《那些爱过的事》：歌词源只有 40 行、时间轴只到 93888ms，
          而歌曲实际唱到 188737ms。
          → 后半程 startMs 全部超过最后一行时间戳，
            吸附会【一律贴到最后一行的同一时间戳】→
            行差恒为 0 → 速率算成 0.000 → 锚点停止推进
            → 偏差单调累积到 +34 秒（实测）。
          → 所以：当 ms 明显超出最后一行时间戳时，【放弃吸附】，
            直接用原始 startMs（此时没有更精细的参照，用原值反而更准）。
        """
        n = self._line_count()
        if not n:
            return 0, int(ms)
        lines = self.entry.get("lines") or []
        last_ms = lines[-1][0]
        first_ms = lines[0][0]
        # 行距中位数（用来判断「超出多少算脱离覆盖范围」）
        gaps = sorted(lines[i + 1][0] - lines[i][0] for i in range(n - 1))
        med_gap = gaps[len(gaps) // 2] if gaps else 4000
        # ★ 超出最后一行超过 1.5 个行距 → 歌词覆盖不到这里 → 不吸附
        if ms > last_ms + med_gap * 1.5:
            return n - 1, int(ms)   # 下标给末尾，但时间戳用原始值
        # ★★★ 2026-12-21 新增：早于第一行 → 歌词覆盖不到这里 → 同样不吸附 ★★★
        #   实测《对的人 - 庄心妍》：前奏 32 秒（歌词首行 32660ms），
        #   识曲 startMs=1260ms 落在歌词【之前】。
        #   原来这种情况会被强行吸附到首行(32660)，
        #   → 之后每次重锚算出的增量都是 +0ms（位置被钉死在同一行）
        #   → 被「增量合理性」判定为误匹配 → 每次重锚都被丢弃
        #   → 锚点永远停在第一次识曲，误差持续累积。
        #   现在：同样放弃吸附，直接用原始 startMs（没有更精细的参照时原值更准）。
        if ms < first_ms - med_gap * 1.5:
            return 0, int(ms)
        lo = max(0, self._snap_idx - 2)
        hi = min(n, self._snap_idx + 13)
        if first:
            lo, hi = 0, n
        best_i, best_ms = self._nearest_line(ms, lo, hi)
        # 若最优行在窗口前半部分（= 可能倒退），且当前行更接近，允许保留当前行
        if best_i < self._snap_idx:
            cur_i, cur_ms = self._nearest_line(ms, self._snap_idx, self._snap_idx + 1)
            if abs(cur_ms - ms) <= abs(best_ms - ms):
                best_i, best_ms = cur_i, cur_ms
        return best_i, best_ms

    def _fit_rate(self) -> float | None:
        """用最小二乘拟合「歌内时间 = k * 墙钟时间 + b」，返回斜率 k（=播放速率）。

        样本 < 2 个时返回 None（还不足以拟合）。
        斜率必须落在 [0.5, 2.0] 才采信，否则返回 None（异常样本不污染模型）。

        ★ 为什么必须累积多点而不是两点相减 ★
          startMs 的量化误差是【每次独立】的 ±2~3 秒，
          两点相减时误差不抵消（差值误差 ±4~6 秒 / 20 秒间隔 = ±0.2~0.3）
          → 实测速率在 0.65~0.97 之间乱跳。
          最小二乘用全部样本共同拟合，误差被平均掉
          → 实测稳态误差 ±0.02（离线仿真：真值 0.82 → 收敛到 0.819~0.840）。
        """
        pts = self._rate_samples
        if len(pts) < 2:
            return None
        n = len(pts)
        t0 = pts[0][0]
        xs = [p[0] - t0 for p in pts]
        ys = [p[1] for p in pts]
        mx = sum(xs) / n
        my = sum(ys) / n
        sxx = sum((x - mx) ** 2 for x in xs)
        sxy = sum((x - mx) * (y - my) for x, y in zip(xs, ys))
        if sxx <= 1e-6:
            return None
        k = sxy / sxx
        if not (0.5 <= k <= 2.0):
            return None
        # ★ 残差检验：拟合误差太大说明样本不自洽（可能混入误匹配）
        #   残差以秒计。样本是【原始 startMs】，含 ±3 秒量化噪声
        #   → 正常残差就有 3~4 秒；阈值放宽到 12 秒（约 3 行）
        resid = 0.0
        for x, y in zip(xs, ys):
            b = my - k * mx
            resid = max(resid, abs(k * x + b - y))
        if resid > 12.0:
            return None
        # ★ 只有 2 个样本时，最小二乘等价于两点相减，噪声很大（±0.2）。
        #   → 2 样本时也返回，但靠后续多点迅速纠正
        #     （离线仿真：3 样本后误差降到 0.02，8 样本后 0.006）。
        return k

    def current_line(self, offset_ms: int = 0) -> tuple[int, list[list]]:
        """按壁钟时间外推当前行，返回 (当前行索引, 9 行窗口)。

        ★★★ 时序模型（2026-12-18 重做）★★★

        设：
          · T_live = 此刻直播源正在播的内容的绝对时刻
          · T_dev  = 此刻【设备扬声器】正在播的内容的绝对时刻

        PC 端 ffmpeg 现在从直播边缘开播（-live_start_index -1），
        所以 PC 缓冲尾部 ≈ T_live − (分片级抖动 < 1 片)。
        片段是用 back_sec 回溯取的，故该片段内容对应 T_live − back_sec。

        设备端链路：HLS 下载 → 解码 → PCM 环(高水位 3.6s / 低水位 2.7s) → I2S
                   → 实际播放滞后约 3~4 秒（lag_sec 参数即此值）。

        歌词要显示设备此刻正在唱的那一句，就要求：
            pos_ms == 该片段内容在【设备正在播的内容】里的歌内位置

        推导：
            片段在设备正在播的内容里对应的歌内位置
              = start_ms + (T_dev − (T_live − back_sec)) * 1000
            而 T_dev = T_live − lag_sec（设备滞后直播边缘 lag_sec 秒）
              = start_ms + (back_sec − lag_sec) * 1000

        → 关键结论：歌词位置只取决于【back_sec − lag_sec】这一个差值，
          与 ffmpeg 从哪个分片开播无关（只要 PC 与设备拉同一个流）。
          这也正是原来算错的地方：原来用「识别时刻」当锚点，
          把 ffmpeg 自身的窗口滞后(≈52s)也算了进去 → 歌词整体错位。

        offset_ms：额外的人工微调（正数=歌词提前，负数=歌词延后）。
        """
        if not self.entry:
            return -1, []
        dur = float(self.entry.get("durMs") or 0) / 1000.0
        elapsed = time.time() - self.anchor_wall
        pos_ms = self.start_ms + int(elapsed * 1000) + offset_ms
        if pos_ms < 0:
            pos_ms = 0
        if dur > 0 and pos_ms > dur * 1000:
            return -2, []   # 歌已结束
        lines = self.entry["lines"]
        cur = -1
        for i, (t, _tx) in enumerate(lines):
            if t <= pos_ms:
                cur = i
            else:
                break
        base = max(0, cur - 2)
        win = [[t, tx] for t, tx in lines[base:base + 9]]
        # ★ 返回【窗口内索引】，不是全文行号！
        #   设备端用 cur 直接索引 l 窗口（l[cur] 是当前句）。
        #   原来推全文行号（如 cur=15）→ 设备 clamp 到窗口末尾(8) → 歌词超前好几行。
        return cur - base, win

    def full_payload(self, at_ms: int | None = None) -> dict | None:
        """★ 整首歌词模式：一次性把整首歌推给设备。

        设备端按歌词自带时间戳本地滚屏，PC 不再每 2 秒推窗口、
        也不再算「设备滞后几秒」——彻底摆脱对不精确时序的依赖。

        ★★★ 2026-12-21 关键：pos 字段 ★★★
        "pos" = 【收到这次推送时，设备此刻所处的歌内位置】(ms)，
        这是设备端滚屏的【计时基准】。

        为什么必须有它（实测《传奇》）：
          网易云识曲 startMs = 10800ms（片段在歌内 10.8 秒，正处长前奏）
          歌词首行时间戳     = 52520ms（52.5 秒才唱第一句）
        两者差 41.7 秒。设备端原来用【起始行的时间戳】当基准
        → 歌词恒定超前 41.7 秒；且重锚时 start 变 → 基准跳变 → 歌词倒退 4 行。
        改成「pos = 绝对歌内位置」后，设备从 0 行扫到最后一个 ms<=pos 的行
        → 既不超前也不倒退。

        at_ms：设备【此刻】对应的歌内位置（ms）。
          · 首次推送传 start_ms（识曲时的歌内位置）
          · 后续重锚传【按已流逝时间外推的当前位置】
            → 否则设备每次收到重锚都会【退回初始行】，歌词倒退一整段
              （实测重锚后设备从 82110ms 跳回 34640ms）
        """
        if not self.entry or not self.entry.get("lines"):
            return None
        lines = self.entry["lines"]
        # ★ 首次推送用【吸附后的锚点位置】（落在歌词行上），
        #   后续重锚用外推到当前位置。二者都必须是【绝对歌内位置】。
        pos = self.anchor_pos_ms if at_ms is None else max(0, int(at_ms))
        # ★★★ 2026-12-21：合并排版 ★★★
        #   把整首歌词按【像素宽度】合并成每行 2~3 句（用 2 个空格分隔），
        #   7 行可显示约 20 句（原来只有 7 句）。
        #   ★ 每行的 ms 取该行【最后一句】的时间戳
        #     → 设备端 lyricTick() 扫行找「最后一个 ms <= pos」，
        #       唱完该行最后一句才换行 → 当前句始终在显示的那一行里。
        merged = merge_lyric_lines(lines)

        # 起始行：在【合并后】的数组上取「包含 pos 的那一行」
        #   （即最后一个 ms <= pos 的行）——与设备端扫描规则完全一致。
        mstart = 0
        for i, (t, _tx) in enumerate(merged):
            if t <= pos:
                mstart = i
            else:
                break
        mstart = max(0, min(mstart, max(0, len(merged) - 3)))

        return {
            "st": "h",
            # ★ 歌名/歌手用 entry 里的（song_entry 已转简体），
            #   不用 self.title（识曲原始值，可能是繁体 → 设备字库乱码）
            "ti": self.entry.get("title") or self.title,
            "ar": self.entry.get("artist") or self.artist,
            # ★★★ 设备端滚屏的计时基准：收到推送时设备所处的【绝对歌内位置】
            "pos": int(pos),
            # ★★★ 2026-12-21：实测播放速率（新增字段）★★★
            #   设备端原来用「本地毫秒数 × 1.0」推进歌词位置，
            #   但电台对歌曲做了时间压缩播放（实测速率 0.75~1.02），
            #   → 两次重锚之间（60 秒）最多漂移 15 秒 → 歌词越走越偏。
            #   设备端改成 pos + elapsed * rate 推进，漂移降到 ±1 秒内。
            #   ★ 旧固件不认识这个字段 → 忽略即可，向后兼容。
            "rate": round(float(self.rate), 4),
            "start": mstart,
            # ★ 合并后的整行文本（每行含 2~3 句，空格分隔）
            "l": [[t, tx] for t, tx in merged],
        }

    def clear(self) -> None:
        self.key = None
        self.entry = None
        self.title = ""
        self.artist = ""
        # ★ 换歌 → 速率采样重置（速率是【每首歌】的）
        self._last_anchor_ms = None
        self._last_anchor_wall = 0.0
        self.rate = 1.0
        self.rate_samples = 0
        self.anchor_pos_ms = 0
        self._snap_idx = 0
        self._rate_samples.clear()

    def current_pos_ms(self, now: float | None = None) -> int:
        """★ 设备此刻所处的歌内位置（ms）——按【实测播放速率】外推。

        ★★★ 2026-12-21 关键修正 ★★★
          原来：pos = start_ms + (now - anchor_wall) * 1000
                （默认速率 1.0）
          实测：电台对歌曲做了时间压缩播放，
                按 1.0 推进 → 歌词越走越偏（用户反馈「进度很不同步」）。

        ★★ 速率不能用 startMs 的差来测 ★★
          网易云识曲返回的 startMs 有 ±2~3 秒的量化误差
          （实测：startMs 与最近歌词行的偏差在 -2400 ~ +2340ms 之间波动），
          → 20 秒间隔测速率，两次各带 ±2.4 秒误差 → 速率误差可达 ±24%
          → 实测算出的速率在 0.80 / 0.94 / 1.21 之间乱跳。

        ★★ 正确做法：把 startMs 吸附到最近的歌词行 ★★
          歌词行时间戳是【权威的歌曲时间轴】，
          吸附后用「行时间戳差 / 墙钟差」算速率，误差小得多。
          实测《趁早》：行时间戳差 8.5~8.8 秒 / 墙钟 10.3 秒 → 速率 ≈ 0.82。

        ★★★ 2026-12-21 最终版：两种估计器取优 ★★★
          离线仿真（真值 0.82，startMs 独立白噪声 ±3 秒，12 个样本）：
            · 两点相减（原始旧逻辑）      平均误差 0.1012
            · 原始 startMs 最小二乘         平均误差 0.0056  ← 最准！
            · 行对齐 + 最小二乘             平均误差 0.0221
           surprising 但有道理：
            最小二乘用【全部样本】共同拟合，噪声被平均掉；
            而「吸附到行」把连续的位置量化成行 → 反而引入了 ±半行距的离散误差。
          但行对齐的价值在于【锚点位置】落在歌词行上（设备端扫行更准），
          所以：位置用行对齐，速率用原始 startMs 最小二乘。
        """
        if not self.entry:
            return 0
        now = now if now is not None else time.time()
        # ★ 锚点位置：首次 set() 时是「吸附后的行时间戳」，
        #   之后每次重锚都会用新的吸附值覆盖 → 不会累积漂移。
        base = self.anchor_pos_ms or self.start_ms
        elapsed = (now - self.anchor_wall) * 1000.0
        return int(base + elapsed * self.rate)


# ---------------------------------------------------------------- 主逻辑
# ★ 2026-12-21：设备地址可能在运行中失效（IP 变动 / 设备重启换 IP）。
#   推送连续失败时自动重新探测，并把新地址写回这个列表，
#   主循环每轮从这里取地址 → 不用重启服务。
_device_addr = {"ip": DEVICE_IP}


def push_payload(device_ip: str, payload: dict, monitor: bool) -> bool:
    if monitor:
        log(f"[monitor] 推送内容: {json.dumps(payload, ensure_ascii=False)[:200]}")
        return True
    ok = K.push_lyrics_to_device(device_ip, payload)
    if not ok:
        log(f"推送失败: {K.STATE.last_error}")
        # ★ 连续推不上去 → 多半是设备地址变了 → 重新探测一次
        if K.STATE.last_error and ("timed out" in K.STATE.last_error
                                   or "refused" in K.STATE.last_error
                                   or "unreachable" in K.STATE.last_error):
            new_ip = resolve_device(device_ip)
            if new_ip != device_ip:
                log(f"★ 设备地址变更: {device_ip} → {new_ip}")
                _device_addr["ip"] = new_ip
                # ★ 同步落盘，哨兵收尾时要用最新地址
                _record_device_ip(new_ip)
    return ok


def run(device_ip: str, monitor: bool, ffmpeg: str, poll: bool = False,
        offset_ms: int = 0, lag_sec: float = DEFAULT_LAG_SEC,
        force_url: str = "") -> int:
    stream = StreamReader(ffmpeg)
    # ★ 登记为「当前活动拉流器」→ 关闭时能立刻收掉 ffmpeg
    global _ACTIVE_STREAM
    _ACTIVE_STREAM = stream
    session = LyricSession()
    edge = LiveEdge()          # ★ 直播边缘追踪（时序对齐基准）
    last_station: tuple[int, str, str] | None = None
    last_recognize = 0.0
    consecutive_restarts = 0   # 连续拉流死亡计数（退避用）
    last_push = 0.0
    last_song_key: str | None = None
    miss_streak = 0            # ★ 连续未命中次数（用于判定旧歌词是否已失效）

    log(f"K10 PC 拉流歌词服务启动（{'观察模式' if monitor else '推送模式'}）")
    # ★★★ 2026-12-21：单实例保护（PID 文件 + 存活检查，不用字节锁）★★★
    #   两个实例同时拉同一个电台流会互相干扰：
    #   CDN 对同一 IP 的并发 HLS 拉取会限流 → ffmpeg 直接退出（rc=5）
    #   → 实测「诊断脚本 + 服务」同时跑时，服务持续重启、一首歌都识别不出来。
    #
    #   ★★ 2026-12-21 血的教训：僵尸实例 ★★
    #   本轮排查 ffmpeg rc=5 花了很久，根因是【一个早就该退出的僵尸服务实例】
    #   仍持有锁并每 2 秒重启一次 ffmpeg → CDN 持续限流 →
    #   连我自己的诊断脚本也 100% 失败（手动跑却成功）。
    #   → 教训：单实例保护必须【能识别并清理僵尸】，否则僵尸会持续毒化环境。
    #
    #   ★ 为什么不用 msvcrt.locking 字节锁 ★
    #   实测字节锁在「同一文件被另一个进程以 r+ 打开」时行为不可靠：
    #   会出现「锁失败但文件里 PID=0」的假象，且无法区分僵尸与真实例。
    #   → 改成：文件里存 PID + 检查该 PID 是否存活。
    #      活 → 真有另一个实例 → 退出；死 → 僵尸 → 清理并接管。
    # ★ 2026-12-21：锁文件放【可写工作目录】
    #   exe 模式下 __file__ 在临时解压目录 → 锁文件会随进程消失 → 单实例保护失效。
    _lock_path = RT.app_dir() / ".k10_lyric_service.lock"

    def _pid_alive(pid: int) -> bool:
        if pid <= 0:
            return False
        try:
            import ctypes
            kernel32 = ctypes.windll.kernel32
            handle = kernel32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
            if not handle:
                return False
            code = ctypes.c_ulong()
            kernel32.GetExitCodeProcess(handle, ctypes.byref(code))
            kernel32.CloseHandle(handle)
            return code.value == 259      # STILL_ACTIVE
        except Exception:
            return True   # 判断不了就保守当作「活着」

    def _read_lock_pid() -> int:
        try:
            return int(_lock_path.read_text(encoding="utf-8").strip() or 0)
        except Exception:
            return 0

    _old_pid = _read_lock_pid()
    if _old_pid and _old_pid != os.getpid() and _pid_alive(_old_pid):
        log(f"★ 已有另一个歌词服务在运行（pid={_old_pid}）→ 本进程退出")
        return 2
    # ★★ 双保险：锁文件可能丢失（被清理工具删掉），此时按命令行扫一遍。
    #   本轮踩过的坑：僵尸服务不在锁文件里，但仍在后台每 2 秒重启 ffmpeg，
    #   把 CDN 打到限流，导致【所有】拉流（包括诊断脚本）100% 失败。
    _others = _find_other_instances()
    if _others:
        log(f"★ 检测到其他实例在运行: {_others} → 本进程退出")
        return 2
    if _old_pid:
        log(f"★ 发现僵尸实例（旧 pid={_old_pid} 已退出）→ 清理并接管")
    try:
        _lock_path.write_text(str(os.getpid()), encoding="utf-8")
    except Exception as exc:
        log(f"★ 无法写单实例锁文件: {exc} → 本进程退出")
        return 2
    log(f"单实例锁已获取 (pid={os.getpid()})")

    # ★★★ 2026-12-21 排查「服务内 ffmpeg 起播即 rc=5 且 stderr 全空」的过程记录 ★★★
    #   先后排除了多个假设，最终定位到【两个真因】（都已在代码中修复）：
    #     ① 【代理环境】：服务进程继承了 HTTP_PROXY → ffmpeg 走代理拉流
    #        → 代理路径与直连不同 → 被 CDN 拒绝 → rc=5、stderr 空。
    #        （手动测试用的是另一个 shell 环境，代理行为不同，
    #          所以「手动能跑」不能证明「服务也能跑」——这个迷惑性很强。）
    #     ② 【线程与进程解绑】：start() 换掉 self.proc 后，
    #        旧的读/写线程还在阻塞读旧管道 → 醒来时读到新进程的管道
    #        → 两线程抢管道 → ffmpeg 异常退出（Windows rc=5）。
    #   关键鉴别实验（可复用）：
    #     服务在 rc=5 循环时，手动拉【同一个流】成功
    #     ⇒ 排除 CDN 限流（限流会同时打掉手动）；
    #     服务在 rc=5 循环时，另一进程用【同一个 StreamReader 类】起流成功
    #     ⇒ 排除环境/流本身问题 ⇒ 锁定服务进程内部状态。
    #   → 纪律：诊断时【绝不能】与服务同时拉同一个流（会额外引入限流变量）。
    #     必须测时，先停服务；或用不同域名/不同台。
    # ★★★ 2026-12-21：先探测设备真实地址 ★★★
    #   硬编码 IP 会因 DHCP 变动而失效（实测 DEVICE_IP 写死 .102，
    #   设备实际 .101 → 每 8 秒推送一次全部 timeout，歌词从未上屏）。
    #   这里按候选列表探测，第一个 /api/health 返回 200 的即采用。
    device_ip = resolve_device(device_ip)
    _device_addr["ip"] = device_ip
    # ★ 2026-12-22：把设备地址落盘，供「收尾哨兵」在父进程被杀时读取 ★
    #   哨兵不知道 DHCP 后的真实地址 → 推 st:m 会打到错误主机。
    _record_device_ip(device_ip)
    log(f"设备: {device_ip} | ffmpeg: {'OK' if Path(ffmpeg).exists() else '未找到!'}")
    log(f"切台跟随: {'开启(每30s读一次设备)' if poll else '关闭(只在启动读一次，不干扰播放)'}")
    log(f"时序对齐: 设备滞后 {lag_sec}s | ffmpeg 从直播边缘开播 | 歌词微调 {offset_ms}ms")

    # ★★★ 2026-12-22 rc=5 诊断：把【本进程的真实启动上下文】打进日志 ★★★
    #   目的：后台模式必现 rc=5，前台/探针必成功，
    #        必须把「失败时的上下文」和「成功时的上下文」放一起对比。
    try:
        log(f"[上下文] pid={os.getpid()} ppid={os.getppid()} "
            f"frozen={RT.is_frozen()}")
        log(f"[上下文] sys.executable={sys.executable}")
        log(f"[上下文] _MEIPASS={getattr(sys, '_MEIPASS', '(none)')}")
        _e = _no_proxy_env()
        _pe = {k: v for k, v in os.environ.items()
               if k.startswith("_PYI") or k.startswith("_MEI")
               or k.lower().endswith("_proxy")}
        for _k in sorted(_pe):
            log(f"[上下文]   {_k} = {str(_pe[_k])[:100]}")
        log(f"[上下文] no_proxy_env 键数={len(_e)}（原 {len(os.environ)}）")
        log(f"[上下文] ffmpeg 原始={ffmpeg}")
        log(f"[上下文] ffmpeg 工作副本="
            f"{_working_copy_ffmpeg(ffmpeg)}")
    except Exception:
        pass

    try:
        # 首轮：拿当前台 + 启动拉流（带重试，切台/重启期间设备会短暂失联）
        cur = name = url = None
        for attempt in range(8):
            try:
                cur, name, url = get_current_station(device_ip)
                break
            except Exception as exc:
                log(f"首轮读设备失败 {attempt+1}/8: {type(exc).__name__}")
                time.sleep(4)
        if url is None:
            log("设备长时间无响应，退出")
            return 1
        # ★ --url：强制指定流（诊断用，不跟随设备切台）。
        #   用途：指定一个设备【没在播放】的台，用来验证
        #     「设备端拉流是否影响 PC 端起播」这一假设。
        if force_url:
            log(f"★ 强制使用流（忽略设备当前台）: {force_url}")
            cur, name, url = -1, "forced", force_url
        last_station = (cur, name, url)
        log(f"当前台 {cur}: {name} | {url}")
        edge.set_url(url)
        # ★★★ 2026-12-21 启动延迟：避开设备切台窗口 ★★★
        #   设备切台时，它自己的 HLS 下载链路也在拉同一个流。
        #   如果 PC 端在同一时刻起播 → 两个客户端同时从同一 CDN 拉同一流
        #   → 可能触发 CDN 限流 → ffmpeg 起播失败。
        #   实测：错开几秒就明显更稳。
        log(f"  等待 8s 再起播（避开设备切台窗口，减少 CDN 限流）")
        time.sleep(8)
        # ★★★ 2026-12-21 服务内 spawn 取证（只在 K10_SPAWNPROBE=1 时启用）★★★
        #   目的：在【服务真实起流的那一刻】先做一次裸 spawn 探测，
        #   与紧随其后的 stream.start() 做对照 —— 二者结果不同即锁定真凶。
        if os.environ.get("K10_SPAWNPROBE"):
            # ★★ 复刻服务起流前的全部前置动作 ★★
            #   resolve_device() 会探测 k10.local（mDNS）→ 可能改变
            #   Windows 的网络/解析器状态；get_current_station() 会
            #   建立到设备的 TCP 连接。两者都在起流【之前】发生。
            log("  [spawnprobe] 复刻前置动作：resolve_device + get_current_station")
            try:
                _dip = resolve_device(device_ip)
                log(f"  [spawnprobe] resolve_device → {_dip}")
                _c, _n, _u = get_current_station(_dip)
                log(f"  [spawnprobe] get_current_station → {_c}/{_n}/{_u}")
            except Exception as _exc:
                log(f"  [spawnprobe] 前置动作异常 {type(_exc).__name__}: {_exc}")

            _pf = ("C:/Users/<username>/AppData/Local/Microsoft/WinGet/Packages/"
                   "Gyan.FFmpeg_Microsoft.Winget.Source_8wekyb3d8bbwe/"
                   "ffmpeg-8.1.1-full_build/bin/ffmpeg.exe")
            _pc = [_pf, "-y", "-loglevel", "error", "-live_start_index", "-1",
                   "-i", url, "-ar", "8000", "-ac", "1", "-f", "s16le", "pipe:1"]
            for _i in range(4):
                _t0 = time.time()
                try:
                    _pp = subprocess.Popen(
                        _pc, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                        bufsize=0, stdin=subprocess.DEVNULL,
                        env=_no_proxy_env(),
                        creationflags=(subprocess.CREATE_NEW_PROCESS_GROUP
                                       | subprocess.CREATE_NO_WINDOW))
                except OSError as _exc:
                    log(f"  [spawnprobe{_i+1}] Popen OSError "
                        f"winerror={getattr(_exc,'winerror',None)} → {_exc}")
                    continue
                time.sleep(2.0)
                _rc = _pp.poll()
                log(f"  [spawnprobe{_i+1}] 裸spawn rc={_rc} "
                    f"life={time.time()-_t0:.2f}s")
                if _rc is None:
                    try:
                        _pp.terminate(); _pp.wait(timeout=5)
                    except Exception:
                        pass
                time.sleep(0.5)

            # ★★★ 精确对照：唯一变量 = 是否启动读线程 ★★★
            #   变体1：verbose + 不启动读线程（只 sleep）
            #   变体2：verbose + 启动读 stdout/stderr 的线程（模拟 _read_loop）
            _pv = [_pf, "-y", "-loglevel", "verbose", "-live_start_index", "-1",
                   "-i", url, "-ar", "8000", "-ac", "1", "-f", "s16le", "pipe:1"]
            for _v, _thr in (("verbose-无读线程", False),
                             ("verbose-有读线程", True)):
                for _i in range(4):
                    _t0 = time.time()
                    try:
                        _pp = subprocess.Popen(
                            _pv, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            bufsize=0, stdin=subprocess.DEVNULL,
                            env=_no_proxy_env(),
                            creationflags=(subprocess.CREATE_NEW_PROCESS_GROUP
                                           | subprocess.CREATE_NO_WINDOW))
                    except OSError as _exc:
                        log(f"  [对照 {_v} {_i+1}] OSError {_exc}")
                        continue
                    if _thr:
                        def _rd(_s, _buf):
                            try:
                                while True:
                                    _d = _s.read(4096)
                                    if not _d:
                                        break
                                    _buf.append(_d)
                            except Exception:
                                pass
                        _b1, _b2 = [], []
                        threading.Thread(target=_rd,
                                         args=(_pp.stdout, _b1), daemon=True).start()
                        threading.Thread(target=_rd,
                                         args=(_pp.stderr, _b2), daemon=True).start()
                    time.sleep(2.5)
                    _rc = _pp.poll()
                    log(f"  [对照 {_v} {_i+1}] rc={_rc} life={time.time()-_t0:.2f}s")
                    if _rc is None:
                        try:
                            _pp.terminate(); _pp.wait(timeout=5)
                        except Exception:
                            pass
                    time.sleep(0.5)
        if not stream.start(url):
            return 1
        # ★★★ 2026-12-21 韧性改造：启动起播失败 → 【快速轮换 URL 变体】★★★
        #   本轮定位结论（详见 wait_first_data 的注释）：
        #     rc=5 (ERROR_ACCESS_DENIED) 时 ffmpeg 存活仅 0.05~0.11s，
        #     而 ffmpeg 自身失败时退出码是 -138/-5/大负数，绝不会是正数 5
        #     → 说明是【外部终止】，且与流/参数/env/Job/父上下文都无关。
        #   → 对策：快速轮换【等价 URL 形式】（换 CDN 侧 key），
        #     再退到低频探测。期间设备照常播放（只是暂时没歌词）。
        if not stream.wait_first_data(timeout=20.0):
            _rc0 = stream.proc.poll() if stream.proc else None
            log(f"  ★ 启动起播未出数据（rc={_rc0}）→ 快速轮换 URL 变体重试")
            # ★ 2026-12-21：先快速轮换等价 URL 变体（每 3 秒一次，共 6 次），
            #   换 CDN 侧 key 绕开「按 URL 计数」的限流；
            #   全失败再进入慢速低频探测。这样恢复时间从数分钟降到十几秒。
            # ★★ 2026-12-22 修正：快速轮换的【第 3 次】起要切换网络路径 ★★
            #   之前 switch_net_mode() 定义了却【从未被调用】（全项目仅 1 处定义、0 处调用）
            #   → 「直连失败 → 换代理重试」的自愈能力形同虚设。
            #   实测 2026-12-22 09:58：服务起播连续 rc=5（刷机后设备 WiFi
            #   正在重连、自身也在拉同一个流，CDN 把 PC 端也拒了），
            #   同一份代码几分钟后又能正常起播 —— 说明是【路径/时序】问题，
            #   换一条网络路径正是对症的自愈手段。
            for _probe in range(6):
                time.sleep(3.0)
                stream.stop()
                # ★ 每 2 次轮换换一条网络路径（直连 ⇄ 代理）
                if _probe == 2:
                    stream.switch_net_mode()
                if not stream.start(url):
                    continue
                if stream.wait_first_data(timeout=12.0):
                    log(f"  ★ 探测第 {_probe+1}/6 次起播成功"
                        f"（{stream.net_mode} 变体#{stream._url_var_idx}）")
                    break
                log(f"  · 探测第 {_probe+1}/6 次仍失败"
                    f"（{stream.net_mode} 变体#{stream._url_var_idx}），继续等待")
            else:
                for _probe in range(6):
                    time.sleep(20.0)
                    stream.stop()
                    # ★ 低频阶段同样轮换网络路径
                    if _probe == 1:
                        stream.switch_net_mode()
                    if not stream.start(url):
                        continue
                    if stream.wait_first_data(timeout=25.0):
                        log(f"  ★ 低频探测第 {_probe+1}/6 次起播成功"
                            f"（{stream.net_mode}）")
                        break
                    log(f"  · 低频探测第 {_probe+1}/6 次仍失败"
                        f"（{stream.net_mode}），继续等待")
                else:
                    log("  ★ 12 次探测都失败 → 进入常规重试循环"
                        "（设备继续正常播放）")

        last_poll_device = time.time()
        last_heartbeat = time.time()

        while True:
            # ★★★ 2026-12-22：停止检查（放在节流之后，最长 0.5s 响应）★★★
            #   Ctrl+C / 关控制台窗口 / 外部调用 request_stop() 都走这里。
            if _STOP_EVENT.is_set():
                log("停止信号已收到 → 退出主循环")
                break
            # ★★★ 2026-12-22：节流统一放在【循环开头】★★★
            #   原因：原来 time.sleep(0.5) 在循环体【末尾】，
            #   而体内有多处 continue（「歌曲结束」「重锚增量超范围」等）
            #   → continue 直接跳到下一轮、跳过末尾的 sleep
            #   → 变成忙循环（实测「歌曲结束，等待下一首」分支空转，CPU 打满，
            #     设备端也拿不到下一首歌的歌词 → 表现为「时推时不推」）。
            #   放到开头后，任何 continue 路径都会重新经过节流。
            time.sleep(0.5)
            try:
                now = time.time()

                # ★ 2026-12-22：写「存活心跳」供收尾哨兵判断 ★
                #   哨兵同时看「父进程 PID」和「这个心跳」：
                #   即使 PID 被系统复用、或父进程被卡死，心跳一停哨兵也能收尾。
                try:
                    (RT.app_dir() / "heartbeat.txt").write_text(
                        f"{os.getpid()} {now:.1f}", encoding="utf-8")
                except Exception:
                    pass

                # ★ 2026-12-21：心跳日志。
                #   实测「未命中」路径不打日志 → 服务看起来像卡死（3 分钟零输出），
                #   无法区分「在正常工作但没识别到歌」和「线程真的卡住了」。
                if now - last_heartbeat >= 30.0:
                    last_heartbeat = now
                    _st = f"缓冲={stream.buf_span_sec():.0f}s " \
                           f"命中={'有' if session.entry else '无'}"
                    if session.entry:
                        _st += f" 歌={session.title} " \
                               f"锚点={session.current_pos_ms()/1000:.1f}s " \
                               f"速率={session.rate:.3f}"
                    log(f"心跳: {_st} | {_device_addr['ip']}")

                # ① 切台检测 —— 默认【不轮询】，只在 --poll 开启时低频读一次。
                #    ★ 绝不高频读设备：/api/radio/list 返回 13.9KB + 遍历 135 台，
                #      挤占设备 loopTask → 切台时掐断音频（实测断流/重启）。
                if poll and not force_url and (now - last_poll_device) >= POLL_INTERVAL:
                    last_poll_device = now
                    try:
                        pcur, pname, purl = get_current_station(device_ip)
                        if (pcur, pname, purl) != last_station:
                            log(f"★ 切台 {last_station[0]}→{pcur}: {pname}")
                            session.clear()
                            last_song_key = None
                            last_recognize = 0.0
                            miss_streak = 0
                            # ★ 切台 → 立刻清空设备上的旧歌词（否则新台未命中时，
                            #   屏幕上还挂着上一首歌的歌词 → 「词曲不是一首歌」）
                            push_payload(_device_addr["ip"], {"st": "m"}, monitor)
                            cur, name, url = pcur, pname, purl
                            edge.set_url(url)
                            # ★ 2026-12-21：切台后延迟 8 秒再起播。
                            #   设备此刻正在切台、它自己的下载链路也在拉这个流，
                            #   PC 端同时起播 → 同一 CDN 两个客户端 → 限流 → rc=5。
                            log("  等待 8s 再起播（避开设备切台窗口）")
                            time.sleep(8)
                            if not stream.start(url):
                                time.sleep(2)
                                continue
                            last_station = (cur, name, url)
                            # ★★ 2026-12-21 关键修复：切台后必须【等首片数据】★★★
                            #   原来这里只 sleep(2) 就 continue →
                            #   下一轮循环立刻走「② 拉流断了」判定：
                            #   ffmpeg 拉直播边缘要 15 秒才吐第一片数据，
                            #   而 alive() 在「已经出过数据后」按 15 秒无数据判死 →
                            #   刚起播 2 秒的新进程被判成「卡流」→ 被杀 → 重启
                            #   → 重启的进程遇到 CDN 限流 → rc=5
                            #   → 【切台后无限自我扼杀循环】，歌词从此再也不推送。
                            #   实测：18:31:23 切台 → 18:31:31 起播 → 18:31:33 被杀
                            #        → 18:31:33~18:35 连续 rc=5，歌词 valid:false。
                            #   修法：起播后主动等首片数据（最多 30 秒），
                            #   等到了再继续；没等到也不杀，让 alive() 的
                            #   「起播期 40 秒宽限」接管。
                            if stream.wait_first_data(timeout=30.0):
                                log("  ✓ 新台已出数据")
                            else:
                                log("  · 新台暂未出数据，等待中（起播宽限 40s）")
                            time.sleep(2)
                            continue
                    except Exception as exc:
                        log(f"轮询设备失败: {type(exc).__name__}（切台期间属正常）")

                # ② 拉流断了（含卡流检测）→ 重启
                #    ★ 必须同时清空 session：卡流期间识别到的是旧歌，
                #      不清空会一直显示旧歌词（实测中文歌显示英文歌词）。
                if not stream.alive():
                    # ★ 2026-12-18 用户反馈「正在播放，歌词突然没了」：
                    #   拉流中断 ≠ 设备停播 —— 设备有自己的 HLS 下载链路，
                    #   PC 这边 ffmpeg 挂了只是【暂时识不了新歌】，
                    #   已上屏的歌词必须继续显示（设备本地滚屏不依赖 PC）。
                    #   所以这里【不清空歌词、不推 st:m】，只重启拉流。
                    log("拉流中断，重启拉流（歌词保留，设备继续显示）...")
                    log(f"    [诊断] proc={'None' if stream.proc is None else stream.proc.poll()} "
                        f"got_data={stream.got_data} "
                        f"缓冲={stream.buf_span_sec():.1f}s "
                        f"距上次数据={(time.time()*1000 - stream.last_data_ms)/1000:.1f}s "
                        f"起播已过={(time.time()*1000 - stream.started_ms)/1000:.1f}s")
                    for _e in [x for x in list(stream.err_tail) if x.strip()][-8:]:
                        log(f"    [ffmpeg] {_e}")
                    log(f"    [ffmpeg] 原始 stderr 见: "
                        f"{os.environ.get('K10_FFLOG') or 'pc/ffmpeg_stderr.log'}")
                    # ★ 重启退避：连续死亡时别 2s 一次地疯狂重启。
                    # ★ 2026-12-21：退避下限从 2s 提到 6s。
                    #   2 秒一次重启会持续轰击 CDN → 可能触发限流 → 越重启越失败
                    #   （实测 21 秒内重启 4 次，每次都 rc=5，形成死循环）。
                    #   （注：rc=5 的真因已在别处根治 —— 代理环境、线程/进程解绑。
                    #     这里保留退避作为兜底，避免任何残余抖动被放大成死循环。）
                    restart_gap = min(6.0 + 5.0 * consecutive_restarts, 45.0)
                    consecutive_restarts += 1
                    # ★ 连续重启过多 → 换台重试（可能是这个台的流坏了）
                    #   同一台连挂 8 次还起不来 → 放弃这台，等设备换台
                    if consecutive_restarts >= 8:
                        log(f"★ 连续 {consecutive_restarts} 次拉流失败 → 长退避 60s 后重试"
                            f"（该台流可能有问题；设备继续正常播放，"
                            f"歌词保持上一次的内容）")
                        consecutive_restarts = 0
                        time.sleep(60)
                        if not stream.start(url):
                            continue
                        continue
                    if not stream.start(url):
                        time.sleep(restart_gap)
                        continue
                    # ★★ 2026-12-21：起播验证 + 参数回退（精准版）★★
                    #   只有 ffmpeg 明确报「不认识的选项」（rc=1 + Unrecognized option）
                    #   才允许去掉 -live_start_index。
                    #   rc=5（HTTP 错误 / CDN 限流）与参数无关 → 【绝不回退】，
                    #   而是退避重试：回退到默认模式会落后直播边缘 ~56 秒，
                    #   歌词会整体错位 56 秒，比暂时没歌词更糟。
                    if not stream.wait_first_data(timeout=20.0):
                        _rc = stream.proc.poll() if stream.proc else None
                        if _rc == 1 and stream.unsupported_option():
                            log("  ★ 该流不支持 -live_start_index -1"
                                f"（ffmpeg rc={_rc}）"
                                f" → 回退到默认模式（内容会落后，但能识曲）")
                            _LIVE_EDGE_UNSUPPORTED.add(url)
                            stream.stop()
                            if not stream.start(url):
                                time.sleep(restart_gap)
                                continue
                            stream.wait_first_data(timeout=20.0)
                        else:
                            # ★★★ 2026-12-21 韧性改造：统一用【低频探测】恢复 ★★★
                            #   本轮对照实验已经排除了「代理路径」「参数」「启动方式」
                            #   「代码路径」「env 大小」「Job 归属」「父进程上下文」
                            #   「URL」「设备同流」「双客户端」「loglevel」
                            #   等所有结构性原因：
                            #     · 独立进程 40/40 成功、detached 父上下文 40/40 成功；
                            #     · 服务失败的同时独立进程拉同一个流也成功；
                            #     · ffmpeg 自身失败时退出码是 -138/-5/大负数，
                            #       绝不会返回正数 5 → rc=5 必然是外部 TerminateProcess；
                            #     · 双客户端同流、A/B 双 URL 各 12/12 成功。
                            #   → 真凶极可能是【按 URL 计数的限流】或【安全软件的
                            #     进程管控】，二者都会随时间/请求数波动，
                            #     无法在离线实验里稳定复现。
                            #   → 正确的应对是【快速轮换等价 URL 变体 + 耐心重试】：
                            #     · 先用 5 种等价 URL 形式各试一次（每 3 秒一次），
                            #       换 CDN 侧 key，绕开「按 URL 计数」的限流；
                            #     · 全失败再进入慢速退避重试。
                            #
                            #   ★ 2026-12-21 关键改动：
                            #     原来每轮探测固定等 20 秒才重试 → 恢复要好几分钟，
                            #     期间歌词一直空着。现在【变体轮换优先】，
                            #     变体各试一遍只要 ~15 秒。
                            _variants_tried = 0
                            for _probe in range(6):
                                time.sleep(3.0)
                                # ★★ 2026-12-22：每 2 次探测切换一次网络路径 ★★
                                #   switch_net_mode() 此前从未被调用过（全项目 0 处调用），
                                #   「直连失败 → 换代理重试」的自愈能力形同虚设。
                                #   代理地址由启动器通过 K10_PROXY_HINT 传进来
                                #   （在清 *_proxy 环境变量之前快照下来的）。
                                if _probe == 2:
                                    stream.switch_net_mode()
                                log(f"  · 快速探测 {_probe+1}/6：尝试重新起播"
                                    f"（URL变体#{stream._url_var_idx}"
                                    f" 路径={stream.net_mode}）")
                                stream.stop()
                                if not stream.start(url):
                                    continue
                                if stream.wait_first_data(timeout=12.0):
                                    log(f"  ★ 探测成功（{stream.net_mode}"
                                        f" 变体#{stream._url_var_idx}）→ 恢复正常")
                                    consecutive_restarts = 0
                                    break
                                log(f"  · 探测 {_probe+1}/6 仍失败，继续等待")
                            else:
                                _cool_probe = 20.0
                                for _probe in range(4):
                                    time.sleep(_cool_probe)
                                    log(f"  · 低频探测 {_probe+1}/4：尝试重新起播")
                                    stream.stop()
                                    if not stream.start(url):
                                        continue
                                    if stream.wait_first_data(timeout=25.0):
                                        log(f"  ★ 探测成功（{stream.net_mode}）→ 恢复正常")
                                        consecutive_restarts = 0
                                        break
                                    log(f"  · 低频探测 {_probe+1}/4 仍失败，继续等待")
                                else:
                                    _cool = min(45.0 + 30.0 * consecutive_restarts, 180.0)
                                    log(f"  ★ 10 次探测都失败 → 再冷却 {_cool:.0f}s"
                                        f"（保持直播边缘模式，不改参数；"
                                        f"设备继续播放，歌词保持上一次的内容）")
                                    time.sleep(_cool)
                            continue
                    time.sleep(restart_gap)
                    continue
                consecutive_restarts = 0   # 流恢复健康 → 退避计数归零

                # ③ 识曲（定期 / 歌曲切换时）
                need_recognize = False
                if session.entry is None:
                    need_recognize = (now - last_recognize) >= RECOGNIZE_MIN_GAP
                else:
                    elapsed = now - session.anchor_wall
                    dur = float(session.entry.get("durMs") or 0) / 1000.0
                    # ① ★★★ 2026-12-21：同一首歌也要【定期重锚】★★★（每 20 秒）
                    #   目的有二：
                    #     · 测量【真实播放速率】（电台会压缩歌曲播放，实测 1.149）
                    #     · 纠正锚点漂移（不让误差随时间累积）
                    #   这两个都需要「同一首歌的两次识曲」才能算出来。
                    same_song_recheck = (now - last_recognize) >= SAME_SONG_RECHECK_GAP
                    # ② 歌快结束时复核下一首（时长已知）
                    near_end = (dur > 0 and elapsed > dur - 8)
                    # ③ ★ 兜底：时长未知(dur=0)或已超过 45 秒 → 强制复核。
                    #    原逻辑只在 dur>0 且 near_end 时复核，若 durMs=0 就【永远不复核】
                    #    → 切歌后一直推旧歌词（实测中文歌显示英文歌词）。
                    force_recheck = (dur <= 0 and elapsed > 20) or (elapsed > 45)
                    if near_end or force_recheck or same_song_recheck:
                        need_recognize = (now - last_recognize) >= RECOGNIZE_MIN_GAP

                if need_recognize:
                    # ★★★ 2026-12-18 时序对齐：取片段的【回溯量】 ★★★
                    #   目标：取到的这段音频 == 设备扬声器此刻正在播的内容。
                    #
                    #   直播边缘（最新内容）落后关系：
                    #     PC 缓冲尾部   ≈ 直播边缘 − pc_edge_lag   （分片级抖动，<1片）
                    #     设备正在播   = 直播边缘 − lag_sec        （HLS+解码+PCM环+I2S）
                    #
                    #   要让「片段内容」等于「设备正在播的内容」：
                    #     片段 = PC缓冲尾部 再往前回溯 d 秒
                    #     → 片段时刻 = 直播边缘 − pc_edge_lag − d
                    #     → 令其等于 直播边缘 − lag_sec
                    #     → d = lag_sec − pc_edge_lag
                    #
                    #   原来固定用 d = lag_sec（3.5），忽略了 ffmpeg 自身的滞后；
                    #   更严重的是原 ffmpeg 从播放列表【第一个】分片开播（落后 ~56 秒），
                    #   这 56 秒被整体算进了歌词进度 → 歌词行整体错位。
                    #   现在：① ffmpeg 用 -live_start_index -1 从直播边缘开播；
                    #        ② d 按实测的 pc_edge_lag 动态计算。
                    edge.refresh()
                    # ★★★ 2026-12-21 决定性修正：pc_edge_lag 改用【内容级实测】★★★
                    #   原来用「分片序号差 × 片长」推算 → 恒为 0（因为 ffmpeg 提前请求
                    #   后面几片，最新请求序号 ≈ 直播边缘序号）。
                    #   实测（把直播边缘片在 PC 缓冲里互相关定位）稳定得出 14.08 秒。
                    #   这个 14.08 秒正是「取片段位置」偏 14 秒的根源。
                    meas_lag = measure_pc_edge_lag(stream, url)
                    pc_seg, seg_progress = stream.seg_state()
                    calc_lag = edge.lag_behind_fine(pc_seg, pc_seg_progress=seg_progress)
                    if meas_lag is not None:
                        pc_edge_lag = meas_lag          # ★ 实测值优先
                    elif calc_lag is not None:
                        pc_edge_lag = calc_lag          # 推算值兜底
                    else:
                        pc_edge_lag = 0.0
                    d = lag_sec - pc_edge_lag
                    # ★ 回溯量 d 只受「不能取到未来」和「缓冲够长」约束，
                    #   片段长度由 latest() 内部保证（取不到就返回 None，不识曲）。
                    # ★ 2026-12-21：上限从 30s 放宽到 90s。
                    #   默认模式（不带 -live_start_index）从播放列表【第一片】开播，
                    #   落后直播边缘可达 ~56 秒（8 片 × 7.02s），
                    #   上限 30s 会导致取到的片段比设备正在播的【晚 26 秒】
                    #   → 歌词会稳定偏快 26 秒。
                    d = max(0.0, min(d, 90.0))
                    # 缓冲里要够 d + CLIP_SEC 秒，否则取不到（此时不识曲，等下一轮）
                    if stream.buf_span_sec() < d + CLIP_SEC + 0.2:
                        d = max(0.0, stream.buf_span_sec() - CLIP_SEC - 0.2)
                    if d < 0:
                        continue
                    # ★★★ 取片段的【精确时刻】= 歌词锚点 ★★★
                    #   startMs 对应这段音频在歌里的位置，而这段音频是「此刻设备
                    #   正在播的」。识曲 HTTP 往返 2~3 秒，锚点必须停在取片段这一刻，
                    #   不能等到识别完成才设，否则歌词句句滞后。
                    pull_wall = time.time()
                    pcm = stream.latest(CLIP_SEC, back_sec=d)
                    if pcm is not None:
                        seg = pcm[:int(CLIP_SEC * PCM_RATE)]
                        last_recognize = now
                        hits, err = K.recognize_ncm(seg)
                        if err:
                            log(f"识曲失败: {err}")
                        elif not hits:
                            # ★★ 2026-12-21：未命中【不清空】已有歌词 ★★
                            #   电台在歌曲之间会插播广告/口播，这几秒必然未命中。
                            #   原来一未命中就 session.clear() → 设备歌词被清空
                            #   → 用户反馈「正在播放，歌词突然没了」。
                            #   现在保留歌词，等下一次命中再换。
                            #
                            # ★★ 但不能【永远】保留 ★★
                            #   实测：切台到另一个电台后，新台的歌网易云收录不了
                            #   → 一直未命中 → 屏幕上还挂着【上一首歌】的歌词，
                            #     用户看到「词和曲完全不是一首歌」。
                            #   → 连续未命中超过 NASH_STALE_CLEAR 秒 → 清空。
                            miss_streak += 1
                            if session.entry is not None:
                                # ★★★ 2026-12-21 关键修正：未命中清空要看【歌是否还在唱】★★★
                                #   实测《One Night In 北京 - 信乐团》：
                                #     歌内位置已到 180 秒，而网易云只收录了前 2 分半
                                #     → 这一段【识曲必然未命中】，
                                #     但歌还在唱、歌词还有用
                                #     → 原来连续 4 次未命中（40 秒）就把歌词清空了
                                #     → 用户看到「歌词突然没了」（且歌还在唱）。
                                #   正确判据：
                                #     ① 歌【还没结束】（按实测速率算的歌内位置 < 时长）
                                #        → 说明只是这一段没被收录 → 【保留歌词】
                                #     ② 歌【早就结束】了 → 才是该清空的信号
                                #        （切台后新歌不被收录，旧歌早唱完却还挂着）
                                _dur = float(session.entry.get("durMs") or 0) / 1000.0
                                _pos = session.current_pos_ms(now) / 1000.0
                                _song_alive = (_dur > 0) and (_pos < _dur)
                                if _song_alive:
                                    # 降噪：新闻台/无人声段会持续未命中，
                                    # 每 10 秒一条日志太吵 → 每 5 次打一条
                                    if miss_streak % 5 == 1 or miss_streak == 1:
                                        log(f"未命中（{miss_streak}）—— 保留现有歌词"
                                            f"（歌仍在唱: 位置 {_pos:.0f}s / 时长 {_dur:.0f}s）")
                                elif miss_streak * RECOGNIZE_MIN_GAP >= NASH_STALE_CLEAR:
                                    log(f"连续未命中 {miss_streak} 次（>{NASH_STALE_CLEAR:.0f}s）"
                                        f"且歌已结束（位置 {_pos:.0f}s / 时长 {_dur:.0f}s）"
                                        f" → 清空旧歌歌词")
                                    push_payload(_device_addr["ip"], {"st": "m"}, monitor)
                                    session.clear()
                                    last_song_key = None
                                else:
                                    if miss_streak % 5 == 1 or miss_streak == 1:
                                        log(f"未命中（{miss_streak}）—— 保留现有歌词")
                                # 保留锚点，但不要立刻再识曲（避免限流）
                                last_recognize = now + RECOGNIZE_MIN_GAP
                            else:
                                # ★ 2026-12-21：没有任何歌词可保留时也要打日志，
                                #   否则「未命中」在日志里完全看不见，
                                #   表现得像服务卡死（实测 3 分钟零日志）。
                                # ★ 降噪：每 5 次打一条（新闻台会持续未命中）
                                if miss_streak % 5 == 1 or miss_streak == 1:
                                    log(f"未命中（{miss_streak}）—— 暂无歌词可推")
                                session.clear()
                                last_song_key = None
                        else:
                            # ★★★ 2026-12-21 候选选择修正 ★★★
                            #  网易云识曲会返回【多个版本】的候选，实测：
                            #    [0] 不要说话（翻唱热播） - Emo避难所
                            #    [1] 不要说话 - 陈奕迅
                            #    [2] ...
                            #  旧逻辑「取第一个 startMs 合法的」→ 挑中翻唱版
                            #  → 屏幕歌名显示「翻唱热播 / Emo避难所」，但用户听到的是陈奕迅。
                            #  新规则：优先选【正式版】（歌名不带 Live/翻唱/翻唱热播 等标记），
                            #  同名多版本里取 songId 最小/最经典的那个。
                            def _valid(h: dict) -> bool:
                                st = int(h.get("startMs") or 0)
                                du = int(h.get("durMs") or 0)
                                return st >= 0 and (du <= 0 or st < du)

                            def _is_remix(h: dict) -> bool:
                                """是否是【非正式版】候选（Live/翻唱/伴奏/Remix 等）。"""
                                t = f"{h.get('title') or ''} {h.get('artist') or ''}"
                                for kw in ("翻唱", "live", "Live", "LIVE", "remix", "Remix",
                                           "伴奏", "instrumental", "现场", "cover", "Cover",
                                           "抖音", "热播"):
                                    if kw in t:
                                        return True
                                return False

                            def _is_foreign(h: dict) -> bool:
                                """是否是【外文标题 / 翻译版】候选。

                                ★★★ 2026-12-22 新增 ★★★
                                实测（11:48）：
                                  11:48:11 ★ 命中: 别让情两难 - 天台阿哲   ← 正确（中文原唱）
                                  11:48:53 ★ 命中: Don't Let the Two Dilemmas
                                          - John William                    ← 错（英文翻唱版）
                                设备正在放的是中文歌，屏幕却显示英文词 → 「词曲不符」。
                                根因：网易云识曲会把【同一旋律的其它版本】一起返回，
                                而旧的「取第一个合法候选」规则对语言没有任何偏好，
                                候选顺序一变就跳到英文版。
                                → 判定：标题【完全不含汉字】但含拉丁字母 → 视为外文版。
                                """
                                t = (h.get("title") or "")
                                if not t:
                                    return False
                                for kw in ("英文版", "翻译版", "English Version",
                                           "Translation", "翻译"):
                                    if kw in t:
                                        return True
                                has_cjk = any("\u4e00" <= ch <= "\u9fff" for ch in t)
                                has_latin = any(ch.isascii() and ch.isalpha() for ch in t)
                                return has_latin and not has_cjk

                            def _script(title: str) -> str:
                                """歌名的文字体系：cjk（中文）/ latin（西文）/ other。"""
                                for ch in (title or ""):
                                    if "\u4e00" <= ch <= "\u9fff":
                                        return "cjk"
                                for ch in (title or ""):
                                    if ch.isalpha():
                                        return "latin"
                                return "other"

                            # ★★★ 候选选择（重写，2026-12-22）★★★
                            #  目标：① 别选翻唱/Live；② 别选外文翻译版；
                            #        ③ 【一旦锁定某首歌，后续识曲必须粘住它】，
                            #           不允许在候选顺序变化时跳到别的语言/版本。
                            #  规则优先级（从上到下，先满足先选）：
                            #   a) 与当前正在显示的歌【歌名相同】（归一化后）→ 粘住
                            #   b) 与当前正在显示的歌【文字体系相同】（中文歌→中文候选）
                            #   c) 标题含汉字的候选（中文电台以中文歌为主）
                            #   d) 非翻唱/Live、非外文翻译版
                            #   e) startMs 合法
                            #  全部不满足时才退回原来的「第一个合法候选」。
                            _locked_title = (session.title or "").strip()
                            _locked_script = _script(_locked_title) if _locked_title else ""

                            def _pick(pool: list[dict]) -> dict | None:
                                if not pool:
                                    return None
                                if _locked_title:
                                    same = [h for h in pool
                                            if _same_song_title((h.get("title") or "").strip(),
                                                                _locked_title)]
                                    if same:
                                        return same[0]
                                if _locked_script and _locked_script != "other":
                                    same_l = [h for h in pool
                                              if _script(h.get("title") or "") == _locked_script]
                                    if same_l:
                                        return same_l[0]
                                cjk = [h for h in pool
                                       if _script(h.get("title") or "") == "cjk"]
                                if cjk:
                                    clean = [h for h in cjk
                                             if not _is_remix(h) and not _is_foreign(h)]
                                    return clean[0] if clean else cjk[0]
                                clean = [h for h in pool
                                         if not _is_remix(h) and not _is_foreign(h)]
                                return clean[0] if clean else pool[0]

                            _pool = [h for h in hits if _valid(h)] or \
                                    [h for h in hits if h.get("startMs") is not None] or \
                                    list(hits)
                            hit = _pick(_pool)
                            if hit is None:
                                continue
                            if _is_remix(hit):
                                _alt = [h for h in _pool if not _is_remix(h)]
                                if _alt:
                                    hit = _pick(_alt)
                            key = str(hit.get("songId") or f"{hit['title']}|{hit['artist']}")
                            # ★★★ 2026-12-21：判断「是不是换歌」不能只看 songId ★★★
                            #   实测：同一首歌的不同翻唱版（王大二勇 / 猫老板）songId 不同，
                            #   songId 一变就被当成换歌 → 速率采样被清零、
                            #   歌词从头再来（实测 11:34→11:35 两次识曲歌手就变了）。
                            #   正确判据：【歌名相同】= 同一首歌（电台换版本时歌名不变）。
                            #   歌名相同但歌手不同 → 视为同一首歌的【版本漂移】，
                            #   保留速率采样，只更新锚点。
                            title_now = (hit.get("title") or "").strip()
                            title_prev = (session.title or "").strip()
                            same_title = bool(title_now) and _same_song_title(title_now,
                                                                             title_prev)
                            is_new_song = (key != last_song_key) and not same_title

                            # 该片段在直播时间轴上的位置（秒，直播边缘为 0，越负越旧）
                            live_pos = -(pc_edge_lag + d)

                            # ★★★ 2026-12-21 重构：同一首歌也要【重复锚定】★★★
                            #   原来只在「换歌」时 set()，导致：
                            #     ① 永远测不出播放速率（需要同一首歌的两次识曲做差）
                            #     ② 锚点一直停留在第一次识曲，误差随时间累积
                            #   现在每次识曲都 set()：
                            #     · 换歌   → 全新锚点
                            #     · 没换歌 → 【重锚】，顺带测速率，把漂移纠回来
                            if is_new_song:
                                if not session.set(hit, live_pos_sec=live_pos,
                                                   anchor_wall=pull_wall,
                                                   keep_rate=False):
                                    continue
                                last_song_key = key
                                log("  换歌 → 新锚点（速率重新学习）")
                            else:
                                expect = session.current_pos_ms(pull_wall)
                                new_ms = int(hit.get("startMs") or 0)
                                drift = new_ms - expect
                                # ★★★ 2026-12-21 关键修正：误匹配判定 ★★★
                                #   原来拿原始 startMs 与外推位置比：
                                #     网易云 startMs 有 ±3 秒量化误差，
                                #     正常重锚本来就会漂 ±3 秒 → 误判为误匹配而丢弃
                                #     → 锚点永远停在第一次识曲 → 误差无限累积
                                #   现在用【单调吸附】后的行比较，误差只剩半行距。
                                #
                                # ★★ 更重要：用【相对上一次锚点的增量】判断，而不是绝对位置 ★★
                                #   绝对位置会累积漂移：一旦锚点偏了 20 秒，
                                #   后面每一次重锚的绝对偏差都是 20 秒+ → 全被判误匹配
                                #   → 锚点再也无法纠正（实测偏差单调涨到 +34 秒）。
                                #   增量判断是「这次相对上次跳了多少」→ 不会累积。
                                snap_i, snap_ms = session._snap_to_line(new_ms)
                                last_ms = session.anchor_pos_ms
                                inc_drift = snap_ms - last_ms
                                # ★★★ 2026-12-21 关键修正：增量必须用【原始 startMs】★★★
                                #   原来用【吸附后的行时间戳】算增量：
                                #     吸附值是【离散的】，一旦歌词覆盖不到该位置
                                #     （前奏/间奏/尾奏落在歌词范围之外），
                                #     每次吸附都贴到同一行 → 增量恒为 +0ms
                                #     → 被判「超出合理范围」→ 每次重锚都被丢弃
                                #     → 锚点永远停在第一次识曲，误差持续累积。
                                #   实测《对的人 - 庄心妍》：前奏 32 秒，
                                #     歌词首行 32660ms，识曲 startMs=1260ms，
                                #     重锚吸附到首行 → 增量 +0ms → 被拒。
                                #   现在：增量用【原始 startMs 相对上次原始 startMs 的差】，
                                #     它是连续的，能真实反映歌内推进。
                                prev_raw = session._last_anchor_ms
                                if prev_raw is not None:
                                    inc_drift = new_ms - prev_raw
                                # 增量必须在合理范围：墙钟 dt 秒内，歌内推进应在
                                #   [dt*0.15, dt*2.5] 秒之间
                                #   ★ 下界不能太严：第一次锚点的吸附误差可达 ±3 秒，
                                #     下界取 dt*0.3 会被正常重锚误杀（实测 +3620ms
                                #     在 dt=20.3s 时被拒，而真实速率 0.66 → 正常推进 13 秒）
                                #   → 下界放宽到 dt*0.05（约 1 秒），只拦截真正的「倒退/跳变」
                                dt_wall = pull_wall - session.anchor_wall
                                lo_ok = int(dt_wall * 1000 * 0.05)
                                hi_ok = int(dt_wall * 1000 * 2.5) + 8000
                                if prev_raw is None or not (lo_ok <= inc_drift <= hi_ok):
                                    log(f"  重锚增量 {inc_drift:+d}ms 超出合理范围 "
                                        f"[{lo_ok}, {hi_ok}]（墙钟 {dt_wall:.1f}s）"
                                        f" → 判定误匹配，忽略")
                                    continue
                                # ★ 版本漂移（歌名同、歌手不同）也保留速率样本
                                artist_old = session.artist
                                session.set(hit, live_pos_sec=live_pos,
                                            anchor_wall=pull_wall,
                                            keep_rate=True)
                                extra = (f"，歌手 {artist_old} → {hit.get('artist')}"
                                         if same_title and hit.get("artist") != artist_old else "")
                                log(f"  重锚: 绝对偏差 {drift:+d}ms / "
                                    f"增量 {inc_drift:+d}ms（已吸收）{extra}")
                                # ★ 版本漂移：更新 last_song_key，
                                #   否则下一轮又会因 songId 不同而误判成「换歌」。
                                last_song_key = key

                            # 推整首歌词（设备本地滚屏）
                            # pos = 【推送时刻】设备所处的歌内位置（按实测速率换算）
                            # ★ 命中成功 → 未命中计数清零
                            miss_streak = 0
                            at_ms = session.current_pos_ms(time.time())
                            payload = session.full_payload(at_ms=at_ms)
                            if payload:
                                log(f"  推送: pos={at_ms}ms 行{payload['start']} "
                                    f"速率={session.rate:.3f} "
                                    f"(识曲耗时 {time.time() - pull_wall:.2f}s)")
                                push_payload(_device_addr["ip"], payload, monitor)
                                last_push = time.time()

                # ④ 整首歌词模式：命中时已在③推过；这里只做两件事
                #    a) 歌结束 → 清空设备歌词（回落热搜新闻）
                #    b) 每 60s 重发一次整首 —— 校正设备本地时钟与歌词时间戳的漂移
                if session.entry is not None:
                    dur = float(session.entry.get("durMs") or 0) / 1000.0
                    # ★ 2026-12-21：结束判定也必须按【实测速率】算歌内位置，
                    #   否则电台压缩播放时，歌还没唱完就被判定结束 → 歌词清空。
                    pos_ms = session.current_pos_ms(now)
                    if dur > 0 and pos_ms > dur * 1000:
                        log("歌曲结束，等待下一首")
                        push_payload(_device_addr["ip"], {"st": "m"}, monitor)
                        session.clear()
                        last_song_key = None
                        last_recognize = 0.0
                        continue
                    if now - last_push >= LYRIC_REANCHOR_INTERVAL:
                        last_push = now
                        # ★ 2026-12-21：重锚必须带【当前歌内位置】（按实测速率换算），
                        #   否则设备每次收到重锚都从初始行重新计时 → 歌词倒退
                        #   （实测：重锚后设备从 82110ms 跳回 34640ms）。
                        #   设备滚屏锚点是「推送时刻 + 该行时间戳」，
                        #   所以这里要传「推送时刻设备应该在的位置」。
                        at_ms = session.current_pos_ms(now)
                        payload = session.full_payload(at_ms=at_ms)
                        if payload:
                            log(f"  定时重锚: 歌内 {at_ms}ms → 行 {payload['start']} "
                                f"(速率 {session.rate:.3f}, 已过 {now - session.anchor_wall:.1f}s)")
                            push_payload(_device_addr["ip"], payload, monitor)

            except Exception as exc:
                # ★★★ 2026-12-22：单轮异常隔离 ★★★
                #   原来循环体【没有任何异常边界】：任一瞬时异常（网络抖动、
                #   设备临时无响应、某个第三方库抛错）都会让整个服务进程退出，
                #   而后台 exe 又不会自动拉起 → 歌词【永久停推】，
                #   症状就是用户说的「时推时不推」「现在就没有歌词推送」。
                #   现在：记录 traceback → 歇 1.5 秒 → 继续下一轮，服务不退出。
                log(f"★ 主循环异常（已隔离，继续运行）: "
                    f"{type(exc).__name__}: {exc}")
                for _l in traceback.format_exc().splitlines()[-8:]:
                    log("    " + _l)
                time.sleep(1.5)
                continue

    except KeyboardInterrupt:
        log("已停止")
    finally:
        # ★★★ 2026-12-22：关窗即停的清理链 ★★★
        #   目标（用户原话）：「关闭就退出推送歌词」。
        #   清理顺序很重要：
        #     ① 停 ffmpeg     → 不再占 CDN、不再拉流
        #     ② 推 st:m       → 设备端立刻停止滚屏（否则设备会靠
        #                       自己的 millis 继续推进最长 LYRIC_FRESH_MS
        #                       = 10 分钟，看起来像「还在推送」）
        #     ③ 删锁文件     → 下次启动不会误判成「僵尸实例」
        try:
            stream.stop()
        except Exception:
            pass
        try:
            _ACTIVE_STREAM = None
        except Exception:
            pass
        # ② 通知设备清空歌词
        try:
            _ip = _device_addr.get("ip") or device_ip
            if _ip and not monitor:
                log(f"清理：通知设备清空歌词 ({_ip})")
                push_payload(_ip, {"st": "m"}, False)
        except Exception as exc:
            log(f"清理：通知设备失败（忽略）: {type(exc).__name__}: {exc}")
        # ③ 清理锁文件
        try:
            if _read_lock_pid() == os.getpid():
                _lock_path.unlink()
        except Exception:
            pass
    return 0


# ★★★ 2026-12-21 服务内 spawn 差分诊断 ★★★
#   背景：服务内 ffmpeg 起播 0.05 秒就 rc=5（ERROR_ACCESS_DENIED），
#   而同一时刻任何独立进程起流 100% 成功（20/20）。
#   已排除：ffmpeg 参数、env 大小、Job 归属、creationflags、父进程上下文。
#   本函数在【服务自己的进程上下文】里跑一组 spawn 变体，
#   一次定位到底是哪一环导致 CreateProcess 失败。
def _spawndiag(url: str, ffmpeg: str) -> int:
    """在当前进程内做 spawn 差分矩阵。返回 0。"""
    log("=" * 60)
    log("★ spawn 差分诊断（在服务自身进程上下文内）")
    log("=" * 60)

    env_full = _no_proxy_env()
    # 极简环境：只保留 Windows 必需的
    env_min = {}
    for k in ("SystemRoot", "SYSTEMROOT", "PATH", "Path", "TEMP", "TMP",
              "SystemDrive", "windir", "WINDIR", "COMSPEC", "PATHEXT",
              "HOMEDRIVE", "HOMEPATH", "USERPROFILE", "APPDATA", "LOCALAPPDATA",
              "ProgramFiles", "ProgramData", "NUMBER_OF_PROCESSORS",
              "PROCESSOR_ARCHITECTURE", "OS"):
        if k in env_full:
            env_min[k] = env_full[k]
    log(f"  env_full 条数={len(env_full)}  env_min 条数={len(env_min)}")

    base = [ffmpeg, "-y", "-loglevel", "error",
            "-live_start_index", "-1", "-i", url,
            "-ar", "8000", "-ac", "1", "-f", "s16le", "pipe:1"]

    CF_NEWPG = subprocess.CREATE_NEW_PROCESS_GROUP
    CF_NOWIN = subprocess.CREATE_NO_WINDOW
    CF_DET = subprocess.DETACHED_PROCESS

    variants = [
        ("A NEWPG|NOWIN  env=full  pipe/pipe", base, env_full, CF_NEWPG | CF_NOWIN, True, True),
        ("B NEWPG|NOWIN  env=min   pipe/pipe", base, env_min, CF_NEWPG | CF_NOWIN, True, True),
        ("C 0            env=min   pipe/pipe", base, env_min, 0, True, True),
        ("D NEWPG|NOWIN  env=full  devnull  ", base, env_full, CF_NEWPG | CF_NOWIN, False, False),
        ("E DETACHED     env=min   pipe/pipe", base, env_min, CF_NEWPG | CF_NOWIN | CF_DET, True, True),
        ("F NEWPG|NOWIN  env=full  pipe/pipe", base, env_full, CF_NEWPG | CF_NOWIN, True, True),
    ]

    for name, cmd, env, flags, pout, perr in variants:
        t0 = time.time()
        try:
            p = subprocess.Popen(
                cmd,
                stdout=subprocess.PIPE if pout else subprocess.DEVNULL,
                stderr=subprocess.PIPE if perr else subprocess.DEVNULL,
                bufsize=0, stdin=subprocess.DEVNULL,
                env=env, creationflags=flags)
        except OSError as exc:
            log(f"  {name}: Popen OSError winerror="
                f"{getattr(exc, 'winerror', None)} → {exc}")
            continue
        time.sleep(3.0)
        rc = p.poll()
        life = time.time() - t0
        if rc is None:
            log(f"  {name}: ✔ 存活 life={life:.2f}s")
            try:
                p.terminate()
                p.wait(timeout=5)
            except Exception:
                pass
        else:
            log(f"  {name}: ✘ rc={rc} life={life:.2f}s")
            if perr:
                try:
                    _, err = p.communicate(timeout=3)
                    for l in (err or b"").decode("utf-8", "replace").splitlines()[-3:]:
                        log(f"      | {l}")
                except Exception:
                    pass
        time.sleep(0.8)

    # ── 变量 1：服务独有的前置状态 —— numpy(OpenBLAS 线程池) ──
    log("  --- 变量1：import numpy 之后再 spawn ---")
    try:
        import numpy  # noqa: F401
        _th = threading.active_count()
        log(f"  numpy 已加载，线程数={_th}")
    except Exception as exc:
        log(f"  numpy 导入失败: {type(exc).__name__}")
    for i in range(6):
        t0 = time.time()
        try:
            p = subprocess.Popen(base, stdout=subprocess.PIPE,
                                 stderr=subprocess.PIPE, bufsize=0,
                                 stdin=subprocess.DEVNULL, env=env_full,
                                 creationflags=CF_NEWPG | CF_NOWIN)
        except OSError as exc:
            log(f"  numpy后[{i+1}] Popen OSError winerror="
                f"{getattr(exc, 'winerror', None)} → {exc}")
            continue
        time.sleep(2.0)
        rc = p.poll()
        log(f"  numpy后[{i+1}] rc={rc} life={time.time()-t0:.2f}s "
            f"线程数={threading.active_count()}")
        if rc is None:
            try:
                p.terminate(); p.wait(timeout=5)
            except Exception:
                pass
        time.sleep(0.5)

    # ── 变量 2：服务独有的前置状态 —— urllib 设备请求 ──
    log("  --- 变量2：urllib 访问设备后再 spawn ---")
    # ★ 复刻服务起流前的完整前置链：resolve_device（mDNS 探测 k10.local）
    #   + get_current_station（到设备的 TCP 连接）
    try:
        _dip = resolve_device(DEVICE_IP)
        log(f"  resolve_device → {_dip}")
        _c, _n, _u = get_current_station(_dip)
        log(f"  get_current_station → {_c}/{_n}/{_u}")
    except Exception as _exc:
        log(f"  前置动作异常 {type(_exc).__name__}: {_exc}")
    for i in range(6):
        t0 = time.time()
        try:
            p = subprocess.Popen(base, stdout=subprocess.PIPE,
                                 stderr=subprocess.PIPE, bufsize=0,
                                 stdin=subprocess.DEVNULL, env=env_full,
                                 creationflags=CF_NEWPG | CF_NOWIN)
        except OSError as exc:
            log(f"  urllib后[{i+1}] Popen OSError winerror="
                f"{getattr(exc, 'winerror', None)} → {exc}")
            continue
        time.sleep(2.0)
        rc = p.poll()
        log(f"  urllib后[{i+1}] rc={rc} life={time.time()-t0:.2f}s")
        if rc is None:
            try:
                p.terminate(); p.wait(timeout=5)
            except Exception:
                pass
        time.sleep(0.5)

    # ── 再测 StreamReader 自身路径 ──
    log("  --- StreamReader 自身路径（循环压力）---")
    sr = StreamReader(ffmpeg)
    _rc_stat: dict[str, int] = {}
    for i in range(int(os.environ.get("K10_SD_LOOPS", "40"))):
        try:
            ok = sr.start(url)
        except Exception as exc:
            log(f"  SR[{i+1}] start() 异常 {type(exc).__name__}: {exc}")
            _rc_stat["EXC"] = _rc_stat.get("EXC", 0) + 1
            continue
        got = sr.wait_first_data(timeout=20.0)
        rc = sr.proc.poll() if sr.proc else None
        _k = f"rc={rc}"
        _rc_stat[_k] = _rc_stat.get(_k, 0) + 1
        if not got or rc is not None:
            log(f"  SR[{i+1}] start={ok} 出数据={got} rc={rc}")
            for l in (sr.err_tail[-4:] or []):
                log(f"      | {l}")
        sr.stop()
        time.sleep(1.0)
    log(f"  --- StreamReader 循环统计: {_rc_stat} ---")
    log("=" * 60)
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="K10 PC 拉流歌词服务")
    ap.add_argument("--device", default=DEVICE_IP, help="设备 IP")
    ap.add_argument("--ffmpeg", default=FFMPEG, help="ffmpeg 路径")
    ap.add_argument("--monitor", action="store_true", help="只观察不推设备")
    ap.add_argument("--poll", action="store_true",
                    help="开启切台跟随（每30s读一次设备；默认关闭以免打断播放）")
    ap.add_argument("--lag", type=float, default=DEFAULT_LAG_SEC,
                    help="设备音频滞后秒数（默认25=实测15+用户要求再延10；"
                         "调大=歌词整体延后）")
    ap.add_argument("--offset", type=int, default=0,
                    help="歌词时间微调ms（默认0；lag已做主对齐）")
    ap.add_argument("--url", default="",
                    help="强制指定流URL（诊断用；不跟随设备切台）")
    ap.add_argument("--spawndiag", default="",
                    help="spawn 差分诊断模式：指定流URL后只跑诊断矩阵")
    args = ap.parse_args()
    log(f"音频滞后 {args.lag}s / 歌词微调 {args.offset}ms")
    if args.spawndiag:
        return _spawndiag(args.spawndiag, args.ffmpeg)
    return run(args.device, args.monitor, args.ffmpeg, args.poll, args.offset,
               args.lag, args.url)


if __name__ == "__main__":
    sys.exit(main())
