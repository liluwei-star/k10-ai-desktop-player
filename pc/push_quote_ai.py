#!/usr/bin/env python3
"""K10 鸡汤 + AI 三屏 + Hermes/WorkBuddy 推送器（可打包成单文件 exe）。

推送内容：
  1. 鸡汤文：POST /api/quote → 设备首页第一行鸡汤
     来源 v1.hitokoto.cn（在线优先），断网时用本地词库兜底。
  2. AI 三屏：POST /api/ai → 设备 AI 用量屏的 MiniMax / DeepSeek / Gemini 三家
     取数逻辑与 push_k10.py 共用同一份 fetch_ai()，密钥读 pc/secrets.json。
  3. Hermes：POST /api/hermes → 设备 Hermes 板块（会话数 / Token / 模型…）
     数据源是本机 `hermes sessions stats` CLI；**探测不到就跳过**。
  4. WorkBuddy：POST /api/workbuddy → 设备 WorkBuddy 板块（模型 / 任务 / 会话…）
     模型名从 ~/.workbuddy/projects 的会话记录里动态探测；**探测不到就跳过**。

关于 3/4（为什么不是所有电脑都推）：
  Hermes 依赖本机装没装 hermes CLI，WorkBuddy 依赖本机有没有 ~/.workbuddy，
  两者都是「开发者自己的机器」才有的东西。所以这里是**自动探测 + 优雅降级**：
  探测不到就跳过、屏幕保持原样、不报错、不影响其它推送。
  这样同一个 exe 既能自己用（四个板块全推），也能直接送人（只推鸡汤+AI）。

  注意：这里用**独立接口** /api/hermes、/api/workbuddy，
  不用 push_k10.py 的合并接口 /api/status —— 后者会连带覆盖 AI 屏的数据。

用法：
  K10PushQuoteAI.exe                     推一次
  K10PushQuoteAI.exe --loop 60           每 60 秒推一次
  K10PushQuoteAI.exe --device 192.168.1.106 --no-quote
  K10PushQuoteAI.exe --no-hermes --no-workbuddy   # 只推鸡汤+AI（送人用）
  K10PushQuoteAI.exe --config D:\\k10\\config.json

打包（工程内，不污染外部目录）：
  python tools/build_push_exe.py
  产物：pc/dist/K10PushQuoteAI.exe
"""
from __future__ import annotations

import argparse
import json
import os
import random
import shutil
import sys
import time
from pathlib import Path
from typing import Any

# 复用 push_k10.py 的取数逻辑（同目录，PyInstaller 打包时会一并带上）
sys.path.insert(0, str(Path(__file__).resolve().parent))
import k10_http  # noqa: E402
from push_k10 import fetch_ai, fetch_hermes, fetch_workbuddy  # noqa: E402

HITOKOTO_URL = "https://v1.hitokoto.cn/"

# 常驻推送的默认间隔（秒）。
# 为什么默认就是常驻：一般用户双击就是想要「屏幕一直显示最新数据」，
# 让人记住还要敲 --loop 60 参数是不合理的。
# 想只推一次用 --once。
DEFAULT_LOOP_SEC = 60


# ===== Hermes / WorkBuddy 数据源探测 =====
# 这两块的数据只存在于「开发者自己的机器」上，所以要先探测再决定推不推：
#   · Hermes  → 本机 PATH 里有没有 hermes 命令
#   · WorkBuddy → 有没有 ~/.workbuddy/projects 会话目录
# 探测不到就安静跳过（送人用时屏幕上这两块保持原样，不报错）。
def hermes_available(hermes_cli: str | None) -> bool:
    """hermes_cli 形如 'hermes sessions stats'，取第一个词去 PATH 里找。"""
    if not hermes_cli:
        return False
    exe = hermes_cli.strip().split()[0]
    if os.path.sep in exe or (os.path.altsep and os.path.altsep in exe):
        return Path(exe).exists()
    return shutil.which(exe) is not None


def workbuddy_available() -> bool:
    """WorkBuddy 会话目录在 ~/.workbuddy/projects。"""
    return (Path.home() / ".workbuddy" / "projects").is_dir()


