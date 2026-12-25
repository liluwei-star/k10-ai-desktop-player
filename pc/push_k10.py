#!/usr/bin/env python3
"""K10 信息屏 PC 端统一推送脚本。

推送内容：
  - Hermes 状态（可选执行 hermes CLI，或读 JSON 文件）
  - WorkBuddy 状态（读 JSON 文件或手工 JSON）
  - AI 用量：DeepSeek 官方余额接口、MiniMax M Plan 接口、Gemini 本地计数

密钥只从环境变量读取，不写入源码、日志或命令行参数。

用法：
  python push_k10.py --once
  python push_k10.py --interval 60
  python push_k10.py --device 192.168.1.50 --once
"""
from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

# HTTP 层统一走标准库 urllib（k10_http），不用 requests：
# 单文件 exe 打包时 requests 依赖链会额外占 ~7MB。
import k10_http

ROOT = Path(__file__).resolve().parent
CONFIG_PATH = ROOT / "config.json"
SECRETS_PATH = ROOT / "secrets.json"
STATE_PATH = ROOT / ".state.json"
FALLBACK_DEVICE = "192.168.4.1"

DEEPSEEK_BALANCE_URL = "https://api.deepseek.com/user/balance"
MINIMAX_REMAINS_URL = "https://www.minimax.cn/v1/token_plan/remains"


def load_config() -> dict[str, Any]:
    if CONFIG_PATH.exists():
        return json.loads(CONFIG_PATH.read_text(encoding="utf-8"))
    return {}


def save_config(cfg: dict[str, Any]) -> None:
    """写回 config.json（自动发现换 IP 后要落盘）。"""
    try:
        CONFIG_PATH.write_text(json.dumps(cfg, ensure_ascii=False, indent=2),
                               encoding="utf-8")
    except Exception as exc:  # noqa: BLE001
        print(f"[config] 写回失败: {exc}")


def load_secrets() -> dict[str, Any]:
    """本地密钥文件（已 gitignore）。环境变量优先级高于文件。"""
    if SECRETS_PATH.exists():
        try:
            return json.loads(SECRETS_PATH.read_text(encoding="utf-8"))
        except Exception as exc:  # noqa: BLE001
            print(f"[secrets] read failed: {exc}")
    return {}


def save_secrets(secrets: dict[str, Any]) -> None:
    """写回 secrets.json（从设备同步到本地的 Key 落到这里）。"""
    try:
        SECRETS_PATH.write_text(json.dumps(secrets, ensure_ascii=False, indent=2),
                                 encoding="utf-8")
    except Exception as exc:  # noqa: BLE001
        print(f"[secrets] write failed: {exc}")


def get_key(secrets: dict[str, Any], name: str) -> str:
    """环境变量 > secrets.json"""
    return os.environ.get(name, "") or str(secrets.get(name, "") or "")


def post(device: str, path: str, payload: dict[str, Any]) -> None:
    url = f"http://{device}{path}"
    try:
        status, text = k10_http.post_json(url, payload, timeout=8)
        print(f"[push] {path} -> {status} {text[:60]}")
    except Exception as exc:  # noqa: BLE001
        print(f"[push] {path} failed: {exc}")


def simplify_model(name: str) -> str:
    """模型名简化：保留厂商名（屏幕上一眼看出是哪家模型），只去掉 Flash/Preview 等后缀。
    MiniMax-M3.1-Flash -> MiniMax M3.1
    MiniMax-M2        -> MiniMax M2
    claude-opus-4.8   -> Claude Opus
    gemini-2.5-pro    -> Gemini 2.5
    """
    if not name or name == "--":
        return name or "--"
    s = name.strip()
    low = s.lower()
    # MiniMax 系列：厂商 + 版本号
    if "minimax" in low:
        import re as _re
        m = _re.search(r"m(\d+(?:\.\d+)?)", low)
        if m:
            return "MiniMax M" + m.group(1)
        return "MiniMax"
    # Claude 系列：厂商 + 家族 + 版本
    if "claude" in low:
        import re as _re
        for key in ("opus", "sonnet", "haiku"):
            if key in low:
                # 只保留家族名，版本号在屏幕上会挤掉其它要素
                return f"Claude {key.capitalize()}"
        return "Claude"
    # Gemini 系列
    if "gemini" in low:
        import re as _re
        m = _re.search(r"(\d+(?:\.\d+)?)", low)
        return "Gemini" + (f" {m.group(1)}" if m else "")
    # 其他：去掉厂商前缀与 -Flash/-Preview 等后缀
    for sep in ("/", ":"):
        if sep in s:
            s = s.split(sep)[-1]
    s = s.split("-Flash")[0].split("-flash")[0]
    s = s.split("-preview")[0].split("-Preview")[0]
    return s or "--"


