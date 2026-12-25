#include "ai_fetch.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <esp_heap_caps.h>
// ★ 2026-12-22：HTTPS 改用 Arduino 的 WiFiClientSecure（见下方 httpsGet 的说明），
//   不再使用 IDF 的 esp_http_client / esp-tls（那条路与本工程自编的 lwIP 不兼容）。
#include <WiFiClientSecure.h>
#include <string.h>
#include <stdio.h>

#include "config_store.h"
#include <Preferences.h>
#include <time.h>
// 域名解析（getaddrinfo / inet_ntop）
#include <netdb.h>
#include <arpa/inet.h>

// ★★★ 2026-12-23 【证书校验失败的根因修复：改用 setCACert(PEM)】★★★
//
// 【症状】
//   TLS 握手不再报「Memory allocation failed」（分配器补丁已生效），
//   但报：connect(): start_ssl_client: -12288
//        err=X509 - A fatal error occurred, eg the chain is too long or the vrfy callback failed
//   -12288 = 0xFFFFD000 = -0x3000 = MBEDTLS_ERR_X509_FATAL_ERROR
//
// 【为什么 setCACertBundle 这条路在本框架走不通（已逐层验证）】
//   Arduino 框架自带的 esp_crt_bundle.c 里，verify 回调是这么写的：
//     uint32_t flags_filtered = *flags & ~(MBEDTLS_X509_BADCERT_BAD_MD);
//     if (flags_filtered != MBEDTLS_X509_BADCERT_NOT_TRUSTED) return 0;   // ← 直接返回，不清 *flags
//     ...
//     if (s_crt_bundle.crts == NULL) return MBEDTLS_ERR_X509_FATAL_ERROR;  // ← 我们撞的就是这里
//   也就是说：只要回调拿到的 flags 不是「恰好等于 NOT_TRUSTED」，
//   它就 return 0（假装通过）但 **不清零 *flags** → mbedtls 最终仍判定校验失败。
//   实测（PC 端离线复现框架的查找逻辑）：
//     · bundle 里【确实有】DigiCert Global Root G2（index 73，136 张根之一）
//     · 框架的「按 subject 二分查找」也能正确命中 index 73
//     · 根证书对中间 CA 的签名验证【通过】（PC 端 cryptography 验签成功）
//     · 服务端下发的链完整（leaf + 中间 CA + 根），openssl 校验 return code 0
//   → 链本身没问题，问题在框架这个回调对 flags 的处理方式。
//
// 【本工程为什么必须坚持校验证书】
//   请求头里带 Bearer token（DeepSeek key 35 字符 / MiniMax key 125 字符）。
//   一旦降级成 setInsecure()，token 就在明文里走，任何中间人都能窃取 → 不可接受。
//
// 【解法：setCACert(PEM) 走 mbedtls 标准链验证】
//   WiFiClientSecure::setCACert(rootCA) → ssl_client.cpp 走 rootCABuff != NULL 分支：
//     mbedtls_x509_crt_parse(&ca_cert, pem)   // 解析根证书
//     mbedtls_ssl_conf_authmode(VERIFY_REQUIRED)
//     mbedtls_ssl_conf_ca_chain(&ca_cert)
//   → 走的是 mbedtls 原生的 x509_crt_verify_chain，
//     完全绕开框架那个有缺陷的 bundle 回调，行为可预期。
//
// 【为什么只嵌这一张根就够】
//   实测两家的叶子证书签发者：
//     api.deepseek.com → TrustAsia DV TLS RSA CA 2025 → DigiCert Global Root G2
//     www.minimax.cn   → DNSPod DV TLS RSA CA 2025      → DigiCert Global Root G2
//   两家的中间 CA 都由 DigiCert Global Root G2 签发，
//   而服务端握手时【会把中间 CA 一并下发】→ mbedtls 能自己把链拼完整，
//   只需信任这���张根即可。
//   根证书有效期：2013-08-01 ~ 2038-01-15（2038 年前都有效）。
static const char AI_ROOT_CA_PEM[] PROGMEM =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIDjjCCAnagAwIBAgIQAzrx5qcRqaC7KGSxHQn65TANBgkqhkiG9w0BAQsFADBh\n"
    "MQswCQYDVQQGEwJVUzEVMBMGA1UEChMMRGlnaUNlcnQgSW5jMRkwFwYDVQQLExB3\n"
    "d3cuZGlnaWNlcnQuY29tMSAwHgYDVQQDExdEaWdpQ2VydCBHbG9iYWwgUm9vdCBH\n"
    "MjAeFw0xMzA4MDExMjAwMDBaFw0zODAxMTUxMjAwMDBaMGExCzAJBgNVBAYTAlVT\n"
    "MRUwEwYDVQQKEwxEaWdpQ2VydCBJbmMxGTAXBgNVBAsTEHd3dy5kaWdpY2VydC5j\n"
    "b20xIDAeBgNVBAMTF0RpZ2lDZXJ0IEdsb2JhbCBSb290IEcyMIIBIjANBgkqhkiG\n"
    "9w0BAQEFAAOCAQ8AMIIBCgKCAQEAuzfNNNx7a8myaJCtSnX/RrohCgiN9RlUyfuI\n"
    "2/Ou8jqJkTx65qsGGmvPrC3oXgkkRLpimn7Wo6h+4FR1IAWsULecYxpsMNzaHxmx\n"
    "1x7e/dfgy5SDN67sH0NO3Xss0r0upS/kqbitOtSZpLYl6ZtrAGCSYP9PIUkY92eQ\n"
    "q2EGnI/yuum06ZIya7XzV+hdG82MHauVBJVJ8zUtluNJbd134/tJS7SsVQepj5Wz\n"
    "tCO7TG1F8PapspUwtP1MVYwnSlcUfIKdzXOS0xZKBgyMUNGPHgm+F6HmIcr9g+UQ\n"
    "vIOlCsRnKPZzFBQ9RnbDhxSJITRNrw9FDKZJobq7nMWxM4MphQIDAQABo0IwQDAP\n"
    "BgNVHRMBAf8EBTADAQH/MA4GA1UdDwEB/wQEAwIBhjAdBgNVHQ4EFgQUTiJUIBiV\n"
    "5uNu5g/6+rkS7QYXjzkwDQYJKoZIhvcNAQELBQADggEBAGBnKJRvDkhj6zHd6mcY\n"
    "1Yl9PMWLSn/pvtsrF9+wX3N3KjITOYFnQoQj8kVnNeyIv/iPsGEMNKSuIEyExtv4\n"
    "NeF22d+mQrvHRAiGfzZ0JFrabA0UWTW98kndth/Jsw1HKj2ZL7tcu7XUIOGZX1NG\n"
    "Fdtom/DzMNU+MeKNhJ7jitralj41E6Vf8PlwUHBHQRFXGU7Aj64GxJUTFy8bJZ91\n"
    "8rGOmaFvE7FBcf6IKshPECBV1/MUReXgRPTqh5Uykw7+U0b6LJ3/iyK5S9kJRaTe\n"
    "pLiaWN0bfVKfjllDiIGknibVb63dDcY3fe0Dkhvld1927jyNxF1WW6LZZm6zNTfl\n"
    "MrY=\n"
    "-----END CERTIFICATE-----\n";