# 断网兜底（与设备端本地词库风格一致）
LOCAL_QUOTES = [
    "不积跬步，无以至千里。",
    "千里之行，始于足下。",
    "天行健，君子以自强不息。",
    "路漫漫其修远兮，吾将上下而求索。",
    "知之者不如好之者，好之者不如乐之者。",
    "业精于勤，荒于嬉；行成于思，毁于随。",
    "不积小流，无以成江海。",
    "锲而不舍，金石可镂。",
    "纸上得来终觉浅，绝知此事要躬行。",
    "苟利国家生死以，岂因祸福避趋之。",
]


def app_dir() -> Path:
    """配置文件目录：打包成 exe 时取 exe 所在目录，否则取脚本所在目录。"""
    if getattr(sys, "frozen", False):
        return Path(sys.executable).resolve().parent
    return Path(__file__).resolve().parent


def find_config_dir(explicit: str | None) -> Path:
    """定位 config.json / secrets.json 所在目录。

    规则（从早到晚）：
      1. `--config <目录>` 显式指定 → 用它（测试/多设备并行时用）；
      2. **打包成 exe 双击运行 → 固定用 %APPDATA%\\K10Push**，
         无论 exe 放在磁盘哪个位置（桌面 / U 盘 / D 盘 / 别的文件夹），
         配置和日志永远落在同一个固定目录，不会跟着 exe 搬家，
         也不会因为旁边恰好有个 config.json 就串到别的地方去；
      3. 源码直接运行（开发调试）→ 用脚本所在目录 pc/。

    这样「把 exe 拷到任何地方双击都生效」是硬保证：
    配置目录只跟**用户**走，跟 exe 的位置无关。
    """
    if explicit:
        return Path(explicit).resolve()
    if getattr(sys, "frozen", False):
        # 冻结后的 exe：一律用用户级目录
        return user_config_dir()
    return app_dir()


def user_config_dir() -> Path:
    """用户级配置目录：%APPDATA%/K10Push（Windows）。

    exe 放在桌面、U盘、别人电脑上时，配置跟着用户走，不污染工程目录。
    """
    appdata = os.environ.get("APPDATA") or os.environ.get("XDG_CONFIG_HOME")
    if appdata:
        p = Path(appdata) / "K10Push"
    else:
        p = Path.home() / ".config" / "K10Push"
    try:
        p.mkdir(parents=True, exist_ok=True)
    except OSError:
        pass
    return p


def read_json(path: Path, default: Any) -> Any:
    try:
        if path.is_file():
            return json.loads(path.read_text(encoding="utf-8"))
    except Exception as exc:  # noqa: BLE001
        print(f"[cfg] 读取失败 {path.name}: {exc}")
    return default


def save_json(path: Path, data: Any) -> None:
    """写 JSON。失败会打印原因（不抛异常，避免打断推送主流程）。"""
    try:
        # 目录可能还不存在（首次运行 + --config 指向新目录），
        # 不建目录的话 write_text 会报 FileNotFoundError，
        # 配置就静默丢了 —— 必须先确保目录存在。
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(data, ensure_ascii=False, indent=2), encoding="utf-8")
    except Exception as exc:  # noqa: BLE001
        print(f"[cfg] 写入失败 {path.name}: {exc}")


def fetch_quote() -> str:
    """在线取一条鸡汤；失败则用本地词库。"""
    try:
        data = k10_http.get_json(HITOKOTO_URL, timeout=8)
        txt = str(data.get("hitokoto") or "").strip()
        frm = str(data.get("from") or "").strip()
        if txt:
            if frm and len(frm) < 20:
                return f"{txt} — {frm}"
            return txt
        print("[quote] 在线返回内容为空")
    except Exception as exc:  # noqa: BLE001
        print(f"[quote] 在线获取失败: {exc}")
    return random.choice(LOCAL_QUOTES)