# ===== WorkBuddy 当前模型：动态探测 =====
# 权威来源（按优先级）：
#   ① ~/.workbuddy/workbuddy.db 的 sessions.model —— **真正的实时来源**。
#      WorkBuddy 每次切换模型都会立刻写这一列（见 session_model_switch_events 表）。
#      读取时必须复制一份 db 再打开：原库在 WorkBuddy 运行时是 WAL 模式且被占用，
#      直接打开会拿到 stale 快照或锁冲突。
#   ② 会话记录 ~/.workbuddy/projects/<项目>/<会话>.jsonl 里的系统提示
#      "This conversation is powered by <模型>" —— 回退来源。
#      它的声明位置不固定：会话刚创建时在文件开头，被压缩(compaction)后会重新注入到靠后位置。
#      而且**写入有延迟**（模型切换后要等下一轮请求落盘才更新），
#      所以只靠它会出现「明明换了模型，屏幕还显示旧的」—— 早先就踩过这个坑。
# 会话记录增长很快（几十 MB），固定读尾部 256KB 会「探测失败」→ 必须从文件末尾分块回扫。
WORKBUDDY_HOME = Path.home() / ".workbuddy"
WORKBUDDY_DB = WORKBUDDY_HOME / "workbuddy.db"
WORKBUDDY_PROJECTS = WORKBUDDY_HOME / "projects"
MODEL_RE = re.compile(r"This conversation is powered by ([A-Za-z0-9][A-Za-z0-9._+\-]{0,40})")


def _match_model(text: str) -> str:
    """从文本里取最后一个模型声明；命中返回原始模型名，否则空串。"""
    hits = MODEL_RE.findall(text)
    if not hits:
        return ""
    raw = hits[-1].strip()
    if raw.startswith("<"):              # 提示词里的模板占位符，跳过
        return ""
    return raw


def detect_workbuddy_model_from_db() -> str:
    """从 workbuddy.db 的 sessions.model 读当前会话用的模型；读不到返回空串。

    这是**实时**的权威来源：WorkBuddy 切换模型时立刻更新这一列，
    不像 jsonl 里的系统提示那样要等下一轮请求才落盘。

    实现要点：
      · 先把 db 复制到临时文件再打开 —— 原库在 WorkBuddy 运行时是 WAL 模式，
        直接用 sqlite3.connect 打开会读到 stale 快照（模型还是旧的）甚至锁冲突。
        复制时要把 -wal / -shm 一起复制，否则快照缺最新的 WAL 内容。
      · 按 last_activity_at 倒序取第一个会话 —— 那是最近活跃的那个。
      · model 字段形如 "custom-local:MINIMAX-M2.7" / "minimax-m3.1-flash"，
        去掉前缀的 "custom-local:" 等命名空间再交给 simplify_model。
    """
    if not WORKBUDDY_DB.is_file():
        return ""
    import shutil
    import sqlite3
    import tempfile

    tmpdir = tempfile.mkdtemp(prefix="wbdb_")
    try:
        tmp_db = Path(tmpdir) / "workbuddy.db"
        shutil.copy2(WORKBUDDY_DB, tmp_db)
        # WAL 内容在 -wal 文件里，必须一起复制，否则读到的是旧快照
        for suffix in ("-wal", "-shm"):
            src = WORKBUDDY_DB.with_name(WORKBUDDY_DB.name + suffix)
            if src.exists():
                try:
                    shutil.copy2(src, tmp_db.with_name(tmp_db.name + suffix))
                except OSError:
                    pass
        con = sqlite3.connect(str(tmp_db))
        try:
            row = con.execute(
                "select model from sessions "
                "where deleted_at is null and model is not null and model != '' "
                "order by last_activity_at desc limit 1"
            ).fetchone()
        finally:
            con.close()
    except Exception:  # noqa: BLE001
        return ""
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)

    if not row:
        return ""
    raw = str(row[0]).strip()
    if not raw:
        return ""
    # 去掉命名空间前缀：custom-local:MINIMAX-M2.7 -> MINIMAX-M2.7
    for prefix in ("custom-local:", "custom:", "builtin:"):
        if raw.lower().startswith(prefix):
            raw = raw[len(prefix):]
            break
    return simplify_model(raw)