// ★ 2026-12-24：ISRG Root X1（Let's Encrypt / ISRG 根证书，自签名，长期有效）
//   用途：hitokoto.cn 的证书链信任锚（实测链：hitokoto.cn -> LE YR2 -> Root YR -> ISRG Root X1）
//   ★ 为什么必须单独加：AI_ROOT_CA_PEM 是 DigiCert Global Root G2，
//     与 hitokoto 的签发链【完全不同】→ 用错根证书会在握手阶段直接校验失败。
//   ★ 为什么加根证书就够：根证书自签名且有效期极长（不受叶子证书 90 天轮换影响）
//     → 只需信任根，中间 CA 由服务端在握手时一并下发，mbedtls 自动拼链。
static const char TLS_ROOT_ISRG_PEM[] PROGMEM =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIFazCCA1OgAwIBAgIRAIIQz7DSQONZRGPgu2OCiwAwDQYJKoZIhvcNAQELBQAw\n"
    "TzELMAkGA1UEBhMCVVMxKTAnBgNVBAoTIEludGVybmV0IFNlY3VyaXR5IFJlc2Vh\n"
    "cmNoIEdyb3VwMRUwEwYDVQQDEwxJU1JHIFJvb3QgWDEwHhcNMTUwNjA0MTEwNDM4\n"
    "WhcNMzUwNjA0MTEwNDM4WjBPMQswCQYDVQQGEwJVUzEpMCcGA1UEChMgSW50ZXJu\n"
    "ZXQgU2VjdXJpdHkgUmVzZWFyY2ggR3JvdXAxFTATBgNVBAMTDElTUkcgUm9vdCBY\n"
    "MTCCAiIwDQYJKoZIhvcNAQEBBQADggIPADCCAgoCggIBAK3oJHP0FDfzm54rVygc\n"
    "h77ct984kIxuPOZXoHj3dcKi/vVqbvYATyjb3miGbESTtrFj/RQSa78f0uoxmyF+\n"
    "0TM8ukj13Xnfs7j/EvEhmkvBioZxaUpmZmyPfjxwv60pIgbz5MDmgK7iS4+3mX6U\n"
    "A5/TR5d8mUgjU+g4rk8Kb4Mu0UlXjIB0ttov0DiNewNwIRt18jA8+o+u3dpjq+sW\n"
    "T8KOEUt+zwvo/7V3LvSye0rgTBIlDHCNAymg4VMk7BPZ7hm/ELNKjD+Jo2FR3qyH\n"
    "B5T0Y3HsLuJvW5iB4YlcNHlsdu87kGJ55tukmi8mxdAQ4Q7e2RCOFvu396j3x+UC\n"
    "B5iPNgiV5+I3lg02dZ77DnKxHZu8A/lJBdiB3QW0KtZB6awBdpUKD9jf1b0SHzUv\n"
    "KBds0pjBqAlkd25HN7rOrFleaJ1/ctaJxQZBKT5ZPt0m9STJEadao0xAH0ahmbWn\n"
    "OlFuhjuefXKnEgV4We0+UXgVCwOPjdAvBbI+e0ocS3MFEvzG6uBQE3xDk3SzynTn\n"
    "jh8BCNAw1FtxNrQHusEwMFxIt4I7mKZ9YIqioymCzLq9gwQbooMDQaHWBfEbwrbw\n"
    "qHyGO0aoSCqI3Haadr8faqU9GY/rOPNk3sgrDQoo//fb4hVC1CLQJ13hef4Y53CI\n"
    "rU7m2Ys6xt0nUW7/vGT1M0NPAgMBAAGjQjBAMA4GA1UdDwEB/wQEAwIBBjAPBgNV\n"
    "HRMBAf8EBTADAQH/MB0GA1UdDgQWBBR5tFnme7bl5AFzgAiIyBpY9umbbjANBgkq\n"
    "hkiG9w0BAQsFAAOCAgEAVR9YqbyyqFDQDLHYGmkgJykIrGF1XIpu+ILlaS/V9lZL\n"
    "ubhzEFnTIZd+50xx+7LSYK05qAvqFyFWhfFQDlnrzuBZ6brJFe+GnY+EgPbk6ZGQ\n"
    "3BebYhtF8GaV0nxvwuo77x/Py9auJ/GpsMiu/X1+mvoiBOv/2X/qkSsisRcOj/KK\n"
    "NFtY2PwByVS5uCbMiogziUwthDyC3+6WVwW6LLv3xLfHTjuCvjHIInNzktHCgKQ5\n"
    "ORAzI4JMPJ+GslWYHb4phowim57iaztXOoJwTdwJx4nLCgdNbOhdjsnvzqvHu7Ur\n"
    "TkXWStAmzOVyyghqpZXjFaH3pO3JLF+l+/+sKAIuvtd7u+Nxe5AW0wdeRlN8NwdC\n"
    "jNPElpzVmbUq4JUagEiuTDkHzsxHpFKVK7q4+63SM1N95R1NbdWhscdCb+ZAJzVc\n"
    "oyi3B43njTOQ5yOf+1CceWxG1bQVs5ZufpsMljq4Ui0/1lvh+wjChP4kqKOJ2qxq\n"
    "4RgqsahDYVvTH9w7jXbyLeiNdd8XM2w9U/t7y0Ff/9yi0GE44Za4rF2LN9d11TPA\n"
    "mRGunUHBcnWEvgJBQl9nJEiU0Zsnvgc/ubhPgXRR4Xq37Z0j4r7g1SgEEzwxA57d\n"
    "emyPxgcYxn/eR44/KJ4EBs+lVDR3veyJm+kXQ99b21/+jh5Xos1AnX5iItreGCc=\n"
    "-----END CERTIFICATE-----\n";

// ★★★ 2026-12-22 【真正的根因修复】：把 mbedtls 的分配器改到 PSRAM ★★★
//
// 【完整的分配链（全部经反汇编 + 符号表核实）】
//   mbedtls_ssl_setup() 内部
//     → mbedtls_calloc            （libmbedcrypto.a / platform.c.obj）
//     → esp_mbedtls_mem_calloc    （libmbedcrypto.a / esp_mem.c.obj）
//     → heap_caps_calloc(n, size, caps)
//   而 esp_mbedtls_mem_calloc 里的 caps 是【硬编码常量】，
//   实测反汇编 .iram1.0.literal = 0x0804 = MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL
//   → 【强制要求这块内存必须在内部 SRAM】，PSRAM 再空也没用。
//
// 【为什么这就是「SSL - Memory allocation failed」的根因】
//   mbedtls 握手要 MBEDTLS_SSL_MAX_CONTENT_LEN=16384 的输入缓冲 + 同样大小的输出缓冲
//   = 32KB 连续【内部】SRAM。而本工程内部 SRAM 此刻只剩 ~18KB
//   （被自编 lwIP 的 TCP_SND_BUF/TCP_WND=32768 吃掉一大块）
//   → mbedtls_ssl_setup 分配失败 → -32512 (MBEDTLS_ERR_SSL_ALLOC_FAILED)。
//
// 【为什么 heap_caps_malloc_extmem_enable(4096) 不管用】
//   它只影响 heap_caps_malloc_default()（libc malloc/calloc 的默认路径），
//   而 mbedtls 走的是 esp_mbedtls_mem_calloc → heap_caps_calloc(带硬编码 INTERNAL cap)
//   → 完全绕开默认分配器的分流逻辑。实测已验证：
//      calloc(16384) 落到了 PSRAM（修复前后的对比实验），
//      但 mbedtls 仍然失败 —— 因为它根本不走 calloc。
//
// 【解法：官方支持的运行时替换入口】
//   mbedtls_platform_set_calloc_free(calloc_func, free_func)
//   反汇编确认：mbedtls_calloc 是从全局函数指针表取 calloc 的，
//   set_calloc_free 正是往这张表里写 —— 所以替换后 mbedtls 立刻生效。
//   （这是 mbedtls 官方文档提供的接口，MBEDTLS_PLATFORM_MEMORY 相关）
//
// 【替换后的策略】
//   · 大块（≥ 4KB）→ PSRAM（有 4.8MB 空闲，最大连续块 4.8MB）
//   · 小块（<  4KB）→ 内部 SRAM（更快，且 PSRAM 缓存延迟高）
//   · 分配失败时回退到内部 SRAM 再试一次（保证不因策略而失败）
//
// 【对 radio 的影响】
//   radio 走 setInsecure()，同样经过 mbedtls_ssl_setup → 同样受益。
//   唯一变化是「大块缓冲的落点从内部 SRAM 变成 PSRAM」——这正是我们需要的。

