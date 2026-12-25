# -*- coding: utf-8 -*-
"""K10 歌词服务 —— 单文件 exe 的入口（前台常驻 / 后台守护 / 停止 / 状态）。

★★★ 为什么是这个文件 ★★★
  用户要求：「仿照 K10PushQuoteAI.exe 把推送歌词做成单 EXE，
             可以放在任何文件夹执行」。

  → 所以 exe 必须：
     ① 不依赖相邻文件（配置、日志、ffmpeg 全部走 %APPDATA% / %LOCALAPPDATA%）
     ② 双击即用（前台常驻，日志实时可见）
     ③ 关闭即停（关窗口 / Ctrl+C → 停止推送，设备端同步停止滚屏）
     ④ 能停（--stop）、能查（--status）

★★★ 双击行为（2026-12-22 重大调整）★★★
  原来双击 = 拉起【脱离控制台】的后台服务 + 独立守护进程，主进程立刻退出
  → 用户「关掉」的只是那个一闪而过的启动器，真正的服务还在后台跑
  → 表现就是用户投诉的：「我手动关闭了EXE，为何还在推送歌词？」

  现在双击 = 【前台常驻】：
    · 窗口一直开着，日志实时打在控制台（能看见在推哪首歌）
    · 关掉窗口 / Ctrl+C → 立刻停止推送
      （走清理链：停 ffmpeg → 推 st:m 让设备停止滚屏 → 删锁文件）
    · 设备地址自动发现（UDP 广播 / mDNS / 网段扫描）
      → 发给任何人、任何网络，双击就能用
    · 服务自身崩溃时在【本进程内】自愈重启；
      但用户一旦关闭/中断，绝不重启（这正是「关闭就退出」的关键）

用法：
  K10Lyrics.exe                  # 双击 = 前台常驻（推荐，关闭即停）
  K10Lyrics.exe --start          # 后台常驻 + 守护进程（无人值守/开机自启）
  K10Lyrics.exe --foreground     # 同默认（前台）
  K10Lyrics.exe --stop           # 停止所有实例
  K10Lyrics.exe --status         # 查看运行状态
  K10Lyrics.exe --device 192.168.1.101 --lag 15
"""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

import k10_runtime as RT  # noqa: E402


# ---------------------------------------------------------------- 路径
def _say(msg: str) -> None:
    """安全打印（Windows 控制台默认 GBK，输出非 ASCII 符号会抛 UnicodeEncodeError）。

    ★ 2026-12-22 踩过：print("⚠ ...") → UnicodeEncodeError
      → 启动器自己崩掉 → 用户看到「双击没反应」，
        而且是【启动器崩溃】不是【服务崩溃】，极难定位。
    → 统一走这里：非 ASCII 字符替换成 ASCII 标记。
    """
    try:
        print(msg)
    except UnicodeEncodeError:
        safe = "".join(ch if ord(ch) < 128 else "?" for ch in msg)
        try:
            print(safe)
        except Exception:
            pass


def _log_path() -> Path:
    """服务日志（固定在可写工作目录，与 exe 位置无关）。"""
    return RT.app_dir() / "lyric_service.log"


def _lock_path() -> Path:
    return RT.app_dir() / ".k10_lyric_service.lock"


def _err_path() -> Path:
    return RT.app_dir() / "lyric_service.err.log"


def _watchdog_lock_path() -> Path:
    return RT.app_dir() / ".k10_lyric_watchdog.lock"


def _write_watchdog_pids(pids: list[int]) -> None:
    """把守护进程的 PID 写进锁文件。

    ★★★ 只记【守护进程本体】，绝不记整条祖先链 ★★★
      祖先链里可能有 IDE / 资源管理器 / cmd / bash 等【用户的其他进程】，
      一旦把它们写进锁文件，--stop 就会 taskkill 掉它们
      → 误杀 IDE 会话、甚至杀掉用户的命令行窗口。
      → 绝对不能这么做。
      冻结版 onefile 的 bootloader 父进程由「--watchdog 命令行过滤」
      排除（见 _service_pids / _find_other_instances），无需进锁文件。

    ★ 锁文件格式：逗号分隔的 PID 列表，第一个是守护进程本体 ★
    """
    try:
        me = os.getpid()
        ordered = [me] + [p for p in pids if p > 0 and p != me]
        if not ordered:
            return
        _watchdog_lock_path().write_text(",".join(str(p) for p in ordered),
                                         encoding="utf-8")
    except Exception:
        pass


def _watchdog_pids() -> list[int]:
    """读出锁文件里记录的守护进程 PID 列表。"""
    try:
        txt = _watchdog_lock_path().read_text(encoding="utf-8").strip()
        out: list[int] = []
        for part in txt.split(","):
            part = part.strip()
            if part.isdigit():
                out.append(int(part))
        return out
    except Exception:
        return []


# ★★★ Windows Job Object 脱离标志 ★★★
#   0x01000000 = CREATE_BREAKAWAY_FROM_JOB
#   背景（2026-12-22 实测）：服务若由 IDE/CodeBuddy 会话里启动，
#   会【继承 IDE 的 Job Object】；IDE 会话结束或清理时 Job 关闭，
#   系统会把 Job 内所有进程一起杀掉 —— 表现为：
#     · 服务进程与 ffmpeg 同时消失
#     · 没有 Python traceback、err.log 为 0 字节
#     · 事件日志无 Application Error(1000) / Application Hang(1002)
#     · 锁文件残留（内容是已被杀死的 PID）
#   → 后台启动时加这个标志，服务就不再属于 IDE 的 Job，
#     IDE 会话结束也不影响它。
#   ★ 若父进程所在 Job 未开启 BREAKAWAY_OK，CreateProcess 会直接
#     失败（ERROR_ACCESS_DENIED）→ 必须带回退逻辑。
CREATE_BREAKAWAY_FROM_JOB = 0x01000000


# ---------------------------------------------------------------- PID 工具
def _pid_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    if os.name != "nt":
        try:
            os.kill(pid, 0)
            return True
        except Exception:
            return False
    try:
        import ctypes
        k32 = ctypes.windll.kernel32
        h = k32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
        if not h:
            return False
        code = ctypes.c_ulong()
        k32.GetExitCodeProcess(h, ctypes.byref(code))
        k32.CloseHandle(h)
        return code.value == 259          # STILL_ACTIVE
    except Exception:
        return True                      # 判断不了 → 保守当活着


def _read_pid() -> int:
    try:
        return int(_lock_path().read_text(encoding="utf-8").strip() or 0)
    except Exception:
        return 0


def _self_and_parent_pids() -> set[int]:
    """返回【自己和整条祖先链】的 PID 集合。

    ★★★ 2026-12-22 关键修复：排除【整条祖先链】★★★
      起因：启动器（exe 双击的那个进程）会【等子进程就绪】才返回，
            而服务是启动器的【孙进程】（中间还隔着一层 bootloader）。
            → 服务扫进程表时把【祖先进程（启动器）】当成了「另一个实例」
            → 打印「检测到其他实例在运行 [启动器pid] → 本进程退出」
            → rc=2，服务【永远起不来】。
            （实测：11:07 启动直接 rc=2，日志里根本没有实例在跑）
      → 只排除父进程不够，必须沿 ParentProcessId 一路往上排除到底。
      → 复用 k10_stream_lyrics._ancestor_pids，保证两边逻辑一致。
    """
    try:
        sys.path.insert(0, str(HERE))
        import k10_stream_lyrics as SL
        return SL._ancestor_pids()
    except Exception:
        pass
    return {os.getpid()}


