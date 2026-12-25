#!/usr/bin/env bash
# =============================================================================
# 【v2】外科手术式重编 lwIP —— 修正常年打错 SDK 的致命 bug
#
# 【v1 为什么完全无效】
#   v1 脚本把 SDK 指向 framework-arduinounihiker/tools/sdk/esp32s3（xtensa 版），
#   而工程真正链接的是 toolchain-riscv32-esp/tools/sdk/esp32s3（DFRobot 重打包）。
#   结果：编出来的 liblwip.a 根本没被链接（firmware.map 里 0 处 liblwip_patched）。
#   而且 v1 的 include 顺序让 esp-lwip 用上了【通用 IDF 版 lwipopts.h】
#   （经典默认值 TCP_WND 5744），而不是 SDK 的 ESP32 版 lwipopts.h
#   （#define TCP_WND CONFIG_LWIP_TCP_WND_DEFAULT）→ 改的 32768 从未生效。
#   证据：反汇编 SDK liblwip.a 的 t1(tcp.c) 里常量 0x1670(=5744) 仍在。
#
# 【v2 改了什么】
#   ① SDK 路径 → toolchain-riscv32-esp/tools/sdk/esp32s3（真正被链接的那个）
#   ② 编译器 → toolchain-xtensa-esp32s3/bin/xtensa-esp32s3-elf-gcc.exe
#      （目标架构是 Tensilica Xtensa，见 readelf -h firmware.elf）
#   ③ include：把 SDK 全部头文件【合并平铺】到单一根目录 lwipinc/
#      —— 只需一个 -I，彻底绕开 Windows 32768 字符命令行上限
#      —— 优先级严格可控：ESP32 版 lwipopts.h 必须胜出
#   ④ 参数改动（全部只改【常量值】，不改任何结构体布局 → ABI 安全）：
#        CONFIG_LWIP_TCP_WND_DEFAULT     5744  → 32768   接收窗口（4 MSS → 22 MSS）
#        CONFIG_LWIP_TCP_SND_BUF_DEFAULT 5744  → 32768   发送缓冲
#        CONFIG_LWIP_TCP_RTO_TIME        3000  → 1000    初始重传超时 3s → 1s
#   ⑤ 不开 CONFIG_LWIP_WND_SCALE：开了会把 tcpwnd_size_t 从 u16 变 u32，
#      改变 struct tcp_pcb 布局 → 未重编的 .o（sockets.c/netif.c…）全部错位
#      → 内存破坏。TCP_WND=32768 在 u16 范围内，不需要窗口缩放。
#
# 【为什么 RTO 也要改】
#   实测 CDN 链路 RTT 42ms、丢包 66%。lwIP 无 SACK（CONFIG_LWIP_TCP_SACK_OUT
#   未定义），丢一个包就 Go-Back-N 作废整个 5744 字节窗口，再等 3 秒 RTO
#   → 听感正是「响一秒、停几秒」。RTO 3s → 1s 是最小侵入的止血手段；
#   窗口 5744 → 32768 则让单窗口能承载 22 个 MSS，一窗内丢一个包的代价被摊薄。
#
# 用法：
#   sh build_patched_lwip2.sh            # 默认 WND=32768 RTO=1000
#   sh build_patched_lwip2.sh 32768 1000 # 自定义
# =============================================================================
set -e

WND="${1:-32768}"
RTO="${2:-1000}"
HERE="$(cd "$(dirname "$0")" && pwd)"
SDK="$HOME/.platformio/packages/toolchain-riscv32-esp/tools/sdk/esp32s3"
TC="$HOME/.platformio/packages/toolchain-xtensa-esp32s3/bin"
CC="$TC/xtensa-esp32s3-elf-gcc.exe"
AR="$TC/xtensa-esp32s3-elf-ar.exe"
OD="$TC/xtensa-esp32s3-elf-objdump.exe"
FARM="/c/Users/<username>/lwipinc"

echo "== 目标 TCP 窗口: $WND | 初始 RTO: ${RTO}ms =="
echo "== SDK: $SDK"