// mbedtls 的分配器替换接口（IDF 的 mbedtls 已带 MBEDTLS_PLATFORM_MEMORY 支持）
extern "C" int mbedtls_platform_set_calloc_free(void * (*calloc_func)(size_t, size_t),
                                                 void  (*free_func)(void *));

// 前向声明（定义在本文件后部）
void aiFetchEnsureExtmemRouting();

// 大块分配走 PSRAM 的阈值
//
// ★★★ 2026-12-23 【改为 0：mbedtls 的【全部】分配都落 PSRAM】★★★
//
// 【为什么原来是 4096 是错的】
//   原来只有「≥4KB」走 PSRAM，「<4KB」的小结构仍落内部 SRAM。
//   而 mbedtls 握手里【大量】小结构都走 mbedtls_calloc：
//     · x509 证书解析的每个 crt 节点（几百字节）
//     · session / handshake 上下文
//     · 握手消息缓冲的分片
//   这些小结构在内部 SRAM 上一点点堆积 → 握手期间内部 SRAM 被切碎。
//
// 【改成 0 之后的关键收益】
//   自取握手的【全部】内存都在 PSRAM（4.8MB 空闲、最大连续块 4.8MB）
//   → 内部 SRAM（含 esp-sha 需要的 DMA 子池、i2c 驱动需要的 8bit 子池）
//     在握手期间【完全不被动用】。
//   → esp-sha 的 65 字节 DMA 缓冲不再分配失败。
//   → i2c 命令节点不再分配失败 → 不再触发那个 NULL 解引用的 panic。
//
// 【为什么小结构放 PSRAM 没有副作用】
//   mbedtls 的这些结构只是普通读写（没有 DMA、没有 cache 一致性要求），
//   PSRAM 完全可用；唯一代价是访问慢一点，对一次几十 KB 的请求可忽略。
#define AI_TLS_PSRAM_THRESHOLD 0

static void *aiTlsCalloc(size_t n, size_t size) {
    // ★ 溢出保护：n * size 可能溢出 size_t。
    //   若溢出成一个小值 → 会误判为「小块」→ 只分配极小内存 →
    //   mbedtls 随后往里写 → 踩坏堆 → 整机死机。
    //   所以先判溢出，溢出时直接判定为大块（走 PSRAM），并用除法复核实际大小。
    size_t total;
    bool overflow = (size != 0 && n > (SIZE_MAX / size));
    if (overflow) {
        total = SIZE_MAX;           // 视为超大 → 走 PSRAM 分支
    } else {
        total = n * size;
    }
    if (total == 0) total = 1;

    if (total >= AI_TLS_PSRAM_THRESHOLD) {
        void *p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (p) return p;
        // PSRAM 不足 → 回退内部 SRAM（宁可慢也不能失败）
        p = heap_caps_calloc(n, size, MALLOC_CAP_8BIT);
        if (p) return p;
        return NULL;
    }
    // 小块 → 内部 SRAM
    void *p = heap_caps_calloc(n, size, MALLOC_CAP_8BIT);
    if (p) return p;
    // 最后兜底：再试一次 PSRAM
    return heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

static void aiTlsFree(void *ptr) {
    heap_caps_free(ptr);
}

static bool s_tlsAllocPatched = false;

void aiFetchPatchTlsAllocator() {
    if (s_tlsAllocPatched) return;
    mbedtls_platform_set_calloc_free(aiTlsCalloc, aiTlsFree);
    s_tlsAllocPatched = true;
}

// ★★★ 2026-12-23【新增】开机一次性准备 TLS 内存路由 ★★★
//
// 【为什么必须提前到开机，而不是等到第一次自取】
//   原来 aiFetchPatchTlsAllocator() 是在【自取触发的那一刻】才调用。
//   而 radio 在开机后不久就会尝试 HTTPS —— 那时补丁还没装，
//   mbedtls 仍在往内部 SRAM 要 16KB×2 的握手缓冲 → 必然失败：
//     [ssl_client.cpp:264] (-32512) SSL - Memory allocation failed
//   → radio 降级 HTTP(80) → 反复切台重连 → 这正是本轮 panic 的背景噪声。
//   → 补丁提前装上后，radio 的 TLS 也能用上 PSRAM。
//
// 【和自取共用同一个全局钩子，为什么不会互相干扰】
//   mbedtls_platform_set_calloc_free 改的是【全局】mbedtls 分配器，
//   radio 与自取共用同一套分配策略（全部走 PSRAM）—— 这正是我们想要的。
//   区别只在于【谁在什么时候握手】，由各自的调度保证不并发。
//
// 【幂等】重复调用无副作用。
void aiFetchPrepareTls() {
    aiFetchEnsureExtmemRouting();
    aiFetchPatchTlsAllocator();
}

// ============================================================
// 状态
// ============================================================
static unsigned long s_lastRunMs = 0;     // 上次自取完成时刻

// ============================================================
// ★★★ 2026-12-23【核心改造】：HTTPS 响应体【流式解析】★★★
//
// 【旧实现的问题】
//   static char s_body[1024];
//   ① 占用 1KB【内部 SRAM】（.bss）—— 本工程最缺的就是内部 SRAM；
//   ② 1024 字节是【硬上限】：MiniMax 的响应体（chunked 解码后 990 字节，
//      加上 chunk 框架后设备端实际要读到 999+ 字节）已经顶到上限边缘，
//      服务器多返回一个字段就整段解析失败。
//
// 【新实现】
//   HTTPS 响应 → HttpBodyStream（自动剥掉 chunked 框架 / 按 Content-Length 截断）
//              → ArduinoJson 直接从 Stream 里【流式解析】
//   → 彻底不需要响应体缓冲（.bss 直接少 1KB）
//   → 彻底没有长度上限
//
// 【为什么必须自己解 chunked】
//   实测（PC 端真实 Key，2026-12-23）：
//     DeepSeek api.deepseek.com/user/balance
//         → Content-Length: 133，body 133 字节（普通）
//     MiniMax  www.minimax.cn/v1/token_plan/remains
//         → Transfer-Encoding: chunked，body（解码后）990 字节
//   旧实现把 chunk 框架（"3d0\r\n" … "\r\n0\r\n\r\n"）连同 body 一起喂给
//   ArduinoJson → 首字符不是 '{' → InvalidInput → MiniMax 用量一直取不到。
//
// 【为什么还要给 ArduinoJson 换 PSRAM 分配器】
//   ArduinoJson v7 的 JsonDocument 默认用 DefaultAllocator（malloc/free）。
//   本工程已调用 heap_caps_malloc_extmem_enable(4096)
//   → 【小于 4096 字节的 malloc 仍留在内部 SRAM】。
//   而 ArduinoJson 的第一个内存池 = 128 slots × 8 字节 ≈ 1KB
//   → 这 1KB 原本【吃掉了内部 SRAM】。
//   换成下面的 PSRAM 分配器后，JSON 解析的内存全部落到 PSRAM（4.8MB 空闲），
//   → 内部 SRAM 又回收约 1KB。
// ============================================================

// ArduinoJson 的 PSRAM 分配器
class AiPsramAllocator : public ArduinoJson::Allocator {
public:
    void *allocate(size_t size) override {
        if (size == 0) return nullptr;
        void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!p) p = heap_caps_malloc(size, MALLOC_CAP_8BIT);   // PSRAM 不足 → 兜底内部 SRAM
        return p;
    }
    void deallocate(void *ptr) override {
        if (ptr) heap_caps_free(ptr);
    }
    void *reallocate(void *ptr, size_t size) override {
        if (!ptr) return allocate(size);
        // ★ size == 0 必须【返回 nullptr 且不释放 ptr】：
        //   ArduinoJson 的 MemoryPool::shrinkToFit() 会用
        //   reallocate(slots_, slotsToBytes(usage_))，usage_ 可能为 0；
        //   它的语义是「返回非空才替换，null 表示放弃缩容」，
        //   原内存仍然归 slots_ 所有。若这里把 ptr 释放掉，
        //   slots_ 就成了悬垂指针 → 后面 destroy() 会二次释放 → 崩溃。
        if (size == 0) return nullptr;
        // ★ 不用 heap_caps_realloc：它在 caps 与原分配不一致时行为不可预期，
        //   而我们的原分配可能是「PSRAM 失败后回退到内部 SRAM」的那一块。
        //   自己实现：分配新的 → 拷贝旧内容 → 释放旧的。
        size_t oldSize = heap_caps_get_allocated_size(ptr);
        void *np = allocate(size);
        if (!np) return nullptr;
        memcpy(np, ptr, oldSize < size ? oldSize : size);
        deallocate(ptr);
        return np;
    }
};
static AiPsramAllocator g_aiAlloc;      // 全局唯一实例（无动态成员，仅 1 个指针大小）

