"""K10 歌词服务的【稳定启动器】（Windows）。

★ 为什么需要它 ★
  用 `nohup python ... &`（Git Bash）启动服务时，服务进程挂在
  Git Bash 的 pty / 控制台进程组下。实测长期运行后，
  服务进程内创建的 ffmpeg 子进程会被系统立刻终止
  （rc=5 / ERROR_ACCESS_DENIED，stderr 0 字节），
  而同一时刻任何【外部】进程起流都 100% 成功
  （连续 20 次起停零失败）——问题出在宿主进程的控制台/句柄环境。

  → 用 DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP 启动，
    让服务彻底脱离控制台，消除这个不确定因素。

用法：
  python pc/k10_start_service.py            # 后台启动（推荐）
  python pc/k10_start_service.py --stop     # 停止
  python pc/k10_start_service.py --status   # 查看状态
"""
import os
import sys
import subprocess
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
LOG = HERE / "lyric_service.log"


def _service_cmd() -> list[str]:
    return [sys.executable, str(HERE / "k10_stream_lyrics.py"), "--poll"]


def start() -> int:
    if LOG.exists():
        try:
            LOG.unlink()
        except Exception:
            pass
    flags = (subprocess.DETACHED_PROCESS
             | subprocess.CREATE_NEW_PROCESS_GROUP
             | subprocess.CREATE_NO_WINDOW)
    env = dict(os.environ)
    # 让服务及其子进程都不走系统代理（见 k10_stream_lyrics._no_proxy_env）
    for k in list(env):
        if k.lower().endswith("_proxy"):
            env.pop(k, None)
    with open(LOG, "wb") as f:
        p = subprocess.Popen(_service_cmd(), stdout=f, stderr=f,
                             stdin=subprocess.DEVNULL, env=env,
                             creationflags=flags, close_fds=True)
    print(f"服务已启动 pid={p.pid}（脱离控制台）")
    print(f"日志: {LOG}")
    return 0


def stop() -> int:
    r = subprocess.run([sys.executable, str(HERE / "k10_stop_service.py")],
                       capture_output=True, text=True, timeout=60)
    print(r.stdout.strip() or r.stderr.strip())
    return 0


def status() -> int:
    ps = ("$p = Get-CimInstance Win32_Process | Where-Object { "
          "$_.Name -eq 'python.exe' -and $_.CommandLine -like '*k10_stream_lyrics*' }; "
          "if ($p) { $p | ForEach-Object { Write-Output "
          "('PID=' + $_.ProcessId) } } else { Write-Output '未运行' }")
    try:
        r = subprocess.run(["powershell", "-NoProfile", "-Command", ps],
                           capture_output=True, text=True, timeout=30)
        print(r.stdout.strip())
    except Exception as e:
        print(f"查询失败: {e}")
    return 0


if __name__ == "__main__":
    if "--stop" in sys.argv:
        sys.exit(stop())
    if "--status" in sys.argv:
        sys.exit(status())
    sys.exit(start())
