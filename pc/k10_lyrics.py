#!/usr/bin/env python3
"""K10 网络电台歌词服务（PC 端常驻）。

链路：
    设备(截 8kHz 单声道 PCM) --POST /clip--> 本服务
        → 网易云识曲接口（shazam_v2 指纹，无需 key/登录/额度）
        → 拿到 歌名 + 歌手 + 歌曲内位置(startTime 毫秒)
        → LRCLIB 取带时间戳的同步歌词（syncedLyrics）
        → POST 回设备 /api/lyrics

★ 为什么识曲用网易云而不是 ACRCloud/AudD：
    网易云网页版的识曲接口本身就是公开的（form-urlencoded POST，无需 key、无需登录、
    无额度限制），实测单次查询 0.08~0.70 秒，返回 startTime 正好是歌词同步需要的
    「片段在歌曲内的位置」。

★ 指纹算法说明：
    网易云用的是 shazam_v2（与 Shazam 同源）：8kHz 单声道 → 对数幅度谱 →
    3x3 局部极大值 + 干扰抑制 + 竞争抑制取峰 → 打包 → zlib → AES-ECB → base64。
    本文件用 numpy 复刻（不依赖 librosa —— librosa 首次 import 要 2.5 秒，
    对常驻服务是浪费；且设备上传的已经是 8kHz 单声道，无需重采样）。

用法：
    python pc/k10_lyrics.py                 # 常驻服务，默认 0.0.0.0:8765
    python pc/k10_lyrics.py --port 8765 --device 192.168.1.102
    python pc/k10_lyrics.py --self-test audio.wav   # 不起服务，只跑识别+取词自检
"""
from __future__ import annotations

import argparse
import base64
import json
import os
import struct
import sys
import threading
import time
import urllib.parse
import urllib.request
import uuid
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import numpy as np

# ---------------------------------------------------------------- 常量

NCM_ENDPOINT = "https://interface.music.163.com/api/music/audio/match"
NCM_AES_KEY = b"4B97221F27F02907"
NCM_VERSION = b"hyai_1.2.0_client_1.0.0"
# 网易云只接受这些 duration 值，其他值直接 noMatchReason=10
LEGAL_NCM_DURATIONS = (2, 3, 4, 6, 9, 12, 15)

NCM_SAMPLE_RATE = 8000
FFT_SIZE = 2048
HOP_SIZE = 160
MIN_BIN = 25
MAX_BIN = 1023

LRCLIB_BASE = "https://lrclib.net"
UA = ("Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
      "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36")
LRCLIB_UA = "K10Lyrics/1.0 (K10 radio lyrics on ESP32-S3)"

# ★ 歌词窗口行数：设备端内存极紧（.bss 增量红线 < 2KB），
#   所以【不下发整首歌词】，只下发当前行附近的窗口，设备按需再要下一页。
LYRIC_WINDOW_LINES = 9
# 设备端一次上传的音频长度（秒）。实测：3 秒是可靠下限（2 秒仅 3/15 命中）。
CLIP_SECONDS = 3
CLIP_BYTES = CLIP_SECONDS * NCM_SAMPLE_RATE * 2      # 8kHz int16 → 48000 字节

# 代理绕过：PC 上装了代理软件时，urllib 会把局域网请求也交给代理 → 推送失败。
# 这里对局域网地址强制直连（与 k10_http.py 同一套思路）。
import ipaddress


def _is_lan(host: str) -> bool:
    h = (host or "").strip().strip("[]")
    if not h:
        return False
    if h.endswith(".local") or h.endswith(".lan") or h.endswith(".home"):
        return True
    try:
        return ipaddress.ip_address(h).is_private
    except ValueError:
        return False


_DIRECT_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def http_get_json(url: str, timeout: int = 12) -> dict | list:
    req = urllib.request.Request(url, headers={"User-Agent": LRCLIB_UA,
                                               "Accept": "application/json"})
    host = urllib.parse.urlparse(url).hostname or ""
    opener = _DIRECT_OPENER if _is_lan(host) else urllib.request.build_opener()
    with opener.open(req, timeout=timeout) as resp:
        # ★ 2026-12-21：不用 utf-8+ignore（会静默丢弃半个 UTF-8 字符），
        #   改用 _decode_text（严格 UTF-8 → GB18030 → replace 兜底）。
        return json.loads(_decode_text(resp.read()))


def http_post_form(url: str, fields: dict, timeout: int = 15) -> dict:
    data = urllib.parse.urlencode(fields).encode("utf-8")
    req = urllib.request.Request(
        url, data=data,
        headers={"Accept": "*/*",
                 "Content-Type": "application/x-www-form-urlencoded; charset=UTF-8",
                 "User-Agent": UA})
    host = urllib.parse.urlparse(url).hostname or ""
    opener = _DIRECT_OPENER if _is_lan(host) else urllib.request.build_opener()
    with opener.open(req, timeout=timeout) as resp:
        return json.loads(_decode_text(resp.read()))


# ---------------------------------------------------------------- 网易云指纹


def _aes_ecb_encrypt(data: bytes) -> bytes:
    """AES-128-ECB 加密（网易云指纹用固定密钥）。

    优先用 cryptography；没有就退化到纯 Python 实现（每次只加密 ~1KB，速度够用）。
    """
    try:
        from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
        enc = Cipher(algorithms.AES(NCM_AES_KEY), modes.ECB()).encryptor()
        return enc.update(data) + enc.finalize()
    except ImportError:
        return _aes_ecb_pure(data)


# --- 纯 Python AES-128-ECB（仅在没装 cryptography 时使用）---
_AES_SBOX = None


def _build_sbox() -> list[int]:
    p = q = 1
    sbox = [0] * 256
    while True:
        p = p ^ ((p << 1) & 0xFF) ^ (0x1B if p & 0x80 else 0)
        q ^= q << 1
        q ^= q << 2
        q ^= q << 4
        q &= 0xFF
        if q & 0x80:
            q ^= 0x09
        x = q ^ ((q << 1) | (q >> 7)) ^ ((q << 2) | (q >> 6)) ^ ((q << 3) | (q >> 5)) ^ ((q << 4) | (q >> 4))
        sbox[p] = (x ^ 0x63) & 0xFF
        if p == 1:
            break
    sbox[0] = 0x63
    return sbox