def push_json(device: str, path: str, payload: dict[str, Any]) -> bool:
    url = f"http://{device}{path}"
    try:
        status, text = k10_http.post_json(url, payload, timeout=8)
        ok = status == 200
        print(f"[push] {path} -> {status} {'ok' if ok else text[:60]}")
        return ok
    except Exception as exc:  # noqa: BLE001
        print(f"[push] {path} failed: {exc}")
        return False


def push_text(device: str, path: str, text: str) -> bool:
    url = f"http://{device}{path}"
    try:
        status, resp_text = k10_http.post_text(url, text, timeout=8)
        ok = status == 200
        print(f"[push] {path} -> {status} {'ok' if ok else resp_text[:60]}")
        return ok
    except Exception as exc:  # noqa: BLE001
        print(f"[push] {path} failed: {exc}")
        return False


def _ask(prompt: str, default: str = "") -> str:
    """交互提问：读一行用户输入。

    坑（踩过两次，记牢）：
      `sys.stdin.readline()` 在**管道**下，TextIOWrapper 会预读整个缓冲区，
      第一次调用就把后面所有行一起吞进内部缓冲，后续 readline() 全部返回空
      → 表现为「第一个输入被吞，后面全部错位一位」。
      `input()` 也一样会踩（它内部就是 readline）。
    正确做法：一次性把 stdin 全部读完，切成行列表，逐行消费。
    真实 TTY 下这等价于「用户敲一行、回车、再敲下一行」，行为一致。
    """
    global _STDIN_LINES
    if _STDIN_LINES is None:
        try:
            _STDIN_LINES = sys.stdin.read().splitlines()
        except (OSError, KeyboardInterrupt):
            _STDIN_LINES = []
    try:
        print(prompt, end="")
        sys.stdout.flush()
    except (OSError, KeyboardInterrupt):
        pass
    if not _STDIN_LINES:
        print()
        return default
    line = _STDIN_LINES.pop(0)
    return line.strip() or default


# 缓存 stdin 的全部行（None = 尚未读取）
_STDIN_LINES: list[str] | None = None


def setup_wizard(base: Path, cfg: dict[str, Any], secrets: dict[str, Any]) -> bool:
    """首次运行向导：现场自建 config.json / secrets.json。

    场景：exe 被拷到桌面或 U 盘，机器上没有工程目录，配置全都没有。
    流程：
      1. 自动发现 K10（UDP 广播 + mDNS），找到就直接用；
      2. 找不到就让用户手填 IP，或提示去看设备屏幕上按 B 显示的 IP；
      3. 依次询问各家 AI 的 API Key（可以留空，留空则该屏显示「未配置 Key」）；
      4. 写回 config.json / secrets.json，下次运行直接用，不再问。
    """
    import k10_discovery

    print("\n" + "=" * 56)
    print("  K10 首次配置向导")
    print("=" * 56)

    # --- 1. 找设备 ---
    print("\n[1/3] 正在自动查找局域网内的 K10 ...")
    ip = k10_discovery.find_device(cached_ip=cfg.get("device"), verbose=True)
    if not ip:
        print(f"\n  自动查找失败。可以手动输入设备 IP。")
        print(f"  IP 查看方法：设备屏幕上按 B 键切到「网络信息」页，能看到 IP 一行；")
        print(f"  或在浏览器打开 http://k10.local")
        ip = _ask("  请输入 K10 的 IP（直接回车跳过）:\n", "")
        if not ip:
            print("  [!] 没有设备 IP，无法推送。配置向导退出。")
            return False

    cfg["device"] = ip
    print(f"  [ok] 设备 IP = {ip}")

    # --- 2. API Key ---
    print("\n[2/3] 配置各平台 API Key（直接回车 = 留空，该屏显示「未配置 Key」）")
    print("      · DeepSeek: https://platform.deepseek.com/api_keys")
    print("      · MiniMax : https://platform.minimaxi.com  (M Plan 订阅)")
    print("      · Gemini  : https://aistudio.google.com/apikey")

    for key, label in (("DEEPSEEK_API_KEY", "DeepSeek"),
                       ("MINIMAX_API_KEY", "MiniMax"),
                       ("GEMINI_API_KEY", "Gemini")):
        cur = str(secrets.get(key, "") or "")
        if cur:
            print(f"      {label}: 已配置（保留）")
            continue
        val = _ask(f"      {label} API Key:\n", "")
        if val:
            secrets[key] = val
            print(f"      [ok] {label} 已保存")
        else:
            print(f"      [--] {label} 留空")

    # --- 3. 保存 ---
    print("\n[3/3] 保存配置 ...")
    save_json(base / "config.json", cfg)
    save_json(base / "secrets.json", secrets)
    # **必须确认文件真的落盘了**再报 [ok]：
    # 写失败时只打印了「[cfg] 写入失败 ...」，如果这里照样打 [ok]，
    # 用户会以为配好了，下次运行配置全丢（很难排查）。
    ok_cfg = (base / "config.json").is_file()
    ok_sec = (base / "secrets.json").is_file()
    if ok_cfg:
        print(f"  [ok] 已写入：{base / 'config.json'}")
    else:
        print(f"  [!] 写入失败：{base / 'config.json'}（请检查目录权限）")
    if ok_sec:
        print(f"  [ok] 已写入：{base / 'secrets.json'}")
    else:
        print(f"  [!] 写入失败：{base / 'secrets.json'}（请检查目录权限）")
    print("=" * 56 + "\n")
    return ok_cfg