def _service_pids() -> list[int]:
    """扫进程表找所有歌词服务实例。

    ★ 匹配条件（和 k10_stream_lyrics._find_other_instances 保持一致）★
      源码模式：python.exe 且命令行含 k10_stream_lyrics
      exe 模式：进程名 K10Lyrics.exe

    ★ 为什么不用「只匹配命令行」★
      查询用的 powershell 进程自己的命令行里就含有搜索关键词
      → 会把自己当成「另一个实例」→ 假报警。

    ★ 为什么要排除父进程 ★
      PyInstaller onefile = bootloader 父进程 + Python 子进程，
      两个进程名都叫 K10Lyrics.exe → 必须把父进程排除掉。

    ★ 为什么要排除守护进程 ★
      守护进程（--watchdog）也叫 K10Lyrics.exe → 会被本函数当成「服务实例」。
      → 排除掉，否则：
        · start_background 每次都把它停掉再重启（无意义的抖动）
        · stop_service 语义混乱
      守护进程单独用 _watchdog_lock_path() 里的 PID 跟踪。

    ★ 性能 ★
      用 WQL -Filter 让服务端过滤，避免全表扫。
    """
    flt = ("(Name='python.exe' AND CommandLine LIKE '%k10_stream_lyrics%') "
           "OR Name='K10Lyrics.exe'")
    skip = _self_and_parent_pids()
    # ★ 排除守护进程（它不是「服务实例」，含其 bootloader 父进程）
    skip.update(_watchdog_pids())
    out: list[int] = []
    try:
        # ★ 同时输出命令行，用于排除【守护进程】（--watchdog）
        ps = ("Get-CimInstance Win32_Process -Filter \"" + flt + "\" | "
              "ForEach-Object { \"$($_.ProcessId)|$($_.CommandLine)\" }")
        r = subprocess.run(["powershell", "-NoProfile", "-Command", ps],
                           capture_output=True, timeout=30, text=True,
                           errors="replace")
        for line in (r.stdout or "").splitlines():
            line = line.strip()
            if not line:
                continue
            pid_s, _, cmd = line.partition("|")
            pid_s = pid_s.strip()
            if "--watchdog" in (cmd or ""):
                continue          # ★ 守护进程不计入服务实例
            if "--reaper" in (cmd or "") or "--reaper-launch" in (cmd or ""):
                continue          # ★ 收尾哨兵 / 中转进程不计入服务实例
            if pid_s.isdigit():
                pid = int(pid_s)
                if pid and pid not in skip:
                    out.append(pid)
    except Exception:
        pass
    return sorted(set(out))


def _watchdog_pid() -> int:
    pids = _watchdog_pids()
    return pids[0] if pids else 0


# ---------------------------------------------------------------- 收尾哨兵
# ★★★ 2026-12-22：解决「点了 X，但设备还在滚歌词」★★★
#   实测（13:12）：用 WM_CLOSE 关掉 exe 的控制台窗口后 ——
#     · K10Lyrics.exe / ffmpeg 进程确实全没了 ✔
#     · 但设备端 valid 仍然是 true、歌词还在滚 ✘
#   根因：PyInstaller onefile = bootloader 父进程 + Python 子进程。
#         关闭控制台窗口时，系统先终止【父进程】(bootloader)，
#         它连带把子进程【强杀】→ 子进程根本没有机会跑 finally 清理链
#         → 没推 st:m → 设备只能等 LYRIC_FRESH_MS(10分钟) 才自动过期。
#   （注：子进程自己注册的 CTRL_CLOSE_EVENT 处理器也来不及生效，
#         因为 bootloader 父进程比子进程先死。）
#
#   解决：前台模式额外拉起一个【脱离控制台】的哨兵进程（--reaper）：
#         · 它每 1 秒检查父进程（前台 exe 的 Python 子进程）是否还活着
#         · 父进程一消失 → 它负责：
#             ① 杀残留的 ffmpeg
#             ② 推 st:m 让设备立刻停止滚屏
#             ③ 删单实例锁
#             ④ 自己退出
#         · 它用 DETACHED_PROCESS 启动 → 不依附控制台 → 窗口关掉它照活
#
#   ★ 它【不会】把服务重新拉起来 ★
#     这是它与 --watchdog 的本质区别：
#       watchdog = 服务死了就重启（与「关闭即退出」冲突）
#       reaper   = 父进程死了就【收尾】（不重启）→ 符合用户诉求
def _reaper_loop(parent_pid: int, device_ip: str) -> int:
    """收尾哨兵：父进程消失 → 清场（杀 ffmpeg / 清设备歌词 / 删锁）。"""
    # ★ 忽略 Ctrl+C ★
    #   源码模式下哨兵是服务的子进程，若与前台服务同在一个进程组，
    #   用户 Ctrl+C 时哨兵也会收到 SIGINT → 提前死掉 → 收尾失效。
    #   → 显式忽略 SIGINT（哨兵只认「父进程消失」这一个信号）。
    try:
        import signal
        signal.signal(signal.SIGINT, signal.SIG_IGN)
    except Exception:
        pass
    logf = RT.app_dir() / "reaper.log"

    def _rlog(msg: str) -> None:
        try:
            with open(logf, "a", encoding="utf-8") as f:
                f.write(f"[{time.strftime('%H:%M:%S')}] {msg}\n")
        except Exception:
            pass

    _rlog(f"收尾哨兵启动 pid={os.getpid()} 监视 parent={parent_pid} "
          f"device={device_ip or '(未知,收尾时再取)'}")
    try:
        _reaper_pid_file().write_text(str(os.getpid()), encoding="utf-8")
    except Exception:
        pass
    while True:
        # ★ 0.3 秒轮询 ★
        #   点 X / 任务管理器结束后，前台进程会立刻消失 → 哨兵尽快接手。
        #   ★ 只用「父进程 PID 存活」作为唯一判据 ★
        #     曾试过「心跳超时兜底」，但主循环里的识曲 / 推歌词 / 拉流是
        #     同步 HTTP 调用，可能阻塞十几秒不刷新心跳 → 哨兵误判服务已死，
        #     提前推 st:m 清屏并杀掉运行中的 ffmpeg（实测 14:56:36 踩坑）。
        #     PID 存活由内核维护，进程死了立刻可见，不需要心跳代替。
        time.sleep(0.3)
        if _pid_alive(parent_pid):
            continue
        _rlog(f"★ 父进程 {parent_pid} 已退出 → 开始收尾")
        break

    # ★ 归属判断：单实例锁现在归谁？★
    #   · 锁里的 PID 已死 / 就是我们监视的父进程 → 这个实例确实没了 → 收尾
    #   · 锁里的 PID 还活着（另一个实例接管了）→ 不能动它的歌词和 ffmpeg
    lock_pid = 0
    try:
        lock_pid = _read_pid()
    except Exception:
        pass
    lock_owner_alive = bool(lock_pid) and lock_pid != parent_pid \
        and _pid_alive(lock_pid)
    if lock_owner_alive:
        _rlog(f"! 单实例锁已被活进程 {lock_pid} 接管 → 不做清场（避免误伤新实例）")
        return 0

    # ① 杀残留 ffmpeg（★ 一次 PowerShell 查询搞定，省几秒 ★）
    #    ★ 用 ParentProcessId 精确定位 ★
    #      ffmpeg 是「前台服务进程」直接拉起的子进程 → 其 ParentProcessId
    #      就是我们监视的 parent_pid。父进程死了之后，Windows 不会改写
    #      这个字段 → 仍然能精确找到「属于这个实例」的 ffmpeg。
    #      兜底：父进程已死的孤儿电台流 ffmpeg。
    #    ★ 绝不无差别按 m3u8 关键词杀 ★
    #      若用户已经重新双击了一个新实例，它的 ffmpeg 特征完全一样
    #      → 只杀「父进程 == parent_pid」或「父进程已死」的。
    try:
        ps = ("Get-CimInstance Win32_Process -Filter \"Name='ffmpeg.exe'\" | "
              "ForEach-Object { \"$($_.ProcessId)|$($_.ParentProcessId)|"
              "$($_.CommandLine)\" }")
        r = subprocess.run(["powershell", "-NoProfile", "-Command", ps],
                           capture_output=True, timeout=20, text=True,
                           errors="replace")
        for line in (r.stdout or "").splitlines():
            line = line.strip()
            if not line:
                continue
            parts = line.split("|", 2)
            if len(parts) < 3:
                continue
            pid_s, ppid_s, cmd = parts
            if not (pid_s.strip().isdigit()
                    and ppid_s.strip().isdigit()):
                continue
            ppid = int(ppid_s.strip())
            if ppid == parent_pid:
                pass              # 确定属于本实例
            elif _pid_alive(ppid):
                continue          # 父进程还活着 → 属于某个活实例 → 不动
            elif not ("m3u8" in cmd or "qtfm.cn" in cmd or "cnr.cn" in cmd
                      or "xmcdn.com" in cmd):
                continue          # 不是电台流 → 不动
            subprocess.run(["taskkill", "/PID", pid_s.strip(), "/F"],
                           capture_output=True, timeout=10)
            _rlog(f"已结束残留 ffmpeg pid={pid_s.strip()}")
    except Exception as exc:
        _rlog(f"杀 ffmpeg 失败: {type(exc).__name__}")

    # ② 推 st:m 让设备立刻停止滚屏
    #    ★ 设备地址优先用「运行时探测到的」★
    #      服务解析出的真实地址可能与默认值不同（DHCP 变动），
    #      所以优先读服务写下的状态文件，读不到再自己探测一次。
    ip = device_ip
    if not ip:
        ip = _read_device_ip_file()
    if not ip:
        ip = _probe_any_device()
    if ip:
        try:
            import json as _json
            import urllib.request as _u
            body = _json.dumps({"st": "m"}).encode("utf-8")
            req = _u.Request(f"http://{ip}/api/lyrics", data=body,
                              headers={"Content-Type":
                                       "application/json; charset=utf-8"})
            opener = _u.build_opener(_u.ProxyHandler({}))
            with opener.open(req, timeout=5) as resp:
                resp.read()
            _rlog(f"已通知设备清空歌词 ({ip})")
        except Exception as exc:
            _rlog(f"通知设备失败: {type(exc).__name__}: {exc}")
    else:
        _rlog("! 未找到设备地址 → 无法通知清屏（设备歌词将靠 10 分钟过期）")
    # ③ 删单实例锁（只删指向死进程的）
    try:
        lp = _lock_path()
        if lp.exists():
            old = _read_pid()
            if old and not _pid_alive(old):
                lp.unlink()
                _rlog("已删除单实例锁")
    except Exception:
        pass
    _rlog("收尾完成")
    return 0


