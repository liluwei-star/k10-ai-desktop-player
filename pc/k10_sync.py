# -*- coding: utf-8 -*-
"""★ 2026-12-21 设备播放滞后的【内容级】精确测量。

【为什么必须做】
  PC 端要决定「取缓冲里的哪一段去识曲」，才能让识曲结果对应设备此刻在唱的一句。
  之前只能靠 --lag 参数【手工猜】设备滞后（实测猜 15 秒，实际偏差可达几十秒）
  → 上屏的歌词和正在唱的差很远。

【本模块的做法（不猜，只测）】
  ① 从设备 /api/sync 取走「此刻真正写进 I2S 的音频」（8kHz 单声道）。
  ② 与 PC 自己 ffmpeg 缓冲里的音频做【归一化互相关】。
  ③ 相关峰所在位置 → 设备此刻播的内容 = 我缓冲里的第 N 秒 → 滞后 = 缓冲尾 - N。

【为什么相关峰是可靠的】
  · 两端拉的是【同一个直播流】，音频内容逐样本相同（只有重采样/音量缩放差异）。
  · 互相关对幅度缩放不敏感（归一化后），对内容一致性强。
  · 用整段 4 秒做滑动相关，峰值锐利；再用局部细化到样本级精度。

【采样率一致性】
  设备端已把 PCM 降采样到 8kHz，PC 端 ffmpeg 也是 8kHz → 可直接互相关。
"""
from __future__ import annotations

import urllib.request
from typing import Optional

import numpy as np

SYNC_RATE = 8000
_opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def fetch_device_audio(device_ip: str, timeout: float = 6.0) -> Optional[np.ndarray]:
    """取设备「正在播出的音频」（8kHz 单声道 float32）。

    返回 None 表示取不到（设备忙 / 没在播 / 旧固件没这个接口）。
    """
    url = f"http://{device_ip}/api/sync"
    try:
        with _opener.open(url, timeout=timeout) as resp:
            raw = resp.read()
    except Exception:
        return None
    if len(raw) < 2000:            # 少于 0.25 秒，样本太少不可信
        return None
    return np.frombuffer(raw, dtype="<i2").astype(np.float32) / 32768.0


def correlate_lag(dev: np.ndarray, pc_buf: np.ndarray,
                  rate: int = SYNC_RATE) -> Optional[tuple[float, float]]:
    """互相关求设备滞后。

    参数：
      dev    : 设备正在播的音频（8kHz，N 秒）
      pc_buf : PC ffmpeg 缓冲（8kHz，M 秒，M > N）

    返回 (lag_sec, quality)：
      lag_sec : 设备此刻播的内容 = pc_buf 的倒数 lag_sec 秒处
                （lag_sec=0 → 设备正播缓冲尾部；lag_sec=3 → 设备播的是 3 秒前的内容）
      quality : 归一化相关峰值（0~1），越接近 1 越可信
    """
    n_dev = dev.size
    n_pc = pc_buf.size
    if n_dev < rate // 2 or n_pc < n_dev + rate:
        return None

    # 去直流 + 归一化（幅度缩放不影响相关性）
    d = dev - dev.mean()
    p = pc_buf - pc_buf.mean()
    dn = np.linalg.norm(d)
    pn = np.linalg.norm(p)
    if dn < 1e-6 or pn < 1e-6:
        return None

    # 用 FFT 做互相关，得到 pc_buf 中与 dev 最匹配的位置
    # full correlation: c[k] = sum(dev[i] * pc[k+i])
    n = 1
    while n < n_dev + n_pc:
        n *= 2
    F = np.fft.rfft(d, n)
    G = np.fft.rfft(p, n)
    corr = np.fft.irfft(F * np.conj(G), n)
    # 有效段：k 从 0 到 n_pc-n_dev
    corr = corr[: (n_pc - n_dev + 1)]
    k = int(np.argmax(corr))
    peak = float(corr[k] / (dn * pn))

    # k 是「dev 在 pc_buf 中的起始位置」
    #   设备此刻播的内容 = pc_buf[k : k+n_dev]
    #   缓冲尾时刻 = n_pc
    #   → 滞后 = (n_pc - (k + n_dev)) / rate
    lag = (n_pc - (k + n_dev)) / float(rate)
    return lag, peak


def refine_lag(dev: np.ndarray, pc_buf: np.ndarray,
               coarse_lag: float, rate: int = SYNC_RATE) -> Optional[float]:
    """在粗测位置附近做样本级细化（±0.5 秒窗口）。

    粗测用整段互相关，峰值可能偏一两个样本；
    这里用设备音频的【首 0.5 秒】在窗口内做精细相关，精度可达样本级。
    """
    n_dev = dev.size
    n_pc = pc_buf.size
    head = min(int(rate * 0.5), n_dev)
    if head < rate // 10:
        return coarse_lag
    h = dev[:head]
    h = h - h.mean()
    hn = np.linalg.norm(h)
    if hn < 1e-6:
        return coarse_lag

    # 设备此刻播的内容在 pc_buf 中的起点 ≈ n_pc - lag - n_dev
    center = int(n_pc - coarse_lag * rate - n_dev)
    lo = max(0, center - int(rate * 0.5))
    hi = min(n_pc - head, center + int(rate * 0.5))
    if hi <= lo:
        return coarse_lag

    seg = pc_buf[lo:hi + head]
    seg = seg - seg.mean()
    if np.linalg.norm(seg) < 1e-6:
        return coarse_lag
    c = np.correlate(seg, h, mode="valid")
    idx = int(np.argmax(c))
    start = lo + idx
    lag = (n_pc - (start + head)) / float(rate)
    return lag
