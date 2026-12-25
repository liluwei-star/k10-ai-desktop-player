#!/usr/bin/env python3
"""K10 设备自动发现。

解决的问题：
  1. 路由器 DHCP 重新分配 IP 后，PC 端写死的 device IP 失效 → 推送全部失败。
  2. 把 K10 送给别人用时，对方不知道 IP 是什么，也不想手工填。

两条腿走路：
  A. UDP 广播发现（快，<1s）：向局域网广播 UDP:8267 发 "K10_DISCOVER"，
     设备应答自己的 IP / 型号 / 固件版本。设备固件自带，无需额外配置。
  B. mDNS 解析（备用）：尝试把 k10.local 解析成 IP。
  C. 兜底：HTTP 探活（已知 IP 时验证设备是否真的在线）。

只用标准库 socket/urllib，不引入新依赖（exe 打包要保持小体积）。
"""
from __future__ import annotations

import json
import socket
import time
from typing import Any

DISCOVERY_PORT = 8267
DISCOVERY_MAGIC = "K10_DISCOVER"
MDNS_HOST = "k10.local"
BROADCAST_TIMEOUT = 2.5


def discover(timeout: float = BROADCAST_TIMEOUT) -> dict[str, Any] | None:
    """广播找设备。找到返回设备信息 dict，找不到返回 None。

    返回的 dict 至少包含 'ip'；若设备是新版固件，还会有 name/model/fw/mac。
    """
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        sock.settimeout(0.4)
        try:
            sock.bind(("", 0))
        except OSError:
            pass
        deadline = time.time() + timeout
        msg = DISCOVERY_MAGIC.encode("ascii")
        # 连续发几次，防止首包被丢（UDP 不保证送达）
        while time.time() < deadline:
            try:
                sock.sendto(msg, ("255.255.255.255", DISCOVERY_PORT))
            except OSError:
                break
            try:
                data, addr = sock.recvfrom(1024)
            except socket.timeout:
                continue
            except OSError:
                break
            try:
                info = json.loads(data.decode("utf-8", errors="replace"))
            except Exception:  # noqa: BLE001
                continue
            if not info.get("ip"):
                info["ip"] = addr[0]
            info.setdefault("source", "udp")
            return info
    finally:
        sock.close()
    return None


def resolve_mdns(host: str = MDNS_HOST) -> str | None:
    """把 k10.local 解析成 IP（系统装了 Bonjour/Avahi 或 Win10+ LLMNR 时可用）。"""
    try:
        ip = socket.gethostbyname(host)
        return ip if ip else None
    except OSError:
        return None


def local_ipv4() -> str:
    """取本机在局域网中的 IPv4（用于确定扫描网段）。"""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.settimeout(0.5)
        # 不真正发包，只为拿到路由选择的本机地址
        s.connect(("10.255.255.255", 1))
        return s.getsockname()[0]
    except OSError:
        try:
            return socket.gethostbyname(socket.gethostname())
        except OSError:
            return "127.0.0.1"
    finally:
        s.close()


def _probe(ip: str, timeout: float = 0.6) -> dict[str, Any] | None:
    """向一个 IP 单播发发现包，等它应答。"""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.settimeout(timeout)
        s.sendto(DISCOVERY_MAGIC.encode("ascii"), (ip, DISCOVERY_PORT))
        try:
            data, _ = s.recvfrom(1024)
        except socket.timeout:
            return None
        try:
            info = json.loads(data.decode("utf-8", errors="replace"))
        except Exception:  # noqa: BLE001
            return None
        info.setdefault("ip", ip)
        info.setdefault("source", "unicast-scan")
        return info
    except OSError:
        return None
    finally:
        s.close()


def scan_subnet(timeout_per_host: float = 0.6, workers: int = 64,
                verbose: bool = True) -> dict[str, Any] | None:
    """扫描本机所在 /24 网段，逐个单播探测。

    为什么要有这条兜底：
      · 路由器常开启「AP 隔离 / 客户端隔离」，广播包在 WLAN 内传不过去；
      · 很多 PC 没装 mDNS 解析器，k10.local 解析不了；
      · 但**单播**在同一网段几乎总是通的，所以直接扫 /24 最稳。
    254 个 IP 用 64 线程并发，通常 1~2 秒扫完。
    """
    from concurrent.futures import ThreadPoolExecutor, as_completed

    me = local_ipv4()
    parts = me.split(".")
    if len(parts) != 4 or parts[0] == "127":
        if verbose:
            print(f"[discover] 本机 IP={me}，无法确定网段")
        return None
    base = ".".join(parts[:3])
    targets = [f"{base}.{i}" for i in range(1, 255) if f"{base}.{i}" != me]

    if verbose:
        print(f"[discover] 扫描网段 {base}.0/24 …")
    with ThreadPoolExecutor(max_workers=workers) as ex:
        futs = {ex.submit(_probe, ip, timeout_per_host): ip for ip in targets}
        for fut in as_completed(futs):
            try:
                info = fut.result()
            except Exception:  # noqa: BLE001
                continue
            if info:
                if verbose:
                    print(f"[discover] 找到设备 {info.get('ip')}  "
                          f"name={info.get('name','?')} fw={info.get('fw','?')}")
                ex.shutdown(wait=False, cancel_futures=True)
                return info
    if verbose:
        print("[discover] 网段扫描未找到设备")
    return None


def health(ip: str, timeout: float = 4.0) -> dict[str, Any] | None:
    """访问设备的 /api/health，确认在线并拿身份信息。"""
    import k10_http
    try:
        data = k10_http.get_json(f"http://{ip}/api/health", timeout=timeout)
        return data if isinstance(data, dict) else None
    except Exception:  # noqa: BLE001
        return None


def find_device(cached_ip: str | None = None, timeout: float = BROADCAST_TIMEOUT,
                verbose: bool = True) -> str | None:
    """综合查找设备 IP，优先级：
       1. 缓存 IP 的 HTTP 探活（最快，IP 没变时直接命中）
       2. UDP 广播发现（最快，但部分路由器会隔离广播）
       3. mDNS 解析 + 探活（Win10+ 一般可用）
       4. 网段并发扫描（最稳的兜底，单播几乎不会被隔离）
    返回 IP 或 None。
    """
    if cached_ip:
        info = health(cached_ip, timeout=2.5)
        if info is not None:
            if verbose:
                print(f"[discover] 缓存 IP {cached_ip} 在线 (fw={info.get('fw','?')})")
            return cached_ip
        if verbose:
            print(f"[discover] 缓存 IP {cached_ip} 不可达，改为自动扫描")

    info = discover(timeout=timeout)
    if info:
        ip = str(info.get("ip") or "")
        if ip:
            if verbose:
                print(f"[discover] UDP 广播找到设备 {ip}  name={info.get('name','?')} "
                      f"fw={info.get('fw','?')}")
            return ip

    ip = resolve_mdns()
    if ip and health(ip, timeout=3.0) is not None:
        if verbose:
            print(f"[discover] mDNS 找到设备 {ip} ({MDNS_HOST})")
        return ip

    # 网段扫描兜底
    info = scan_subnet(verbose=verbose)
    if info:
        return str(info.get("ip"))

    if verbose:
        print("[discover] 未找到设备（检查：设备是否上电、是否连上同一 WiFi、"
              "是否与本机同一网段、Windows 防火墙是否放行 UDP 8267）")
    return None


if __name__ == "__main__":
    ip = find_device(verbose=True)
    print("设备 IP =", ip or "未找到")