def detect_workbuddy_model(max_files: int = 12, chunk: int = 1 << 20,
                           max_scan: int = 32 << 20) -> str:
    """动态读取 WorkBuddy 当前会话所用的模型；探测不到返回空串（由调用方回退静态值）。

    先走 db（实时），失败再回退 jsonl 扫描（按文件修改时间从新到旧）：
      ① 从文件末尾分块回扫（最多 max_scan 字节）——覆盖 compaction 后重新注入的声明；
      ② 再读文件开头 256KB——覆盖新会话开头就带声明的情况。
    """
    from_db = detect_workbuddy_model_from_db()
    if from_db:
        return from_db
    root = WORKBUDDY_PROJECTS
    if not root.is_dir():
        return ""
    try:
        files = sorted(root.glob("*/*.jsonl"),
                       key=lambda p: p.stat().st_mtime, reverse=True)[:max_files]
    except OSError:
        return ""
    for path in files:
        try:
            size = path.stat().st_size
            pos, scanned = size, 0
            while pos > 0 and scanned < max_scan:
                read_size = min(chunk, pos)
                pos -= read_size
                with path.open("rb") as fh:
                    fh.seek(pos)
                    text = fh.read(read_size).decode("utf-8", errors="replace")
                raw = _match_model(text)
                if raw:
                    return simplify_model(raw)
                scanned += read_size
            # 末尾没找到，再看文件开头（新会话的系统提示就在最前面）
            with path.open("rb") as fh:
                text = fh.read(262144).decode("utf-8", errors="replace")
            raw = _match_model(text)
            if raw:
                return simplify_model(raw)
        except OSError:
            continue
    return ""


# ===== WorkBuddy 运行状态：实时探测 =====
# 屏幕上的 WorkBuddy 板块要显示「在线/任务/待办/进行/完成/会话/Token」，
# 这些值之前全靠手工写进 config.json，桌面 exe 送人用时就全空了。
# 这里改成直接从 ~/.workbuddy 实时解析，各数据源：
#   · 在线状态  ~/.workbuddy/sessions/<pid>.json 的 lastHeartbeat 新鲜度
#   · 当前任务  ~/.workbuddy/tasks/<会话id>/*.json 里最新一条非 completed 的 subject
#   · 待办/进行/完成  同上目录里各 *.json 的 status 计数
#   · 今日会话数  ~/.workbuddy/projects/*/*.jsonl 中今天被写过的会话文件数
#   · 今日 Token  同上文件里今天各行的 usage（口径见 _usage_tokens）
WORKBUDDY_HOME = Path.home() / ".workbuddy"
WORKBUDDY_TASKS = WORKBUDDY_HOME / "tasks"
WORKBUDDY_SESSIONS = WORKBUDDY_HOME / "sessions"
# 心跳超过这个秒数就算离线（WorkBuddy 会话空闲时心跳也会停）
WB_HEARTBEAT_TTL_S = 300
# 今日会话/Token 的统计上限：只取最近 N 个会话文件，避免整机扫描太慢
WB_TODAY_MAX_FILES = 40
WB_TODAY_MAX_BYTES = 64 << 20


def _today_start_ts() -> float:
    """今天 00:00 的本地时间戳（秒）。"""
    import datetime
    return datetime.datetime.combine(datetime.date.today(),
                                      datetime.time.min).timestamp()


def _session_files_today() -> list[Path]:
    """今天被写过的会话记录文件（按修改时间从新到旧）。"""
    if not WORKBUDDY_PROJECTS.is_dir():
        return []
    start = _today_start_ts()
    try:
        files = [p for p in WORKBUDDY_PROJECTS.glob("*/*.jsonl")
                 if p.stat().st_mtime >= start]
    except OSError:
        return []
    files.sort(key=lambda p: p.stat().st_mtime, reverse=True)
    return files[:WB_TODAY_MAX_FILES]


def _session_files_all() -> list[Path]:
    """全部会话记录文件（按修改时间从新到旧），用于统计累计会话数。"""
    if not WORKBUDDY_PROJECTS.is_dir():
        return []
    try:
        files = list(WORKBUDDY_PROJECTS.glob("*/*.jsonl"))
    except OSError:
        return []
    files.sort(key=lambda p: p.stat().st_mtime, reverse=True)
    return files


def _usage_tokens(usage: dict[str, Any]) -> tuple[int, int]:
    """从一条 usage 里取 (计入总量, 缓存命中量)。

    Anthropic 风格：input_tokens / output_tokens / total_tokens / cache_read_input_tokens
    OpenAI 风格：inputTokens / outputTokens / totalTokens
    缓存命中的 input 会在后续每一轮被重复计入 total，累加 total 会严重虚高
    （实测一天能到 8000 万），所以这里只把「非缓存输入 + 输出」计入总量。
    """
    if not isinstance(usage, dict):
        return 0, 0
    ti = usage.get("input_tokens")
    oi = usage.get("output_tokens")
    cache = usage.get("cache_read_input_tokens")
    if ti is None:
        ti = usage.get("inputTokens")
        oi = usage.get("outputTokens")
        cache = usage.get("cacheReadInputTokens")
    if ti is None and oi is None:
        return 0, 0
    ti = int(ti or 0)
    oi = int(oi or 0)
    cache = int(cache or 0)
    return max(0, ti - cache) + oi, cache


