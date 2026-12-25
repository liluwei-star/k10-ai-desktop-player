#pragma once
#include <Arduino.h>

// ============================================================
// ★ 2026-12-22 AI 用量设备端自取
//
// 【需求】
//   用户停在「AI 用量」屏时，由设备自行去取 MiniMax / DeepSeek 的用量；
//   Gemini 没有远程查询接口（PC 端同样是本地配置），改为设备网页手填 + 存 NVS。
//   其他屏不触发；电台在播时不触发；PC 推送优先。
//
// 【为什么只在这一个屏做】
//   电台在【任意页面】都在后台播放（src/main.cpp 的注释明确写了
//   「电台的播放状态与页面无关，切页不改变它」）。
//   → 所以互斥判据不能只看当前页面，必须看「电台是否在播」。
//   → 这也是「完全不影响播放」的唯一可靠保证。
//
// 【本模块不依赖 radio】
//   本模块只负责「取数」这一件事：
//   · 什么时候取、能不能取 —— 由调用方（src/main.cpp）判断；
//   · 本模块不知道电台的存在，也不问 radio 的任何状态。
//   理由：自取只在电台没播时发起，而电台侧的网络自愈
//   （radioTryNetHeal）开头就是 if (!g_run) return false;
//   → 电台没播时，电台侧根本不会拆 WiFi。
//   → 唯一可能在自取期间拆 WiFi 的是 main.cpp 自己的 httpSelfCheck，
//     它的重建时刻由调用方告知本模块即可，无需改动 radio.cpp。
//
// 【内存纪律】★ 2026-12-23 全面修订
//   ★ 原来的注释「HTTPS 握手要约 40KB 连续内部 SRAM」是【错的】，已删除。
//     它照搬了电台 WiFiClientSecure 的说法，但本模块的实际情况是：
//       · mbedtls 的全部分配（含 <4KB 的小结构）都已被重定向到 PSRAM
//         （见 ai_fetch.cpp 的 aiTlsCalloc，阈值 = 0）
//       → 握手期内部 SRAM 不被 mbedtls 蚕食，
//         esp-sha 需要的 DMA 子池与 i2c 驱动需要的 8bit 子池得以保留。
//   · ★ 2026-12-23：不再有【任何】响应体缓冲。
//     响应体由 ArduinoJson 直接从 TLS 流里【流式解析】（见 ai_fetch.cpp 的 HttpStream），
//     → 删掉了原来的 static char s_body[1024]（回收 1KB 内部 SRAM .bss），
//     → 同时彻底消除了「1024 字节截断上限」这个隐患。
// ============================================================

// DeepSeek / MiniMax 接口地址
#define AI_FETCH_DEEPSEEK_URL "https://api.deepseek.com/user/balance"
#define AI_FETCH_MINIMAX_URL  "https://www.minimax.cn/v1/token_plan/remains"

// 查询结果（由 ai_fetch 填好，交给 main.cpp 回填到 ai 结构）
struct AiFetchResult {
    bool     ok;
    char     deepseekBalance[24];   // 形如 "31.44 CNY"
    char     deepseekToday[20];     // 形如 "0.00 CNY"（当日消费，设备端本地算）
    char     minimaxBalance[24];    // 剩余点数 / 5h 百分比
    char     minimax5h[12];         // 5 小时窗口剩余百分比（纯数字，不带 %）
    char     minimaxWeek[12];       // 每周窗口剩余百分比（纯数字，不带 %）
    char     minimaxReset5h[12];    // 5h 窗口重置倒计时
    char     minimaxResetWeek[12];  // 周窗口重置倒计时
};

// 发起一次自取（同步，内部会开一条 HTTPS 连接并立即释放）。
// 返回 true 表示至少一家取到数据。调用方需保证已满足触发条件。
bool aiFetchOnce(AiFetchResult &out);

// ---------- 触发条件（供 main.cpp 在 netTask 里判断） ----------

// 冷却时间：两次自取之间的最小间隔
// ★ 2026-12-23：10 分钟 → 3 分钟。
//   【依据】① PC 推送默认间隔 60 秒（pc/push_k10.py 的 --interval default=60），
//              设备自取定在 3 分钟与 PC 同一量级，1 分钟纯属浪费；
//           ② 用量数值变化很慢（DeepSeek 余额是整数元、MiniMax 是整数百分比）；
//           ③ 一次自取 = 2 次 TLS 握手，且在 netTask 里【同步】执行（最长约 16 秒），
//              频率过高会挤掉天气/新闻轮询；
//           ④ 倒计时是「取数时刻的静态值」（无本地递减）→ 刷新周期 = 倒计时误差上限，
//              3 分钟的误差视觉上察觉不到。
#define AI_FETCH_COOLDOWN_MS  180000UL   // 3 分钟
// 距上次 WiFi 重建的最小间隔（2 分钟）—— 重建会拆断正在跑的 TLS → panic 复位。
//   ★ 这个时刻由调用方（main.cpp）传入，不去问 radio：
//     电台侧自愈只在电台在播时才可能触发，而自取只在电台没播时发起，
//     两者互斥 → 唯一能在自取期间拆 WiFi 的是 main.cpp 的 httpSelfCheck。
#define AI_FETCH_WIFI_GUARD_MS 120000UL
// ---------- 内存守卫 ----------
// ★ 2026-12-23 全面修订（原先的「48KB 门槛」与「esp_http_client」说法都已过时）：
//   · 本模块走 Arduino 的 WiFiClientSecure（不是 esp_http_client）。
//   · mbedtls 的【全部】分配（含 <4KB 的小结构）已被重定向到 PSRAM
//     （见 ai_fetch.cpp 的 aiTlsCalloc，AI_TLS_PSRAM_THRESHOLD = 0）
//     → 握手期内部 SRAM 不被 mbedtls 蚕食。
//   → 内部 SRAM 只需容下少量零碎分配 + esp-sha 的 DMA 缓冲（65 字节）
//     + i2c 驱动命令节点。
//   → 门槛按内部 SRAM 6KB 定（留 5KB 余量），并额外要求 PSRAM 有 ≥64KB 可用
//     （TLS 握手缓冲与证书链解析的落脚点）。
#define AI_FETCH_HEAP_MIN     (6 * 1024)
#define AI_FETCH_PSRAM_MIN    (64 * 1024)