def _read_device_ip_file() -> str:
    """读服务写下的「当前设备地址」状态文件。"""
    try:
        p = RT.app_dir() / "device_ip.txt"
        if p.exists():
            v = p.read_text(encoding="utf-8", errors="replace").strip()
            if v:
                return v
    except Exception:
        pass
    return ""


def _read_heartbeat() -> "tuple[int, float] | None":
    """读服务写下的存活心跳 (pid, unix_time)。"""
    try:
        p = RT.app_dir() / "heartbeat.txt"
        if not p.exists():
            return None
        parts = p.read_text(encoding="utf-8", errors="replace").split()
        if len(parts) >= 2:
            return int(parts[0]), float(parts[1])
    except Exception:
        pass
    return None


def _probe_any_device() -> str:
    """哨兵自己探一次设备（服务没来得及写状态文件时的兜底）。"""
    cands = ["k10.local", "192.168.1.100", "192.168.1.101",
             "192.168.1.102", "192.168.1.106"]
    for host in cands:
        try:
            import urllib.request as _u
            op = _u.build_opener(_u.ProxyHandler({}))
            with op.open(f"http://{host}/api/health", timeout=3) as r:
                if r.status == 200:
                    return host
        except Exception:
            continue
    return ""


def _guard_exe() -> Path:
    """返回【哨兵专用 exe 副本】的路径（进程名与前台 exe 不同）。

    ★★★ 2026-12-22 用户实测暴露的关键缺陷 ★★★
      用户把exe放桌面、双击推送、然后「手动关闭EXE」→ 歌词残留仍在屏幕上。
      实测 reaper.log：哨兵确实拉起了，但父进程死后【没有任何收尾日志】，
      哨兵自己也一起消失了。
      根因：哨兵是用 sys.executable 起的 → 进程名同样是 K10Lyrics.exe
      → 用户用【任务管理器结束任务】或 taskkill /IM K10Lyrics.exe /F 时，
      所有同名进程被一起杀掉，哨兵还没来得及推 st:m 就阵亡了。

    → 解决：首次启动时把 exe 复制一份到 %LOCALAPPDATA%\\K10Lyrics\\runtime\\
      K10LyricsGuard.exe，哨兵用这个【不同进程名】的副本运行。
      这样按名字批量结束 K10Lyrics.exe 时，哨兵不会被误杀。
      ★ 只在 exe 版本变化时复制一次（131MB），平时直接复用。
      ★ 哨兵进程名不是 K10Lyrics.exe，也不会被服务实例扫描误判。
    """
    main = Path(sys.executable)
    guard = RT.app_dir() / "K10LyricsGuard.exe"
    try:
        ms = main.stat()
        if guard.exists():
            gs = guard.stat()
            if gs.st_size == ms.st_size and gs.st_mtime >= ms.st_mtime:
                return guard
        import shutil
        tmp = guard.with_name("K10LyricsGuard.tmp")
        shutil.copy2(main, tmp)
        os.replace(tmp, guard)
        return guard
    except Exception:
        return guard if guard.exists() else main


def _reaper_pid_file() -> Path:
    return RT.app_dir() / ".k10_reaper.pid"


def _spawn_reaper(parent_pid: int, device_ip: str) -> int:
    """启动收尾哨兵（独立进程名 + 脱离控制台 + 脱离进程树 + 脱离 Job）。

    ★ 双重脱离 ★
      第 1 层：前台进程 → 启动短命的「中转进程」（--reaper-launch）
      第 2 层：中转进程 → 启动真正哨兵（--reaper）后立刻 os._exit(0)
      → 哨兵的 ParentProcessId 指向一个【已退出的中转进程】，
        任务管理器「结束进程树」也无法把它归到 K10Lyrics.exe 名下。

    返回中转进程 PID（哨兵自己的 PID 写在 .k10_reaper.pid）。
    """
    if RT.is_frozen():
        guard = _guard_exe()
        cmd = [str(guard), "--reaper-launch", str(parent_pid), device_ip]
    else:
        cmd = [sys.executable, str(HERE / "k10_lyric_main.py"),
               "--reaper-launch", str(parent_pid), device_ip]
    flags = (subprocess.CREATE_NEW_PROCESS_GROUP
             | subprocess.CREATE_NO_WINDOW)
    env = dict(os.environ)
    for k in list(env):
        if k.startswith("_PYI") or k.startswith("_MEIPASS"):
            env.pop(k, None)
    try:
        with open(os.devnull, "rb") as dn:
            try:
                p = subprocess.Popen(cmd, stdin=dn, stdout=dn, stderr=dn,
                                     env=env,
                                     creationflags=(flags
                                                    | CREATE_BREAKAWAY_FROM_JOB),
                                     close_fds=True)
            except OSError:
                p = subprocess.Popen(cmd, stdin=dn, stdout=dn, stderr=dn,
                                     env=env, creationflags=flags,
                                     close_fds=True)
        _say(f"收尾哨兵已启动 (pid={p.pid})")
        return p.pid
    except Exception as exc:
        _say(f"收尾哨兵启动失败（不影响推送）: {type(exc).__name__}: {exc}")
        return 0


def _reaper_launch(parent_pid: int, device_ip: str) -> int:
    """中转进程：拉起真正哨兵后立刻退出，使哨兵脱离进程树。"""
    guard = Path(sys.executable) if RT.is_frozen() else (
        HERE / "k10_lyric_main.py")
    cmd = [str(guard), "--reaper", str(parent_pid), device_ip]
    if not RT.is_frozen():
        cmd = [sys.executable, str(guard), "--reaper",
               str(parent_pid), device_ip]
    flags = (subprocess.DETACHED_PROCESS
             | subprocess.CREATE_NEW_PROCESS_GROUP
             | subprocess.CREATE_NO_WINDOW)
    env = dict(os.environ)
    for k in list(env):
        if k.startswith("_PYI") or k.startswith("_MEIPASS"):
            env.pop(k, None)
    try:
        with open(os.devnull, "rb") as dn:
            try:
                p = subprocess.Popen(
                    cmd, stdin=dn, stdout=dn, stderr=dn, env=env,
                    creationflags=(flags | CREATE_BREAKAWAY_FROM_JOB),
                    close_fds=True)
            except OSError:
                p = subprocess.Popen(cmd, stdin=dn, stdout=dn, stderr=dn,
                                     env=env, creationflags=flags,
                                     close_fds=True)
        try:
            _reaper_pid_file().write_text(str(p.pid), encoding="utf-8")
        except Exception:
            pass
    except Exception:
        pass
    # ★ 立刻退出 → 哨兵被 Windows 挂到已死的中转进程下，脱离进程树 ★
    try:
        os._exit(0)
    except Exception:
        pass
    return 0