def _scan_today_tokens() -> tuple[int, int]:
    """扫描今天所有会话文件，统计 (计入 Token 总量, 缓存命中总量)。

    口径：以「行内 timestamp」判断这条记录是否属于今天，
    只统计 output + 非缓存 input，缓存命中单独计数不计入总量。

    实现要点：会话文件可以涨到几十 MB，**逐行流式读**（不整文件 read_bytes），
    否则内存峰值会跟着文件大小走。WB_TODAY_MAX_BYTES 是总扫描字节上限，
    超了就停（剩下的会话文件不计入），并在返回值里如实反映。
    """
    files = _session_files_today()
    if not files:
        return 0, 0
    start_ms = _today_start_ts() * 1000.0
    total = 0
    cached = 0
    budget = WB_TODAY_MAX_BYTES
    for path in files:
        try:
            size = path.stat().st_size
        except OSError:
            continue
        if size <= 0:
            continue
        # 超预算时读**文件尾部**（不是开头）：jsonl 是追加写的，
        # 最新的记录在末尾 —— 读开头会漏掉今天的数据，读末尾才准。
        if size > budget:
            start_off = size - budget
            size = budget
        else:
            start_off = 0
        budget -= size
        if size <= 0:
            break
        try:
            with path.open("rb") as fh:
                if start_off:
                    fh.seek(start_off)
                remaining = size
                for raw in fh:
                    if remaining <= 0:
                        break
                    remaining -= len(raw)
                    if not raw:
                        continue
                    try:
                        obj = json.loads(raw)
                    except Exception:  # noqa: BLE001
                        continue
                    if not isinstance(obj, dict):
                        continue
                    ts = obj.get("timestamp")
                    if not isinstance(ts, (int, float)) or ts < start_ms:
                        continue
                    msg = obj.get("message")
                    usage = msg.get("usage") if isinstance(msg, dict) else None
                    if not isinstance(usage, dict):
                        usage = obj.get("usage")
                    if not isinstance(usage, dict):
                        continue
                    t, c = _usage_tokens(usage)
                    total += t
                    cached += c
        except OSError:
            continue
    return total, cached


def _latest_task_dir() -> Path | None:
    """最近活跃的 tasks/<会话id> 目录（按目录内文件修改时间）。"""
    if not WORKBUDDY_TASKS.is_dir():
        return None
    best: tuple[float, Path] | None = None
    try:
        dirs = [d for d in WORKBUDDY_TASKS.iterdir() if d.is_dir()]
    except OSError:
        return None
    for d in dirs:
        try:
            files = list(d.glob("*.json"))
        except OSError:
            continue
        if not files:
            continue
        mt = max(f.stat().st_mtime for f in files)
        if best is None or mt > best[0]:
            best = (mt, d)
    return best[1] if best else None


def _scan_tasks() -> tuple[str, int, int, int]:
    """统计最新会话的任务清单。

    返回 (当前任务名, 待办数, 进行中数, 已完成数)。
    当前任务 = 编号最大且状态非 completed 的那条 subject；
    如果全部完成，就取最后一条 completed 的 subject。
    """
    d = _latest_task_dir()
    if d is None:
        return "", 0, 0, 0
    items: list[tuple[int, str, str]] = []
    try:
        files = sorted(d.glob("*.json"))
    except OSError:
        return "", 0, 0, 0
    for f in files:
        try:
            o = json.loads(f.read_text(encoding="utf-8", errors="replace"))
        except Exception:  # noqa: BLE001
            continue
        if not isinstance(o, dict):
            continue
        status = str(o.get("status") or "")
        subject = str(o.get("subject") or o.get("activeForm") or "")
        try:
            idx = int(f.stem)
        except ValueError:
            idx = 0
        items.append((idx, status, subject))
    items.sort(key=lambda x: x[0])
    todo = sum(1 for _, s, _ in items if s == "pending")
    doing = sum(1 for _, s, _ in items if s == "in_progress")
    done = sum(1 for _, s, _ in items if s == "completed")
    current = ""
    # 优先显示「进行中」的任务，其次 pending，最后才退到最近一条已完成
    for want in ("in_progress", "pending"):
        for _, s, subj in items:
            if s == want and subj:
                current = subj
                break
        if current:
            break
    if not current:
        for _, s, subj in reversed(items):
            if subj:
                current = subj
                break
    return current, todo, doing, done


def _workbuddy_online() -> bool:
    """有会话心跳在 TTL 内 → 在线。"""
    if not WORKBUDDY_SESSIONS.is_dir():
        return False
    now = time.time()
    try:
        files = list(WORKBUDDY_SESSIONS.glob("*.json"))
    except OSError:
        return False
    for f in files:
        try:
            o = json.loads(f.read_text(encoding="utf-8", errors="replace"))
        except Exception:  # noqa: BLE001
            continue
        if not isinstance(o, dict):
            continue
        hb = o.get("lastHeartbeat")
        if not isinstance(hb, (int, float)):
            continue
        if now - hb / 1000.0 <= WB_HEARTBEAT_TTL_S:
            return True
    return False