// 大小写不敏感的前缀比较 / 子串查找（radio.cpp 里有同名实现，但 radio.cpp 零改动原则）
// ★ aiStrncasecmp(a,b,n)：a 与 b 的前 n 个字符大小写不敏感地相等 → true
//   （a 比 b 短且是 b 的前缀 → 也算相等）
static bool aiStrncasecmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return false;
        if (ca == 0) return true;      // 两边同时结束
    }
    return true;
}
// ★ 2026-12-23 修正：原实现每轮都拿 needle 的【第 0 个字符】去比 p[i]，
//   只会匹配 needle 首字符 → 永远找不到 "chunked"（需比对 needle[i]）。
static char aiLower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}
static const char *aiStrcasestr(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return nullptr;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] && aiLower(p[i]) == aiLower(needle[i])) i++;
        if (i == nl) return p;
    }
    return nullptr;
}

// ============================================================
// HttpBodyStream：把 HTTPS 响应（响应头 + body）变成「纯 body 字节流」
//
// ★ AI_HTTP_TOTAL_TIMEOUT_MS：单次响应读取的总闸门（毫秒）。
//   服务器只发一半就断线时，靠它兜住 netTask，不让它无限等下去。
#define AI_HTTP_TOTAL_TIMEOUT_MS 12000
//
// 【职责】
//   ① begin()：读并解析响应头 → 状态码 / 是否 chunked / Content-Length
//   ② read()/readBytes()：只吐 body 字节，chunked 时自动剥掉 chunk 框架
//
// 【为什么自己实现而不是复用 radio.cpp 的那套】
//   radio.cpp 的实现绑定在裸 socket + 电台拉流上（并且 radio.cpp 零改动原则），
//   这里只需要「一次请求、一次响应」的小流量场景，独立实现更简单。
//
// 【内存】
//   raw_[128] 是【唯一】的缓冲，挂在对象里（栈上），全程复用。
//   → 设备端不再有任何「响应体静态数组」。
// ============================================================
class HttpBodyStream : public Stream {
public:
    // ★ 总时长闸门：从构造时刻起算，超过 AI_HTTP_TOTAL_TIMEOUT_MS 就放弃。
    //   防止服务器只发一半响应就把 netTask 卡死。
    explicit HttpBodyStream(WiFiClientSecure &tls)
        : tls_(tls), deadlineMs_(millis() + AI_HTTP_TOTAL_TIMEOUT_MS) {}

    // 读取并解析响应头；返回 false 表示响应头不完整 / 连接异常
    bool begin();
    int status() const { return status_; }

    // ---------- Stream 接口（ArduinoJson 走的是 readBytes）----------
    int available() override {
        int n = (int)(rawEnd_ - rawPos_);
        if (state_ == S_CHUNK_DATA) n += (int)chunkRemain_;
        else if (state_ == S_LENGTH) n += (int)remain_;
        return n;
    }
    int read() override { return nextByte(); }
    int peek() override {
        if (pushback_ < 0) pushback_ = nextByte();
        return pushback_;
    }
    size_t readBytes(char *buffer, size_t length) override {
        size_t n = 0;
        while (n < length) {
            int c = nextByte();
            if (c < 0) break;
            buffer[n++] = (char)c;
        }
        return n;
    }
    size_t write(uint8_t) override { return 0; }   // Print 的纯虚函数（本类不可写）
    void flush() override {}

private:
    enum State {
        S_CHUNK_SIZE,   // 正在读 chunk 长度行
        S_CHUNK_DATA,   // 正在吐 chunk 数据
        S_CHUNK_CRLF,   // chunk 数据后的 CRLF
        S_TRAILER,      // 最后一个 chunk 之后的 trailer（通常为空行）
        S_LENGTH,       // 按 Content-Length 吐
        S_CLOSE,        // 无长度信息 → 一直读到连接关闭
        S_DONE
    };

    int  nextByte();
    bool fillRaw();
    static uint32_t parseHex(const char *s, size_t n);

    WiFiClientSecure &tls_;
    uint8_t  raw_[128];
    size_t   rawPos_ = 0, rawEnd_ = 0;

    int      status_ = 0;
    State    state_ = S_CHUNK_SIZE;
    uint32_t chunkRemain_ = 0;    // 当前 chunk 剩余字节
    uint32_t remain_ = 0;         // Content-Length 模式剩余字节
    uint32_t length_ = 0;         // 解析到的 Content-Length
    bool     haveLength_ = false;
    bool     chunked_ = false;
    char     sizeBuf_[16];        // chunk 长度行（十六进制）
    size_t   sizeLen_ = 0;
    int      crlfLeft_ = 0;       // chunk 后 CRLF 还要吃掉几个字节
    int      trailerLineLen_ = 0; // trailer 行长度（用于识别空行）
    int      pushback_ = -1;      // peek 的回退字节
    uint32_t deadlineMs_ = 0;     // 整个响应读取的总截止时刻（millis 基准）
};

uint32_t HttpBodyStream::parseHex(const char *s, size_t n) {
    uint32_t v = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;                    // 遇到 ';'（chunk 扩展）或异常字符 → 停
        v = (v << 4) | (uint32_t)d;
    }
    return v;
}