def _stop_reaper(pid: int) -> None:
    """前台【优雅退出】时收掉哨兵（避免它重复做一次收尾）。"""
    pids = []
    try:
        v = int(_reaper_pid_file().read_text(encoding="utf-8").strip() or 0)
        if v:
            pids.append(v)
    except Exception:
        pass
    if pid:
        pids.append(pid)
    for p in set(pids):
        if not p or not _pid_alive(p):
            continue
        try:
            # /T = 连子进程一起结束（冻结版哨兵 = bootloader 父 + python 子）
            subprocess.run(["taskkill", "/PID", str(p), "/T", "/F"],
                           capture_output=True, timeout=10)
        except Exception:
            pass
    try:
        _reaper_pid_file().unlink()
    except Exception:
        pass


# ---------------------------------------------------------------- spawn 自检
def spawn_test(url: str = "") -> int:
    """在【当前 exe 进程上下文】里直接起 ffmpeg，连续 N 次，报告 rc。

    ★ 用途 ★
      定位「后台模式 rc=5、前台模式正常」的差异。
      在 exe 内部测，就能区分是「exe 进程上下文的问题」
      还是「父进程是 exe（而不是普通 python）的问题」。
    """
    import time
    url = url or "http://ls-hw.qtfm.cn/live/4915/64k.m3u8"
    # 延迟导入，避免顶层 import 时就触发 ffmpeg 解析
    sys.path.insert(0, str(HERE))
    import k10_stream_lyrics as SL
    ff = SL.FFMPEG
    _say(f"[spawntest] ffmpeg = {ff}")
    _say(f"[spawntest] exists = {Path(ff).exists() if ff != 'ffmpeg' else 'n/a'}")
    _say(f"[spawntest] pid = {os.getpid()}  ppid = {os.getppid()}")
    # ★ 复刻 StreamReader.start 的完整参数（这是与朴素 spawn 的关键差异）
    _env = SL._no_proxy_env()
    _cflags = 0
    if os.name == "nt":
        _cflags = (subprocess.CREATE_NEW_PROCESS_GROUP
                   | subprocess.CREATE_NO_WINDOW)
    variants = [
        ("A 裸 spawn（无设备访问、无线程）", "none"),
        ("B 先读设备 HTTP 再 spawn", "device"),
        ("C 起两个读管道线程后再 spawn", "threads"),
    ]
    for label, kind in variants:
        _say(f"\n--- variant {label} ---")
        # 前置动作
        if kind == "device":
            try:
                import urllib.request
                op = urllib.request.build_opener(
                    urllib.request.ProxyHandler({}))
                op.open("http://k10.local/api/current", timeout=8).read()
                op.open("http://k10.local/api/health", timeout=8).read()
                _say("   (device http read)")
            except Exception as exc:
                _say(f"   (device read failed: {exc})")
        for i in range(3):
            t0 = time.time()
            cmd = [ff, "-y", "-loglevel", "verbose", "-live_start_index", "-1",
                   "-i", url, "-ar", "8000", "-ac", "1", "-f", "s16le", "pipe:1"]
            try:
                p = subprocess.Popen(cmd, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE,
                                     stdin=subprocess.DEVNULL,
                                     env=_env, bufsize=0,
                                     creationflags=_cflags)
                if kind == "threads":
                    # 复刻 StreamReader：两个线程读 stdout / stderr
                    import threading
                    def _rd(stream, sink):
                        try:
                            while True:
                                b = stream.read(4096)
                                if not b:
                                    break
                                sink.append(b)
                        except Exception:
                            pass
                    _b1, _b2 = [], []
                    threading.Thread(target=_rd,
                                     args=(p.stdout, _b1), daemon=True).start()
                    threading.Thread(target=_rd,
                                     args=(p.stderr, _b2), daemon=True).start()
                    time.sleep(8)
                    p.kill()
                    p.wait(timeout=10)
                    rc = "OK(线程模式)"
                    out = b"".join(_b1)
                    err = b"".join(_b2)
                else:
                    out, err = p.communicate(timeout=12)
                    rc = p.returncode
            except subprocess.TimeoutExpired:
                p.kill()
                out, err = p.communicate()
                rc = "OK(运行中)"
            except Exception as exc:
                rc = f"EXC:{type(exc).__name__}"
                out, err = b"", b""
            _say(f"  #{i+1} rc={rc} life={time.time()-t0:.2f}s "
                  f"out={len(out)}B err={len(err)}B")
            if rc == 5:
                _say("    !!! rc=5 ERROR_ACCESS_DENIED")
            time.sleep(0.5)
    return 0


# ---------------------------------------------------------------- 前台运行
def run_foreground(argv: list[str]) -> int:
    """真正跑服务（前台，日志打控制台）。"""
    import k10_stream_lyrics as SL
    return SL.main()


# ---------------------------------------------------------------- 控制台事件
# ★★★ 2026-12-22：让「关掉黑窗口」也能真正停止推送 ★★★
#   用户原话：「要像 K10PushQuoteAI.exe 一样，双击就能运行并推送歌词，
#             关闭就退出推送歌词」。
#   难点：Windows 点控制台窗口的 X → 系统发 CTRL_CLOSE_EVENT 给进程
#         → Python 默认【不处理】这个事件 → 进程被系统直接干掉
#         → finally 不执行 → ffmpeg 残留 + 设备端还在滚屏。
#   解决：用 ctypes 调 kernel32.SetConsoleCtrlHandler 注册自己的处理器，
#         在事件到来时：
#           ① 置位服务的停止事件（主循环 0.5s 内退出）
#           ② 直接杀掉本进程起的 ffmpeg（按「父进程 = 本进程」筛）
#           ③ 推 st:m 让设备立刻停止显示歌词
#           ④ 删单实例锁文件
#           ⑤ os._exit(0) 结束进程（避免事件处理线程里再走一遍逻辑）
#   ★ 必须【极快】返回：Windows 给控制台关闭事件的处理窗口只有几秒，
#     超时系统会直接 TerminateProcess。所以推 st:m 用短超时（不重试）。
_CTRL_CLOSE_EVENT = 0x0002
_CTRL_C_EVENT = 0x0000


def _install_console_handler() -> None:
    """注册 Windows 控制台关闭事件处理器（Ctrl+C / 点 X）。"""
    if os.name != "nt":
        return
    try:
        import ctypes
        from ctypes import wintypes

        # ★ 避免与已安装的处理器互相干扰：先清掉自己之前装的
        kernel32 = ctypes.windll.kernel32
        HANDLER_ROUTINE = ctypes.WINFUNCTYPE(
            wintypes.BOOL, wintypes.DWORD)

        def _handler(event: int) -> bool:
            # ★ 只接管 CTRL_CLOSE_EVENT（用户点控制台窗口的 X）★★
            #   CTRL_C_EVENT 绝对不能在这里拦截：
            #     Python 的 signal 模块自己也注册了控制台处理器，
            #     用来把 Ctrl+C 转成 KeyboardInterrupt；
            #     我们后注册 → 先被调用 → 一旦返回 True，
            #     Python 的处理器就不会再跑 → Ctrl+C 变成「没反应」。
            #   → Ctrl+C 交给 Python 原生路径：
            #     KeyboardInterrupt → run() 的 finally → 推 st:m 清屏。
            #   → 只有「点 X」这种 Python 不管的情况才由我们兜底。
            if event != _CTRL_CLOSE_EVENT:
                return False
            try:
                _console_shutdown(event)
            except Exception:
                pass
            return True

        cb = HANDLER_ROUTINE(_handler)
        # ★ 必须保留引用，否则 ctypes 回调被 GC → 系统调用非法地址 → 崩溃
        _CONSOLE_HANDLER_REF.append(cb)
        kernel32.SetConsoleCtrlHandler(cb, True)
    except Exception:
        pass


_CONSOLE_HANDLER_REF: list = []