def pull_config_from_device(device: str, cfg: dict[str, Any], secrets: dict[str, Any],
                            base: Path, overwrite: bool = False,
                            quiet: bool = False) -> list[str]:
    """从设备拉取「网页上手动填的」IP / API Key，写回 PC 本地配置。

    为什么需要这条：
      设备端把配置存在 Flash（三个网页入口 http://k10.local/ 、192.168.4.1 、
      http://设备IP/setup 上填的表单，最终都 POST 到设备自己的 /api/pcconfig，
      写进 Flash），PC 端 exe 却存在 %APPDATA%\\K10Push\\ —— 两边**互不相通**。
      用户只在网页上填了 Key，exe 却不知道，屏幕就一直显示「未配置 Key」。
      这里补上同步链路：把网页上填的内容**落盘到 PC 的 config.json / secrets.json**。

    落盘规则：
      · PC 端 IP（pcIp）→ config.json —— 设备网页是「用户填的」，
        所以以设备上的为准，直接覆盖本地（便于排查「谁该连谁」）。
      · API Key → secrets.json —— 本地缺失就填上；
        已存在但与设备不一致时，默认保留本地值（本地优先），
        想以设备为准请加 --overwrite-device。

    quiet=True 时不打印提示（常驻模式每轮静默轮询用）。
    返回实际同步过来的字段名列表。
    """
    try:
        data = k10_http.get_json(f"http://{device}/api/pcconfig?confirm=1", timeout=5)
    except Exception as exc:  # noqa: BLE001
        if not quiet:
            print(f"[sync] 从设备读取配置失败（忽略）: {exc}")
        return []

    changed: list[str] = []
    diff: list[str] = []
    # PC 端 IP：设备网页上填的 → 直接覆盖本地，写回 config.json
    pc_ip = str(data.get("pcIp") or "").strip()
    if pc_ip and pc_ip != str(cfg.get("pcIp") or "").strip():
        cfg["pcIp"] = pc_ip
        changed.append("pcIp")
    # API Key：本地缺失才同步；已存在但与设备不一致时按 overwrite 决定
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

    if diff and not overwrite and not quiet:
        print(f"[sync] 注意：本地与设备上的 Key 不一致（{', '.join(diff)}），"
              f"已保留本地值；想改用设备上的请加 --overwrite-device")
    if changed:
        save_json(base / "config.json", cfg)
        save_json(base / "secrets.json", secrets)
    return changed