// ============================================================
// ★ 2026-12-24：通用 HTTPS GET（对外，供 main.cpp 取 hitokoto 鸡汤）
//
// 【背景】
//   首页鸡汤源 hitokoto.cn 于 2026-12-23 之后启用 HTTPS-only
//   （http 一律 302 → https，见 main.cpp 的 fetchJson 注释：
//    那里把 https 强制降级成明文 http 以省内部 SRAM）。
//   → 需要一条【与 AI 自取共用】的 TLS 通道来取鸡汤。
//
// 【为什么复用 ai_fetch 的通道是安全的】
//   · 本模块已把 mbedtls 全部分配重定向到 PSRAM（阈值 = 0）
//     → 握手期内部 SRAM 不被蚕食（电台历史上正是栽在这）；
//   · TLS 实例用完立即 delete（见 httpsGetJson 尾部），不常驻占内存；
//   · 内存门槛：调用方应先做 aiFetchHeapOk() 检查再发起。
// ============================================================
// ★ 注意：不能在这里写 "class JsonDocument;" 前向声明。
//   ArduinoJson v7 把 JsonDocument 放在版本化命名空间（ArduinoJson::V743PB22::JsonDocument）
//   再用 using namespace ArduinoJson 导出 → 全局再声明一个同名 class
//   会让 main.cpp 里所有 JsonDocument 变成「引用歧义」（reference is ambiguous）。
//   → 只能直接 include。
#include <ArduinoJson.h>

// 根证书种类（按站点选，用错会握手失败）
enum AiCaKind {
    AI_CA_DIGICERT = 0,   // DigiCert Global Root G2（DeepSeek / MiniMax）
    AI_CA_ISRG     = 1    // ISRG Root X1（Let's Encrypt，hitokoto.cn）
};

// 发起一次通用 HTTPS GET，把 JSON 流式解析进 doc（零响应体缓冲）。
// 返回 true = HTTP 200 且 JSON 解析成功。
bool aiHttpsGetJson(const char *url, JsonDocument &doc, int caKind);

// 距上次自取是否已过冷却时间
bool aiFetchCooldownReady();
// 距上次 WiFi 重建是否已过安全间隔（lastRebuildMs = 上次重建时刻，0 = 从未重建过）
bool aiFetchWifiGuardReady(unsigned long lastRebuildMs);
// 内部 SRAM 最大连续块是否够用
bool aiFetchHeapOk();
// 上次自取完成时刻
unsigned long aiFetchLastRunMs();
// ★ 2026-12-23【核心修复】：开机一次性准备 TLS 内存路由。
//   【为什么必须提前到开机】
//     原来补丁是在【自取触发那一刻】才装的，而 radio 开机后不久就会尝试
//     HTTPS —— 那时补丁还没装 → mbedtls 仍往内部 SRAM 要 32KB 握手缓冲
//     → radio 必然报 (-32512) SSL - Memory allocation failed
//     → radio 降级 HTTP(80) 并反复切台重连（这就是本轮 panic 的背景噪声）。
//   【调用时机】setup() 里、radioInit() 之前。幂等。
void aiFetchPrepareTls();
// ★ 强制立即自取一次（清掉冷却计时，用于「第一次进入 AI 用量屏」）
bool aiFetchForceNow();
// ★ 2026-12-22【真正的根因修复】：把 mbedtls 的分配器换成「全部走 PSRAM」。
//   根因：IDF 的 esp_mbedtls_mem_calloc 把 caps 硬编码为 MALLOC_CAP_INTERNAL，
//   强制握手缓冲（16KB×2）必须落在内部 SRAM，而内部 SRAM 只剩 ~18KB → 分配失败。
//   必须在 TLS 握手【之前】调用。幂等。
void aiFetchPatchTlsAllocator();
// ★ 2026-12-22：把大块分配（≥4KB）从「强制内部 SRAM」改回「走 PSRAM」。
//   IDF 的 malloc_alwaysinternal_limit 初值 = SIZE_MAX → 全部分配挤在内部 SRAM。
//   必须在 TLS 握手【之前】调用。幂等，重复调用无副作用。
void aiFetchEnsureExtmemRouting();