def _console_shutdown(event: int) -> None:
    """控制台关闭时的紧急清理（必须在几秒内完成）。

    ★ 时限很紧 ★
      Windows 关闭控制台窗口时，只给进程约 5 秒处理 CTRL_CLOSE_EVENT，
      超时就直接 TerminateProcess → 我们的清理链会被打断。
      → 所以顺序是「先做最关键的（停 ffmpeg + 通知设备停止滚屏），
        再做次要的（删锁文件）」，每一步都设了短超时。
    """
    reason = "关闭控制台窗口" if event == _CTRL_CLOSE_EVENT else "Ctrl+C"
    try:
        print(f"\n[{reason}] 正在停止歌词推送...", flush=True)
    except Exception:
        pass
    SL = None
    try:
        import k10_stream_lyrics as SL   # noqa: N806
    except Exception:
        SL = None
    # ① 停 ffmpeg + 置位停止事件
    #    ★ 用【精确 PID】而不是扫进程表：
    #      PowerShell 全表查要 1 秒以上，而控制台关闭只给约 5 秒，
    #      预算很紧 → 直接从活动 StreamReader 拿 ffmpeg 的 PID 精确杀掉。
    try:
        if SL is not None:
            st = getattr(SL, "_ACTIVE_STREAM", None)
            proc = getattr(st, "proc", None) if st is not None else None
            pid = getattr(proc, "pid", None) if proc is not None else None
            if pid:
                subprocess.run(["taskkill", "/PID", str(pid), "/F"],
                               capture_output=True, timeout=3)
    except Exception:
        pass
    try:
        if SL is not None:
            SL.request_stop(reason)
    except Exception:
        pass
    # ② 推 st:m 让设备立刻停止滚屏（★ 最重要：否则设备还能显示 10 分钟）
    try:
        ip = ""
        if SL is not None:
            ip = getattr(SL, "_device_addr", {}).get("ip") or ""
        if ip:
            import json as _json
            import urllib.request as _u
            body = _json.dumps({"st": "m"}).encode("utf-8")
            req = _u.Request(f"http://{ip}/api/lyrics", data=body,
                              headers={"Content-Type":
                                       "application/json; charset=utf-8"})
            opener = getattr(SL, "_opener", None)
            if opener is None:
                opener = _u.build_opener(_u.ProxyHandler({}))
            with opener.open(req, timeout=1.5) as r:
                r.read()
    except Exception:
        pass
    # ③ 删单实例锁
    try:
        lp = _lock_path()
        if lp.exists():
            lp.unlink()
    except Exception:
        pass
    try:
        print(f"[{reason}] 歌词推送已停止。", flush=True)
    except Exception:
        pass
    # ④ 结束进程
    try:
        os._exit(0)
    except Exception:
        pass


def _kill_own_ffmpeg() -> None:
    """只杀【本进程作为父进程】的 ffmpeg（绝不误伤别人的 ffmpeg）。"""
    try:
        me = os.getpid()
        ps = ("Get-CimInstance Win32_Process -Filter \"Name='ffmpeg.exe'\" | "
              "ForEach-Object { if ($_.ParentProcessId -eq " + str(me) + ") "
              "{ $_.ProcessId } }")
        r = subprocess.run(["powershell", "-NoProfile", "-Command", ps],
                           capture_output=True, timeout=8, text=True,
                           errors="replace")
        for line in (r.stdout or "").splitlines():
            line = line.strip()
            if line.isdigit():
                subprocess.run(["taskkill", "/PID", line, "/F"],
                               capture_output=True, timeout=8)
    except Exception:
        pass


# ---------------------------------------------------------------- 后台启动
def _ensure_poll(rest: list[str]) -> list[str]:
    """默认开启【切台跟随】。

    ★★ 2026-12-22：默认开启 ★★
      根因：设备切台后 PC 端仍拉旧台 → 识出的歌和设备在放的歌不是同一首
           → 用户看到的「词曲不是一首歌」。
      实测（10:34）：设备已在第 4 台（80后音悦台），PC 还在拉第 2 台
           （年代音乐），因为 --poll 默认关闭。
      轮询用的是 /api/current（仅 82 字节），不会挤占设备 loopTask，
      设备端零改动。需要临时关闭时用 --nopoll。
    """
    if "--poll" not in rest and "--nopoll" not in rest:
        rest = rest + ["--poll"]
    return [a for a in rest if a != "--nopoll"]


def _spawn_service(extra_args: list[str]) -> tuple[subprocess.Popen, Path, Path]:
    """真正把服务进程拉起来。返回 (proc, 日志路径, 错误日志路径)。

    ★ 2026-12-22：抽出独立函数，供【启动器】与【守护进程】共用，
      保证守护重启服务时的启动方式与首次启动完全一致。
    """
    if RT.is_frozen():
        cmd = [sys.executable, "--foreground"] + extra_args
    else:
        cmd = [sys.executable, str(HERE / "k10_stream_lyrics.py")] + extra_args

    # ★ 启动前清理【僵尸锁文件】
    #   锁文件里的 PID 若已死（上次进程被强杀/断电），留着会让
    #   新实例误判「已有实例在跑」而拒绝启动。
    lp = _lock_path()
    old = 0
    try:
        old = int(lp.read_text(encoding="utf-8").strip() or 0)
    except Exception:
        old = 0
    if old and not _pid_alive(old):
        try:
            lp.unlink()
        except Exception:
            pass

    log = _log_path()
    err = _err_path()
    flags = (subprocess.DETACHED_PROCESS
             | subprocess.CREATE_NEW_PROCESS_GROUP
             | subprocess.CREATE_NO_WINDOW)
    env = dict(os.environ)
    # ★★★ 先把【代理地址】快照下来，再清环境 ★★★
    #   服务需要「直连失败 → 换代理路径重试」的自愈能力，
    #   但清掉 *_proxy 后 ffmpeg 才走直连。
    #   → 快照存进 K10_PROXY_HINT，子进程用它决定要不要换路。
    #   （实测：之前 switch_net_mode() 从未被调用过 —— 因为
    #     代理在清环境后就探测不到了，回退路径形同虚设。）
    proxy_hint = ""
    for k in ("HTTP_PROXY", "HTTPS_PROXY", "http_proxy", "https_proxy"):
        v = (os.environ.get(k) or "").strip()
        if v:
            proxy_hint = v
            break
    if proxy_hint:
        env["K10_PROXY_HINT"] = proxy_hint
    # 服务与 ffmpeg 都不走系统代理（见 k10_stream_lyrics._no_proxy_env）
    for k in list(env):
        if k.lower().endswith("_proxy"):
            env.pop(k, None)
    # ★★★ 必须清掉 PyInstaller 的 _PYI_* 环境变量 ★★★
    #   onefile 模式下，bootloader 父进程会给子进程设这几个变量，
    #   指向「本次解压出来的临时目录」（%TEMP%\_MEIxxxxxx）。
    #   如果我们后台再拉起一个 exe 而【继承】了这些变量，
    #   新实例会误用【上一代已经删除的临时解压目录】
    #   → 报 ModuleNotFoundError: numpy._core._multiarray_umath
    #   （实测踩过：前台 --foreground 正常，后台双击启动就崩）
    for k in list(env):
        if k.startswith("_PYI") or k.startswith("_MEIPASS"):
            env.pop(k, None)

    # ★★★ 2026-12-22：脱离父进程的 Job Object ★★★
    #   服务若继承 IDE/CodeBuddy 会话的 Job Object，
    #   IDE 会话结束或清理时 Job 关闭 → 服务与 ffmpeg 被【连带杀掉】。
    #   实测证据：11:33:06 后日志戛然而止、err.log 0 字节、
    #   事件日志无崩溃记录、锁文件残留（PID 已死）。
    #   → 加 CREATE_BREAKAWAY_FROM_JOB。
    #   ★ 若父进程所在 Job 未开启 BREAKAWAY_OK，CreateProcess 会
    #     直接失败（ERROR_ACCESS_DENIED）→ 必须带回退。
    try:
        with open(log, "wb") as fo, open(err, "wb") as fe:
            try:
                p = subprocess.Popen(cmd, stdout=fo, stderr=fe,
                                     stdin=subprocess.DEVNULL, env=env,
                                     creationflags=(flags
                                                    | CREATE_BREAKAWAY_FROM_JOB),
                                     close_fds=True)
            except OSError:
                # Job 不允许 breakaway → 退回原 flags
                p = subprocess.Popen(cmd, stdout=fo, stderr=fe,
                                     stdin=subprocess.DEVNULL, env=env,
                                     creationflags=flags, close_fds=True)
    except Exception as exc:
        raise RuntimeError(f"{type(exc).__name__}: {exc}") from exc
    return p, log, err