def detect_workbuddy_status() -> dict[str, Any]:
    """实时探测 WorkBuddy 运行状态；探测不到返回空字典（调用方回退手工配置）。"""
    if not WORKBUDDY_HOME.is_dir():
        return {}
    try:
        online = _workbuddy_online()
        task, todo, doing, done = _scan_tasks()
        sessions_today = len(_session_files_today())
        sessions_total = len(_session_files_all())
        tokens_today, cached = _scan_today_tokens()
    except Exception as exc:  # noqa: BLE001
        print(f"[workbuddy] 实时探测失败: {exc}")
        return {}
    # state 是「在线/离线」后面的补充说明（如 空闲/忙碌），离线时留空
    if online:
        state = "忙碌" if doing else "空闲"
    else:
        state = ""
    return {
        "online": online,
        "state": state,
        "task": task or "（无任务）",
        # 会话数：累计会话文件数（与 Hermes 的「会话 N」同口径）；
        # 注意不要在这里塞 sessions_today —— 设备端优先读 sessions_today，
        # 塞了它屏幕就只显示今天的数量（1），反而看不出总规模。
        "sessions": sessions_total,
        # Token：今天的实际消耗（非缓存输入 + 输出）
        "tokens_today": tokens_today,
        "todo": todo,
        "in_progress": doing,
        "done": done,
    }


def hermes_config_model() -> str:
    """从 ~/.hermes/config.yaml 读当前默认模型。
    优先 providers.<provider>.default_model，回退 model 字段。
    不引入 yaml 依赖：用简单缩进解析，避免装包。
    """
    path = Path.home() / ".hermes" / "config.yaml"
    if not path.exists():
        return "--"
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except Exception:  # noqa: BLE001
        return "--"

    model_field = "--"
    provider = ""
    provider_models: dict[str, str] = {}
    cur_provider = ""
    in_providers = False
    for raw in text.splitlines():
        line = raw.rstrip()
        if not line.strip() or line.strip().startswith("#"):
            continue
        indent = len(line) - len(line.lstrip())
        s = line.strip()
        if indent == 0:
            in_providers = s.startswith("providers:")
            if s.startswith("model:"):
                model_field = s.split(":", 1)[1].strip().strip("'\"")
            continue
        if in_providers:
            if indent == 2 and s.endswith(":"):
                cur_provider = s[:-1].strip()
                continue
            if indent == 4 and s.startswith("default_model:"):
                provider_models[cur_provider] = s.split(":", 1)[1].strip().strip("'\"")
            continue
        if s.startswith("provider:") and indent <= 2:
            provider = s.split(":", 1)[1].strip().strip("'\"")

    # provider 名去掉后缀（minimax-cn → minimax-m3 之类），先精确匹配再前缀匹配
    if provider:
        if provider in provider_models:
            return provider_models[provider]
        for pname, pmodel in provider_models.items():
            if pname.startswith(provider.split("-")[0]):
                return pmodel
    if provider_models:
        return next(iter(provider_models.values()))
    return model_field if model_field else "--"


def _parse_hermes_text(txt: str) -> dict[str, Any] | None:
    """解析 `hermes sessions stats` 的文本输出：
    Total sessions: 447
    Total messages: 137876
      cli: 78 sessions
    Database size: 1106.3 MB
    """
    res: dict[str, Any] = {}
    m = re.search(r"Total\s+sessions:\s*(\d+)", txt)
    if m:
        res["sessions"] = int(m.group(1))
    m = re.search(r"Total\s+messages:\s*(\d+)", txt)
    if m:
        res["tokens"] = int(m.group(1))
    m = re.search(r"cli:\s*(\d+)\s*sessions", txt)
    if m:
        res["cli_sessions"] = int(m.group(1))
    m = re.search(r"Database size:\s*([\d.]+)\s*MB", txt)
    if m:
        res["db_mb"] = float(m.group(1))
    return res or None


def fetch_hermes(cfg: dict[str, Any], hermes_cli: str | None) -> dict[str, Any]:
    if hermes_cli:
        try:
            out = subprocess.run(hermes_cli, shell=True, capture_output=True,
                                 text=True, timeout=20, check=False)
            raw = (out.stdout or "").strip()
            # 优先按 JSON 解析，失败再按文本解析
            data: dict[str, Any] = {}
            if raw.startswith("{"):
                try:
                    data = json.loads(raw)
                except Exception:  # noqa: BLE001
                    data = {}
            if not data:
                parsed = _parse_hermes_text(raw)
                if parsed:
                    data = parsed
            return {
                "sessions": data.get("sessions", data.get("count", 0)),
                "tokens": data.get("tokens", 0),
                "streak": data.get("streak", 0),
                "model": simplify_model(data.get("model") or hermes_config_model()),
                "cli_sessions": data.get("cli_sessions", 0),
                "db_mb": data.get("db_mb", 0),
            }
        except Exception as exc:  # noqa: BLE001
            print(f"[hermes] CLI failed: {exc}")

    manual = cfg.get("hermes")
    if isinstance(manual, dict):
        return manual
    return {"sessions": 0, "tokens": 0, "streak": 0, "model": "--",
            "cli_sessions": 0, "db_mb": 0}