def _aes_ecb_pure(data: bytes) -> bytes:
    global _AES_SBOX
    if _AES_SBOX is None:
        _AES_SBOX = _build_sbox()
    sbox = _AES_SBOX
    # 密钥扩展（128 位）
    rcon = [0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1B, 0x36]
    w = [list(NCM_AES_KEY[i * 4:i * 4 + 4]) for i in range(4)]
    for i in range(4, 44):
        t = list(w[i - 1])
        if i % 4 == 0:
            t = t[1:] + t[:1]
            t = [sbox[b] for b in t]
            t[0] ^= rcon[i // 4 - 1]
        w.append([w[i - 4][j] ^ t[j] for j in range(4)])

    def xtime(a: int) -> int:
        a <<= 1
        return (a ^ 0x1B) & 0xFF if a & 0x100 else a

    out = bytearray()
    for off in range(0, len(data), 16):
        blk = list(data[off:off + 16])
        s = [blk[i] ^ w[i // 4][i % 4] for i in range(16)]
        for rnd in range(1, 11):
            s = [sbox[b] for b in s]
            # ShiftRows
            s = [s[0], s[5], s[10], s[15], s[4], s[9], s[14], s[3],
                 s[8], s[13], s[2], s[7], s[12], s[1], s[6], s[11]]
            if rnd != 10:
                ns = []
                for c in range(4):
                    a = s[c * 4:c * 4 + 4]
                    t = a[0] ^ a[1] ^ a[2] ^ a[3]
                    ns += [a[i] ^ t ^ xtime(a[i] ^ a[(i + 1) % 4]) for i in range(4)]
                s = ns
            s = [s[i] ^ w[rnd * 4 + i // 4][i % 4] for i in range(16)]
        out += bytes(s)
    return bytes(out)


def _pkcs7_pad(data: bytes, bs: int = 16) -> bytes:
    """PKCS#7 填充。

    ★ 注意块大小单位：cryptography 的 ``padding.PKCS7(n)`` 中 n 是【比特】，
      所以 resona 的 ``PKCS7(128)`` 实际是 16 字节对齐（AES 块 = 16 字节）。
      若按字节语义写成 128 字节对齐，密文会多出 48 字节，
      网易云解不出指纹 → 恒定 0 命中（2026-12-18 踩过）。
    """
    n = bs - (len(data) % bs)
    return data + bytes([n]) * n


def compute_log_spectrogram(pcm8k: np.ndarray) -> np.ndarray:
    """8kHz 单声道 → 居中对数幅度谱（frames x 1025 bins）。"""
    pcm = pcm8k.astype(np.float32, copy=False)
    if pcm.size < FFT_SIZE:
        pcm = np.pad(pcm, (0, FFT_SIZE - pcm.size))
    n_frames = 1 + (pcm.size - FFT_SIZE) // HOP_SIZE
    if n_frames <= 0:
        return np.empty((0, FFT_SIZE // 2 + 1), dtype=np.float32)

    n = np.arange(FFT_SIZE, dtype=np.float32)
    window = (0.54 - 0.46 * np.cos(2.0 * np.pi * n / (FFT_SIZE - 1))).astype(np.float32)
    stride = pcm.strides[0]
    frames = np.lib.stride_tricks.as_strided(
        pcm, shape=(n_frames, FFT_SIZE), strides=(HOP_SIZE * stride, stride))
    spec = np.fft.rfft(frames * window[None, :], n=FFT_SIZE, axis=1)
    mag = np.sqrt(np.maximum(spec.real.astype(np.float32) ** 2 +
                              spec.imag.astype(np.float32) ** 2, 1e-24))
    log_spec = np.log(mag).astype(np.float32)
    log_spec -= float(np.mean(log_spec))
    return log_spec


def extract_peaks(log_spec: np.ndarray) -> list[tuple[int, int, float]]:
    """取星座峰：3x3 局部极大 + 干扰抑制 + 竞争抑制 + 逐帧跳帧。

    ★ 这里刻意用 scipy.ndimage 的 maximum_filter / uniform_filter，
      而不是手写 numpy 分块实现 —— 手写版本在「竞争抑制」的窗口分块边界上
      与原算法不等价，实测导致网易云识曲【零命中】。
      scipy 是 PC 端常驻服务的合理依赖（本机已装 1.17.1），正确性优先于省依赖。
    """
    from scipy.ndimage import maximum_filter, uniform_filter

    n_frames, n_bins = log_spec.shape
    if n_frames == 0 or n_bins <= MAX_BIN:
        return []

    # 1) 3x3 局部极大
    local_max_3x3 = maximum_filter(log_spec, size=(3, 3), mode="nearest")
    is_local_max = (log_spec == local_max_3x3) & (log_spec > 0.0)

    # 频率带限制（~100Hz - 4000Hz）
    bin_mask = np.zeros(n_bins, dtype=bool)
    bin_mask[MIN_BIN:MAX_BIN + 1] = True
    is_local_max &= bin_mask[None, :]

    # 2) 干扰邻域均值（±5 帧 / ±10 bin）
    neigh_mean = uniform_filter(log_spec, size=(11, 21), mode="nearest")
    passes_interference = (neigh_mean > 2.0) | ((log_spec - neigh_mean) > 1.0)

    # 3) 竞争抑制（±8 帧 / ±30 bin 内不得有严格更大值）
    rival_max = maximum_filter(log_spec, size=(17, 61), mode="nearest")
    survives_rival = log_spec >= rival_max

    candidate_mask = is_local_max & passes_interference & survives_rival

    peaks: list[tuple[int, int, float]] = []
    skip_next = False
    for frame_idx in range(n_frames):
        if skip_next:
            skip_next = False
            continue
        bins = np.flatnonzero(candidate_mask[frame_idx])
        if bins.size > 0:
            for bin_idx in bins:
                peaks.append((int(bin_idx), int(frame_idx),
                              float(log_spec[frame_idx, bin_idx])))
            skip_next = True
    return peaks


def encode_fingerprint(pcm8k: np.ndarray, duration_seconds: float) -> str:
    """8kHz 单声道 PCM → 网易云 rawdata（base64）。"""
    log_spec = compute_log_spectrogram(pcm8k)
    peaks = extract_peaks(log_spec)
    chunks: list[bytes] = [
        struct.pack("<I", len(NCM_VERSION)), NCM_VERSION,
        struct.pack("<Iff", 0, 0.0, float(duration_seconds)),
        b"FPVER", struct.pack("<I", len(NCM_VERSION)), NCM_VERSION,
        b"Peak", struct.pack("<I", len(peaks)),
    ]
    for bin_idx, frame_idx, val in peaks:
        chunks.append(struct.pack("<iif", bin_idx, frame_idx, val))
    compressed = zlib.compress(b"".join(chunks), level=6)
    encrypted = _aes_ecb_encrypt(_pkcs7_pad(compressed, 16))
    return base64.b64encode(encrypted).decode("ascii")


def choose_legal_duration(actual_seconds: float) -> tuple[int, float]:
    """把实际时长夹到网易云支持的桶里。"""
    clamped = max(1.5, min(float(actual_seconds), 15.5))
    best = min(LEGAL_NCM_DURATIONS, key=lambda d: (abs(d - clamped), -d))
    if abs(clamped - best) <= 0.8:
        return best, clamped
    return best, float(best)


# ---------------------------------------------------------------- 网易云识曲


# ---------------------------------------------------------------- 限流
#
# ★ 网易云识曲接口的频率限制极严（2026-12-18 实测）：
#   连续请求会返回 {"code":405,"msg":"操作频繁，请稍候再试"}，
#   实测冷却时间【超过 240 秒】仍未恢复（静默 300 秒后新 sessionId 依然 405）。
#   → 识曲是【稀缺资源】，不能「每次上传都识曲」。
#   本服务据此把识曲当作「按需调用的配额」：
#     · 全局串行化（同一时刻只允许一个识曲请求在飞）
#     · 命中 405 → 指数退避（240s → 480s → 900s 封顶）
#     · 设备端的探测节奏由本服务返回的 nextProbeMs 决定，
#       常态是「一首歌只复核一次」，而不是周期性狂刷。
NCM_BASE_COOLDOWN = 240      # 首次退避（秒）——实测 300 秒都没恢复，故从 240 起
NCM_MAX_COOLDOWN = 900       # 退避封顶（秒）
NCM_LOCK = threading.Lock()
_throttle_until = 0.0          # 冷却结束时刻（time.monotonic 基准）
_ncm_cooldown = NCM_BASE_COOLDOWN   # 当前冷却时长（秒）


def ncm_throttled() -> bool:
    return time.monotonic() < _throttle_until


def ncm_cooldown_left() -> float:
    return max(0.0, _throttle_until - time.monotonic())


def recognize_ncm(pcm8k: np.ndarray) -> tuple[list[dict], str | None]:
    """拿 8kHz 单声道 PCM 去网易云识曲。

    返回 (hits, err)：
      hits = 命中列表（含歌名/歌手/startTime）
      err  = None 正常；"throttled" 被限流；其他字符串为异常原因
    """
    if ncm_throttled():
        return [], "throttled"
    dur = pcm8k.size / NCM_SAMPLE_RATE
    form_dur, target = choose_legal_duration(dur)
    n = int(round(target * NCM_SAMPLE_RATE))
    seg = pcm8k[:n] if pcm8k.size >= n else np.pad(pcm8k, (0, n - pcm8k.size))
    rawdata = encode_fingerprint(seg, target)
    # ★ 全局串行化：同一时刻只允许一个识曲请求在飞。
    #   网易云按请求频率限流，并发请求会互相踩。
    global _throttle_until, _ncm_cooldown
    with NCM_LOCK:
        if ncm_throttled():
            return [], "throttled"
        try:
            payload = http_post_form(NCM_ENDPOINT, {
                "sessionId": str(uuid.uuid4()),
                "algorithmCode": "shazam_v2",
                "duration": str(form_dur),
                "rawdata": rawdata,
                "times": "2",
                "decrypt": "1",
            })
        except Exception as exc:
            return [], f"http: {exc}"
    # ★ 限流响应：code=405 / msg=「操作频繁」
    if int(payload.get("code") or 0) == 405:
        _ncm_cooldown = min(NCM_MAX_COOLDOWN, max(NCM_BASE_COOLDOWN, _ncm_cooldown * 2))
        _throttle_until = time.monotonic() + _ncm_cooldown
        STATE.last_error = f"网易云限流（code 405），冷却 {_ncm_cooldown:.0f}s"
        return [], "throttled"
    # 请求成功 → 冷却归零（连续成功说明配额已恢复）
    _ncm_cooldown = NCM_BASE_COOLDOWN
    results = (payload.get("data") or {}).get("result") or []
    hits: list[dict] = []
    for item in results:
        song = item.get("song") or {}
        title = (song.get("name") or "").strip()
        if not title:
            continue
        artists = [a.get("name", "").strip() for a in (song.get("artists") or [])
                   if a.get("name")]
        st = item.get("startTime")
        dur = song.get("duration")
        hits.append({
            "title": title,
            "artist": " / ".join(artists) or "未知歌手",
            "album": (song.get("album") or {}).get("name") or "",
            "songId": song.get("id"),
            "startMs": int(st) if st is not None else None,
            # ★ 歌曲总时长（ms）：设备端用它判断「这首歌快结束了，该复核了」。
            "durMs": int(dur) if dur else None,
            "url": f"https://music.163.com/#/song?id={song.get('id')}",
        })
    return hits, None


# ---------------------------------------------------------------- 歌词


_lyric_cache: dict[str, dict] = {}
_lyric_cache_lock = threading.Lock()


def _lyric_span(lrc: str) -> float:
    """返回这份歌词【覆盖到的最后时间戳】（秒）；无法解析返回 -1.0。

    ★ 2026-12-21 新增：用于比较不同歌词源的【覆盖完整度】。
      同一个歌名在 LRCLIB 上可能有多个候选（同名不同版本/不同长度），
      只按「谁先返回」用会导致选到覆盖不全的版本
      （实测：90.8 秒 vs 254.8 秒）。
    """
    if not lrc:
        return -1.0
    try:
        lines = parse_lrc(lrc)
    except Exception:
        return -1.0
    return lines[-1][0] if lines else -1.0


def fetch_lyrics(title: str, artist: str, duration_sec: float | None) -> dict | None:
    """按 歌名+歌手(+时长) 取带时间戳歌词。

    主源 LRCLIB（免费、无需 key、条款允许商用接入），备用 api.lrc.cx（中文覆盖更广）。
    返回 {"synced": str, "plain": str, "source": str} 或 None。
    """
    key = f"{title}|{artist}|{duration_sec or 0:.0f}"
    with _lyric_cache_lock:
        hit = _lyric_cache.get(key)
    if hit is not None:
        return hit

    result = _fetch_lyrics_lrclib(title, artist, duration_sec) or \
        _fetch_lyrics_lrc_cx(title, artist)
    # ★★★ 2026-12-21 新增：跨源比较【覆盖度】，取覆盖最全的 ★★★
    #   实测《对的人 - 庄心妍》：LRCLIB 精确查询 404 → 退到模糊搜索，
    #     而模糊搜索的第一个候选只覆盖 90.8 秒（歌词 1 分半就见底）；
    #     另一个候选覆盖 254.8 秒（整首）。
    #   → 不再是「谁先返回用谁」，而是【两个源都查，比覆盖度，取最全的】。
    if duration_sec:
        alt = _fetch_lyrics_lrc_cx(title, artist)
        if alt:
            span_alt = _lyric_span(alt.get("synced") or "")
            span_cur = _lyric_span(result.get("synced") or "") if result else -1.0
            if span_alt > span_cur + 1.0:
                result = alt
    if result:
        with _lyric_cache_lock:
            if len(_lyric_cache) > 200:
                _lyric_cache.clear()
            _lyric_cache[key] = result
    return result


def _fetch_lyrics_lrclib(title: str, artist: str,
                         duration_sec: float | None) -> dict | None:
    try:
        # 先精确查（带时长 → 区分同名不同版本）
        if duration_sec:
            q = {"track_name": title, "artist_name": artist,
                 "duration": f"{int(duration_sec)}"}
            try:
                d = http_get_json(f"{LRCLIB_BASE}/api/get?" + urllib.parse.urlencode(q))
                if isinstance(d, dict) and d.get("syncedLyrics"):
                    return {"synced": d["syncedLyrics"],
                            "plain": d.get("plainLyrics") or "",
                            "source": "lrclib"}
            except Exception:
                pass
        # ★★★ 2026-12-21 修正：模糊搜索要【挑覆盖最全的候选】★★★★
        #   原来：返回第一个带 syncedLyrics 的结果。
        #   实测《对的人 - 庄心妍》：LRCLIB 模糊搜索有多个候选，
        #     第一个只覆盖 90.8 秒（33 行）→ 歌词在 1 分半处就"见底"，
        #     而另一个候选覆盖 254.8 秒（35 行，覆盖整首歌）。
        #   → 现在：把【所有】候选都解析一遍，
        #     按「覆盖到的最后时间戳」取最优者。
        d = http_get_json(f"{LRCLIB_BASE}/api/search?q=" +
                          urllib.parse.quote(f"{title} {artist}"))
        if isinstance(d, list):
            best = None
            best_span = -1.0
            for item in d:
                sl = item.get("syncedLyrics")
                if not sl:
                    continue
                try:
                    lines = parse_lrc(sl)
                except Exception:
                    continue
                if not lines:
                    continue
                # ★ 覆盖度 = 最后一行的时间戳（秒）
                span = lines[-1][0]
                # 优先覆盖更全的；覆盖相近时取行数更多的
                if span > best_span + 1.0 or (
                        abs(span - best_span) <= 1.0 and best is not None
                        and len(lines) > best[1]):
                    best = (sl, len(lines))
                    best_span = span
            if best is not None:
                return {"synced": best[0],
                        "plain": "",
                        "source": "lrclib"}
    except Exception:
        return None
    return None


def _decode_text(raw: bytes) -> str:
    """★ 2026-12-21 歌词编码修复 ★

    问题：歌词源（尤其 lrc.cx）返回的字节流【没有声明 charset】，
      直接用 utf-8 + "ignore" 解码会把不完整的 UTF-8 序列【静默丢弃】，
      中文变成「成全了你ä¸」这种半截残字（实测《天后》出现）。

    修法（按优先级依次尝试）：
      ① 严格 UTF-8 能解 → 用它（正常情况）。
      ② 严格 UTF-8 失败 → 说明是 GBK/GB18030 → 用 gb18030 解
        （gb18030 是 GBK 超集，覆盖更全）。
      ③ 还是失败 → utf-8 + "replace"，保证不抛异常。
    另外：解码后把残留的【半个 UTF-8 字符】(\uFFFD 之类)清掉。
    """
    # ① 严格 UTF-8
    try:
        return raw.decode("utf-8")
    except UnicodeDecodeError:
        pass
    # ② GB18030（GBK 超集）
    try:
        return raw.decode("gb18030")
    except UnicodeDecodeError:
        pass
    # ③ 兜底
    return raw.decode("utf-8", "replace")


def _fetch_lyrics_lrc_cx(title: str, artist: str) -> dict | None:
    try:
        q = {"title": title, "artist": artist}
        url = "https://api.lrc.cx/lyrics?" + urllib.parse.urlencode(q)
        req = urllib.request.Request(url, headers={"User-Agent": UA})
        opener = urllib.request.build_opener()
        with opener.open(req, timeout=12) as resp:
            text = _decode_text(resp.read()).strip()
        if text and "[" in text:
            return {"synced": text, "plain": "", "source": "lrc.cx"}
    except Exception:
        return None
    return None


def parse_lrc(lrc: str) -> list[tuple[float, str]]:
    """LRC → [(秒, 文本)]，按时间升序。"""
    out: list[tuple[float, str]] = []
    for raw in lrc.splitlines():
        raw = raw.strip()
        if not raw.startswith("["):
            continue
        # 一行可能有多个时间标签 [00:01.00][00:30.00]歌词
        tags = []
        i = 0
        while i < len(raw) and raw[i] == "[":
            j = raw.find("]", i)
            if j < 0:
                break
            ts = raw[i + 1:j]
            try:
                mm, ss = ts.split(":")
                tags.append(int(mm) * 60 + float(ss))
            except ValueError:
                pass
            i = j + 1
        text = raw[i:].strip()
        for t in tags:
            out.append((t, text))
    out.sort(key=lambda x: x[0])
    return out


# ---------------------------------------------------------------- 状态


class State:
    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.device_ip: str | None = None
        self.last_title = ""
        self.last_lyric: dict | None = None
        self.last_hit: dict | None = None
        self.last_pos_ms = 0
        self.last_at = 0.0
        self.recognize_count = 0
        self.push_count = 0
        self.miss_count = 0
        self.last_error = ""
        self.last_song_id = None


STATE = State()


def push_lyrics_to_device(device_ip: str, payload: dict,
                          retries: int = 3) -> bool:
    """把歌词结果 POST 回设备 /api/lyrics。

    ★★★ 2026-12-21 关键修复：必须绕过系统代理 ★★★
      本机环境里有 HTTP_PROXY / HTTPS_PROXY（127.0.0.1:58669），
      而 NO_PROXY 里没有局域网地址 → urllib.request.urlopen 会把
      「192.168.1.101」的请求发给代理 → 代理返回 502 / 超时
      → 表现为「歌词推不上去，设备上什么都没有」。
      → 局域网地址一律用 _DIRECT_OPENER（ProxyHandler({}) 直连）。

    ★★ 超时放宽到 25s + 自动重试 ★★
      设备的 WebServer 是【单线程】的（server.handleClient() 在 loopTask 里），
      而 netTask 每 10 分钟会跑一次 quoteFetch()/newsFetch()（HTTPS 抓取），
      实测设备在这期间 HTTP 响应会【滞后 8~20 秒】甚至直接超时，
      但 ping 依然 3ms、网络完全正常 → 不是掉线，是被占住了。
      → 超时 25 秒 + 重试 3 次（间隔 1.5 秒），
        只要设备不是死机，最终总能推上去。
    """
    url = f"http://{device_ip}/api/lyrics"
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    opener = (_DIRECT_OPENER if _is_lan(device_ip)
              else urllib.request.build_opener())
    last = ""
    for attempt in range(retries + 1):
        req = urllib.request.Request(
            url, data=body,
            headers={"Content-Type": "application/json; charset=utf-8",
                     "User-Agent": "K10Lyrics/1.0"})
        try:
            with opener.open(req, timeout=25) as resp:
                if resp.status == 200:
                    return True
                last = f"HTTP {resp.status}"
        except Exception as exc:
            last = f"{type(exc).__name__}: {exc}"
        if attempt < retries:
            time.sleep(1.5)
    STATE.last_error = f"回推失败: {last}"
    return False


# ---------------------------------------------------------------- 歌曲缓存


_song_cache: dict[str, dict] = {}          # songId → 解析后的歌词行
_song_cache_lock = threading.Lock()


# LRC 里常见的【制作信息】关键词（这些行不是歌词）
_CREDIT_KEYS = (
    "作词", "作曲", "编曲", "制作人", "监制", "混音", "录音", "和声",
    "吉他", "贝斯", "鼓", "弦乐", "键盘", "出品", "发行", "策划", "统筹",
    "OP", "SP", "词", "曲", "演唱", "原唱", "翻唱", "演唱者", "制作",
)


def _is_credit_line(text: str) -> bool:
    """判断一行是否是【制作信息】而非歌词。

    典型形态：「作词 : 曲植」「作曲 : 郭亮」「编曲 : 郭亮」
    判据：整行都很短（≤ 14 字符）且包含上述关键词，
    且不含句号/逗号等正文标点（歌词句一般会有）。
    """
    t = text.strip()
    if not t or len(t) > 14:
        return False
    if any(p in t for p in "。！？，、…~,.!?"):
        return False
    return any(k in t for k in _CREDIT_KEYS)


def _is_useless_line(text: str) -> bool:
    """判断一行是否是【占位/无意义】而非真正的歌词。

    ★ 2026-12-21 新增 ★
    电台的「串烧歌单」（如『2021最新火爆新歌…车载连版』）会被网易云识别，
    但歌词源里只有占位内容：
        [5940000] 纯音乐，请欣赏
    照推的话屏幕只剩这一行 → 用户看到「歌词突然没了 / 意思很乱」。

    判据：整行包含这些占位词，且行很短（歌词正文一般更长）。
    """
    t = text.strip()
    if not t or len(t) > 16:
        return False
    placeholders = ("纯音乐", "请欣赏", "纯音乐请欣赏", "本曲为纯音乐",
                    "instrumental", "Instrumental", "暂无歌词", "无歌词",
                    "歌词缺失", "暂无字幕")
    return any(k in t for k in placeholders)


def _t2s(text: str) -> str:
    """繁体 → 简体（字库兼容）。

    ★ 2026-12-18 用户反馈「歌词意思很乱」根因：
      设备字库芯片 GT30L24A3W 按【GB2312 区位码】查表（6763 字），
      而 LRCLIB/lrc.cx 返回的歌词多是【台湾版繁体】——
      实测《一路生花》缺 時當認過還、《睫毛弯弯》缺 竅覺這靈，
      这些字查不到正确地址 → 返回错误字形数据 → 屏幕乱码。
      推送前统一转简体，保证全部落在字库覆盖范围内。
    """
    try:
        from opencc import OpenCC
        text = OpenCC("t2s").convert(text)
    except Exception:
        pass
    # ★ OpenCC 的 t2s 对助词「著→着」有上下文限制（「著名/显著」的著要保留），
    #   歌词里作助词的「著」占绝对多数（实测「吃著/看著/驾著」都没转过）。
    #   歌词语境下 blanket 替换安全：歌词里几乎不会出现「著名/显著/著作」。
    return text.replace("著", "着")


def _clean_lyric_line(text: str, max_bytes: int = 63) -> str:
    """清理一行歌词，供设备端安全显示。

    ★ 2026-12-18 用户反馈三个问题：
      ① 乱码(字库)：繁体字不在 GB2312 → 转简体（见 _t2s）
      ② 空格：歌词源按音节加空格（实测「我 心蹦蹦跳跳 靈魂快要出竅」），
         连续空格压成单个 —— 保留英文词间距，去掉冗余。
      ③ 乱码(截断)：设备端 LYRIC_TEXT_MAX=64 字节（汉字 3 字节/字 ≈ 21 字），
         strncpy 按【字节】截断 —— 超长行会从多字节字符【中间】切断，
         尾部出现半个汉字 → 屏幕乱码。
         这里按 UTF-8 字符边界安全截断，保证设备端不再切坏。
    """
    # ① 繁体 → 简体（字库 GB2312 覆盖）
    text = _t2s(text)
    # ★★ 2026-12-21 残字清理（乱码的最后一层兜底）★★
    #   症状：歌词源字节流编码声明缺失/错误 → 解码后出现
    #         「成全了你ä¸」这种【半截多字节字符】。
    #   处理：
    #     ① 去掉 U+FFFD（replacement char，坏字节的产物）；
    #     ② 去掉「看起来像半个 UTF-8/GBK 字符」的残留串
    #        （ä¸ ä¼ ç» 等常见乱码残片 + 单独的 ã/å/æ 等字符）。
    import re as _re
    text = text.replace("\ufffd", "")
    # 半截 GBK/UTF-8 混编的典型残片：
    #   「ä¸」「ä¼」「ç»」这类 = 一个 latin-1 扩展字符 + 一个符号字符
    #   （因为半个 GBK 汉字被拆成两个 latin-1 码位）
    text = _re.sub(r"[\u0080-\u00ff]{2,}", "", text)
    # 零散的孤立扩展字符（单个 ä/å/ã 等，夹在中文之间）
    text = _re.sub(r"(?<=[\u4e00-\u9fff])[\u0080-\u00ff](?=[\u4e00-\u9fff])",
                   "", text)
    # ② 压缩连续空格（含全角空格）成单个半角空格
    text = _re.sub(r"[ \t\u3000]{2,}", " ", text)
    text = text.replace("\u3000", " ").strip()
    # ② 按字符安全截断（UTF-8 汉字 3 字节，63 字节 = 21 个汉字）
    out = []
    used = 0
    for ch in text:
        b = len(ch.encode("utf-8"))
        if used + b > max_bytes:
            break
        out.append(ch)
        used += b
    return "".join(out)


def song_entry(hit: dict) -> dict | None:
    """按命中结果取（并缓存）该首歌的带时间戳歌词行。

    返回 {"title","artist","durMs","lines":[(ms, text), ...], "source"} 或 None。
    """
    key = str(hit.get("songId") or f"{hit['title']}|{hit['artist']}")
    with _song_cache_lock:
        hitc = _song_cache.get(key)
    if hitc is not None:
        return hitc
    # ★ 2026-12-18 修复：必须传时长，LRCLIB 才能用 duration 区分
    #   「同名不同版本」（如录音室版 vs Live 版），否则模糊搜索取第一个命中，
    #   可能拿到时间轴完全不同的版本 → 歌词句句对不上。
    dur_sec = (int(hit.get("durMs") or 0) / 1000.0) or None
    lyr = fetch_lyrics(hit["title"], hit["artist"], dur_sec)
    if not lyr:
        return None
    pairs = parse_lrc(lyr["synced"]) if lyr.get("synced") else []
    # ★ 2026-12-18：推送前清理（繁转简 + 压缩空格 + UTF-8 安全截断）
    cleaned = [(_clean_lyric_line(tx), t) for t, tx in pairs]
    lines = [(int(round(t * 1000)), tx) for tx, t in cleaned if tx]
    # ★ 2026-12-21：剔除【制作信息行】（作词/作曲/编曲/制作人/监制…）
    #   实测《故事》开头 4 行全是这类信息，会把真正的歌词挤到第 5 行，
    #   滚屏时用户先看到的是「作词 : 曲植」这种没用的东西。
    lines = [(ms, tx) for ms, tx in lines if not _is_credit_line(tx)]
    # ★ 2026-12-21：剔除【无意义行】（纯音乐/请欣赏/纯音乐请欣赏…）
    #   实测电台的「串烧歌单」（如『2021最新火爆新歌…车载连版』）
    #   网易云会返回它，歌词源里只有 1 行「纯音乐，请欣赏」，
    #   若照推 → 屏幕只剩这一行 → 用户看到「歌词突然没了 / 意思很乱」。
    lines = [(ms, tx) for ms, tx in lines if not _is_useless_line(tx)]
    if not lines:
        return None
    # ★ 2026-12-21：行数太少（< 3 行）视为无效歌词 → 不推送
    #   真正的歌最少也有十几行；只有 1~2 行说明这是串烧/纯音乐/合辑占位。
    if len(lines) < 3:
        return None
    entry = {
        # 歌名/歌手也转简体（设备显示，且可能含繁体字）
        "title": _t2s(hit["title"]),
        "artist": _t2s(hit["artist"]),
        "durMs": hit.get("durMs") or 0,
        "lines": lines,
        "source": lyr.get("source") or "",
    }
    with _song_cache_lock:
        if len(_song_cache) > 50:
            _song_cache.clear()
        _song_cache[key] = entry
    return entry


def lyric_window(key: str, base: int, count: int) -> list[list]:
    """取歌词窗口（设备端内存小，只给几行）。"""
    with _song_cache_lock:
        e = _song_cache.get(key)
    if not e:
        return []
    lines = e["lines"]
    base = max(0, min(base, max(0, len(lines) - 1)))
    return [[t, tx] for t, tx in lines[base:base + count]]


def handle_clip(pcm8k: np.ndarray, pos_ms: int, sid: int, seq: int) -> dict:
    """处理一段音频：识曲 → 取词 → 回一个【紧凑协议】给设备。

    ★ 设计要点（省上传 + 省识曲）：
      · 设备上传的是 8kHz int16 PCM（3 秒 = 48KB），本服务直接送网易云；
      · 网易云限流极严（>240 秒冷却）→ 识曲是稀缺资源，
        所以【常态只在一首歌的末尾复核一次】，而不是周期性狂刷；
      · 歌内位置靠【偏移外推】（startTime + 本地播放计时），不需要持续识曲；
      · 返回的 np（nextProbeMs）直接决定设备下一次上传时间，
        做到「上传节奏由服务端按配额调度」。

    返回（紧凑键名，省带宽）：
      st=h 命中    {"st","id","ti","ar","ss","du","b","l","np","src"}
      st=m 未命中（非歌：语音/广告/静默）{"st","np"}
      st=b 被限流  {"st","np","cd"}
      st=n 命中但没歌词 {"st","np","ti","ar"}
      st=e 出错    {"st","np","er"}
    """
    hits, err = recognize_ncm(pcm8k)
    STATE.recognize_count += 1
    if err == "throttled":
        cd = int(ncm_cooldown_left())
        return {"st": "b", "np": max(30000, cd * 1000 + 10000), "cd": cd}
    if err:
        return {"st": "e", "np": 30000, "er": str(err)[:40]}
    if not hits:
        # ★ 未命中 = 这段不是歌（实测：合成语音/噪声/正弦音对网易云均 0 命中）
        #   → 设备清空歌词，回落到 AI 用量板块
        # ★ 2026-12-18 上传节流：原来 np=30000（30 秒一次），
        #   电台「歌 → 语音 → 歌」的语音段常常 1~2 分钟 → 语音期间会连续
        #   触发 2~4 次识曲，把网易云配额（>240 秒冷却）打满，
        #   反而导致下一首歌真正来时识不出来。
        #   改法：未命中时按连续未命中次数指数退避（30s → 60s → 120s → 封顶 120s）。
        #   代价：语音段结束后最��� 120 秒才识别到新歌（歌词晚出现），
        #   换来的是网易云配额不被语音段吃掉 —— 电台以歌曲为主，这个交换划算。
        STATE.miss_count += 1
        with STATE.lock:
            STATE.last_hit = None
        miss_n = STATE.miss_count
        backoff_ms = min(120000, 30000 * (2 ** min(miss_n - 1, 2)))
        return {"st": "m", "np": backoff_ms}

    hit = hits[0]
    for h in hits:                       # 同名多版本时，优先取有 startTime 的
        if h.get("startMs") is not None:
            hit = h
            break

    start_ms = hit.get("startMs")
    if start_ms is None:
        STATE.miss_count += 1
        return {"st": "m", "np": min(120000, 30000 * (2 ** min(STATE.miss_count - 1, 2)))}

    # ★ 命中 → 重置未命中计数（退避阶梯复位，下一次真未命中从 30 秒重新开始）
    STATE.miss_count = 0

    entry = song_entry(hit)
    if not entry or not entry.get("lines"):
        return {"st": "n", "np": 60000, "ti": hit["title"], "ar": hit["artist"]}

    lines = entry["lines"]
    # 当前所在行 = 最后一个 t <= start_ms 的行
    cur = 0
    for i, (t, _tx) in enumerate(lines):
        if t <= start_ms:
            cur = i
        else:
            break
    base = max(0, cur - 2)
    win = [[t, tx] for t, tx in lines[base:base + LYRIC_WINDOW_LINES]]

    # ★ 歌曲起点（设备 stream 坐标）：pos_ms 是片段起点在设备端的播放位置，
    #   start_ms 是该片段在歌曲内的位置 → 两者相减 = 歌曲起点。
    song_start = pos_ms - start_ms
    dur = int(entry.get("durMs") or hit.get("durMs") or 0)

    # ★ 下次探测时机：一首歌的【末尾提前 10 秒】才复核。
    #   这样常态上传量 = 48KB / 约 3 分钟 ≈ 0.27 KB/s（相对电台 8KB/s 可忽略），
    #   同时识曲间隔 ≈ 歌曲时长 ≈ 3 分钟，恰好避开网易云 >240 秒的冷却。
    #
    # ★ 2026-12-18 修正 BUG：原式 np_ms = max(10000, min(remain, 60000))
    #   —— 那个 min(remain, 60000) 把「歌末提前 10 秒」截断成了「最多 60 秒后」，
    #   导致【歌还没结束就每 60 秒重传一次 48KB】，实际 0.8 KB/s，是预期的 3 倍。
    #   修正：歌已知时长时，np 就等于 remain（歌末提前 10 秒），不再截断。
    np_ms = 60000
    remain = None                      # 距离「歌末前 10 秒」还有多少毫秒；None = 时长未知
    if dur > 0:
        remain = song_start + dur - pos_ms - 10000
        # remain > 0  → 等到歌末前 10 秒再复核
        # remain <= 0 → 这段已经是歌尾/下一首开头，10 秒后立刻复核
        np_ms = max(10000, remain) if remain > 0 else 10000
        # 安全上限：歌时长数据异常（dur 过大）时不要把探测推到几分钟后
        np_ms = min(np_ms, 300000)
    # 换了新歌 → 早一点复核，确认这首歌的边界
    with STATE.lock:
        changed = STATE.last_song_id != hit.get("songId")
        same_song = (not changed)
        STATE.last_song_id = hit.get("songId")
        STATE.last_title = f"{hit['title']} - {hit['artist']}"
        STATE.last_hit = hit
        STATE.last_pos_ms = start_ms
        STATE.last_at = time.time()
    if changed and dur <= 0:
        # 未知时长的歌（很少见）→ 30 秒后复核一次
        np_ms = min(np_ms, 30000)
    elif same_song and remain is not None and remain < 0:
        # ★ 2026-12-18 上传节流：探测点已经【越过】按元数据算出的歌末，
        #   而识曲结果仍是同一首歌 → 说明元数据时长偏短（电台有垫乐/延长）。
        #   此时若还按 10 秒一次探测，会形成「每 10 秒传 48KB 直到歌真的结束」
        #   的密集上传 → 放宽到 30 秒。
        #   ★ 判据必须是 remain < 0（已越过歌末），不能用 np_ms <= 10000：
        #     remain == 0 是「恰好歌末前 10 秒」，那里必须准时探测（要抓下一首）。
        np_ms = 30000

    return {
        "st": "h",
        "id": hit.get("songId"),
        "ti": hit["title"],
        "ar": hit["artist"],
        "ss": song_start,          # 歌曲起点（设备 stream 坐标 ms）
        "du": dur,                 # 歌曲总时长 ms
        "b": base,                 # 窗口首行在全文中的索引
        "l": win,                  # 窗口歌词行 [[t_ms, "文本"], ...]
        "np": int(np_ms),          # 下次上传间隔（ms）
        "src": entry.get("source") or "",
        "sid": sid,
        "seq": seq,
    }


# ---------------------------------------------------------------- HTTP 服务


class Handler(BaseHTTPRequestHandler):
    server_version = "K10Lyrics/1.0"

    def log_message(self, fmt: str, *args) -> None:
        print(f"[{time.strftime('%H:%M:%S')}] {self.address_string()} {fmt % args}")

    def _reply(self, code: int, obj: dict) -> None:
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self) -> None:
        if self.path.startswith("/health"):
            self._reply(200, {"ok": True, "service": "k10-lyrics",
                              "recognize": STATE.recognize_count,
                              "push": STATE.push_count,
                              "miss": STATE.miss_count,
                              "last": STATE.last_title,
                              "throttle_left": int(ncm_cooldown_left()),
                              "error": STATE.last_error})
        elif self.path.startswith("/lyrics"):
            # ★ 歌词续窗：设备端只存 9 行窗口，快用完时来要下一页
            q = urllib.parse.urlparse(self.path).query
            args = urllib.parse.parse_qs(q)
            key = (args.get("song") or [""])[0]
            base = int((args.get("from") or ["0"])[0] or 0)
            win = lyric_window(key, base, LYRIC_WINDOW_LINES)
            self._reply(200, {"st": "w", "b": base, "l": win})
        else:
            self._reply(404, {"ok": False})

    def do_POST(self) -> None:
        if not self.path.startswith("/clip"):
            self._reply(404, {"ok": False})
            return
        # ★ 设备在 URL 里带元信息：
        #   pos = 片段起点在【当前台播放时间轴】上的位置（ms）
        #   sid = 电台会话号（切台会变；用来让设备丢弃旧会话的歌词）
        #   seq = 上传序号
        q = urllib.parse.urlparse(self.path).query
        qa = urllib.parse.parse_qs(q)

        def _qi(name: str, default: int = 0) -> int:
            try:
                return int((qa.get(name) or [default])[0])
            except (TypeError, ValueError):
                return default

        pos_ms = _qi("pos", 0)
        sid = _qi("sid", 0)
        seq = _qi("seq", 0)
        try:
            n = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            n = 0
        if n <= 0 or n > 512 * 1024:
            self._reply(400, {"ok": False, "error": "bad-length"})
            return
        raw = self.rfile.read(n)
        # 请求来源 IP = 设备 IP（设备主动上传 → 免去配置设备地址）
        device_ip = self.client_address[0]
        with STATE.lock:
            STATE.device_ip = device_ip
        try:
            pcm = np.frombuffer(raw, dtype="<i2").astype(np.float32) / 32768.0
        except Exception as exc:
            self._reply(400, {"ok": False, "error": str(exc)})
            return
        if pcm.size < NCM_SAMPLE_RATE:
            self._reply(400, {"ok": False, "error": "too-short"})
            return
        try:
            res = handle_clip(pcm, pos_ms, sid, seq)
        except Exception as exc:
            STATE.last_error = str(exc)
            self._reply(500, {"ok": False, "error": str(exc)})
            return
        self._reply(200, res)


def self_test(path: str) -> int:
    """离线自检：读一个 WAV/MP3（ffmpeg 转 8k 单声道 PCM），跑识曲+取词。"""
    import subprocess
    import tempfile
    wav = Path(tempfile.gettempdir()) / "k10_lyric_test.wav"
    subprocess.run(["ffmpeg", "-loglevel", "error", "-i", path,
                    "-ac", "1", "-ar", "8000", "-y", str(wav)], check=True)
    import wave
    with wave.open(str(wav), "rb") as w:
        pcm = np.frombuffer(w.readframes(w.getnframes()), dtype="<i2").astype(np.float32) / 32768.0
    print(f"音频 {path} → {pcm.size / NCM_SAMPLE_RATE:.1f} 秒 @8kHz")
    t0 = time.time()
    hits, err = recognize_ncm(pcm)
    if err:
        print(f"网易云识曲失败：{err}"
              + ("（被限流，需等待冷却）" if err == "throttled" else ""))
        return 2
    print(f"网易云识曲 {time.time() - t0:.2f}s，命中 {len(hits)} 条：")
    for h in hits[:5]:
        print(f"  · 《{h['title']}》- {h['artist']} | 歌曲位置 {h['startMs']}ms"
              if h.get("startMs") is not None else
              f"  · 《{h['title']}》- {h['artist']} | 无位置")
    if not hits:
        return 1
    h = hits[0]
    t0 = time.time()
    lyr = fetch_lyrics(h["title"], h["artist"], None)
    print(f"取词 {time.time() - t0:.2f}s → {lyr['source'] if lyr else '失败'}")
    if lyr:
        lines = parse_lrc(lyr["synced"])
        print(f"歌词 {len(lines)} 行，前 3 行：")
        for t, txt in lines[:3]:
            print(f"  [{t:7.2f}] {txt}")
        if h.get("startMs") is not None:
            pos = h["startMs"] / 1000.0
            cur = [x for x in lines if x[0] <= pos]
            print(f"按位置 {pos:.2f}s → 当前应显示：{cur[-1][1] if cur else '(第一句之前)'}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="K10 电台歌词服务")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--self-test", metavar="AUDIO", help="只跑自检，不起服务")
    args = ap.parse_args()

    if args.self_test:
        return self_test(args.self_test)

    srv = ThreadingHTTPServer((args.host, args.port), Handler)
    print(f"K10 歌词服务已启动: http://{args.host}:{args.port}")
    print("  设备上传: POST /clip?pos=<ms>&sid=<n>&seq=<n>  (body = 8kHz mono int16 PCM)")
    print("  歌词续窗: GET  /lyrics?song=<key>&from=<n>")
    print("  健康检查: GET  /health")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        print("\n已停止")
    return 0


if __name__ == "__main__":
    sys.exit(main())