def _watchdog_loop(extra_args: list[str]) -> int:
    """★ 守护进程：服务死了就把它拉起来。

    ★★★ 为什么需要它 ★★★
      用户症状：「时推时不推」「现在就没有歌词推送」。
      实测根因：服务进程被【外部强杀】（不是 Python 异常、不是崩溃），
      而后台 exe 没有任何人负责重启它 → 一次被杀 = 歌词永久停推。
      服务进程【自己】无法在进程被杀死后自救（进程都没了），
      → 必须有一个【独立的、活得比它久】的进程来看着它。

    ★ 工作方式 ★
      每 10 秒检查一次服务锁文件里的 PID：
        · 活着 → 继续观察
        · 死了 → 重新拉起服务（与首次启动完全一致的参数）
      连续失败多次 → 退避（最多 3 分钟一次），避免疯狂重启刷屏。

    ★ 自己也可能被外部杀 ★
      → 它同样用 DETACHED + CREATE_BREAKAWAY_FROM_JOB 启动，
        尽量脱离 IDE 的 Job Object。
    """
    lp = _watchdog_lock_path()
    # ★ 只记录【守护进程本体】★
    #   绝不能记录整条祖先链 —— 祖先里可能有 IDE / cmd / bash 等
    #   用户的其他进程，被 --stop taskkill 掉就是误杀。
    #   冻结版 onefile 的 bootloader 父进程由「--watchdog 命令行过滤」排除。
    try:
        _write_watchdog_pids([os.getpid()])
    except Exception:
        try:
            lp.write_text(str(os.getpid()), encoding="utf-8")
        except Exception:
            pass
    wlog = RT.app_dir() / "watchdog.log"

    def _wlog(msg: str) -> None:
        try:
            with open(wlog, "a", encoding="utf-8") as f:
                f.write(f"[{time.strftime('%H:%M:%S')}] {msg}\n")
        except Exception:
            pass

    _wlog(f"守护进程启动 pid={os.getpid()}")
    fails = 0
    while True:
        time.sleep(10.0)
        # 守护自己被要求退出（--stop 会删掉本锁文件）
        try:
            if not lp.exists():
                _wlog("守护进程退出（锁文件被删除）")
                return 0
        except Exception:
            pass
        svc = _read_pid()
        if svc and _pid_alive(svc):
            fails = 0
            continue
        _wlog(f"服务进程不存在或已死（pid={svc}）→ 重新拉起")
        try:
            p, log, err = _spawn_service(extra_args)
            _wlog(f"已重新拉起服务 pid={p.pid}，日志 {log}")
            fails = 0
            time.sleep(12.0)      # 给新服务一点时间起播
        except Exception as exc:
            fails += 1
            gap = min(30.0 * fails, 180.0)
            _wlog(f"拉起失败（{type(exc).__name__}: {exc}）→ {gap:.0f}s 后重试")
            time.sleep(gap)
    return 0


def _log_has_ready_marker(log: Path) -> bool:
    """日志里是否出现「服务已就绪」的标记（兼容多种编码）。

    ★ 服务端已统一用 UTF-8 写日志（k10_stream_lyrics._force_utf8_stdout），
      这里仍保留 GBK 兜底 —— 因为老版本 exe 写出的日志是 GBK。
    """
    try:
        raw = log.read_bytes()
    except Exception:
        return False
    for enc in ("utf-8", "gbk", "cp936"):
        try:
            if "单实例锁已获取" in raw.decode(enc, errors="replace"):
                return True
        except Exception:
            continue
    return False


def start_background(extra_args: list[str]) -> int:
    """拉起一个脱离控制台的后台实例。"""
    # ★★★ 2026-12-22 关键修复：启动前先【清理旧实例】 ★★★
    #   根因（实测复现 rc=5 17 次）：
    #     旧服务没停干净就起新服务 → 两个服务同时拉【同一条流】
    #     → 同一 CDN 两个客户端 → 服务内 ffmpeg 0.05 秒被秒退 rc=5
    #        （ERROR_ACCESS_DENIED，stderr 0 字节）
    #   而【单独】一个服务拉同一条流：21/21 全部成功
    #     （4 种启动方式 × 3 次 + exe 内 spawntest 9/9）
    #   → 所以 rc=5 的真凶是【多实例互踩】，不是 CDN、不是启动方式。
    #   修法：start_background 一律先 stop_service()，保证全局只有一个实例。
    _existing = _service_pids()
    if _existing:
        _say(f"检测到已有实例 {sorted(_existing)}，先停止...")
        stop_service()
        time.sleep(2.0)

    try:
        p, log, err = _spawn_service(extra_args)
    except Exception as exc:
        _say(f"启动失败: {exc}")
        return 1

    _say(f"歌词服务已在后台启动 (pid={p.pid})")
    _say(f"日志: {log}")
    _say(f"停止: {Path(sys.argv[0]).name} --stop")
    # ★★ 2026-12-22：等子进程真正起来再返回 ★★
    #   否则用户「双击一下」可能连点两下 → 两个后台实例 → 互踩 → rc=5。
    #   这里等【服务写出锁文件且 PID 存活】或进程消失为止（最多 30 秒）。
    #
    # ★★ 2026-12-22 修正：就绪判据从「读日志文本」改为「读锁文件 PID」★★
    #   原来靠读日志里的「单实例锁已获取」判断。
    #   但 exe（冻结版）模式下日志是 GBK 字节（不继承 PYTHONIOENCODING），
    #   按 UTF-8 读永远匹配不上 → 每次启动都误报「等待服务就绪超时」，
    #   而服务其实早已正常运行（实测 12:17）。
    #   → 改用锁文件：服务写出自己的 PID 且该 PID 存活 = 真正就绪。
    #   （日志文本只作辅助，不再作为唯一判据。）
    _deadline = time.time() + 30.0
    _ready = False
    while time.time() < _deadline:
        time.sleep(1.0)
        if p.poll() is not None:
            _say(f"[!] 子进程已退出 rc={p.returncode}，请看日志: {log}")
            return 1
        _lp = _read_pid()
        if _lp and _pid_alive(_lp):
            _ready = True
            break
        if _log_has_ready_marker(log):
            _ready = True
            break
    if not _ready:
        _say(f"[!] 等待服务就绪超时（30s），请看日志: {log}")
        return 1
    _say("[OK] 服务已就绪")

    # ★★★ 2026-12-22：拉起【守护进程】 ★★★
    #   服务一旦被外部强杀，守护会立刻把它拉回来 → 不再「一次被杀就永久停推」。
    _start_watchdog(extra_args)
    return 0


def _start_watchdog(extra_args: list[str]) -> None:
    """启动守护进程（后台、脱离控制台、脱离 IDE 的 Job）。"""
    wp = _watchdog_pid()
    if wp and _pid_alive(wp):
        _say(f"守护进程已在运行 (pid={wp})")
        return
    if RT.is_frozen():
        cmd = [sys.executable, "--watchdog"] + extra_args
    else:
        cmd = [sys.executable, str(HERE / "k10_lyric_main.py"),
               "--watchdog"] + extra_args
    flags = (subprocess.DETACHED_PROCESS
             | subprocess.CREATE_NEW_PROCESS_GROUP
             | subprocess.CREATE_NO_WINDOW)
    env = dict(os.environ)
    for k in list(env):
        if k.startswith("_PYI") or k.startswith("_MEIPASS"):
            env.pop(k, None)
    try:
        with open(os.devnull, "rb") as dn:
            try:
                p = subprocess.Popen(cmd, stdin=dn, stdout=dn, stderr=dn,
                                     env=env,
                                     creationflags=(flags
                                                    | CREATE_BREAKAWAY_FROM_JOB),
                                     close_fds=True)
            except OSError:
                p = subprocess.Popen(cmd, stdin=dn, stdout=dn, stderr=dn,
                                     env=env, creationflags=flags,
                                     close_fds=True)
        _say(f"守护进程已启动 (pid={p.pid})")
    except Exception as exc:
        _say(f"守护进程启动失败（不影响服务本身）: {type(exc).__name__}: {exc}")