// 从 TLS 补货到 raw_
// ★ 关键：只向 mbedtls 索要【不超过当前已解密可用字节数】的长度，
//   否则 mbedtls_ssl_read 会阻塞等待更多数据（而我们要的 body 可能已经到齐了）。
// ★ 超时保护：mbedtls 的 available() 内部会拉取 SSL 记录，服务器不响应时会阻塞到
//   socket 超时（8 秒）。这里再加一道【总时长闸门】，保证 netTask 不会被卡死。
bool HttpBodyStream::fillRaw() {
    for (;;) {
        if ((int32_t)(millis() - deadlineMs_) >= 0) return false;   // 总超时
        int avail = tls_.available();
        if (avail > 0) {
            size_t want = sizeof(raw_);
            if ((size_t)avail < want) want = (size_t)avail;
            int n = tls_.read(raw_, want);
            if (n > 0) { rawPos_ = 0; rawEnd_ = (size_t)n; return true; }
            if (n < 0) return false;
            continue;
        }
        if (!tls_.connected()) return false;
        delay(2);
    }
}

// 下一个「解码后」的 body 字节；-1 表示结束
int HttpBodyStream::nextByte() {
    if (pushback_ >= 0) { int c = pushback_; pushback_ = -1; return c; }
    for (;;) {
        if (rawPos_ >= rawEnd_) {
            if (!fillRaw()) return -1;
        }
        uint8_t c = raw_[rawPos_++];
        switch (state_) {
            case S_CHUNK_SIZE:
                if (c == '\n') {
                    chunkRemain_ = parseHex(sizeBuf_, sizeLen_);
                    sizeLen_ = 0;
                    state_ = chunkRemain_ ? S_CHUNK_DATA : S_TRAILER;
                } else if (sizeLen_ < sizeof(sizeBuf_) - 1) {
                    sizeBuf_[sizeLen_++] = (char)c;
                }
                break;                                  // 长度行本身不产出字节
            case S_CHUNK_DATA:
                if (--chunkRemain_ == 0) { state_ = S_CHUNK_CRLF; crlfLeft_ = 2; }
                return c;
            case S_CHUNK_CRLF:
                if (--crlfLeft_ == 0) state_ = S_CHUNK_SIZE;
                break;                                  // 吃掉 CRLF
            case S_TRAILER:
                if (c == '\n') {
                    if (trailerLineLen_ == 0) { state_ = S_DONE; return -1; }
                    trailerLineLen_ = 0;
                } else if (c != '\r') {
                    trailerLineLen_++;
                }
                break;                                  // trailer 不产出字节
            case S_LENGTH:
                if (--remain_ == 0) state_ = S_DONE;
                return c;
            case S_CLOSE:
                return c;
            case S_DONE:
            default:
                return -1;
        }
    }
}

// 读并解析响应头（直到空行）
bool HttpBodyStream::begin() {
    char   line[128];
    size_t lineLen = 0;
    bool   firstLine = true;

    for (;;) {
        if (rawPos_ >= rawEnd_) {
            if (!fillRaw()) return false;               // 头没收完就断了
        }
        char c = (char)raw_[rawPos_++];
        if (c != '\n') {
            if (lineLen < sizeof(line) - 1) line[lineLen++] = c;
            continue;                                   // 行太长则截断丢弃（只要 content-length / transfer-encoding）
        }
        if (lineLen > 0 && line[lineLen - 1] == '\r') lineLen--;
        line[lineLen] = 0;
        if (lineLen == 0) break;                        // 空行 → 响应头结束

        if (firstLine) {
            firstLine = false;
            const char *sp = strchr(line, ' ');
            if (sp) status_ = atoi(sp + 1);
        } else {
            if (aiStrncasecmp(line, "content-length:", 15)) {
                length_ = (uint32_t)strtoul(line + 15, nullptr, 10);
                haveLength_ = true;
            } else if (aiStrncasecmp(line, "transfer-encoding:", 18)) {
                if (aiStrcasestr(line + 18, "chunked")) chunked_ = true;
            }
        }
        lineLen = 0;
    }

    if (chunked_) {
        state_ = S_CHUNK_SIZE;
    } else if (haveLength_) {
        if (length_ == 0) { state_ = S_DONE; return true; }
        remain_ = length_;
        state_ = S_LENGTH;
    } else {
        state_ = S_CLOSE;                               // 没有长度信息 → 读到连接关闭
    }
    return true;
}

// ============================================================
// HTTPS GET（Bearer 认证）
//
// ★★★ 2026-12-22 【重大返工：从 esp_http_client 改为 WiFiClientSecure】★★★
//
// 【为什么不能用 esp_http_client —— 实机定位的根因】
//   本工程的 lwIP 被重新编译过（tools/lwip_rebuild/，把
//   CONFIG_LWIP_TCP_WND_DEFAULT 从 5744 提到 32768）。
//   而 esp_http_client 走的是【IDF 原生 esp-tls】那条路，
//   libesp-tls.a 是 IDF 官方预编译的静态库 —— 与本工程自编的 liblwip.a
//   并非同一次编译产物。
//   实机四层对照实验（同一台设备、同一个 IP、同一时刻）：
//     DNS[getaddrinfo] api.deepseek.com → 171.214.25.232   耗时 4 ms  ✓ 通
//     lwip_connect 171.214.25.232:443  rc=0                 耗时 5 ms  ✓ 通
//     WiFiClient 直连 171.214.25.232:443 ok=1               耗时 5 ms  ✓ 通
//     esp_http_client IP直连          err=0x7002            耗时 27 ms ✗ 失败
//   → DNS 通、TCP 通、443 端口通，唯独 esp_http_client 在 connect 阶段秒败
//     （0x7002 = ESP_ERR_HTTP_CONNECT，26ms 内返回 = 不是超时，是被立刻拒绝）。
//   → 结论：问题在 esp_http_client/esp-tls 这条【预编译静态库 + 自编 lwIP】
//     的组合上，与网络、与 DNS、与证书都无关。
//
// 【为什么 WiFiClientSecure 就行】
//   Arduino 的 WiFiClientSecure 用的是【本框架自己实现】的 mbedtls 封装
//   （libraries/WiFiClientSecure/src/ssl_client.cpp + esp_crt_bundle.c），
//   不经过 IDF 的 esp-tls → 不受「预编译 esp-tls + 自编 lwIP」这个组合影响。
//   而且电台（radio.cpp）的 HTTPS 台一直在用它正常工作，是本工程已验证的成熟路径。
//
// 【连接方式：照搬 radio 的做法】
//   radio 的 httpOpen() 明确注释了：不要用 connect(host,...)（内部走
//   WiFi.hostByName()，DNS 不可达时阻塞整整 15 秒 → core0 idle 饿死 → 硬复位）。
//   → 自己 getaddrinfo 拿 IP（实测 4~6ms），再 connect(ip, port, host, ...)
//     —— 这个重载会把域名同时用作 TLS SNI，服务端按域名路由，不会 403。
//
// 【证书校验：不降级】
//   WiFiClientSecure::setCACertBundle() → arduino_esp_crt_bundle_set()
//   → 握手时走 arduino_esp_crt_bundle_attach()，用系统 CA bundle 校验证书。
//   （radio 为了兼容证书链不全的蜻蜓台才 setInsecure()，我们这里不学它。）
// ============================================================