def fetch_workbuddy(cfg: dict[str, Any]) -> dict[str, Any]:
    # ① 实时探测：~/.workbuddy 在本机就有，实时数据最准，优先用
    live = detect_workbuddy_status()
    if live:
        data = dict(live)
        print(f"[workbuddy] live: 在线={data['online']} 任务={data['task']} "
              f"待办={data['todo']} 进行={data['in_progress']} 完成={data['done']} "
              f"会话={data.get('sessions', 0)} Token={data['tokens_today']}")
    else:
        # ② 回退：手工配置（工程版 config.json 或 %APPDATA%/K10Push/config.json）
        manual = cfg.get("workbuddy")
        if isinstance(manual, dict):
            data = dict(manual)
        else:
            path = cfg.get("workbuddy_file")
            data = {}
            if path and Path(path).exists():
                try:
                    data = json.loads(Path(path).read_text(encoding="utf-8"))
                except Exception as exc:  # noqa: BLE001
                    print(f"[workbuddy] read failed: {exc}")
            if not data:
                data = {
                    "online": False,
                    "task": "（无任务）",
                    "state": "空闲",
                    "sessions_today": 0,
                    "tokens_today": 0,
                    "todo": 0,
                    "in_progress": 0,
                    "done": 0,
                    "model": "--",
                }
        print("[workbuddy] live 探测不可用，使用手工配置")
        # 手工配置里历史上写的是 sessions_today（当年填的其实是累计会话数）。
        # 统一规范化成 sessions，并**删掉** sessions_today ——
        # 因为设备端 parseWorkBuddyDoc() 优先读 sessions_today，
        # 留着它会让屏幕显示历史值而不是我们想要的 sessions。
        if "sessions" not in data and "sessions_today" in data:
            data["sessions"] = data["sessions_today"]
        data.pop("sessions_today", None)
    # 模型名：优先动态探测 WorkBuddy 当前会话实际使用的模型，探测失败才回退配置里的静态值
    live_model = detect_workbuddy_model()
    if live_model:
        data["model"] = live_model
        print(f"[workbuddy] model=live '{live_model}'")
    elif data.get("model"):
        data["model"] = simplify_model(str(data["model"]))
        print(f"[workbuddy] model=static '{data['model']}' (动态探测失败)")
    else:
        data["model"] = "--"
    return data


def _fmt_dur(ms: int) -> str:
    """毫秒 → '3h47m' / '4d23h' / '12m'

    ★ 2026-12-13 用户要求：exe 端不改，exe 给什么就显示什么，
      中文单位转换只在设备端做（见 main.cpp 的 fmtResetCN）。
    """
    if ms <= 0:
        return "--"
    s = ms // 1000
    d, rem = divmod(s, 86400)
    h, rem = divmod(rem, 3600)
    m = rem // 60
    if d:
        return f"{d}d{h}h"
    if h:
        return f"{h}h{m}m"
    return f"{m}m"


def load_state() -> dict[str, Any]:
    if STATE_PATH.exists():
        try:
            return json.loads(STATE_PATH.read_text(encoding="utf-8"))
        except Exception as exc:  # noqa: BLE001
            print(f"[state] read failed: {exc}")
    return {}


def save_state(state: dict[str, Any]) -> None:
    try:
        STATE_PATH.write_text(json.dumps(state, ensure_ascii=False, indent=2),
                              encoding="utf-8")
    except Exception as exc:  # noqa: BLE001
        print(f"[state] write failed: {exc}")


def deepseek_today_cost(balance: float | None, state: dict[str, Any]) -> str:
    """今日消费 = 今日首次余额 - 当前余额。
    余额只减不增即为消耗；跨天（日期变化）则重置基线。
    当日首次采样没有基线，返回 '--'。
    """
    if balance is None:
        return "--"
    today = time.strftime("%Y-%m-%d")
    snap = state.get("deepseek")
    if not isinstance(snap, dict) or snap.get("date") != today or "balance" not in snap:
        state["deepseek"] = {"date": today, "balance": balance}
        return "--"
    base = float(snap["balance"])
    used = base - balance
    if used < 0:
        used = 0.0            # 余额增加（充值）不计入消耗，重置基线
        state["deepseek"] = {"date": today, "balance": balance}
        return "--"
    state["deepseek"] = {"date": today, "balance": balance}
    return f"{used:.2f} CNY"