# ---------------------------------------------------------------- 停止
def stop_service() -> int:
    """停止所有实例（含后台服务、守护进程与其 ffmpeg 子进程）。"""
    # ★★★ 2026-12-22：先停【守护进程】★★★
    #   顺序很重要：守护进程每 10 秒检查一次服务存活，
    #   如果先杀服务再停守护，守护会在窗口期内把服务又拉起来
    #   → 用户点了 --stop，服务却还在跑（表现为「停不掉」）。
    #   → 先删守护锁文件（守护看到锁没了就自行退出），再杀守护 PID。
    # ★ 先读出守护进程 PID 列表，再删锁文件
    #   （删了就读不到了 —— 顺序反了就杀不掉守护）
    wpids = _watchdog_pids()
    try:
        if _watchdog_lock_path().exists():
            _watchdog_lock_path().unlink()
    except Exception:
        pass
    # ★ 只杀守护进程【本体】★
    #   锁文件里只记录了守护本体（绝不含祖先链），
    #   所以这里 taskkill 不会误伤 IDE / cmd / 用户的其他进程。
    for wp in wpids:
        if not _pid_alive(wp):
            continue
        try:
            subprocess.run(["taskkill", "/PID", str(wp), "/F"],
                           capture_output=True, timeout=20)
            _say(f"已停止守护进程 pid={wp}")
        except Exception as exc:
            _say(f"停止守护进程 pid={wp} 失败: {exc}")

    pids = set(_service_pids())
    pid = _read_pid()
    if pid and _pid_alive(pid):
        pids.add(pid)
    if not pids:
        _say("歌词服务当前没有在运行")
        try:
            if _lock_path().exists():
                _lock_path().unlink()
        except Exception:
            pass
        return 0

    for p in sorted(pids):
        # 先杀本服务自己的 ffmpeg 子进程（按 m3u8 特征），
        # 再杀主服务进程。只杀本服务起的，避免误伤其它 ffmpeg。
        try:
            ps = ("Get-CimInstance Win32_Process -Filter \"Name='ffmpeg.exe'\" | "
                  "ForEach-Object { if ($_.CommandLine -like '*m3u8*' -or "
                  "$_.CommandLine -like '*qtfm.cn*' -or "
                  "$_.CommandLine -like '*cnr.cn*' -or "
                  "$_.CommandLine -like '*xmcdn.com*') { $_.ProcessId } }")
            r = subprocess.run(["powershell", "-NoProfile", "-Command", ps],
                               capture_output=True, timeout=30, text=True,
                               errors="replace")
            for line in (r.stdout or "").splitlines():
                line = line.strip()
                if line.isdigit():
                    subprocess.run(["taskkill", "/PID", line, "/F"],
                                   capture_output=True, timeout=20)
        except Exception:
            pass
        try:
            subprocess.run(["taskkill", "/PID", str(p), "/F"],
                           capture_output=True, timeout=20)
            _say(f"已停止 pid={p}")
        except Exception as exc:
            _say(f"停止 pid={p} 失败: {exc}")

    time.sleep(1.0)
    try:
        if _lock_path().exists():
            _lock_path().unlink()
    except Exception:
        pass
    return 0


# ---------------------------------------------------------------- 状态
def show_status() -> int:
    pids = _service_pids()
    pid = _read_pid()
    _say(f"运行中实例: {pids if pids else '无'}")
    _say(f"锁文件 PID: {pid if pid else '无'}"
          f"{'（存活）' if pid and _pid_alive(pid) else ''}")
    _say(f"工作目录:   {RT.app_dir()}")
    _say(f"配置目录:   {RT.data_dir()}")
    _say(f"日志:       {_log_path()}")
    log = _log_path()
    if log.exists():
        try:
            # ★ 兼容多种编码：老版本 exe 写的是 GBK，新版本是 UTF-8
            raw = log.read_bytes()
            txt = ""
            for enc in ("utf-8", "gbk", "cp936"):
                try:
                    cand = raw.decode(enc, errors="replace")
                except Exception:
                    continue
                if "�" not in cand:
                    txt = cand
                    break
                if not txt:
                    txt = cand
            lines = txt.splitlines()
            _say("--- 日志末尾 15 行 ---")
            for ln in lines[-15:]:
                _say(ln)
        except Exception:
            pass
    return 0


def main() -> int:
    argv = sys.argv[1:]

    if "--stop" in argv:
        return stop_service()
    if "--watchdog" in argv:
        # ★★★ 2026-12-22：守护进程模式 ★★★
        #   服务被外部强杀后由它负责拉回来（服务自己无法自救）。
        rest = [a for a in argv if a != "--watchdog"]
        return _watchdog_loop(rest)
    if "--reaper" in argv or "--reaper-launch" in argv:
        # ★★★ 2026-12-22：收尾哨兵模式 ★★★
        #   父进程（前台 exe 的 python 子进程）一死 → 清场收尾。
        #   与 --watchdog 相反：它【不重启】服务，只负责清理。
        is_launch = "--reaper-launch" in argv
        rest = [a for a in argv if a not in ("--reaper", "--reaper-launch")]
        ppid = 0
        dev = ""
        for a in rest:
            if a.isdigit() and not ppid:
                ppid = int(a)
            elif a and a != str(ppid):
                dev = a
        if not ppid:
            return 1
        return _reaper_launch(ppid, dev) if is_launch else _reaper_loop(ppid, dev)
    if "--inprobe" in argv:
        # ★ 2026-12-22：在【后台服务的进程上下文里】跑起流探针。
        #   背景：--envprobe 在【前台 exe】里 10/10 成功，
        #        但【后台服务】必现 rc=5。
        #   → 差别是：后台服务是 bootloader 的【孙进程】，
        #        且由启动器用 DETACHED|PROCESS_GROUP|NO_WINDOW 拉起。
        #   这个探针在【服务进程内部】复刻完全相同的启动方式，
        #   用来区分「进程上下文」与「启动方式」。
        sys.path.insert(0, str(HERE))
        import k10_stream_lyrics as SL
        _env = SL._no_proxy_env()
        _ff = SL._working_copy_ffmpeg(SL.FFMPEG)
        print("=== 后台服务上下文探针 ===")
        print(f"  pid={os.getpid()} ppid={os.getppid()}")
        print(f"  frozen={SL.RT.is_frozen()}")
        print(f"  sys.executable={sys.executable}")
        print(f"  _MEIPASS={getattr(sys, '_MEIPASS', '(none)')}")
        print(f"  FFMPEG={_ff}")
        print(f"  no_proxy_env 键数={len(_env)}（原 {len(os.environ)}）")
        _it = {k: v for k, v in os.environ.items()
               if k.startswith("_PYI") or k.startswith("_MEI")
               or k.lower().endswith("_proxy")}
        for k in sorted(_it):
            print(f"    {k} = {str(_it[k])[:110]}")

        print("\n=== 用【服务的 StreamReader 类】起流 3 次 ===")
        _url = "http://live.xmcdn.com/live/2684/64.m3u8"
        for _i in range(3):
            _sr = SL.StreamReader(_ff)
            _t0 = time.time()
            try:
                _sr.start(_url)
            except Exception as exc:
                print(f"  #{_i+1} start() 异常 {type(exc).__name__}: {exc}")
                continue
            _rc = None
            while time.time() - _t0 < 8.0:
                _rc = _sr.proc.poll() if _sr.proc else None
                if _rc is not None:
                    break
                time.sleep(0.01)
            if _rc is None:
                print(f"  #{_i+1} ✓ 存活 8s（起播 OK）")
            else:
                print(f"  #{_i+1} ★ 退出 rc={_rc} "
                      f"存活={(time.time()-_t0)*1000:.0f}ms")
            try:
                _sr.stop()
            except Exception:
                pass
            time.sleep(1.0)
        return 0
    if "--envprobe" in argv:
        # ★ 2026-12-22：在【冻结版 exe 内部】跑环境/creationflags 探针。
        #   背景：源码模式用同一个 StreamReader 9/9 成功，冻结版必现 rc=5
        #        → 差异只能在 环境变量 / creationflags / 可执行文件路径。
        sys.path.insert(0, str(HERE))
        import k10_stream_lyrics as SL
        _env = SL._no_proxy_env()
        print("=== 环境快照 ===")
        _it = {k: v for k, v in os.environ.items()
               if k.startswith("_PYI") or k.startswith("_MEI")
               or k.lower().endswith("_proxy")
               or k in ("SystemRoot", "TEMP", "TMP", "COMSPEC")}
        for k in sorted(_it):
            print(f"  {k} = {str(_it[k])[:120]}")
        print(f"  frozen={SL.RT.is_frozen()}")
        print(f"  sys.executable={sys.executable}")
        print(f"  _MEIPASS={getattr(sys, '_MEIPASS', '(none)')}")
        print(f"  FFMPEG={SL.FFMPEG}")
        print(f"  cwd={os.getcwd()}")
        print(f"  no_proxy_env 键数={len(_env)}（原 {len(os.environ)}）")

        print("\n=== creationflags 组合对照 ===")
        _ff = SL._working_copy_ffmpeg(SL.FFMPEG)
        _combos = [
            ("0", 0),
            ("NO_WINDOW", subprocess.CREATE_NO_WINDOW),
            ("NEW_PROCESS_GROUP", subprocess.CREATE_NEW_PROCESS_GROUP),
            ("NPG|NO_WINDOW",
             subprocess.CREATE_NEW_PROCESS_GROUP | subprocess.CREATE_NO_WINDOW),
            ("DETACHED|NPG|NO_WINDOW",
             subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP
             | subprocess.CREATE_NO_WINDOW),
        ]
        for label, flags in _combos:
            _res = []
            for _i in range(2):
                _cmd = [_ff, "-y", "-loglevel", "error", "-live_start_index", "-1",
                        "-i", "http://live.xmcdn.com/live/2684/64.m3u8",
                        "-ar", "8000", "-ac", "1", "-f", "s16le", "pipe:1"]
                try:
                    _p = subprocess.Popen(_cmd, stdout=subprocess.PIPE,
                                         stderr=subprocess.PIPE, bufsize=0,
                                         stdin=subprocess.DEVNULL, env=_env,
                                         creationflags=flags)
                except Exception as exc:
                    _res.append(f"Popen异常:{getattr(exc, 'winerror', exc)}")
                    continue
                _t0 = time.time()
                _rc = None
                while time.time() - _t0 < 5.0:
                    _rc = _p.poll()
                    if _rc is not None:
                        break
                    time.sleep(0.01)
                if _rc is None:
                    _res.append("OK(5s+)")
                    _p.terminate()
                    try:
                        _p.wait(timeout=3)
                    except Exception:
                        _p.kill()
                else:
                    _res.append(f"rc={_rc}({(time.time()-_t0)*1000:.0f}ms)")
                time.sleep(0.5)
            print(f"  {label:28s} -> {_res}")
        return 0
    if "--status" in argv:
        return show_status()
    if "--spawntest" in argv:
        rest = [a for a in argv if not a.startswith("--spawntest")]
        url = ""
        for a in rest:
            if a.startswith("http"):
                url = a
        return spawn_test(url)
    if "--foreground" in argv or "-f" in argv:
        rest = [a for a in argv if a not in ("--foreground", "-f")]
        rest = _ensure_poll(rest)
        # ★ 与默认路径统一：都走 run_console（带收尾哨兵 + 内化自愈）
        return run_console(rest)

    # ★★★ 2026-12-22：默认改为【前台常驻】★★★
    #   用户原话：「要像 K10PushQuoteAI.exe 一样，双击就能运行并推送歌词，
    #             关闭就退出推送歌词」。
    #   原来的默认是「后台常驻」：双击 → 拉起脱离控制台的后台服务 +
    #   独立守护进程 → 主进程立刻退出 → 窗口一闪就没了，
    #   用户「关掉」的只是启动器，真正的服务还在后台跑 → 还在推送歌词。
    #   现在改成前台常驻：双击 → 窗口一直开着、日志实时可见 →
    #   Ctrl+C 或点 X 关闭窗口 → 立刻停止推送（并让设备端停止滚屏）。
    #   ★ 显式 --start 仍保留后台常驻（开机自启/无人值守场景）。
    rest = [a for a in argv if a not in ("--start",)]
    rest = _ensure_poll(rest)
    if "--start" in argv:
        return start_background(rest)
    return run_console(rest)