// URL 拆解：只处理 https://host/path?query 这种简单形式
static bool aiSplitUrl(const char *url, char *host, size_t hostSize,
                       char *path, size_t pathSize, uint16_t *port) {
    const char *p = strstr(url, "://");
    if (!p) return false;
    p += 3;
    const char *slash = strchr(p, '/');
    const char *hostEnd = slash ? slash : p + strlen(p);
    size_t hl = (size_t)(hostEnd - p);
    if (hl == 0 || hl >= hostSize) return false;
    memcpy(host, p, hl);
    host[hl] = 0;
    if (slash) {
        snprintf(path, pathSize, "%s", slash);
    } else {
        snprintf(path, pathSize, "/");
    }
    *port = 443;
    return true;
}

// ★★★ 2026-12-23：响应体改为【流式解析】，不再有任何响应体缓冲 ★★★
//   旧签名：httpsGet(url, bearer) → 结果塞进全局 s_body[1024]
//   新签名：httpsGetJson(url, bearer, doc) → 直接把 JSON 解析进调用方的
//           JsonDocument（用 PSRAM 分配器），全程零静态缓冲。
// ★ 2026-12-24：新增 rootCaPem 参数（可传 nullptr = 沿用 AI_ROOT_CA_PEM）
//   【为什么需要】不同站点的证书链由不同 CA 签发：
//     · DeepSeek / MiniMax → DigiCert Global Root G2（AI_ROOT_CA_PEM）
//     · hitokoto.cn      → Let's Encrypt → ISRG Root X1（TLS_ROOT_ISRG_PEM）
//   用错根证书会在握手阶段直接校验失败（不是超时，是明确报错）。
//   传 nullptr 时行为与 2026-12-22 完全一致 → AI 自取路径零改动、零风险。
static bool httpsGetJson(const char *url, const char *bearer, JsonDocument &doc,
                         const char *rootCaPem = nullptr) {
    char host[128], path[256];
    uint16_t port = 443;
    if (!aiSplitUrl(url, host, sizeof(host), path, sizeof(path), &port)) {
        Serial.printf("[aifetch] URL 解析失败 %s\n", url);
        return false;
    }

    // ① 自己解析 IP（毫秒级），避免 connect(host,...) 的 15 秒阻塞
    char ips[4][16] = {{0}};
    int nIp = 0;
    {
        struct addrinfo hints; memset(&hints, 0, sizeof(hints));
        struct addrinfo *res = nullptr;
        hints.ai_family   = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        if (getaddrinfo(host, "443", &hints, &res) == 0 && res) {
            for (struct addrinfo *p = res; p && nIp < 4; p = p->ai_next) {
                struct sockaddr_in *sa = (struct sockaddr_in *)p->ai_addr;
                if (!sa) continue;
                if (inet_ntop(AF_INET, &sa->sin_addr, ips[nIp], 16)) nIp++;
            }
            freeaddrinfo(res);
        }
    }
    if (nIp <= 0) {
        Serial.printf("[aifetch] DNS 解析失败 %s\n", host);
        return false;
    }
    IPAddress ip;
    if (!ip.fromString(ips[0])) {
        Serial.printf("[aifetch] IP 解析失败 %s\n", ips[0]);
        return false;
    }

    // ② WiFiClientSecure：IP 直连 + SNI 用域名 + DigiCert 根证书校验
    WiFiClientSecure *tls = new WiFiClientSecure();
    if (!tls) { Serial.println("[aifetch] TLS 实例分配失败"); return false; }
    tls->setTimeout(8);              // 单位：秒（★ Arduino 的 setTimeout 是秒）
    tls->setHandshakeTimeout(8);     // 单位：秒

    // connect(ip, port, host, CA, cert, key)：第三个参数是 SNI 用的域名
    //   ★ CA 必须【直接传进 connect】——框架的 connect() 把这个参数原样交给
    //     start_ssl_client 的 rootCABuff，并不读取 setCACert() 设置的 _CA_cert。
    //     传 nullptr 会退化成「无根证书」→ mbedtls 无从验证链。
    //   ★ 不能同时用 setCACertBundle：ssl_client.cpp 里 rootCABuff != NULL 的分支
    //     优先级高于 useRootCABundle 分支，二者混用会走到 bundle 那条有缺陷的路。
    bool connected = (tls->connect(ip, port, host,
                                   rootCaPem ? rootCaPem : AI_ROOT_CA_PEM,
                                   nullptr, nullptr) == 1);

    // ★ 2026-12-23：删除了原来的 setInsecure() 握手对照分支。
    //   原因：那会在同一台设备上再开一次 TLS 握手，而握手期内部 SRAM
    //   （含 esp-sha 的 DMA 子池、i2c 驱动的 8bit 子池）正是最紧张的时候
    //   → 对照握手会把内存彻底榨干，直接引发 i2c NULL 解引用 panic。
    //   而且它只是用于对照验证，结论早已查明（证书链正常），留着只是风险。
    //   ★ 证书校验绝不降级：请求头带 Bearer token，明文泄露不可接受。
    if (!connected) {
        char errbuf[128] = {0};
        tls->lastError(errbuf, sizeof(errbuf));
        Serial.printf("[aifetch] TLS 握手失败(严格校验) %s:%u err=%s\n",
                      host, (unsigned)port, errbuf);
        delete tls;
        return false;      // ★ 严格校验没过就不取数据（绝不降级）
    }

    // ③ 发 GET 请求
    //   ★ 2026-12-24：bearer 为空时【不发】Authorization 头
    //     （公开接口如 hitokoto 不需要认证；发一个空的 "Bearer " 反而不规范）
    char req[512];
    if (bearer && bearer[0]) {
        snprintf(req, sizeof(req),
                 "GET %s HTTP/1.1\r\n"
                 "Host: %s\r\n"
                 "Authorization: Bearer %s\r\n"
                 "Accept: application/json\r\n"
                 "User-Agent: K10-Screen/1.0\r\n"
                 "Connection: close\r\n\r\n",
                 path, host, bearer);
    } else {
        snprintf(req, sizeof(req),
                 "GET %s HTTP/1.1\r\n"
                 "Host: %s\r\n"
                 "Accept: application/json\r\n"
                 "User-Agent: K10-Screen/1.0\r\n"
                 "Connection: close\r\n\r\n",
                 path, host);
    }
    size_t sent = tls->write((const uint8_t *)req, strlen(req));
    if (sent == 0) {
        Serial.println("[aifetch] 请求发送失败");
        tls->stop();
        delete tls;
        return false;
    }

    // ④ 响应：HttpBodyStream 负责剥掉响应头 + 解 chunked，
    //    ArduinoJson 直接从这条流里【流式解析】JSON —— 不需要任何响应体缓冲。
    //    ★ HttpBodyStream 持有 *tls 的引用 → 必须让它【先于】tls 析构，
    //      所以整段放在内层作用域里，作用域结束后再 stop/delete tls。
    bool ok = false;
    {
        HttpBodyStream body(*tls);
        if (!body.begin()) {
            Serial.printf("[aifetch] 响应头不完整/连接中断 %s\n", url);
        } else if (body.status() != 200) {
            // 错误响应：截一小段出来打日志（仍不缓冲完整 body）
            char errbuf[128];
            size_t n = 0;
            while (n < sizeof(errbuf) - 1) {
                int c = body.read();
                if (c < 0) break;
                errbuf[n++] = (char)c;
            }
            errbuf[n] = 0;
            Serial.printf("[aifetch] HTTP %d %s body=%.100s\n", body.status(), url, errbuf);
        } else {
            DeserializationError err = deserializeJson(doc, body);
            if (err) {
                Serial.printf("[aifetch] JSON 解析失败 %s: %s\n", url, err.c_str());
            } else {
                ok = true;
            }
        }
    }   // ← body 在这里析构
    tls->stop();
    delete tls;
    return ok;
}