# ---- 1. 准备 sdkconfig.h（只改三个常量，其余原样 → ABI 不变） -----------------
mkdir -p "$HERE/out/include" "$HERE/out/obj"
cp "$SDK/qio_opi/include/sdkconfig.h" "$HERE/out/include/sdkconfig.h"
python - "$HERE/out/include/sdkconfig.h" "$WND" "$RTO" <<'PYCFG'
import re, sys
path, wnd, rto = sys.argv[1], sys.argv[2], sys.argv[3]
src = open(path, encoding='utf-8').read()
def sub(pat, val, label):
    global src
    src, n = re.subn(pat, lambda m: m.group(1) + val, src)
    assert n == 1, "未找到 " + label
    print("  %-34s -> %s" % (label, val))
sub(r'(#define CONFIG_LWIP_TCP_WND_DEFAULT )\d+',      wnd, "CONFIG_LWIP_TCP_WND_DEFAULT")
sub(r'(#define CONFIG_LWIP_TCP_SND_BUF_DEFAULT )\d+',  wnd, "CONFIG_LWIP_TCP_SND_BUF_DEFAULT")
sub(r'(#define CONFIG_LWIP_TCP_RTO_TIME )\d+',          rto, "CONFIG_LWIP_TCP_RTO_TIME")
open(path, 'w', encoding='utf-8').write(src)
PYCFG

# ---- 2. 构建【合并 include 根】 ----------------------------------------------
# 语义：若 -I D，则 #include "X" 命中 D/X。
# 所以合并根 farm 要满足：farm/X = D/X（对每个被加进 -I 的 D）。
# D 的正确取法不是「含 .h 的目录」，而是【名为 include 的目录】（组件公开头根），
# 外加 esp_additions（其内部用 freertos/FreeRTOSConfig.h 这种带前缀的相对包含）。
#
# ★ 为什么合并而不是列 382 个 -I ★
#   382 个路径平均 110 字符 → 命令行 ~42KB，超过 Windows CreateProcess 的
#   32768 上限 → GCC 报 "Argument list too long" / "CreateProcess: No such file"。
#   @响应文件也救不了：GCC 展开后仍要拼回命令行（实测 32KB 处同样炸）。
#   合并成单一根 → 命令行只有 ~30 字符。
#
# ★ 优先级（先到先得，高优先级胜）★
#   0  out/include                    我们改过的 sdkconfig.h
#   1  SDK lwip/port/esp32/include     ESP32 版 lwipopts.h
#      （绝不能被 IDF 通用版抢走 —— 那里面是经典 TCP_WND 5744）
#   2  esp-lwip 源码树自身的头（与我们编译的 .c 同版本）
#   3  SDK 其余所有 include 根
rm -rf "$FARM" 2>/dev/null || true
mkdir -p "$FARM"
python - "$FARM" "$SDK" "$HERE" <<'PYINC'
import os, shutil, sys
farm, sdk, here = sys.argv[1], sys.argv[2], sys.argv[3]

roots = []
def add_root(d, pri):
    if not os.path.isdir(d): return
    if any(r[1] == d for r in roots): return
    roots.append((pri, d))

add_root(os.path.join(here, 'out', 'include'), 0)
add_root(os.path.join(sdk, 'include', 'lwip', 'port', 'esp32', 'include'), 1)
add_root(os.path.join(here, 'esp-lwip', 'src', 'include'), 2)
# 新 libc 的平台头（sys/ioctl.h 等）在 newlib/platform_include 下，名字不是 include
add_root(os.path.join(sdk, 'include', 'newlib', 'platform_include'), 2)
# 新 libc 的平台头（sys/ioctl.h 等）在 newlib/platform_include 下，名字不是 include
add_root(os.path.join(sdk, 'include', 'newlib', 'platform_include'), 2)
for base in (os.path.join(sdk, 'include'), os.path.join(sdk, 'qio_opi', 'include')):
    for dirpath, dirnames, filenames in os.walk(base):
        dirnames.sort()
        b = os.path.basename(dirpath)
        if b in ('include', 'esp_additions'):
            add_root(dirpath, 3)
roots.sort(key=lambda x: x[0])

n = 0
for pri, r in roots:
    for dirpath, dirnames, filenames in os.walk(r):
        rel = os.path.relpath(dirpath, r)
        tgt_dir = farm if rel == '.' else os.path.join(farm, rel)
        os.makedirs(tgt_dir, exist_ok=True)
        for f in filenames:
            if not f.endswith('.h'): continue
            tgt = os.path.join(tgt_dir, f)
            if os.path.exists(tgt): continue      # 高优先级已占用 → 保留
            shutil.copy2(os.path.join(dirpath, f), tgt)
            n += 1