def run_console(rest: list[str]) -> int:
    """★ 前台常驻模式（默认双击行为）。

    与「后台常驻」的区别：
      · 服务就在【本进程】里跑 → 关掉窗口 = 服务真的停了
      · 日志实时打在控制台 → 用户能看到在推哪首歌
      · 退出时走 run() 的 finally 清理链：
        停 ffmpeg → 推 st:m 让设备停止滚屏 → 删单实例锁
      · 不启动【独立守护进程】——
        守护进程是「服务死了把它拉回来」，与「关闭即退出」直接冲突：
        用户关了窗口，守护进程又把服务拉起来 → 还是在推送。
        前台模式改为【内化自愈】：服务整体崩了就在本进程内重启，
        但用户一旦关闭/中断，就绝不再重启（见下面的循环）。

    ★ 内化自愈 ★
      原来守护进程是独立进程 → 用户关窗口后它还能把服务拉回来
      → 表现就是「我明明关了 EXE，怎么还在推送歌词」。
      现在把「拉起来」这件事收回本进程：
        · 服务异常退出 → 退避后在本进程内重启（保留自愈能力）
        · 用户 Ctrl+C / 关窗口 → 立刻退出，绝不重启（满足诉求）
    """
    import k10_stream_lyrics as SL
    _install_console_handler()
    sys.argv = [sys.argv[0]] + rest
    _say("=" * 56)
    _say("K10 歌词推送 —— 前台常驻模式")
    _say("关闭窗口 / 按 Ctrl+C 即停止推送歌词")
    _say("=" * 56)

    # ★★★ 拉起【收尾哨兵】★★★
    #   为什么需要：PyInstaller onefile = bootloader 父进程 + Python 子进程。
    #   用户点控制台窗口的 X 时，系统先终止 bootloader 父进程，
    #   它连带把 Python 子进程强杀 → 子进程没机会跑 finally 清理链
    #   → 没推 st:m → 设备端歌词继续滚 10 分钟。
    #   哨兵是【脱离控制台】的独立进程：父进程一死它就负责清场。
    #   ★ 哨兵不重启服务（与 --watchdog 的本质区别）
    #   ★ 哨兵每 0.3 秒检查一次 → 关窗口后很快完成收尾
    reaper_pid = _spawn_reaper(os.getpid(), "")

    attempt = 0
    try:
        while True:
            SL.reset_stop()
            try:
                rc = SL.main()
            except KeyboardInterrupt:
                _say("")
                _say("[已停止] 歌词推送已结束。")
                return 0
            except SystemExit:
                raise
            except Exception as exc:
                _say(f"★ 服务异常退出: {type(exc).__name__}: {exc}")
                rc = 1

            # 用户主动停止 → 不再重启
            if SL.is_stop_requested():
                _say("")
                _say("[已停止] 歌词推送已结束。")
                return 0

            # rc=2 = 已有另一个实例在跑 → 不是崩溃，重启也没用
            if rc == 2:
                _say("")
                _say("[!] 已有另一个歌词推送实例在运行，本窗口不重复启动。")
                _pause()
                return 0

            # 其余情况 = 服务自己崩了 → 退避后在本进程内重启（自愈）
            attempt += 1
            gap = min(5.0 * attempt, 60.0)
            _say(f"★ 服务已退出 (rc={rc})，{gap:.0f}s 后自动重启…")
            waited = 0.0
            while waited < gap:
                if SL.is_stop_requested():
                    _say("")
                    _say("[已停止] 歌词推送已结束。")
                    return 0
                time.sleep(0.5)
                waited += 0.5
            if attempt >= 5:
                attempt = 0
    finally:
        # ★ 优雅退出（Ctrl+C / stop）→ 清理链已经在 SL.run() 的 finally 跑过
        #   （推 st:m + 删锁都已完成）→ 哨兵没必要再干一遍，收掉它。
        # ★ 异常被杀（点 X）→ 本进程直接消失，finally 不会执行
        #   → 哨兵活下来接管收尾。这正是它存在的意义。
        _stop_reaper(reaper_pid)


def _pause() -> None:
    """等用户按回车再关窗口（仅交互式终端有效）。"""
    try:
        if sys.stdin is not None and sys.stdin.isatty():
            input("按回车键关闭窗口… ")
    except Exception:
        pass


if __name__ == "__main__":
    sys.exit(main())