// ============================================================
// ★ 2026-12-24：对外暴露的通用 HTTPS GET
//
// 【用途】
//   首页鸡汤（hitokoto）在 2026-12-23 之后被服务端改成 HTTPS-only
//   （http 一律 302 → https），而工程原来的通用 HTTP 抓取
//   （main.cpp 的 fetchJson）会把 https 强制降级成明文 http
//   → 必然失败 → 首页长期显示本地兜底鸡汤。
//
// 【为什么复用本模块的通道，而不是在 main.cpp 里另写一套 TLS】
//   ① 本模块已经把 mbedtls 的【全部分配】重定向到 PSRAM
//      （aiTlsCalloc，阈值 = 0）→ 握手期内部 SRAM 不被蚕食，
//      这正是电台曾经报 "SSL - Memory allocation failed" 的根因所在；
//   ② 本模块的连接方式是「自己 getaddrinfo 拿 IP + connect(ip, port, host)」
//      → 避免 connect(host,...) 在 DNS 不可达时阻塞 15 秒；
//   ③ 响应体走 HttpBodyStream 流式解析 → 零响应体缓冲。
//
// 【根证书必须按站点选】
//   DeepSeek / MiniMax → DigiCert Global Root G2
//   hitokoto.cn       → Let's Encrypt → ISRG Root X1
//   用错根证书会在握手阶段直接校验失败（明确报错，不是超时）。
// ============================================================
bool aiHttpsGetJson(const char *url, JsonDocument &doc, int caKind) {
    const char *root = (caKind == AI_CA_ISRG) ? TLS_ROOT_ISRG_PEM : AI_ROOT_CA_PEM;
    return httpsGetJson(url, nullptr, doc, root);
}

// ============================================================
// DeepSeek「今日消费」基线
//
// ★ 与 PC 端完全一致的算法（pc/push_k10.py 的 deepseek_today_cost）：
//   今日消费 = 今日首次采到的余额 - 当前余额
//   · 当日第一次采样：没有基线 → 存下基线，返回 "--"（不是 bug，是设计）
//   · 余额只减不增 → 差额即消耗
//   · 余额增加（充值）→ 不计入消耗，重置基线，返回 "--"
//   · 跨天 → 基线失效，重新建立
//
// 基线存在 NVS（独立命名空间，与设备配置分开）。
// ============================================================
#define AI_BASELINE_NS   "aifacts"
#define KEY_DS_DATE      "dsDate"
#define KEY_DS_BAL       "dsBal"

static bool dsTodayCost(double balance, char *dst, size_t dstSize) {
    if (dstSize == 0) return false;
    dst[0] = 0;
    char today[16];
    {
        time_t now = time(nullptr); struct tm tmL; localtime_r(&now, &tmL);
        if (!strftime(today, sizeof(today), "%Y-%m-%d", &tmL)) {
            snprintf(dst, dstSize, "--");
            return false;
        }
    }
    Preferences prefs;
    prefs.begin(AI_BASELINE_NS, false);
    String savedDate = prefs.getString(KEY_DS_DATE, "");
    float base = prefs.getFloat(KEY_DS_BAL, -1.0f);
    bool hasBase = (savedDate == today) && (base >= 0.0f);

    if (!hasBase) {
        // 当日首次采样（或跨天）→ 建立基线
        prefs.putString(KEY_DS_DATE, today);
        prefs.putFloat(KEY_DS_BAL, (float)balance);
        prefs.end();
        snprintf(dst, dstSize, "--");
        return false;
    }
    double used = (double)base - balance;
    if (used < 0) {
        // 余额增加（充值）→ 不计入消耗，重置基线
        prefs.putString(KEY_DS_DATE, today);
        prefs.putFloat(KEY_DS_BAL, (float)balance);
        prefs.end();
        snprintf(dst, dstSize, "--");
        return false;
    }
    // 更新基线为当前余额（下次从这里算）
    prefs.putString(KEY_DS_DATE, today);
    prefs.putFloat(KEY_DS_BAL, (float)balance);
    prefs.end();
    snprintf(dst, dstSize, "%.2f CNY", used);
    return true;
}

// ============================================================
// DeepSeek: GET /user/balance
//   响应：{"balance_infos":[{"total_balance":"31.44", ...}], ...}
// ============================================================
static void setStr(char *dst, size_t n, const char *s) {
    if (!dst || n == 0) return;
    if (!s || !*s) { snprintf(dst, n, "--"); return; }
    snprintf(dst, n, "%s", s);
}

static bool fetchDeepSeek(const char *key, AiFetchResult &r) {
    // ★ 用 PSRAM 分配器：ArduinoJson 的内存池（首池 128 slots × 8B ≈ 1KB）
    //   原本落在内部 SRAM（heap_caps_malloc_extmem_enable(4096) 的阈值以下），
    //   换到 PSRAM 后内部 SRAM 再回收约 1KB。
    JsonDocument doc(&g_aiAlloc);
    if (!httpsGetJson(AI_FETCH_DEEPSEEK_URL, key, doc)) return false;

    JsonObject root = doc.as<JsonObject>();
    JsonArray infos = root["balance_infos"];
    if (infos.isNull() || infos.size() == 0) {
        Serial.println("[aifetch] DeepSeek 响应里没有 balance_infos");
        return false;
    }
    JsonObject b0 = infos[0].as<JsonObject>();
    const char *total = b0["total_balance"];
    if (!total) {
        Serial.println("[aifetch] DeepSeek 响应里没有 total_balance");
        return false;
    }
    // 格式化成 "xx.xx CNY"（与 PC 端 pc/push_k10.py 的 bal_txt 一致）
    double v = atof(total);
    snprintf(r.deepseekBalance, sizeof(r.deepseekBalance), "%.2f CNY", v);
    // 今日消费：本地基线算法（与 PC 端 deepseek_today_cost 同一套规则）
    dsTodayCost(v, r.deepseekToday, sizeof(r.deepseekToday));
    return true;
}

// ============================================================
// MiniMax: GET /v1/token_plan/remains
//   响应：{"model_remains":[{"model_name":"general",
//             "current_interval_remaining_percent":..,
//             "current_weekly_remaining_percent":..,
//             "remaining":..,"total_points":..,
//             "remains_time":..,"weekly_remains_time":..}]}
// ============================================================
// 时长格式化：毫秒 → "3d9h" / "5h12m" / "30m"（与 PC 端 _fmt_dur 同风格）
static void fmtDur(char *dst, size_t n, long long ms) {
    if (ms <= 0) { snprintf(dst, n, "--"); return; }
    long long s = ms / 1000;
    long long d = s / 86400, h = (s % 86400) / 3600, m = (s % 3600) / 60;
    if (d > 0)      snprintf(dst, n, "%lldd%lldh", d, h);
    else if (h > 0) snprintf(dst, n, "%lldh%lldm", h, m);
    else            snprintf(dst, n, "%lldm", m);
}