def fetch_ai(cfg: dict[str, Any], secrets: dict[str, Any] | None = None,
             state: dict[str, Any] | None = None) -> dict[str, Any]:
    providers: dict[str, Any] = {}
    secrets = secrets or {}
    state = state if state is not None else {}

    ds_key = get_key(secrets, "DEEPSEEK_API_KEY")
    if ds_key:
        try:
            data = k10_http.get_json(DEEPSEEK_BALANCE_URL,
                                     headers={"Authorization": f"Bearer {ds_key}"},
                                     timeout=10)
            balance = data["balance_infos"][0] if data.get("balance_infos") else {}
            total = balance.get("total_balance")
            bal_txt = "-- CNY"
            bal_val = None
            try:
                bal_val = float(total)
                bal_txt = f"{bal_val:.2f} CNY"
            except (TypeError, ValueError):
                bal_txt = f"{total} CNY" if total is not None else "-- CNY"
            providers["deepseek"] = {
                "balance": bal_txt,
                "today_cost": deepseek_today_cost(bal_val, state),
                "requests": cfg.get("deepseek_requests", "--"),
                "tokens": cfg.get("deepseek_tokens", "--"),
                "interval_remaining_pct": "--",
                "weekly_remaining_pct": "--",
            }
        except Exception as exc:  # noqa: BLE001
            providers["deepseek"] = {"balance": "查询失败", "today_cost": "--",
                                      "requests": "--", "tokens": "--",
                                      "interval_remaining_pct": "--",
                                      "weekly_remaining_pct": "--"}
            print(f"[deepseek] failed: {exc}")
    else:
        providers["deepseek"] = {"balance": "未配置 Key", "today_cost": "--",
                                  "requests": "--", "tokens": "--",
                                  "interval_remaining_pct": "--",
                                  "weekly_remaining_pct": "--"}

    mm_key = get_key(secrets, "MINIMAX_API_KEY")
    if mm_key:
        try:
            data = k10_http.get_json(MINIMAX_REMAINS_URL,
                                     headers={"Authorization": f"Bearer {mm_key}"},
                                     timeout=10)
            # 优先取 model_remains 里的 general 档（文本模型通用额度）
            entry = None
            for m in data.get("model_remains", []) or []:
                if m.get("model_name") == "general":
                    entry = m
                    break
            if entry is None and data.get("model_remains"):
                entry = data["model_remains"][0]
            if entry is None:
                entry = data
            pct5 = entry.get("current_interval_remaining_percent")
            pctw = entry.get("current_weekly_remaining_percent")
            # M Plan 接口不返回绝对余额，只有百分比 → balance 用 5h 剩余百分比表示
            bal = entry.get("remaining", entry.get("total_points"))
            bal_txt = str(bal) if bal is not None else (
                "--" if pct5 is None else f"{pct5}%")
            providers["minimax"] = {
                "balance": bal_txt,
                "today_cost": "--",
                "requests": "--",
                "tokens": "--",
                # 5 小时滚动窗口 / 每周窗口剩余百分比
                "interval_remaining_pct": "--" if pct5 is None else str(pct5),
                "weekly_remaining_pct": "--" if pctw is None else str(pctw),
                # 窗口重置倒计时
                "interval_reset_in": _fmt_dur(int(entry.get("remains_time", 0) or 0)),
                "weekly_reset_in": _fmt_dur(int(entry.get("weekly_remains_time", 0) or 0)),
            }
        except Exception as exc:  # noqa: BLE001
            providers["minimax"] = {"balance": "查询失败", "today_cost": "--",
                                    "requests": "--", "tokens": "--",
                                    "interval_remaining_pct": "--",
                                    "weekly_remaining_pct": "--",
                                    "interval_reset_in": "--",
                                    "weekly_reset_in": "--"}
            print(f"[minimax] failed: {exc}")
    else:
        providers["minimax"] = {"balance": "未配置 Key", "today_cost": "--",
                                "requests": "--", "tokens": "--",
                                "interval_remaining_pct": "--",
                                "weekly_remaining_pct": "--",
                                "interval_reset_in": "--",
                                "weekly_reset_in": "--"}

    providers["gemini"] = {
        "balance": cfg.get("gemini_quota", "--"),
        "today_cost": cfg.get("gemini_today_cost", "--"),
        "requests": cfg.get("gemini_requests", "--"),
        "tokens": cfg.get("gemini_tokens", "--"),
        "interval_remaining_pct": "--",
        "weekly_remaining_pct": "--",
        "note": "Gemini API 不提供剩余额度，此处为本地统计/手工配置",
    }
    return {"providers": providers}


def build_status(cfg: dict[str, Any], secrets: dict[str, Any] | None = None,
                state: dict[str, Any] | None = None,
                hermes_cli: str | None = None) -> dict[str, Any]:
    """把三段数据合成一个 payload，PC 端一次 POST 推给 K10 的 /api/status。
    结构：{ "hermes":{...}, "workbuddy":{...}, "ai":{ "providers":{...} } }
    """
    return {
        "hermes": fetch_hermes(cfg, hermes_cli),
        "workbuddy": fetch_workbuddy(cfg),
        "ai": fetch_ai(cfg, secrets, state),
    }


