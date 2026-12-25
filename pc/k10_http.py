#!/usr/bin/env python3
"""K10 推送脚本的极简 HTTP 层（只用标准库 urllib，不依赖 requests）。

为什么不用 requests：
  PyInstaller 打包单文件 exe 时，requests + urllib3 + certifi + idna +
  charset_normalizer 会额外塞进约 7MB，exe 从 ~7MB 涨到 14MB。
  这几个接口都是「HTTPS GET 带 Bearer」和「POST JSON/文本」，标准库足够。

对外语义与 requests 对齐：
  - 连接失败（DNS/超时/SSL）→ 抛异常
  - HTTP 非 2xx → 仍返回 (status, body)，由调用方判断（与 requests 不自动 raise 一致）
"""
from __future__ import annotations

import ipaddress
import json
import urllib.error
import urllib.parse
import urllib.request
from typing import Any
from urllib.parse import urlparse

UA = ("Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
      "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36")


def _is_lan(host: str) -> bool:
    """判断是不是局域网地址（含 .local 主机名）。

    为什么重要：很多 PC 装了代理软件或设置了 HTTP_PROXY / HTTPS_PROXY 环境变量，
    urllib 默认会把**所有**请求交给代理，连 192.168.x.x 这种内网地址也不放过
    → 推送到本地设备直接超时失败。局域网地址必须绕过代理。
    """
    h = (host or "").strip().strip("[]")
    if not h:
        return False
    if h.endswith(".local") or h.endswith(".lan") or h.endswith(".home"):
        return True
    try:
        ip = ipaddress.ip_address(h)
    except ValueError:
        return False
    return ip.is_private or ip.is_loopback or ip.is_link_local


# 无代理的 opener：只用于内网地址
_DIRECT_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def _open(req: urllib.request.Request, timeout: int) -> tuple[int, bytes]:
    """发请求并返回 (状态码, 响应体)。HTTP 错误码不抛异常，只有连接层错误才抛。"""
    host = urlparse(req.full_url).hostname or ""
    opener = _DIRECT_OPENER if _is_lan(host) else urllib.request.build_opener()
    try:
        with opener.open(req, timeout=timeout) as resp:
            return resp.status, resp.read()
    except urllib.error.HTTPError as exc:          # 服务器给了状态码（如 401/429/500）
        body = b""
        try:
            body = exc.read()
        except Exception:  # noqa: BLE001
            pass
        return exc.code, body


def get(url: str, headers: dict[str, str] | None = None, timeout: int = 10) -> tuple[int, bytes]:
    hdrs = {"User-Agent": UA, "Accept": "application/json"}
    hdrs.update(headers or {})
    return _open(urllib.request.Request(url, headers=hdrs, method="GET"), timeout)


def get_json(url: str, headers: dict[str, str] | None = None, timeout: int = 10) -> Any:
    """GET 并解析 JSON；状态码非 200 或 JSON 解析失败都抛异常。"""
    status, body = get(url, headers, timeout)
    if status != 200:
        raise RuntimeError(f"HTTP {status}")
    return json.loads(body.decode("utf-8", errors="replace"))


def post_json(url: str, payload: Any, timeout: int = 8) -> tuple[int, str]:
    data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    hdrs = {"User-Agent": UA, "Content-Type": "application/json; charset=utf-8"}
    status, body = _open(urllib.request.Request(url, data=data, headers=hdrs, method="POST"), timeout)
    return status, body.decode("utf-8", errors="replace")


def post_text(url: str, text: str, timeout: int = 8) -> tuple[int, str]:
    data = text.encode("utf-8")
    hdrs = {"User-Agent": UA, "Content-Type": "text/plain; charset=utf-8"}
    status, body = _open(urllib.request.Request(url, data=data, headers=hdrs, method="POST"), timeout)
    return status, body.decode("utf-8", errors="replace")


def post_form(url: str, fields: dict[str, str], timeout: int = 8) -> tuple[int, str]:
    """POST 一个 HTML 表单（application/x-www-form-urlencoded）。

    ESP32 的 WebServer 只有在 Content-Type 是 urlencoded 时才会解析 POST body
    （见 WebServer/src/Parsing.cpp），用 text/plain 的话 server.arg() 全是空串。
    浏览器提交表单本来就用这个类型，这里是给脚本/测试用的等价实现。
    """
    data = urllib.parse.urlencode(fields).encode("utf-8")
    hdrs = {"User-Agent": UA,
            "Content-Type": "application/x-www-form-urlencoded; charset=utf-8"}
    status, body = _open(urllib.request.Request(url, data=data, headers=hdrs, method="POST"), timeout)
    return status, body.decode("utf-8", errors="replace")