def main() -> int:
    ap = argparse.ArgumentParser(
        description="K10 信息屏推送器（双击 = 常驻推送）",
        epilog="不带任何参数直接双击运行：常驻推送，每 %d 秒刷新一次屏幕数据。\n"
               "只想推一次：加 --once" % DEFAULT_LOOP_SEC)
    ap.add_argument("--device", default=None, help="K10 IP，默认取 config.json 的 device")
    ap.add_argument("--loop", type=int, default=None,
                    help=f"循环间隔秒数；默认 {DEFAULT_LOOP_SEC}（常驻）。写 0 或加 --once 则只推一次")
    ap.add_argument("--once", action="store_true", help="只推一次就退出（默认是常驻推送）")
    ap.add_argument("--config", default=None, help="config.json / secrets.json 所在目录")
    ap.add_argument("--no-quote", action="store_true", help="不推鸡汤")
    ap.add_argument("--no-ai", action="store_true", help="不推 AI 三屏")
    ap.add_argument("--no-hermes", action="store_true",
                    help="不推 Hermes 板块（默认：本机有 hermes CLI 才推）")
    ap.add_argument("--no-workbuddy", action="store_true",
                    help="不推 WorkBuddy 板块（默认：本机有 ~/.workbuddy 才推）")
    ap.add_argument("--hermes-cli", default="hermes sessions stats",
                    help="hermes 统计命令，默认 'hermes sessions stats'")
    ap.add_argument("--no-pause", action="store_true", help="结束时不等待回车（脚本调用用）")
    ap.add_argument("--setup", action="store_true", help="强制重新运行首次配置向导")
    ap.add_argument("--no-pull", action="store_true",
                    help="不从设备同步网页上手填的 IP/API Key（默认会同步）")
    ap.add_argument("--overwrite-device", action="store_true",
                    help="本地 Key 与设备上不一致时，用设备上的覆盖本地")
    args = ap.parse_args()

    # 规范化循环间隔：
    #   --once           → 0（推一轮就退出）
    #   --loop 0         → 0（同上，显式写 0 也表示只推一次）
    #   --loop N (N>0)   → N
    #   什么都不给（双击）→ DEFAULT_LOOP_SEC（常驻）
    if args.once:
        loop_sec = 0
    elif args.loop is None:
        loop_sec = DEFAULT_LOOP_SEC
    else:
        loop_sec = max(0, args.loop)
    args.loop = loop_sec

    base = find_config_dir(args.config)
    # 提前确保配置目录存在 —— 后面 config/secrets/state/log 都要往这儿写，
    # 目录不存在时 write_text 会静默失败，配置就丢了。
    try:
        base.mkdir(parents=True, exist_ok=True)
    except OSError as exc:
        print(f"[cfg] 无法创建配置目录 {base}: {exc}")

    # ---- 保证「初次双击」后这四个文件一定存在 ----
    #   config.json   设备 IP 等非敏感配置
    #   secrets.json  API Key（明文）
    #   .state.json   每日消耗统计中间状态
    #   push_log.txt  推送日志
    # 之前 .state.json / push_log.txt 要等到「真的有数据要写」才出现，
    # 用户第一次双击后进目录一看只有两个文件，容易以为没装好。
    # 现在统一在启动时建好（空文件 / 空 JSON），保证目录结构一眼可见。
    for fname, default_text in (
        ("config.json", "{}"),
        ("secrets.json", "{}"),
        (".state.json", "{}"),
        ("push_log.txt", ""),
    ):
        fpath = base / fname
        if not fpath.exists():
            try:
                fpath.write_text(default_text, encoding="utf-8")
            except OSError as exc:
                print(f"[cfg] 无法创建 {fname}: {exc}")

    cfg = read_json(base / "config.json", {})
    secrets = read_json(base / "secrets.json", {})
    state_path = base / ".state.json"
    state = read_json(state_path, {})

    # ---- 自动发现：IP 变了也能找到 ----
    # 先找设备（不依赖任何本地配置），再拉配置，最后才决定要不要走向导。
    # 这样用户在 http://k10.local/ 上手填过的 API Key 能直接被复用，
    # 不会被向导重复追问一遍。
    device = args.device or cfg.get("device") or ""
    if device:
        # 配置里的 IP 先探活一次；不通就自动扫描（新 IP 场景）
        import k10_discovery
        if k10_discovery.health(device, timeout=2.0) is None:
            found = k10_discovery.find_device(cached_ip=None, verbose=True)
            if found and found != device:
                print(f"[cfg] 旧 IP {device} 不可达，已自动切换到 {found}")
                device = found
                cfg["device"] = found
                save_json(base / "config.json", cfg)
        elif not cfg.get("device"):
            # 设备可达，但本地配置里还没记过 IP（首次运行 + 手动 --device）
            # 写回去，下次运行就不用再靠命令行/扫描来找了。
            cfg["device"] = device
            save_json(base / "config.json", cfg)
    else:
        import k10_discovery
        found = k10_discovery.find_device(cached_ip=None, verbose=True)
        if not found:
            print("[cfg] 未找到 K10 设备，退出")
            return 2
        device = found
        cfg["device"] = found
        save_json(base / "config.json", cfg)

    log_path = base / "push_log.txt"

    # ---- 从设备拉取配置（网页上手填的 IP / API Key 同步到 PC 端）----
    # 场景：用户在 http://k10.local/ 的网页上手动填了 API Key，
    #       但 PC 端 exe 的自动配置失败（找不到设备 / 用户跳过了向导），
    #       导致屏幕显示「未配置 Key」。这里让 exe 主动去设备上把配置拉回来。
    if not args.no_pull:
        pulled = pull_config_from_device(device, cfg, secrets, base,
                                        overwrite=args.overwrite_device)
        if pulled:
            print(f"[cfg] 已从设备同步配置：{', '.join(pulled)}")
            cfg = read_json(base / "config.json", cfg)
            secrets = read_json(base / "secrets.json", secrets)

    # ---- 首次运行：现场自建配置 ----
    # 场景：exe 被拷到桌面/U 盘，机器上没有工程目录，config.json/secrets.json 都没有。
    # 走到这一步说明设备上也没有可用 Key，只能靠向导手填；向导不可用（非 TTY）时跳过。
    need_setup = args.setup or not (base / "config.json").exists() or \
        not str(secrets.get("DEEPSEEK_API_KEY") or "").strip()
    if need_setup:
        print(f"[cfg] 配置不完整（配置目录={base}），需要补充 API Key")
        if sys.stdin.isatty():
            if not setup_wizard(base, cfg, secrets):
                return 2
            cfg = read_json(base / "config.json", cfg)
            secrets = read_json(base / "secrets.json", secrets)
        else:
            print("[cfg] 非交互模式，跳过向导；将使用设备上已有的 Key（若无则屏幕显示未配置）")

    print(f"[cfg] 设备={device} 配置目录={base}")
    if args.loop > 0:
        print(f"[cfg] 模式=常驻推送（每 {args.loop} 秒一轮）  "
              f"鸡汤={'关' if args.no_quote else '开'} AI={'关' if args.no_ai else '开'}")
        print("      停止推送：在这个窗口按 Ctrl+C，或直接关闭窗口。")
        print(f"      日志：{log_path}")
    else:
        print(f"[cfg] 模式=只推一次  鸡汤={'关' if args.no_quote else '开'} "
              f"AI={'关' if args.no_ai else '开'}")

    # ---- Hermes / WorkBuddy：先探测数据源再决定推不推 ----
    # 这两块的数据只在本机存在（hermes CLI / ~/.workbuddy），
    # 送人用时探测不到 → 自动跳过，不报错、不影响其它推送。
    do_hermes = (not args.no_hermes) and hermes_available(args.hermes_cli)
    do_workbuddy = (not args.no_workbuddy) and workbuddy_available()
    if args.no_hermes:
        print("[cfg] Hermes：已用 --no-hermes 关闭")
    elif do_hermes:
        print(f"[cfg] Hermes：检测到 {args.hermes_cli.split()[0]}，将推送")
    else:
        print("[cfg] Hermes：本机没有 hermes 命令，跳过（送人用时正常）")
    if args.no_workbuddy:
        print("[cfg] WorkBuddy：已用 --no-workbuddy 关闭")
    elif do_workbuddy:
        print("[cfg] WorkBuddy：检测到 ~/.workbuddy/projects，将推送")
    else:
        print("[cfg] WorkBuddy：本机没有 ~/.workbuddy，跳过（送人用时正常）")

    print(f"[cfg] 日志追加到 {log_path}")

    # ---- 日志轮转：防止常驻推送把日志撑到无限大 ----
    # 实测一轮约 175 字节，60 秒一轮 = 1440 轮/天 ≈ 0.24 MB/天 ≈ 88 MB/年。
    # 单文件超过 LOG_MAX_BYTES 就挪成 .1.txt，只保留最近 LOG_KEEP_FILES 卷。
    LOG_MAX_BYTES = 1 << 20          # 单卷上限 1 MB
    LOG_KEEP_FILES = 3               # 当前 + 2 卷历史（push_log.1.txt / .2.txt）

    def rotate_log() -> None:
        """日志轮转：当前文件超限就后移，最旧的直接删。

        结果：push_log.txt（最新）、push_log.1.txt、push_log.2.txt，
        总占用封顶在 LOG_KEEP_FILES × LOG_MAX_BYTES 以内。
        """
        try:
            if not log_path.exists():
                return
            if log_path.stat().st_size < LOG_MAX_BYTES:
                return
            stem = log_path.stem
            oldest = log_path.with_name(f"{stem}.{LOG_KEEP_FILES}.txt")
            if oldest.exists():
                oldest.unlink()
            for i in range(LOG_KEEP_FILES - 1, 0, -1):
                src = log_path.with_name(f"{stem}.{i}.txt")
                dst = log_path.with_name(f"{stem}.{i + 1}.txt")
                if src.exists():
                    src.replace(dst)
            log_path.replace(log_path.with_name(f"{stem}.1.txt"))
            print(f"[log] 日志超过 {LOG_MAX_BYTES // 1024} KB，已轮转"
                  f"（保留最近 {LOG_KEEP_FILES} 卷）")
        except Exception as exc:  # noqa: BLE001
            print(f"[log] 日志轮转失败: {exc}")

    def flush_log() -> None:
        """写一个「轮次分隔标记」到 push_log.txt。

        正文由 emit() 即时落盘，这里只补时间戳分隔行，
        方便事后回看时一眼看出「哪一轮推的、什么时候推的」。
        """
        rotate_log()
        try:
            import datetime
            stamp = datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S")
            with log_path.open("a", encoding="utf-8") as fh:
                fh.write(f"\n===== {stamp} =====\n")
        except Exception as exc:  # noqa: BLE001
            print(f"[log] 写日志失败: {exc}")

    def emit(line: str) -> None:
        """同时打印到控制台和日志文件（窗口关掉也能回看结果）。

        **即时落盘**：每行输出马上追加进 push_log.txt，
        而不是攒够一整轮才写。
        原因：常驻模式下用户可能在某一轮中途就关掉窗口，
        攒着写的话这一轮的日志全丢；而且即时落盘还能看到
        「卡在哪一步」的现场，对排查更有用。
        """
        print(line)
        try:
            with log_path.open("a", encoding="utf-8") as fh:
                fh.write(line + "\n")
        except Exception as exc:  # noqa: BLE001
            print(f"[log] 写日志失败: {exc}")

    rc = 0
    fail_streak = 0
    round_no = 0
    RESYNC_EVERY = 10          # 每 10 轮（约 10 分钟）从设备同步一次网页上填的配置
    try:
        while True:
            # 轮次分隔标记写在**轮次开始前**，
            # 这样即使这一轮中途被打断，日志里也能看出「这轮推到哪了」。
            flush_log()
            round_no += 1

            # ---- 定期把设备网页上填的 IP / API Key 落盘到本机 ----
            # 用户可能在 http://k10.local/ 或 http://设备IP/setup 上改了 Key，
            # 常驻推送不能要求用户重启 exe 才生效 —— 每 10 轮同步一次，
            # 新内容会写进 config.json / secrets.json 并立即用于下一轮推送。
            if (not args.no_pull) and args.loop > 0 and round_no % RESYNC_EVERY == 0:
                got = pull_config_from_device(device, cfg, secrets, base,
                                              overwrite=args.overwrite_device, quiet=True)
                if got:
                    emit(f"[sync] 已从设备同步新配置：{', '.join(got)}")

            # ---- 设备掉线自愈 ----
            # 常驻模式下设备可能重启 / 路由器重新分配 IP（DHCP 变了）。
            # 连续失败 2 轮就重新扫描一次局域网，找到新 IP 并写回配置。
            if fail_streak >= 2:
                fail_streak = 0
                emit("[push] 设备连续不可达，尝试重新扫描局域网 ...")
                try:
                    import k10_discovery
                    found = k10_discovery.find_device(cached_ip=None, verbose=False)
                except Exception:  # noqa: BLE001
                    found = None
                if found and found != device:
                    emit(f"[push] 设备 IP 已变：{device} -> {found}")
                    device = found
                    cfg["device"] = found
                    save_json(base / "config.json", cfg)
                else:
                    emit("[push] 仍未找到设备，继续等待 ...")

            ok = True
            if not args.no_ai:
                try:
                    payload = fetch_ai(cfg, secrets, state)
                    ok = push_json(device, "/api/ai", payload) and ok
                    for name, p in payload.get("providers", {}).items():
                        emit(f"   {name}: 余额={p.get('balance')} 今日={p.get('today_cost')} "
                             f"5h={p.get('interval_remaining_pct')} 周={p.get('weekly_remaining_pct')}")
                except Exception as exc:  # noqa: BLE001
                    emit(f"[ai] 取数异常: {exc}")
                    ok = False
                save_json(state_path, state)

            if not args.no_quote:
                quote = fetch_quote()
                emit(f"   鸡汤: {quote}")
                ok = push_text(device, "/api/quote", quote) and ok

            # ---- Hermes 板块（独立接口，不覆盖 AI 屏）----
            if do_hermes:
                try:
                    payload = fetch_hermes(cfg, args.hermes_cli)
                    ok = push_json(device, "/api/hermes", payload) and ok
                    emit(f"   hermes: 会话={payload.get('sessions')} "
                         f"Token={payload.get('tokens')} 模型={payload.get('model')}")
                except Exception as exc:  # noqa: BLE001
                    emit(f"[hermes] 取数异常: {exc}")

            # ---- WorkBuddy 板块（独立接口，不覆盖 AI 屏）----
            if do_workbuddy:
                try:
                    payload = fetch_workbuddy(cfg)
                    ok = push_json(device, "/api/workbuddy", payload) and ok
                    emit(f"   workbuddy: 模型={payload.get('model')} "
                         f"任务={payload.get('task')} 会话={payload.get('sessions')} "
                         f"待办={payload.get('todo')} 进行={payload.get('in_progress')} "
                         f"完成={payload.get('done')} Token={payload.get('tokens_today')}")
                except Exception as exc:  # noqa: BLE001
                    emit(f"[workbuddy] 取数异常: {exc}")

            rc = 0 if ok else 1
            # 连续失败计数（用于触发设备重新发现）
            fail_streak = 0 if ok else fail_streak + 1
            if fail_streak == 1 and args.loop > 0:
                emit("[push] 本轮推送未全部成功，将继续重试 ...")
            if args.loop <= 0:
                break
            # 分段 sleep，让 Ctrl+C 更快响应（最长 1 秒一段）
            slept = 0.0
            while slept < args.loop:
                time.sleep(min(1.0, args.loop - slept))
                slept += 1.0
    except KeyboardInterrupt:
        # Ctrl+C 中断常驻推送：日志已即时落盘，直接退出
        emit("[done] 已停止推送（Ctrl+C）")
        return 130

    emit("[done] 推送完成" if rc == 0 else "[done] 推送失败（见上方日志）")

    # 单次模式：控制台会随进程退出而闪退 → 交互式终端下等一个回车再关
    if args.loop <= 0 and not args.no_pause:
        try:
            if sys.stdin is not None and sys.stdin.isatty():
                input("按回车键关闭窗口… ")
        except Exception:  # noqa: BLE001
            pass
    return rc


if __name__ == "__main__":
    sys.exit(main())