def pull_config_from_device(device: str, cfg: dict[str, Any],
                            secrets: dict[str, Any], overwrite: bool = False) -> list[str]:
    """从设备拉取「网页上手填的」IP / API Key，写回 PC 本地配置。

    与 push_quote_ai.py 里的同名函数同源：设备端配置存在 Flash（k10.local 网页可改），
    PC 端存在 %APPDATA%/K10Push —— 两边原本互不相通，这里补上同步链路。
    规则：本地没有的才用设备上的填；本地已有但与设备不一致时，
    默认只提示差异，加 overwrite=True 才用设备上的覆盖本地。
    """
    try:
        data = k10_http.get_json(f"http://{device}/api/pcconfig?confirm=1", timeout=5)
    except Exception as exc:  # noqa: BLE001
        print(f"[sync] 从设备读取配置失败（忽略）: {exc}")
        return []
    changed: list[str] = []
    diff: list[str] = []
    pc_ip = str(data.get("pcIp") or "").strip()
    if pc_ip and not cfg.get("pcIp"):
        cfg["pcIp"] = pc_ip
        changed.append("pcIp")
    for key in ("DEEPSEEK_API_KEY", "MINIMAX_API_KEY", "GEMINI_API_KEY"):
        val = str(data.get(key) or "").strip()
        if not val:
            continue
        local = str(secrets.get(key, "") or "").strip()
        if not local:
            secrets[key] = val
            changed.append(key)
        elif local != val:
            diff.append(key)
            if overwrite:
                secrets[key] = val
                changed.append(key)
    if diff and not overwrite:
        print(f"[sync] 注意：本地与设备上的 Key 不一致（{', '.join(diff)}），已保留本地值")
    if changed:
        save_config(cfg)
        save_secrets(secrets)
    return changed


def main() -> int:
    parser = argparse.ArgumentParser(description="K10 状态与用量推送")
    parser.add_argument("--device", default=None, help="K10 IP，默认读 config 或 192.168.4.1")
    parser.add_argument("--once", action="store_true", help="只推送一次")
    parser.add_argument("--interval", type=int, default=60, help="轮询间隔秒数")
    parser.add_argument("--hermes-cli", default="hermes sessions stats",
                        help="hermes 统计命令，默认 'hermes sessions stats'")
    parser.add_argument("--overwrite-device", action="store_true",
                        help="本地 Key 与设备上不一致时，用设备上的覆盖本地")
    parser.add_argument("--split", action="store_true",
                        help="改用三个独立接口分开推送（默认合并成一个 /api/status）")
    args = parser.parse_args()

    cfg = load_config()
    secrets = load_secrets()
    state = load_state()

    # ---- 设备 IP 自动发现 ----
    # 配好的 IP 先探活，不通就扫一遍局域网（路由器重新分配 IP 后依然能推）。
    device = args.device or cfg.get("device") or ""
    if device:
        import k10_discovery
        if k10_discovery.health(device, timeout=2.0) is None:
            found = k10_discovery.find_device(cached_ip=None, verbose=True)
            if found and found != device:
                print(f"[config] 旧 IP {device} 不可达，已自动切换到 {found}")
                device = found
                cfg["device"] = found
                save_config(cfg)
    else:
        import k10_discovery
        found = k10_discovery.find_device(cached_ip=None, verbose=True)
        if not found:
            print("[config] 未找到 K10 设备，退出")
            return 2
        device = found
        cfg["device"] = found
        save_config(cfg)

    print(f"[config] device={device} interval={args.interval}s "
          f"mode={'split' if args.split else 'merged /api/status'}")

    # 从设备同步「网页上手填的」IP / API Key（本地缺失才同步，不覆盖已有值）
    pulled = pull_config_from_device(device, cfg, secrets,
                                    overwrite=getattr(args, "overwrite_device", False))
    if pulled:
        print(f"[config] 已从设备同步: {', '.join(pulled)}")
        cfg = load_config()
        secrets = load_secrets()

    while True:
        if args.split:
            post(device, "/api/hermes", fetch_hermes(cfg, args.hermes_cli))
            post(device, "/api/workbuddy", fetch_workbuddy(cfg))
            post(device, "/api/ai", fetch_ai(cfg, secrets, state))
        else:
            # 一次请求推送全部数据
            post(device, "/api/status",
                 build_status(cfg, secrets, state, args.hermes_cli))
        save_state(state)
        if args.once:
            break
        time.sleep(args.interval)
    return 0


if __name__ == "__main__":
    sys.exit(main())


def push_quote(text):
    """推送每日鸡汤到 K10（/api/quote）"""
    import urllib.request
    data = text.encode("utf-8")
    req = urllib.request.Request(
        "http://192.168.1.106/api/quote",
        data=data,
        headers={"Content-Type": "text/plain; charset=utf-8"},
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=5) as r:
            print("quote push:", r.read().decode())
    except Exception as e:
        print("quote push failed:", e)