static bool fetchMinimax(const char *key, AiFetchResult &r) {
    // ★ 同 DeepSeek：PSRAM 分配器 + 从 TLS 流直接解析（MiniMax 是 chunked 响应）
    JsonDocument doc(&g_aiAlloc);
    if (!httpsGetJson(AI_FETCH_MINIMAX_URL, key, doc)) return false;

    JsonObject root = doc.as<JsonObject>();
    JsonArray arr = root["model_remains"];
    JsonObject entry;
    if (!arr.isNull()) {
        for (JsonObject m : arr) {
            const char *name = m["model_name"];
            if (name && strcmp(name, "general") == 0) { entry = m; break; }
        }
        if (entry.isNull() && arr.size() > 0) entry = arr[0].as<JsonObject>();
    }
    if (entry.isNull()) entry = root;   // 接口偶尔直接把字段放在根上

    // 5h / 周窗口剩余百分比
    // ★ 格式与 PC 端一致（pc/push_k10.py 的 str(pct5)）：只存纯数字，不带 '%'。
    //   屏幕渲染时自己拼 '%'（renderAi 的 "剩余 %s%%"）→ 这里若多带一个 %，
    //   屏幕会显示成 "45%%"。
    if (!entry["current_interval_remaining_percent"].isNull()) {
        snprintf(r.minimax5h, sizeof(r.minimax5h), "%d",
                 entry["current_interval_remaining_percent"].as<int>());
    } else setStr(r.minimax5h, sizeof(r.minimax5h), "--");

    if (!entry["current_weekly_remaining_percent"].isNull()) {
        snprintf(r.minimaxWeek, sizeof(r.minimaxWeek), "%d",
                 entry["current_weekly_remaining_percent"].as<int>());
    } else setStr(r.minimaxWeek, sizeof(r.minimaxWeek), "--");

    // 余额：接口不给绝对余额，用 remaining / total_points
    // ★ 与 PC 端（pc/push_k10.py:818-821）保持完全一致的取值顺序与格式：
    //   remaining → total_points → "5h百分比%" → "--"
    if (!entry["remaining"].isNull()) {
        snprintf(r.minimaxBalance, sizeof(r.minimaxBalance), "%d",
                 entry["remaining"].as<int>());
    } else if (!entry["total_points"].isNull()) {
        snprintf(r.minimaxBalance, sizeof(r.minimaxBalance), "%d",
                 entry["total_points"].as<int>());
    } else if (strcmp(r.minimax5h, "--") != 0) {
        snprintf(r.minimaxBalance, sizeof(r.minimaxBalance), "%s%%", r.minimax5h);
    } else {
        setStr(r.minimaxBalance, sizeof(r.minimaxBalance), "--");
    }

    // 重置倒计时
    fmtDur(r.minimaxReset5h, sizeof(r.minimaxReset5h),
           entry["remains_time"].isNull() ? 0 : entry["remains_time"].as<long long>());
    fmtDur(r.minimaxResetWeek, sizeof(r.minimaxResetWeek),
           entry["weekly_remains_time"].isNull() ? 0 : entry["weekly_remains_time"].as<long long>());

    return true;
}

// ============================================================
// 对外接口
// ============================================================
bool aiFetchOnce(AiFetchResult &out) {
    memset(&out, 0, sizeof(out));
    out.ok = false;

    DeviceConfig cfg;
    configLoad(cfg);

    bool got = false;
    if (cfg.dsKey.length() > 0) {
        if (fetchDeepSeek(cfg.dsKey.c_str(), out)) got = true;
    }
    if (cfg.mmKey.length() > 0) {
        if (fetchMinimax(cfg.mmKey.c_str(), out)) got = true;
    }

    out.ok = got;
    s_lastRunMs = millis();
    return got;
}

bool aiFetchCooldownReady() {
    if (s_lastRunMs == 0) return true;
    unsigned long since = millis() - s_lastRunMs;
    if (since < AI_FETCH_COOLDOWN_MS) return false;
    return true;
}

// ★ 强制立即自取一次：清掉冷却计时。
//   用于「第一次进入 AI 用量屏」的场景 —— 不绕过电台在播 / 无 Key / 内存守卫这些实质条件。
bool aiFetchForceNow() {
    s_lastRunMs = 0;
    return true;
}

bool aiFetchWifiGuardReady(unsigned long lastRebuildMs) {
    // 避开 WiFi 重建的 panic 窗口：重建会拆断正在跑的 TLS 连接 → 复位。
    // 从未重建过（时刻为 0）→ 直接放行。
    if (lastRebuildMs == 0) return true;
    unsigned long since = millis() - lastRebuildMs;
    if (since < AI_FETCH_WIFI_GUARD_MS) return false;
    return true;
}

// ★★★ 2026-12-22 【核心修复】：把大块分配从「强制内部 SRAM」改回「走 PSRAM」★★★
// 【根因（源码级核实，非猜测）】
//   IDF 的分配链：
//     mbedtls calloc
//       → IDF components/heap/heap.c 的 calloc()
//       → heap_caps_malloc_default()
//       → 按【阈值变量】分流：请求 ≤ 阈值 → 内部 SRAM；> 阈值 → PSRAM
//   该阈值变量叫 malloc_alwaysinternal_limit，【.data 初值 = 0xffffffff (SIZE_MAX)】
//   → 初值含义是「**任何大小的分配都强制留在内部 SRAM**」。
//   只有 psramInit() 执行到 heap_caps_malloc_extmem_enable(4096) 才会把它改成 4096。
//
//   ★ 关键疑点（本函数就是为验证它而加）：
//   psramInit() 里那两句被 `#ifndef CONFIG_SPIRAM_BOOT_INIT` 包着，
//   而本工程 sdkconfig 里 CONFIG_SPIRAM_BOOT_INIT **是 not set** → 走 #ifndef 分支
//   → 理论上应该会执行。但实机症状是「大块 calloc 落在内部 SRAM」，
//   所以这里【显式再调一次】，不依赖 psramInit 的执行路径与时机。
//
// 【为什么必须显式调】
//   · 阈值是【全局】的，一旦被设成 SIZE_MAX，所有 calloc/malloc 都留在内部 SRAM，
//     而内部 SRAM 在本工程只剩 16.8KB → mbedtls 握手缓冲（16KB×2）必然失败。
//   · PSRAM 有 4.8MB 空闲、最大连续块 4.8MB → 完全容得下。
//   · 这个调用【幂等】：重复设成 4096 没有副作用。
//
// 【对 radio 的影响：无】
//   radio 走 setInsecure()，握手缓冲同样受益（大块进 PSRAM，内部 SRAM 更宽裕）。
//   唯一的行为变化是「大块分配落点从内部 SRAM 改为 PSRAM」——这本来就是设计意图。
static bool s_extmemFixed = false;

void aiFetchEnsureExtmemRouting() {
    if (s_extmemFixed) return;
    // 阈值设为 4096：≥4KB 的分配走 PSRAM，小分配仍留内部 SRAM（内部 SRAM 更快）
    heap_caps_malloc_extmem_enable(4096);
    s_extmemFixed = true;
}

bool aiFetchHeapOk() {
    // ★ 2026-12-22 实机修正：内部 SRAM 只查小缓冲，
    //   TLS 握手的大缓冲由 PSRAM 承担（sdkconfig: SPIRAM_USE_MALLOC=y +
    //   SPIRAM_MALLOC_ALWAYSINTERNAL=4096 → ≥4KB 的分配走 PSRAM）。
    //   所以两块都要查：内部 SRAM 容下小缓冲，PSRAM 容下握手缓冲。
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    size_t psram  = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    if (largest < AI_FETCH_HEAP_MIN) return false;
    if (psram < AI_FETCH_PSRAM_MIN)   return false;
    return true;
}

unsigned long aiFetchLastRunMs() { return s_lastRunMs; }