print("  合并头文件: %d 个 (来自 %d 个 include 根)" % (n, len(roots)))
PYINC

# 校验关键头文件归属
for must in "lwipopts.h" "sdkconfig.h"; do
  [ -f "$FARM/$must" ] || { echo "  !! 合并根缺少 $must"; exit 1; }
done
grep -q "CONFIG_LWIP_TCP_WND_DEFAULT" "$FARM/lwipopts.h" \
  || { echo "  !! lwipopts.h 不是 ESP32 版（缺 CONFIG_LWIP_TCP_WND_DEFAULT）"; exit 1; }
echo "  合并根: $FARM  (lwipopts.h = ESP32 版 OK)"

# 编译选项：完全取自 SDK liblwip.a 内 t1(tcp.c) 的 DWARF producer 字符串
CFLAGS="-mlongcalls -Os -std=gnu99 -ffunction-sections -fdata-sections -freorder-blocks -fstack-protector -fstrict-volatile-bitfields -fno-jump-tables -fno-tree-switch-conversion"
INC_ARGS=(-I"$(cygpath -m "$FARM")")

# ---- 3. 只重编受影响的文件 ----------------------------------------------------
#   tcp.c / tcp_in.c / tcp_out.c：TCP_WND / RTO / SND_BUF 全部在这三个文件里使用
#   init.c：lwip_init 里初始化 TCP 结构
#   api_msg.c：netconn/socket API 与 TCP 状态机之间的桥
#   ★ 这三个文件在 SDK liblwip.a 里被人工改名为 t1 / t2 / t3（旧版是 tcp.c.obj 等），
#     打包时必须删掉 t1/t2/t3，否则重复定义。
FILES="tcp.c tcp_in.c tcp_out.c init.c api_msg.c"
for f in $FILES; do
  case "$f" in
    api_msg.c) src="$HERE/esp-lwip/src/api/$f" ;;
    *)         src="$HERE/esp-lwip/src/core/$f" ;;
  esac
  [ -f "$src" ] || { echo "  缺少源码: $f (期望 $src)"; exit 1; }
  echo "  编译 $f ..."
  rm -f "$HERE/out/obj/$f.obj"
  "$CC" $CFLAGS "${INC_ARGS[@]}" -c "$src" -o "$HERE/out/obj/$f.obj" \
      2>"$HERE/out/err_$f.txt" || { echo "  !! $f 编译错误:"; head -30 "$HERE/out/err_$f.txt"; exit 1; }
  [ -f "$HERE/out/obj/$f.obj" ] || { echo "  编译失败: $f"; exit 1; }
done

# ---- 4. 验证：新对象里窗口常量已变成 32768 -----------------------------------
echo "  验证编译结果 ..."
for f in tcp.c tcp_out.c tcp_in.c; do
  obj="$HERE/out/obj/$f.obj"
  [ -f "$obj" ] || continue
  hits=$("$OD" -s "$obj" 2>/dev/null | grep -c "00800000" || true)
  old=$("$OD" -s "$obj" 2>/dev/null | grep -c "70160000" || true)
  echo "    $f.obj : 32768(0x8000) 命中 $hits 处 | 5744(0x1670) 命中 $old 处"
done

# ---- 5. 打包进 liblwip.a 副本 -------------------------------------------------
LIB="$HERE/out/liblwip.a"
cp "$SDK/lib/liblwip.a" "$LIB"
cd "$HERE/out/obj"
for f in $FILES; do
  "$AR" r "$LIB" "$f.obj"
done
# 删除 SDK 里被改名的人造成员 t1/t2/t3（= 旧的 tcp.c/tcp_in.c/tcp_out.c），避免重复定义
for old in t1 t2 t3; do
  "$AR" d "$LIB" "$old" 2>/dev/null || true
done
echo "  库成员（tcp 相关）:"
"$AR" t "$LIB" | grep -E "^(tcp|init|api_msg|t1|t2|t3)" | sed 's/^/    /'
echo
echo "== 完成: $LIB =="
echo "   原库: $SDK/lib/liblwip.a （未改动）"
echo "   新库: $LIB （TCP_WND=$WND SND_BUF=$WND RTO=${RTO}ms）"
echo
echo "== 安装到 SDK =="
echo "   cp \"$SDK/lib/liblwip.a\" \"$SDK/lib/liblwip.a.bak\""
echo "   cp \"$LIB\" \"$SDK/lib/liblwip.a\""
