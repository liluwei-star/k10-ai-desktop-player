// K10 屏幕显示应用 — 首页天气 / 按键状态机 / HTTP 接收 / B 键诊断 / AP 配置
#include <Arduino.h>
#include <WiFi.h>
#include <esp_wifi.h>
#include <WiFiClientSecure.h>
#include <WiFiUDP.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <WebServer.h>
// 说明：通用 DNS 链路探针的实现放在 src/radio.cpp（radioDnsProbe），
//       main.cpp 只调用它 —— 两边共用一份，避免实现漂移。
#include <ArduinoJson.h>
#include <time.h>
#include <esp_heap_caps.h>
#include <unihiker_k10.h>
#include "config.h"
#include "theme.h"
#include "config_store.h"
#include "bigdigits.h"
#include "tempdigits.h"
#include "hintfont.h"
#include "logo.h"
#include "weatherfont.h"
#include "lunar.h"
#include "radio/radio.h"
#include "httprestart.h"
// ★ 2026-12-22 AI 用量设备端自取（只在 AI 用量屏 + 电台未播放时取数）
#include "ai_fetch.h"

// 库 16px 字体的字符步进查询（与 myGetGlyphDscCb_16 同一张表）
extern unsigned char ASCII_GetInterval(unsigned char asc, unsigned long ascii_kind);
#define ASCII_12_A 4

#define SCREEN_W 240
#define SCREEN_H 320
struct ButtonState { bool prev; uint32_t down; uint32_t lastUp; int clicks; bool longFired; };

static UNIHIKER_K10 k10;
// 自动发现用的 UDP 端点（定义在文件后部，这里先前置声明，
// 因为 enterApMode() 里就会用到）
static WiFiUDP gUdp;
static bool gUdpReady = false;
// 用 DFRobot_AHT20 原始类，不用库的 AHT20 包装类：
// 库的 AHT20 构造函数会自动创建一个后台任务每秒读一次传感器，
// 会与主循环里的读取并发操作同一 I2C 总线/器件，存在竞态风险。
static DFRobot_AHT20 aht20;
static WebServer server(HTTP_PORT);
// ★ HTTP 服务热重启标志（2026-12-17）：见 include/httprestart.h
volatile uint8_t g_httpRestartReq = 0;
void httpRestartRequest() { g_httpRestartReq = 1; }
// ★ 本文件不再使用 HTTPS：quote/news/aqi/weather 全部走明文 http。
//   原因：WiFiClientSecure 构造时要从内部 SRAM 拿约 40KB 连续块（内嵌整套
//   mbedtls），与电台（radio.cpp）的 TLS 握手并发时会互相抢内存，导致电台
//   握手报 "SSL - Memory allocation failed"。这些接口无敏感数据，明文足够。
static WiFiClient plainClient;

// A 键单击循环顺序（用户 2026-12-09 定稿）：
//   首页 → AI 用量 → Hermes/WorkBuddy → 网络电台 → 首页
// 枚举顺序即循环顺序，onASingle 用 (page+1)%PAGE_COUNT 即可。
enum Page { PAGE_HOME = 0, PAGE_AI, PAGE_STATUS, PAGE_RADIO, PAGE_COUNT };
// ★ 2026-12-24 新增 OVERLAY_THEME：切主题后短暂显示【主题名】。
//   复用已有的 overlay 机制（overlay / overlayUntil 都是现成变量），
//   因此本功能【不增加任何静态变量 / 静态缓冲区】—— 只多一个枚举值 + 一个函数（占 flash）。
enum Overlay { OVERLAY_NONE = 0, OVERLAY_MEM, OVERLAY_SENSOR, OVERLAY_NET, OVERLAY_ENV, OVERLAY_STATUS, OVERLAY_THEME };

// 运行事件记录（B 键第 4 屏「运行状态」显示；定义见下方事件环形缓冲）
static void statusLog(const char *msg);
static void statusLogRadio(const char *what);

static uint8_t sVolume = 25;   // 调试期压低（<30%），避免刺耳噪音伤耳
static bool muted = false;          // B 长按静音开关
static uint8_t sVolumeSave = 25;    // 静音前的音量备份
// 鸡汤缓冲区：按字节截断会在 UTF-8 多字节字符中间切断，
// 尾部悬空字节被 LVGL 解码成非法序列 → 显示成上一个字的重复（「失失」「星星」）。
// 容量按「三行 × 每行 20 个汉字（240px / 12px）」= 60 汉字 = 180 字节取，再留余量。
#define QUOTE_BUF 256
static char sQuote[QUOTE_BUF] = "不积跬步，无以至千里。";
static char sQuote2[QUOTE_BUF] = "千里之行，始于足下。";
static char sQuote3[QUOTE_BUF] = "天行健，君子以自强不息。";
static unsigned long sQuoteUpdated = 0;
static unsigned long gQuotePushedAt = 0;   // 最近一次手动推送鸡汤的时刻
static int gQuoteHour = -1;
// ★ 2026-12-25：sQuoteIdx/sQuote2Idx/sQuote3Idx 三个索引已删除
//   （只被已删除的死函数 quoteFallback() 使用；现在统一走随机选句）。
// ★ 2026-12-24：槽位是否已装过【在线 / 推送】内容
//   true → 后续抓取失败时也保留原内容，不再被本地词库覆盖。
static bool sQuoteOnline[3] = { false, false, false };

// ===== UTF-8 安全拷贝 =====
// 按字节上限截断，但绝不把一个多字节字符切成两半。
// 尾部残留的半个汉字会被 LVGL 解码成非法序列，屏幕上表现为「上一个字重复出现」
// （实测：'…慢慢失去' 被显示成 '…慢慢失失'，'…属于自己的星' 被显示成 '…属于自己的星星'）。
// 返回实际写入的字节数（不含结尾 '\0'）。
static size_t utf8SafeCopy(char *dst, size_t dstSize, const char *src) {
    if (!dst || dstSize == 0) { if (dst && dstSize) dst[0] = 0; return 0; }
    size_t i = 0, o = 0;
    while (src && src[i]) {
        unsigned char c = (unsigned char)src[i];
        int clen = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : 4));
        bool complete = true;
        for (int k = 1; k < clen; k++) { if (!src[i+k]) { complete = false; break; } }
        if (!complete) break;                      // 源串自身就不完整 → 丢弃残字
        if (o + (size_t)clen >= dstSize) break;    // 放不下整个字符 → 停在字符边界
        memcpy(dst + o, src + i, clen);
        o += clen; i += clen;
    }
    dst[o] = 0;
    return o;
}

// 按【字符数】安全拷贝：最多取 maxChars 个 UTF-8 字符，绝不切在多字节字符中间。
// 用于把「标题」「摘要」裁到固定长度（新闻区行宽有限）。
static size_t utf8CopyChars(const char *src, char *dst, size_t dstSize, int maxChars) {
    if (!dst || dstSize == 0) return 0;
    dst[0] = 0;
    if (!src) return 0;
    size_t i = 0, o = 0; int cnt = 0;
    while (src[i] && cnt < maxChars) {
        unsigned char c = (unsigned char)src[i];
        int clen = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : 4));
        if (o + (size_t)clen >= dstSize) break;   // 放不下整个字符 → 停
        memcpy(dst + o, src + i, clen);
        o += clen; i += clen; cnt++;
    }
    dst[o] = 0;
    return o;
}

// 按【字符数】安全截断，优先在标点处收尾（避免摘要停在半句话中间）。
// maxChars 是上限；若在 maxChars*0.6 之后还能找到中文标点，就在标点处断。
static size_t utf8CutSmart(const char *src, char *dst, size_t dstSize, int maxChars) {
    if (!dst || dstSize == 0) return 0;
    dst[0] = 0;
    if (!src) return 0;
    // ① 先粗截到 maxChars 个字符
    size_t i = 0; int cnt = 0; size_t cut = 0; size_t punctPos = 0; size_t punctCnt = 0;
    while (src[i] && cnt < maxChars) {
        unsigned char c = (unsigned char)src[i];
        int clen = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : 4));
        uint32_t cp = c;
        if (clen == 2) cp = ((c & 0x1F) << 6) | (src[i+1] & 0x3F);
        else if (clen == 3) cp = ((c & 0x0F) << 12) | ((src[i+1] & 0x3F) << 6) | (src[i+2] & 0x3F);
        bool isPunct = (cp == 0xFF1A || cp == 0xFF0C || cp == 0x3002 || cp == 0xFF1B ||
                        cp == 0xFF01 || cp == 0xFF1F || cp == 0x3001 || cp == ':' || cp == ',');
        if (isPunct) { punctPos = i; punctCnt = cnt; }
        i += clen; cnt++;
    }
    cut = i;
    // ② 若后半段有标点且该标点位置够靠后 → 在标点后收尾
    if (punctCnt >= (int)(maxChars * 0.6)) {
        size_t j = punctPos; int clen = 1;
        unsigned char c = (unsigned char)src[j];
        clen = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : 4));
        cut = punctPos + clen;
    }
    size_t n = cut < dstSize - 1 ? cut : dstSize - 1;
    // ③ 再做一次 UTF-8 边界修正
    while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    memcpy(dst, src, n); dst[n] = 0;
    return n;
}

// 按【字符数】统计 UTF-8 串长度（不含结尾 '\0'）。
// ★ 新浪快讯的长度判断必须用「字符数」而不是 strlen 的「字节数」：
//   中文 1 字 = 3 字节，一条 200~366 字的快讯 = 600~1100 字节，
//   用字节阈值 400 会把绝大多数正文条目整条丢掉（实测 sina got 在 3 与 7 之间
//   随机波动），用字符阈值则 12 条全部保留。
static int utf8CharLen(const char *src) {
    if (!src) return 0;
    int n = 0;
    for (size_t i = 0; src[i]; ) {
        unsigned char c = (unsigned char)src[i];
        i += (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : 4));
        n++;
    }
    return n;
}

// ===== 新闻「标题 + 摘要」拆分（2026-12-15 用户需求：新闻一般都很长）=====
// 60s 每日简报的 news 条目是「小标题：详细说明」的长句，例如：
//   "消费税改革落地：2027 年 1 月 1 日起，小汽车等 5 品目征收环节后移至零售……"
// 直接显示会被截断得只剩开头。这里按中文标点（：，。）切分：
//   title   = 第一个标点之前的部分（就是真正的标题）
//   summary = 标点之后的部分（摘要），超长由调用方按像素截断
// 找不到合适标点时，按 12 个字符硬切，保证标题不过长。
// 全程按 UTF-8 码点走，绝不切在多字节字符中间。
static int utf8SplitAtPunct(const char *src, size_t *bytePos, int minChars, int maxChars) {
    const uint8_t *p = (const uint8_t*)src;
    size_t i = 0;
    int cnt = 0;
    while (p[i]) {
        uint32_t cp; int adv;
        uint8_t b0 = p[i];
        if (b0 < 0x80)      { cp = b0; adv = 1; }
        else if ((b0 & 0xE0) == 0xC0) { cp = b0 & 0x1F; adv = 2; }
        else if ((b0 & 0xF0) == 0xE0) { cp = b0 & 0x0F; adv = 3; }
        else                { cp = b0 & 0x07; adv = 4; }
        for (int k = 1; k < adv; k++) cp = (cp << 6) | (p[i + k] & 0x3F);
        // 中文标点：：，。；！？  以及半角 : ,
        bool isPunct = (cp == 0xFF1A || cp == 0xFF0C || cp == 0x3002 ||
                        cp == 0xFF1B || cp == 0xFF01 || cp == 0xFF1F ||
                        cp == ':' || cp == ',' || cp == ';');
        if (isPunct && cnt >= minChars && cnt <= maxChars) {
            *bytePos = i;
            return 1;
        }
        i += adv;
        cnt++;
        if (cnt > maxChars) break;      // 标点太靠后 → 走硬切兜底
    }
    return 0;
}

// 查找第一个指定码点，返回其字节位置与前面的字符数
static int utf8FindChar(const char *src, uint32_t target, size_t *bytePos, int *charCount) {
    const uint8_t *p = (const uint8_t*)src;
    size_t i = 0;
    int cnt = 0;
    while (p[i]) {
        uint32_t cp; int adv;
        uint8_t b0 = p[i];
        if (b0 < 0x80)      { cp = b0; adv = 1; }
        else if ((b0 & 0xE0) == 0xC0) { cp = b0 & 0x1F; adv = 2; }
        else if ((b0 & 0xF0) == 0xE0) { cp = b0 & 0x0F; adv = 3; }
        else                { cp = b0 & 0x07; adv = 4; }
        for (int k = 1; k < adv; k++) cp = (cp << 6) | (p[i + k] & 0x3F);
        if (cp == target) {
            if (bytePos) *bytePos = i;
            if (charCount) *charCount = cnt;
            return 1;
        }
        i += adv;
        cnt++;
    }
    return 0;
}

// 查找【最早出现】的一个中文/半角标点，返回其字节位置与前面的字符数。
// 与 utf8FindChar 不同：会在一组候选标点里挑位置最靠前的那个，
// 用于「标题 = 第一个标点之前的内容」这种拆分（新浪快讯的典型结构）。
// 约束：标点前的字符数必须在 [minChars, maxChars] 内，否则返回 0（不拆）。
static int utf8FindFirstPunct(const char *src, size_t *bytePos, int *charCount,
                              int minChars, int maxChars) {
    if (!src || !src[0]) return 0;
    const uint8_t *p = (const uint8_t*)src;
    size_t i = 0; int cnt = 0;
    while (p[i]) {
        uint32_t cp; int adv;
        uint8_t b0 = p[i];
        if (b0 < 0x80)      { cp = b0; adv = 1; }
        else if ((b0 & 0xE0) == 0xC0) { cp = b0 & 0x1F; adv = 2; }
        else if ((b0 & 0xF0) == 0xE0) { cp = b0 & 0x0F; adv = 3; }
        else                { cp = b0 & 0x07; adv = 4; }
        for (int k = 1; k < adv; k++) cp = (cp << 6) | (p[i + k] & 0x3F);
        bool isPunct = (cp == 0xFF1A || cp == 0xFF0C || cp == 0x3002 || cp == 0xFF1B ||
                        cp == 0xFF01 || cp == 0xFF1F || cp == 0x3001 ||
                        cp == ':' || cp == ',' || cp == ';');
        bool isSpace = (cp == 0x20);
        // ★ 空格也算断点：新浪快讯里大量中英混排（如「波士顿动力与Veho合作 探索…」），
        //   在空格处断开才不会切在词中间。
        if (isPunct || isSpace) {
            if (cnt >= minChars && cnt <= maxChars) {
                if (bytePos) *bytePos = i;
                if (charCount) *charCount = cnt;
                return 1;
            }
            // 标点位置不合规 → 直接放弃（不再往后找）；
            // 空格位置不合规（太靠前/太靠后）→ 跳过它继续往后找标点。
            if (isPunct) return 0;
        }
        i += adv; cnt++;
        if (cnt > maxChars) break;
    }
    return 0;
}

// ★ 2026-12-16：查找【最靠后】的一个自然断点（标点或空格）。
//   与 utf8FindFirstPunct 的区别：那个取【第一个】断点（60s 简报用），
//   这个取【最靠后】的断点 —— 新浪快讯的大标题常是「主体：说明」结构，
//   若取第一个断点，标题就只剩「主体」（如「国药现代」后面还跟着
//   「：董事会选举胡立刚为副董事长」被丢进摘要，读起来断裂）。
//   取最靠后的断点，标题才会是完整的一段短语。
//   约束：断点前的字符数必须在 [minChars, maxChars] 内，否则不算断点。
//   ★ 断点集合包含空格：新浪快讯里大量中英混排（如「SK 海力士前9个
//     纳税占…」），在空格处断开才不会切在词中间。
static int utf8FindLastPunct(const char *src, size_t *bytePos, int *charCount,
                             int minChars, int maxChars) {
    if (!src || !src[0]) return 0;
    const uint8_t *p = (const uint8_t*)src;
    size_t i = 0; int cnt = 0;
    size_t bestPos = 0; int bestCnt = 0; int found = 0;
    while (p[i]) {
        uint32_t cp; int adv;
        uint8_t b0 = p[i];
        if (b0 < 0x80)      { cp = b0; adv = 1; }
        else if ((b0 & 0xE0) == 0xC0) { cp = b0 & 0x1F; adv = 2; }
        else if ((b0 & 0xF0) == 0xE0) { cp = b0 & 0x0F; adv = 3; }
        else                { cp = b0 & 0x07; adv = 4; }
        // ★ 必须把后续字节合进来，否则 3 字节的中文标点（。：（U+3002 等）
        //   只会算成首字节的低位，永远匹配不上（这一行漏掉会导致
        //   「找不到任何中文断点 / 找不到完整句」→ 候选池全空）。
        for (int k = 1; k < adv; k++) cp = (cp << 6) | (p[i + k] & 0x3F);
        bool isPunct = (cp == 0xFF1A || cp == 0xFF0C || cp == 0x3002 || cp == 0xFF1B ||
                        cp == 0xFF01 || cp == 0xFF1F || cp == 0x3001 ||
                        cp == ':' || cp == ',' || cp == ';');
        bool isSpace = (cp == 0x20);
        if ((isPunct || isSpace) && cnt >= minChars && cnt <= maxChars) {
            // 命中一个合法断点 → 记录（继续往后找，取最靠后的）
            bestPos = i; bestCnt = cnt; found = 1;
        }
        i += adv; cnt++;
        if (cnt > maxChars) break;      // 只看前 maxChars+1 个字符
    }
    if (found) {
        if (bytePos) *bytePos = bestPos;
        if (charCount) *charCount = bestCnt;
    }
    return found;
}

// ★ 找【最后一个】完整句标点（。！？）的位置。
//   返回该标点所在【字符下标】（没有则返回 -1）；
//   同时把「该标点结束处的字节偏移」写入 *endByte（供直接截断字符串）。
//   ★ 用途（2026-12-16 用户定稿）：摘要/整条新闻显示结束时必须停在完整句，
//     绝不能出现「…纳税占韩国受访大，」这种被拦腰切断的观感。
//   注意：不含「，」「；」「…」——逗号和省略号都不是句子结尾。
//   英文 . ! ? 也算句末，但要求后面跟空白/结束，且 "." 前不能是数字
//   （否则 "0.9%" 里的点会被误判）。
static int utf8LastSentenceEnd(const char *src, size_t *endByte) {
    if (endByte) *endByte = 0;
    if (!src || !src[0]) return -1;
    const uint8_t *p = (const uint8_t*)src;
    size_t i = 0; int cnt = 0; int last = -1;
    size_t lastEnd = 0;
    while (p[i]) {
        uint32_t cp; int adv;
        uint8_t b0 = p[i];
        if (b0 < 0x80)      { cp = b0; adv = 1; }
        else if ((b0 & 0xE0) == 0xC0) { cp = b0 & 0x1F; adv = 2; }
        else if ((b0 & 0xF0) == 0xE0) { cp = b0 & 0x0F; adv = 3; }
        else                { cp = b0 & 0x07; adv = 4; }
        // ★ 同上：必须合并后续字节，否则「。」「！」「？」永远识别不到
        for (int k = 1; k < adv; k++) cp = (cp << 6) | (p[i + k] & 0x3F);
        bool isEnd = (cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F);
        if (cp == '.' || cp == '!' || cp == '?') {
            const uint8_t *nx = p + i + adv;
            bool okNext = (*nx == 0 || *nx == ' ' || *nx == '\t');
            bool prevDigit = (i > 0 && p[i-1] >= '0' && p[i-1] <= '9');
            if (okNext && !(cp == '.' && prevDigit)) isEnd = true;
        }
        if (isEnd) { last = cnt; lastEnd = i + adv; }
        i += adv; cnt++;
    }
    if (last >= 0 && endByte) *endByte = lastEnd;
    return last;
}

// ★★ 2026-12-16 新增：找【最后一个子句边界标点】（，、；： 及半角 , ; :）的位置。
//   返回该标点所在【字符下标】（没有则返回 -1）；
//     *pos  = 该标点在字符串里的【起始字节偏移】
//     *plen = 该标点的【字节长度】（CJK 标点 3 字节，半角 1 字节）
//   ★ 为什么需要（用户反馈「新闻目前是只有标题」）：
//     渲染层裁剪原来只认句末标点「。！？」，一段话里只要没有句号就整段丢弃，
//     三级兜底一路降到「只显示标题」→ 屏幕上新闻全是光秃秃的标题。
//     现在增加【子句边界】这一级：退而求其次在逗号/顿号/分号/冒号处断开，
//     并把那个标点原地换成「。」，保证收尾自然、不出现「，」结尾。
static int utf8LastClausePos(const char *src, size_t *pos, int *plen) {
    if (pos)  *pos = 0;
    if (plen) *plen = 0;
    if (!src || !src[0]) return -1;
    const uint8_t *p = (const uint8_t*)src;
    size_t i = 0; int cnt = 0; int last = -1;
    size_t lastPos = 0; int lastLen = 0;
    while (p[i]) {
        uint32_t cp; int adv;
        uint8_t b0 = p[i];
        if (b0 < 0x80)      { cp = b0; adv = 1; }
        else if ((b0 & 0xE0) == 0xC0) { cp = b0 & 0x1F; adv = 2; }
        else if ((b0 & 0xF0) == 0xE0) { cp = b0 & 0x0F; adv = 3; }
        else                { cp = b0 & 0x07; adv = 4; }
        for (int k = 1; k < adv; k++) cp = (cp << 6) | (p[i + k] & 0x3F);
        bool isClause = (cp == 0xFF0C || cp == 0x3001 || cp == 0xFF1B || cp == 0xFF1A ||
                         cp == ',' || cp == ';' || cp == ':');
        if (isClause) { last = cnt; lastPos = i; lastLen = adv; }
        i += adv; cnt++;
    }
    if (last >= 0) {
        if (pos)  *pos = lastPos;
        if (plen) *plen = lastLen;
    }
    return last;
}

// ★ 把 src 里的【子句边界标点】原地换成句号：
//     · 3 字节 CJK 标点（，、；：） → 「。」(E3 80 82)，长度不变（3→3）
//     · 1 字节半角标点（, ; :）   → 「.」，长度不变（1→1）
//   长度不变 = 后面所有字节位置都不用动，裁剪逻辑零成本。
static void utf8MakePeriod(char *s, size_t pos, int plen) {
    if (!s) return;
    if (plen == 3) {
        memcpy(s + pos, "\xE3\x80\x82", 3);
    } else if (plen == 1) {
        s[pos] = '.';
    }
}

// 把长新闻拆成 title（短标题）+ summary（摘要）
// 优先用中文冒号「：」切（60s 简报最常见的「小标题：正文」结构);
// 没有冒号时退回「，」等标点；都没有就按 maxTitleChars 个字硬切。
static void newsSplitTitle(const char *src, char *title, size_t titleSize,
                           char *summary, size_t summarySize, int maxTitleChars = 12) {
    title[0] = 0; summary[0] = 0;
    if (!src || !src[0]) return;
    size_t cut = 0;
    int  chars = 0;
    // ① 优先中文冒号 / 半角冒号
    bool hit = utf8FindChar(src, 0xFF1A, &cut, &chars) ||
               utf8FindChar(src, ':',   &cut, &chars);
    // 冒号前少于 2 个字（标题太短，如「央行：…」）→ 不用它，改用标点切分
    if (hit && chars < 2) hit = false;
    // ② 冒号位置太靠后（>maxTitleChars*2）→ 标题会太长，改用标点切分
    if (hit && chars > maxTitleChars * 2) hit = false;
    // ③ 没有可用冒号 → 用「，。」等标点切（要求标点在 3~maxTitleChars 字之间）
    if (!hit) hit = utf8SplitAtPunct(src, &cut, 3, maxTitleChars);
    if (hit) {
        size_t n = cut < titleSize - 1 ? cut : titleSize - 1;
        memcpy(title, src, n); title[n] = 0;
        const uint8_t *p = (const uint8_t*)src + cut;
        // 跳过标点本身和紧随的空格
        if (*p >= 0x80) p += 3; else p += 1;
        while (*p && (*p == ' ' || *p == '\t')) p++;
        utf8SafeCopy(summary, summarySize, (const char*)p);
    } else {
        // 无合适标点 → 按 maxTitleChars 个字符硬切
        const uint8_t *p = (const uint8_t*)src;
        size_t i = 0; int cnt = 0;
        while (p[i] && cnt < maxTitleChars) {
            uint8_t b0 = p[i];
            i += (b0 < 0x80) ? 1 : ((b0 & 0xE0) == 0xC0) ? 2 : ((b0 & 0xF0) == 0xE0) ? 3 : 4;
            cnt++;
        }
        size_t n = i < titleSize - 1 ? i : titleSize - 1;
        memcpy(title, src, n); title[n] = 0;
        utf8SafeCopy(summary, summarySize, (const char*)(src + i));
    }
}

// 农历/节气（setup 里算好，渲染时只读全局变量）
static char gGanzhi[16] = "";   // 干支年，如"丙午年"
static char gLunar[16] = "";   // 农历月日，如"冬月初一"
static char gSolarTerm[8] = "";
static void updateLunarTerm() {
    time_t now = time(nullptr); struct tm tmL; localtime_r(&now, &tmL);
    int y = tmL.tm_year + 1900, m = tmL.tm_mon + 1, d = tmL.tm_mday;
    lunarDate(y, m, d, gGanzhi, sizeof(gGanzhi), gLunar, sizeof(gLunar));
    snprintf(gSolarTerm, sizeof(gSolarTerm), "%s", solarTerm(y, m, d));
}

struct WeatherState {
    float temp, apparent, humidity, wind, pressure;
    int code, aqi;
    unsigned long updated;
    float todayMax, todayMin, tomorrowMax, tomorrowMin;
    float todayPrecip, tomorrowPrecip;
    int todayPop, tomorrowPop;
    float uvToday, uvTomorrow;
    float pm25;
    char todaySunrise[6], todaySunset[6];
    char tomorrowSunrise[6], tomorrowSunset[6];
};
struct HourlyItem { uint8_t hour; int code; float temp; int pop; };
struct HermesState { int sessions, tokens, streak; int cliSessions; float dbMb; String model; unsigned long updated; };
struct WorkBuddyState { bool online; String task, state, model, ip; int sessions, tokens, todo, doing, done; unsigned long updated; };

// AI 用量：三家 provider 明细（余额 / 今日消费 / 请求次数 / Tokens）
// minimax 额外带 5 小时窗口与每周窗口的剩余百分比
struct AiProv { char balance[24]; char today[20]; char requests[12]; char tokens[12]; char win5h[12]; char winWeek[12]; char reset5h[12]; char resetWeek[12]; };
struct AiState {
    bool valid;
    uint32_t updatedMs;     // ★ 2026-12-16：最后一次收到 PC 推送的时刻（ms）
    // ★ 2026-12-22：数据来源。
    //   0 = PC 推送（/api/ai 收到）
    //   1 = 设备自取（停在 AI 用量屏时设备自己去查）
    //   用途：① 保鲜期分开（PC 3 分钟 / 自取 30 分钟）；
    //        ② 自取结果回来时，若期间已有更新的 PC 推送 → 丢弃自取结果（PC 为准）。
    uint8_t srcFromSelf;
    char sessions[12];      // 兼容旧版顶层字段
    char tokens[12];
    char model[24];
    AiProv minimax, deepseek, gemini;
};

// ★ 2026-12-16：AI 推送保鲜期 = 3 分钟。
//   背景：PC 端（EXE）关闭后不会再来推送，但 ai.valid 仍是 true，
//   导致电台页一直显示【过期】的 AI 用量、底部 7 行新闻区永远回不来。
//   超过 3 分钟没收到推送 → 视为离线 → 恢复 7 行新闻/热搜布局。
#define AI_FRESH_MS   180000UL

// ★ 2026-12-22：设备自取数据的保鲜期（独立于 PC 推送的 3 分钟）。
// ★ 2026-12-23 调整：30 分钟 → 6 分钟。
//   【为什么必须跟着自取节拍一起收紧】
//     自取周期已从 10 分钟改成 3 分钟（ai_fetch.h 的 AI_FETCH_COOLDOWN_MS），
//     保鲜期若还留 30 分钟 → 屏幕上挂着的是最多 30 分钟前的旧数据，
//     而且倒计时（取数时刻的静态值）会明显「卡住」。
//   【6 分钟的依据】= 2 个自取周期：
//     允许连续 1 次自取失败仍然显示上次数值；连续 2 次失败才判定过期。
#define AI_SELF_FRESH_MS  360000UL    // 6 分钟

static WeatherState weather;
static HourlyItem hourly[HOURLY_COUNT];
static HermesState hermes;
static WorkBuddyState wb;
static AiState ai;
static volatile bool gAiWasFresh = false;   // ★ AI 保鲜期状态跃迁检测用（core0 写，core1 可预置）
// ★ 2026-12-22：设备端是否具备自取能力（配了 DeepSeek / MiniMax 至少一个 Key）。
//   用途：AI 屏在「还没取到数」时要区分两种原因 ——
//     · 没配 Key → 提示「请在设备网页配置 Key」（用户能照做）
//     · 配了 Key → 提示「等待设备获取」（自取在跑，只是还没回来）
//   之前一律显示「等待 PC 推送用量数据」→ 用户看到这句会以为要去 PC 端推送，
//   而实际是设备没配 Key，方向完全错了。
static volatile bool s_aiSelfCapable = false;
static inline bool aiIsFresh() {
    if (!ai.valid) return false;
    uint32_t win = (ai.srcFromSelf ? AI_SELF_FRESH_MS : AI_FRESH_MS);
    return (uint32_t)(millis() - ai.updatedMs) < win;
}

// ★★★ 2026-12-23【电台屏 AI 块的显示判据 —— 单一事实来源】★★★
//
// 【用户需求原文】
//   「切到电台屏，如果电台未播放就持续更新用量并显示，
//     电台一旦播放，就不再显示AI用量，回归热搜热点7行，直到PC推送」
//   「播放中 PC 推送到达的逻辑完全不改」
//
// 【基线的原始行为】（K10_断流切台策略改后_20261222_174133.zip 的 src/main.cpp）
//   · handleAi()/handleStatus() → parseAiDoc() → ai.updatedMs=millis()
//     → 无条件 requestFullRedraw()
//   · 渲染层只看时间：aiIsFresh() = millis()-ai.updatedMs < AI_FRESH_MS(3 分钟)
//   · drawRadioAiPair(): if(!aiIsFresh()) return;
//   · drawRadioNewsLines(): wide = !aiIsFresh();
//   → 基线【完全不看电台是否在播】：
//     播放中 PC 一推送 → 立刻切 3 行 + 画 AI 块。这条必须原样保留。
//
// 【本函数的规则表】
//   数据来源        电台在播？   AI 块   新闻行数
//   ─────────────────────────────────────────────────
//   PC 推送        任意         显示    3 行（基线，完全不改）
//   设备自取        否          显示    3 行
//   设备自取        是          不显示  7 行
//
//   「播放中 + PC 数据 → 显示」= 基线原样，一行代码都没动。
//   「播放中 + 自取数据 → 隐藏」= 本次新增，唯一的新增规则。
//
// 【为什么必须做成一个函数】
//   drawRadioAiPair()（画 AI 块）和 drawRadioNewsLines()（画新闻行）
//   必须用【同一个判据】，否则会出现「AI 块没了但 7 行也没出来」的开天窗。
static bool radioAiBlockVisible() {
    if (!aiIsFresh()) return false;
    // 播放中：只有【自取来的】数据要退让（自取在播放中已完全停掉，
    // 屏幕上的数是旧的，用户看到会以为还在更新）。
    // PC 推送来的数据在播放中照常显示 —— 这是基线行为，不改。
    if (ai.srcFromSelf && radioIsRunning()) return false;
    return true;
}

// ★ 2026-12-23：PC 推送的数据是否仍在保鲜期内。
//   用途：自取前先看这个 → PC 在线时设备完全不必发起自取（省 2 次 TLS 握手）。
//   语义与 aiApplySelfFetch() 里的「PC 优先」判定完全一致（都用 AI_FRESH_MS）。
static bool aiPcDataFresh() {
    if (!ai.valid || ai.srcFromSelf) return false;
    return (uint32_t)(millis() - ai.updatedMs) < AI_FRESH_MS;
}

// ★ 2026-12-16：诊断用 —— 灌一份假的 AI 数据并把 updatedMs 拨到【保鲜期之前】，
//   用于在几秒内复现「PC 端关掉 EXE 后 3 分钟到期」的场景（不必真等 3 分钟）。
static void aiInjectStaleForDiag() {
    memset(&ai, 0, sizeof(ai));
    ai.valid = true;
    ai.updatedMs = millis() - (AI_FRESH_MS + 1000);   // 已过期 1 秒
    snprintf(ai.minimax.balance, sizeof(ai.minimax.balance), "88.88");
    snprintf(ai.minimax.today,    sizeof(ai.minimax.today),    "0.00");
    snprintf(ai.minimax.requests, sizeof(ai.minimax.requests), "0");
    snprintf(ai.minimax.tokens,   sizeof(ai.minimax.tokens),   "0");
    snprintf(ai.minimax.win5h,    sizeof(ai.minimax.win5h),    "90");
    snprintf(ai.minimax.winWeek,  sizeof(ai.minimax.winWeek),  "71");
    snprintf(ai.minimax.reset5h,  sizeof(ai.minimax.reset5h),  "2时23分");
    snprintf(ai.minimax.resetWeek,sizeof(ai.minimax.resetWeek),"4天23时");
    snprintf(ai.deepseek.balance, sizeof(ai.deepseek.balance), "31.44");
    snprintf(ai.deepseek.today,    sizeof(ai.deepseek.today),    "0.00");
    snprintf(ai.deepseek.requests, sizeof(ai.deepseek.requests), "0");
    snprintf(ai.deepseek.tokens,   sizeof(ai.deepseek.tokens),   "0");
    snprintf(ai.gemini.balance, sizeof(ai.gemini.balance), "88.88");
    snprintf(ai.gemini.today,    sizeof(ai.gemini.today),    "0.00");
    snprintf(ai.gemini.requests, sizeof(ai.gemini.requests), "0");
    snprintf(ai.gemini.tokens,   sizeof(ai.gemini.tokens),   "0");
}
static String aiPayload;
static unsigned long lastWeather = 0;
// ★ 2026-12-14：这三个变量会被 core1 的 loopTask 写、被 core0 的 UI 任务读 → 必须 volatile
static volatile int themeIndex = 0;
static volatile int page = PAGE_HOME;
static volatile int overlay = OVERLAY_NONE;
static int bCycle = 0;   // B 单击循环：0=环境 1=引脚 2=网络
static unsigned long overlayUntil = 0;
// 网络电台状态由 radio 模块统一管理（内置 273 个蜻蜓FM 音乐台 + NVS 自定义台）
static bool apMode = false;
static ButtonState btnA = {false,0,0,0,false}, btnB = {false,0,0,0,false};
static bool bothPrev = false; static uint32_t bothDown = 0; static bool bothLongFired = false;
static int renderVersion = 0;
static void renderCurrent();
// ★ 2026-12-24【开机自动换一款主题】相关函数的提前声明。
//   定义在 renderOverlayTheme() 附近（约 6400 行），但 handleConfigSave()（约 3700 行）
//   就要用 → 必须在这里先声明，否则编译报「未声明」。
static void  applyThemeIndex(int idx, bool announce);
static void  themeStepNextOnBoot();
static bool     sThemeAuto = true;   // 是否启用「开机自动换一款」
// ★ 2026-12-16：整页重绘统一走【异步】通道，交由 core0 的 UI 任务执行。
//   理由见 requestFullRedraw() 的实现注释（core1 上整页推屏会掐断电台音频）。
static void requestFullRedraw();
// ★ 2026-12-22：AI 用量自取在 core1 写 ai 结构，core0 的 UI 任务在读 → 用画布互斥量串行化，
//   避免 UI 任务读到「改了一半」的结构（比如 balance 已新、win5h 还是旧）。
//   （定义提前到这里：aiApplySelfFetch 在 2700 行附近就要用它，
//     而它原本定义在 5000 行后的 UI 任务章节。）
static SemaphoreHandle_t xUiMutex = nullptr;    // 串行化所有画布操作
// ===== 进入 AP 配网模式 =====
// 两种入口：
//   enterApModeNow()  —— 立刻切到 AP 并起网页（只在 setup 的开机路径用，
//                         此时 WebServer 还没 begin，路由注册完再 begin，
//                         AP 网卡上的 192.168.4.1 才能真正访问到）。
//   requestApMode()   —— 置 NVS 标志 + 重启（长按 A+B / 串口 ap 命令用）。
//                         运行时切 WiFi 模式会让 WebServer 仍绑在旧网卡上，
//                         AP 网页打不开；重启后走开机路径则一切正常。
static void enterApModeNow() {
    apMode = true;
    // AP 模式下 netTask 不再发起网络请求（见 netTask 里的 apMode 判断），
    // 但已经在飞的 TLS 连接还需要时间收尾。等一下再拆 WiFi，否则
    // 硬拆射频会让 WiFi 栈状态不一致 → panic 复位（现象：刚进 AP 就重启）。
    delay(600);
    WiFi.disconnect(true);
    delay(200);

    // ===== 关键：AP 必须真正启动起来，热点才能被扫描到 =====
    // 踩过的坑（症状都是「串口打印成功，但 PC/手机扫不到 k10-screen」）：
    // 坑1：先调 WiFi.mode(WIFI_AP) 再调 WiFi.softAP()。
    //   Arduino 的 enableAP(true) 只在「模式发生变化」时才执行 mode()；
    //   而 mode() 内部才调 esp_wifi_start()。预先设成 AP 后 enableAP 判定
    //   「已经是 AP」→ 直接返回，esp_wifi_start() 从没被调用 → 从不广播。
    // 坑2：绕过 Arduino 框架直接调 esp_wifi_set_config/set_mode/start。
    //   框架内部有 _esp_wifi_started 状态标记，自己调 esp_wifi_stop()
    //   会让框架状态与驱动实际状态不一致，后续调用全返回
    //   ESP_ERR_WIFI_NOT_STOPPED (12289)，AP 起不来。
    // 正确做法（走框架 API）：
    //   mode(WIFI_OFF) 让框架彻底复位并停掉驱动 →
    //   softAPConfig() 设 IP/DHCP（内部 enableAP → mode → start）→
    //   softAP() 设 SSID 并广播。
    WiFi.mode(WIFI_OFF);
    delay(300);
    IPAddress ip(192,168,4,1);
    bool cfgOk = WiFi.softAPConfig(ip, ip, IPAddress(255,255,255,0));
    bool ok = WiFi.softAP(DEVICE_NAME);
    delay(300);
    // DHCP 是否真的起来了：esp_netif_dhcps_get_status
    esp_netif_t *apnetif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    esp_netif_dhcp_status_t dstat = ESP_NETIF_DHCP_STOPPED;
    if (apnetif) esp_netif_dhcps_get_status(apnetif, &dstat);
    Serial.printf("[ap] cfgOk=%d dhcps_status=%d apnetif=%p\n",
                  (int)cfgOk, (int)dstat, (void*)apnetif);
    // AP 到底有没有真正启动，看两处：
    //   1) WiFi.getMode() —— 应为 WIFI_MODE_AP(2)
    //   2) AP_STARTED_BIT —— IDF 收到 WIFI_EVENT_AP_START 才置位，
    //      这是「beacon 真的在广播」的直接证据。
    // 只看 softAP() 返回 true 是不够的：它只代表 set_config 成功。
    Serial.printf("[ap] softAP(%s)=%s apip=%s mode=%d started=%d stas=%d\n",
                  DEVICE_NAME, ok ? "ok" : "FAIL",
                  WiFi.softAPIP().toString().c_str(),
                  (int)WiFi.getMode(),
                  (int)((WiFi.getStatusBits() & AP_STARTED_BIT) ? 1 : 0),
                  (int)WiFi.softAPgetStationNum());
    // AP 网卡的 MAC（与 STA 不同，扫描列表里可用来确认是不是本机）
    uint8_t apmac[6] = {0};
    esp_wifi_get_mac((wifi_interface_t)WIFI_IF_AP, apmac);
    Serial.printf("[ap] apmac=%02x:%02x:%02x:%02x:%02x:%02x\n",
                  apmac[0],apmac[1],apmac[2],apmac[3],apmac[4],apmac[5]);
    // mDNS + UDP 发现：AP 模式下也开着，PC 端扫网段时能发现本机
    MDNS.end();
    if (MDNS.begin(MDNS_HOST)) MDNS.addService("http","tcp",HTTP_PORT);
    if (!gUdpReady) { if (gUdp.begin(DISCOVERY_PORT)) gUdpReady = true; }
}

// 请求进入 AP 配网模式：置标志 + 重启。
// 为什么要重启：运行时切 WiFi 模式，WebServer 的 socket 仍绑在原网卡上，
// 表现为「热点能扫到、但 192.168.4.1 打不开」。重启后走开机路径，
// WebServer 在路由注册完之后才 begin，绑定正确，网页正常。
static void requestApMode() {
    DeviceConfig cfg; configLoad(cfg);
    cfg.apMode = 1;
    configSave(cfg);
    Serial.println("[ap] flag set, rebooting into AP mode ...");
    delay(300);
    ESP.restart();
}
static void sendJson(JsonDocument &doc, int code) {
    String out; serializeJson(doc, out);
    server.send(code, "application/json", out);
}

// ===== PC 端自动发现（解决「IP 会变、换设备要改配置」）=====
// 机制：PC 端在局域网广播 UDP:8267 发送 "K10_DISCOVER"，设备应答自己的 IP 与型号。
// 好处：路由器 DHCP 重新分配 IP 后，PC 端下次推送自动找到新 IP，配置文件不用动。
static void startDiscovery() {
    if (gUdp.begin(DISCOVERY_PORT)) {
        gUdpReady = true;
        Serial.printf("[mdns] %s.local, UDP discover port %d\n", MDNS_HOST, DISCOVERY_PORT);
    } else {
        Serial.println("[mdns] UDP begin failed");
    }
    if (MDNS.begin(MDNS_HOST)) {
        MDNS.addService("http", "tcp", HTTP_PORT);
        Serial.printf("[mdns] http://%s.local\n", MDNS_HOST);
    } else {
        Serial.println("[mdns] MDNS begin failed");
    }
}
static void udpLoop() {
    if (!gUdpReady) return;
    static uint32_t last = 0;
    if (millis() - last < 50) return;      // 20Hz 轮询，够用且不占 CPU
    last = millis();
    int len = gUdp.parsePacket();
    if (len <= 0) return;
    char buf[64]; len = gUdp.read(buf, sizeof(buf)-1); buf[len] = 0;
    if (strcmp(buf, DISCOVERY_MAGIC) != 0) return;
    // 应答：IP + 型号 + 固件版本 + 设备名，PC 端据此判断「这就是那台 K10」
    char rep[192];
    snprintf(rep, sizeof(rep),
             "{\"ip\":\"%s\",\"name\":\"%s\",\"model\":\"UniHiker K10\",\"fw\":\"%s\",\"mac\":\"%s\"}",
             WiFi.localIP().toString().c_str(), DEVICE_NAME, FW_VERSION, WiFi.macAddress().c_str());
    gUdp.beginPacket(gUdp.remoteIP(), gUdp.remotePort());
    gUdp.write((const uint8_t*)rep, strlen(rep));
    gUdp.endPacket();
    Serial.printf("[mdns] discover reply -> %s\n", WiFi.localIP().toString().c_str());
}

static void sendJson(JsonDocument &doc, int code);

// ===== 颜色与位图 =====
static uint8_t sFillBuf[240*80*2];
static uint8_t sCellBuf[BIGDIGIT_H*48*2];

static inline void putPx(uint8_t *p, const lv_color_t &c) { memcpy(p, &c, sizeof(lv_color_t)); }

static void fillBitmap(int x, int y, int w, int h, uint32_t color) {
    lv_color_t c = lv_color_hex(color); int n = w*h;
    if (n > 240*80) return;
    for (int i = 0; i < n; i++) putPx(sFillBuf+i*2, c);
    k10.canvas->canvasDrawBitmap(x, y, w, h, sFillBuf);
}

static void fillScreen(uint32_t color) {
    for (int y = 0; y < SCREEN_H; y += 80) {
        int h = (y+80 <= SCREEN_H) ? 80 : (SCREEN_H-y);
        fillBitmap(0, y, SCREEN_W, h, color);
    }
}

static void drawDisc(int cx, int cy, int r, uint32_t color) {
    for (int dy = -r; dy <= r; dy++) {
        int dx = (int)sqrtf((float)(r*r-dy*dy)); if (dx < 0) dx = 0;
        fillBitmap(cx-dx, cy+dy, 2*dx+1, 1, color);
    }
}

// ===== 环形用量表（2026-12-24 AI 屏新布局）=====
// 借鉴 PhoneBox 的圆环进度条：环心放文字，外圈按「用量」顺时针填充。
//
// 【为什么自己拼位图，而不是直接用 canvasText/canvasDrawBitmap 之外的方式】
//   unihiker 的 Canvas 只有 canvasDrawBitmap / canvasText / updateCanvas 三个原语，
//   没有逐像素 API；drawDisc 只能画实心圆，画不出「空心环」也画不出「扇形」。
//   → 所以按 RGB565 在内存里拼一块 51×51 小位图，再整块 canvasDrawBitmap 贴上去
//     （与工程里 drawGlyphCell / 气象行字库是同一套路，已验证可用）。
//
// 【内存】51×51×2 = 5202 字节 —— ★ 复用工程已有的 sFillBuf[240*80*2]，
//   **不新增 .bss**（本工程红线：.bss 增量 < 2KB；单开一块环缓冲就是 +5.2KB，直接越线）。
//   sFillBuf 本来就是「一次性装一块位图 → 立刻上屏」的通用缓冲，fillBitmap 也是这么用的；
//   环绘制与 fillBitmap 都在同一 UI 任务里串行执行，用完即贴图，不会互相踩。
//
// 【角度约定】从正上方（12 点）开始顺时针增长：0% → 只有轨道；100% → 整圈填满。
//   pct < 0 表示「无数据」：只画轨道，不上色。
//
// ★ 2026-12-24 用户定稿：环心「用量」两字改用 12 号字体后，环可以画得更粗
//   （12px 字只占 12px 高，原来 16px 字把内圈挤满了）→ 外径 26、环宽 7。
#define RING_BOX    53      // 位图边长（外径 52 + 1 像素余量）
#define RING_OUTER  26      // 外半径
#define RING_STROKE 7       // 环宽

static void drawRingGauge(int cx, int cy, int pct,
                           uint32_t arcHex, uint32_t trackHex, uint32_t bgHex) {
    lv_color_t bg = lv_color_hex(bgHex);
    lv_color_t tr = lv_color_hex(trackHex);
    lv_color_t ar = lv_color_hex(arcHex);
    for (int i = 0; i < RING_BOX * RING_BOX; i++) putPx(sFillBuf + i * 2, bg);
    float frac = 0.0f;
    if (pct > 0) frac = (pct > 100) ? 1.0f : (float)pct / 100.0f;
    const float TAU = 6.2831853f;
    for (int py = 0; py < RING_BOX; py++) {
        for (int px = 0; px < RING_BOX; px++) {
            float dx = (float)(px - RING_OUTER) + 0.5f;
            float dy = (float)(py - RING_OUTER) + 0.5f;
            float d = sqrtf(dx * dx + dy * dy);
            if (d > (float)RING_OUTER || d < (float)(RING_OUTER - RING_STROKE)) continue;
            float ang = atan2f(dx, -dy);        // 正上方 = 0，顺时针为正
            if (ang < 0) ang += TAU;
            lv_color_t c = (ang / TAU <= frac) ? ar : tr;
            putPx(sFillBuf + (py * RING_BOX + px) * 2, c);
        }
    }
    k10.canvas->canvasDrawBitmap(cx - RING_OUTER, cy - RING_OUTER,
                                 RING_BOX, RING_BOX, sFillBuf);
}

static void drawGlyphCell(int x, int y, int cellW, int offX, int gw, int gh,
                          const uint8_t *glyph, uint32_t fgHex, uint32_t bgHex) {
    lv_color_t fg = lv_color_hex(fgHex), bg = lv_color_hex(bgHex);
    int stride = (gw+7)/8, cells = cellW*gh;
    for (int i = 0; i < cells; i++) putPx(sCellBuf+i*2, bg);
    for (int py = 0; py < gh; py++) {
        const uint8_t *row = glyph + py*stride;
        for (int px = 0; px < gw; px++) {
            if (offX+px >= cellW) break;
            if (row[px>>3] & (0x80>>(px&7))) putPx(sCellBuf+(py*cellW+offX+px)*2, fg);
        }
    }
    k10.canvas->canvasDrawBitmap(x, y, cellW, gh, sCellBuf);
}

static void drawBigTime(const char *hhmm, int y, uint32_t fgHex, uint32_t bgHex) {
    int total = 0;
    for (const char *p = hhmm; *p; p++) {
        int idx = (*p>='0'&&*p<='9') ? *p-'0' : (*p==':' ? 10 : -1);
        if (idx < 0) continue;
        total += (idx==10) ? kBIGDIGIT_ADV[10] : kBIGDIGIT_ADV[idx];
    }
    if (total <= 0) return;
    int x = (240-total)/2; if (x < 0) x = 0;
    for (const char *p = hhmm; *p; p++) {
        int idx = (*p>='0'&&*p<='9') ? *p-'0' : (*p==':' ? 10 : -1);
        if (idx < 0) continue;
        int w = kBIGDIGIT_W[idx], adv = (idx==10) ? kBIGDIGIT_ADV[10] : kBIGDIGIT_ADV[idx];
        drawGlyphCell(x, y, adv, (adv-w)/2, w, BIGDIGIT_H, kBIGDIGIT_TABLE[idx], fgHex, bgHex);
        x += adv;
    }
}

static int drawTempBig(float temp, int x, int y, uint32_t fgHex, uint32_t bgHex) {
    char buf[8];
    if (isnan(temp)||isinf(temp)) snprintf(buf,sizeof(buf),"--");
    else snprintf(buf,sizeof(buf),"%.0f",temp);
    int dx = x;
    for (const char *p = buf; *p; p++) {
        if (*p < '0' || *p > '9') continue;
        int w = TEMPW[*p-'0'];
        drawGlyphCell(dx, y, w+1, 0, w, TEMPDIGIT_H, TEMP_TABLE[*p-'0'], fgHex, bgHex);
        dx += w+1;
    }
    drawDisc(dx+4, y+6, 3, fgHex); drawDisc(dx+4, y+6, 1, bgHex);
    return dx+10;
}

static void drawWeatherIcon(int x, int y, int code) {
    const Theme &th = THEMES[themeIndex];
    if (code==0||code==1) {
        drawDisc(x+13,y+11,7,th.warn);
        fillBitmap(x,y+10,4,2,th.warn); fillBitmap(x+22,y+10,4,2,th.warn);
        fillBitmap(x+12,y,2,4,th.warn); fillBitmap(x+12,y+18,2,4,th.warn);
    } else if (code>=51) {
        drawDisc(x+17,y+10,8,th.sub); fillBitmap(x+9,y+17,16,9,th.sub);
        fillBitmap(x+12,y+26,2,5,th.accent); fillBitmap(x+18,y+26,2,5,th.accent); fillBitmap(x+24,y+26,2,5,th.accent);
    } else {
        drawDisc(x+9,y+12,6,th.sub); drawDisc(x+19,y+11,8,th.sub); fillBitmap(x+9,y+11,17,9,th.sub);
    }
}

// LOGO：彩色层固定，底色层取主题 bg
static uint8_t sLogoBuf[LOGO_W*LOGO_H*2];
static uint32_t sLogoTheme = 0xFFFFFFFF;
static void drawLogo(uint32_t bgHex) {
    if (sLogoTheme != (uint32_t)themeIndex) {
        sLogoTheme = (uint32_t)themeIndex;
        lv_color_t bg = lv_color_hex(bgHex);
        for (int i = 0; i < LOGO_W*LOGO_H; i++)
            if (kLogoMask[i]) memcpy(sLogoBuf+i*2, (const uint8_t*)&kLogoColor[i], 2);
            else memcpy(sLogoBuf+i*2, &bg, 2);
    }
    k10.canvas->canvasDrawBitmap(240-LOGO_W, 3, LOGO_W, LOGO_H, sLogoBuf);
}

// 取两色中点：用于把次要文字亮度降一档（比 text 暗、比 sub 亮）
static uint32_t midColor(uint32_t a, uint32_t b) {
    int r = (((a>>16)&0xFF) + ((b>>16)&0xFF)) / 2;
    int g = (((a>>8)&0xFF) + ((b>>8)&0xFF)) / 2;
    int l = ((a&0xFF) + (b&0xFF)) / 2;
    return ((uint32_t)r<<16) | ((uint32_t)g<<8) | (uint32_t)l;
}

// ============================================================
// ★ 2026-12-25【状态行双模式轮换】
// ------------------------------------------------------------
// 用户需求（逐字）：
//   「可发30秒保持显示当前页名称（如成都天气 AI用量 网络电台等）+logo，
//     60秒整行显示随机兜底鸡汤文（LOGO此时也不要了）」
//   「首页除外，其他页都按上面修改。首页保持不变」
//   「B键几页也不动」
//   「原则，少占内存且绝不能影响播放」
//
// 【参与页面】AI 用量 / Hermes-WorkBuddy / 网络电台
//   · 首页（PAGE_HOME）→ 不参与，第一行永远「成都天气 + LOGO」
//   · B 键浮层页（环境/引脚/网络/运行状态）+ 主题提示页 → 不参与
//   · AP 配网页 → 不参与
//
// 【两个阶段】
//   A 阶段（30 秒）：第一行 = 页名 + 右上角 LOGO
//   B 阶段（60 秒）：第一行 = 整行鸡汤文（16px，th.sub 色，无 LOGO）
//
// 【实现约束】
//   ① 少占内存：新增静态量仅 ~20 字节（阶段/时刻/页名指针/页名色/槽位）；
//      鸡汤文【不复制】，直接引用既有 sQuote/sQuote2/sQuote3；
//      截断用的临时缓冲放栈上。
//   ② 绝不能影响播放：阶段切换只在 core0 的 UI 任务里做（core1 是音频链路），
//      且只【局部重画第一行】（擦 y=0..23），不整页重绘 → 无 260ms 推屏开销。
//   ③ 鸡汤文 10 分钟一更新：直接复用 quoteFetch() 的既有 10 分钟节拍
//      （sQuoteUpdated 变化即内容池已更新），零新增网络请求、零新增定时器。
//
// ★ 2026-12-25【电台播放页特例：只用本地兜底，不网络取】
//   需求（用户明确）：「电台播放页，为避免一切影响，首行鸡汤文采用兜底，不网络取。」
//   实现：B 阶段取内容时按页分流 ——
//     · PAGE_RADIO          → kQuotes[随机下标]（本地 181 条兜底词库）
//                              不引用 sQuote/sQuote2/sQuote3 → 与在线抓取、
//                              用户推送彻底解耦；播放期间首行不依赖任何网络内容。
//     · PAGE_AI / PAGE_STATUS → sQuote/sQuote2/sQuote3（在线/推送内容，
//                              随 quoteFetch 的 10 分钟节拍更新）
//   代价：电台页首行不再随在线内容更新（这是刻意取舍，优先保播放）。
// ============================================================
#define ROW_PHASE_TITLE_MS 30000   // A 阶段：页名 + LOGO
#define ROW_PHASE_QUOTE_MS 60000   // B 阶段：整行鸡汤文
static uint8_t     sRowPhase   = 0;      // 0=A(标题) 1=B(鸡汤)
static uint32_t    sRowPhaseAt = 0;      // 当前阶段起始时刻
static const char *sRowTitle   = nullptr;// 当前页名（字面量，永久有效，不需拷贝）
static uint32_t    sRowTitleColor = 0;   // 页名实际颜色（已解析 th.text/dim）
static uint8_t     sRowSlot    = 0;      // 鸡汤槽位 0/1/2（在线/推送内容，AI页+状态页用）
static uint32_t    sRowSlotAt  = 0;      // 选槽时看到的 sQuoteUpdated 快照
// ★ 2026-12-25：电台页专用的本地兜底句下标（kQuotes 的索引）。
//   电台播放页的第一行鸡汤【一律用本地词库】，不引用 sQuote/sQuote2/sQuote3
//   → 与在线抓取、用户推送彻底解耦，播放期间首行不依赖任何网络内容。
static uint16_t    sRowLocalIdx = 0;     // 只存下标，不拷字符串 → 零额外 RAM 开销
static void drawStatusRow();             // 前向声明（实现见 utf8SlicePx 之后）

// titleColor=0 时用主题默认 th.text（其他页面保持原样）
static void drawBase(const char *title, uint32_t titleColor=0) {
    const Theme &th = THEMES[themeIndex];
    fillScreen(th.bg);
    // 记录页名与颜色（A 阶段局部重绘时要用；字面量永久有效，零拷贝）
    sRowTitle = title;
    sRowTitleColor = titleColor ? titleColor : th.text;
    drawStatusRow();
}

// 与库 16px 字体完全一致的像素宽度（关键：CJK 步进是 12，不是 16；ASCII 查库表）
static int fontW16(const char *s) {
    int w = 0;
    for (const uint8_t *p = (const uint8_t*)s; *p;) {
        if (*p < 0x80) { w += ASCII_GetInterval(*p, ASCII_12_A); p += 1; }
        else if ((*p & 0xE0) == 0xC0) { w += 12; p += 2; }
        else { w += 12; p += 3; }
    }
    return w;
}
static int textW16(const char *s) { return fontW16(s); }

// ===== 重置时间格式中文化（2026-12-13 用户需求）==============================
// exe 端 push_k10.py 的 _fmt_dur() 输出的是英文单位：
//     '12m'  /  '3h47m'  /  '4d23h'
// 用户要求屏幕显示中文单位：
//     第二行（5h 窗口，重置 xxm）      → "重置 47分钟"
//     第三行（周窗口，重置 xxdxxhxxm）  → "重置 4天23小时"
//
// 做法：在【设备端】做转换，exe 不改 —— exe 推什么就显示什么，只把单位中文化。
// 规则（逐段替换单位，不增不减、不补零）：
//   '12m'    → "12分钟"
//   '3h47m'  → "3小时47分钟"
//   '4d23h'  → "4天23小时"
//   非预期格式原样显示。
static void fmtResetCN(const char *src, char *dst, size_t dstSize) {
    if (!src || !src[0]) { snprintf(dst, dstSize, "--"); return; }
    if (src[0] == '-')  { snprintf(dst, dstSize, "--"); return; }
    dst[0] = 0;
    const char *p = src;
    char num[8]; int ni = 0;
    while (*p) {
        if (*p >= '0' && *p <= '9') {
            if (ni < (int)sizeof(num) - 1) num[ni++] = *p;
            p++;
        } else if (*p == 'd' || *p == 'h' || *p == 'm') {
            num[ni] = 0; ni = 0;
            char tmp[32];
            const char *unit = (*p == 'd') ? "天" : (*p == 'h') ? "小时" : "分钟";
            snprintf(tmp, sizeof(tmp), "%s%s", num, unit);
            strncat(dst, tmp, dstSize - strlen(dst) - 1);
            p++;
        } else {
            // 其它字符原样保留（如分隔符）
            char tmp[2] = { *p, 0 };
            strncat(dst, tmp, dstSize - strlen(dst) - 1);
            p++;
        }
    }
    if (!dst[0]) snprintf(dst, dstSize, "--");
}


// 重置时间短格式（省像素）："4d23h"→"4天23时"，"3h47m"→"3时47分"，"12m"→"12分"
// 电台页 AI 板块左块只有 104px 可用，长格式 "3小时47分钟" 会越界被裁，故此处用短格式。
// fmtResetCN（长格式）保持不变，AI 屏仍用长格式。
static void fmtResetShortCN(const char *src, char *dst, size_t dstSize) {
    if (!src || !src[0] || src[0] == '-') { snprintf(dst, dstSize, "--"); return; }
    int d = 0, h = 0, m = 0;
    const char *p = src;
    while (*p) {
        if (*p >= '0' && *p <= '9') {
            int v = 0;
            while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
            if (*p == 'd') { d = v; p++; }
            else if (*p == 'h') { h = v; p++; }
            else if (*p == 'm') { m = v; p++; }
            else break;
        } else p++;
    }
    if (d > 0)      snprintf(dst, dstSize, h > 0 ? "%d天%d时" : "%d天", d, h);
    else if (h > 0) snprintf(dst, dstSize, m > 0 ? "%d时%d分" : "%d时", h, m);
    else if (m > 0) snprintf(dst, dstSize, "%d分", m);
    else            snprintf(dst, dstSize, "--");
}


// ===== 余额文本中文化（2026-12-15 用户需求）=====
// PC 端 push_k10.py 推的 deepseek balance 形如 "12.34 CNY" / "-- CNY"，
// 屏幕显示 "31.44元"（单位由 CNY 改「元」，金额在块内右对齐，故不带「余」字）。
// 取不到合法数字时统一显示 "--元"，不显示 "查询失败"/"未配置 Key" 之类长文本。
static void fmtBalanceCN(const char *src, char *dst, size_t dstSize) {
    if (!src || !src[0]) { snprintf(dst, dstSize, "--元"); return; }
    // 扫到第一个数字（可能是 -- 前的负号），取连续数字与小数点
    const char *p = src;
    while (*p && !((*p >= '0' && *p <= '9') || *p == '-')) p++;
    if (!*p) { snprintf(dst, dstSize, "--元"); return; }
    char num[24]; int ni = 0;
    while (*p && ni < (int)sizeof(num) - 1 &&
           ((*p >= '0' && *p <= '9') || *p == '.' || *p == '-')) {
        num[ni++] = *p++;
    }
    num[ni] = 0;
    // 必须至少有一位数字，否则视为无效
    bool hasDigit = false;
    for (int i = 0; i < ni; i++) if (num[i] >= '0' && num[i] <= '9') hasDigit = true;
    if (!hasDigit) { snprintf(dst, dstSize, "--元"); return; }
    snprintf(dst, dstSize, "%s元", num);
}

// ===== 安全绘制 =====
// 库内部 lv_canvas_draw_text 的宽度参数恒为 240（与 x 无关），文字一旦超出右边界
// 就会写到画布缓冲区之外破坏内存。所有绘制统一走这里，先裁剪到屏幕内。
static int fitText(const char *s, char *dst, int dstSize, int avail) {
    int ci = 0, acc = 0;
    const uint8_t *p = (const uint8_t*)s;
    while (*p && ci < dstSize - 4) {
        int clen = (*p < 0x80) ? 1 : ((*p & 0xE0) == 0xC0 ? 2 : 3);
        int adv  = (*p < 0x80) ? ASCII_GetInterval(*p, ASCII_12_A) : 12;
        if (acc + adv > avail) break;
        memcpy(dst + ci, p, clen); ci += clen; acc += adv; p += clen;
    }
    dst[ci] = 0;
    return acc;
}

// 画一行文字，自动裁剪到 [x, 240)；返回实际占用宽度
static int drawText16(const char *s, int x, int y, uint32_t fg) {
    char buf[200];
    if (x < 0) x = 0;
    if (x >= SCREEN_W) return 0;
    int w = fitText(s, buf, sizeof(buf), SCREEN_W - x);
    if (buf[0]) k10.canvas->canvasText(buf, x, y, fg, k10.canvas->eCNAndENFont16, 60, false);
    return w;
}

// 同上，但额外限制最大占用宽度 maxW（用于分栏，避免长文本压到右栏）
static int drawText16Clip(const char *s, int x, int y, uint32_t fg, int maxW) {
    char buf[200];
    if (x < 0) x = 0;
    if (x >= SCREEN_W) return 0;
    int avail = SCREEN_W - x;
    if (maxW > 0 && maxW < avail) avail = maxW;
    int w = fitText(s, buf, sizeof(buf), avail);
    if (buf[0]) k10.canvas->canvasText(buf, x, y, fg, k10.canvas->eCNAndENFont16, 60, false);
    return w;
}

// 多段文字均匀排布：段间等距、整体居中，且保证不超出屏幕
static bool gLayoutDbg = false;

// 两行三列，列位固定 → 上下对齐（第一列上下对齐、第二列上下对齐、第三列上下对齐）
static void drawColPair(const char *const *r1, const char *const *r2, int y1, int y2, uint32_t fg) {
    int colW[3], sum = 0;
    for (int c = 0; c < 3; c++) {
        int w1 = fontW16(r1[c]), w2 = fontW16(r2[c]);
        colW[c] = (w1 > w2) ? w1 : w2;
        sum += colW[c];
    }
    int gap = (SCREEN_W - 8 - sum) / 2;
    if (gap < 2) gap = 2;
    if (gap > 24) gap = 24;
    int total = sum + 2 * gap;
    int x = (SCREEN_W - total) / 2; if (x < 2) x = 2;
    for (int c = 0; c < 3; c++) {
        if (!gLayoutDbg) Serial.printf("[layout col%d] x=%d w=%d gap=%d\n", c, x, colW[c], gap);
        drawText16(r1[c], x, y1, fg);
        drawText16(r2[c], x, y2, fg);
        x += colW[c] + gap;
    }
}

static void drawRowN(const char *const *segs, int n, int y, uint32_t fg) {
    int w[8], sum = 0;
    for (int i = 0; i < n; i++) { w[i] = fontW16(segs[i]); sum += w[i]; }
    int gap = (SCREEN_W - 8 - sum) / (n - 1);
    if (gap < 2) gap = 2;
    if (gap > 28) gap = 28;
    int total = sum + gap * (n - 1);
    int x = (SCREEN_W - total) / 2; if (x < 2) x = 2;
    for (int i = 0; i < n; i++) {
        if (!gLayoutDbg) Serial.printf("[layout y=%d] '%s' x=%d w=%d gap=%d\n", y, segs[i], x, w[i], gap);
        int d = drawText16(segs[i], x, y, fg);
        x += d + gap;
    }
}

static void drawClockArea(uint32_t fg, uint32_t bg) {
    struct tm tmNow; char buf[8];
    if (getLocalTime(&tmNow,0)) snprintf(buf,sizeof(buf),"%02d:%02d",tmNow.tm_hour,tmNow.tm_min);
    else snprintf(buf,sizeof(buf),":--");
    fillBitmap(0,24,240,80,bg); drawBigTime(buf,34,fg,bg);
}

// UTF-8 逐码点解码（1/2/3 字节）。注意 ° · 是 2 字节，必须单独处理。
static uint32_t utf8Next(const char *&p) {
    uint8_t b0 = (uint8_t)*p; uint32_t cp; int adv;
    if (b0 < 0x80) { cp = b0; adv = 1; }
    else if ((b0 & 0xE0) == 0xC0 && (uint8_t)p[1]) {
        cp = ((uint32_t)(b0 & 0x1F) << 6) | ((uint8_t)p[1] & 0x3F); adv = 2;
    } else if ((b0 & 0xF0) == 0xE0 && (uint8_t)p[1] && (uint8_t)p[2]) {
        cp = ((uint32_t)(b0 & 0x0F) << 12) | ((uint32_t)((uint8_t)p[1] & 0x3F) << 6) | ((uint32_t)((uint8_t)p[2] & 0x3F)); adv = 3;
    } else { cp = b0; adv = 1; }
    p += adv; return cp;
}
// 在 kWX_CHARS 中按码点查字模下标，未收录返回 -1
static int wxIndex(uint32_t cp) {
    const char *q = kWX_CHARS;
    for (int ci = 0; ci < kWX_COUNT; ci++) if (utf8Next(q) == cp) return ci;
    return -1;
}

// 12px 气象行（自定义字库 canvasDrawBitmap，之前验证可用）
// 从指定 x 起画，返回结束后的 x（便于多段排布）；字库缺字时按空格宽跳过。
static int drawWxLineAt(const char *s, int x, int y, uint32_t fgHex, uint32_t bgHex) {
    lv_color_t fg = lv_color_hex(fgHex), bg = lv_color_hex(bgHex);
    const char *p = s;
    while (*p) {
        uint32_t cp = utf8Next(p);
        int idx = wxIndex(cp);
        if (idx < 0) { idx = wxIndex(' '); if (idx < 0) continue; }  // 字库缺字：跳过，绝不越界读
        int w = kWX_W[idx];
        if (x + w > SCREEN_W) break;
        const uint8_t *gd = kWX_T + (size_t)idx * 24;
        for (int i = 0; i < w*12; i++) putPx(sCellBuf+i*2, bg);
        for (int py=0;py<12;py++) for (int px=0;px<w;px++) {
            if (gd[py*2+(px>>3)] & (0x80>>(px&7))) putPx(sCellBuf+(py*w+px)*2, fg);
        }
        k10.canvas->canvasDrawBitmap(x,y,w,12,sCellBuf); x+=w;
    }
    return x;
}
// 12px 字体的像素宽度（按字库步进表，缺字按空格 6px 估）
static int wxStrW(const char *s) {
    int w = 0;
    const char *p = s;
    while (*p) {
        uint32_t cp = utf8Next(p);
        int idx = wxIndex(cp);
        if (idx < 0) idx = wxIndex(' ');
        if (idx < 0) continue;
        w += kWX_W[idx];
    }
    return w;
}
static void drawWxLine(const char *s, int y, uint32_t fgHex, uint32_t bgHex) {
    drawWxLineAt(s, 6, y, fgHex, bgHex);
}

// ===== 半角摄氏度符号 '°'（复用首页气象行的自建 12px 位图字库）=====
// 【背景】unihiker_k10 的字库回调对所有 unicode>=128 的字符一律按 12px（汉字宽）前进，
//   而 '°'(U+00B0) 实际墨迹只有 4~5px → "3°/5°" 里 '°' 后面凭空多出 ~7px 空白。
//   首页「体感25°」看着正常，是因为首页气象行走的是本项目自建的 12px 位图字库
//   （kWX_CHARS/kWX_T，'°' 步进宽 6px，位宽精确）。
// 【做法】电台页温度行也直接从 kWX_T 取 '°' 的位图来画（半角 6px），
//   数字仍用 16px 字体 —— 字形与首页完全一致，且没有多余空白。
static const uint8_t *degWxBitmap() {
    int idx = wxIndex(0xB0);
    if (idx < 0) return nullptr;
    return kWX_T + (size_t)idx * 24;
}
static int degWxWidth() {
    int idx = wxIndex(0xB0);
    return (idx < 0) ? 6 : kWX_W[idx];
}
// 在 x 处贴一个 '°'（12px 高，与 16px 字体的字框同高），返回占用宽度
static int drawDegWx(int x, int y, uint32_t fgHex, uint32_t bgHex) {
    const uint8_t *gd = degWxBitmap();
    if (!gd) return 0;
    int w = degWxWidth();
    lv_color_t fg = lv_color_hex(fgHex), bg = lv_color_hex(bgHex);
    for (int i = 0; i < w * 12; i++) putPx(sCellBuf + i * 2, bg);
    for (int py = 0; py < 12; py++) for (int px = 0; px < w; px++) {
        if (gd[py * 2 + (px >> 3)] & (0x80 >> (px & 7))) putPx(sCellBuf + (py * w + px) * 2, fg);
    }
    k10.canvas->canvasDrawBitmap(x, y, w, 12, sCellBuf);
    return w;
}
// 含 '°' 的文本宽度（'°' 按自建字库步进宽 6px 计）
static int fontW16Wx(const char *s) {
    int w = 0;
    const uint8_t *p = (const uint8_t *)s;
    while (*p) {
        if (*p == 0xC2 && p[1] == 0xB0) { w += degWxWidth(); p += 2; }
        else {
            int clen = (*p < 0x80) ? 1 : ((*p & 0xE0) == 0xC0 ? 2 : 3);
            int adv  = (*p < 0x80) ? ASCII_GetInterval(*p, ASCII_12_A) : 12;
            w += adv; p += clen;
        }
    }
    return w;
}
// 画含 '°' 的 16px 文本：数字/汉字走 16px 字体，'°' 贴自建位图
static int drawText16Wx(const char *s, int x, int y, uint32_t fgHex, uint32_t bgHex, int maxW) {
    char seg[64];
    int si = 0, w = 0;
    const uint8_t *p = (const uint8_t *)s;
    while (*p) {
        if (*p == 0xC2 && p[1] == 0xB0) {
            if (si) {
                seg[si] = 0;
                w += drawText16Clip(seg, x + w, y, fgHex, maxW - w);
                si = 0;
            }
            w += drawDegWx(x + w, y, fgHex, bgHex);
            p += 2;
        } else {
            int clen = (*p < 0x80) ? 1 : ((*p & 0xE0) == 0xC0 ? 2 : 3);
            if (si < (int)sizeof(seg) - 4) { memcpy(seg + si, p, clen); si += clen; seg[si] = 0; }
            p += clen;
        }
    }
    if (si) { seg[si] = 0; w += drawText16Clip(seg, x + w, y, fgHex, maxW - w); }
    return w;
}

// 12px 提示行
static int hintNext(const char *&p) {
    uint8_t b0=(uint8_t)*p; uint32_t cp; int adv;
    if (b0<0x80) { cp=b0; adv=1; }
    else if ((b0&0xE0)==0xE0 && (uint8_t)p[1] && (uint8_t)p[2]) {
        cp=((b0&0x0F)<<12)|((uint32_t)((uint8_t)p[1]&0x3F)<<6)|((uint32_t)((uint8_t)p[2]&0x3F)); adv=3;
    } else { cp=b0; adv=1; }
    p+=adv; int ci=0; const char *q=kHINT_CHARS;
    while (*q) {
        uint8_t q0=(uint8_t)*q; uint32_t qcp; int qa;
        if (q0<0x80) { qcp=q0; qa=1; }
        else if ((q0&0xE0)==0xE0) { qcp=((q0&0x0F)<<12)|((uint32_t)((uint8_t)q[1]&0x3F)<<6)|((uint32_t)((uint8_t)q[2]&0x3F)); qa=3; }
        else { qcp=q0; qa=1; }
        if (qcp==cp) return ci;
        q+=qa; ci++;
    }
    return -1;
}
static int hintStrW(const char *s) { int w=0; const char *p=s; while(*p){int i=hintNext(p); if(i<0)i=1; w+=kHINT_W[i];} return w; }
static void drawHintStrY(const char *s, int x, int y, uint32_t fgHex, uint32_t bgHex) {
    const char *p=s;
    while (*p) { int idx=hintNext(p); if(idx<0)idx=1; int w=kHINT_W[idx];
        drawGlyphCell(x,y,w,0,w,12,kHINT_T+(size_t)idx*24,fgHex,bgHex); x+=w; }
}
// ★★★ 2026-12-18 通用底部提示行（12px 单行、最下面、各项间距均等）★★★
//
//   【为什么改成通用函数】
//     之前有三份几乎一样的实现（首页 / 浮层页 / 电台页），各自算各自的间距，
//     改文案时很容易漏改一处（首页那份就漏了音量的半角 %）。
//     现在统一：给一份文案数组，函数负责算宽度、平分间距、按序平铺。
//
//   【排版规则】（用户定稿）
//     · 各项间距均匀、尽量相等 → 余量平分到每两段之间
//     · 文案按用户给的字面照抄，不改字
//     · 最后一项通常是音量百分比（例：25%）
static void drawHintLineN(const char *const *m, int n, uint32_t fgHex, uint32_t bgHex) {
    if (n <= 0) return;
    if (n > 8) n = 8;
    int w[8], sum = 0;
    for (int i = 0; i < n; i++) { w[i] = hintStrW(m[i]); sum += w[i]; }
    int gap = (SCREEN_W - sum) / (n - 1);      // 余量平分 → 间距均等
    if (gap < 1) gap = 1;
    int x = 0;
    for (int i = 0; i < n; i++) {
        if (x + w[i] > SCREEN_W) break;        // 防越界
        drawHintStrY(m[i], x, 302, fgHex, bgHex);
        x += w[i] + gap;
    }
}

// 首页 / 其它非浮层页（用户 2026-12-18 定稿）
//   A切换 | B说明 | 长A主题 | 长B播放 | 双AB音量 | 25%
// 【宽度核算】（12px 字库：ASCII 6px、CJK 12px）
//   "A切换"    6+12+12     = 30
//   "B说明"    6+12+12     = 30
//   "长A主题"  12+6+12+12  = 42
//   "长B播放"  12+6+12+12  = 42
//   "双AB音量" 12+6+6+12+12= 48
//   "25%"      6+6+6       = 18
//   合计 210px，屏宽 240 → 余 30px 平分 5 段 → gap=6px（正好铺满）
static void drawHintLine(uint32_t fgHex, uint32_t bgHex) {
    char vol[8]; snprintf(vol,sizeof(vol),"%u%%",(unsigned)sVolume);
    const char *m[6] = {"A切换","B说明","长A主题","长B播放","双AB音量",vol};
    drawHintLineN(m, 6, fgHex, bgHex);
}

// ★★★ 2026-12-14 统一的底部提示行（12px 单行、最下面、间距均等）★★★
//
// 【统一后的按键语义（用户定稿）】
//   除【网络电台页】外的所有页面：
//       A 单击   → 切到下一页
//       B 单击   → 弹浮层（环境/引脚/网络/运行状态）
//       双击 A   → 增大音量   双击 B → 减小音量
//       长按 A   → 换主题
//       长按 B   → 播放 / 停止【最后停留的电台】
//   网络电台页（单独一套）：A 切页 / B 播放停止 / 长按A上切台 / 长按B下切台
//
// 【提示行文案】
//   A 键三屏（AI 用量 / Hermes·WorkBuddy）与首页同款：
//       A切换 | B说明 | 长A主题 | 长B播放 | 双AB音量 | 25%
//   B 键四屏（环境说明 / 传感器·电机 / 网络信息 / 运行状态）：
//       B切换 | 长A主题 | 长B播放 | 双AB音量 | 25%
//   网络电台页：
//       A切换 | B播放 | 长AB切台 | 三AB管理 | 双AB音量 | 25%
//   三处都走 drawHintLineN()，间距算法只有一份，不会再漏改。
//
// 【宽度核算】（12px 字库：ASCII 6px、CJK 12px）
//   首页   30+30+42+42+48+18 = 210 → 余 30 → gap 6
//   浮层   30+42+42+48+18    = 180 → 余 60 → gap 15
//   电台页 30+30+48+48+48+18 = 222 → 余 18 → gap 3
static void drawAHintLine(uint32_t fgHex, uint32_t bgHex) { drawHintLine(fgHex, bgHex); }
// B 键四屏：环境说明 / 传感器·电机 / 网络信息 / 运行状态
static void drawOverlayHintLine(uint32_t fgHex, uint32_t bgHex) {
    char vol[8]; snprintf(vol,sizeof(vol),"%u%%",(unsigned)sVolume);
    const char *m[5] = {"B切换","长A主题","长B播放","双AB音量",vol};
    drawHintLineN(m, 5, fgHex, bgHex);
}

// ★★★ 2026-12-14 网络电台页专用提示行（用户定稿）★★★
//
// 【内容】用户 2026-12-18 定稿：
//   A切换 | B播放 | 长AB切台 | 三AB管理 | 双AB音量 | 25%
//   （"三AB管理" = 三击 A/B 调台单顺序：置顶 / 后移）
//
// 【为什么单独一个函数】
//   电台页的按键语义已按用户定稿改成【电台专用】一套
//   （A 单击返回首页 / B 单击播放停止 / 长按 A 上切台 / 长按 B 下切台），
//   与其它屏的"A 切页、B 说明"完全不同 → 提示行必须跟着改，否则会误导。
//
// 【宽度核算】（12px 字库：ASCII 6px、CJK 12px）
//   "A切换"     6+12+12      = 30
//   "B播放"     6+12+12      = 30
//   "长AB切台"  12+6+6+12+12 = 48
//   "三AB管理"  12+6+6+12+12 = 48
//   "双AB音量"  12+6+6+12+12 = 48
//   "25%"       6+6+6        = 18
//   合计 222px，屏宽 240 → 余 18px 平分 5 段 → gap=3px
static void drawRadioHintLine(uint32_t fgHex, uint32_t bgHex) {
    char vol[8]; snprintf(vol,sizeof(vol),"%u%%",(unsigned)sVolume);
    const char *m[6] = {"A切换","B播放","长AB切台","三AB管理","双AB音量",vol};
    drawHintLineN(m, 6, fgHex, bgHex);
}

// 鸡汤（本地兜底词库）
// ★ 2026-12-25 扩充到 140+ 条：
//   ① 原词库只有 45 条、其中 2 条完全重复（"宝剑锋从磨砺出…"与"长风破浪会有时…"各出现两次）→ 已去重。
//   ② 原来断网兜底固定取 kQuotes[0,7,14] 三条 → 首页三槽永远那三句，重复率 100%；
//      现在改成【随机取 3 条互不相同的】（见 quotePickDistinct）。
//   ③ 条目长度控制在 8~19 个汉字：状态行整行可用宽 232px、16px 字库每字 12px
//      → 19 字以内正好一整行放得下，不会被截成"…"。
//   ④ 指针表用 const 修饰 → 整张表进 .rodata（flash），不占 RAM。
static const char * const kQuotes[] = {
    "不积跬步，无以至千里。","千里之行，始于足下。","天行健，君子以自强不息。",
    "宝剑锋从磨砺出，梅花香自苦寒来。","学如逆水行舟，不进则退。",
    "业精于勤，荒于嬉；行成于思，毁于随。","黑发不知勤学早，白首方悔读书迟。",
    "少壮不努力，老大徒伤悲。","长风破浪会有时，直挂云帆济沧海。",
    "沉舟侧畔千帆过，病树前头万木春。","会当凌绝顶，一览众山小。",
    "欲穷千里目，更上一层楼。","海内存知己，天涯若比邻。",
    "落霞与孤鹜齐飞，秋水共长天一色。","先天下之忧而忧，后天下之乐而乐。",
    "纸上得来终觉浅，绝知此事要躬行。","问渠那得清如许，为有源头活水来。",
    "山重水复疑无路，柳暗花明又一村。","不畏浮云遮望眼，自缘身在最高层。",
    "路漫漫其修远兮，吾将上下而求索。","老骥伏枥，志在千里；烈士暮年。",
    "生于忧患，死于安乐。","得道者多助，失道者寡助。",
    "富贵不能淫，贫贱不能移，威武不能屈。","锲而不舍，金石可镂。",
    "不鸣则已，一鸣惊人。","千里之堤，溃于蚁穴。",
    "己所不欲，勿施于人。","三人行，必有我师焉。",
    "知之为知之，不知为不知，是知也。","温故而知新，可以为师矣。",
    "学而不思则罔，思而不学则殆。","敏而好学，不耻下问。",
    "海阔凭鱼跃，天高任鸟飞。","世上无难事，只怕有心人。",
    "吃得苦中苦，方为人上人。","滴水穿石，绳锯木断。",
    "勿以恶小而为之，勿以善小而不为。","静以修身，俭以养德。",
    "非淡泊无以明志，非宁静无以致远。","天生我材必有用，千金散尽还复来。",
    "士不可以不弘毅，任重而道远。","岁寒，然后知松柏之后凋也。",
    "知者不惑，仁者不忧，勇者不惧。","见贤思齐焉，见不贤而内自省也。",
    "择其善者而从之，其不善者而改之。","君子欲讷于言而敏于行。",
    "独学而无友，则孤陋而寡闻。","博学而笃志，切问而近思。",
    "闻道有先后，术业有专攻。","玉不琢，不成器；人不学，不知道。",
    "十年树木，百年树人。","十年寒窗无人问，一举成名天下知。",
    "读书破万卷，下笔如有神。","书山有路勤为径，学海无涯苦作舟。",
    "读万卷书，行万里路。","尽信书，则不如无书。",
    "读书百遍，其义自见。","一日不读书，胸臆无佳想。",
    "尺有所短，寸有所长。","兼听则明，偏信则暗。",
    "居安思危，思则有备，有备无患。","靡不有初，鲜克有终。",
    "小不忍则乱大谋。","听其言，观其行。",
    "视其所以，观其所由。","察己则可以知人，察言则可以知行。",
    "君子喻于义，小人喻于利。","见利思义，见危授命。",
    "穷则独善其身，达则兼济天下。","不戚戚于贫贱，不汲汲于富贵。",
    "与其临渊羡鱼，不如退而结网。","授人以鱼，不如授人以渔。",
    "合抱之木，生于毫末。","九层之台，起于累土。",
    "泰山不让土壤，故能成其大。","河海不择细流，故能就其深。",
    "骐骥一跃，不能十步；驽马十驾。","锲而舍之，朽木不折。",
    "慎易以避难，敬细以远大。","胜不骄，败不馁。",
    "攻城不怕坚，攻书莫畏难。","贵有恒，何必三更起五更眠。",
    "有志者事竟成。","燕雀安知鸿鹄之志。",
    "穷且益坚，不坠青云之志。","乘风破浪，勇往直前。",
    "一分耕耘，一分收获。","春种一粒粟，秋收万颗子。",
    "谁知盘中餐，粒粒皆辛苦。","锄禾日当午，汗滴禾下土。",
    "冰冻三尺，非一日之寒。","绳锯木断，水滴石穿。",
    "只要功夫深，铁杵磨成针。","失败是成功之母。",
    "吃一堑，长一智。","前事不忘，后事之师。",
    "亡羊补牢，为时未晚。","塞翁失马，焉知非福。",
    "行百里者半九十。","差之毫厘，谬以千里。",
    "既来之，则安之。","心急吃不了热豆腐。",
    "欲速则不达，见小利则大事不成。","天下难事，必作于易；大事必作于细。",
    "咬定青山不放松，立根原在破岩中。","千磨万击还坚劲，任尔东西南北风。",
    "疾风知劲草，板荡识诚臣。","烈火焚烧若等闲。",
    "桃李不言，下自成蹊。","近水楼台先得月。",
    "明月松间照，清泉石上流。","行到水穷处，坐看云起时。",
    "空山新雨后，天气晚来秋。","随风潜入夜，润物细无声。",
    "野火烧不尽，春风吹又生。","春蚕到死丝方尽，蜡炬成灰泪始干。",
    "落红不是无情物，化作春泥更护花。","竹外桃花三两枝，春江水暖鸭先知。",
    "沾衣欲湿杏花雨，吹面不寒杨柳风。","等闲识得东风面，万紫千红总是春。",
    "接天莲叶无穷碧，映日荷花别样红。","千里莺啼绿映红，水村山郭酒旗风。",
    "停车坐爱枫林晚，霜叶红于二月花。","好风凭借力，送我上青云。",
    "腹有诗书气自华。","今日之我，胜昨日之我。",
    "盛年不重来，一日难再晨。","少年易老学难成，一寸光阴不可轻。",
    "莫等闲，白了少年头，空悲切。","人生百年，立于幼学。",
    "及时当勉励，岁月不待人。","岁月不居，时节如流。",
    "莫愁前路无知己，天下谁人不识君。","星光不问赶路人，时光不负有心人。",
    "努力不一定成功，但放弃一定失败。","所有的幸运，都是努力埋下的伏笔。",
    "你只管努力，剩下的交给时间。","慢慢来，比较快。",
    "心之所向，素履以往。","念念不忘，必有回响。",
    "保持热爱，奔赴山海。","热爱可抵岁月漫长。",
    "眼里有光，心中有暖。","岁月静好，现世安稳。",
    "生活明朗，万物可爱。","未来可期，万事胜意。",
    "不负遇见，不负自己。","心中有暖，四季如春。",
    "所遇皆美好，所行皆坦途。","眼里有诗，自在远方。",
    "慢慢来，一切都来得及。","心里有光，慢食清欢。",
    "日拱一卒，功不唐捐。","但行好事，莫问前程。",
    "光阴荏苒，岁月如歌。","所有的美好都在路上。",
    "不怕慢，就怕站。","心中有火，眼里有光。",
    "与其怀念，不如珍惜。","允许一切发生。",
    "与其焦虑，不如行动。","顺其自然，随遇而安。",
    "不慌不忙，也能抵达。","先完成，再完美。",
    "认真生活，快乐加倍。","把日子过成诗，把平凡过成歌。",
    "平凡的日子，也要闪闪发光。","心有繁花，生活清欢。",
    "山高路远，但行则将至。","前路浩浩荡荡，万事皆可期待。",
    "一程山水，一路收获。","落子无悔，步履不停。",
    "岁月很长，慢慢来。","温柔待己，也是一种能力。",
    "把日子过成自己想要的样子。","心向阳光，无惧悲伤。",
    "微风徐来，水波不兴。","海纳百川，有容乃大。",
    "路虽远，行则将至。","事虽难，做则必成。",
};
static const int kQuoteCount = sizeof(kQuotes)/sizeof(kQuotes[0]);

// ★ 2026-12-25：私有的 xorshift32 随机源 + 从本地词库随机挑 n 条【互不相同】的下标。
//   用途 1：断网兜底时给三个槽位取内容。
//     · 原来固定取 {0,7,14} → 首页永远是同三句，重复率 100%。
//     · 现在每次调用都重新随机挑，且保证 n 条互不相同（避免三条显示同一句）。
//   用途 2：状态行 B 阶段在三个鸡汤槽位里挑一条显示。
//   · 随机源不碰 random()/randomSeed() 的全局状态 —— 新闻热搜那处已在用 random()，
//     共用会互相污染；本函数私有的状态互不干扰。
static uint32_t quoteRandNext() {
    static uint32_t seed = 0;
    if (!seed) seed = (uint32_t)millis() ^ 0x9E3779B9u;   // 首次调用播种
    seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
    return seed;
}
static void quotePickDistinct(int n, int *out) {
    if (n > kQuoteCount) n = kQuoteCount;
    for (int i = 0; i < n; i++) {
        int tries = 0, idx = 0;
        do {
            idx = (int)(quoteRandNext() % (uint32_t)kQuoteCount);
            tries++;
        } while (tries < 16 && (idx == out[0] || (i > 1 && idx == out[1]) || (i > 2 && idx == out[2])));
        out[i] = idx;
    }
}

// ★ 2026-12-25：开机时把三个鸡汤槽位填成【随机三条】本地词库内容。
//   问题：sQuote/sQuote2/sQuote3 的编译期初值是固定三句
//     （"不积跬步…" / "千里之行…" / "天行健…"）。
//     首页第一屏要等首次 quoteFetch() 跑完才被替换 →
//     开机网络慢/断网时，那几句会一直挂在首页，重复率 100%。
//   做法：setup 早期（联网之前）先随机填三条，之后由 quoteFetch() 接管。
//   注意 sQuoteOnline 保持 false —— 这样首次 quoteFetch() 若抓不到在线内容，
//   仍会按兜底规则重新随机填，不会退回固定三句。
static void quoteInitRandomSlots() {
    int idx[3];
    quotePickDistinct(3, idx);
    utf8SafeCopy(sQuote,  QUOTE_BUF, kQuotes[idx[0]]);
    utf8SafeCopy(sQuote2, QUOTE_BUF, kQuotes[idx[1]]);
    utf8SafeCopy(sQuote3, QUOTE_BUF, kQuotes[idx[2]]);
}

// 从 JSON 字节流里直接抽取第一个 "Title":"..." 的值（跳过转义）
// 用于头条热榜：响应 132KB，不能整包进 ArduinoJson，只取开头几 KB 手工提取标题
static bool extractJsonTitle(const char *buf, size_t len, char *out, size_t outLen) {
    // ★ 2026-12-15：键名大小写都要匹配。
    //   头条热榜用 "Title"，60s 系接口（/v2/weibo、/v2/toutiao、/v2/zhihu）用 "title"，
    //   原来只认大写 → 热搜永远提取失败（设备日志 hot= 为空）。
    const size_t klen = 7;                   // "title" 含引号
    const char *p = buf;
    const char *end = buf + len;
    while (p + klen <= end) {
        // 在有界范围内查找 "title"/"Title"（不用 strstr，避免越界扫描）
        const char *hit = NULL;
        for (const char *q = p; q + klen <= end; q++) {
            if (q[0] != '"') continue;
            if (memcmp(q + 1, "title", 5) == 0 || memcmp(q + 1, "Title", 5) == 0) {
                hit = q; break;
            }
        }
        if (!hit) return false;
        p = hit + klen;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p >= end || *p != ':') continue;
        p++;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p >= end || *p != '"') continue;
        p++;
        size_t oi = 0;
        while (p < end && *p != '"') {
            if (*p == '\\' && p + 1 < end) {
                p++;                       // 跳过转义符号
                if (*p == 'u' && p + 5 < end) p += 5;   // \uXXXX
            }
            if (oi + 1 < outLen) out[oi++] = *p;
            p++;
        }
        out[oi] = 0;
        return oi > 0;
    }
    return false;
}

// ★ 2026-12-15：抽取前 maxN 个 "title"/"Title" 的值（用于热搜「前十条随机」）
//   微博热榜前 10 条标题都在响应前 ~2KB 内，4096 字节足够取到。
//   hotOut[] 同步取出对应的 "hot_value"（微博/头条有，知乎没有 → 填 0）。
static int extractJsonTitles(const char *buf, size_t len, char out[][96], int maxN,
                             long *hotOut = NULL) {
    int n = 0;
    const size_t klen = 7;                      // "title" 含引号
    const char *p = buf;
    const char *end = buf + len;
    while (p + klen <= end && n < maxN) {
        const char *hit = NULL;
        for (const char *q = p; q + klen <= end; q++) {
            if (q[0] != '"') continue;
            if (memcmp(q + 1, "title", 5) == 0 || memcmp(q + 1, "Title", 5) == 0) {
                hit = q; break;
            }
        }
        if (!hit) break;
        p = hit + klen;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p < end && *p == ':') p++;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p >= end || *p != '"') continue;
        p++;
        size_t oi = 0;
        while (p < end && *p != '"') {
            if (*p == '\\' && p + 1 < end) {
                p++;
                if (*p == 'u' && p + 5 < end) p += 5;
            }
            if (oi + 1 < sizeof(out[0])) out[n][oi++] = *p;
            p++;
        }
        out[n][oi] = 0;
        if (oi > 0) n++;
        // ★ 2026-12-15：紧随其后找 "hot_value":<数字>（微博/头条热榜有这个字段）
        //   只在接下来 200 字节内找，避免串到下一条的热度值。
        if (hotOut) {
            hotOut[n - 1] = 0;
            const char *lim = (p + 200 < end) ? p + 200 : end;
            for (const char *q = p; q + 12 <= lim; q++) {
                if (memcmp(q, "\"hot_value\"", 11) != 0) continue;
                const char *r = q + 11;
                while (r < lim && (*r == ' ' || *r == ':' || *r == '\t')) r++;
                if (r >= lim || *r < '0' || *r > '9') break;
                long v = 0;
                while (r < lim && *r >= '0' && *r <= '9') {
                    v = v * 10 + (*r - '0');
                    if (v > 2000000000L) break;
                    r++;
                }
                hotOut[n - 1] = v;
                break;
            }
        }
    }
    return n;
}

// limitBytes > 0 时只读取响应前 N 字节就断开（大响应体如头条热榜 132KB 会撑爆
// ESP32 的 String，必须限长；热榜第一条标题就在响应开头，足够拿到）
// ★ 2026-12-24：排空 HTTPClient 的 Arduino 接收缓冲（_rxBuffer）。
//   完整说明见下方定义处；此处前向声明 ——
//   fetchJsonFiltered / fetchHotTitleList 都比定义位置更靠前。
//   注意：默认实参只能出现在【定义】处，不能出现在前向声明处
//   （否则 C++ 报 "default argument given for parameter 2"）。
//   所以这里的前向声明不带默认值，调用点显式传 512。
static void drainHttpRxBuffer(WiFiClient *c, size_t maxDrain);

// ★ 2026-12-24：HTTP 请求的安全收尾（排空 + 强制关连接 + end）。
//   完整说明见下方定义处；此处前向声明 ——
//   fetchJsonFiltered / fetchHotTitleList 都比定义位置更靠前。
static void httpSafeEnd(HTTPClient &http);

// ★ 前向声明：httpChunkedRead() 的定义在 fetchJson 之后（要用到它解 chunked）。
static bool httpChunkedRead(WiFiClient *stream, String &out,
                            size_t maxBytes, uint32_t maxMs);
static bool fetchJsonFiltered(const String &url, const char *tag, char *out, size_t outLen) {
    for (int attempt=0; attempt<3; attempt++) {
        // ★ 一律走 http（明文）：这些接口都支持 http。
        //   理由：https 需要 WiFiClientSecure，构造时要从内部 SRAM 拿约 40KB 连续块
        //   （内嵌整套 mbedtls），与电台的 TLS 握手并发时互相抢内存 → 电台握手报
        //   "SSL - Memory allocation failed"（实机复现 3 次后第 4 次才成功）。
        //   这些接口不涉及敏感数据，明文足够，还省 40KB 内部 SRAM。
        bool plain=true; String u=url;
        u.replace("https://","http://"); plainClient.stop();
        HTTPClient http; http.setTimeout(10000); http.setConnectTimeout(5000);
        bool begun = http.begin(plainClient,u);
        if (!begun) { http.end(); continue; }
        http.addHeader("User-Agent","Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36");
        http.addHeader("Accept","application/json, text/plain, */*");
        int code = http.GET();
        Serial.printf("[%s] try%d%s http=%d\n",tag,attempt,plain?" plain":"",code);
        if (code==200) {
            const size_t want = 4096;
            String body; body.reserve(want + 16);
            WiFiClient *stream = http.getStreamPtr();
            uint8_t buf[512];
            while (stream->connected() && body.length() < want) {
                size_t n = stream->readBytes(buf, sizeof(buf));
                if (n == 0) break;
                size_t room = want - body.length();
                if (n > room) n = room;
                body.concat((const char*)buf, n);
            }
            // 从字节流直接抽取标题（响应被截断也不影响，标题在最前面）
            char title[192];
            bool ok = extractJsonTitle(body.c_str(), body.length(), title, sizeof(title));
            Serial.printf("[%s] extract=%d len=%u title=%s\n",tag,(int)ok,(unsigned)body.length(),ok?title:"");
            // ★ 2026-12-24：只读了前 4096 字节 → 缓冲有残留 → 先排空再 end()。
            drainHttpRxBuffer(&plainClient, 512);
            httpSafeEnd(http);
            if (ok) { snprintf(out, outLen, "%s", title); return true; }
            return false;
        }
        httpSafeEnd(http);
    }
    return false;
}

// ★ 2026-12-15：抓取热榜前 N 条标题（微博/头条/知乎热榜）。
//   用途：热搜在前十条里随机挑一条显示（用户需求）。
//   注意：响应体只读前 4096 字节 —— 微博热榜前 10 条标题都在前 ~2KB 内。
static int fetchHotTitleList(const String &url, const char *tag,
                              char out[][96], int maxN, long *hotOut = NULL) {
    for (int attempt = 0; attempt < 3; attempt++) {
        bool plain = true; String u = url;
        u.replace("https://", "http://"); plainClient.stop();
        HTTPClient http; http.setTimeout(10000); http.setConnectTimeout(5000);
        bool begun = http.begin(plainClient, u);
        if (!begun) { http.end(); continue; }
        http.addHeader("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36");
        http.addHeader("Accept", "application/json, text/plain, */*");
        int code = http.GET();
        Serial.printf("[%s] try%d%s http=%d\n", tag, attempt, plain ? " plain" : "", code);
        if (code == 200) {
            const size_t want = 4096;
            String body; body.reserve(want + 16);
            WiFiClient *stream = http.getStreamPtr();
            uint8_t buf[512];
            while (stream->connected() && body.length() < want) {
                size_t n = stream->readBytes(buf, sizeof(buf));
                if (n == 0) break;
                size_t room = want - body.length();
                if (n > room) n = room;
                body.concat((const char*)buf, n);
            }
            int cnt = extractJsonTitles(body.c_str(), body.length(), out, maxN, hotOut);
            Serial.printf("[%s] titles=%d len=%u first=%s\n", tag, cnt,
                          (unsigned)body.length(), cnt > 0 ? out[0] : "");
            // ★ 2026-12-24：本函数只读前 4096 字节就停 → 响应体【必然有残留】
            //   在 Arduino 的 _rxBuffer 里 → http.end() 的 flush() 会打
            //   [E] flush(): fail on fd N, errno: 11。先排空再 end()。
            drainHttpRxBuffer(&plainClient, 512);
            httpSafeEnd(http);
            return cnt;
        }
        httpSafeEnd(http);
    }
    return 0;
}

// ★ 2026-12-24：排空 HTTP 连接的残留数据，消除 end() 时的噪音报错：
//     [E][WiFiClient.cpp:517] flush(): fail on fd 50, errno: 11, "No more processes"
//
// 【根因（已读框架源码逐行确认，不是猜测）】
//   · HTTPClient::disconnect()：
//         if(_client->available() > 0) { _client->flush(); }
//   · WiFiClient::available() → _rxBuffer->available()
//     → 内部是 lwip_ioctl(_fd, FIONREAD, &count)
//       即【内核 socket 里还有多少字节可读】。
//   · WiFiClient::flush() 的循环体：
//         recv(fd(), buf, toRead, MSG_DONTWAIT)
//       也是读内核 socket。
//   → 两者本应一致，但 WiFiClientRxBuffer::fillBuffer() 会抢先用
//     recv(..., MSG_DONTWAIT) 把内核数据搬进 Arduino 自己的 _buffer，
//     于是 FIONREAD 报告的字节数与内核实际可读字节数出现偏差
//     → flush() 认为「还有 a 字节」，实际 recv 立刻返回 -1
//     → errno = 11(EAGAIN) → 打出上面这条 [E]，并 stop() 掉连接。
//   这条报错是【框架的缓冲区语义错配】，
//   与本工程请求逻辑无关，也【不是】本次 HTTPS 改动引入的
//   （改动前 logs/radio_restore.log:156 与本次 playing.log:1314 完全相同）。
//
// 【修法】
//   参照框架自己的做法（HTTPClient::connect() 里就有这一行）：
//       while(_client->available() > 0) { _client->read(); }
//   在 end() 之前把残留读干净 → available() 变 0
//   → disconnect() 里的 `if(_client->available() > 0)` 不成立
//   → flush() 根本不会被调用 → 不再报错。
//
//   ★ 关键：必须用【client 本身】而不是 http.getStreamPtr()——
//     getStreamPtr() 在 connected()==false 时返回 nullptr 并打
//     "[W] getStreamPtr(): not connected"（实测已出现），拿不到就排不了。
//     所以本函数直接接收 WiFiClient*（本工程统一用 plainClient 这个实例）。
//
//   ★ 用 read()（单字节）而不是 readBytes()：
//     read() 走 _rxBuffer->read()，与 available() 的 FIONREAD 口径一致，
//     排空后 available() 必然归零；readBytes() 有等待语义，
//     在对端已关闭时可能白等一个超时周期。
static void drainHttpRxBuffer(WiFiClient *c, size_t maxDrain) {
    if (!c) return;
    size_t drained = 0;
    while (drained < maxDrain) {
        if (c->available() <= 0) break;     // 与 flush() 同口径：内核可读字节
        if (c->read() < 0) break;            // 读一个字节推进 _buffer 的 _pos
        drained++;
    }
}
// ★ 2026-12-24：HTTP 请求的安全收尾 —— 排空 + 强制关连接 + end()。
//
// 【为什么光排空还不够（第二版失败的教训）】
//   实机验证：加排空后 [E] flush(): fail 依旧出现 3 次。
//   读框架源码逐行确认了真正的错配根源（比第一版的判断更深一层）：
//
//   · WiFiClientRxBuffer::available()
//         return _fill - _pos + r_available();
//     = 【Arduino 私有 _rxBuffer 里还没读的字节】+【内核 socket 里可读的字节】
//     （r_available() 内部是 lwip_ioctl(FIONREAD)）
//
//   · WiFiClient::flush() 的循环体：
//         res = recv(fd(), buf, toRead, MSG_DONTWAIT);
//     只从【内核 socket】读，一个字节都不碰 Arduino 私有 _rxBuffer。
//
//   → 两者口径不一致，就是这条噪音报错的根源：
//     ① 限长读取（我们只读响应前 4096 字节）：服务器还有几十 KB body 在途，
//        available() 的快照值 > 实际此刻能 recv 到的量，
//        recv 读空后 → EAGAIN(11) → [E] flush(): fail on fd N, errno: 11
//        → 框架还会 stop() 掉这个连接。
//     ② body 读完了，但 fillBuffer() 一次 recv 最多搬 1436 字节进私有
//        _rxBuffer，最后一次读取只消费了其中一部分 → 私有 buffer 有残留
//        → available() 仍 > 0，而内核已空 → 同样 EAGAIN。
//
// 【根治办法】
//   end() 之前先把 socket 关掉：plainClient.stop() 让 connected() 返回 false
//   → HTTPClient::disconnect() 走 else 分支（"tcp is closed"）
//   → 根本不会调用 flush() → 这条噪音报错彻底消失。
//   限长读取本来就【故意】不读完剩余 body，直接丢弃符合语义；
//   读完整个 body 的场景也已经把内容取走了，丢弃残余同样无害。
//
//   drainHttpRxBuffer() 仍保留：先把能读的读干净，属于礼貌清理，
//   也顺带保证 plainClient.stop() 之前不残留半截数据。
static void httpSafeEnd(HTTPClient &http) {
    drainHttpRxBuffer(&plainClient, 512);   // 尽量读干净
    plainClient.stop();                      // ★ 关键：让 end() 跳过 flush()
    http.end();
}

static bool fetchJson(const String &url, JsonDocument &doc, const char *tag, bool browserUA=false, size_t limitBytes=0) {
    for (int attempt=0; attempt<3; attempt++) {
        // ★ 一律走 http（明文）：这些接口都支持 http。
        //   理由：https 需要 WiFiClientSecure，构造时要从内部 SRAM 拿约 40KB 连续块
        //   （内嵌整套 mbedtls），与电台的 TLS 握手并发时互相抢内存 → 电台握手报
        //   "SSL - Memory allocation failed"（实机复现 3 次后第 4 次才成功）。
        //   这些接口不涉及敏感数据，明文足够，还省 40KB 内部 SRAM。
        bool plain=true; String u=url;
        u.replace("https://","http://"); plainClient.stop();
        HTTPClient http; http.setTimeout(10000); http.setConnectTimeout(5000);
        bool begun = http.begin(plainClient,u);
        if (!begun) { http.end(); continue; }
        if (browserUA) {
            http.addHeader("User-Agent","Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36");
            http.addHeader("Accept","application/json, text/plain, */*");
        }
        int code = http.GET();
        Serial.printf("[%s] try%d%s http=%d\n",tag,attempt,plain?" plain":"",code);
        if (code==200) {
            String body;
            if (limitBytes > 0) {
                // ★ 限长读取。关键：用 Content-Length 精确界定要读多少，
                //   否则读满 limitBytes 后还会多调一次 readBytes()，
                //   对方 keep-alive 不再发数据 → 这一读阻塞满 socket 超时（10s），
                //   net 任务被卡住 → IDLE 任务拿不到 CPU → task_wdt 崩溃复位。
                //   （实机复现：换成 http 直返 200 的热点源后必崩）
                int clen = http.getSize();          // Content-Length，-1 表示未知
                size_t want = limitBytes;
                if (clen > 0 && (size_t)clen < want) want = (size_t)clen;
                body.reserve(want + 16);
                WiFiClient *stream = http.getStreamPtr();
                uint8_t buf[512];
                uint32_t t0 = millis();
                while (body.length() < want) {
                    size_t room = want - body.length();
                    size_t n = stream->readBytes(buf, (room < sizeof(buf)) ? room : sizeof(buf));
                    if (n == 0) break;               // 对端关闭或超时
                    body.concat((const char*)buf, n);
                    if (millis() - t0 > 8000) break; // 兜底：最多读 8 秒
                }
            } else {
                // ★ 2026-12-24：不再用 http.getString()。
                //   原因：getString() → writeToStream() 读完 body 后【内部】会调
                //   disconnect(true) → flush() → 在我们有机会收尾之前就必然打出
                //   [E] flush(): fail on fd N, errno: 11
                //   （available() 与 flush 的 recv 两个口径错配，见 httpSafeEnd 注释）。
                //   实机证据：weather / aqi 这两条走 getString 的路径，
                //   报错出现在下面那行 parse= 打印【之前】→ 正是框架内部触发。
                //
                //   改成自己读，读完交给 httpSafeEnd() 统一收尾。
                //   本函数的非限长调用者只有 weather(~1KB) / aqi(~360B)。
                //   ★ 但要注意传输编码：getStreamPtr() 给的是【未解码的原始字节流】，
                //     若响应是 chunked（Content-Length 未知，getSize() 返回 -1），
                //     原始流里夹着「块长\r\n内容\r\n」→ 直接当 JSON 解析必然失败
                //     （实测 weather/aqi 的 parse=InvalidInput 就是这个原因）。
                //   → 所以按 getSize() 分两路：chunked 用项目已有的 httpChunkedRead()，
                //     有 Content-Length 的按长度读。
                int clen = http.getSize();           // Content-Length，-1 表示 chunked
                // ★ 只预留 4KB：weather/aqi 都是几百字节级的小 JSON，
                //   没必要预留 64KB（这台设备的堆要留给电台解码）。
                //   String 在需要时会自动增长。
                body.reserve(4096);
                WiFiClient *stream = http.getStreamPtr();
                if (stream) {
                    if (clen < 0) {
                        httpChunkedRead(stream, body, 65536, 8000);
                    } else {
                        size_t want = (size_t)clen;
                        if (want > 65536) want = 65536;
                        uint8_t buf[512];
                        uint32_t t0 = millis();
                        while (body.length() < want) {
                            size_t room = want - body.length();
                            size_t n = stream->readBytes(buf, (room < sizeof(buf)) ? room : sizeof(buf));
                            if (n == 0) break;               // 对端关闭或超时
                            body.concat((const char*)buf, n);
                            if (millis() - t0 > 8000) break; // 兜底：最多读 8 秒
                        }
                    }
                }
            }
            DeserializationError err = deserializeJson(doc, body);
            Serial.printf("[%s] parse=%s len=%u\n",tag,err.c_str(),(unsigned)body.length());
            // ★ 2026-12-24：先排空接收缓冲再 end()，否则 end()→flush() 会打
            //   [E] flush(): fail on fd N, errno: 11（框架缓冲区语义错配，详见
            //   drainHttpRxBuffer 的注释）。
            drainHttpRxBuffer(&plainClient, 512);
            httpSafeEnd(http); return !err;
        }
        httpSafeEnd(http);
    }
    return false;
}

static void fetchWeather() {
    if (WiFi.status()!=WL_CONNECTED) return;
    String url = "https://api.open-meteo.com/v1/forecast?latitude=";
    url += String(CITY_LAT,4) + "&longitude=" + String(CITY_LON,4);
    url += "&current=temperature_2m,apparent_temperature,relative_humidity_2m,weather_code,wind_speed_10m,pressure_msl";
    url += "&daily=temperature_2m_max,temperature_2m_min,precipitation_sum,precipitation_probability_max,sunrise,sunset,uv_index_max";
    url += "&forecast_days=2&timezone=Asia%2FShanghai";
    JsonDocument doc;
    if (fetchJson(url,doc,"weather")) {
        weather.temp = doc["current"]["temperature_2m"]|NAN;
        weather.apparent = doc["current"]["apparent_temperature"]|NAN;
        weather.humidity = doc["current"]["relative_humidity_2m"]|NAN;
        weather.wind = doc["current"]["wind_speed_10m"]|NAN;
        weather.pressure = doc["current"]["pressure_msl"]|NAN;
        weather.code = doc["current"]["weather_code"]|-1;
        weather.updated = millis();
        JsonArray dMax=doc["daily"]["temperature_2m_max"], dMin=doc["daily"]["temperature_2m_min"],
                 dPrecip=doc["daily"]["precipitation_sum"],
                 dPop=doc["daily"]["precipitation_probability_max"],
                 dUv=doc["daily"]["uv_index_max"],
                 dSunrise=doc["daily"]["sunrise"], dSunset=doc["daily"]["sunset"];
        if (dMax.size()>=2) {
            weather.todayMax=dMax[0]|NAN; weather.todayMin=dMin[0]|NAN;
            weather.tomorrowMax=dMax[1]|NAN; weather.tomorrowMin=dMin[1]|NAN;
            weather.todayPrecip=dPrecip[0]|NAN; weather.tomorrowPrecip=dPrecip[1]|NAN;
            weather.todayPop=dPop[0]|-1; weather.tomorrowPop=dPop[1]|-1;
            weather.uvToday=dUv[0]|NAN; weather.uvTomorrow=dUv[1]|NAN;
            const char *sr=dSunrise[0]|"", *ss=dSunset[0]|"";
            if (strlen(sr)>=5){strncpy(weather.todaySunrise,sr+11,5);weather.todaySunrise[5]=0;}
            if (strlen(ss)>=5){strncpy(weather.todaySunset,ss+11,5);weather.todaySunset[5]=0;}
            const char *sr2=dSunrise[1]|"", *ss2=dSunset[1]|"";
            if (strlen(sr2)>=5){strncpy(weather.tomorrowSunrise,sr2+11,5);weather.tomorrowSunrise[5]=0;}
            if (strlen(ss2)>=5){strncpy(weather.tomorrowSunset,ss2+11,5);weather.tomorrowSunset[5]=0;}
        }
    }
    String aqiUrl = "https://air-quality-api.open-meteo.com/v1/air-quality?latitude=";
    aqiUrl += String(CITY_LAT,4)+"&longitude="+String(CITY_LON,4)+"&current=us_aqi,pm2_5&timezone=Asia%2FShanghai";
    JsonDocument aqiDoc;
    if (fetchJson(aqiUrl,aqiDoc,"aqi")) { weather.aqi = aqiDoc["current"]["us_aqi"]|-1; weather.pm25 = aqiDoc["current"]["pm2_5"]|NAN; }
    lastWeather = millis(); renderVersion++;
    Serial.printf("[weather] temp=%.1f code=%d aqi=%d uv=%.1f/%.1f pm25=%.1f\n",weather.temp,weather.code,weather.aqi,weather.uvToday,weather.uvTomorrow,weather.pm25);
}

// 在线获取三条不重复鸡汤：最多 10 轮，撞车/失败就继续取，除非够 3 条否则不退回本地
//
// ★★★ 2026-12-13 用户需求：取鸡汤逻辑重构 ★★★
//   ① 取样间隔：一小时 → 十分钟（见 netTask）
//   ② 开机就要有 4 行兜底（3 行汤 + 1 行热点）
//   ③ exe 推送后，【推送内容】占的行数决定在线还要取几条：
//        推送只占 1 行  → 在线取 2 条（若其中一条能占 2 行，则只取 1 条）
//        推送占 2 行以上→ 在线只取 1 条
//   ④ 第 4 行固定为【当前热点热搜】（sNews），不参与汤区填充
//
// 汤区共 3 行（第 1~3 行），第 4 行是热点。
// 用「槽位」模型统一处理：槽位 = 一条可折成 1~2 行的鸡汤。
static int utf8SlicePx(const char *src, char *dst, size_t dstSize, int maxPx, int *consumed);
static int wrapByWidth(const char *src, char *out, int maxRows, int rowBytes,
                       int *starts, bool *overflow);
// 计算一段文本在屏幕上占几行（最多 maxRows 行）
static int quoteLineCount(const char *s, int maxRows) {
    if (!s || !s[0]) return 0;
    char tmp[8][128];
    return wrapByWidth(s, &tmp[0][0], maxRows, 128, nullptr, nullptr);
}
// ★ 2026-12-24：单条鸡汤的抓取结果
struct QuoteItem {
    char text[QUOTE_BUF];   // 正文 + " — 出处"
    char from[48];          // 出处（纯 http 源没有出处）
};

// ★ 2026-12-24：从一个源抓一条鸡汤
//   mode 0 = HTTPS（TLS，走 ai_fetch 的 PSRAM TLS 通道，根证书 ISRG Root X1）
//   mode 1 = HTTP （纯明文，零 TLS 成本）
//   返回 true = 成功取到一条（已写入 out）。
static bool quotePullOnce(int mode, const char *url, const char *tag, QuoteItem &out) {
    JsonDocument doc;
    const char *txt  = "";
    const char *from = "";
    if (mode == 0) {
        // TLS 路径：先做内存门槛检查（内部 SRAM ≥6KB、PSRAM ≥64KB）
        //   门槛值与 AI 自取共用（ai_fetch.h 的 AI_FETCH_HEAP_MIN / AI_FETCH_PSRAM_MIN）。
        if (!aiFetchHeapOk()) {
            Serial.printf("[%s] 内存不足，跳过 TLS\r\n", tag);
            return false;
        }
        if (!aiHttpsGetJson(url, doc, AI_CA_ISRG)) {
            Serial.printf("[%s] TLS 取数失败\r\n", tag);
            return false;
        }
        txt  = doc["hitokoto"] | "";
        from = doc["from"]     | "";
    } else {
        // 明文路径：fetchJson 对本来就是 http 的 URL 不会再改协议
        //   （它的 https→http 降级只对本来就是 https 的 URL 有影响）。
        //   limitBytes=2048：60s 的响应实测 Content-Length=232，足够且防超长。
        if (!fetchJson(url, doc, tag, true, 2048)) return false;
        // 60s 的结构：{"code":200,"data":{"index":N,"hitokoto":"..."}} —— 无 from 字段。
        txt  = doc["data"]["hitokoto"] | "";
        from = "";
    }
    if (!txt[0]) return false;
    size_t tl = strlen(txt);
    if (tl == 0 || tl >= 180) return false;   // 太长的放不下（QUOTE_BUF=256，还要留出处的余量）
    utf8SafeCopy(out.text, sizeof(out.text), txt);
    out.from[0] = 0;
    if (from[0] && strlen(from) < 40) {
        utf8SafeCopy(out.from, sizeof(out.from), from);
        strncat(out.text, " — ", sizeof(out.text) - strlen(out.text) - 1);
        strncat(out.text, out.from, sizeof(out.text) - strlen(out.text) - 1);
    }
    return true;
}

static void quoteFetch() {
    // 用户手动推送的鸡汤 30 分钟内不被在线内容覆盖（否则推送完立刻看不见）
    bool pushed = (gQuotePushedAt && millis() - gQuotePushedAt < 30UL * 60UL * 1000UL);
    // 推送内容占了汤区几行（决定在线还要补几行）
    // ★ 汤区共 4 行（y=226/244/262/280），【热点热搜】是内容流的最后一项：
    //     鸡汤填不满 4 行时热点顺势显示在剩下的一行；填满了热点就不显示。
    //   needRows = 4 - 推送行数 → 在线内容补齐到 4 行。
    //   槽位天然限制了条数：推送时 sQuote 被占，在线只有 sQuote2/sQuote3 两个槽位。
    //   于是自然得到用户描述的三种情形：
    //     · 推送 1 行 + 在线 2 条各 1 行 → 3 行 → 第 4 行显示热点
    //     · 推送 1 行 + 在线 1 条占 2 行 → 3 行 → 第 4 行显示热点
    //     · 推送 2 行 + 在线 2 条各 1 行 → 4 行 → 热点不显示
    //     · 推送 2 行 + 在线 1 条占 2 行 → 4 行 → 热点不显示
    //     · 推送 3 行 + 在线 1 条 1 行   → 4 行 → 热点不显示
    int pushedRows = pushed ? quoteLineCount(sQuote, 4) : 0;
    int needRows = 4 - pushedRows;          // 汤区还差几行
    if (needRows < 0) needRows = 0;

    // 在线内容的落地槽位：推送时不动 sQuote（保留推送内容），只填 sQuote2/sQuote3
    // ★ 修正：原来写 {sQuote2, sQuote2, sQuote3}，前两个槽位指向同一 buffer，
    //   第 2 条在线内容会覆盖第 1 条，sQuote3 永远拿不到在线内容。
    char *slots[3];
    int   slotIdx[3];       // 对应的 sQuoteOnline 下标（0=sQuote 1=sQuote2 2=sQuote3）
    int slotMax;
    if (pushed) { slots[0]=sQuote2; slotIdx[0]=1; slots[1]=sQuote3; slotIdx[1]=2; slotMax=2; }
    else        { slots[0]=sQuote;  slotIdx[0]=0; slots[1]=sQuote2; slotIdx[1]=1;
                  slots[2]=sQuote3; slotIdx[2]=2; slotMax=3; }
    int slot = 0;
    int gotThis = 0;                        // 本轮实际取到的条数
    int filledRows = 0;                     // 已补齐的汤区行数

    // ★★ 2026-12-24【本函数即全工程唯一的「电台 × HTTPS」互斥点】★★
    //   全工程只保留这一个互斥：仅「鸡汤 TLS 主源」与电台拉流互斥。
    //   · 其余 5 个抓取（天气 / 空气质量 / 新闻 / 热搜 / 每日微语）全是明文 http，
    //     零 TLS 握手、零内部 SRAM 争抢 → 电台播放期间照常刷新，
    //     不像早前「整轮互斥」那样把整轮外网请求一起挡掉（那会让新闻停止刷新）。
    //   · 电台忙时走纯 http 源（无出处）是【可接受的】——
    //     用户明确表示「播放期鸡汤不一定要保留带出处的内容」，
    //     用零 TLS 成本的 http 源换一次更新，比中止更新更符合预期。
    const char *srcUrl[2] = { "https://v1.hitokoto.cn/", "http://60s.b23.run/v2/hitokoto" };
    const char *srcTag[2] = { "quoteTLS", "quoteHTTP" };
    bool radioBusy = radioIsRunning() || radioFetchActive();
    int order[2];
    int nSrc;
    if (radioBusy) { order[0] = 1; nSrc = 1; }               // 电台忙 → 只用纯 http
    else           { order[0] = 0; order[1] = 1; nSrc = 2; } // 电台停 → TLS 优先

    Serial.printf("[quotes] fetch: pushed=%d pushedRows=%d need=%d radioBusy=%d srcs=%d\r\n",
                  (int)pushed, pushedRows, needRows, (int)radioBusy, nSrc);

    int cur = order[0];
    int guard = 0;
    while (slot < slotMax && filledRows < needRows && guard++ < 12) {
        QuoteItem item;
        if (!quotePullOnce(cur, srcUrl[cur], srcTag[cur], item)) {
            if (cur != order[nSrc - 1]) {
                // 主源失败 → 降级到备用源（同一轮里不再回头重试主源）
                cur++;
                Serial.printf("[quotes] %s 失败，降级到 %s\r\n", srcTag[cur-1], srcTag[cur]);
                continue;
            }
            Serial.printf("[quotes] 全部源失败 → 保留原有内容\r\n");
            break;
        }
        // 与本轮已取的其它条比较，重复则继续重取（不写缓冲）
        bool dup=false;
        for (int i=0;i<slot;i++) if (strcmp(item.text,slots[i])==0) { dup=true; break; }
        if (!pushed && slot==0 && strcmp(item.text,sQuote)==0) dup=true;  // 别把上一轮的 sQuote 再取一遍
        if (dup) continue;
        utf8SafeCopy(slots[slot], QUOTE_BUF, item.text);
        sQuoteOnline[slotIdx[slot]] = true;
        slot++;
        gotThis++;
        // 这一条占几行？占 2 行的话，后面就不用再取了
        int rows = quoteLineCount(slots[slot-1], 2);
        if (rows < 1) rows = 1;
        filledRows += rows;
    }
    // ★ 2026-12-25：兜底规则改为【只补从未装过内容的槽位】
    //   改动前是无条件用本地词库覆盖 → 首页被固定成
    //   「不积跬步 / 少壮不努力 / 纸上得来」三句且永不变化。
    //   现在：已经装过在线/推送内容的槽位一律【保留原内容】，
    //   只有从未装过内容的槽位（开机初值）才用本地词库补齐。
    // ★ 2026-12-25：本地词库从【固定 {0,7,14}】改为【随机取互不相同的 n 条】。
    //   固定索引 → 断网时首页永远只有那三句，重复率 100%；
    //   现在每轮（10 分钟）重新随机挑，词库已扩到 180+ 条 → 重复率大幅下降。
    int localIdx[3] = {0,0,0};
    quotePickDistinct(slotMax, localIdx);
    for (int i=0;i<slotMax;i++) {
        if (sQuoteOnline[slotIdx[i]]) continue;
        utf8SafeCopy(slots[i], QUOTE_BUF, kQuotes[localIdx[i]%kQuoteCount]);
    }
    sQuoteUpdated = millis();
    Serial.printf("[quotes] got=%d online=%d%d%d filledRows=%d need=%d\r\n",
                  gotThis, (int)sQuoteOnline[0], (int)sQuoteOnline[1], (int)sQuoteOnline[2],
                  filledRows, needRows);
}

// ★ 2026-12-25：原来的 quoteFallback() 已删除。
//   它是一个【无任何调用点】的死函数（三个索引 sQuoteIdx/sQuote2Idx/sQuote3Idx
//   只被它自己用），功能是「按 +1 顺序轮换本地词库填三个槽位」。
//   现在这套需求由 quotePickDistinct() / quoteInitRandomSlots() 接管：
//   开机随机填三条 + quoteFetch() 兜底随机填三条，都是随机且互不相同，
//   比顺序轮换的重复率更低。留着旧函数只会让人误以为有两套兜底逻辑。

// ===== 热点新闻 + 每日微语（作为鸡汤补充行）=====
// ★ 开机兜底：第 4 行固定是【当前热点热搜】，必须有初始值，
//   否则网络未就绪时第 4 行是空白（用户要求「开机就要有 4 行兜底」）。
static char sNews[192] = "热点加载中…";
static char sTip[128] = "";
// ★ 2026-12-16 重构：电台页新闻区（3 行 / 7 行）统一的数据池
//   sCandT[i] = 第 i 条候选新闻的【标题】（≤12 个汉字）
//   sCandS[i] = 第 i 条候选新闻的【摘要】（≤32 个汉字，允许一段话占 1~3 行）
//   sCandCount = 本轮候选条数（最多 4）
//   sNewsRound = 轮次游标（每 10 分钟 +1）：渲染时从 sNewsRound 处开始取，
//                所以每一轮屏幕上必定是「下一批」新闻，不会反复播同一条旧闻。
//   候选来源：① 60s 每日简报（当天更新，「小标题：说明」天然带摘要）
//            ② 知乎热榜（带 detail 摘要，只收近 3 天的条目）
// ★ 2026-12-17 用户定稿：池 6 → 5 → **4**（方案 B：池子与响应体一起缩）
//   实测（tools/_pool3_faithful.py，忠实复刻当前固件；真实 30 条滑窗 26 组）：
//     池=3 → 填满 6 行 83%（平均 5.8 行）
//     池=4 → 填满 6 行 92%~96%（平均 6.0 行）★ 选定
//     池=5 → 填满 6 行 100%（平均 6.0 行）
//   ★ 关键认知：每条「标题+摘要」实际占 **2~6 行**（不固定 2 行）——
//     长新闻 2 条就撑满 6 行，短新闻连着来 3 条都填不满。
//     所以「6 行最多 3 条」不成立，池子必须留冗余。
//   ★ 池 4 + page_size=5：抓 5 条 → 过滤后 5 条全可用（零丢弃）→ 池取前 4 条。
//     实测【抓更多条不改善填满率】（ps=5/6/7 都是 92%）—— 瓶颈是池容量不是抓取量，
//     所以 ps=5 是最优（响应体最小）。
//   · 静态占用：4×(56+312)=1472B，比 5 条的 1840B【省 368B .bss】。
#define NEWS_CAND_MAX  4       // 候选池容量
#define NEWS_TITLE_CHARS 18    // 标题最多 18 个汉字（18×3=54B，标题缓冲 56B 刚好装下）
// ★ 2026-12-16 用户定稿 v2：「标题（空两个）摘要，精简压缩过的摘要一条能显示多少
//   就多少，不切断，撑不满六行就加第二条」
//   → 一条新闻 = 标题 + 两个空格 + 摘要 连成【一段连续文字】，按像素折行铺满 6 行
//     （行1 是热搜，行2~行7 共 6 行给新闻）。屏幕一行 20 个汉字，6 行 = 120 字；
//     标题最多 18 字 + 两个空格，所以摘要预算给 100 字 —— 18+2+100 = 120 字，
//     正好落在 6 行以内，【一条就能铺满且不需要裁】；渲染层另有兜底：
//     万一放不下，只裁到【可用行内最后一个完整句】，绝不切断、绝不加省略号。
//   ★ 代价控制（比上一版更省 RAM）：候选池从 8 条缩到 6 条，摘要缓冲 312B/条
//     6×(56+312) = 2208B，比原来 8×(56+312) = 2944B 【省了 736B】。
#define NEWS_SUM_CHARS  100    // 摘要最多 100 个汉字（100×3=300B）
#define NEWS_SUM_BUF   312    // 摘要缓冲字节数（100 汉字 + 结尾余量）
static char sHot[192] = "";
// ★ 2026-12-17 诊断用：sHot/sNews 最后一次写入的时刻（只记录，不影响任何逻辑）
static uint32_t sHotUpdatedMs = 0;
static char sCandT[NEWS_CAND_MAX][56];          // 标题 14 汉字 = 42B
static char sCandS[NEWS_CAND_MAX][NEWS_SUM_BUF]; // 摘要 100 汉字 = 300B
static int  sCandCount = 0;
// 实时段长度：池子前 sCandLive 条来自「分钟级更新」的源（新浪 7×24），
// 渲染时永远优先取这几条最新的；后面的稳定段（60s 简报 / 知乎）按轮次游标轮换。
static int  sCandLive = 0;
// 轮次游标：每轮 +1，用于跨源轮转选材（同一批候选里换着挑）
static uint32_t sNewsRound = 0;
// ===== 2026-12-16：新闻候选池的数据抓取 / 提取工具 =====
// ① fetchRawLimit：把 HTTP 响应体的前 N 字节读进【堆上的 String】。
//    刻意【不用 ArduinoJson】：知乎热榜响应约 30KB，JSON 解析器一上来就吃掉
//    几十 KB 堆（历史上出现过堆被压到危险区 → DNS 失败 → 电台断流）。
//    这里只按字节扫描提取需要的字段，堆占用上限 = N 字节，可控可控。
static bool fetchRawLimit(const String &url, const char *tag, String &out, size_t wantBytes) {
    for (int attempt = 0; attempt < 2; attempt++) {
        String u = url; u.replace("https://", "http://");
        plainClient.stop();
        HTTPClient http; http.setTimeout(10000); http.setConnectTimeout(5000);
        if (!http.begin(plainClient, u)) { http.end(); continue; }
        http.addHeader("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36");
        http.addHeader("Accept", "application/json, text/plain, */*");
        int code = http.GET();
        Serial.printf("[%s] raw try%d http=%d\n", tag, attempt, code);
        if (code == 200) {
            out = "";
            out.reserve(wantBytes + 16);
            WiFiClient *stream = http.getStreamPtr();
            uint8_t buf[512];
            while (stream->connected() && out.length() < wantBytes) {
                size_t n = stream->readBytes(buf, sizeof(buf));
                if (n == 0) break;
                size_t room = wantBytes - out.length();
                if (n > room) n = room;
                out.concat((const char*)buf, n);
            }
            http.end();
            Serial.printf("[%s] raw len=%u\n", tag, (unsigned)out.length());
            return out.length() > 0;
        }
        http.end();
    }
    return false;
}

// 一次性读完整个响应体（HTTPClient 内部处理 chunked / Content-Length）。
//   ★ 为什么新浪源要用它而不是 fetchRawLimit 的流式限长读：
//     实测流式读只拿到 23533 字节（响应约 27KB），JSON 被截断 →
//     ArduinoJson 解析失败 / 手写扫描只能解出前 3 条。
//     getString() 读满整份，JSON 才是完整的（堆峰值约 2×27KB，堆余 4.7MB 无压力）。
static bool fetchFullString(const String &url, const char *tag, String &out) {
    for (int attempt = 0; attempt < 2; attempt++) {
        String u = url; u.replace("https://", "http://");
        plainClient.stop();
        HTTPClient http; http.setTimeout(15000); http.setConnectTimeout(5000);
        if (!http.begin(plainClient, u)) { http.end(); continue; }
        http.addHeader("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36");
        http.addHeader("Accept", "application/json, text/plain, */*");
        int code = http.GET();
        Serial.printf("[%s] full try%d http=%d\n", tag, attempt, code);
        if (code == 200) {
            int hdr = http.getSize();
            out = http.getString();
            http.end();
            Serial.printf("[%s] full len=%u hdr=%d\n", tag, (unsigned)out.length(), hdr);
            return out.length() > 0;
        }
        http.end();
    }
    return false;
}

// ★ 2026-12-16：自己把 HTTP 的 chunked 传输编码解开。
//   【为什么必须自己解】HTTPClient.getString() 内部会解 chunked，
//   但 getStreamPtr() 给的是【未解码的原始字节流】——里面夹着
//   「1edf\r\n{json…}\r\n<下一块长度>\r\n」这样的分块头。
//   实机日志抓到的响应开头就是： 1edf  {"result":{"status":…
//   直接把这些字节当 JSON 解析，必然失败（老代码用 getString() 所以没事）。
//   【现在自己做流式读取】好处：
//     · 能【限时限量】：读满 maxBytes 或超过 maxMs 立刻收工，不拖累电台；
//     · 堆峰值只有一份响应体（旧代码 getString() 峰值 ≈ 2×47KB）。
//   返回 false = 连一个字节都没拿到；读到一半也会把已有内容留给上层。
static bool httpChunkedRead(WiFiClient *stream, String &out,
                            size_t maxBytes, uint32_t maxMs) {
    uint32_t t0 = millis();
    char line[40];
    uint8_t buf[512];
    for (;;) {
        if (millis() - t0 > maxMs) break;                 // ★ 总时限
        if (stream->available() <= 0) { delay(2); continue; }
        // ---- 读一行块长（十六进制，可能带 ;ext= 扩展参数）----
        int n = 0;
        while (n < (int)sizeof(line) - 1) {
            if (stream->available() <= 0) {
                delay(1);
                if (millis() - t0 > maxMs) return out.length() > 0;
                continue;
            }
            int c = stream->read();
            if (c < 0) break;
            if (c == '\n') break;
            if (c != '\r') line[n++] = (char)c;
        }
        line[n] = 0;
        if (n == 0) continue;                              // 空行 → 跳过
        size_t chunkLen = 0;
        bool ok = false;
        for (int i = 0; i < n; i++) {
            char c = line[i];
            int v;
            if      (c >= '0' && c <= '9') v = c - '0';
            else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
            else break;                                     // ;ext=… → 忽略后面的
            chunkLen = chunkLen * 16 + (size_t)v;
            ok = true;
        }
        if (!ok || chunkLen == 0) break;                   // 0 长度块 = 结束
        // ---- 读这一块的数据 ----
        size_t got = 0;
        while (got < chunkLen) {
            if (millis() - t0 > maxMs) return out.length() > 0;
            int avail = stream->available();
            if (avail <= 0) { delay(2); continue; }
            size_t want = (size_t)avail;
            if (want > sizeof(buf)) want = sizeof(buf);
            if (want > chunkLen - got) want = chunkLen - got;
            size_t r = stream->readBytes(buf, want);
            if (r == 0) break;
            got += r;
            out.concat((const char*)buf, r);
            if (out.length() >= maxBytes) return true;      // ★ 到量就收工
        }
        if (got < chunkLen) break;                          // 流被掐断
        // ---- 跳过块尾的 CRLF ----
        for (int k = 0; k < 2; k++) {
            while (stream->available() <= 0) {
                delay(1);
                if (millis() - t0 > maxMs) return out.length() > 0;
            }
            stream->read();
        }
    }
    return out.length() > 0;
}

// ★★★ 2026-12-16：限时 + 限量 的流式抓取（新浪快讯专用）★★★
// 【为什么不用 fetchFullString（http.getString()）】
//   ① 堆峰值：getString() 会把整份响应体收进 String，峰值 ≈ 2×响应体
//      （实测 36KB → 峰值 70KB+）。这台设备的堆要留给电台解码，
//      用户明确要求「内存占用尽量少」。
//   ② 阻塞时长：getString() 一直等到读完或超时，网络差时能堵住 netTask
//      好几分钟；这期间 WiFi/lwIP 被大流量占住 → 电台音频出现咔咔声
//      （用户明确要求「注意网络流，因为它会影响电台播放」）。
// 【现在怎么做】
//   边读边丢：读满 maxBytes 或超过 maxMs 立刻收工，绝不无限等。
//   响应体被截断不要紧 —— repairTruncatedJson() 会把截断的 JSON 就地修好
//   （截到最后一条完整条目 + 补闭合括号），照样能解析出前面几条。
static bool fetchCappedStream(const String &url, const char *tag, String &out,
                              size_t maxBytes, uint32_t maxMs) {
    for (int attempt = 0; attempt < 2; attempt++) {
        String u = url; u.replace("https://", "http://");
        plainClient.stop();
        HTTPClient http;
        http.setTimeout((int)(maxMs > 4000 ? maxMs : 4000));
        http.setConnectTimeout(5000);
        if (!http.begin(plainClient, u)) { http.end(); continue; }
        http.addHeader("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36");
        http.addHeader("Accept", "application/json, text/plain, */*");
        int code = http.GET();
        Serial.printf("[%s] cap try%d http=%d\n", tag, attempt, code);
        if (code == 200) {
            out = "";
            out.reserve(maxBytes + 16);
            WiFiClient *stream = http.getStreamPtr();
            uint32_t t0 = millis();
            int hdr = http.getSize();
            if (hdr < 0) {
                // ★ chunked 传输编码（新浪这条接口就是）→ 自己解块
                httpChunkedRead(stream, out, maxBytes, maxMs);
            } else {
                uint8_t buf[512];
                while (stream->connected() && out.length() < maxBytes) {
                    if (millis() - t0 > maxMs) break;      // ★ 硬时限
                    int avail = stream->available();
                    if (avail <= 0) { delay(2); continue; }
                    size_t want = (size_t)avail;
                    if (want > sizeof(buf)) want = sizeof(buf);
                    size_t n = stream->readBytes(buf, want);
                    if (n == 0) break;
                    size_t room = maxBytes - out.length();
                    if (n > room) n = room;
                    out.concat((const char*)buf, n);
                }
            }
            // ★ 2026-12-24：限长/限时读 → 缓冲必有残留 → 先排空再 end()。
            //   这条路径（[sina] cap）在旧日志里是 flush 报错最频繁的来源。
            drainHttpRxBuffer(&plainClient, 512);
            httpSafeEnd(http);
            Serial.printf("[%s] cap len=%u ms=%u hdr=%d\n", tag, (unsigned)out.length(),
                          (unsigned)(millis() - t0), hdr);
            return out.length() > 0;
        }
        httpSafeEnd(http);
    }
    return false;
}

// 在【长度受限】的字节流里查找子串（strstr 会越界，这里自己扫）
static const char *findBytes(const char *hay, size_t hlen, const char *needle, size_t nlen) {
    if (!hay || !needle || nlen == 0 || hlen < nlen) return NULL;
    for (size_t i = 0; i + nlen <= hlen; i++)
        if (memcmp(hay + i, needle, nlen) == 0) return hay + i;
    return NULL;
}

// 读出一个 JSON 字符串字段的值（p 指向值前面的引号）
static bool readJsonStr(const char *p, const char *end, const char **val, size_t *valLen) {
    if (!p || p >= end || *p != '"') return false;
    p++;
    const char *q = p;
    while (q < end && *q != '"') {
        if (*q == '\\') { q++; if (q < end) q++; }   // 本接口实测无转义，留个保险
        else q++;
    }
    if (q >= end) return false;
    *val = p; *valLen = (size_t)(q - p);
    return true;
}

// 从字节流片段里拷最多 maxChars 个 UTF-8 字符（源可能不是 NUL 结尾）
static size_t copyUtf8Chars(const char *src, size_t srcLen, char *dst, size_t dstSize, int maxChars) {
    size_t i = 0, o = 0; int cnt = 0;
    while (i < srcLen && cnt < maxChars && o + 4 < dstSize) {
        unsigned char c = (unsigned char)src[i];
        int clen = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : 4));
        if (i + (size_t)clen > srcLen) break;      // 末尾半个字符 → 丢弃
        memcpy(dst + o, src + i, clen);
        o += clen; i += clen; cnt++;
    }
    dst[o] = 0;
    return o;
}

// 公历日期 → 天序号（Hinnant 算法），用于比较新旧
static int daysFromCivil(int y, unsigned m, unsigned d) {
    y -= (m <= 2);
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? -3u : 9u)) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int)doe - 719468;
}

// 解析 "2026/12/16"（或 2026-12-16）→ 天序号；失败返回 -1
static int parseDayNum(const char *s, size_t len) {
    if (!s || len < 8) return -1;
    int y = 0, m = 0, d = 0; size_t i = 0;
    for (int j = 0; j < 4 && i < len && s[i] >= '0' && s[i] <= '9'; j++, i++) y = y * 10 + (s[i] - '0');
    if (i < len && (s[i] == '/' || s[i] == '-')) i++;
    for (int j = 0; j < 2 && i < len && s[i] >= '0' && s[i] <= '9'; j++, i++) m = m * 10 + (s[i] - '0');
    if (i < len && (s[i] == '/' || s[i] == '-')) i++;
    for (int j = 0; j < 2 && i < len && s[i] >= '0' && s[i] <= '9'; j++, i++) d = d * 10 + (s[i] - '0');
    if (y < 2020 || m < 1 || m > 12 || d < 1 || d > 31) return -1;
    return daysFromCivil(y, (unsigned)m, (unsigned)d);
}

// 先扫一遍所有 "created"，求出响应里的【最新日期】（用来剔除几个月前的旧条目）
static int zhihuMaxDay(const char *raw, size_t len) {
    if (!raw) return -1;
    const char *end = raw + len;
    const char *p = raw;
    int best = -1;
    while (p < end) {
        const char *k = findBytes(p, (size_t)(end - p), "\"created\":", 10);
        if (!k) break;
        const char *v; size_t vl;
        if (!readJsonStr(k + 10, end, &v, &vl)) break;
        int d = parseDayNum(v, vl);
        if (d > best) best = d;
        p = v + vl;
    }
    return best;
}

// ★ 从知乎热榜原始字节流提取「标题 + 摘要」。
//   实测该接口每个条目的字段顺序是："title" → "detail" → … → "created"，
//   且整段响应没有任何转义字符（反斜杠计数 = 0），所以按字节扫描即可，
//   不需要 JSON 解析器（30KB 响应会让 ArduinoJson 吃掉几十 KB 堆）。
//   只收：① detail 长度够（是真摘要，不是「如题」「[图片]」这种没信息量的）
//        ② created 在【最新日期 - 2 天】以内（不要旧闻）
static int extractZhihuItems(const char *raw, size_t len,
                            char outT[][56], char outS[][NEWS_SUM_BUF],
                            int maxN, int minDetailBytes, int maxDay) {
    if (!raw || maxN <= 0) return 0;
    const char *end = raw + len;
    const char *p = raw;
    int n = 0;
    while (n < maxN) {
        const char *kt = findBytes(p, (size_t)(end - p), "\"title\":", 8);
        if (!kt) break;
        const char *vs; size_t vl;
        if (!readJsonStr(kt + 8, end, &vs, &vl)) break;
        const char *kd = findBytes(vs + vl, (size_t)(end - (vs + vl)), "\"detail\":", 9);
        if (!kd) break;
        const char *ds; size_t dl;
        if (!readJsonStr(kd + 9, end, &ds, &dl)) break;
        const char *kc = findBytes(ds + dl, (size_t)(end - (ds + dl)), "\"created\":", 10);
        if (!kc) break;
        const char *cs; size_t cl;
        if (!readJsonStr(kc + 10, end, &cs, &cl)) break;
        // 日期过滤：★ 只要【最新那一天】的条目。
        //   原来放宽到「最新日期 - 2 天」，结果热榜里混进几天前的旧讨论，
        //   用户看到会当成旧闻。现在宁可少几条，也不要旧的。
        int day = parseDayNum(cs, cl);
        bool tooOld = (maxDay >= 0 && day >= 0 && day < maxDay);
        if (!tooOld && vl > 0 && (int)dl >= minDetailBytes) {
            // tmpS 要能装下 100 汉字（300B）；这是 netTask 栈上的局部数组，
            // netTask 栈 12KB，够用。
            char tmpT[96], tmpS[NEWS_SUM_BUF + 32];
            copyUtf8Chars(vs, vl, tmpT, sizeof(tmpT), NEWS_TITLE_CHARS + 4);
            copyUtf8Chars(ds, dl, tmpS, sizeof(tmpS), NEWS_SUM_CHARS + 4);
            utf8CutSmart(tmpT, outT[n], 56, NEWS_TITLE_CHARS);
            utf8CutSmart(tmpS, outS[n], NEWS_SUM_BUF, NEWS_SUM_CHARS);
            // ★ 与新浪同一标准（2026-12-16）：摘要必须以【完整句】（。！？）收尾。
            //   知乎 detail 常常没有句号，硬切出来的半句上屏会被当成断句，
            //   所以这里截到最后一个完整句为止；一个完整句都没有 → 整条丢弃。
            size_t eb = 0;
            if (utf8LastSentenceEnd(outS[n], &eb) < 0) outS[n][0] = 0;
            else outS[n][eb] = 0;
            if (outT[n][0] && outS[n][0]) n++;
        }
        p = cs + cl;
    }
    return n;
}

// ★ 把一段文字按【句末标点】切成若干「完整句」。
//   句末标点 = 。！？；… 以及英文的 . ! ?
//   返回句数；segs[i] 指向原串中的每一句（含句末标点），是原串的子串，不拷贝。
//   ★ 用途（2026-12-16 用户定稿）：摘要不能被切断在半句话中间，
//     所以整条新闻在渲染时是「一句一句」地铺到屏幕上的 ——
//     一句完整放得下就显示，放不下就整句不显示（宁可空一行也不切断）。
static int splitBySentence(const char *src, const char **segs, int maxSegs) {
    if (!src || !src[0] || maxSegs <= 0) return 0;
    const uint8_t *p = (const uint8_t*)src;
    size_t i = 0; int n = 0;
    size_t start = 0;
    while (p[i]) {
        uint32_t cp; int adv;
        uint8_t b0 = p[i];
        if (b0 < 0x80)      { cp = b0; adv = 1; }
        else if ((b0 & 0xE0) == 0xC0) { cp = b0 & 0x1F; adv = 2; }
        else if ((b0 & 0xF0) == 0xE0) { cp = b0 & 0x0F; adv = 3; }
        else                { cp = b0 & 0x07; adv = 4; }
        for (int k = 1; k < adv; k++) cp = (cp << 6) | (p[i + k] & 0x3F);
        bool isEnd = (cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F || cp == 0xFF1B ||
                      cp == 0x2026 || cp == '.' || cp == '!' || cp == '?');
        i += adv;
        if (isEnd) {
            if (n < maxSegs) { segs[n] = src + start; n++; }
            start = i;
        }
    }
    // 尾巴（没有句末标点的残余）也算一句
    if (start < strlen(src) && n < maxSegs) { segs[n] = src + start; n++; }
    return n;
}

// ★ 按【句末标点】收尾的截断：在 maxChars 个字符以内，找最后一个句末标点，
//   在那里断开 —— 保证截出来的摘要永远是完整句子，不会半句被砍。
//   找不到句末标点（整段没有一句完整的话）才退化为按字数硬切。
static size_t utf8CutSentence(const char *src, char *dst, size_t dstSize, int maxChars) {
    if (!dst || dstSize == 0) return 0;
    dst[0] = 0;
    if (!src || !src[0]) return 0;
    const uint8_t *p = (const uint8_t*)src;
    size_t i = 0; int cnt = 0;
    size_t lastEnd = 0;          // 最后一个句末标点【之后】的字节位置
    size_t lastEndPos = 0;       // 最后一个句末标点【本身】的字节位置
    while (p[i] && cnt < maxChars) {
        uint32_t cp; int adv;
        uint8_t b0 = p[i];
        if (b0 < 0x80)      { cp = b0; adv = 1; }
        else if ((b0 & 0xE0) == 0xC0) { cp = b0 & 0x1F; adv = 2; }
        else if ((b0 & 0xF0) == 0xE0) { cp = b0 & 0x0F; adv = 3; }
        else                { cp = b0 & 0x07; adv = 4; }
        for (int k = 1; k < adv; k++) cp = (cp << 6) | (p[i + k] & 0x3F);
        bool isEnd = (cp == 0x3002 || cp == 0xFF01 || cp == 0xFF1F || cp == 0xFF1B ||
                      cp == 0x2026 || cp == '.' || cp == '!' || cp == '?');
        if (isEnd) { lastEndPos = i; lastEnd = i + adv; }
        i += adv; cnt++;
    }
    size_t cut;
    if (lastEnd > 0) {
        // 有完整句 → 在最后一个句末标点后断开
        cut = (lastEndPos >= maxChars * 3) ? lastEnd : lastEnd;
        // 句末标点本身的字节数不能超过已扫描范围
        if (cut > i) cut = i;
    } else {
        cut = i;                        // 没有句末标点 → 按字数硬切
    }
    size_t n = cut < dstSize - 1 ? cut : dstSize - 1;
    memcpy(dst, src, n); dst[n] = 0;
    // UTF-8 边界修正
    while (n > 0 && ((unsigned char)dst[n] & 0xC0) == 0x80) { dst[n] = 0; n--; }
    return n;
}

// ★ 单个 UTF-8 字符的字节长度（首字节 → 长度）
static int utf8CharLen1(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    return 4;
}

// ★ 解码一个 UTF-8 字符：返回码点，*adv 返回字节长度
static uint32_t utf8DecodeAt(const char *s, int *adv) {
    const uint8_t *p = (const uint8_t*)s;
    uint32_t cp; int a;
    if (p[0] < 0x80)              { cp = p[0]; a = 1; }
    else if ((p[0] & 0xE0) == 0xC0) { cp = p[0] & 0x1F; a = 2; }
    else if ((p[0] & 0xF0) == 0xE0) { cp = p[0] & 0x0F; a = 3; }
    else                          { cp = p[0] & 0x07; a = 4; }
    for (int k = 1; k < a; k++) cp = (cp << 6) | (p[k] & 0x3F);
    if (adv) *adv = a;
    return cp;
}

// ★ 是否是「自然断点」字符（标点或空格）—— 标题可以在这些地方断开
static bool utf8IsBreakChar(uint32_t cp) {
    return (cp == 0xFF1A || cp == 0xFF0C || cp == 0x3002 || cp == 0xFF1B ||
            cp == 0xFF01 || cp == 0xFF1F || cp == 0x3001 ||
            cp == ':' || cp == ',' || cp == ';' || cp == 0x20);
}

// ★ 把 s 末尾的标点/空格去掉（标题不该以「，」「：」结尾）
static void utf8TrimTrailingPunct(char *s) {
    if (!s || !s[0]) return;
    size_t len = strlen(s);
    size_t lastStart = 0, i = 0;
    while (i < len) {
        lastStart = i;
        i += (size_t)utf8CharLen1((unsigned char)s[i]);
    }
    if (lastStart >= len) return;
    int adv = 0;
    uint32_t cp = utf8DecodeAt(s + lastStart, &adv);
    if (utf8IsBreakChar(cp) || cp == '.' || cp == '!' || cp == '?') s[lastStart] = 0;
}

// ★ 2026-12-17：判断一个标题是不是【无信息量的报道前缀】。
//   「据报道」「据悉」「记者获悉」这类词单独当标题毫无意义（屏幕上只显示
//   「据报道  Anthropic在黑客事件后…」，前缀纯属噪音）。
//   命中 → 标题作废，整句并入摘要（信息一点不丢）。
static bool sinaTitleIsFiller(const char *t) {
    if (!t || !t[0]) return false;
    static const char *fillers[] = {
        "据报道", "据悉", "记者获悉", "综合报道", "外媒报道",
        "报道称", "消息人士", "据外媒", "新华社", "本报讯", "记者获悉"
    };
    for (size_t i = 0; i < sizeof(fillers) / sizeof(fillers[0]); i++) {
        size_t fl = strlen(fillers[i]);
        if (strncmp(t, fillers[i], fl) == 0) {
            // 前缀后面还有实质内容 → 才是「前缀 + 正文」结构
            if (strlen(t) > fl + 2) return true;
            // 整个标题就是这个前缀（如「据报道」）→ 也算无信息量
            if (strlen(t) <= fl + 2) return true;
        }
    }
    return false;
}

// ★ 把「标题原文 tf」+「摘要原文 sf」落成最终的定长标题 / 摘要。
//   ★ 2026-12-16 用户定稿 v2（PC 端 tools/sim_news2.py 已逐条复刻验证）：
//     ① 标题：在 2~14 字范围内取【最靠后】的自然断点（标点或空格）。
//        · 取最靠后而不是最靠前 —— 新浪快讯大标题常是「主体：说明」结构，
//          取第一个断点会把说明切掉（如「国药现代：董事会选举…」→「国药现代」），
//          取最靠后断点标题才是一段完整短语（实测「国药现代」/「南华期货」
//          /「仕佳光子」/「印度 NIFTY 50」都自然）。
//        · 断点之后剩余的文字【并入摘要开头】，信息一点不丢。
//     ② 摘要：标题剩余 + 正文，总长 ≤ 130 字。
//     ③ 摘要必须以【完整句】（。！？）收尾 —— 预算内找不到完整句就整条丢弃，
//        宁缺毋滥，绝不给半句话（用户原话：「现在屏幕上摘要是"，"结尾？」）。
static void sinaMakePair(const char *tf, const char *sf,
                         char *outT, size_t outTSz, char *outS, size_t outSSz) {
    outT[0] = 0; outS[0] = 0;
    if (!tf || !tf[0]) return;
    // ① 标题：在 2~NEWS_TITLE_CHARS(18) 字范围内取【最靠后】的自然断点（标点或空格）。
    //    · 取最靠后而不是最靠前 —— 新浪快讯大标题常是「主体：说明」结构，
    //      取第一个断点会把说明切掉（如「国药现代：董事会选举…」→「国药现代」），
    //      取最靠后断点标题才是一段完整短语（实测「赛特新材：回购方案实施完毕」
    //      /「仕佳光子」/「印度 NIFTY 50」都自然）。
    //    · 断点之后剩余的文字【并入摘要开头】，信息一点不丢。
    //    ★ 找不到自然断点时【绝不硬切】！硬切会把「财富管理」切成「财」+「富管理」，
    //      屏幕上看着像 bug（实测「奥本海默将在瑞士苏黎世开设财  富管理办公室。」）。
    //      这种情况下标题留空、整句话交给摘要 → 屏幕显示为一段连续文字，
    //      既不丢信息，也没有任何别扭的断词。
    const char *rest = NULL;
    size_t cut = 0; int cc = 0;
    bool found = utf8FindLastPunct(tf, &cut, &cc, 2, NEWS_TITLE_CHARS);
    // ★ 2026-12-17 修复（tag_id=8「其他」源上线后暴露）：
    //   新浪【】里的大标题，在 tag=8 上【本身就已经是该条新闻的标题】，
    //   不是「主体：说明」结构。例如：
    //     「海南自贸港发布封关一年“成绩单”」  ← 16 字，就是完整标题
    //     「腾讯混元：Hy Image3.5发布」        ← 18 字，就是完整标题
    //   老逻辑只在【标点/空格】处切，而「“”『』」这类引号不在断点集合里
    //   → 整句切不出标题 → 标题留空、整句进摘要 → 屏幕上没有「标题+摘要」，
    //   全是连续文字（实测 6 条里 3 条标题为空）。
    //   修复：★ 大标题整体 ≤ NEWS_TITLE_CHARS(18) 字时，【整句直接做标题】，
    //   摘要只取【】之后的正文（真正的说明部分）→ 标题信息完整、摘要干净。
    //   ★ 只有【超过 18 字】时才退回「找断点切分」，切不出仍整句进摘要（不硬切）。
    int tfChars = utf8CharLen(tf);
    if (tfChars > 0 && tfChars <= NEWS_TITLE_CHARS) {
        // 整句做标题：去掉尾部句号等标点（标题是短语，不带句末标点）
        size_t tn = strlen(tf);
        memcpy(outT, tf, tn); outT[tn] = 0;
        utf8TrimTrailingPunct(outT);
        rest = NULL;                  // 标题没有被切开 → 摘要只取正文
        found = false;                // 跳到下面的 else 分支之外，走「rest=NULL」
        // ★ 注意：这里不能走 else（rest=tf），否则整句会重复进摘要。
        //   直接让 rest 保持 NULL 即可 —— 摘要 = 仅正文。
        // ★ 无信息量前缀（「据报道」等）→ 标题作废，整句并入摘要。
        if (sinaTitleIsFiller(outT)) {
            outT[0] = 0;
            rest = tf;                // 整句进摘要
        }
    } else if (found) {
        size_t tn = cut < outTSz - 1 ? cut : outTSz - 1;
        memcpy(outT, tf, tn); outT[tn] = 0;
        // rest = 断点之后（跳过断点标点本身 + 后续连续的标点/空格）
        const uint8_t *p = (const uint8_t*)tf + cut;
        int adv = 0;
        utf8DecodeAt((const char*)p, &adv);
        p += (size_t)adv;
        while (*p) {
            int a2 = 0;
            uint32_t cp = utf8DecodeAt((const char*)p, &a2);
            if (!utf8IsBreakChar(cp)) break;
            p += (size_t)a2;
        }
        rest = (const char*)p;
        utf8TrimTrailingPunct(outT);
        // ★ 无信息量前缀（「据报道，X」切出的「据报道」）→ 标题作废，
        //   整句并入摘要（信息一点不丢，屏幕上不出现光秃秃的「据报道」）。
        if (sinaTitleIsFiller(outT)) {
            outT[0] = 0;
            rest = tf;
        }
    } else {
        rest = tf;                       // ★ 标题留空（outT 保持空），整句进摘要
    }
    // ② 摘要原文 = 标题剩余 + 正文（总长 ≤ NEWS_SUM_CHARS 个字，UTF-8 安全）
    {
        const char *src[2]; int ns = 0;
        if (rest && rest[0]) src[ns++] = rest;
        if (sf && sf[0])   src[ns++] = sf;
        size_t o = 0; int cnt = 0;
        for (int i = 0; i < ns; i++) {
            if (i > 0) {                                  // 两段之间补一个空格
                if (cnt >= NEWS_SUM_CHARS || o + 1 >= outSSz) break;
                outS[o++] = ' '; cnt++;
            }
            const char *s = src[i];
            while (*s && cnt < NEWS_SUM_CHARS) {
                int clen = utf8CharLen1((unsigned char)*s);
                if (o + (size_t)clen >= outSSz) break;
                memcpy(outS + o, s, (size_t)clen);
                o += (size_t)clen; s += clen; cnt++;
            }
        }
        outS[o] = 0;
    }
    // ③ 收尾：内容必须停在【完整句】（。！？）
    //    · 摘要里有完整句 → 摘要截到最后一个完整句；
    //    · 摘要里没有完整句 → 摘要作废；【标题保留】
    //      （标题是一条新闻的标题，本身就是完整短语，不是被切断的句子；
    //        渲染层会把它当「只有标题」的条目显示，见 drawRadioNewsLines 的 ③ 兜底）。
    //      ★ 2026-12-16 改动：以前这里要求「标题也必须是完整句」，
    //        否则整条丢弃 —— 实测 10 条里被丢掉 5 条，池子只剩 4 条，
    //        屏幕常常凑不满、甚至空着。现在标题只要非空就保留。
    size_t eb = 0;
    if (outS[0] && utf8LastSentenceEnd(outS, &eb) >= 0) {
        outS[eb] = 0;
        return;
    }
    outS[0] = 0;
    if (outT[0]) {
        // 标题保留原样（截断点在标点处，已经是完整短语）
    } else {
        outT[0] = 0;                     // 标题和摘要都没内容 → 整条丢弃
    }
}

// ★ 修复【被截断的 JSON】—— 新浪源偶发只收到响应体前半截。
//   实测现象（12-16 串口日志）：
//     正常轮：[sina] full len=47520 hdr=-1 → json parse OK → sina got=6
//     坏  轮：[sina] full len=28356 hdr=-1 → json parse failed → sina got=0
//   坏的那一轮连接在中途被掐断，JSON 尾部缺失 → ArduinoJson 直接失败 →
//   候选池不更新 → 屏幕上还是上一轮的旧闻（用户反复抱怨「还是旧闻」的真根因）。
//   做法：找到「list 数组里最后一个闭合的元素对象」，把 JSON 截断在那里，
//        再按未闭合的括号栈补上闭合符 → 得到一个【结构完整】的 JSON。
//        最后一条可能字段不全（没有 rich_text），解析时会被自动跳过。
//   ★ 不额外占 RAM：全部在原字符串上就地截断 + 追加，栈只有 24 字节（netTask 栈上）。
static bool repairTruncatedJson(String &s) {
    const int len = s.length();
    if (len < 32) return false;
    // ① 定位【真正的】list 数组 —— 必须跳过前面一堆空数组！
    //   ★★★ 2026-12-16 定位到的真根因 ★★★
    //   新浪这条接口的 JSON 里有【二十多个】"list" 键，绝大部分是空数组
    //   （"zhibo":[]、"focus":[]、"top":[]、各种 "survey_id":[]…），
    //   真正装新闻的那个在 result.data.feed.list，位置在 1KB 之后。
    //   老代码取的是【第一个 "list"】→ 那是 result.data.zhibo 的空数组 →
    //   在空数组里根本找不到元素 → 切点乱切 → 补出来的 JSON 依旧解析失败 →
    //   候选池不更新 → 屏幕上还是旧闻；池子本来是空的时候就成了
    //   「只有热搜、没有新闻、六行空白」。
    //   （实机 12-16 日志：[news] sina json repair-parse-failed len=22650 就是这个。）
    //   现在改成：取第一个【非空】的 list（'[' 后面紧跟 '{'）。
    int listPos = -1;
    for (int i = 0; i + 6 < len; i++) {
        if (s[i] != '"' || s[i+1] != 'l' || s[i+2] != 'i' ||
            s[i+3] != 's' || s[i+4] != '"') continue;
        int j = i + 5;
        while (j < len && (s[j]==' '||s[j]=='\t'||s[j]=='\n'||s[j]=='\r')) j++;
        if (j >= len || s[j] != ':') continue;
        j++;
        while (j < len && (s[j]==' '||s[j]=='\t'||s[j]=='\n'||s[j]=='\r')) j++;
        if (j >= len || s[j] != '[') continue;
        int k = j + 1;
        while (k < len && (s[k]==' '||s[k]=='\t'||s[k]=='\n'||s[k]=='\r')) k++;
        if (k < len && s[k] == '{') { listPos = j; break; }   // ★ 非空数组才是新闻列表
    }
    if (listPos < 0) return false;
    // ② 从 listPos 开始扫描（跳过字符串里的括号），找最后一个【完整元素】的闭合点
    //    元素 = 直接挂在 list 数组下的那个对象（list 数组在栈上是第 0 层，
    //    元素对象是第 1 层；元素闭合后栈里只剩 list 本身 → sp == 1）。
    //    ★ 老代码只判 st[sp-1]=='['，元素【内部】嵌套的数组对象也会被误判成切点
    //      → 切出来的 JSON 少一半括号 → 解析依然失败。
    char st[24]; int sp = 0; int cut = -1; bool inStr = false;
    for (int i = listPos; i < len; i++) {
        char c = s[i];
        if (inStr) {
            if (c == '\\') { i++; continue; }
            if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') { inStr = true; continue; }
        if (c == '{' || c == '[') { if (sp < (int)sizeof(st)) st[sp++] = c; continue; }
        if (c == '}' || c == ']') {
            if (sp > 0) {
                char closed = st[--sp];
                // ★ 只有【直接挂在 list 下的元素对象】才算切点
                if (closed == '{' && sp == 1 && st[0] == '[') cut = i + 1;
            }
            continue;
        }
    }
    if (cut <= 0 || cut >= len) return false;
    // ③ 重建「到 cut 为止」的括号栈（从文档根开始，外层 result/data/feed 也要闭合）
    sp = 0; inStr = false;
    for (int i = 0; i < cut; i++) {
        char c = s[i];
        if (inStr) {
            if (c == '\\') { i++; continue; }
            if (c == '"') inStr = false;
            continue;
        }
        if (c == '"') { inStr = true; continue; }
        if (c == '{' || c == '[') { if (sp < (int)sizeof(st)) st[sp++] = c; continue; }
        if (c == '}' || c == ']') { if (sp > 0) sp--; continue; }
    }
    char closers[24]; int nc = 0;
    for (int k = sp - 1; k >= 0; k--) closers[nc++] = (st[k] == '{') ? '}' : ']';
    if (nc <= 0) return false;
    // ④ 就地修补：截断到 cut，再补上闭合符
    s.remove((unsigned int)cut);
    s.concat(closers, (unsigned int)nc);
    return true;
}

// ★★ 2026-12-17 用户需求：「新闻目前是只有标题」已修；本轮新需求：
//   「全是股市新闻，我希望是热点新闻为主（股市只要重大新闻）」。
//   ★ 新浪 7×24 快讯只有【一个】实时频道（zhibo_id=152），但每条都带 tag 分类：
//     tag_id=5   市场   → 纯行情播报（深证成指涨1.01%、英伟达夜盘涨2.1%）← 用户不要
//     tag_id=8   其他   → 热点新闻（航行警告！东海海域军事训练 / 2部影片定档春节档）
//     tag_id=102 国际   → 国际新闻（泰国海关总署批准对废铁废铜征收出口关税）
//     tag_id=9   焦点   → 重大事件（国家太空领域「两个中心」挂牌运行）
//     tag_id=3   公司   → 公司动态（多为个股行情）
//     tag_id=110 两会   → 政策
//   实测：API 支持多 tag 组合（tag_id=8,102,9），单请求 page_size=10 → 15.6KB。
//   ★ 判定规则（客户端二次过滤，API 的多 tag 是「或」逻辑，会混进「市场/焦点」）：
//     · 含「市场」且不含「国际」→ 剔除（纯行情）
//     · 含「市场」+「国际」→ 保留（国际市场动向，属重大信息）
//     · 不含「市场」→ 保留（热点/国际/公司/两会）
//   依据：实测 30 条里含「市场」的 17 条中，有 14 条是纯价格播报，
//        剔除后仍有 19 条可用 —— 池子 6 槽绰绰有余。
//   返回值：1 = 保留，0 = 剔除
static bool sinaTagKeep(JsonObject it) {
    JsonArray tg = it["tag"];
    bool hasMkt = false, hasIntl = false;
    for (JsonObject t : tg) {
        const char *nm = t["name"] | "";
        if (strcmp(nm, "市场") == 0) hasMkt = true;
        else if (strcmp(nm, "国际") == 0) hasIntl = true;
    }
    if (!hasMkt) return true;              // 热点/国际/公司/两会 → 保留
    return hasIntl;                        // 市场+国际 → 保留；纯市场 → 剔除
}

// ★ 新浪财经 7×24 快讯 → 【标题 + 摘要】
//   这是「每轮都有新新闻」的保证：实测该接口分钟级更新
//   （create_time = "2026-12-16 17:12:14"，10 分钟一轮必然有新条目挤到前面）。
//   rich_text 形如「【标题】正文…」，正好拆成标题 + 摘要；
//   没有【】的按中文标点拆（newsSplitTitle）。
//   只收【最新日期】当天的条目，不要隔天的旧闻。
//   ★ 这里用 ArduinoJson 而不是手写字节扫描：新浪的 JSON 里中文是 \uXXXX
//     转义的，手写扫描容易在长条目上出错（实测只能解出前 3 条）；
//     而响应只有 27KB，实测堆余 4.7MB，ArduinoJson 解析绰绰有余。
static int extractSinaItems(JsonDocument &sdoc,
                            char outT[][56], char outS[][NEWS_SUM_BUF],
                            int maxN) {
    if (maxN <= 0) return 0;
    JsonArray lst = sdoc["result"]["data"]["feed"]["list"];
    int n = 0;
    // ① 先求最新日期（create_time 形如 "2026-12-16 17:12:14"，取前 10 位比日期）
    char dayMax[16] = "";
    for (JsonObject it : lst) {
        const char *ct = it["create_time"] | "";
        if (strlen(ct) >= 10 && strcmp(ct, dayMax) > 0) snprintf(dayMax, sizeof(dayMax), "%.15s", ct);
    }
    char dayOnly[12] = "";
    if (dayMax[0]) snprintf(dayOnly, sizeof(dayOnly), "%.10s", dayMax);
    // ② 逐条拆「标题 + 摘要」
    //   两种形态：
    //     A)【大标题】正文正文…  → 标题 = 【】内「主体：说明」中冒号前的主体；
    //                               摘要 = 【】之后的正文（信息量最大的部分）
    //     B) 一整句话（没有【】） → 标题 = 第一个标点之前的部分；摘要 = 标点之后
    //   ★ 标题一律在【标点】处断开，不会出现「美国银行该行在网络安全方」这种
    //     切在词中间的残缺标题（用户看到会很难受）。
    //   ★ 拆不出自然切点的条目（整句一个标点都没有）：整句进摘要，
    //     摘要本身是完整句就用摘要，摘要太长放不下就整条丢弃。
    char t1[96], s1[1300];
    // ★ 丢弃原因计数（诊断用）：到底是哪条规则把条目滤掉了，一眼看清。
    int dropDay = 0, dropLen = 0, dropBrk = 0, dropEmpty = 0, dropDup = 0, dropMkt = 0;
    // ★ 2026-12-16：两轮收集 —— 先收【带完整句摘要】的条目（信息量最大），
    //   不够 6 条时再用【只有标题】的条目补齐。
    //   （以前一轮到底，5 条因为「摘要窗口内没有句号」被丢掉，池子只剩 4 条。）
    for (int pass = 0; pass < 2 && n < maxN; pass++) {
    bool wantSummary = (pass == 0);     // 第一轮只要带摘要的，第二轮只要纯标题的
    for (JsonObject it : lst) {
        if (n >= maxN) break;
        // ★ 2026-12-17：题材过滤 —— 剔除纯股市行情播报（用户需求「热点为主，
        //   股市只要重大新闻」）。这一刀放在最前面，省得行情条目占用池子槽位。
        if (!sinaTagKeep(it)) { dropMkt++; continue; }
        const char *ct = it["create_time"] | "";
        if (dayOnly[0] && strncmp(ct, dayOnly, 10) != 0) { dropDay++; continue; }   // 不是当天的 → 跳过
        const char *rt = it["rich_text"] | "";
        // ★ 长度按【字符数】判定，不能用 strlen（字节数）：
        //   中文 1 字 = 3 字节，一条 200 字的快讯 = 600 字节 > 400 → 会被整条丢掉。
        //   实测用字节阈值时 12 条里只留下 3~7 条（条数随机波动），
        //   改成字符阈值（400 字）后 12 条基本全留，池子才够填满 7 行。
        int rlen = utf8CharLen(rt);
        if (rlen <= 0 || rlen > 400) { dropLen++; continue; }
        t1[0] = 0; s1[0] = 0;
        if (strncmp(rt, "\xe3\x80\x90", 3) == 0) {            // 以【开头
            const char *close = strstr(rt, "\xe3\x80\x91");   // 找】
            if (!close) { dropBrk++; continue; }
            const char *inner = rt + 3;                       // 【】内的大标题
            const char *body  = close + 3;                    // 】之后的正文
            size_t innerLen = (size_t)(close - inner);
            if (innerLen >= sizeof(t1)) { dropBrk++; continue; }
            memcpy(t1, inner, innerLen); t1[innerLen] = 0;
            // 标题原文 = 大标题；摘要原文 = 正文。标题被截掉的部分由 sinaMakePair 并入摘要。
            utf8SafeCopy(s1, sizeof(s1), body);
        } else {
            // 无【】：整句一句话 → 整体当标题原文，摘要原文为空。
            //   sinaMakePair 会在第一个标点处断开，标点后即摘要。
            utf8SafeCopy(t1, sizeof(t1), rt);
        }
        if (!t1[0]) { dropBrk++; continue; }
        sinaMakePair(t1, s1, outT[n], 56, outS[n], NEWS_SUM_BUF);
        // ★ 允许「只有标题」的条目（整句话本身就是完整句）→ 屏幕上就是那一句。
        //   标题和摘要都空 → 整条丢弃。
        if (!outT[n][0] && !outS[n][0]) { dropEmpty++; continue; }
        // ★ 两轮筛选：第一轮只要【带完整句摘要】的条目；
        //   第二轮只要【只有标题】的条目（标题本身就是新闻标题，完整短语）。
        if (wantSummary && !outS[n][0]) continue;        // 本轮不要纯标题条目
        if (!wantSummary && outS[n][0]) continue;        // 本轮只要纯标题条目
        // ② 去重：新浪同一件事常连发 3 条（如「天普股份」风险提示），
        //    不去重会把同一个标题占满 3 行。标题有值时按标题比对，
        //    标题为空（整句当摘要）时按摘要前 16 字节比对。
        bool dup = false;
        for (int i = 0; i < n; i++) {
            if (outT[n][0] && outT[i][0]) {
                if (strcmp(outT[i], outT[n]) == 0) { dup = true; break; }
            } else if (outS[n][0] && outS[i][0]) {
                if (strncmp(outS[i], outS[n], 16) == 0) { dup = true; break; }
            } else if (outT[n][0] || outT[i][0]) {
                // 一条有标题、一条没有 → 不算重复
            } else {
                dup = true; break;         // 两条都空 → 视为重复
            }
        }
        if (dup) { dropDup++; continue; }
        n++;
    }
    }   // ← 两轮收集结束
    Serial.printf("[news] sina 丢弃统计：行情=%d 日期不符=%d 超长=%d 括号=%d 无完整句=%d 重复=%d → 留下 %d 条\n",
                  dropMkt, dropDay, dropLen, dropBrk, dropEmpty, dropDup, n);
    return n;
}

static void newsFetch() {
    char tmpNews[192]; tmpNews[0] = 0;
    char tmpTip[128];  tmpTip[0] = 0;
    char tmpHot[192];  tmpHot[0] = 0;
    // ★ 热搜池：前十条标题 + 对应热度值
    char hotPool[10][96]; memset(hotPool, 0, sizeof(hotPool));
    long hotVals[10]; memset(hotVals, 0, sizeof(hotVals));
    int  hotN = 0;
    JsonDocument doc;
    int  nc = 0;                      // 本轮候选条数
    // ① 新浪财经 7×24 快讯：分钟级更新 —— 「每轮都是新新闻」的保证。
    //    实测：http 直返 200，create_time 精确到秒，rich_text 形如「【标题】正文…」→ 天然能拆出标题 + 摘要。
    //    ★ 这一段放在池子【最前面】：渲染时优先显示这几条最新的。
    //    ★ page_size 保持 20：实测 12 条里有 2~3 条是「一句话行情播报」（无标点、
    //      拆不出标题+摘要）会被丢弃，12 条常常只剩 9 条可用；20 条能保证
    //      扣掉丢弃与重复后仍剩下 ≥12 条候选。
    //    ★ 候选池只有 4 槽（NEWS_CAND_MAX），但新浪这一轮仍抓 5 条全部解析，
    //      只把前 4 条装进池子 —— 池子用于「本轮显示哪几条」，
    //      解析全部 5 条是为了让去重后的前 4 条质量最高。
    //    ★ 响应体约 40KB（实测），堆余 4.7MB，ArduinoJson 解析绰绰有余。
    int nLive = 0;
    static String rawBuf;                 // 新浪 / 知乎共用一个缓冲（省一份堆）
    // ★★★ 2026-12-17 改造：响应体最小化（用户定稿：省内存 = 缩小响应体）★★★
    //   实测（tools/_pick_final.py / _ps_strict.py，多轮采样）：
    //     page_size 与响应体严格线性（约 2.1KB/条）：
    //       tag=0 : ps=5 →  9.0KB   ps=6 → 13.2KB   ps=7 → 14.5KB   ps=10 → 23.9KB
    //       tag=8 : ps=5 → 14.1KB   ps=6 → 16.6KB   ps=7 → 19.1KB   ps=10 → 23.1KB
    //     （tag=8 的条目正文更长 → 同条数下响应体比 tag=0 大）
    //   ★ 选 page_size=5 + tag_id=8（其他）：
    //     ① 响应体 23.9KB(ps=10,tag=0) → 10.4KB（-56%），省内存主战场；
    //     ② tag_id=8「其他」= 国内热点时事 + 社会新闻主源：
    //        实测 6 轮 × 7 条 = 42 条，题材分布 100% 是「其他 / 行业,其他」，
    //        【零行情】（对比 tag=0 每轮混 1 条纯行情，tag=102 全是海外新闻）；
    //     ③ 过滤后【5 条全部可用】（实测 12/12 轮，零丢弃），池 4 槽取前 4 条。
    //     ④ 实测【抓更多条不改善填满率】（ps=5/6/7 滑窗都是 92%）——
    //        瓶颈是池容量（4 条）不是抓取量 → 所以 ps=5 是最优（响应体最小）。
    //   ★ 已知代价（用户已确认接受）：池 4 时有【8% 概率 6 行填不满】
    //     （滑窗 26 组实测 24 组填满、2 组只填 5 行）。
    //     原因：每条「标题+摘要」实际占 2~6 行不定，短新闻连着来就不够。
    //   ★ 题材语义（实测 tools/_tag_true.py，务必别再搞反）：
    //       3=公司   5=市场   8=其他   9=焦点(期货行情播报!)  102=国际  110=两会
    //     「9=焦点」实际是期货涨跌播报，不是热点；「8,102,9」这个组合会拉回一堆行情。
    //   · fetchFullString（整包收，堆峰值 2×47KB、最长能堵几分钟）
    //     → fetchCappedStream（最多 12KB / 最多 6 秒，到点就走）
    //   · 响应被截断不要紧：repairTruncatedJson() 会就地修好，照样解析出前几条。
    if (fetchCappedStream("http://zhibo.sina.com.cn/api/zhibo/feed?page=1&page_size=5&zhibo_id=152&tag_id=8&dire=f&dpc=1",
                           "sina", rawBuf, 20480, 6000)) {
        JsonDocument sdoc;
        bool parsed = !deserializeJson(sdoc, rawBuf);
        if (!parsed) {
            // ★ JSON 解析失败 → 多半是响应体被掐断（尾部缺失）。
            //   先尝试就地修复（截到最后一条完整条目 + 补闭合括号）再解析一次，
            //   修复成功就能拿到本次抓到的【最新】几条，而不是留着上一轮的旧闻。
            sdoc.clear();
            if (repairTruncatedJson(rawBuf)) {
                parsed = !deserializeJson(sdoc, rawBuf);
                Serial.printf("[news] sina json %s len=%u\n",
                              parsed ? "repaired" : "repair-parse-failed",
                              (unsigned)rawBuf.length());
            } else {
                Serial.printf("[news] sina json parse failed (no repair point) len=%u\n",
                              (unsigned)rawBuf.length());
                // ★ 诊断：把响应体开头 240 字节打到串口，用来核对设备上的响应结构
                //   （PC 上这条接口的 JSON 里有二十多个 "list" 键，绝大多数是空数组）。
                {
                    char head[241]; size_t hn = rawBuf.length() < 240 ? rawBuf.length() : 240;
                    memcpy(head, rawBuf.c_str(), hn); head[hn] = 0;
                    for (size_t k = 0; k < hn; k++) if (head[k] < 0x20) head[k] = ' ';
                    Serial.printf("[news] sina head: %.240s\n", head);
                }
            }
        }
        // 池子 4 槽：新浪抓 5 条 → 过滤后 5 条全可用 → 池取前 4 条（留 1 条冗余）
        if (parsed) nLive = extractSinaItems(sdoc, sCandT, sCandS, NEWS_CAND_MAX);
        Serial.printf("[news] sina got=%d\n", nLive);
    }
    nc = nLive;
    // ② 60s 每日简报：★ 只取 tip（首页今日提示），【新闻条目不再进上屏池】
    //    原因（用户反馈「最后一天新闻还是旧闻，昨天就是这条」）：
    //    60s 的 data.date 字段虽然写着今天，但 data.news 里的内容其实是
    //    【昨天那批新闻】的当日汇总 —— 日期校验拦不住它，内容本身就是旧的。
    //    所以这里只保留 tip（一句提示语，用于首页第 3 行兜底），
    //    新闻位一律由分钟级更新的新浪实时段承担。
    //    另外 60s 的 http 接口会 301 → https（设备端不跟随重定向），
    //    头条的 http 接口同理，所以只用 60s 同族的 http 直返端点。
    if (fetchJson("http://60s.b23.run/v2/60s", doc, "news60", true, 4096)) {
        const char *tip = doc["data"]["tip"] | "";
        if (tip[0] && strlen(tip) < 120) snprintf(tmpTip, sizeof(tmpTip), "%s", tip);
        Serial.printf("[news] 60s tip only（news 不进池，避免昨天旧闻上屏）\n");
    }
    // ③ 知乎热榜：带 detail 摘要的热榜讨论（补充，非主力）
    //    ★ 收紧为【只要最新一天】的条目：知乎热榜里大量条目是几天前的讨论，
    //      放上屏就会被用户当成「旧闻」。这里只留当天新增的讨论，
    //      且排在新浪实时段之后（渲染时实时段优先）。
    //    ★ 2026-12-16：只在【新浪没抓到 且 池子是空的】时才去抓知乎。
    //      原因：① 省一次 16KB 的网络请求（用户要求少占网络，别影响电台播放）；
    //            ② 新浪抓到了就整池用新浪的，屏幕绝不掺知乎旧闻（用户要求「不要旧闻」）。
    if (nLive == 0 && sCandCount == 0) {
        if (fetchRawLimit("http://60s.b23.run/v2/zhihu", "zhi", rawBuf, 16384)) {
            int maxDay = zhihuMaxDay(rawBuf.c_str(), rawBuf.length());
            int room = NEWS_CAND_MAX - nc; if (room > 2) room = 2;   // 最多 2 条兜底
            int got = extractZhihuItems(rawBuf.c_str(), rawBuf.length(),
                                        sCandT + nc, sCandS + nc,
                                        room, 15, maxDay);
            nc += got;
            Serial.printf("[news] zhihu got=%d maxDay=%d（兜底：新浪本轮没抓到）\n", got, maxDay);
        }
    } else if (nLive > 0) {
        Serial.printf("[news] 新浪本轮有 %d 条 → 跳过知乎请求（省一次网络流量）\n", nLive);
    }
    // ③ 热搜榜：取前十条，然后随机挑一条（用户需求：热搜在前十条中随机产生）
    //   ★ 微博/知乎/头条热榜 API 强制 https（301），设备端不跟随重定向 →
    //     用 60s 同族的 http 直返端点：/v2/weibo、/v2/toutiao、/v2/zhihu。
    //   ★ 热搜【只占行1】，绝不混进新闻池 —— 上一轮「7 行全是标题、没有摘要」
    //     的根因就是把「纯标题」的热搜合进了新闻池。
    hotN = fetchHotTitleList("http://60s.b23.run/v2/weibo", "hot", hotPool, 10, hotVals);
    if (!hotN) {
        hotN = fetchHotTitleList("http://60s.b23.run/v2/toutiao", "hot2", hotPool, 10, hotVals);
    }
    if (!hotN) {
        hotN = fetchHotTitleList("http://60s.b23.run/v2/zhihu", "hot3", hotPool, 10, hotVals);
    }
    // 随机挑选：用 millis^time 做种子，每 10 分钟一轮自然得到不同结果
    randomSeed((uint32_t)millis() ^ (uint32_t)time(nullptr) ^ 0x5bf03635u);
    if (hotN > 0) {
        int k = random(hotN);
        if (k < 0) k = 0; if (k >= hotN) k = hotN - 1;
        // ★ 2026-12-15 方案 C：热搜词后面补热度值（用户需求：热搜词太短，信息不足）
        //   例："复仇者联盟5口碑  113万"（两个空格分隔，与新闻标题/摘要风格一致）
        long hv = hotVals[k];
        if (hv > 0) {
            char hvs[16];
            if (hv >= 100000000L)      snprintf(hvs, sizeof(hvs), "%ld.%ld亿", hv / 100000000L, (hv / 10000000L) % 10);
            else if (hv >= 10000L)     snprintf(hvs, sizeof(hvs), "%ld万", hv / 10000L);
            else                       snprintf(hvs, sizeof(hvs), "%ld", hv);
            snprintf(tmpHot, sizeof(tmpHot), "%s  %s", hotPool[k], hvs);
        } else {
            snprintf(tmpHot, sizeof(tmpHot), "%s", hotPool[k]);
        }
        Serial.printf("[hot] pool=%d picked#%d hot=%ld: %s\n", hotN, k + 1, hv, tmpHot);
    }
    // ④ 落盘：热搜 + 候选池 + 轮次游标
    //   ★ 取到才覆盖，取不到就保留上一次的，避免「热点」行被清空 → 首页第 4 行空白。
    //   ★ 首页第 4 行【热点热搜】显示真正的热搜（sHot），热搜没抓到才退回 60s 首条。
    if (tmpHot[0])      utf8SafeCopy(sHot, sizeof(sHot), tmpHot);
    else if (tmpNews[0]) utf8SafeCopy(sHot, sizeof(sHot), tmpNews);
    if (tmpHot[0])      utf8SafeCopy(sNews, sizeof(sNews), tmpHot);
    else if (tmpNews[0]) utf8SafeCopy(sNews, sizeof(sNews), tmpNews);
    if (tmpHot[0])      sHotUpdatedMs = millis();   // ★ 诊断用：记录热搜最后一次更新的时刻
    if (tmpTip[0])  utf8SafeCopy(sTip,  sizeof(sTip),  tmpTip);
    // ★★★ 2026-12-16 候选池策略（用户反馈「旧闻」+「只有热搜，六行空白」后重做）★★★
    //   ① 新浪抓到（nLive > 0）→ 整池换成新浪的（分钟级新内容）。
    //      绝不掺知乎旧闻 —— 掺了就一定被当成旧闻。
    //   ② 新浪没抓到 → 【保留上一轮的池子】（那份最多也就 10 分钟前，仍然算新），
    //      并把实时段长度置 0 → 渲染时按轮次游标轮换，不会反复播同一条。
    //      【关键】以前这里是「知乎抓到 2 条就把整池替换掉」→
    //      屏幕上只剩两条知乎旧闻，这就是用户说的「旧闻」。
    //   ③ 池子本来就是空的（刚开机 / 连续失败）→ 才用知乎兜底；还不行就空着，
    //      渲染层会显示一行「新闻更新中」，绝不出现「只有热搜、六行空白」。
    if (nLive > 0) {
        sCandCount = nLive;         // 整池 = 新浪实时段
        sCandLive  = nLive;         // 前 nLive 条 = 实时段（永远取最新的）
    } else if (sCandCount == 0) {
        sCandCount = nc;            // 兜底（知乎，≤2 条）
        sCandLive  = 0;             // 不是实时段 → 走轮换游标
    } else {
        sCandLive  = 0;             // 保留上一轮池子 → 轮换显示，别反复播同一条
    }
    sNewsRound++;                 // ★ 轮次游标 +1 → 下一轮从下一条开始取，绝不反复播同一条
    Serial.printf("[news] pool=%d live=%d round=%u hot=%s | tip=%s\n",
                  sCandCount, sCandLive, (unsigned)sNewsRound, sHot, sTip);
    for (int i = 0; i < sCandCount; i++)
        Serial.printf("[news]   %2d: %s  ||  %s\n", i + 1, sCandT[i], sCandS[i]);
}

static void numOrDash(float v, int dec, const char *unit, char *out, int len) {
    if (isnan(v) || isinf(v)) snprintf(out, len, "--%s", unit);
    else if (dec > 0) snprintf(out, len, "%.*f%s", dec, v, unit);
    else snprintf(out, len, "%.0f%s", v, unit);
}

// ★ 2026-12-15：首页体感行新增「实测 x°」= 板载 AHT20 环境温度。
//   AHT20 测量是阻塞式的（startMeasurementReady(true) 要等几十 ms），
//   首页每次重绘都读会拖慢 UI；做 5 秒节流缓存，读取失败时保留上次成功值。
static float sHomeMeasuredTemp = NAN;
static uint32_t sHomeMeasuredMs = 0;
static float homeMeasuredTemp() {
    uint32_t now = millis();
    if (sHomeMeasuredMs == 0 || (uint32_t)(now - sHomeMeasuredMs) >= 5000) {
        sHomeMeasuredMs = now;
        float t = aht20.startMeasurementReady(true) ? aht20.getTemperature_C() : NAN;
        if (!isnan(t) && !isinf(t)) sHomeMeasuredTemp = t;
    }
    return sHomeMeasuredTemp;
}

static const char *aqiText(int aqi) {
    if (aqi<0) return "(--)"; if (aqi<=50) return "优"; if (aqi<=100) return "良";
    if (aqi<=150) return "轻度污染"; return "污染";
}
static const char *weatherText(int code) {
    if (code<0) return "--"; if (code==0) return "晴";
    if (code==1||code==2) return "多云"; if (code==3) return "阴";
    if (code>=45&&code<=48) return "雾"; if (code>=51&&code<=57) return "毛毛雨";
    if (code>=61&&code<=67) return "雨"; if (code>=71&&code<=77) return "雪";
    if (code>=80&&code<=82) return "阵雨"; if (code>=95) return "雷雨"; return "--";
}

static bool allowBusiness() { return !apMode; }

// JSON 值转字符串：数字/字符串都接受，空值给 "--"
static void aiSetStr(char *dst, size_t dstSize, JsonVariant v) {
    if (dstSize == 0) return;
    dst[0] = 0;
    if (v.isNull() || v.isUnbound()) { snprintf(dst, dstSize, "--"); return; }
    if (v.is<const char*>()) {
        const char *s = v.as<const char*>();
        if (!s || !*s) { snprintf(dst, dstSize, "--"); return; }
        snprintf(dst, dstSize, "%s", s);
        return;
    }
    snprintf(dst, dstSize, "%s", v.as<String>().c_str());
}

// ★ 2026-12-22 纯字符串版赋值（设备自取的数据不是 JSON 来的）
//   与 aiSetStr 分开：aiSetStr 的入参是 JsonVariant，传 const char* 会编译不过。
//   空串 = 未设置（用于 Gemini 留白）；其它按原样拷贝。
static void aiSetRaw(char *dst, size_t dstSize, const char *src) {
    if (!dst || dstSize == 0) return;
    if (!src || !src[0]) { dst[0] = 0; return; }
    snprintf(dst, dstSize, "%s", src);
}

static void handleQuote() {
    if (!allowBusiness()) return;
    String body = server.arg("plain");
    if (body.length()==0||body.length()>512) { server.send(400,"text/plain","bad"); return; }
    // 【修复】原来用 strncpy 按字节截断，正好切在 UTF-8 多字节字符中间，
    // 尾部悬空字节被 LVGL 解成非法序列 → 屏幕上「末尾字重复一次」，
    // 并且整条鸡汤的后半段（含「— 人生智慧」等归属）直接丢失。
    // 现在按字符边界安全拷贝，且缓冲区从 80 扩到 256 字节。
    utf8SafeCopy(sQuote, QUOTE_BUF, body.c_str());
    // ★ 2026-12-24：PC 推送的也算「已有内容」→ 之后在线抓取失败时
    //   不能用本地词库把它覆盖掉（sQuoteOnline[0] 对应 sQuote）。
    sQuoteOnline[0] = true;
    sQuoteUpdated=millis(); gQuotePushedAt = millis();
    requestFullRedraw();   // 推送后立即重绘，别等下一轮
    server.send(200,"text/plain","ok");
}
// ===== 三段数据解析（独立接口与合并接口共用）=====
// 入参直接是 providers 对象，避免对嵌套 JsonVariant 再做一次 deserializeJson
static void parseAiDoc(JsonObject prov) {
    // ★ 2026-12-22：先备份设备网页手填的 Gemini 额度。
    //   下面 memset 会清空整个 ai 结构，若 PC 推送里没有 gemini 段
    //   （PC 端确实可能不带），手填值就会被抹掉 → 屏幕变空白。
    //   → 推送结束后若 PC 没给 Gemini，就把手填值放回去。
    char savedGemQuota[24];
    savedGemQuota[0] = 0;
    {
        DeviceConfig cfg; configLoad(cfg);
        if (cfg.gemQuota.length() > 0) {
            snprintf(savedGemQuota, sizeof(savedGemQuota), "%s", cfg.gemQuota.c_str());
        }
    }
    memset(&ai, 0, sizeof(ai));
    ai.valid = true;
    ai.updatedMs = millis();      // ★ 2026-12-16：记录推送时刻，用于 3 分钟保鲜期判定
    ai.srcFromSelf = 0;           // ★ 2026-12-22：来源 = PC 推送（PC 优先）
    if (!prov.isNull()) {
        const char *keys[3] = {"minimax","deepseek","gemini"};
        AiProv *dst[3] = {&ai.minimax, &ai.deepseek, &ai.gemini};
        for (int i=0;i<3;i++) {
            JsonObject o = prov[keys[i]];
            if (o.isNull()) continue;
            aiSetStr(dst[i]->balance, sizeof(dst[i]->balance), o["balance"]);
            aiSetStr(dst[i]->today,   sizeof(dst[i]->today),   o["today_cost"]);
            aiSetStr(dst[i]->requests,sizeof(dst[i]->requests),o["requests"]);
            aiSetStr(dst[i]->tokens,  sizeof(dst[i]->tokens),  o["tokens"]);
            // MiniMax 5 小时窗口 / 每周窗口剩余百分比
            aiSetStr(dst[i]->win5h,   sizeof(dst[i]->win5h),   o["interval_remaining_pct"]);
            aiSetStr(dst[i]->winWeek, sizeof(dst[i]->winWeek), o["weekly_remaining_pct"]);
            aiSetStr(dst[i]->reset5h,  sizeof(dst[i]->reset5h),  o["interval_reset_in"]);
            aiSetStr(dst[i]->resetWeek,sizeof(dst[i]->resetWeek),o["weekly_reset_in"]);
        }
    }
    // ★ 2026-12-22：PC 没给 Gemini 额度 → 用设备网页手填的值；都没设置则留白
    if (savedGemQuota[0] && ai.gemini.balance[0] == 0) {
        snprintf(ai.gemini.balance, sizeof(ai.gemini.balance), "%s", savedGemQuota);
    }
    Serial.printf("[ai] mm bal=%s 5h=%s%% week=%s%% | ds bal=%s cost=%s\n",
                  ai.minimax.balance, ai.minimax.win5h, ai.minimax.winWeek,
                  ai.deepseek.balance, ai.deepseek.today);
}

// ============================================================
// ★ 2026-12-22 AI 用量：设备端自取的结果回填
//
// 【PC 优先规则】
//   自取是异步的，返回时可能已经有更新的 PC 推送到达。
//   → 若当前 ai 数据来自 PC 且仍在保鲜期内 → 直接丢弃自取结果（PC 为准）。
//   → 否则用自取结果覆盖对应字段（未取到的字段保持原值）。
// ============================================================
static void aiApplySelfFetch(const AiFetchResult &r) {
    if (!r.ok) return;
    // ★ NVS 读取放锁外：configLoad 会走 Flash，耗时虽短但没必要占着画布锁
    //   （core0 的 UI 任务在等这把锁 → 整页重绘会被拖慢）。
    char gemQuota[24];
    gemQuota[0] = 0;
    {
        DeviceConfig cfg; configLoad(cfg);
        if (cfg.gemQuota.length() > 0) {
            snprintf(gemQuota, sizeof(gemQuota), "%s", cfg.gemQuota.c_str());
        }
    }
    // ★ 2026-12-22：core1 写 ai、core0 的 UI 任务读 ai → 用画布互斥量串行化，
    //   避免 UI 任务读到「改了一半」的结构（比如 balance 已新、win5h 还是旧）。
    if (xUiMutex) xSemaphoreTake(xUiMutex, portMAX_DELAY);
    // ★ PC 优先：当前已有更新的 PC 推送 → 丢弃本次自取结果
    if (ai.valid && ai.srcFromSelf == 0 &&
        (uint32_t)(millis() - ai.updatedMs) < AI_FRESH_MS) {
        Serial.println("[ai] 已有更新的 PC 推送 → 丢弃本次自取结果（PC 为准）");
        if (xUiMutex) xSemaphoreGive(xUiMutex);
        return;
    }

    // 只覆盖自取真正取到的字段，未取到的保持原值
    if (r.deepseekBalance[0]) {
        aiSetRaw(ai.deepseek.balance, sizeof(ai.deepseek.balance), r.deepseekBalance);
        aiSetRaw(ai.deepseek.today, sizeof(ai.deepseek.today), r.deepseekToday);
    }
    if (r.minimaxBalance[0]) {
        aiSetRaw(ai.minimax.balance, sizeof(ai.minimax.balance), r.minimaxBalance);
        aiSetRaw(ai.minimax.win5h,   sizeof(ai.minimax.win5h),   r.minimax5h);
        aiSetRaw(ai.minimax.winWeek, sizeof(ai.minimax.winWeek), r.minimaxWeek);
        aiSetRaw(ai.minimax.reset5h,   sizeof(ai.minimax.reset5h),   r.minimaxReset5h);
        aiSetRaw(ai.minimax.resetWeek, sizeof(ai.minimax.resetWeek), r.minimaxResetWeek);
    }
    // Gemini：没有远程接口，用网页手填的额度；未设置 → 留白（空串，不是 "--"）
    if (gemQuota[0]) {
        aiSetRaw(ai.gemini.balance, sizeof(ai.gemini.balance), gemQuota);
    } else {
        ai.gemini.balance[0] = 0;   // 未设置 → 留白
    }
    ai.valid = true;
    ai.srcFromSelf = 1;
    ai.updatedMs = millis();
    if (xUiMutex) xSemaphoreGive(xUiMutex);
    requestFullRedraw();
    Serial.println("[ai] 自取已回填（来源=设备自取）");
}

static void parseHermesDoc(JsonObject o) {
    if (o.isNull()) return;
    hermes.sessions=o["sessions"]|0; hermes.tokens=o["tokens"]|0;
    hermes.streak=o["streak"]|0; hermes.model=o["model"]|"";
    hermes.cliSessions=o["cli_sessions"]|0;
    hermes.dbMb=(float)(o["db_mb"]|0.0);
    hermes.updated=millis();
    Serial.printf("[hermes] sessions=%d tokens=%d streak=%d cli=%d db=%.1fMB model=%s\n",
                  hermes.sessions, hermes.tokens, hermes.streak,
                  hermes.cliSessions, hermes.dbMb, hermes.model.c_str());
}

static void parseWorkBuddyDoc(JsonObject o) {
    if (o.isNull()) return;
    wb.online=o["online"]|false; wb.task=o["task"]|""; wb.state=o["state"]|"";
    // 兼容两套字段名：sessions/sessions_today、doing/in_progress
    wb.sessions = o["sessions_today"].isNull() ? (o["sessions"]|0) : (o["sessions_today"]|0);
    wb.tokens  = o["tokens_today"].isNull()  ? (o["tokens"]|0)  : (o["tokens_today"]|0);
    wb.doing   = o["in_progress"].isNull()   ? (o["doing"]|0)   : (o["in_progress"]|0);
    wb.todo=o["todo"]|0; wb.done=o["done"]|0;
    wb.model=o["model"]|""; wb.ip=o["host_ip"]|o["ip"]|"";
    wb.updated=millis();
    Serial.printf("[wb] %s task=%s todo=%d doing=%d done=%d sess=%d tok=%d model=%s ip=%s\n",
                  wb.online?"在线":"离线", wb.task.c_str(), wb.todo, wb.doing, wb.done,
                  wb.sessions, wb.tokens, wb.model.c_str(), wb.ip.c_str());
}

static void handleAi() {
    if (!allowBusiness()) return;
    String body = server.arg("plain");
    if (body.length()==0||body.length()>2048) { server.send(400,"text/plain","bad"); return; }
    aiPayload=body;
    JsonDocument doc;
    if (!deserializeJson(doc, body)) {
        JsonObject root = doc.as<JsonObject>();
        parseAiDoc(root["providers"]);
        // 兼容旧版顶层字段
        aiSetStr(ai.sessions, sizeof(ai.sessions), root["sessions"]);
        aiSetStr(ai.tokens,  sizeof(ai.tokens),  root["tokens"]);
        aiSetStr(ai.model,   sizeof(ai.model),   root["model"]);
    }
    requestFullRedraw(); server.send(200,"text/plain","ok");
}
static void handleHermes() {
    if (!allowBusiness()) return;
    JsonDocument doc; DeserializationError err=deserializeJson(doc,server.arg("plain"));
    if (err) { server.send(400,"text/plain","bad"); return; }
    parseHermesDoc(doc.as<JsonObject>());
    requestFullRedraw(); server.send(200,"text/plain","ok");
}
static void handleWorkBuddy() {
    if (!allowBusiness()) return;
    JsonDocument doc; DeserializationError err=deserializeJson(doc,server.arg("plain"));
    if (err) { server.send(400,"text/plain","bad"); return; }
    parseWorkBuddyDoc(doc.as<JsonObject>());
    requestFullRedraw(); server.send(200,"text/plain","ok");
}
// 合并接口：PC 端一次推送一个文件，内含 hermes / workbuddy / ai 三段
// body = { "hermes":{...}, "workbuddy":{...}, "ai": { "providers":{...} } }
static void handleStatus() {
    if (!allowBusiness()) return;
    String body = server.arg("plain");
    if (body.length()==0||body.length()>4096) { server.send(400,"text/plain","bad"); return; }
    JsonDocument doc; DeserializationError err=deserializeJson(doc,body);
    if (err) { server.send(400,"text/plain","bad"); return; }
    JsonObject root = doc.as<JsonObject>();
    parseHermesDoc(root["hermes"]);
    parseWorkBuddyDoc(root["workbuddy"]);
    // AI 段：直接取 ai.providers，不做嵌套反序列化
    JsonObject aiObj = root["ai"].as<JsonObject>();
    if (!aiObj.isNull()) parseAiDoc(aiObj["providers"].as<JsonObject>());
    requestFullRedraw(); server.send(200,"text/plain","ok");
}
static void handleHealth() {
    // 返回设备身份信息：PC 端可以据此确认「连上的是不是那台 K10」，
    // 也能在设备 IP 变了之后，从扫描结果里读出新 IP。
    JsonDocument doc;
    doc["ok"] = true;
    doc["name"] = DEVICE_NAME;
    doc["model"] = "UniHiker K10";
    doc["fw"] = FW_VERSION;
    doc["ip"] = WiFi.localIP().toString();
    doc["mac"] = WiFi.macAddress();
    doc["ssid"] = WiFi.SSID();
    doc["ap"] = apMode;
    doc["mdns"] = "k10.local";
    sendJson(doc,200);
}
// ===== 网页：修改 WiFi 表单（两个页面共用）=====
// 单独走 /api/wifi，只改 ssid/pass，**不动主题与电台清单** ——
// 复用 /api/config 会把没填的 theme/stations 覆盖成空。
static const char *wifiFormHtml =
    "<h2>② 修改 WiFi（当前：%CFG_SSID%）</h2>"
    "<form method='post' action='/api/wifi'>"
    "<p><b>Wi-Fi 名称</b>（路由器 SSID）<br>"
    "<input name='ssid' size='30' placeholder='例如 MyHomeWiFi' value='%CFG_SSID%'></p>"
    "<p><b>Wi-Fi 密码</b>（留空 = 保持原密码不变）<br>"
    "<input name='pass' type='password' size='30' placeholder='要改密码就填新密码'></p>"
    "<p><label><input type='checkbox' name='clearPass' value='1'> "
    "清除已保存的密码（连开放网络时用）</label></p>"
    "<p><button type='submit'>保存并重启</button></p>"
    "</form>"
    "<p class='sub'>保存后设备会自动重启并连接新 WiFi。"
    "如果新密码填错导致连不上，<b>长按 A+B</b> 键可回到配网模式重填。"
    "（提示：本机固件在 WiFi 连接失败时会自动切到 AP 配网模式，不会彻底失联。）</p>";

// ===== 网页：PC 端 IP 与 API Key 手动配置表单（两个页面共用）=====
// 放在设备端的意义：
//   1. 换 PC / 换人接手时，在设备网页上就能看到并修改 IP 与 Key，不用翻聊天记录；
//   2. 也方便把配置「导出」到新电脑。
static const char *pcConfigFormHtml =
    "<div class='box'>这里填的是<b>运行 K10PushQuoteAI.exe 的那台电脑</b>的信息。"
    "保存后写入设备 Flash，断电不丢，<b>不会让设备重启</b>，可以接着填下面的表单。</div>"
    "<form method='post' action='/api/pcconfig'>"
    "<p><b>PC 推送端 IP</b>（推送程序所在电脑的 IP）<br>"
    "<input name='pcIp' size='24' placeholder='例如 192.168.1.50' value='%CFG_PCIP%'></p>"
    "<p><b>DeepSeek API Key</b><br>"
    "<input name='dsKey' size='40' placeholder='sk-...（留空表示不配置）' value='%CFG_DSKEY%'></p>"
    "<p><b>MiniMax API Key</b><br>"
    "<input name='mmKey' size='40' placeholder='sk-cp-...（留空表示不配置）' value='%CFG_MMKEY%'></p>"
    "<p><b>Gemini API Key</b><br>"
    "<input name='gmKey' size='40' placeholder='AIza...（留空表示不配置）' value='%CFG_GMKEY%'></p>"
    "<p><b>Gemini 额度</b>（Gemini 不提供额度查询接口，这里手填）<br>"
    "<input name='gemQuota' size='40' placeholder='例如 1200 次/月（留空表示未设置，屏幕留白）' value='%CFG_GMQUOTA%'></p>"
    "<p><button type='submit'>保存配置（不重启）</button></p>"
    "</form>"
    "<p class='sub'>这些值保存在设备 Flash 里，断电不丢。"
    "PC 端的 <code>K10PushQuoteAI.exe</code> 运行时会<b>自动来设备上取走</b>，"
    "所以在这里填一次，PC 上就不用再填了。"
    "留空即表示不配置该平台，屏幕显示「未配置 Key」。</p>";

// ===== 网页：使用说明（两个页面共用，简版）=====
static const char *usageBriefHtml =
    "<h2>使用与配网说明</h2>"
    "<ol>"
    "<li><b>配网</b>：长按 A+B 键 → 连热点 <code>k10-screen</code> → "
    "浏览器开 <code>192.168.4.1</code>，"
    "<b>① 先填「PC 端 IP 与 API Key」</b>点「保存配置」（<b>不重启</b>）→ "
    "<b>② 再填「Wi-Fi」</b>点「保存并重启」。</li>"
    "<li><b>推送</b>：PC 双击 <code>K10PushQuoteAI.exe</code>（无需装 Python），"
    "它会自动找到设备并把上面填的 Key 同步回 PC。</li>"
    "<li><b>换 WiFi</b>：再长按 A+B 回配网页；IP 变了不用管，exe 会自动重找。</li>"
    "</ol>";

// ===== 网页：共用样式 =====
// ===== 网页：电台管理片段（2026-12-17）=====
//
// 【设计要点】
//   1. 列表用 JS 从 /api/radio/list 拉 JSON 动态渲染 —— 135 个内置台
//      不会变成几百 KB 的 HTML。
//   2. 增/删/排序走 fetch POST，改完只重渲染列表，不整页重载。
//   3. 三处入口（192.168.4.1 / k10.local / IP/setup）共用同一个片段，
//      所以在哪都能管电台。
static const char *radioManageHtml =
    "<h2>电台管理</h2>"
    "<div class='box'>"
    "<b>① 新增电台</b>（只填台名和地址即可，采样率/声道由设备自动识别）"
    "<p><b>台名</b>（留空自动从地址末段取）<br>"
    "<input id='rnName' size='24' placeholder='例如：中国之声'></p>"
    "<p><b>电台地址</b>（必填，http:// 或 https:// 开头）<br>"
    "<input id='rnUrl' size='46' placeholder='http://example.com/live/123/64k.m3u8'></p>"
    "<p><button type='button' onclick=\"rnAdd()\">新增电台</button> "
    "<span id='rnMsg' style='color:#c30'></span></p>"
    "<p style='font-size:13px;color:#555'><b>支持的地址格式（三种）：</b><br>"
    "1) <b>HLS 直播流</b>（推荐，兼容性最好）：地址以 <code>.m3u8</code> 结尾<br>"
    "　 例：<code>http://ls-hw.qtfm.cn/live/4915/64k.m3u8</code><br>"
    "　 例：<code>http://live.xmcdn.com/live/2684/64.m3u8</code><br>"
    "2) <b>MP3 直链</b>：地址以 <code>.mp3</code> 结尾<br>"
    "　 例：<code>https://lhttp.qtfm.cn/live/20500150/64k.mp3</code><br>"
    "3) <b>AAC 直链</b>：地址以 <code>.aac</code> 结尾<br>"
    "　 例：<code>http://example.com/stream.aac</code><br>"
    "<b>说明：</b>设备按地址后缀判断格式（.m3u8 / .aac / 其余按 MP3），"
    "并会在运行时嗅探校验，格式不对会提示「无法解码」而不是死机。"
    "自建台最多 16 个。</p>"
    "</div>"
    "<div class='box'>"
    "<b>② 电台列表</b>（共 <span id='rnCount'>-</span> 个，"
    "<span style='color:#888'>置顶 = 移到第 1 位；上移/下移 = 与相邻台交换</span>）"
    "<div style='max-height:420px;overflow:auto;border:1px solid #ddd;border-radius:4px'>"
    "<table style='font-size:13px'><thead><tr>"
    "<th style='width:34px'>#</th><th style='width:36%'>台名</th><th>地址</th>"
    "<th style='width:190px'>操作</th></tr></thead>"
    "<tbody id='rnBody'></tbody></table></div>"
    "<p style='font-size:13px;color:#555'><b>说明：</b>"
    "内置台和自建台都可以删除（内置台删掉后重启不会回来）；"
    "删除内置台不影响固件里的数据，恢复出厂设置即可复原。"
    "当前正在播放的台用 <b>▶</b> 标记。</p>"
    "<div id='rnDelWrap' style='display:none;margin-top:12px'>"
    "<b>已删除的内置台</b>（可一键放回原位置）"
    "<table style='font-size:13px'><thead><tr><th>台名</th><th colspan='3'>操作</th></tr></thead>"
    "<tbody id='rnDelBody'></tbody></table></div>"
    "</div>"
    "<script>"
    "function rnEsc(s){return String(s==null?'':s).replace(/&/g,'&amp;').replace(/</g,'&lt;')"
    ".replace(/>/g,'&gt;').replace(/\"/g,'&quot;');}"
    "function rnLoad(){"
    "  fetch('/api/radio/list').then(function(r){return r.json();}).then(function(d){"
    "    document.getElementById('rnCount').textContent=d.count;"
    "    var h='';"
    "    for(var i=0;i<d.items.length;i++){var it=d.items[i];"
    "      h+='<tr><td>'+(i+1)+'</td><td>'+(d.cur===it.i?'&#9654; ':'')+rnEsc(it.name)"
    "        +(it.custom?'<span style=\"color:#888\">（自建）</span>':'')+'</td>'"
    "        +'<td style=\"word-break:break-all;font-size:12px\">'+rnEsc(it.url)+'</td><td>'"
    "        +'<button type=\"button\" onclick=\"rnMove(\\''+it.i+'\\',\\'top\\')\">置顶</button> '"
    "        +'<button type=\"button\" onclick=\"rnMove(\\''+it.i+'\\',\\'up\\')\">上移</button> '"
    "        +'<button type=\"button\" onclick=\"rnMove(\\''+it.i+'\\',\\'down\\')\">下移</button> '"
    "        +'<button type=\"button\" onclick=\"rnDel(\\''+it.i+'\\')\">删除</button></td></tr>';"
    "    }"
    "    document.getElementById('rnBody').innerHTML=h;"
    "    var dh='';"
    "    for(var k=0;k<(d.deleted||[]).length;k++){var dd=d.deleted[k];"
    "      dh+='<tr><td style=\"font-size:12px\">'+rnEsc(dd.name)+'</td>'"
    "        +'<td colspan=\"3\"><button type=\"button\" onclick=\"rnRestore(\\''+dd.src+'\\')\">恢复此台</button></td></tr>';"
    "    }"
    "    document.getElementById('rnDelBody').innerHTML=dh;"
    "    document.getElementById('rnDelWrap').style.display=(d.deleted&&d.deleted.length)?'block':'none';"
    "  }).catch(function(e){document.getElementById('rnMsg').textContent='读取列表失败';});"
    "}"
    "function rnRestore(src){"
    "  var m=document.getElementById('rnMsg');"
    "  rnPost('/api/radio/restore','idx='+src).then(function(d){m.textContent=d.msg;rnLoad();});"
    "}"
    "function rnPost(u,b){"
    "  return fetch(u,{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},"
    "    body:b}).then(function(r){return r.json();});"
    "}"
    "function rnAdd(){"
    "  var n=document.getElementById('rnName').value,u=document.getElementById('rnUrl').value,"
    "      m=document.getElementById('rnMsg');"
    "  if(!u){m.textContent='请填写电台地址';return;}"
    "  rnPost('/api/radio/add','name='+encodeURIComponent(n)+'&url='+encodeURIComponent(u))"
    "   .then(function(d){m.textContent=d.msg;if(d.ok){document.getElementById('rnUrl').value='';"
    "     document.getElementById('rnName').value='';rnLoad();}});"
    "}"
    "function rnDel(i){"
    "  if(!confirm('确定删除第 '+(parseInt(i)+1)+' 个电台？'))return;"
    "  var m=document.getElementById('rnMsg');"
    "  rnPost('/api/radio/delete','idx='+i).then(function(d){m.textContent=d.msg;rnLoad();});"
    "}"
    "function rnMove(i,dir){"
    "  var m=document.getElementById('rnMsg');"
    "  rnPost('/api/radio/move','idx='+i+'&dir='+dir).then(function(d){m.textContent=d.msg;rnLoad();});"
    "}"
    "document.addEventListener('DOMContentLoaded',rnLoad);"
    "</script>";

static const char *pageStyle =    "<style>body{font-family:'Microsoft YaHei',system-ui,sans-serif;"
    "max-width:760px;margin:0 auto;padding:16px;line-height:1.7;color:#222}"
    "h1{font-size:22px;margin:0 0 4px}h2{font-size:17px;margin:22px 0 8px;"
    "border-left:4px solid #2a7;padding-left:8px}"
    ".sub{color:#666;font-size:13px;margin:0 0 18px}"
    "table{border-collapse:collapse;width:100%;font-size:14px;margin:6px 0}"
    "td,th{border:1px solid #ddd;padding:6px 8px;text-align:left;vertical-align:top}"
    "th{background:#f2f7f5}code{background:#f4f4f4;padding:1px 5px;border-radius:3px;"
    "font-family:Consolas,monospace;font-size:13px}"
    "ol,ul{margin:6px 0 6px 20px;padding:0}li{margin:4px 0}"
    ".box{background:#f7fbf9;border:1px solid #cfe6de;border-radius:6px;padding:10px 12px;"
    "margin:10px 0}.warn{background:#fff8ec;border-color:#f0dcae}"
    "input,select,textarea{font-size:15px;padding:6px;max-width:100%;box-sizing:border-box}"
    "form p{margin:10px 0}button{font-size:16px;padding:8px 18px;background:#2a7;"
    "color:#fff;border:0;border-radius:5px;cursor:pointer}"
    "</style>";

// ===== 网页 A：AP 配网模式（192.168.4.1）=====
// 内容：表单 + 详细的配网配置说明（怎么连热点、填什么、保存后去哪）
static const char *setupHtml =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>K10 配置</title>" "<style>body{font-family:'Microsoft YaHei',system-ui,sans-serif;"
    "max-width:760px;margin:0 auto;padding:16px;line-height:1.7;color:#222}"
    "h1{font-size:22px;margin:0 0 4px}h2{font-size:17px;margin:22px 0 8px;"
    "border-left:4px solid #2a7;padding-left:8px}"
    ".sub{color:#666;font-size:13px;margin:0 0 18px}"
    ".box{background:#f7fbf9;border:1px solid #cfe6de;border-radius:6px;padding:10px 12px;"
    "margin:10px 0}.warn{background:#fff8ec;border-color:#f0dcae}"
    "code{background:#f4f4f4;padding:1px 5px;border-radius:3px;"
    "font-family:Consolas,monospace;font-size:13px}"
    "input,select,textarea{font-size:15px;padding:6px;max-width:100%;box-sizing:border-box}"
    "form p{margin:10px 0}button{font-size:16px;padding:8px 18px;background:#2a7;"
    "color:#fff;border:0;border-radius:5px;cursor:pointer}</style>"
    "</head><body>"
    "<h1>K10 配置</h1><p class='sub'>当前处于 AP 配网模式（热点 <code>k10-screen</code>，"
    "本机地址 <code>192.168.4.1</code>）</p>"
    "<div class='box warn'><b>提示：</b>此页面必须先连上 K10 建立的热点 "
    "<code>k10-screen</code> 才能打开。</div>"
    "<div class='box warn'><b>本页有两个表单，请按 ① → ② 的顺序填，不要颠倒：</b><br>"
    "<b>① 先填「PC 端 IP 与 API Key」</b>（就是运行 <code>K10PushQuoteAI.exe</code> 的那台电脑的 IP，"
    "以及各平台 API Key），点「保存配置」—— <b>这一步不会重启</b>；<br>"
    "<b>② 再填「Wi-Fi」</b>（路由器名称和密码），点「保存并重启」—— "
    "这一步设备会<b>立刻重启并离开热点</b>，网页随即断开。<br>"
    "<b>为什么不能反过来？</b>② 一按就重启，如果 ① 还没保存，"
    "你就得再进一次 AP 模式才能补填。</div>"
    "<h2>一、怎么进到这个页面</h2>"
    "<ol>"
    "<li>给 K10 通电，屏幕亮起后<b>长按 A+B 键</b>约 1 秒。</li>"
    "<li>屏幕显示「AP 配置模式 / 热点 k10-screen / 本机地址 192.168.4.1」。</li>"
    "<li>电脑或手机连上 WiFi 热点 <code>k10-screen</code>（密码通常为空）。</li>"
    "<li>浏览器打开 <code>192.168.4.1</code> 即可看到本页。</li>"
    "</ol>"
    "<h2>二、① 先填 PC 端 IP 与 API Key</h2>"
    "%PLACEHOLDER_PCFORM%"
    "<h2>三、② 再填 Wi-Fi（保存后设备重启并联网）</h2>"
    "<form method='post' action='/api/config'>"
    "<p><b>Wi-Fi SSID</b>（家里路由器的名称）<br>"
    "<input name='ssid' size='30' placeholder='例如 MyHomeWiFi' value='%CFG_SSID%'></p>"
    "<p><b>Wi-Fi 密码</b>（留空 = 保持原密码不变）<br>"
    "<input name='pass' type='password' size='30' placeholder='路由器密码（留空 = 保持原密码）'></p>"
    "<p><label><input type='checkbox' name='clearPass' value='1'> 清除已保存的密码（连开放网络时用）</label></p>"
    "<p><b>主题</b>（屏幕配色）<br><select name='theme'>"
    "<option value='0'>深空蓝</option><option value='1'>极光绿</option>"
    "<option value='2'>琥珀橙</option><option value='3'>星云紫</option>"
    "<option value='4'>全黑</option>"
    // ★ 2026-12-24 新增 10 款（与 include/theme.h 的 THEMES[] 顺序严格一致）
    "<option value='5'>烈焰红</option><option value='6'>荧光绿</option>"
    "<option value='7'>电光青</option><option value='8'>品红洋红</option>"
    "<option value='9'>熔岩橙</option><option value='10'>紫外罗兰</option>"
    "<option value='11'>薄荷青</option><option value='12'>赛博粉</option>"
    "<option value='13'>深海靛</option><option value='14'>亮纸白</option>"
    // ★ 2026-12-24 再新增 5 款大反差主题（高饱和亮底 + 浅板块 + 深字撞色）
    "<option value='15'>柠檬黄</option><option value='16'>中国红</option>"
    "<option value='17'>天空蓝</option><option value='18'>桃红</option>"
    "<option value='19'>落日橙</option>"
    // ★ 2026-12-24 再新增 5 款高亮高饱和主题（补齐绿/青/紫/洋红/艳橙色相）
    "<option value='20'>荧光祖母绿</option><option value='21'>湖蓝青</option>"
    "<option value='22'>电光紫</option><option value='23'>正品红</option>"
    "<option value='24'>玫金橙</option>"
    // ★ 2026-12-24 再新增 6 款自然色系主题（牛仔/咖啡/勃艮第/牛油果/玫瑰陶/亚麻米）
    "<option value='25'>牛仔蓝</option><option value='26'>咖啡棕</option>"
    "<option value='27'>勃艮第</option><option value='28'>牛油果绿</option>"
    "<option value='29'>玫瑰陶</option><option value='30'>亚麻米</option>"
    "</select></p>"
    // ★ 2026-12-24 开机自动换一款：勾选后设备每次开机上电都会在当前主题基础上
    //   向下顺序换一款（共 %THEME_COUNT% 款轮换）；不勾选则固定用上面选中的那一款。
    "<p><label><input type='checkbox' name='themeAuto' value='1'%THEME_AUTO_CHK%> "
    "开机自动换一款主题（每次上电往后换一款，共 %THEME_COUNT% 款轮换）</label></p>"
    "<p><b>电台清单 JSON</b>（不填就用内置清单）<br>"
    "<textarea name='stations' rows='5' cols='44' "
    "placeholder='[{\"name\":\"示例\",\"url\":\"http://...\"}]'></textarea></p>"
    "<p><button type='submit'>保存并重启</button></p>"
    "</form>"
    "<div class='box'><b>点「保存并重启」后会发生什么：</b><br>"
    "1. 配置写入 Flash，设备自动重启；<br>"
    "2. 设备断开 <code>k10-screen</code> 热点，连接你填写的路由器 WiFi；<br>"
    "3. 几秒后设备屏幕上会显示新的 <b>IP 地址</b>；<br>"
    "4. PC 与 K10 连同一个 WiFi，打开 <code>k10.local</code> 即可查看完整说明页。</div>"
    "<h2>四、配完网之后怎么用</h2>"
    "%PLACEHOLDER_RADIOMGMT%"
    "<ol>"
    "<li>PC 双击运行 <code>K10PushQuoteAI.exe</code>（无需安装 Python）。</li>"
    "<li>它会自动找到这台 K10，并把上面 ① 里填好的 <b>PC IP 和 API Key 同步回 PC</b>，"
    "所以 ① 的表单<b>填一次就够了</b>，PC 上不用再手填。</li>"
    "<li>配置保存在 <code>%APPDATA%\\K10Push\\</code>，之后直接双击即可。</li>"
    "<li>IP 变了完全不用管 —— 程序每次运行都会自动重新发现。</li>"
    "</ol>"
    "<h2>五、其它</h2>"
    "<ul>"
    "<li>运行中想改 WiFi：再<b>长按 A+B</b> 回到本页。</li>"
    "<li>屏幕按键：A 切页，B 看环境/网络详情，长按 A+B 进配网。</li>"
    "<li>设备 HTTP 接口：本机 <code>80</code> 端口，域名 <code>k10.local</code>。</li>"
    "</ul>"
    "<div class='box warn'><b>最后一步别忘了：</b>设备重启联网之后，"
    "<b>把电脑/手机从热点 <code>k10-screen</code> 切回你的路由器 WiFi</b>"
    "（设备和电脑必须在同一个 WiFi 上），再双击 <code>K10PushQuoteAI.exe</code> —— "
    "它会自动找到设备，把 ① 里填的 IP 和 Key 同步回电脑，屏幕即显示真实余额。</div>"
    "%PLACEHOLDER_USAGE%"
    "</body></html>";

// ===== 网页 B：正常联网后的说明首页（k10.local/）=====
// 内容：设备实时状态 + 详细配网配置说明 + 完整使用与排障说明
static const char *infoHtml =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>K10 信息屏 · 使用说明</title>" "<style>body{font-family:'Microsoft YaHei',system-ui,sans-serif;"
    "max-width:760px;margin:0 auto;padding:16px;line-height:1.7;color:#222}"
    "h1{font-size:22px;margin:0 0 4px}h2{font-size:17px;margin:22px 0 8px;"
    "border-left:4px solid #2a7;padding-left:8px}"
    ".sub{color:#666;font-size:13px;margin:0 0 18px}"
    "table{border-collapse:collapse;width:100%;font-size:14px;margin:6px 0}"
    "td,th{border:1px solid #ddd;padding:6px 8px;text-align:left;vertical-align:top}"
    "th{background:#f2f7f5}code{background:#f4f4f4;padding:1px 5px;border-radius:3px;"
    "font-family:Consolas,monospace;font-size:13px}"
    "ol,ul{margin:6px 0 6px 20px;padding:0}li{margin:4px 0}"
    ".box{background:#f7fbf9;border:1px solid #cfe6de;border-radius:6px;padding:10px 12px;"
    "margin:10px 0}.warn{background:#fff8ec;border-color:#f0dcae}</style>"
    "</head><body>"
    "<h1>K10 信息屏 · 使用说明</h1>"
    "<p class='sub'>UniHiker K10 · 固件 " FW_VERSION " · 域名 <code>k10.local</code></p>"
    "<h2>当前设备状态</h2>"
    "<table><tr><th>项目</th><th>值</th></tr>"
    "<tr><td>IP 地址</td><td>%DEVICE_IP%</td></tr>"
    "<tr><td>Wi-Fi</td><td>%DEVICE_SSID%</td></tr>"
    "<tr><td>MAC</td><td>%DEVICE_MAC%</td></tr>"
    "<tr><td>运行模式</td><td>%DEVICE_MODE%</td></tr>"
    "<tr><td>HTTP 端口</td><td>80（PC 推送目标）</td></tr>"
    "</table>"
    "<h2>① 填写 PC 端 IP 与 API Key（填一次就够，PC 端会自动取走）</h2>"
    "%PLACEHOLDER_PCFORM%"
    "%PLACEHOLDER_WIFIFORM%"
    "<div class='box warn'><b>顺序提示：</b>如果这次要<b>同时</b>改 Key 和 WiFi，"
    "请<b>先保存上面的 ① 表格</b>，再动下面的 ② —— "
    "② 保存后设备会立刻重启联网，这一页会短暂打不开。</div>"
    "<h2>一、配网配置（首次使用 / 换 WiFi）</h2>"
    "<ol>"
    "<li>K10 通电，<b>长按 A+B 键</b>约 1 秒，屏幕显示「AP 配置模式」。</li>"
    "<li>电脑或手机连接 K10 建立的热点 <code>k10-screen</code>。</li>"
    "<li>浏览器打开 <code>192.168.4.1</code>，进入配置页。</li>"
    "<li><b>先填「PC 端 IP 与 API Key」表单</b>，点「保存配置」（不重启，可以先填）。</li>"
    "<li>再填 <b>Wi-Fi 名称</b> 与 <b>Wi-Fi 密码</b>，选择主题，按「保存并重启」。</li>"
    "<li>设备自动连上路由器，几秒后屏幕上会显示新的 IP 地址。</li>"
    "</ol>"
    "<div class='box'><b>保存后：</b>设备断开 <code>k10-screen</code> 热点并连接你填写的 WiFi；"
    "配置写入 Flash，断电重启依然保留。</div>"
    "<h2>二、连接 PC 推送端</h2>"
    "<ol>"
    "<li>PC 与 K10 连接<b>同一个 WiFi</b>（同一网段即可）。</li>"
    "<li>双击运行 <code>K10PushQuoteAI.exe</code>（单文件，<b>不需要装 Python</b>）。</li>"
    "<li>首次运行进入配置向导：自动扫描并找到本设备 → 询问各平台 API Key（<b>可留空</b>）。</li>"
    "<li>配置保存在 <code>%APPDATA%\\K10Push\\</code>，之后直接双击即可，不再询问。</li>"
    "<li>常驻推送：<code>K10PushQuoteAI.exe --loop 60</code>（每 60 秒推一次）。</li>"
    "</ol>"
    "<div class='box'><b>IP 变了怎么办：</b>完全不用管。程序内置三级自动发现 —— "
    "① UDP 广播（8267 端口）② mDNS 解析 <code>k10.local</code> ③ 网段并发扫描。"
    "命中后会自动把新 IP 写回配置文件。</div>"
    "<h2>三、API Key 说明（可留空）</h2>"
    "<table><tr><th>平台</th><th>申请地址</th><th>屏幕显示</th></tr>"
    "<tr><td>DeepSeek</td><td>platform.deepseek.com/api_keys</td><td>余额(CNY)、今日消耗</td></tr>"
    "<tr><td>MiniMax</td><td>platform.minimaxi.com</td><td>M Plan 剩余(5h/周)</td></tr>"
    "<tr><td>Gemini</td><td>aistudio.google.com/apikey</td><td>本地计数</td></tr>"
    "</table>"
    "<p>留空则该屏显示「未配置 Key」，<b>不影响</b>鸡汤、天气、状态等其它功能。</p>"
    "<h2>四、屏幕按键</h2>"
    "<table><tr><th>按键</th><th>作用</th></tr>"
    "<tr><td>A 单击</td><td>切换页面（首页 → AI 用量 → 状态 → 电台）</td></tr>"
    "<tr><td>B 单击</td><td>查看环境传感器 / 网络信息（含 IP）</td></tr>"
    "<tr><td>长按 A+B</td><td>进入 AP 配网模式</td></tr>"
    "<tr><td>双击 B</td><td>静音开关</td></tr>"
    "<tr><td>双击 A</td><td>音量 +10%</td></tr>"
    "</table>"
    "%PLACEHOLDER_RADIOMGMT%"
    "<h2>五、常见问题</h2>"
    "<ul>"
    "<li><b>推送超时</b> —— 确认 PC 与 K10 同一网段；Windows 防火墙放行 UDP 8267；"
    "路由器若开启「AP 隔离」请关闭。</li>"
    "<li><b>显示「未配置 Key」</b> —— 正常，说明该平台未填 Key，重跑 exe 补填即可。</li>"
    "<li><b>DeepSeek 显示「查询失败」</b> —— Key 无效或余额不足，检查是否复制完整。</li>"
    "<li><b>找不到设备</b> —— 按 B 键看屏幕上的 IP，或用 "
    "<code>K10PushQuoteAI.exe --device &lt;IP&gt;</code> 手动指定。</li>"
    "</ul>"
    "<h2>六、HTTP 接口</h2>"
    "<table><tr><th>路径</th><th>说明</th></tr>"
    "<tr><td>/api/health</td><td>设备身份与状态（本机即当前页）</td></tr>"
    "<tr><td>/api/status</td><td>合并推送：Hermes + WorkBuddy + AI</td></tr>"
    "<tr><td>/api/ai</td><td>AI 三屏用量</td></tr>"
    "<tr><td>/api/quote</td><td>鸡汤文</td></tr>"
    "<tr><td>/api/hermes</td><td>Hermes 状态</td></tr>"
    "<tr><td>/api/workbuddy</td><td>WorkBuddy 状态</td></tr>"
    "<tr><td>/setup</td><td>配置页</td></tr>"
    "</table>"
    "<div class='box warn'>本页面由设备自身提供，断开 WiFi 后不可访问。"
    "配网过程中请使用 <code>192.168.4.1</code>。</div>"
    "</body></html>";

// 把占位符替换成设备实时值（HTML 是静态常量，这里做一次字符串插值）
// 两个页面（k10.local 说明首页 / 192.168.4.1 配网页）共用同一套占位符替换逻辑。
static String fillPlaceholders(String h) {
    DeviceConfig c; configLoad(c);
    // 注意顺序：先插入片段（片段内部也带占位符），再替换各占位符，
    // 否则片段里的 %CFG_*% 永远不会被替换，表单输入框会是空的。
    h.replace("%PLACEHOLDER_PCFORM%", pcConfigFormHtml);
    h.replace("%PLACEHOLDER_USAGE%", usageBriefHtml);
    h.replace("%PLACEHOLDER_WIFIFORM%", wifiFormHtml);
    h.replace("%PLACEHOLDER_RADIOMGMT%", radioManageHtml);
    h.replace("%FW_VERSION%", FW_VERSION);
    h.replace("%DEVICE_IP%", WiFi.localIP().toString().c_str());
    h.replace("%DEVICE_SSID%", WiFi.SSID().c_str());
    h.replace("%DEVICE_MAC%", WiFi.macAddress().c_str());
    h.replace("%DEVICE_MODE%", apMode ? "AP 配网模式" : "已连接 WiFi");
    h.replace("%CFG_PCIP%",  c.pcIp.c_str());
    h.replace("%CFG_DSKEY%", c.dsKey.c_str());
    h.replace("%CFG_MMKEY%", c.mmKey.c_str());
    h.replace("%CFG_GMKEY%", c.gmKey.c_str());
    h.replace("%CFG_GMQUOTA%", c.gemQuota.c_str());
    // WiFi 表单回填：当前已连的 SSID（连不上时用 NVS 里保存的）
    String ssid = WiFi.status() == WL_CONNECTED ? WiFi.SSID() : c.ssid;
    h.replace("%CFG_SSID%", ssid.c_str());
    // ★ 2026-12-24 开机自动换一款：勾选状态回填 + 主题总数
    h.replace("%THEME_AUTO_CHK%", c.themeAuto ? " checked" : "");
    h.replace("%THEME_COUNT%", String(THEME_COUNT).c_str());
    return h;
}
static String buildInfoHtml() { return fillPlaceholders(String(infoHtml)); }
static void handleSetup() { server.send(200,"text/html",fillPlaceholders(String(setupHtml))); }
static void handleIndex() {
    if (apMode) server.send(200,"text/html",fillPlaceholders(String(setupHtml)));
    else server.send(200,"text/html",buildInfoHtml());
}
// 保存 PC 端 IP 与各平台 API Key（k10.local 网页表单）
// GET /api/pcconfig —— 让 PC 端 exe 能把设备上存的配置拉回本地。
// 安全考量：Key 是明文，所以必须带 confirm=1 才返回明文；
// 不带 confirm 只返回「是否已配置」的掩码信息（供状态显示用）。
static void handlePcConfigGet() {
    DeviceConfig cfg; configLoad(cfg);
    JsonDocument doc;
    doc["pcIp"]  = cfg.pcIp;
    doc["hasDs"] = cfg.dsKey.length() > 0;
    doc["hasMm"] = cfg.mmKey.length() > 0;
    doc["hasGm"] = cfg.gmKey.length() > 0;
    doc["gemQuota"] = cfg.gemQuota;   // ★ 2026-12-22 Gemini 手填额度（不是密钥，无需 confirm）
    if (server.arg("confirm") == "1") {
        doc["DEEPSEEK_API_KEY"] = cfg.dsKey;
        doc["MINIMAX_API_KEY"]  = cfg.mmKey;
        doc["GEMINI_API_KEY"]   = cfg.gmKey;
        Serial.println("[cfg] GET pcconfig (plain)");
    }
    sendJson(doc, 200);
}

static void handlePcConfigSave() {
    DeviceConfig cfg; configLoad(cfg);
    cfg.pcIp = server.arg("pcIp");
    cfg.dsKey = server.arg("dsKey");
    cfg.mmKey = server.arg("mmKey");
    cfg.gmKey = server.arg("gmKey");
    // ★ 2026-12-22 Gemini 额度（手填）。表单留空 = 未设置 → 屏幕留白。
    cfg.gemQuota = server.arg("gemQuota");
    configSave(cfg);
    // ★ 2026-12-22：Key 刚写进去 → 立刻更新「设备可自取」标志，
    //   否则用户填完 Key 还要等下一次自取尝试，屏幕文案才变。
    s_aiSelfCapable = (cfg.dsKey.length() > 0 || cfg.mmKey.length() > 0);
    Serial.printf("[cfg] pcIp=%s dsKey=%d mmKey=%d gmKey=%d gemQuota=%d\n", cfg.pcIp.c_str(),
                  cfg.dsKey.length() > 0, cfg.mmKey.length() > 0, cfg.gmKey.length() > 0,
                  cfg.gemQuota.length() > 0);
    server.send(200, "text/html",
        "<!doctype html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'></head>"
        "<body style=\"font-family:sans-serif;padding:24px\">"
        "<h2>已保存</h2><p>PC IP 与 API Key 已写入设备 Flash。</p>"
        "<p><a href='/'>返回说明页</a></p></body></html>");
}
static void handleConfigSave() {
    DeviceConfig cfg; configLoad(cfg);      // 先读，保留没提交的字段
    String ssid = server.arg("ssid");
    String pass = server.arg("pass");
    String stations = server.arg("stations");
    bool clearPass = server.hasArg("clearPass") && server.arg("clearPass") == "1";
    if (ssid.length() > 0) cfg.ssid = ssid;
    if (pass.length() > 0)      cfg.pass = pass;
    else if (clearPass)         cfg.pass = "";   // 勾选「清除密码」才置空
    if (server.hasArg("theme")) {
        int t = server.arg("theme").toInt();
        if (t >= 0 && t < THEME_COUNT) cfg.theme = (uint8_t)t;   // ★ 越界值忽略，别写坏 NVS
    }
    // ★ 2026-12-24 开机自动换一款：复选框勾上 = 开，没勾 = 关。
    //   注意：网页表单里这个复选框每次提交都会出现，所以「没勾」= 明确的关闭，
    //   不是「保持原值」。
    cfg.themeAuto = (server.hasArg("themeAuto") && server.arg("themeAuto") == "1") ? 1 : 0;
    sThemeAuto = (cfg.themeAuto != 0);
    Serial.printf("[cfg] theme=%u auto=%d\n", cfg.theme, (int)cfg.themeAuto);
    if (stations.length() > 0) cfg.stationsJson = stations;   // 留空 = 保持原清单
    cfg.apMode = 0;   // 配网完成 → 取消「开机进 AP」标志，重启后正常联网
    configSave(cfg); server.send(200,"text/plain","ok"); delay(500); ESP.restart();
}
// 只改 WiFi（ssid/pass），主题 / 电台 / PC配置一律保留 ——
// k10.local 上的「修改 WiFi」表单走这条路由，避免误清空其它设置。
// ===== 电台管理 API（2026-12-17）=====
//
// 【为什么用 JSON API 而不是纯 HTML 表单】
//   台单有 135+ 个内置台，纯表单要渲染 135 行 HTML → 页面几百 KB，
//   ESP32 的 WebServer 扛不住；且每次调整都要整页重载。
//   → 改成：页面只放一个「新增电台」表单 + 一个电台列表容器；
//     列表用 JS 从 /api/radio/list 拉 JSON 动态渲染；
//     增删排序用 fetch POST 到 /api/radio/* 改完只刷新列表。
//
// 【路由】
//   GET  /api/radio/list    → {cur:当前台号, items:[{i,name,url,custom}]}
//   POST /api/radio/add     → name, url
//   POST /api/radio/delete  → idx（逻辑位置）
//   POST /api/radio/move    → idx, dir（top|up|down）

static void handleRadioList() {
    JsonDocument doc;
    JsonArray arr = doc["items"].to<JsonArray>();
    int n = radioCount();
    for (int i = 0; i < n; i++) {
        JsonObject o = arr.add<JsonObject>();
        o["i"] = i;
        o["name"] = radioName(i);
        o["url"]  = radioUrl(i);
        o["custom"] = radioIsCustom(i);
    }
    doc["cur"] = radioIndex();
    doc["count"] = n;
    // 已删除的内置台（供网页「恢复」按钮用）
    int dc = radioDeletedBuiltinCount();
    JsonArray darr = doc["deleted"].to<JsonArray>();
    for (int k = 0; k < dc; k++) {
        JsonObject o = darr.add<JsonObject>();
        o["src"] = radioDeletedBuiltinSrc(k);
        o["name"] = radioDeletedBuiltinName(k);
    }
    sendJson(doc, 200);
}

static void handleRadioAdd() {
    String name = server.arg("name");
    String url  = server.arg("url");
    name.trim(); url.trim();
    if (url.length() == 0) {
        JsonDocument doc; doc["ok"] = false; doc["msg"] = "电台地址不能为空";
        sendJson(doc, 400); return;
    }
    // 地址格式检查：必须是 http:// 或 https:// 开头
    if (!url.startsWith("http://") && !url.startsWith("https://")) {
        JsonDocument doc; doc["ok"] = false;
        doc["msg"] = "地址必须以 http:// 或 https:// 开头";
        sendJson(doc, 400); return;
    }
    if (name.length() == 0) {
        // 没填台名 → 从地址末段自动取名
        int slash = url.lastIndexOf('/');
        name = (slash >= 0 && slash + 1 < (int)url.length()) ? url.substring(slash + 1) : "自建台";
        name = name.substring(0, 24);
    }
    bool ok = radioAddStation(name.c_str(), url.c_str());
    JsonDocument doc; doc["ok"] = ok;
    doc["msg"] = ok ? "已新增" : "新增失败（自建台数量已达上限 16 个）";
    if (ok) statusLog("已新增电台");
    sendJson(doc, ok ? 200 : 400);
}

static void handleRadioDelete() {
    int idx = server.arg("idx").toInt();
    bool ok = radioDeleteStation(idx);
    JsonDocument doc; doc["ok"] = ok;
    doc["msg"] = ok ? "已删除" : "删除失败（序号越界）";
    if (ok) statusLog("已删除电台");
    sendJson(doc, ok ? 200 : 400);
}

static void handleRadioMove() {
    int idx = server.arg("idx").toInt();
    String dir = server.arg("dir");
    bool ok = false;
    if (dir == "top")       ok = radioMoveToTop(idx);
    else if (dir == "up")   ok = radioMoveUp(idx);
    else if (dir == "down") ok = radioMoveDown(idx);
    JsonDocument doc; doc["ok"] = ok;
    doc["msg"] = ok ? "顺序已保存" : "操作失败（已在边界位置）";
    if (ok) statusLog("已调整顺序");
    sendJson(doc, ok ? 200 : 400);
}

// 恢复被删除的内置台（传内置台源索引）
static void handleRadioRestore() {
    int idx = server.arg("idx").toInt();
    bool ok = radioRestoreBuiltin(idx) > 0;
    JsonDocument doc; doc["ok"] = ok;
    doc["msg"] = ok ? "已恢复该内置台" : "恢复失败（序号越界或该台未被删除）";
    if (ok) statusLog("已恢复电台");
    sendJson(doc, ok ? 200 : 400);
}

static void handleWifiSave() {    DeviceConfig cfg; configLoad(cfg);
    String ssid = server.arg("ssid");
    String pass = server.arg("pass");
    bool clearPass = server.hasArg("clearPass") && server.arg("clearPass") == "1";
    if (ssid.length() > 0) cfg.ssid = ssid;
    // 密码三种情况：新密码 > 勾选清除 > 留空保持原样
    if (pass.length() > 0)      cfg.pass = pass;
    else if (clearPass)         cfg.pass = "";
    // 否则留空 = 不修改密码（避免把已存的密码误抹掉）
    cfg.apMode = 0;   // 配网完成 → 取消「开机进 AP」标志
    configSave(cfg);
    Serial.printf("[wifi] ssid=%s pass=%d clear=%d\n", cfg.ssid.c_str(),
                  cfg.pass.length() > 0, (int)clearPass);
    server.send(200, "text/html",
        "<!doctype html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'></head>"
        "<body style=\"font-family:sans-serif;padding:24px\">"
        "<h2>WiFi 已保存</h2><p>设备正在重启并连接新 WiFi……</p>"
        "<p>几秒后用新地址访问；也可长按 A+B 键回到配网模式。</p>"
        "<p><a href='/'>返回说明页</a></p></body></html>");
    delay(800);
    ESP.restart();
}
// ===== 渲染 =====
// 构造今日/明日气象行并绘制（独立函数减少 renderHome 栈压力）
static void drawWxLines(uint32_t fgHex, uint32_t bgHex) {
    char t1[8],t2[8],t3[8],t4[8],p1[10],p2[10],uv1[8],uv2[8],tmp[32],l1[80],l2[80];
    if(isnan(weather.todayMax)) strcpy(t1,"--"); else snprintf(t1,sizeof(t1),"%.0f",weather.todayMax);
    if(isnan(weather.todayMin)) strcpy(t2,"--"); else snprintf(t2,sizeof(t2),"%.0f",weather.todayMin);
    if(isnan(weather.tomorrowMax)) strcpy(t3,"--"); else snprintf(t3,sizeof(t3),"%.0f",weather.tomorrowMax);
    if(isnan(weather.tomorrowMin)) strcpy(t4,"--"); else snprintf(t4,sizeof(t4),"%.0f",weather.tomorrowMin);
    if(isnan(weather.todayPrecip)) strcpy(p1,"--"); else snprintf(p1,sizeof(p1),"%.1f",weather.todayPrecip);
    if(isnan(weather.tomorrowPrecip)) strcpy(p2,"--"); else snprintf(p2,sizeof(p2),"%.1f",weather.tomorrowPrecip);
    if(isnan(weather.uvToday)) strcpy(uv1,"--"); else snprintf(uv1,sizeof(uv1),"%.0f",weather.uvToday);
    if(isnan(weather.uvTomorrow)) strcpy(uv2,"--"); else snprintf(uv2,sizeof(uv2),"%.0f",weather.uvTomorrow);
    strcpy(l1,"今日 "); strcat(l1,t1); strcat(l1,"°/"); strcat(l1,t2); strcat(l1,"°");
    strcat(l1," "); strcat(l1,weather.todaySunrise); strcat(l1,"/"); strcat(l1,weather.todaySunset);
    snprintf(tmp,sizeof(tmp)," 降水%smm uv%s",p1,uv1); strcat(l1,tmp);
    strcpy(l2,"明日 "); strcat(l2,t3); strcat(l2,"°/"); strcat(l2,t4); strcat(l2,"°");
    strcat(l2," "); strcat(l2,weather.tomorrowSunrise); strcat(l2,"/"); strcat(l2,weather.tomorrowSunset);
    snprintf(tmp,sizeof(tmp)," 降水%smm uv%s",p2,uv2); strcat(l2,tmp);
    // 今日 y=188；明日 y=205（要素行由两行变一行，整体上移 18px）
    // ★ 2026-12-13：降水概率行(y=166) 与今日行之间间隙减小 1px → 整段上移 1px
    drawWxLine(l1,186,fgHex,bgHex);
    drawWxLine(l2,203,fgHex,bgHex);
    static char sLastWx[96] = {0};
    if (strcmp(sLastWx,l1)!=0) { strncpy(sLastWx,l1,sizeof(sLastWx)-1); Serial.printf("[wx] %s | %s\n", l1, l2); }
}

// UTF-8 字符数 / 按字符数切片（鸡汤分行用）
static int utf8CharCount(const char *s) {
    int n = 0; const uint8_t *p = (const uint8_t*)s;
    while (*p) {
        if (*p < 0x80) p += 1;
        else if ((*p & 0xE0) == 0xC0) p += 2;
        else if ((*p & 0xF0) == 0xE0) p += 3;
        else p += 1;
        n++;
    }
    return n;
}
static void utf8Slice(const char *src, char *dst, int maxChars) {
    int ci = 0; const uint8_t *p = (const uint8_t*)src; uint8_t *d = (uint8_t*)dst;
    while (*p && ci < maxChars) {
        int clen = (*p < 0x80) ? 1
                 : ((*p & 0xE0) == 0xC0) ? 2
                 : ((*p & 0xF0) == 0xE0) ? 3
                 : ((*p & 0xF8) == 0xF0) ? 4 : 1;
        memcpy(d, p, clen); d += clen; p += clen; ci++;
    }
    *d = 0;
}
// 按像素宽度截取：尽量填满 maxPx（CJK 12px、ASCII 查表，比固定字数更能压满一行）
// 返回实际截取的字符数；*consumed 返回消耗的 UTF-8 字节数（供逐行增量切片）
static int utf8SlicePx(const char *src, char *dst, size_t dstSize, int maxPx, int *consumed) {
    int ci = 0, acc = 0;
    const uint8_t *p = (const uint8_t*)src;
    uint8_t *d = (uint8_t*)dst;
    size_t used = 0;
    while (*p && used + 4 < dstSize) {
        int clen = (*p < 0x80) ? 1
                 : ((*p & 0xE0) == 0xC0) ? 2
                 : ((*p & 0xF0) == 0xE0) ? 3
                 : ((*p & 0xF8) == 0xF0) ? 4 : 1;
        int cw = (*p < 0x80) ? ASCII_GetInterval(*p, ASCII_12_A) : 12;
        if (acc + cw > maxPx) break;
        memcpy(d, p, clen); d += clen; used += clen; acc += cw; p += clen; ci++;
    }
    *d = 0;
    if (consumed) *consumed = (int)used;
    return ci;
}

// ============================================================
// ★ 2026-12-25【状态行双模式】实现（drawBase 与阶段切换共用）
// ------------------------------------------------------------
//   · 参与页面：AI 用量 / Hermes-WorkBuddy / 网络电台
//     首页、B 键浮层页（环境/引脚/网络/运行状态）、AP 配网页 → 保持原样
//   · A 阶段（30 秒）：页名 + 右上角 LOGO
//   · B 阶段（60 秒）：整行鸡汤文（16px、th.sub 色），此时不画 LOGO
//   · 鸡汤文取自既有 sQuote/sQuote2/sQuote3（quoteFetch 每 10 分钟更新一次），
//     内容池一变就重新随机挑一条 → 天然满足「10 分钟一更新」
//     ★ 2026-12-25 特例：电台播放页（PAGE_RADIO）不用在线内容，
//       改取本地兜底词库 kQuotes[随机下标] → 与网络彻底解耦，不影响播放。
//   · 超长不滚动：按像素宽度截断 + 省略号 "..."
// ============================================================

// 当前页面是否参与状态行轮换
static bool rowParticipant() {
    if (apMode) return false;                 // 配网页不动
    if (overlay != OVERLAY_NONE) return false; // B 键浮层页 / 主题提示页不动
    return page==PAGE_AI || page==PAGE_STATUS || page==PAGE_RADIO;
}

// 画第一行：A 阶段画「页名 + LOGO」，B 阶段画「整行鸡汤文（无 LOGO）」
static void drawStatusRow() {
    const Theme &th = THEMES[themeIndex];
    if (rowParticipant() && sRowPhase==1) {
        // ---- B 阶段：整行鸡汤文 ----
        // ★ 2026-12-25：电台播放页走【本地兜底词库】，其余参与页走【在线/推送槽位】。
        //   电台页不引用 sQuote/sQuote2/sQuote3 → 首行内容与网络完全无关，
        //   播放期间不依赖任何在线抓取结果，从根上排除对播放链路的影响。
        const char *q = nullptr;
        if (page == PAGE_RADIO) {
            q = kQuotes[(int)sRowLocalIdx % kQuoteCount];   // 本地兜底，不网络取
        } else {
            q = (sRowSlot==0)?sQuote:((sRowSlot==1)?sQuote2:sQuote3);
        }
        if (q && q[0]) {
            const int X = 4, AVAIL = SCREEN_W - 8;   // 232px，几乎占满整行
            const int dotsW = ASCII_GetInterval('.', ASCII_12_A) * 3;
            char buf[128];
            if (fontW16(q) <= AVAIL) {
                utf8SafeCopy(buf, sizeof(buf), q);
            } else {
                int used = 0;
                utf8SlicePx(q, buf, sizeof(buf)-4, AVAIL - dotsW, &used);
                strncat(buf, "...", sizeof(buf)-strlen(buf)-1);
            }
            k10.canvas->canvasText(buf, X, 3, th.sub, k10.canvas->eCNAndENFont16, 30, false);
        }
        return;                               // B 阶段不画 LOGO
    }
    // ---- A 阶段 / 非参与页面：页名 + LOGO（与改动前完全一致）----
    if (sRowTitle)
        k10.canvas->canvasText(sRowTitle, 8, 3, sRowTitleColor,
                               k10.canvas->eCNAndENFont16, 30, false);
    drawLogo(th.bg);
}

// 状态行阶段推进（只由 core0 的 UI 任务调用）
//   · 导航（切页 / 浮层开关 / 配网）后复位为 A 阶段 → 页名先亮 30 秒
//   · 阶段到期 → 只局部重画第一行（擦 y=0..23），不整页重绘 → 不打扰播放
static void rowTick() {
    static int lastPage = -1, lastOverlay = -1;
    static bool lastAp = false;
    uint32_t now = millis();
    if ((int)page!=lastPage || (int)overlay!=lastOverlay || apMode!=lastAp) {
        lastPage=(int)page; lastOverlay=(int)overlay; lastAp=apMode;
        sRowPhase = 0;            // 回到 A 阶段：先显示页名
        sRowPhaseAt = now;
    }
    if (!rowParticipant()) return;   // 非参与页面：不推进、不重画
    uint32_t dur = (sRowPhase==0) ? ROW_PHASE_TITLE_MS : ROW_PHASE_QUOTE_MS;
    if (now - sRowPhaseAt < dur) return;
    sRowPhase ^= 1;
    sRowPhaseAt = now;
    // 进入 B 阶段这一刻挑一条（周期内固定 → 不会每次重绘都跳）。
    if (sRowPhase==1) {
        if (page == PAGE_RADIO) {
            // ★ 2026-12-25：电台播放页【只用本地兜底词库】，全程不碰在线/推送内容。
            //   每次进入 B 阶段换一句 → 90 秒周期内句句不同，且与网络完全无关。
            sRowLocalIdx = (uint16_t)(quoteRandNext() % (uint32_t)kQuoteCount);
        } else if (sRowSlotAt != sQuoteUpdated) {
            // AI页/状态页：内容池已更新（quoteFetch 每 10 分钟一次）
            // → 重新随机挑一条，实现「鸡汤文 10 分钟一更新」。
            // 用与兜底同一套 xorshift 随机源挑槽位，
            // 原来的 (millis()>>3)%3 是确定性的 → 每轮落在同一槽、看着像卡住不动。
            sRowSlotAt = sQuoteUpdated;
            sRowSlot = (uint8_t)(quoteRandNext() % 3u);
        }
    }
    if (xUiMutex) xSemaphoreTake(xUiMutex, portMAX_DELAY);
    const Theme &th = THEMES[themeIndex];
    fillBitmap(0, 0, SCREEN_W, 24, th.bg);   // 只擦第一行（y=0..23）
    drawStatusRow();
    k10.canvas->updateCanvas();
    if (xUiMutex) xSemaphoreGive(xUiMutex);
}

// ===== 折行工具 =====
// 把 src 按像素宽度折成若干行，每行按 UTF-8 字符边界切分（绝不出现半个字）。
// out 为 rowBytes * maxRows 的连续缓冲；返回实际行数；
// overflow 置位表示还有内容没放下（被截断）。
// starts[] 返回每行在 src 中的起始字节偏移（给最后一行加省略号时重新切片用）。
static int wrapByWidth(const char *src, char *out, int maxRows, int rowBytes,
                       int *starts, bool *overflow) {
    int n = 0;
    if (overflow) *overflow = false;
    const char *p = src;
    while (*p) {
        if (n >= maxRows) { if (overflow) *overflow = true; break; }
        if (starts) starts[n] = (int)(p - src);
        int used = 0;
        utf8SlicePx(p, out + (size_t)n * rowBytes, rowBytes, SCREEN_W, &used);
        if (used <= 0) break;
        n++;
        p += used;
    }
    return n;
}

// ===== 首页上半屏（标题行 + 大时间行 + 温度/日期行 + 体感行）=====
// AI 用量屏、Hermes/WorkBuddy 屏复用此块：除标题文字外与首页完全一致。
static void drawTopHalf(const char *title) {
    const Theme &th = THEMES[themeIndex];
    uint32_t dimText = midColor(th.text, th.sub);   // 标题/温度/日期统一暗一档
    drawBase(title, dimText);
    drawClockArea(th.text, th.bg);

    // ===== 日期行：温度大数字 + 图标 + 2026年12月09日 + 星期三 =====
    // 大时钟底 104 → 温度行顶 116 = 12px（大时钟↔温度行行高）
    fillBitmap(0,112,240,38,th.bg);   // ★ 随温度行上移 1px
    char tb[8], dstr[24], wstr[16]; dstr[0]=wstr[0]=0;
    struct tm tmNow;
    if (isnan(weather.temp)||isinf(weather.temp)) snprintf(tb,sizeof(tb),"--");
    else snprintf(tb,sizeof(tb),"%.0f",weather.temp);
    int tempW=10; for(const char *p=tb;*p;p++) if(*p>='0'&&*p<='9') tempW+=TEMPW[*p-'0']+1;
    if (getLocalTime(&tmNow,0)) {
        static const char *week[]={"日","一","二","三","四","五","六"};
        // ★ 2026-12-13 用户需求：年份只显示两位（"26年12月09日"），星期改「周X」（"周日"）
        snprintf(dstr,sizeof(dstr),"%02d年%02d月%02d日",(tmNow.tm_year+1900)%100,tmNow.tm_mon+1,tmNow.tm_mday);
        snprintf(wstr,sizeof(wstr),"周%s",week[tmNow.tm_wday]);
    } else snprintf(dstr,sizeof(dstr),"时间同步中");

    const int iconW=28, gap2=12, gap3=5;
    int dateW=fontW16(dstr), weekW=wstr[0]?fontW16(wstr):0;

    // ===== 2026-12-13 布局调整（用户需求）=====
    // ① 温度大数字【左移】，与下方「体感」行左边缘（BODY_X=5）上下对齐
    // ② 在温度与温度图标之间【插入 湿度:NN%】（字号/颜色与原来六要素一致）
    // ③ 温度图标【右移】，靠近日期，但要留出足够空隙（gap2）
    // ④ 日期 + 星期的位置【完全不动】（仍右对齐贴右边缘，留 4px）
    const int BODY_X = 5;
    // ★ 2026-12-13 二轮：湿度带半角 "%"，图标与日期留足间隙，
    //   湿度/图标/日期三段互不重叠；空间不够时优先压缩间隙，绝不丢 % 号。
    char humStr[16];
    numOrDash(weather.humidity, 0, "%", humStr, sizeof(humStr));
    char humFull[24];
    snprintf(humFull, sizeof(humFull), "湿度:%s", humStr);

    // 左侧组：温度大数字 + 湿度
    const int TEMP_X = BODY_X;                 // 温度左边缘 = 体感左边缘
    const int GAP_TEMP_HUM = 3;                // 温度 ↔ 湿度（空间紧张时再收）
    int tempX = TEMP_X;
    drawTempBig(weather.temp, tempX, 115, dimText, th.bg);
    int humX = tempX + tempW + GAP_TEMP_HUM;

    // 右侧组：日期 + 星期（位置不动）
    int rightGroupW = dateW + (weekW ? gap3 + weekW : 0);
    int dateX = SCREEN_W - 4 - rightGroupW;

    // 温度图标：右移到靠近日期，与日期之间保留 gap2 的空隙
    //   （gap2 加大 → 图标整体往左移一点，与日期之间的空隙更明显）
    int gap1 = 8;
    int iconX = dateX - gap2 - iconW;
    int humW = fontW16(humFull);
    // 图标与湿度之间的间距，可压到 2（优先保住图标与日期的 gap2）
    while (iconX < humX + humW + gap1 && gap1 > 2) gap1 -= 2;
    if (iconX < humX + humW + gap1) {
        // 极窄场景（湿度三位数 + 负温度）：降级为只显示「数值%」，仍保留 %
        snprintf(humFull, sizeof(humFull), "%s", humStr);
        humW = fontW16(humFull);
        if (iconX < humX + humW + gap1) iconX = humX + humW + gap1;
    }
    // 防重叠：图标不能压到日期
    if (iconX > dateX - 4 - iconW) iconX = dateX - 4 - iconW;
    drawText16(humFull, humX, 119, dimText);   // 字号/颜色与原六要素一致（16px + dimText）
    drawWeatherIcon(iconX, 115, weather.code);

    int dw=drawText16(dstr,dateX,119,dimText);
    if(weekW) drawText16(wstr,dateX+dw+gap3,119,th.accent);
    if(!gLayoutDbg) Serial.printf("[layout date] temp=%d hum=%d..%d icon=%d..%d dateX=%d rightEdge=%d\n",
                                  tempX, humX, humX+humW, iconX, iconX+iconW, dateX, dateX+rightGroupW);

    // ===== 体感行 y=144：体感 / 实测 / 空气质量 / 农历 / 节气 =====
    // ★ 2026-12-15 用户定稿：
    //   ① 体感与空气质量之间【新增「实测 x°」】= 板载 AHT20 环境温度（5s 节流缓存）
    //   ② 空气质量原来跟随天气图标右对齐 → "良"1字时与体感之间空隙过大。
    //      改为【5 元素整行均匀分间隙】：体感组 | 实测组 | 空气质量 | 农历 | 节气，
    //      各元素之间间隙由剩余空间均分，字数多少都不再出现忽大忽小的空档。
    //   ③ 空气质量字数偏多（如"轻度污染"4字）整行放不下时 → 农历自动去掉干支年
    //      （"丙午年冬月初七"→"冬月初七"），优先保住前三个元素的完整显示。
    //   ④ 上下对齐：左右边距同上一行，左 RL=5，右 RR=236。
    { char feel[16], real[16], pol[16];
      numOrDash(weather.apparent,0,"°",feel,sizeof(feel));
      numOrDash(homeMeasuredTemp(),0,"°",real,sizeof(real));
      snprintf(pol,sizeof(pol),"%s",aqiText(weather.aqi));
      static char lunarAll[40], lunarShort[24], lunarDay[12], termTxt[16];
      // ★ 2026-12-15：农历去掉干支末尾的「年」字 → "丙午年冬月初七" → "丙午冬月初七"
      { char gz[16]; snprintf(gz,sizeof(gz),"%s",gGanzhi);
        char *nian = strstr(gz,"年"); if (nian) *nian = 0;
        snprintf(lunarAll,sizeof(lunarAll),"%s%s",gz,gLunar); }
      snprintf(lunarShort,sizeof(lunarShort),"%s",gLunar);   // 降级版①：去掉干支
      lunarDay[0] = 0;                                       // 降级版②：只留农历日（如"初七"）
      { const char *mp = strchr(gLunar, '月');
        if (mp && mp[1]) snprintf(lunarDay,sizeof(lunarDay),"%s",mp+1); }
      snprintf(termTxt,sizeof(termTxt),"%s",gSolarTerm);

      const int RL = BODY_X, RR = SCREEN_W - 4;
      const int INNER = 0;                  // 体感组「标签 ↔ 数值」不间隙（省空间）
      const int REAL_INNER = 0;             // 实测组「标签 ↔ 数值」不间隙（省空间）
      const int MIN_GAP = 3;                // 元素之间最小可接受间隙
      const char *SEP = "";                // ★ 2026-12-15 用户要求：去掉「/」，实测紧贴体感
      const int wFeelLbl = fontW16("体感"), wRealLbl = fontW16("实测");
      int wFeel = wFeelLbl + INNER + fontW16(feel);          // 「体感 x°」宽
      int wReal = wRealLbl + REAL_INNER + fontW16(real);     // 「实测 x°」宽
      int wSep  = fontW16(SEP);                              // 分隔符宽
      int wPol  = fontW16(pol);                       // 元素③
      int wTerm = fontW16(termTxt);                   // 元素⑤
      const char *lunarUse = lunarAll;                // 默认用完整农历
      int wLunar = fontW16(lunarAll);                 // 元素④

      // ★ 2026-12-15 用户定稿：体感与实测用「 / 」分成【一组】（不占间隙），
      //   整行变成 4 组 3 处间隙：gap = (可用宽 - 各组宽之和) / 3
      //   → 省下的空间留给「空气质量」，让它能显示更多字（"轻度污染"4 字）。
      int avail = RR - RL;
      int grpFeel = wFeel + wSep + wReal;             // 组①：体感 / 实测
      int gap = (avail - (grpFeel + wPol + wLunar + wTerm)) / 3;
      if (gap < MIN_GAP) {                            // 放不下 → 降级①：农历去干支
        lunarUse = lunarShort;
        wLunar = fontW16(lunarShort);
        gap = (avail - (grpFeel + wPol + wLunar + wTerm)) / 3;
      }
      if (gap < MIN_GAP && lunarDay[0]) {             // 仍挤 → 降级②：农历只留日（"初七"）
        lunarUse = lunarDay;
        wLunar = fontW16(lunarDay);
        gap = (avail - (grpFeel + wPol + wLunar + wTerm)) / 3;
      }
      if (gap < 0) gap = 0;                           // 极端情况兜底，不溢出

      int x = RL;
      drawText16("体感", x, 143, th.sub);
      drawText16(feel,   x + wFeelLbl + INNER, 143, th.sub);
      x += wFeel;
      if (SEP[0]) drawText16(SEP, x - 1, 143, th.sub);   // ★ 分隔符已去掉，留空以备恢复
      x += wSep;
      drawText16("实测", x, 143, th.sub);                 // ★ 实测紧贴体感数值
      drawText16(real,   x + wRealLbl + REAL_INNER, 143, th.sub);
      x += wReal + gap;
      drawText16(pol,    x, 143, th.accent);
      x += wPol + gap;
      drawText16(lunarUse, x, 143, th.sub);
      x += wLunar + gap;
      drawText16(termTxt, x, 143, th.sub);
      if(!gLayoutDbg) Serial.printf("[layout y=143] gap=%d grpFeel=%d sep=%d pol=%d lunar=%d term=%d lunarLv=%d | %s|%s|%s|%s|%s\n",
                                    gap, grpFeel, wSep, wPol, wLunar, wTerm,
                                    lunarUse==lunarAll?0:(lunarUse==lunarShort?1:2),
                                    feel, real, pol, lunarUse, termTxt);
    }
}

// ===== 首页 =====
static void renderHome() {
    const Theme &th = THEMES[themeIndex];
    uint32_t dimText = midColor(th.text, th.sub);   // 六要素统一暗一档
    drawTopHalf("成都天气");

    // ===== 要素行 y=166：降水概率 / 风速 / AQI / PM2.5（四要素一行，16px 字库）=====
    // ★ 2026-12-13 用户需求：原来「湿度/气压/AQI + 风速/降水概率/PM2.5」两行六要素，
    //   改为【一行四要素】：降水概率 / 风速 / AQI / PM2.5
    //   · 字号恢复 16px（drawText16 + fontW16，与体感行同字号）
    //   · 风速去掉单位（km/h）
    //   · 字体颜色与原来一样（dimText）
    //   · 等均等间隙、左右对齐
    //   · 上下对齐 = 左右边距与上面一行（体感行）一致：L=5, R=SCREEN_W-4
    //   · 湿度已上移到温度行（见 drawTopHalf），气压本行不再显示
    { char wv[16], popv[12], pmv[16];
      numOrDash(weather.wind,1,"",wv,sizeof(wv));      // ★ 去掉 km/h 单位
      snprintf(popv,sizeof(popv),"%d%%",weather.todayPop);  // ★ 补半角 %
      if(isnan(weather.pm25)) snprintf(pmv,sizeof(pmv),"--");
      else snprintf(pmv,sizeof(pmv),"%.0f",weather.pm25);
      char seg[4][28];
      snprintf(seg[0],sizeof(seg[0]),"降水概率:%s",popv);
      snprintf(seg[1],sizeof(seg[1]),"风速:%s",wv);
      snprintf(seg[2],sizeof(seg[2]),"AQI:%d",weather.aqi);
      snprintf(seg[3],sizeof(seg[3]),"PM2.5:%s",pmv);
      const int L = 5, R = SCREEN_W - 4;               // ★ 与体感行左右边距一致
      int w[4], sum = 0;
      for (int i=0;i<4;i++) { w[i] = fontW16(seg[i]); sum += w[i]; }
      int avail = R - L;
      // ★ 16px 下四段若放不下（间隙 < 3px），逐级缩短标签，绝不丢数值、绝不溢出。
      //   降级顺序（用户认可）：① 去掉「概率」二字 → ② PM2.5 → PM → ③ 风速 → 风
      bool degraded = false;
      if (sum + 9 > avail) {
        snprintf(seg[0],sizeof(seg[0]),"降水:%s",popv);      // 降水概率 → 降水（去掉"概率"二字）
        degraded = true;
        sum = 0; for (int i=0;i<4;i++) { w[i] = fontW16(seg[i]); sum += w[i]; }
      }
      if (sum + 9 > avail) {
        snprintf(seg[3],sizeof(seg[3]),"PM:%s",pmv);          // PM2.5 → PM
        degraded = true;
        sum = 0; for (int i=0;i<4;i++) { w[i] = fontW16(seg[i]); sum += w[i]; }
      }
      if (sum + 9 > avail) {
        snprintf(seg[1],sizeof(seg[1]),"风:%s",wv);            // 风速 → 风
        degraded = true;
        sum = 0; for (int i=0;i<4;i++) { w[i] = fontW16(seg[i]); sum += w[i]; }
      }
      int gap = (avail - sum) / 3;
      if (gap < 3) gap = 3;
      int extra = (avail - sum) - gap * 3;                    // 余数补给前几段
      int x = L;
      for (int i=0;i<4;i++) {
          int g = gap + (i < extra ? 1 : 0);
          drawText16(seg[i], x, 165, dimText);
          x += w[i] + g;
      }
      if(!gLayoutDbg) Serial.printf("[layout wxrow] L=%d R=%d sum=%d gap=%d w=%d,%d,%d,%d deg=%d\n",
                                    L, R, sum, gap, w[0], w[1], w[2], w[3], degraded);
    }

    // ===== 今日 / 明日 气象行 y=215 / 232（12px 自定义字库）=====
    drawWxLines(th.sub,th.bg);

// ===== 鸡汤行 y=226/244/262/280：共四行，第 4 行固定为【当前热点热搜】=====
// ★ 2026-12-13 用户需求 ★
//   · 鸡汤文整体逻辑不变，只是行数由三行变为四行
//   · 【第四行为当前热点热搜信息】（sNews = 头条热榜），必须保证占住第 4 行
//   · 上移：今日/明日行与鸡汤整体上移（要素行由两行变一行，省出一整行）
// ★ 2026-12-17 用户定稿：鸡汤文的所有逻辑【不要改】，本次只核查第 4 行热搜
//    是否正常显示（诊断命令 hq）。此处不做任何布局改动。
// 布局：要素行 y=166 → 今日 y=188 → 明日 y=205 → 鸡汤 226/244/262/280（行距 18）
    { const int QX = 0;               // ★ 左边距：曾试 +1px → 239px 放不下 20 个汉字
                                      //   （16px 字库 CJK 步进 12px，240/12=20 整，239/12=19）
                                      //   按用户条件「放不下 20 字就恢复」，此处保持 0，
                                      //   每行正好容纳 20 个汉字。
      const int QY = 224;            // ★ 随今日/明日行一起上移 1px（原 226）
      #define QROW(i) (QY + (i)*19)  // 行距统一 18px
      static char qbuf[8][128];       // 第一条的折行缓冲（static 避免栈压力）
      static char cbuf[8][128];       // 补充内容的折行缓冲
      static char nbuf[8][128];       // 热点热搜的折行缓冲
      static char shown[4][128];      // 已显示行，用于显示层去重
      memset(shown, 0, sizeof(shown)); // 跨帧残留会误判重复，先清空
      static char ell[128];           // 临时：重切第四行用
      int nShown = 0;
      // 画一行：与已显示内容相同则跳过（防重复）
      // ★ 鸡汤区共 4 行（索引 0..3）：
      //     前 3 行 = 鸡汤内容（sQuote / sQuote2 / sQuote3）
      //     第 4 行 = 热点热搜 —— 它是「内容流的最后一项」：
      //       前面的内容如果已经占到第 4 行，热点就自然不显示；
      //       前面的内容不足 4 行，热点顺势显示在第 4 行。
      auto drawLine=[&](const char *s) {
          if (!s[0] || nShown >= 4) return;
          for (int i=0;i<nShown;i++) if (strcmp(shown[i],s)==0) return;  // 重复：不画
          snprintf(shown[nShown], sizeof(shown[nShown]), "%s", s);
          drawText16(s, QX, QROW(nShown), th.accent);
          nShown++;
      };
      // ① 当前热点热搜（60s 每日简报 / 头条热榜）：先折行备用
      int nNews = 0;
      if (sNews[0]) {
          nNews = wrapByWidth(sNews, &nbuf[0][0], 4, 128, nullptr, nullptr);
      }
      // ② 第一条鸡汤（推送内容或在线第 1 条）：完整折行，最多占 4 行
      static int qstart[8];            // 每行在 sQuote 中的起始字节偏移
      bool overflow=false;
      int n1 = wrapByWidth(sQuote, &qbuf[0][0], 4, 128, qstart, &overflow);
      if (overflow && n1 >= 4) {
          // 内容超过四行 → 第四行重切，留出 "..." 的宽度表示后面还有
          int dotsW = ASCII_GetInterval('.', ASCII_12_A) * 3;
          int used=0;
          utf8SlicePx(sQuote + qstart[3], ell, sizeof(ell), SCREEN_W - dotsW, &used);
          strncat(ell, "...", sizeof(ell) - strlen(ell) - 1);
          memcpy(qbuf[3], ell, strlen(ell) + 1);
      }
      // 第一条鸡汤先填（可占满 4 行 → 热点自然被挤掉）
      for (int i=0;i<n1 && i<4;i++) drawLine(qbuf[i]);
      // 自证打印：鸡汤内容或长度变化时，把实际显示的每一行打出来（串口核对用）
      { static unsigned long lastQ = 0; static char lastSig[64] = "";
        char sig[64]; snprintf(sig, sizeof(sig), "%d|%s", (int)strlen(sQuote), sQuote);
        if (lastQ != sQuoteUpdated || strcmp(lastSig, sig) != 0) {
          lastQ = sQuoteUpdated; snprintf(lastSig, sizeof(lastSig), "%s", sig);
          Serial.printf("[quote] 缓冲 %d 字节 / %d 字 → 折 %d 行（超行=%d）\r\n",
                        (int)strlen(sQuote), (int)strlen(sQuote)/3 + (int)strlen(sQuote)%3, n1, (int)overflow);
          for (int i=0;i<n1 && i<4;i++) Serial.printf("[quote]   行%d: %s\r\n", i+1, qbuf[i]);
        }
      }
      // ③ 第二、三条鸡汤（在线取的）：同样可占到第 4 行
      //    顺序：sQuote2 → sQuote3（sQuote3 是「在线取到的第 2 条」，
      //    是应该占据第 3 行的那条；sTip 只是最后兜底）
      if (nShown < 4) {
          const char *cand[2] = { sQuote2, sQuote3 };
          for (int i=0;i<2 && nShown<4;i++) {
              if (!cand[i] || !cand[i][0]) continue;
              int nc = wrapByWidth(cand[i], &cbuf[0][0], 4, 128, nullptr, nullptr);
              for (int j=0;j<nc && nShown<4;j++) drawLine(cbuf[j]);
          }
      }
      // ③b 兜底：内容不足 3 行时用 sTip / 本地词库补（最多补到第 3 行，
      //     第 4 行留给热点热搜）
      if (nShown < 3) {
          if (sTip[0]) {
              int nc = wrapByWidth(sTip, &cbuf[0][0], 3, 128, nullptr, nullptr);
              for (int j=0;j<nc && nShown<3;j++) drawLine(cbuf[j]);
          }
          // ★ 2026-12-25：本地词库补位改为【随机起点】顺序取，不再固定从第 0 条开始。
          //   原来恒取 kQuotes[0]、kQuotes[1]…… → 每次兜底都是同样那几句。
          //   起点用 sQuoteUpdated 做种子（而不是每次重绘都重抽）：
          //   同一内容周期内起点固定 → 重绘不会让兜底行跳动；
          //   内容池 10 分钟更新一次 → 下一周期换一批，重复率自然下降。
          int kStart = (int)(((uint32_t)sQuoteUpdated * 2654435761u) % (uint32_t)kQuoteCount);
          for (int i=0;i<kQuoteCount && nShown<3;i++) {
              const char *kq = kQuotes[(kStart+i)%kQuoteCount];
              int nc = wrapByWidth(kq, &cbuf[0][0], 1, 128, nullptr, nullptr);
              if (nc > 0) drawLine(cbuf[0]);
          }
      }
      // ④ 【热点热搜】= 内容流最后一项：
      //    前面的鸡汤没占到第 4 行 → 热点显示在第 4 行；
      //    已经占满了 → 热点自然不显示（不强行抢位置）。
      if (nNews > 0 && nShown <= 3) {
          drawLine(nbuf[0]);
      }
      if(!gLayoutDbg) Serial.printf("[layout quote] rows=%d newsRows=%d\n", nShown, nNews);
    }
    drawHintLine(th.sub,th.bg);
    k10.canvas->updateCanvas();
    gLayoutDbg = true;   // 布局自检只打印一次
}

static void refreshClockOnly() {
    // 首页与两个 A 键状态屏共用同款大时钟区（y=24..104），可安全局部刷新
    if (page!=PAGE_HOME && page!=PAGE_AI && page!=PAGE_STATUS) return;
    if (overlay!=OVERLAY_NONE||apMode) return;
    const Theme &th=THEMES[themeIndex]; drawClockArea(th.text,th.bg); k10.canvas->updateCanvas();
}

// 按像素宽度截断文本：canvasText 超出屏幕会被 LVGL 直接裁掉，这里自己裁并加省略号。
// cnW/enW 分别是中文/英文字宽（font24: 24/12，font16: 16/8）。
static void fitText(const char *src, char *dst, size_t dstSize, int maxPx, int cnW, int enW) {
    if (dstSize < 4) { if (dstSize) dst[0] = 0; return; }
    size_t o = 0, i = 0; int px = 0; bool cut = false;
    while (src[i]) {
        unsigned char c = (unsigned char)src[i];
        int w, len;
        if (c < 0x80)                        { w = enW; len = 1; }
        else if ((c & 0xE0) == 0xC0)        { w = cnW; len = 2; }
        else if ((c & 0xF0) == 0xE0)        { w = cnW; len = 3; }
        else                                { w = enW; len = 1; }
        if (px + w > maxPx) { cut = true; break; }
        if (o + (size_t)len + 1 >= dstSize) { cut = true; break; }
        for (int k = 0; k < len; k++) dst[o++] = src[i + k];
        px += w; i += (size_t)len;
    }
    if (cut && o + 4 < dstSize) { dst[o++] = 0xE2; dst[o++] = 0x80; dst[o++] = 0xA6; }  // …
    dst[o] = 0;
}

// ===== 网络电台屏 =====
// ★ 2026-12-14 布局重构（用户定稿）：
//   上：台名（24 号字）
//        状态行「播放中 · 44100 Hz · 立体声 · 0 kbps」（y=64，用户要求这行不动）
//   中：左 = 真波形（时域示波器，x=0 起、宽 160 = 240 的 2/3）
//        右 = 四行紧凑信息（x=162，行距 21px = 16px 字高 + 5px 间距）
//             ① 台 xx/135   ② 缓冲 xxx ms   ③ 网络 xxx kbps
//             ④ 状态：正常「播放正常」/ 异常「断流·纠错」黄字 / 错误红字
//   下：时钟 / 天气 / 按键提示
//
// 【真波形怎么来的】
//   radio.cpp 的 write 任务在【音量缩放 + 淡入淡出之后】旁路把真实 PCM
//   写进环形缓冲；这里 radioWavePeek() 取回最近一段样本，按列算 min/max
//   包络，自己在内存里拼好一块 RGB565 位图，一次 canvasDrawBitmap 贴上去。
//   ★ 不用 canvasLine 逐点画 —— 每次都要抢 LVGL 锁 + 软件绘图，
//     160 列 × 每次重绘会严重拖慢主循环（实测 render 段已占 ~1.3s/轮）。
// ★ 2026-12-14 几何（按官方 16px 字体的真实 line_height = 15 对齐，
//   不是按 16 —— 之前按 16 算导致波形比四行下沿多出 1~2px）
//   状态行 y=64 → 字框 64..78
//   四行   y=83/102/121/140 → 行间空白 4px，末行字框 140..154
//   波形区 y=83、高 72 → 83..154，与末行下沿严格齐平
//   状态行(底 78) ↔ 四行首行(顶 83) 空白也是 4px，与行内间距一致
// ★ 2026-12-15 用户定稿：波形区整体上移 2px 后再下移 1px → y=81（81..152）。
//   只动波形区，右侧四行 / 状态行 / 时钟 / 天气等其它元素位置一律不变。
// ★ 2026-12-15 用户定稿：波形区左边切掉 2px → 左边界 x=2，宽度收窄到 158，
//   右边界仍停在 159（与右侧四行的间隔保持 4 列不变），右边四行位置一律不动。
// ★ 2026-12-15 用户要求：波形区【只切左边】再切 2px → 左边界 x=4、宽度 156，
//   右边界仍停在 159（右边不动，与右栏四行的 4 列间隔保持不变），四行位置不动。
#define WAVE_X     4
#define WAVE_Y     77      // ★ 台标再次上移 2px → 波形区整体跟进上移 2px
#define WAVE_W     156
#define WAVE_H     68          // ★ 2026-12-15 用户要求：波形整体高度减小 4px（72 → 68）
#define WAVE_CH    34          // 分两半贴图 → 静态缓冲只用 158*34*2 字节（必须 = WAVE_H/2）
#define WAVE_WIN   1000        // 一屏显示 1000 个样本（@44.1k ≈ 22ms）

// ===== 老式 CRT 荧光示波器配色（琥珀磷 P3）=====
// ★ 2026-12-15 用户定稿方向：借鉴老式黄色荧光示波器 —— 暗琥珀底 + 纵横网格 +
//   加亮的 0V 中轴 + 发光迹线。与之前被否决的"高中低三区配色"是两回事：
//   那次是在主题底色上叠色块（显脏），这次是独立的荧光 CRT 配色（自成一体的仪器感）。
//   不跟随主题色：不管切到哪个主题，波形区始终是老示波器的琥珀荧光屏。
#define CRT_BG        0x261C07   // 荧光屏底色（暗琥珀）
#define CRT_BG_EDGE   0x211906   // CRT 暗色行底色（比常规底暗约 12%，人眼能分辨但不刺眼）
                                  // ★ 2026-12-15 用户定稿：暗色行 = 第 2/4/5/7 行（见 crtRowDim）
                                  //   初版 0x1B1404 与常规底差 29%，行间分界太明显 → 已调平
#define CRT_GRID      0x513C12   // 竖向网格线
#define CRT_GRID_H    0x35290C   // 横向网格线（★ 比底色亮一点，但明显暗于竖线，
                                   //   避免横线抢眼；0V 中轴另用 CRT_GRID_CT）
#define CRT_GRID_CT   0x8A6620   // 0V 中轴 / 中央刻度（最亮的一档）
#define CRT_TRACE_HI  0xFFE49B   // 迹线亮边（波形的上下轮廓）
#define CRT_TRACE_LO  0xC98F1C   // 余辉带（填充本体）
#define CRT_GLOW      0x7A5A14   // 迹线外侧光晕

// 网格刻度：横向 18 格 × 纵向 8 格（每格 ≈ 8.8×8.5px，接近正方），
// 波形区 158×68 比 2.3:1，18:8 的比例接近现代宽屏示波器。
#define GRID_COLS     18
#define GRID_ROWS     8

// ★ 2026-12-15：波形高度由 72 → 68 后，68/8 = 8.5 不再整除，
//   横向网格线改用【比例分布】：第 i 条线落在 gy = i*WAVE_H/GRID_ROWS
//   → 68px 内 8 条线位于 y = 0 / 9 / 17 / 26 / 34 / 43 / 51 / 60（间距 9,8 交替）。
//   0V 中轴 gy = WAVE_H/2 = 34 正好落在第 4 条网格线上（与旧版 36 同理）。
static inline bool crtIsHGrid(int gy) {
    return ((gy * GRID_ROWS) % WAVE_H) < GRID_ROWS;
}

// ★ 2026-12-15 用户定稿：荧光屏底色按行交替 ——
//   暗色行：第 2、4、5、7 行；常规底色行：第 1、3、6、8 行。
//   （最初是第 1、8 行压暗，用户随后把暗色行挪到 2/4/5/7，形成横向条带）
//   ★ 高度 72→68 后条带同样按比例分组：band = gy*GRID_ROWS/WAVE_H
//   → 8 个条带（0..8 / 9..16 / 17..25 / 26..33 / 34..42 / 43..50 / 51..59 / 60..67）。
static inline bool crtRowDim(int gy) {
    switch ((gy * GRID_ROWS) / WAVE_H) {
        case 1: case 3: case 4: case 6: return true;    // 第 2、4、5、7 行
        default: return false;                          // 第 1、3、6、8 行
    }
}

static lv_color_t sWaveBuf[WAVE_W * WAVE_CH];
static int16_t    sWaveWin[1400];
static int16_t    sWaveMin[WAVE_W], sWaveMax[WAVE_W];
static float      sWavePeak = 400;   // 幅度自动增益（AGC）的跟随峰值
static float      sWaveScale = 1.0f; // 本帧实际缩放系数（供串口诊断用）
static bool       sWaveHave  = false;// 本帧是否有有效样本
static int        sWaveTrig  = -1;   // 本帧过零触发点
static uint32_t   sWaveUs    = 0;    // 本帧波形计算+贴图耗时（微秒）
static bool       gWaveDump  = false;// 本帧是否输出串口波形转储（只走整页重绘这条路）
static uint32_t   sWaveFastCnt = 0;  // 快刷通道累计刷新次数
static uint32_t   sWaveFastUs  = 0;  // 快刷通道单帧总耗时（含推屏）
static uint32_t   sWaveIdleUs  = 0;  // 空刷新耗时（判定 LVGL 是全屏刷还是按脏区刷）

// ★ 2026-12-14 串口 ASCII 波形转储（诊断用）
//   （前向声明：面板结构转储 dumpCrtPanel 见下方定义）
//   把屏幕上的波形用字符画打到串口，用来客观验证：
//   过零触发是否定得住、min/max 包络是否像真实音乐、AGC 是否撑满。
//   每 4 秒打一次，160 列取 80 列打印（每列取 2 列合并），16 行对应 80px 高度。
static void dumpCrtPanel();   // 前向声明：示波器面板结构转储

static void dumpWaveAscii() {
    if (!gWaveDump) return;               // 只有整页重绘这条路才转储，避免打断快速刷新
    static int cnt = 0;
    if (++cnt % 8 != 1) return;              // 每 8 次整页重绘打一次 ≈ 4 秒

    const int AROWS = 17;                    // 17 行字符画（68px / 4 = 17 行）
    const int ACOLS = WAVE_W / 2;            // 每 2 个屏幕列合成 1 列（随 WAVE_W 联动）
    const int ROWPX = WAVE_H / AROWS;        // 每行字符 = 4 像素
    char row[ACOLS + 2];
    static char wbuf[2048];                 // 攒行缓冲，避免 18 次独立 USB 写
    int wp = 0;

    Serial.printf("[波形] 有数据=%d 触发点=%d 峰值=%.0f 缩放=%.4f 峰值占比=%d%% 本帧耗时=%ums"
                  " | 快刷%d次 单帧%ums 空刷%ums\n",
                  sWaveHave ? 1 : 0, sWaveTrig, (double)sWavePeak,
                  (double)sWaveScale,
                  (int)(100.0f * sWavePeak / 32768.0f),
                  (unsigned)(sWaveUs / 1000),
                  (int)sWaveFastCnt, (unsigned)(sWaveFastUs / 1000),
                  (unsigned)(sWaveIdleUs / 1000));
    sWaveFastCnt = 0;

    for (int r = 0; r < AROWS; r++) {
        int yTop = r * ROWPX, yBot = yTop + ROWPX - 1;
        int n = 0;
        for (int c = 0; c < ACOLS; c++) {
            int x = c * 2;                    // 合并 2 个屏幕列
            int mx = -32768, mn = 32767;
            bool hit = false;
            for (int k = 0; k < 2 && x + k < WAVE_W; k++) {
                if (sWaveMax[x + k] > mx) mx = sWaveMax[x + k];
                if (sWaveMin[x + k] < mn) mn = sWaveMin[x + k];
            }
            if (sWaveHave && mx > mn) {
                int yt = WAVE_H / 2 - (int)(mx * sWaveScale);
                int yb = WAVE_H / 2 - (int)(mn * sWaveScale);
                if (yt > yb) { int t = yt; yt = yb; yb = t; }
                if (yb >= yTop && yt <= yBot) hit = true;
            }
            row[n++] = hit ? '#' : '.';
        }
        row[n] = 0;
        // ★ 2026-12-15：原来逐行 Serial.printf（18 次 USB 写），host 不读时
        //   每次阻塞 100ms。现在攒到 wbuf 里一次性写出（17 次 → 1 次）。
        wp += snprintf(wbuf + wp, sizeof(wbuf) - wp, "[波形] %s\n", row);
        if (wp >= (int)sizeof(wbuf) - 256) { Serial.write(wbuf, wp); wp = 0; }
    }
    if (wp > 0) { Serial.write(wbuf, wp); wp = 0; }

    dumpCrtPanel();
}

// ★ 2026-12-15：示波器面板结构转储（诊断用）
//   按像素类别把整幅波形区打成字符图，用来客观验证
//   纵横网格线、0V 中轴、原点标记的像素位置是否正确。
//   类别：'.' 底色  '-' 网格  '=' 中轴/中心竖  '#' 波形  'O' 原点标记
static void dumpCrtPanel() {
    static int cnt = 0;
    if (++cnt % 8 != 1) return;              // 与波形转储同节流（整页重绘路径，约 4 秒一次）

    const int COLS = WAVE_W;
    const int CENTER = WAVE_H / 2;
    // ★ 2026-12-15：高度 72→68 后不再整除 → 横向网格线用比例分布（crtIsHGrid）

    bool vline[240];
    for (int x = 0; x < 240; x++) vline[x] = false;
    for (int i = 0; i <= GRID_COLS; i++) {
        int gx = (i * (COLS - 1) + GRID_COLS / 2) / GRID_COLS;
        if (gx >= 0 && gx < COLS) vline[gx] = true;
    }
    const int vCenter = (GRID_COLS / 2 * (COLS - 1) + GRID_COLS / 2) / GRID_COLS;

    Serial.printf("[面板] 示波器面板结构 %dx%d 网格 %dx%d 中心竖线x=%d 中轴y=%d 暗色行=2/4/5/7\n",
                  COLS, WAVE_H, GRID_COLS, GRID_ROWS, vCenter, CENTER);
    char row[COLS + 4];
    static char pbuf[8192];                 // 攒行缓冲，避免 72 次独立 USB 写
    int pp = 0;
    for (int gy = 0; gy < WAVE_H; gy++) {
        int n = 0;
        bool hgrid = crtIsHGrid(gy);
        bool haxis  = (gy == CENTER);
        for (int x = 0; x < COLS; x++) {
            char c;
            // 1) 原点标记（3×3）
            if (gy >= CENTER - 1 && gy <= CENTER + 1 &&
                x >= vCenter - 1 && x <= vCenter + 1) {
                c = 'O';
            }
            // 2) 波形（画在网格之上）
            else if (sWaveHave) {
                int yt = CENTER - (int)(sWaveMax[x] * sWaveScale);
                int yb = CENTER - (int)(sWaveMin[x] * sWaveScale);
                if (yt > yb) { int t = yt; yt = yb; yb = t; }
                c = (gy >= yt && gy <= yb) ? '#' : 0;
                if (!c) c = (haxis ? '=' : (hgrid || vline[x] ? '-' : '.'));
                else c = '#';
            }
            // 3) 网格 / 中轴
            else {
                if (haxis || x == vCenter) c = '=';
                else if (hgrid || vline[x]) c = '-';
                else c = crtRowDim(gy) ? ':' : '.';   // ':' 暗色行底色
            }
            row[n++] = c;
        }
        row[n] = 0;
        // ★ 2026-12-15：68 行合并成少量 USB 写
        pp += snprintf(pbuf + pp, sizeof(pbuf) - pp, "[面板] %s\n", row);
        if (pp >= (int)sizeof(pbuf) - 256) { Serial.write(pbuf, pp); pp = 0; }
    }
    if (pp > 0) { Serial.write(pbuf, pp); pp = 0; }
}

// 画波形区域（自绘位图 → 一次贴图）
// force=true：即使没有音频数据也把完整的示波器面板（底色+网格+中轴）画出来，
//   用于整页重绘时首帧就把仪器外观铺好，避免出现半张屏的空白。
static void drawRadioWave(bool force = false) {
    uint32_t t0 = esp_timer_get_time();
    const Theme &th = THEMES[themeIndex];
    // ★ 2026-12-24：CRT 配色收进主题（include/theme.h 的 CrtColors）。
    //   原有 5 款主题的 crt 字段填的就是原来这套写死的琥珀值
    //   （CRT_BG/CRT_BG_EDGE/CRT_GRID/CRT_GRID_H/CRT_GRID_CT），
    //   且 crt.trace == 该主题的 accent（旧代码迹线就是用 th.accent），
    //   → 这 5 款渲染结果与改动前【逐像素完全一致】。
    //   新增的 10 款则各配一套同色系荧光屏，波形区跟着主题走。
    lv_color_t cBg      = lv_color_hex(th.crt.bg);
    lv_color_t cBgEdge  = lv_color_hex(th.crt.bgEdge);   // 暗色行底色（第 2/4/5/7 行）
    lv_color_t cGrid    = lv_color_hex(th.crt.grid);
    lv_color_t cGridH   = lv_color_hex(th.crt.gridH);
    lv_color_t cGridC   = lv_color_hex(th.crt.gridCT);
    lv_color_t cWave    = lv_color_hex(th.crt.trace);   // ★ 迹线色（旧主题 = accent）

    const int COLS = WAVE_W, CH = WAVE_CH, WIN = WAVE_WIN;
    const int CENTER = WAVE_H / 2;              // 整幅中心行（相对）
    const int MAXN = (int)(sizeof(sWaveWin) / sizeof(sWaveWin[0]));

    int n = radioWavePeek(sWaveWin, MAXN);
    bool have = (n >= WIN + 100);
    sWaveHave = have;

    // ★ 快速通道优化：没有新数据且上一帧也没数据 → 什么都不用画，直接返回。
    //   电台没播时不会白刷 12 次/秒。
    static bool prevHave = false;
    if (!have && !prevHave && !force) return;
    prevHave = have;

    // ---- 过零触发：起点取「由负变正」的位置 → 波形定得住，不左右乱跳 ----
    int t = 0;
    if (have) {
        t = -1;
        for (int i = 1; i <= n - WIN; i++) {
            if (sWaveWin[i - 1] <= 0 && sWaveWin[i] > 40) { t = i; break; }
        }
        if (t < 0) t = n - WIN;                   // 没有过零点 → 取最新一段
    }
    sWaveTrig = t;

    // ---- 幅度 AGC：峰值跟随（起得快、落得慢），波形始终撑满框 ----
    float peak = 0;
    if (have) {
        for (int i = t; i < t + WIN; i++) {
            float a = sWaveWin[i] < 0 ? -(float)sWaveWin[i] : (float)sWaveWin[i];
            if (a > peak) peak = a;
        }
    }
    sWavePeak *= 0.985f;
    if (peak > sWavePeak) sWavePeak = peak;
    if (sWavePeak < 150) sWavePeak = 150;
    float scale = (float)(CENTER - 3) / sWavePeak;
    sWaveScale = scale;

    // ---- 每列 min/max 包络（屏幕列数 << 采样点数时用它最稳）----
    for (int x = 0; x < COLS; x++) {
        if (!have) { sWaveMin[x] = 0; sWaveMax[x] = 0; continue; }
        int a = t + (int)((int64_t)x * WIN / COLS);
        int b = t + (int)((int64_t)(x + 1) * WIN / COLS);
        if (b <= a) b = a + 1;
        if (b > t + WIN) b = t + WIN;
        int16_t mn = 32767, mx = -32768;
        for (int i = a; i < b; i++) {
            if (sWaveWin[i] < mn) mn = sWaveWin[i];
            if (sWaveWin[i] > mx) mx = sWaveWin[i];
        }
        sWaveMin[x] = mn; sWaveMax[x] = mx;
    }

    // ---- 分两半贴图（省静态 RAM）----
    // ★ 2026-12-15：老式 CRT 荧光示波器外观 —— 琥珀底 + 纵横网格 + 0V 中轴 +
    //   原点标记 + 带辉光的迹线。整块波形区自成一体的仪器面板，不跟随主题色。
    // ★ 2026-12-15 用户要求：波形整体高度 72 → 68，底部少掉的 4px（y=145..148）
    //   在局部刷新路径（不清屏）会残留上一帧的旧波形 → 贴新图前先用页面底色擦掉。
    fillBitmap(WAVE_X, WAVE_Y + WAVE_H, WAVE_W, 4, th.bg);
    for (int half = 0; half < 2; half++) {
        int r0 = half * CH, r1 = r0 + CH - 1;

        // (1) 底色：按行交替（暗色行 = 第 2/4/5/7 行，见 crtRowDim）
        for (int gy = r0; gy <= r1; gy++) {
            lv_color_t c = crtRowDim(gy) ? cBgEdge : cBg;
            for (int x = 0; x < COLS; x++) sWaveBuf[(gy - r0) * COLS + x] = c;
        }

        // (2) 纵横网格线
        for (int x = 0; x < COLS; x++) {
            int gx = (x * (COLS - 1) + GRID_COLS / 2) / GRID_COLS;   // 网格竖线所在列
            bool isGrid = false;
            for (int i = 0; i <= GRID_COLS; i++) {
                int gxp = (i * (COLS - 1) + GRID_COLS / 2) / GRID_COLS;
                if (gxp == x) { isGrid = true; break; }
            }
            if (!isGrid) continue;
            bool isCenter = (gx == COLS / 2);
            for (int gy = r0; gy <= r1; gy++) {
                bool isHGrid = crtIsHGrid(gy);
                bool isHAxis = (gy == WAVE_H / 2);
                if (!isHGrid && !isHAxis) continue;
                // 横线暗于竖线；0V 中轴最亮
                lv_color_t c = isHAxis ? cGridC : (isHGrid ? cGridH : cGrid);
                sWaveBuf[(gy - r0) * COLS + x] = c;
            }
        }
        // 横向网格线
        for (int gy = r0; gy <= r1; gy++) {
            bool isHGrid = crtIsHGrid(gy);
            bool isHAxis = (gy == WAVE_H / 2);
            if (!isHGrid && !isHAxis) continue;
            lv_color_t c = isHAxis ? cGridC : cGridH;
            for (int x = 0; x < COLS; x++) {
                if (x == COLS / 2) continue;                 // 交点已由竖线画过
                sWaveBuf[(gy - r0) * COLS + x] = c;
            }
        }

        // (3) 波形线：★ 保持原样不动（主题强调色单色填充）
        for (int x = 0; x < COLS; x++) {
            int yt = CENTER - (int)(sWaveMax[x] * scale);
            int yb = CENTER - (int)(sWaveMin[x] * scale);
            if (yt > yb) { int tmp = yt; yt = yb; yb = tmp; }
            int a = yt < r0 ? r0 : yt;
            int b = yb > r1 ? r1 : yb;
            for (int y = a; y <= b; y++) sWaveBuf[(y - r0) * COLS + x] = cWave;
        }

        // (4) 原点标记：0V 中轴与中央竖线的交点，3×3 亮块
        for (int dy = -1; dy <= 1; dy++) {
            int gy = WAVE_H / 2 + dy;
            if (gy < r0 || gy > r1) continue;
            for (int dx = -1; dx <= 1; dx++) {
                int gx = COLS / 2 + dx;
                sWaveBuf[(gy - r0) * COLS + gx] = cGridC;
            }
        }

        k10.canvas->canvasDrawBitmap(WAVE_X, WAVE_Y + r0, COLS, CH,
                                     (const uint8_t *)sWaveBuf);
    }

    sWaveUs = esp_timer_get_time() - t0;   // 波形计算+贴图耗时（不含下面的串口转储）
    dumpWaveAscii();
}

// ===== 电台页：右栏四行 + 时钟 的局部刷新 =============================
// ★ 2026-12-14：整页重绘一次要 ~260ms（清屏 + 全屏推屏），太贵，
//   波形会在这 260ms 里"冻住" → 用户感觉波形卡顿。
//   方案：稳态下不再整页重绘，只擦掉需要重画的小块再补内容。
// ★ 2026-12-14 几何（用户定稿）：
//   · 波形区 x=0..159（宽 160，占屏宽 2/3），右栏 x=163 → 中间空 3px，
//     视觉上「波形与右栏有明确间隔」；
//   · 右栏四行：y=84/104/124/144，行距 20px（16px 字高 + 4px 间距）；
//   · 四行末行底 = 144+16 = 160，与波形区底 (84+76) 齐平；
//   · 状态行(y=64,16px 字,底 80) 与右栏第一行(y=84) 的间距 = 4px，
//     与四行内部行间距一致。
#define RADIO_RX       164      // ★ 右栏再右移 1px：波形与右栏的间隔 +1px（用户定稿）
#define RADIO_COL_Y    77  // ★ 右侧四行整体跟进上移 2px（79 → 77）
#define RADIO_COL_W    76       // 163+76 = 239，正好到屏幕右边缘
// ★ 2026-12-15：四行整体上移 4px + 行距收 1px 后，局部刷新擦除区必须同时覆盖
//   【旧位置 83..156】和【新位置 79..149】，否则旧行底端会残留鬼影。
// ★ 2026-12-15 用户要求再上移 2px（79..149 → 77..147）→ 擦除区顶改 77、
//   高由 78 提到 80（77..156），继续覆盖更早的旧位置。
#define RADIO_COL_H    80       // 77..156，覆盖新旧及更早的所有旧位置
// ★ 2026-12-15 用户定稿：时间块上移到波形图正下方，靠左；
//   右侧接两行 16px：① 日期 ② 温度/天气描述/AQI。
// 宽度核算：
//   24px 时间 "19:05" ≈ 60px（数字 13 / 冒号 6）→ 占 x=4..64
//   日期行 "2026年12月15日周二" = 8 数字(48) + 5 CJK(60) = 108px → x=72..180 ✓
//   天气行 "成都 25° 晴 AQI 42" ≈ 96px ✓
// ★ 2026-12-15 复核：库里只有 24px 与 16px 两种字（eCNAndENFont24 / eCNAndENFont16），
//   没有比 24px 更大的字号 → 按用户指示「时间字体不变」，时间维持 24px。
//   改为压缩右侧两行的行距，让「时间块」与「日期+天气两行」整体视觉等高：
//   时间 24px 字框 = 24px（y=158..182）；右侧两行各 12px、行距 12px → 158..182。
#define RADIO_TIME_X   4      // 24px 时间左边缘
#define RADIO_TIME_Y   151    // 时间块顶（★ 2026-12-15 用户要求：时间/日期行上移 1px）
#define RADIO_TIME_W   68     // 时间擦除区宽
#define RADIO_TIME_H   30     // 时间擦除区高
#define RADIO_SIDE_X   72     // 右侧两行（日期/天气）左边缘
#define RADIO_SIDE_Y1  151    // 第一行：日期 + 农历日 + 星期（★ 跟随时间块上移 1px）
#define RADIO_SIDE_Y2  169    // 第二行：温度 最低/最高 天气描述 AQI（行距 18px）
//   ★ 2026-12-15 用户要求「恢复日期和天气行之间的间距」→ 行距由 12px 恢复为 18px。
#define RADIO_SIDE_W   164    // 右侧两行可用宽（72..236）
#define RADIO_SIDE_RIGHT 237  // 星期「周X」右对齐后的右边缘（离屏幕右边距 3px）

// ★ AI 用量（MINIMAX / DEEPSEEK）左右并排，贴在电台页底部。
//   ★ 2026-12-15 用户定稿：去掉两列之间的竖线（左侧 3px 色条），
//     并把 AI 板块顶从 198 上移到 190（与天气行的间距减 2px）。
//   宽度核算（16px 字库实测：大写 8 / 数字 7 / 空格 3 / '%' 9 / CJK 12）：
//     左 "MINIMAX剩余90%"      = 56 + 24 + 23 = 103px（可用 106）
//     左 "周 79%  4天23小时"   = 12+3+23+6+7+12+14+24 = 101px
//     右 "DEEPSEEK余31.44元"   = 64 + 12 + 32 + 12 = 120px（可用 124）
//   ★ 2026-12-15 用户定稿（第三轮）：左右两块各自离屏幕边 2px；
//     MINIMAX 块「剩余用量」与 DEEPSEEK 块金额在块内右对齐；
//     MINIMAX 恢复第二行「5H x时x分」。
//   宽度核算（16px 字库实测：大写 8 / 数字 7 / 空格 3 / '%' 9 / CJK 12）：
//     左 "MINIMAX剩余90%"  = 56 + 24 + 14 + 9 = 103px（文字区可用 106）
//     左 "5H 3时47分"      = 22 + 3 + 7+12+14+12 = 70px
//     左 "周79% 4天23时"   = 12+14+9+3+7+12+14+12+12 = 95px
//     右 "DEEPSEEK"       = 64px ；右对齐的 "31.44元" = 7+7+3+7+7+12 = 43px
#define RADIO_AI_TOP   185    // ★ 2026-12-15 用户要求：AI 用量两板块整体上移 2px（其他元素不动）
#define RADIO_AI_H     58    // ★ 行距由 20px 收到 19px，底色高度同步减 2px
#define RADIO_AI_LX    2      // 左块（MINIMAX）2..112（离左边距 2px）
#define RADIO_AI_LW    110
#define RADIO_AI_RX    114    // 右块（DEEPSEEK）114..238（离右边距 2px）
#define RADIO_AI_RW    124

// 右栏四行（16px 字，行距 19px = 15px 字框 + 4px 间距）
// ★ 2026-12-15 用户要求：波形图右边四行整体上移 4px（其余元素位置不变）
//   原 83/102/121/140 → 现 79/98/117/136
// ★ 2026-12-15 用户要求：四行之间间距各减小 1px（行距 19px → 18px）
//   → 79/97/115/133
// ★ 2026-12-15 用户要求：四行整体再上移 2px（其余元素位置不动）
//   → 77/95/113/131
// ★ 2026-12-15 用户要求：四行整体再下移 1px（其余元素位置不动）
//   → 78/96/114/132
#define RADIO_RC_Y0  78     // 第1行「电台 N/M」
#define RADIO_RC_Y1  96     // 第2行「缓冲 Nms」
#define RADIO_RC_Y2  114    // 第3行「网络 …」
#define RADIO_RC_Y3  132    // 第4行「播放正常 / 断流 / 错误」
static void drawRadioRightColumn(const RadioInfo &ri, const Theme &th, char *buf) {
    snprintf(buf, 80, "电台 %d/%d", ri.index + 1, ri.total);
    drawText16Clip(buf, RADIO_RX, RADIO_RC_Y0, th.sub, RADIO_COL_W);
    snprintf(buf, 80, "缓冲 %ums", ri.pcmMs);
    drawText16Clip(buf, RADIO_RX, RADIO_RC_Y1, th.sub, RADIO_COL_W);
    // 网络速率：★ 2026-12-15 用户定稿 —— 分级显示 + 宽度自适应。
    //   <1000 kbps → 「网络 525kbps」；≥1000 → Mbit/s（1000 进制）「网络 572Mbps」。
    //   右栏只有 RADIO_COL_W(76) px 宽，放不下的后缀按实测宽度逐级降级，
    //   绝不让文字被裁掉。
    {
        uint32_t net = ri.netKbps;
        if (net >= 1000) {
            uint32_t m = (uint32_t)(net / 1000);
            snprintf(buf, 80, "网络 %uMbps", (unsigned)m);
            if (fontW16(buf) > RADIO_COL_W) {
                snprintf(buf, 80, "网络 %uMb", (unsigned)m);
                if (fontW16(buf) > RADIO_COL_W) {
                    snprintf(buf, 80, "网络 %uM", (unsigned)m);
                }
            }
        } else {
            snprintf(buf, 80, "网络 %ukbps", (unsigned)net);
            if (fontW16(buf) > RADIO_COL_W) {
                snprintf(buf, 80, "网络 %uK", (unsigned)net);
            }
        }
    }
    drawText16Clip(buf, RADIO_RX, RADIO_RC_Y2, th.sub, RADIO_COL_W);
    if (ri.state == RADIO_ERROR || (ri.err[0] && ri.state != RADIO_PLAYING)) {
        drawText16Clip(ri.err[0] ? ri.err : "播放失败", RADIO_RX, RADIO_RC_Y3, th.danger, RADIO_COL_W);
    } else if (ri.underruns) {
        snprintf(buf, 80, "断流 %u次", ri.underruns);
        drawText16Clip(buf, RADIO_RX, RADIO_RC_Y3, th.warn, RADIO_COL_W);
    } else {
        drawText16Clip(ri.state == RADIO_PLAYING ? "播放正常" : radioStateText(),
                       RADIO_RX, RADIO_RC_Y3, th.sub, RADIO_COL_W);
    }
}

// 前向声明：AI 告警取色函数定义在 renderAi() 之后的 AI 屏段落里，
// 而 drawRadioAiPair() 在更早的位置就要用到它们。
static int   aiPct(const char *s);
static uint32_t aiColor5h(const Theme &th, int pct);
static uint32_t aiColorWeek(const Theme &th, int pct);

// ★ 2026-12-15 用户定稿（第二轮）：
//   ① 两列之间的竖线（左侧 3px 色条）去掉；
//   ② MINIMAX 第一行 = "MINIMAX剩余90%"（名称与 5h 窗口剩余百分比合并），
//      原第二行（5H 重置 X小时X分钟）删除，第三行（周 NN% 重置 X天X小时）保留；
//   ③ DEEPSEEK 第一行 = "DEEPSEEK余31.44元"（名称与余额合并，单位由 CNY 改「元」），
//      第二行「今日 0.00CNY」、第三行「请求 --  Token --」保留。
// 宽度核算（16px 字库实测：数字 7 / 大写 8 / '%' 9 / CJK 12）：
//   左 "MINIMAX剩余90%"    = 7*8 + 12 + (7+7+9) = 91px  （可用 100）
//   右 "DEEPSEEK余31.44元" = 8*8 + 12 + 32 + 12 = 120px  （可用 122）
// 电台页右侧两行（16px 字库）：
//   ① 日期行："2026年12月15日" + 农历日("初七") + 星期("周二")
//      · 星期右对齐到 RADIO_SIDE_RIGHT（离屏幕右边距 3px），颜色取 MINIMAX 的主题色
//   ② 天气行："成都 25° 5°/7° 阴 AQI 42"（温度与天气描述之间插入当日最低/最高温）
static void drawRadioSideLines(const Theme &th) {
    struct tm tmNow;
    bool ok = getLocalTime(&tmNow, 0);
    static const char *wk[] = {"日","一","二","三","四","五","六"};

    // ① 日期行："2026年12月15日"（左，位置不动） + "初七" + "星期二"
    //   · 三要素间距均匀（6px），整簇右对齐到 RADIO_SIDE_RIGHT（离右边距 3px）
    //   · 星期颜色用 MINIMAX 主题色
    char ds[48];   // ★ UTF-8 日期串 24 字节 + NUL > 24，缓冲区必须 ≥48
    if (ok) snprintf(ds, sizeof(ds), "%d年%02d月%02d日",
                     tmNow.tm_year + 1900, tmNow.tm_mon + 1, tmNow.tm_mday);
    else    snprintf(ds, sizeof(ds), "--");
    int wDate = fontW16(ds);
    drawText16Clip(ds, RADIO_SIDE_X, RADIO_SIDE_Y1, th.sub, RADIO_SIDE_W);

    const char *mp = strchr(gLunar, '月');
    if (ok) {
        char wtxt[12];
        snprintf(wtxt, sizeof(wtxt), "星期%s", wk[tmNow.tm_wday]);   // ★ 周二 → 星期二
        int ww = fontW16(wtxt);
        int lw = (mp && mp[1]) ? fontW16(mp + 1) : 0;
        int gap = 6;                                    // 三要素统一间距 6px
        int lx = RADIO_SIDE_RIGHT - ww - (lw ? lw + gap : 0);
        if (lx > RADIO_SIDE_X + wDate + gap) {           // 不与左侧日期相撞
            if (lw) drawText16Clip(mp + 1, lx, RADIO_SIDE_Y1, th.sub, RADIO_SIDE_W);
            drawText16Clip(wtxt, lx + (lw ? lw + gap : 0), RADIO_SIDE_Y1, th.accent, RADIO_SIDE_W);
        } else {
            drawText16Clip(wtxt, RADIO_SIDE_RIGHT - ww, RADIO_SIDE_Y1, th.accent, RADIO_SIDE_W);
        }
    }

    // ② 天气行：五要素「城市 / 温度 / 最低-最高 / 天气 / AQI」
    //   · 温度符号用小写 o（字库无 '°' 字形）
    //   · 左端与日期行左端对齐（x=72），AQI 右端与「星期二」右端对齐（x=237）
    //   · 中间 4 个间隙均分剩余空间 → 天气 1 字（阴）与 2 字（大雨）都保持整齐
    char cCity[16], cTemp[16], cMM[16], cWx[16], cAqi[16];
    if (isnan(weather.temp) || isinf(weather.temp)) {
        snprintf(cCity, sizeof(cCity), "--");
        cTemp[0] = 0;
        cMM[0] = 0;
        snprintf(cWx, sizeof(cWx), "%s", weatherText(weather.code));
        snprintf(cAqi, sizeof(cAqi), "AQI %d", weather.aqi);
    } else {
        snprintf(cCity, sizeof(cCity), "%s", CITY_NAME);
        snprintf(cTemp, sizeof(cTemp), "%.0f\u00b0", weather.temp);
        if (isnan(weather.todayMin) || isnan(weather.todayMax) ||
            isinf(weather.todayMin) || isinf(weather.todayMax))
            cMM[0] = 0;
        else
            snprintf(cMM, sizeof(cMM), "%.0f\u00b0/%.0f\u00b0", weather.todayMin, weather.todayMax);
        snprintf(cWx, sizeof(cWx), "%s", weatherText(weather.code));
        snprintf(cAqi, sizeof(cAqi), "AQI %d", weather.aqi);
    }
    const char *seg[5] = { cCity, cTemp, cMM, cWx, cAqi };
    int w[5];
    int sum = 0;
    for (int i = 0; i < 5; i++) { w[i] = fontW16Wx(seg[i]); sum += w[i]; }
    const int L = RADIO_SIDE_X, R = RADIO_SIDE_RIGHT;   // 72 .. 237
    int gap = (R - L - sum) / 4;                        // 4 个间隙均分
    if (gap < 2) gap = 2;
    int x = L;
    for (int i = 0; i < 4; i++) {
        if (seg[i][0]) {
            // 含 '°' 的两段（温度 / 最低-最高）走手绘排版，其余走普通文本
            if (i == 1 || i == 2) drawText16Wx(seg[i], x, RADIO_SIDE_Y2, th.sub, th.bg, R - x);
            else                  drawText16Clip(seg[i], x, RADIO_SIDE_Y2, th.sub, R - x);
            x += w[i] + gap;
        }
    }
    // AQI 右端对齐到 R（与「星期二」右端同一竖线）
    if (cAqi[0]) {
        int ax = R - w[4];
        if (ax < x) ax = x;                              // 空间不足时退回左排
        drawText16Clip(cAqi, ax, RADIO_SIDE_Y2, th.sub, R - ax);
    }
}

// ===== 电台页底部三行新闻区（热搜 + 最新新闻）=====
// ★ 2026-12-15 用户定稿（最新）：
//   行1 = 热搜（微博热搜榜前十条里随机挑的一条，th.text 强调，单行截断加 "..."）
//   行2+行3 = 同一条最新新闻，标题与摘要【接在同一行】（中间两个空格），
//              整体超出一行就折到行3。标题单独占一行太奢侈。
//   排版沿用首页鸡汤逻辑：左边距 0、16px 字、按像素宽度截断、超长加 "..."。
//
// ★ 2026-12-16 用户需求（未收到 PC 推送用量数据时）：
//   原来 AI 区域只显示一句「等待 PC 推送用量数据」，占着 4 行太打眼，
//   且底部只有 3 行新闻/热搜，信息量偏少。
//   改为：ai.valid == false 时
//     · 隐藏「等待 PC 推送用量数据」占位文字；
//     · 热搜/新闻区从【AI 板块顶 y=185】起，占 7 行（行1 热搜 + 行2..行7 新闻流）；
//     · 新闻流先放本轮选中的那条（标题+摘要），撑不满 6 行就自动接上第二条、第三条；
//     · 行距压到 16px（7 行正好落在 185..281，避开底部按键提示行 y=302）。
// ★ 把一段文字按【像素宽度】折行排进 rows[]，并保证【最后一行停在完整句】。
//   rows    : 行缓冲（每行 72B = 20 个汉字）
//   first   : 起始行号；maxRows : 可用行数上限（行号上限 = first + maxRows - 1）
//   minCut  : 允许裁剪的【最小字节偏移】—— 用来保护标题不被切开
//             （调用方传「标题 + 两个空格」的字节长度，裁剪点必须落在摘要区内）。
//   返回值  : 实际用掉的行数；返回 0 = 【一个可用断点都找不到】→ 这段文字整段丢弃。
//   ★ 规则（2026-12-16 用户定稿：「摘要一条能显示多少就多少，不切断」）：
//     · 放得下 → 原样铺满；
//     · 放不下 → 在【已折出的行】里从最下面往上找断点，两级优先：
//         ① 完整句「。！？」—— 命中就截到该完整句处（首选，最自然）；
//         ② 子句边界「，、；：」—— 没有完整句时退到子句边界，并把那个标点
//            【原地换成「。」】，保证收尾自然、绝不出现「，」结尾；
//       命中的那行截断，其后的行全部丢弃（不留空行、不加 "..."）；
//     · 两级都找不到 → 返回 0，由调用方换下一条新闻 / 降级显示标题。
//   ★★ 2026-12-16 用户反馈「新闻目前是只有标题」的根因修复：
//       原来裁剪【只认句末标点】，一段话里没有句号就整段丢弃 → 三级兜底
//       一路降到「只显示标题」，屏幕上新闻全是光秃秃的标题。
//       加上「子句边界」这一级之后，任何带标点的摘要都能截出一段带摘要的新闻。
static int layoutNewsRows(const char *text, char (*rows)[72], int first, int maxRows,
                          size_t minCut) {
    if (!text || !text[0] || maxRows <= 0) return 0;
    if (maxRows > 8) maxRows = 8;       // rowStart 只有 8 个槽位（实际上调用方最多给 6）
    int n = 0;
    size_t rowStart[8];                 // 每行在 text 里的起始字节偏移（裁剪点要换算成全局偏移）
    const char *p = text;
    // ★ 这里的行数上限必须用【已用行数 n】比，不能拿【绝对行号 first+n】去比 maxRows
    //   （写错会导致：起始行号越大，可用行数越少 —— 最后一行永远排不上，
    //    而且排在后面的条目一行都放不进，整段被丢弃）。
    while (*p && n < maxRows) {
        int used = 0;
        rowStart[n] = (size_t)(p - text);
        utf8SlicePx(p, rows[first + n], 72, SCREEN_W, &used);
        if (used <= 0) break;
        n++;
        p += used;
    }
    if (*p) {
        // 放不下 → 裁剪。① 优先完整句（。！？）
        for (int r = n - 1; r >= 0; r--) {
            size_t eb = 0;
            if (utf8LastSentenceEnd(rows[first + r], &eb) >= 0) {
                if (rowStart[r] + eb < minCut) continue;   // 会切到标题里 → 跳过
                rows[first + r][eb] = 0;      // 截到句末标点之后（含标点）
                return r + 1;                  // 后面的行整行丢弃
            }
        }
        // ② 退到子句边界（，、；：），并把那个标点原地换成「。」→ 收尾自然
        for (int r = n - 1; r >= 0; r--) {
            size_t pos = 0; int plen = 0;
            if (utf8LastClausePos(rows[first + r], &pos, &plen) >= 0) {
                if (rowStart[r] + pos < minCut) continue;   // 会切到标题里 → 跳过
                utf8MakePeriod(rows[first + r], pos, plen);
                rows[first + r][pos + (size_t)plen] = 0;
                return r + 1;
            }
        }
        return 0;                              // 一个断点都找不到 → 整段丢弃
    }
    return n;
}

// ★★ 2026-12-16 诊断用：直接读回画布像素，统计某一行的"有墨像素"个数。
//   【为什么需要】用户反馈「只有热搜，六行都是空白」，但串口日志里
//   drawText16 都被调用了、参数也对 —— 说明「代码画了」与「屏幕上看得见」
//   之间还有一环断了（画布 → 推屏）。只有把画布像素读回来，才能立刻分清：
//     · 墨迹数 > 0  → 画布上是有的，问题在推屏/覆盖；
//     · 墨迹数 = 0  → 根本没画上画布（渲染逻辑/颜色问题）。
//   库里的画布对象是全局符号（unihiker_k10.cpp: lv_obj_t *_canvas）。
extern lv_obj_t *_canvas;
static int newsRowInk(int y, uint32_t bgHex) {
    if (!_canvas) return -1;
    lv_color_t bg = lv_color_hex(bgHex);
    int n = 0;
    for (int x = 0; x < SCREEN_W; x++) {
        lv_color_t c = lv_canvas_get_px(_canvas, x, y);
        if (c.full != bg.full) n++;
    }
    return n;
}

static void drawRadioNewsLines(const Theme &th) {
    // ★ 2026-12-16（用户定稿版）：
    //   【行1 恒为热搜】——不管 3 行还是 7 行，第一行都是热搜，这是硬要求。
    //   【行2 起为新闻】——每条新闻拼成【一段连续文字】：「标题␣␣摘要」，
    //     中间两个空格隔开，从行2 起像一句话一样连续往下排；
    //     屏幕一行只有 240px（20 个汉字），放不下时就在行末自然折行。
    //   宽度模式（未收到 PC 推送，或推送已超过 3 分钟保鲜期）：
    //     从 AI 板块顶 y=185 起铺 7 行 = 热搜 1 行 + 3 条新闻 × 2 行，行距 16px
    //     （185..281，正好避开底部按键提示行 y=302）。
    //   窄度模式（刚收到 PC 推送）：AI 板块占 185..245，新闻区从 247 起 3 行
    //     = 热搜 1 行 + 1 条新闻 × 2 行，行距 18px。
    //   ★ 全部数组放【静态区】：按键切页路径是 loopTask(栈 8KB) →
    //     renderCurrent → renderRadio → 本函数，局部大数组会栈溢出导致按 A 键重启。
    // ★ 2026-12-23：wide 的判据从 aiIsFresh() 改成 radioAiBlockVisible() ——
    //   必须与 drawRadioAiPair() 用同一个判据，否则会出现开天窗
    //   （AI 块不画了，但 7 行新闻也没铺上来 → 185..245 空一块）。
    //   radioAiBlockVisible() 在「播放中 + 自取数据」时返回 false
    //   → 此时铺 7 行（用户需求：播放中回归热搜热点 7 行）。
    //   「播放中 + PC 推送数据」仍然返回 true → 仍是 3 行 + AI 块（基线不变）。
    const bool wide = !radioAiBlockVisible();
    const int LX = 0;                        // 左边距 0：与首页鸡汤一致，每行 20 个汉字
    // ★ 2026-12-17 用户定稿：
    //   ① 宽模式（未收到 EXE 推送 / 推送已超保鲜期）：热搜行起点从 185 → 188，
    //      与上方【气象行】（RADIO_SIDE_Y2=169，字高 16px → 到 185）之间留 3px 间隙。
    //      7 行占 188..284（步距 16px），仍避开底部按键提示行 y=302（余 18px）。
    //   ② 窄模式（EXE 推送保鲜期内）：起点仍是 247，【所有元素位置一律不动】。
    //      AI 板块占 185..245，新闻区 247 起 3 行。
    const int Y0 = wide ? (RADIO_AI_TOP + 3) : 247;
    const int DY = wide ? 16 : 18;
    const int MAXROWS = wide ? 7 : 3;
    const int dotsW = ASCII_GetInterval('.', ASCII_12_A) * 3;
    static char buf[7][72];                  // 一行最多 20 个汉字 = 60B，留 72B
    // 「标题  摘要」拼接缓冲：标题 18 汉字(54B) + 两个空格 + 摘要 100 汉字(300B)
    //   = 约 356B，留 376B。
    static char news[376];

    // ---- 行1：热搜（3 行 / 7 行模式都一样）----
    const char *hot = sHot[0] ? sHot : (sCandCount > 0 ? sCandT[0] : sNews);
    if (hot[0]) {
        int used = 0;
        utf8SlicePx(hot, buf[0], sizeof(buf[0]), SCREEN_W, &used);
        if ((size_t)used < strlen(hot)) {           // 放不下 → 留出 "..." 宽度重切
            utf8SlicePx(hot, buf[0], sizeof(buf[0]), SCREEN_W - dotsW, &used);
            strncat(buf[0], "...", sizeof(buf[0]) - strlen(buf[0]) - 1);
        }
        Serial.printf("[radioNews] 行1 y=%d w=%d: %s\n", Y0, fontW16(buf[0]), buf[0]);
        drawText16(buf[0], LX, Y0, th.text);
    }

    // ---- 行2 起：新闻（标题 + 两个空格 + 摘要，连成一段连续文字往下排）----
    //   ★ 2026-12-16 用户定稿（最终版，PC 端 tools/sim_news2.py 已逐条复刻验证）：
    //     【一条新闻能显示多少就多少，绝不切断、绝不加 "..."】
    //       · 显示文本 =「标题␣␣摘要」，从行2 起按像素连续折行；
    //       · 显示区放不下 → 裁到【可用行内最后一个完整句】（。！？），
    //         裁完剩下的行留给下一条新闻；
    //       · 一句完整话都放不下 → 这条丢弃，换下一条候选；
    //       · 这条没铺满 → 接着排下一条（用户原话：「摘要一条能显示六行就一条，
    //         不能就加第二条」）。
    //     所以屏幕上每条新闻的行末一定是一个完整句，
    //     不会出现「…纳税占韩国受访大，」这种断句，也不再有 "..." 省略号。
    //   ★ 取值顺序：优先取【实时段】（新浪 7×24，分钟级更新 → 每轮都是刚发生的消息），
    //     实时段不够填满时才回落到稳定段（知乎当天条目，按轮次游标轮换）。
    //     用户反馈「最后一天新闻还是旧闻，昨天就是这条」→ 所以实时段必须优先，
    //     而且 60s 每日简报已完全移出新闻池（它的内容就是昨天的旧闻）。
    //
    // ★★ 2026-12-16 用户反馈「只有热搜，没有新闻，六行都是空白」的兜底：
    //   池子空（刚开机 / 连续抓取失败）时【不再直接 return 什么都不画】，
    //   而是在行2 画一行状态提示 —— 宁可给一行字，也不能留六行空白。
    if (sCandCount <= 0) {
        Serial.printf("[radioNews] 候选池为空 → 行2 显示状态提示\n");
        drawText16("新闻更新中", LX, Y0 + DY, th.sub);
        return;
    }
    // ★ 实时段长度必须【夹到 sCandCount 以内】，不能写成 0：
    //   原来写成 (sCandLive < sCandCount) ? sCandLive : 0，
    //   当 6 条全是新浪实时条（live == count）时 live 变成 0 →
    //   轮换游标把【实时段也拿去轮换】→ 池顶那条最新新闻被跳过，
    //   屏幕显示的是第 2、第 3 条 → 用户看到的就是「旧闻」。
    //   （实机 19:11 日志：池子第 1 条是刚出的「钛白粉企业年末集中宣涨」，
    //     屏幕上却是第 3 条「*ST正平」—— 就是这个 bug。）
    const int live = (sCandLive < sCandCount) ? sCandLive : sCandCount;
    const int stable = sCandCount - live;
    int row = 1;                                   // 行1 已被热搜占用
    for (int k = 0; k < NEWS_CAND_MAX && row < MAXROWS; k++) {
        int idx;
        if (live > 0 && k < live) {
            // 实时段：从【最新】往后取。
            //   不需要轮次偏移：新浪每 10 分钟挤进约 27 条新条目，
            //   而池子每轮都是重新抓的，池顶那几条本来就全是刚发生的消息。
            //   （早期版本每轮都取第 1~3 条，用户反馈「还是旧闻」——
            //     真正的原因是那时池子里混着昨天的旧简报，不是取序问题。）
            idx = k;
        } else if (stable > 0) {
            idx = live + (int)((sNewsRound + (uint32_t)(k - live)) % (uint32_t)stable);
        } else {
            idx = (k < sCandCount) ? k : 0;
        }
        const char *t  = sCandT[idx];
        const char *sm = sCandS[idx];
        if (!t[0] && !sm[0]) continue;
        // ① 首选格式：「标题  摘要」（中间两个空格）
        bool onlySum = false;
        bool onlyTitle = false;
        size_t minCut = 0;                    // 裁剪点必须落在摘要区内（不许切到标题里）
        if (t[0] && sm[0]) {
            snprintf(news, sizeof(news), "%s  %s", t, sm);
            minCut = strlen(t) + 2;           // 摘要从「标题 + 两个空格」之后开始
        } else if (t[0]) {
            snprintf(news, sizeof(news), "%s", t);
            minCut = 0;
        } else {
            snprintf(news, sizeof(news), "%s", sm);
            minCut = 0;
        }
        int used = layoutNewsRows(news, buf, row, MAXROWS - row, minCut);
        // ② 兜底：标题 + 摘要连起来一句完整话都放不下（窄模式只有 2 行时常见）
        //    → 改用【纯摘要】再试一次（宁可少个标题，也不能把句子拦腰切断）。
        if (used == 0 && t[0] && sm[0]) {
            snprintf(news, sizeof(news), "%s", sm);
            used = layoutNewsRows(news, buf, row, MAXROWS - row, 0);
            onlySum = true;
        }
        // ③ 再兜底：连摘要都放不下（这一条的第一句话太长）→
        //    只显示【标题】这一行。标题本身在标点处断开、是一段完整短语，
        //    不是被切断的句子 → 既填满了屏幕，又没有任何断句观感。
        //    （效果就是：一条新闻的完整摘要 + 后面几条新闻的标题行。）
        if (used == 0 && t[0]) {
            snprintf(news, sizeof(news), "%s", t);
            used = layoutNewsRows(news, buf, row, MAXROWS - row, 0);
            onlyTitle = true;
        }
        if (used == 0) continue;                  // 这条整段丢弃 → 换下一条
        for (int r = 0; r < used; r++) {
            Serial.printf("[radioNews] 行%d y=%d w=%d: %s\n",
                          row + r + 1, Y0 + (row + r) * DY, fontW16(buf[row + r]), buf[row + r]);
            drawText16(buf[row + r], LX, Y0 + (row + r) * DY, th.sub);
        }
        if (onlySum)   Serial.printf("[radioNews] 标题放不下，本条改用纯摘要\n");
        if (onlyTitle) Serial.printf("[radioNews] 摘要放不下，本条只显示标题\n");
        row += used;
        // ★ 这条没铺满 → 继续排下一条（用户要求：撑不满六行就加第二条）
    }
    // ★★ 2026-12-16 兜底（用户反馈「只有热搜，六行空白」）：
    //   所有候选都排不下（摘要太长 / 标题为空）→ 至少给行2 一句状态提示，
    //   绝不让「热搜下面六行全白」这种情况再出现。
    if (row == 1) {
        Serial.printf("[radioNews] 所有候选都排不下 → 行2 显示状态提示\n");
        drawText16("新闻更新中", LX, Y0 + DY, th.sub);
    }
    // ★ 画布墨迹诊断（每 5 次重绘查一次，代价可忽略）
    //   打印每一行新闻在【画布】上的有墨像素数 → 与屏幕实况对照即可定位断点。
    {
        static int dbgCnt = 0;
        if ((++dbgCnt % 5) == 0) {
            Serial.printf("[radioNews][ink] wide=%d rows:", (int)wide);
            for (int r = 0; r < MAXROWS; r++) {
                int ink = newsRowInk(Y0 + r * DY + 8, th.bg);
                Serial.printf(" r%d=%d", r + 1, ink);
            }
            Serial.printf("\n");
        }
    }
}

// ============================================================
// ★ 2026-12-18 歌词显示（PC 拉流模式：设备只显示，不采集不上传）
//   PC 端识曲命中后【一次性推送整首歌词】+ 起始行，设备按歌词自带
//   时间戳本地滚屏 —— 彻底摆脱「PC 猜设备滞后几秒」这个对不准的环节。
//   显示区复用【热搜新闻七行区域】（RADIO_AI_TOP+3 起，行距 16px，7 行）。
//   状态放 PSRAM（不占 .bss，避免内部 SRAM 红线）。
// ============================================================
#define LYRIC_MAX_LINES   120
#define LYRIC_TEXT_MAX    64
#define LYRIC_SONG_MAX    36
#define LYRIC_ARTIST_MAX  28
#define LYRIC_FRESH_MS    600000UL  // 10 分钟：整首要滚几分钟；歌结束由 PC 推 st:m 清空
#define LYRIC_Y0          (RADIO_AI_TOP + 3)   // 与热搜七行同起点（188）
#define LYRIC_DY          16

struct LyricLine { char s[LYRIC_TEXT_MAX]; int32_t ms; };
struct LyricState {
    bool     valid;
    uint32_t recvMs;
    // ★★★ 2026-12-21 时序基准修正（关键）★★★
//   原来 t0 = lines[start].ms（【起始行的时间戳】）—— 这是错的！
//   实测《传奇》：网易云识曲 startMs=10800ms（片段在歌内 10.8 秒，正处长前奏），
//   而歌词首行时间戳 = 52520ms（52.5 秒才唱第一句）。
//   用行时间戳当基准 → 歌词【超前 41.7 秒】，整首都对不上；
//   而且每次重锚 start 变 → t0 跟着跳 → 歌词【倒退 4 行】。
//
//   现在 posMs = PC 传来的【收到推送那一刻的绝对歌内位置】(ms)，
//   设备从 0 行开始扫描，找最后一个 ms <= posMs 的行作为当前行 → 不会超前、不会倒退。
    int32_t  posMs;             // ★ 收到推送时设备所处的歌内位置（绝对 ms）
    int32_t  t0;                // 兼容旧字段（= posMs）
    // ★★★ 2026-12-21 实测播放速率 ★★★
    //   原来 lyricTick 用「本地毫秒 × 1.0」推进歌词位置，
    //   但电台对歌曲做了时间压缩播放（PC 端实测速率 0.75~1.02），
    //   → 两次重锚之间（60 秒）最多漂移 15 秒 → 歌词越走越偏。
    //   改成 pos + elapsed * rate 后，漂移降到 ±1 秒内。
    //   ★ 只加 4 字节，不新增数组、不新增 PSRAM 缓冲。
    float    rate;              // 播放速率（1000 = 正常速度）
    int      start;             // PC 给定的起始行索引（数组内）
    int      cur;               // 当前行（本地推进）
    int      count;             // 有效行数
    char     song[LYRIC_SONG_MAX];
    char     artist[LYRIC_ARTIST_MAX];
    LyricLine lines[LYRIC_MAX_LINES];
};
static LyricState *g_lyricP = nullptr;
#define g_lyric (*g_lyricP)

static bool lyricAllocState(void) {
    if (g_lyricP) return true;
    g_lyricP = (LyricState *)heap_caps_malloc(sizeof(LyricState),
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!g_lyricP)
        g_lyricP = (LyricState *)heap_caps_malloc(sizeof(LyricState),
                                                 MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!g_lyricP) return false;
    memset(g_lyricP, 0, sizeof(LyricState));
    Serial.printf("[lyric] 显示状态 %u 字节已分配\n", (unsigned)sizeof(LyricState));
    return true;
}

static bool lyricIsValid(void) {
    if (!g_lyricP || !g_lyric.valid) return false;
    if ((uint32_t)(millis() - g_lyric.recvMs) >= LYRIC_FRESH_MS) return false;
    return true;
}

// 接收 PC 推来的整首歌词：{st:"h", ti, ar, start, l:[[ms,text],...]}
static void lyricApply(const String &body) {
    // ★ 必须在【收到推送时】就分配，不能等电台页渲染 ——
    //   设备重启后停在首页，renderRadio 还没跑过，g_lyricP 为空，
    //   推送会被直接丢弃（实测 valid:false 但 POST 返回 ok）。
    if (!lyricAllocState()) return;
    JsonDocument doc;
    if (deserializeJson(doc, body)) return;
    const char *st = doc["st"] | "";
    if (strcmp(st, "h") != 0) {         // 非命中（含 st=m 清空）→ 回落
        if (g_lyric.valid) { g_lyric.valid = false; requestFullRedraw(); }
        return;
    }
    JsonArray arr = doc["l"].as<JsonArray>();
    int n = 0;
    for (JsonVariant v : arr) {
        if (n >= LYRIC_MAX_LINES) break;
        JsonArray pair = v.as<JsonArray>();
        if (pair.size() < 2) continue;
        const char *tx = pair[1] | "";
        if (!tx || !tx[0]) continue;
        strncpy(g_lyric.lines[n].s, tx, LYRIC_TEXT_MAX - 1);
        g_lyric.lines[n].s[LYRIC_TEXT_MAX - 1] = 0;
        g_lyric.lines[n].ms = (int32_t)pair[0].as<int32_t>();
        n++;
    }
    if (n <= 0) {
        if (g_lyric.valid) { g_lyric.valid = false; requestFullRedraw(); }
        return;
    }
    g_lyric.count = n;
    g_lyric.start = doc["start"] | 0;
    if (g_lyric.start < 0) g_lyric.start = 0;
    if (g_lyric.start > n - 1) g_lyric.start = n - 1;
    // ★★★ 2026-12-21 时序基准修正：计时基准用【绝对歌内位置】★★★ 
    //   PC 推 "pos" = 收到这次推送时，设备【此刻】所处的歌内位置（ms）。
    //   ★ 不能用 lines[start].ms —— 那是「起始行的时间戳」，
    //     与「设备此刻在歌里的位置」完全不是一个东西
    //     （实测《传奇》识曲位置 10800ms，而首行时间戳 52520ms，差 41.7 秒）。
    //   兼容：老 PC 没传 pos 时退回用 start 行时间戳（保证向后兼容不白屏）。
    int32_t posMs = (int32_t)(doc["pos"] | -1);
    if (posMs < 0) posMs = g_lyric.lines[g_lyric.start].ms;
    g_lyric.posMs = posMs;
    g_lyric.t0    = posMs;
    // ★★★ 2026-12-21：实测播放速率（千分之一为单位）★★★
    //   PC 端用最小二乘拟合出的真实播放速率（电台压缩播放，0.75~1.02）。
    //   设备端按此速率推进歌词位置 → 消除两次重锚之间的时钟漂移。
    //   旧 PC 不传该字段 → rate=0 → 下面回退成 1000（即 1.0，向后兼容）。
    float rt = (float)(doc["rate"] | 0.0f);
    if (rt <= 0.01f || rt > 3.0f) rt = 1.0f;
    g_lyric.rate = rt * 1000.0f;
    strncpy(g_lyric.song, doc["ti"] | "", LYRIC_SONG_MAX - 1);
    g_lyric.song[LYRIC_SONG_MAX - 1] = 0;
    strncpy(g_lyric.artist, doc["ar"] | "", LYRIC_ARTIST_MAX - 1);
    g_lyric.artist[LYRIC_ARTIST_MAX - 1] = 0;
    g_lyric.recvMs = millis();
    g_lyric.valid = true;
    requestFullRedraw();
}

// 按时间戳本地推进当前行（不依赖 PC 持续推送）
static void lyricTick(void) {
    if (!g_lyricP || !g_lyric.valid || g_lyric.count <= 0) return;
    uint32_t elapsed = millis() - g_lyric.recvMs;
    // ★ 基准 = 收到推送时的绝对歌内位置（posMs），不是行时间戳
    // ★★ 2026-12-21：按【实测播放速率】推进 ★★
    //   电台对歌曲做了时间压缩播放（PC 端实测 0.75~1.02），
    //   原来用 elapsed（×1.0）推进 → 两次重锚间（60 秒）最多漂 15 秒。
    //   rate 以千分之一为单位存（1000 = 1.0），避免浮点误差累积。
    float rf = g_lyric.rate / 1000.0f;
    if (rf < 0.1f) rf = 1.0f;          // 防御：异常值按 1.0 处理
    if (rf > 3.0f) rf = 3.0f;
    int32_t pos = (int32_t)((float)elapsed * rf) + g_lyric.posMs;
    // ★ 从【0 行】开始扫，找最后一个 ms <= pos 的行。
    //   原来从 g_lyric.start 开始扫 → 若 start 指向的行时间戳 > pos，
    //   会立刻判定 start 为当前行 → 歌词【超前】一整段。
    int cur = -1;
    for (int i = 0; i < g_lyric.count; i++) {
        if (g_lyric.lines[i].ms > pos) break;
        cur = i;
    }
    if (cur < 0) cur = 0;
    g_lyric.cur = cur;
}

// 七行歌词区：7 行统一 16px（复用热搜新闻七行区域）
//   ★ 2026-12-18 用户定稿：歌词与声音不同步 → 不再高亮"当前句"，
//     统一字号、统一颜色，避免误导（以为高亮行就是正在唱的）。
//   ★ 2026-12-22 用户要求：歌词颜色改成【和天气字体一样】。
//     天气页用的颜色是 midColor(th.text, th.sub)（标题/温度/日期统一暗一档），
//     这里用同一个颜色 → 歌词和天气视觉统一。
static void drawRadioLyrics(const Theme &th) {
    lyricTick();
    if (!g_lyricP || !g_lyric.valid || g_lyric.count <= 0) return;
    fillBitmap(0, LYRIC_Y0 - 2, SCREEN_W, LYRIC_DY * 7 + 4, th.panel);
    const int cur = g_lyric.cur;
    const int base = cur - 3;                 // 窗口居中跟随推进行
    const uint32_t lyricInk = midColor(th.text, th.sub);  // ★ 与天气字体同色
    for (int r = 0; r < 7; r++) {
        const int idx = base + r;
        if (idx < 0 || idx >= g_lyric.count) continue;
        const int y = LYRIC_Y0 + r * LYRIC_DY;
        drawText16Clip(g_lyric.lines[idx].s, 0, y, lyricInk, SCREEN_W);
    }
}

// /api/lyrics POST：接收 PC 推来的歌词
static void handleLyrics() {
    String body = server.arg("plain");
    if (body.length() == 0 || body.length() > 16384) {
        server.send(400, "text/plain", "bad");
        return;
    }
    lyricApply(body);
    server.send(200, "text/plain", "ok");
}

// 诊断：返回设备当前歌词状态（确认 PC 推的歌词确实存进来了）
static void handleLyricsGet() {
    JsonDocument doc;
    if (!g_lyricP || !g_lyric.valid) {
        doc["valid"] = false;
    } else {
        doc["valid"] = true;
        doc["cur"] = g_lyric.cur;
        doc["count"] = g_lyric.count;
        doc["song"] = g_lyric.song;
        doc["artist"] = g_lyric.artist;
        doc["ageMs"] = (uint32_t)(millis() - g_lyric.recvMs);
        JsonArray arr = doc["l"].to<JsonArray>();
        for (int i = 0; i < g_lyric.count && i < 12; i++) {
            JsonArray pair = arr.add<JsonArray>();
            pair.add(g_lyric.lines[i].ms);
            pair.add(g_lyric.lines[i].s);
        }
    }
    sendJson(doc, 200);
}

// ★ 2026-12-18 PC 拉流歌词：极轻量当前台（只回 3 个字段，不遍历台单）
static void handleRadioCurrent() {
    JsonDocument doc;
    int cur = radioIndex();
    doc["cur"]  = cur;
    doc["name"] = radioName(cur);
    doc["url"]  = radioUrl(cur);
    sendJson(doc, 200);
}

static void drawRadioAiPair(const Theme &th) {
    // ★ 2026-12-23：判据改为 radioAiBlockVisible()（与 drawRadioNewsLines 的
    //   wide 保持同一判据，避免开天窗）。
    //   · 数据过期（PC 停推 / 自取失败）→ 让位给 7 行热搜新闻
    //   · 播放中 + 自取数据            → 让位给 7 行热搜新闻（用户需求）
    //   · 播放中 + PC 推送数据          → 照常显示（基线行为，不改）
    if (!radioAiBlockVisible()) {
        // ★ 2026-12-16（用户定稿）：未收到 PC 推送、或最后一次推送已超过 3 分钟
        //   保鲜期时，这块区域让位给【7 行热搜/新闻】（见 drawRadioNewsLines 的
        //   wide 模式，从 RADIO_AI_TOP 起铺满 7 行），所以这里不再画
        //   「等待 PC 推送用量数据」占位文字（占 4 行太打眼）。
        //   反过来 PC 一推送就切回 3 行 + AI 板块（aiIsFresh() 变 true）。
        return;
    }
    // ★ 2026-12-15 用户定稿（第三轮）：
    //   ① 左右两块各自离屏幕边 2px（左块 x=2，右块右边缘 238）；
    //   ② MINIMAX 第一行「剩余用量」在块内右对齐（名称「MINIMAX」仍靠左）；
    //   ③ MINIMAX 恢复第二行「5H x时x分」（5 小时窗口重置倒计时）；
    //   ④ DEEPSEEK 第一行去掉「余」字，金额「31.44元」在块内右对齐。
    struct Block { int x; int w; const char *name; uint32_t color; const AiProv *p; bool mm; };
    Block bs[2] = {
        { RADIO_AI_LX, RADIO_AI_LW, "MINIMAX", th.accent, &ai.minimax, true },
        { RADIO_AI_RX, RADIO_AI_RW, "DEEPSEEK", th.warn,  &ai.deepseek, false },
    };
    for (int i = 0; i < 2; i++) {
        const Block &b = bs[i];
        const int top = RADIO_AI_TOP;
        fillBitmap(b.x, top, b.w, RADIO_AI_H, th.panel);       // 板块底色（无左侧竖线）
        const int tx = b.x + 2;                                 // 文字左边缘（离块边 2px）
        const int maxW = b.w - 4;                               // 文字可用宽（右侧也留 2px）

        if (b.mm) {
            int p5h = aiPct(b.p->win5h);
            int pWk = aiPct(b.p->winWeek);
            uint32_t c5h = aiColor5h(th, p5h);
            uint32_t cWk = aiColorWeek(th, pWk);
            char r5h[24], rwk[24];
            fmtResetShortCN(b.p->reset5h,  r5h, sizeof(r5h));
            fmtResetShortCN(b.p->resetWeek, rwk, sizeof(rwk));

            // ① "MINIMAX" 靠左，"剩余90%" 在块内右对齐
            int y = top + 4;
            int wName = drawText16Clip(b.name, tx, y, b.color, maxW);
            int wRem = fontW16("剩余");
            int wNum = fontW16(b.p->win5h);
            int wPct = fontW16("%");
            int wTot = wRem + wNum + wPct;
            int rx = tx + maxW - wTot;                 // 右对齐起点
            if (rx < tx + wName + 4) rx = tx + wName + 4;   // 名称不重叠
            int w1 = drawText16Clip("剩余", rx, y, th.sub, maxW);
            int w2 = drawText16Clip(b.p->win5h, rx + w1, y, c5h, maxW - w1);
            drawText16Clip("%", rx + w1 + w2, y, c5h, maxW - w1 - w2);

            // ② "5小时" + 6px 间隙 + "2时23分"（★ 用户要求间隙加大到 6px）
            y = top + 23;      // ★ 行距 20 → 19px
            int wA = drawText16Clip("5小时", tx, y, th.sub, maxW);
            drawText16Clip(r5h, tx + wA + 12, y, b.color, maxW - wA - 12);   // ★ 间隙 6 → 12px

            // ③ 三段："周" / "余71%" / "5天6时"
            //   · 段间间隙 ≥3px，并把剩余空间均分到两段间隙上 → 除左右边距外撑满整个板块
            //   · 重置文案颜色与日期行同色 th.sub
            char segW[16], segP[16];
            snprintf(segW, sizeof(segW), "周");
            snprintf(segP, sizeof(segP), "余%s%%", b.p->winWeek);
            int wW = fontW16(segW), wP = fontW16(segP), wR = fontW16(rwk);
            int gap3 = (maxW - wW - wP - wR) / 2;
            if (gap3 < 3) gap3 = 3;
            y = top + 42;      // ★ 行距 20 → 19px
            int x3 = tx;
            drawText16Clip(segW, x3, y, th.sub, maxW);                 x3 += wW + gap3;
            drawText16Clip(segP, x3, y, cWk, maxW - (x3 - tx));          x3 += wP + gap3;
            drawText16Clip(rwk, x3, y, th.sub, maxW - (x3 - tx));
        } else {
            // ① "DEEPSEEK" 靠左，金额 "31.44元" 在块内右对齐（不带「余」字）
            char bal[32];
            fmtBalanceCN(b.p->balance, bal, sizeof(bal));
            int y = top + 4;
            int wName = drawText16Clip(b.name, tx, y, b.color, maxW);
            int wBal = fontW16(bal);
            int bx = tx + maxW - wBal;                // 右对齐起点
            if (bx < tx + wName + 4) bx = tx + wName + 4;
            drawText16Clip(bal, bx, y, th.text, maxW);

            // ② "今日  0.00 CNY"
            y = top + 23;      // ★ 行距 20 → 19px
            int w2 = drawText16Clip("今日  ", tx, y, th.sub, maxW);   // ★ 与金额间至少一个空格
            drawText16Clip(b.p->today, tx + w2, y, th.text, maxW - w2);

            // ③ "请求 --  Token --"
            y = top + 42;      // ★ 行距 20 → 19px
            int w3 = drawText16Clip("请求 ", tx, y, th.sub, maxW);
            int w4 = drawText16Clip(b.p->requests, tx + w3, y, th.text, maxW - w3);
            int w5 = drawText16Clip("  Token ", tx + w3 + w4, y, th.sub, maxW - w3 - w4);
            drawText16Clip(b.p->tokens, tx + w3 + w4 + w5, y, th.text, maxW - w3 - w4 - w5);
        }
    }
}

// 电台页"结构指纹"：只要它变了，就必须整页重绘；
// 没变就只做局部刷新（省掉 ~260ms 的全屏清除 + 全屏推屏）。
static char sRadioKey[160] = {0};

static void radioLayoutKey(char *dst, int size) {
    RadioInfo ri = radioInfo();
    const char *heal = radioNetHealText();
    snprintf(dst, size, "%d|%d|%s|%u|%d|%u|%d|%s",
             ri.index, (int)ri.state, ri.err, ri.sampleRate, ri.channels,
             ri.bitrateKbps, themeIndex, heal ? heal : "");
}

// 离开电台页时清掉指纹 → 下次进来必然整页重绘
static void lastRadioKeyReset() { sRadioKey[0] = 0; }

// 局部刷新：右栏四行 + 时钟（不清全屏）
static void radioLiveParts() {
    const Theme &th = THEMES[themeIndex];
    RadioInfo ri = radioInfo();
    char buf[80];

    // ① 先用背景色擦掉右栏旧内容（否则旧字会残留）
    fillBitmap(RADIO_RX, RADIO_COL_Y, RADIO_COL_W, RADIO_COL_H, th.bg);
    drawRadioRightColumn(ri, th, buf);

    // ② 时间块（24px 时钟 + 右侧日期/天气两行）
    // ★ 2026-12-15：时钟在 y=151（24px 字框高 24 → 151..175），
    //   右侧两行 y=151 / 169（各 12px 高 → 整体 151..184）。
    //   擦除区必须避开 AI 板块（顶 185），否则会把 AI 面板顶部擦掉。
    fillBitmap(4, 150, 232, 35, th.bg);   // 150..184，正好停在 AI 面板顶 185 之上
    struct tm tmNow; char tb[8];
    if (getLocalTime(&tmNow, 0)) snprintf(tb, sizeof(tb), "%02d:%02d", tmNow.tm_hour, tmNow.tm_min);
    else snprintf(tb, sizeof(tb), "--:--");
    k10.canvas->canvasText(tb, RADIO_TIME_X, RADIO_TIME_Y, th.text,
                           k10.canvas->eCNAndENFont24, 50, false);
    drawRadioSideLines(th);
}

// ★★★ 2026-12-14 播放卡顿修复：把周期性 UI 刷新搬离 core 1 ★★★
//
// 【问题】
//   core 1 上同时跑着：loopTask（优先级 1）+ radio 的 fetch/decode/write
//   音频链路（优先级 5/5/7）。电台页每刷新一帧波形，就要往屏上推 ~25KB~300KB
//   （实测单帧 ~60ms），loopTask 在推屏期间一直占着 core 1 不让出 →
//   音频链路被挤到断粮，实测出现「写音频任务空闲 4.58 秒」→ 播放卡顿。
//
// 【解法】
//   所有周期性 UI 刷新（波形快刷 / 右栏刷新 / 整页重绘）交给一个
//   固定在 core 0 的低优先级任务；core 1 只留音频链路和按键/网络处理。
//   core 0 上的 lwIP（优先级 18~23）随时能抢占 UI 任务（优先级 2），
//   网络传输不受影响。
//
//   画布操作全部经 xUiMutex 串行化（递归互斥量：renderCurrent 可能被嵌套调用）。
//   （xUiMutex 的实际声明已前移到本文件前部，供 aiApplySelfFetch 使用）
static volatile bool     gUiFullRedraw = false;  // 请求整页重绘（core1 置位，core0 执行）
static volatile bool     gUiClockRefresh = false; // 请求刷新大时钟区（core1 置位，core0 执行）
static void renderCurrentLocked();

// ★★★ 2026-12-16：整页重绘一律【异步】交 core0 执行 ★★★
// 【为什么】renderRadio() 的一次整页重绘 = 清屏 + 全屏推屏，实测 ~260ms。
//   而按键处理、HTTP 推送回调、UDP 推送回调【全都在 core1】，
//   radio 的音频链路（fetch/decode/write，prio 5/5/7）同样在 core1。
//   在 core1 上同步做整页重绘 → 音频链路被挤到断粮 ~260ms → 电台明显卡顿。
//   （2026-12-16 用户需求：AI 用量推送到达时，底部布局要从 7 行切回 3 行，
//     这个切换的整页重绘【绝不能影响正在播放的电台】。）
// 【怎么改】调用方只置位 gUiFullRedraw，由 core0 的 uiRadioTask 执行渲染，
//   与 core1 的音频链路物理隔离，播放完全不受影响。
//   代价：重绘有最多 ~40ms 延迟（uiRadioTask 轮询节拍），人眼无感。
static void requestFullRedraw() {
    renderVersion++;
    gUiFullRedraw = true;
}

// ★★★ UI 刷新任务（固定 core 0，优先级 2）★★★
//   职责：电台页的周期性刷新（波形快刷 / 右栏+时钟 / 整页重绘）。
//   为什么必须在 core 0：core 1 是 radio 音频链路（fetch/decode/write，prio 5/5/7）
//   的地盘，UI 推屏是长阻塞操作，放在 core 1 会把音频挤到断粮（实测卡顿 4.58 秒）。
//   core 0 上的 lwIP 优先级 18~23，能随时抢占本任务，网络不受影响。
#define WAVE_REFRESH_MS   150     // 波形刷新节拍（实测单帧 ~65ms，≈6.7fps；UI 在 core0，不抢 core1 的音频链路）
#define UI_COL_REFRESH_MS 500     // 右栏四行 + 时钟刷新节拍

static void uiRadioTask(void *arg) {
    uint32_t lastWave = 0, lastCol = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(40));

        // ⓿ ★ 2026-12-25 状态行双模式推进（页名 30s ↔ 整行鸡汤文 60s）
        //   放在最前面：切页后本轮就把阶段复位成 A（页名），随后的整页重绘
        //   才会画出正确的第一行。
        //   阶段切换只局部重画第一行（擦 y=0..23），不整页重绘 → 对播放零影响。
        rowTick();

        // ① 整页重绘请求（core1 置位 → core0 执行），任何页面都适用
        if (gUiFullRedraw) {
            gUiFullRedraw = false;
            if (xUiMutex) xSemaphoreTake(xUiMutex, portMAX_DELAY);
            renderCurrentLocked();
            if (xUiMutex) xSemaphoreGive(xUiMutex);
            continue;
        }

        // ①-2 首页/AI/状态屏的【大时钟区】局部刷新请求
        //   ★ 2026-12-18：从 loopTask 搬到 core0 的 UI 任务。
        //     原因：原来在 loopTask 里直接 canvas->updateCanvas()，
        //       ① 没有走 xUiMutex → 和 core0 的 UI 任务并发操作画布（LVGL 竞态）；
        //       ② 画布操作是长阻塞（整屏推屏 ~260ms）→ 直接卡住 loopTask，
        //          而 WebServer 的 server.handleClient() 也在 loopTask
        //          → 网页被画布拖死。
        //     现在 core1 只置位，实际绘制交给 core0（和整页重绘同一套路）。
        if (gUiClockRefresh) {
            gUiClockRefresh = false;
            if (xUiMutex) xSemaphoreTake(xUiMutex, portMAX_DELAY);
            refreshClockOnly();
            if (xUiMutex) xSemaphoreGive(xUiMutex);
        }

        // ①-3 AI 推送保鲜期（3 分钟）到期检测
        //   【为什么必须在这里做】AI 板块和底部 7 行新闻区都只在【整页重绘】时绘制
        //   （radioLiveParts 的局部擦除区只到 y=184，不覆盖 AI 面板 185..243）。
        //   所以一旦「新鲜 → 过期」发生，必须主动触发一次整页重绘，
        //   否则屏幕上的 AI 用量会一直挂着，7 行新闻也不会回来。
        //   【为什么放在 core0】整页推屏 ~260ms，必须避开 core1 的电台音频链路；
        //   requestFullRedraw() 只是置位，由本任务自己执行渲染。
        {
            const bool nowFresh = aiIsFresh();
            if (gAiWasFresh && !nowFresh) {
                gAiWasFresh = false;
                Serial.printf("[ai] 保鲜期到期(%lums)，恢复 7 行新闻布局\n", (unsigned long)AI_FRESH_MS);
                requestFullRedraw();
            } else {
                gAiWasFresh = nowFresh;
            }
        }

        // ①-4 ★ 2026-12-23【电台播放状态跃迁 → 整页重绘】
        //   【为什么必须在这里做】
        //     radioAiBlockVisible() 里有一条「播放中 + 自取数据 → 不显示 AI 块」的规则，
        //     它取决于 radioIsRunning()。而 radioLiveParts() 的局部擦除区只到 y=184，
        //     不覆盖 AI 面板（185..243）→ 播放状态一变，必须主动整页重绘，
        //     否则屏幕上会留着「该退没退」的 AI 块（或者「该出没出」的 7 行新闻）。
        //   【覆盖哪些路径】
        //     · 按键 B 播放/停止 → onBLong() 里已有 requestFullRedraw()（本来就会重绘）
        //     · 串口 rplay / rstop / rnext → 这几条路径【没有】requestFullRedraw()
        //     · radio 侧自动切台（radioAutoNextStation）→ 在 radio.cpp 内部，main.cpp 看不到
        //     → 所以在 core0 这里做【状态跃迁检测】，不依赖任何一条触发路径。
        //   【放在 core0】整页推屏 ~260ms，必须避开 core1 的电台音频链路。
        {
            static bool gRadioWasRunning = false;
            const bool nowRunning = radioIsRunning();
            if (gRadioWasRunning != nowRunning) {
                gRadioWasRunning = nowRunning;
                requestFullRedraw();
            }
        }

        // ② 电台页专属的周期性刷新
        if (page != PAGE_RADIO || overlay != OVERLAY_NONE) continue;
        uint32_t now = millis();

        // 右栏四行 + 时钟
        if (now - lastCol >= UI_COL_REFRESH_MS) {
            lastCol = now;
            if (xUiMutex) xSemaphoreTake(xUiMutex, portMAX_DELAY);
            radioLiveParts();
            k10.canvas->updateCanvas();
            if (xUiMutex) xSemaphoreGive(xUiMutex);
        }

        // ★ 2026-12-18 歌词滚屏驱动：整页重绘才跑 lyricTick() 推进当前行。
        //   电台页平时只有局部刷新（局部不覆盖歌词区），歌词会永远停在第一行。
        //   歌词有效时每 2s 触发一次整页重绘（~260ms，在 core0，不碰音频链路）。
        {
            static uint32_t lastLyricScroll = 0;
            if (lyricAllocState() && lyricIsValid() &&
                now - lastLyricScroll >= 2000) {
                lastLyricScroll = now;
                requestFullRedraw();
            }
        }

        // 波形快刷
        if (now - lastWave >= WAVE_REFRESH_MS) {
            lastWave = now;
            uint32_t t0 = esp_timer_get_time();
            if (xUiMutex) xSemaphoreTake(xUiMutex, portMAX_DELAY);
            drawRadioWave();
            k10.canvas->updateCanvas();
            uint32_t t1 = esp_timer_get_time();
            // ★ 空刷新探测：此刻画布没有脏区，再刷一次若仍很慢 → 说明 LVGL 是
            //   全屏刷新（direct 模式）；若 ≈0 → 说明它按脏区推（局部优化有空间）。
            static int probe = 0;
            if ((++probe % 10) == 0) {
                k10.canvas->updateCanvas();
                sWaveIdleUs = esp_timer_get_time() - t1;
            }
            if (xUiMutex) xSemaphoreGive(xUiMutex);
            sWaveFastUs = t1 - t0;
            sWaveFastCnt++;
        }
    }
}

static void renderRadio() {
    const Theme &th = THEMES[themeIndex];
    drawBase("网络电台");
    char buf[80], nm[64];

    RadioInfo ri = radioInfo();

    // ---- 台名 ----
    //   ★ 2026-12-15 用户要求：台标（台名）与标题首行的间隙减小 2px
    //     标题行 "网络电台" 占 y=3..15，台名块原顶 28（间隙 13px）→ 现 26（间隙 11px）
    //   ★ 2026-12-15 用户要求：台标与标题首行的间隙再减 2px（11px → 9px），
    //     台名以下所有元素整体再上移 2px
    fillBitmap(6, 24, 228, 32, th.panel);
    fitText(radioName(ri.index), nm, sizeof(nm), 214, 24, 12);
    k10.canvas->canvasText(nm, 12, 28, th.text, k10.canvas->eCNAndENFont24, 50, false);

    // ---- 状态 / 音频参数（y=64，用户定稿这行不动）----
    // ★ 2026-12-14：网络失效时优先提示「正在修复网络」——
    //   实测 DNS 全挂时所有台都连不上，用户会以为电台坏了，
    //   必须明确告诉他「正在自愈，等一下就好」。
    const char *healTxt = radioNetHealText();
    if (healTxt && healTxt[0]) {
        snprintf(buf, sizeof(buf), "%s", healTxt);
    } else if (ri.state == RADIO_PLAYING) {
        snprintf(buf, sizeof(buf), "%s · %u Hz · %s · %u kbps",
                 radioStateText(), ri.sampleRate,
                 ri.channels == 1 ? "单声道" : "立体声", ri.bitrateKbps);
    } else if (ri.state == RADIO_ERROR || ri.err[0]) {
        snprintf(buf, sizeof(buf), "%s · %s", radioStateText(), ri.err);
    } else {
        snprintf(buf, sizeof(buf), "%s · 共 %d 个电台", radioStateText(), ri.total);
    }
    //   ★ 2026-12-15 用户要求：台标上移 2px 后，下面所有元素整体上移 2px
    k10.canvas->canvasText(buf, 10, 60, (ri.state == RADIO_ERROR) ? th.danger : th.sub,
                           k10.canvas->eCNAndENFont16, 50, false);

    // ---- 左侧：真波形（时域示波器）----
    gWaveDump = true;                     // 整页重绘这条路顺便输出串口波形转储
    drawRadioWave(true);                  // force：首帧就把完整的示波器面板铺好
    gWaveDump = false;

    // ---- 右侧四行（x=162，行距 21px）----
    drawRadioRightColumn(ri, th, buf);

    // ---- 时间（24px，与台名同字号）+ 右侧两行 16px ----
    // ★ 2026-12-15 用户定稿：时间上移到波形图下方靠左，
    //   右边接两行：① 2026年12月15日周二 ② 温度 天气描述 AQI
    {
        struct tm tmNow; char tb[8];
        if (getLocalTime(&tmNow, 0)) snprintf(tb, sizeof(tb), "%02d:%02d", tmNow.tm_hour, tmNow.tm_min);
        else snprintf(tb, sizeof(tb), "--:--");
        k10.canvas->canvasText(tb, RADIO_TIME_X, RADIO_TIME_Y, th.text,
                               k10.canvas->eCNAndENFont24, 50, false);

        // 右侧两行：① 日期 + 农历日 + 星期（右对齐）② 温度 最低/最高 描述 AQI
        drawRadioSideLines(th);
    }

    // ---- 歌词七行区（PC 推送整首歌时）/ 否则 AI 用量 + 热搜新闻 ----
    //   ★ 2026-12-18：歌词复用热搜新闻七行区域，按歌词时间戳本地滚屏。
    if (lyricAllocState() && lyricIsValid()) drawRadioLyrics(th);
    else { drawRadioAiPair(th); drawRadioNewsLines(th); }

    // ---- 按键提示（y=302，12px 单行）----
    //   ★ 2026-12-14：与其他屏一致【12px 单行、最下面、各项间距均等】。
    //   ★ 2026-12-16：把提示行【提前到新闻之前】画。
    //     原来提示行画在新闻之后，虽然 y=302 与新闻区（185..297）不重叠，
    //     但「新闻是最后画的东西」这条原则能保证：新闻永远在最上层，
    //     不会被任何后画元素盖住（用户反馈过「只有热搜，六行空白」）。
    drawRadioHintLine(th.sub, th.bg);

    k10.canvas->updateCanvas();
}

// ===== AI 用量屏 =====
// 上半屏复用首页（标题改为「AI 用量」），下半屏分 MINIMAX / DEEPSEEK / GEMINI 三板块。
// 板块区分方式：板块底色(th.panel) + 左侧色条 + 厂商名用各自配色。
//
// MiniMax 的两个窗口有额度告警色（用户需求）：
//   · 5 小时窗口是「剩余百分比」，剩余越少越告急 → 低于 60% 转黄(警告)，低于 20% 转红(危险)
//   · 周窗口同样是「剩余百分比」，剩余越少越告急 → 低于 40% 转黄(警告)，低于 20% 转红(危险)
//   （接口字段是 current_interval_remaining_percent / current_weekly_remaining_percent，
//    两者都是剩余口径，所以两个窗口统一按「剩余越少越告急」判定）
// 解析失败（"--"）时不着色，按主题默认色显示。
static int aiPct(const char *s) {
    if (!s || !*s) return -1;
    int v = 0; bool any = false;
    for (const char *p = s; *p; p++) {
        if (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); any = true; }
        else if (*p == '%') break;
        else if (any) break;      // 数字后面出现别的字符 → 不是纯百分比
    }
    if (!any) return -1;
    if (v < 0) return -1;
    if (v > 100) v = 100;
    return v;
}

// 5h 窗口：剩余越少越告急（低值告警）
static uint32_t aiColor5h(const Theme &th, int pct) {
    if (pct < 0) return th.text;
    if (pct < 20) return th.danger;   // <20%  → 红
    if (pct < 60) return th.warn;     // <60%  → 黄
    return th.text;
}

// 周窗口：同样是「剩余百分比」，剩余越少越告急（低值告警）
static uint32_t aiColorWeek(const Theme &th, int pct) {
    if (pct < 0) return th.accent;
    if (pct < 20) return th.danger;   // <20% → 红
    if (pct < 40) return th.warn;     // <40% → 黄
    return th.accent;
}

// ★ 2026-12-24 AI 屏新布局：用【用量%】口径配色（用户定稿：越空越安全）
//   用量% = 100 − 剩余%；用量越低越安全。
//   <40% 用主题色（安全） / 40~70% 警告色 / ≥70% 危险色。
static uint32_t aiColorUsage(const Theme &th, int usePct) {
    if (usePct < 0) return th.sub;     // 无数据：中性色
    if (usePct >= 70) return th.danger;
    if (usePct >= 40) return th.warn;
    return th.accent;
}

// ★ 2026-12-24：墙钟 UNIX 秒 → 「hh:mm」的格式化函数已随「自取 hh:mm」那一行一起移除
//   （那行按用户定稿删除 → 不再需要墙钟时间戳，也就不必在 AiState 里存 updatedUnix）。

static void renderAi() {
    const Theme &th = THEMES[themeIndex];
    drawTopHalf("AI 用量");
    if (!aiIsFresh()) {
        // ★ 2026-12-16：保鲜期到期（>3 分钟未收到 PC 推送）同样视为「无有效数据」，
        //   避免屏幕上长期挂着过期的用量数字。
        // ★ 2026-12-22：设备自取的数据用独立保鲜期（AI_SELF_FRESH_MS，6 分钟），
        //   提示语相应区分。
        const char *tip;
        // ★ 2026-12-23：电台正在播放中 → 设备端自取被抑制（见 radioAiBlockVisible），
        //   此时的真实原因是「电台在播，用量数据暂停更新」，
        //   而不是「PC 忘了推送」—— 再显示「请重新推送」会误导用户去折腾 PC。
        if (ai.valid) {
            if (radioIsRunning()) tip = "网络电台正在播放中，用量数据暂停推送";
            else tip = (ai.srcFromSelf) ? "用量数据已过期，正在重新获取"
                                        : "用量数据已过期，请重新推送";
        }
        // ★ 2026-12-22：还没取到数时，按「设备端能不能自取」区分提示语 ——
        //   没配 Key → 让用户去设备网页 /setup 填；
        //   配了 Key → 设备自己在取，等一下即可。
        else if (ai.srcFromSelf || s_aiSelfCapable)
                              tip = "等待设备获取用量数据";
        else                   tip = "未配 API Key，请在设备网页配置";
        drawText16(tip, 6, 172, th.sub);
        drawAHintLine(th.sub, th.bg);
        k10.canvas->updateCanvas();
        return;
    }
    // ================================================================
    // ★ 2026-12-24 AI 屏下半屏新布局（用户定稿）
    //
    //   左 1/2  = MINIMAX：上下两个大环（5h 窗口 / 周窗口）
    //             环心两行：上行「用量」、下行百分比
    //             百分比口径 = 【用量%】= 100 − 剩余%（越空越安全）
    //             配色分档：<40% 主题色 / 40~70% 警告色 / ≥70% 危险色
    //             环右侧：窗口名 + 「剩 + 重置时长」
    //   右 1/2  = 上 DEEPSEEK：厂商名 / 余额（带元）/ 今日 / 请求+Token
    //             下 GEMINI：厂商名 + 「手填额度」/ 余额 / 「网页 /setup 修改」
    //             —— 未填额度也照样把栏目画出来
    //
    //   电台页（PAGE_RADIO）的 AI 块不在本次改动范围内，保持原样。
    // ================================================================
    char line[96];
    // ★ 2026-12-24 用户定稿：MINIMAX 与右侧两板块【各占 1/2】（此前右栏比左栏窄）
    const int L_X = 4,   L_W = 116;     // MINIMAX 栏 x=4..119
    const int R_X = 122, R_W = 114;     // 右栏 x=122..235
    const int TOP = 162;                // 下半屏起点
    const int BAR_W = 3;                // 右栏左侧竖条宽度
    const int BAR_GAP = 6;              // ★ 用户定稿：竖条与行首字之间的间隙
    const int RX = R_X + BAR_W + BAR_GAP;   // 131：右栏文字左边缘
    const int RW = R_X + R_W - 4 - RX;     // 101：右栏文字可用宽
    // 左栏：MINIMAX
    fillBitmap(L_X, TOP, L_W, 132, th.panel);
    fillBitmap(L_X, TOP, 3, 132, th.accent);
    drawText16("MINIMAX", L_X + 8, TOP + 2, th.accent);
    // 右栏：DEEPSEEK（上）/ GEMINI（下）
    fillBitmap(R_X, TOP, R_W, 72, th.panel);
    fillBitmap(R_X, TOP, 3, 72, th.warn);
    fillBitmap(R_X, 236, R_W, 58, th.panel);
    fillBitmap(R_X, 236, 3, 58, midColor(th.accent, th.warn));

    // ---------- 左栏：MINIMAX 两个环 ----------
    // 接口给的是【剩余百分比】，这里翻成【用量百分比】（用户定稿口径）。
    int rem5 = aiPct(ai.minimax.win5h);
    int remW = aiPct(ai.minimax.winWeek);
    int use5 = (rem5 < 0) ? -1 : (100 - rem5);
    int useW = (remW < 0) ? -1 : (100 - remW);
    if (use5 > 100) use5 = 100;
    if (useW > 100) useW = 100;

    char r5h[24], rwk[24];
    fmtResetShortCN(ai.minimax.reset5h,  r5h, sizeof(r5h));
    fmtResetShortCN(ai.minimax.resetWeek, rwk, sizeof(rwk));

    const int RING_CX = L_X + 4 + RING_OUTER;   // 34：环心 x
    const int RING_CY1 = 207, RING_CY2 = 261;   // 两个环心 y
    // ★ 2026-12-24 用户定稿：环右侧标签【两行都左对齐】，起点贴着环右缘（间隙 2px）。
    //   可用宽 58px（= 板块右边界 120 − 左边缘 62），
    //   最坏值「剩2时11分」「剩4天23时」= 57px → 「分」字仍然顶到板块右边界。
    const int LAB_MIN_X = RING_CX + RING_OUTER + 2;  // 62：标签左边缘
    const int LAB_AVAIL  = (L_X + L_W) - LAB_MIN_X;   // 58：标签可用宽

    const char *ringName[2] = {"5h窗口", "周窗口"};
    const char *ringReset[2] = {r5h, rwk};
    const int   ringUse[2]  = {use5, useW};
    const int   ringCY[2]   = {RING_CY1, RING_CY2};
    for (int i = 0; i < 2; i++) {
        int cy = ringCY[i];
        uint32_t arc = aiColorUsage(th, ringUse[i]);
        uint32_t track = midColor(th.panel, th.sub);   // 轨道：比底色亮一档
        drawRingGauge(RING_CX, cy, ringUse[i], arc, track, th.panel);
        // 环心两行：上行「用量」、下行百分比（两行 16px 库字体）
        //   ★ 2026-12-24 用户定稿：两行间距 12px，整组居中在环心。
        //     ★ 后续修正：实机看下来整组偏上 1px → 整体下移 1px：
        //       用量    y = cy-13（字框 cy-13..cy-2）
        //       百分比  y = cy-1 （字框 cy-1..cy+12）
        //     两字框合起来的中点 = cy → 正好落在环心。
        int wl = fontW16("用量");
        drawText16("用量", RING_CX - wl / 2, cy - 13, th.sub);
        char val[12];
        if (ringUse[i] < 0) snprintf(val, sizeof(val), "--");
        else                snprintf(val, sizeof(val), "%d%%", ringUse[i]);
        int wv = fontW16(val);
        drawText16(val, RING_CX - wv / 2, cy - 1, arc);
        // 环右侧：窗口名 + 剩余时长（★ 两行都左对齐，起点贴环右缘）
        drawText16Clip(ringName[i], LAB_MIN_X, cy - 18, th.sub, LAB_AVAIL);
        snprintf(line, sizeof(line), "剩%s", ringReset[i]);
        drawText16Clip(line, LAB_MIN_X, cy, th.text, LAB_AVAIL);
    }

    // ---------- 右栏上：DEEPSEEK ----------
    // ★ 2026-12-24 用户定稿：余额独占第二行并带「元」；原来的「自取 hh:mm」行去掉
    //   （那行要额外存墙钟时间戳，且和「今日/请求」相比信息价值低 → 整行删除）。
    //   腾出的高度给 GEMINI 多放一行「去哪填」的指引。
    char bal[32], tod[32];
    fmtBalanceCN(ai.deepseek.balance, bal, sizeof(bal));   // "31.44元"（单位已中文化）
    if (ai.deepseek.today[0]) fmtBalanceCN(ai.deepseek.today, tod, sizeof(tod));
    else                      snprintf(tod, sizeof(tod), "--");
    // ① 标题行：只有厂商名
    int y = TOP + 2;
    drawText16Clip("DEEPSEEK", RX, y, th.warn, RW);
    // ② 余额（带单位）
    y = TOP + 20;
    snprintf(line, sizeof(line), "余额 %s", bal);
    drawText16Clip(line, RX, y, th.text, RW);
    // ③ 今日消费
    y = TOP + 37;
    snprintf(line, sizeof(line), "今日 %s", tod);
    drawText16Clip(line, RX, y, th.sub, RW);
    // ④ 请求次数 + Token
    y = TOP + 54;
    snprintf(line, sizeof(line), "请求 %s Token %s",
             ai.deepseek.requests, ai.deepseek.tokens);
    drawText16Clip(line, RX, y, th.sub, RW);

    // ---------- 右栏下：GEMINI ----------
    // ★ 未填额度也要把栏目画出来（用户定稿）：Gemini 没有远程查询接口，
    //   额度靠设备网页手填；空栏比「显示 --」更能说明「这一栏还没配」。
    y = 238;
    uint32_t gcol = midColor(th.accent, th.warn);
    int wg = drawText16Clip("GEMINI", RX, y, gcol, RW);
    int wh = fontW16("手填额度");
    int hx = RX + RW - wh;
    if (hx < RX + wg + 4) hx = RX + wg + 4;
    drawText16Clip("手填额度", hx, y, th.sub, RX + RW - hx);
    // 余额
    y = 256;
    char gbal[32];
    if (ai.gemini.balance[0]) fmtBalanceCN(ai.gemini.balance, gbal, sizeof(gbal));
    else                      snprintf(gbal, sizeof(gbal), "--");
    snprintf(line, sizeof(line), "余额 %s", gbal);
    drawText16Clip(line, RX, y, th.text, RW);
    // PC 推来了 Gemini 的请求/Token 就显示明细，否则给出「去哪填」的指引
    y = 274;
    if (ai.gemini.requests[0] && strcmp(ai.gemini.requests, "--") != 0) {
        snprintf(line, sizeof(line), "请求 %s Token %s",
                 ai.gemini.requests, ai.gemini.tokens);
    } else {
        snprintf(line, sizeof(line), "网页 /setup 修改");
    }
    drawText16Clip(line, RX, y, th.sub, RW);

    drawAHintLine(th.sub, th.bg);
    k10.canvas->updateCanvas();
}

// 一行 n 段文字均分：段间距相等，整行居中；放不下时先压缩间距，
// 仍放不下则从最前面的一段开始裁剪（保护最后一段，通常是最需要看清的模型名）。
// maxGap>0 时限制最大间距（超出部分留白在右侧，不做居中拉伸）。
static void drawEvenRow(const char *const *segs, int n, int y, uint32_t fg, int maxGap = 0) {
    const int L = 10, R = SCREEN_W - 8;
    int w[4], sum = 0;
    for (int i = 0; i < n; i++) { w[i] = fontW16(segs[i]); sum += w[i]; }
    int avail = R - L;
    int gap = (avail - sum) / (n - 1);
    if (gap < 0) gap = 0;                    // 先把间距压到 0
    if (maxGap > 0 && gap > maxGap) gap = maxGap;
    if (sum + gap * (n - 1) > avail) {       // 仍放不下：先裁前面的段，保住最后一段
        int over = sum + gap * (n - 1) - avail;
        for (int i = 0; i < n - 1 && over > 0; i++) {
            int cut = over; if (cut > w[i]) cut = w[i];
            w[i] -= cut; over -= cut;
        }
        if (over > 0) {                      // 前面的段裁完还不够，才动最后一段
            int cut = over; if (cut > w[n - 1]) cut = w[n - 1];
            w[n - 1] -= cut; over -= cut;
        }
        sum = 0; for (int i = 0; i < n; i++) sum += w[i];
        gap = 0;
    }
    if (!gLayoutDbg) Serial.printf("[layout evenRow n=%d] sum=%d gap=%d avail=%d w=%d/%d\n",
                                   n, sum, gap, avail, w[0], n > 1 ? w[1] : 0);
    int slack = avail - sum - gap * (n - 1);
    int x = L + (maxGap > 0 ? 0 : slack / 2);   // 限距模式：整体靠左，不居中拉伸
    for (int i = 0; i < n; i++) {
        drawText16Clip(segs[i], x, y, fg, w[i]);
        x += w[i] + gap;
    }
}

// Token 数值缩写：48200 → 48k，1200 → 1.2k，避免长数字把整行撑破
static void fmtTokens(char *out, int n, int v) {
    if (v >= 1000000)      snprintf(out, n, "%.1fM", v / 1000000.0);
    else if (v >= 10000)   snprintf(out, n, "%dk", v / 1000);
    else if (v >= 1000)    snprintf(out, n, "%.1fk", v / 1000.0);
    else                   snprintf(out, n, "%d", v);
}

// ===== Hermes / WorkBuddy 屏 =====
// 上半屏复用首页（标题改为「Hermes/WorkBuddy」），下半屏两块状态。
// 板块区分：底色(th.panel) + 左侧色条 + 标题各自配色（同 AI 用量屏风格）。
static void renderStatus() {
    const Theme &th = THEMES[themeIndex];
    drawTopHalf("Hermes/WorkBuddy");
    char line[96];
    {   // HERMES 板块：标题 + 模型（右对齐，模型名已简化如 m3.1）+ 统计
        // 行距 18px（比默认 16px 宽 2px），板块高度随之收紧到刚好容纳第三行
        int top = 162, hgt = 58;
        fillBitmap(4, top, 232, hgt, th.panel);
        fillBitmap(4, top, 3, hgt, th.accent);
        drawText16("HERMES", 12, top+3, th.accent);
        snprintf(line,sizeof(line),"模型 %s", hermes.model.c_str());
        int w = fontW16(line);
        drawText16(line, SCREEN_W-10-w, top+3, th.sub);   // 与下面「会话 消息」同色
        snprintf(line,sizeof(line),"会话 %d  消息 %d", hermes.sessions, hermes.tokens);
        drawText16(line, 12, top+21, th.sub);
        // 第三行：连续天数 + CLI 会话数 + 库大小（缺项自动省略）
        char extra[64]; extra[0]=0;
        if (hermes.cliSessions>0) snprintf(extra,sizeof(extra),"  CLI %d", hermes.cliSessions);
        if (hermes.dbMb>0) snprintf(extra+strlen(extra),sizeof(extra)-strlen(extra),
                                    "  库 %.0fMB", hermes.dbMb);
        snprintf(line,sizeof(line),"连续 %d 天%s", hermes.streak, extra);
        drawText16(line, 12, top+39, th.sub);
    }
    {   // WORKBUDDY 板块：标题行 + 任务行 + 两行三要素均分
        int top = 224, hgt = 72;
        fillBitmap(4, top, 232, hgt, th.panel);
        fillBitmap(4, top, 3, hgt, th.warn);
        drawText16("WORKBUDDY", 12, top+3, th.warn);
        snprintf(line,sizeof(line),"%s %s", wb.online?"在线":"离线", wb.state.c_str());
        int w = fontW16(line);
        drawText16(line, SCREEN_W-10-w, top+3, th.text);
        // Row 2: 任务名独占整行
        snprintf(line,sizeof(line),"任务 %s", wb.task.c_str());
        drawText16Clip(line, 12, top+20, th.sub, SCREEN_W-16);
        // Row 3: 待办 / 进行 / 完成 / 会话 四要素均分
        // 缓冲区必须够长：中文 3 字节/字，「模型 MiniMax M2.7」需 19 字节，
        // 用 16 字节会把模型名截成「模型 MiniMax」。
        char c1[40], c2[40], c3[40], c4[40];
        snprintf(c1,sizeof(c1),"待办 %d", wb.todo);
        snprintf(c2,sizeof(c2),"进行 %d", wb.doing);
        snprintf(c3,sizeof(c3),"完成 %d", wb.done);
        snprintf(c4,sizeof(c4),"会话 %d", wb.sessions);
        const char *row3[4] = {c1, c2, c3, c4};
        drawEvenRow(row3, 4, top+37, th.sub);
        // Row 4: Token 位置不变（贴左 x=10）；模型右对齐到板块右缘（与标题行右缘一致）
        char tk[16];
        fmtTokens(tk,sizeof(tk), wb.tokens);
        snprintf(c1,sizeof(c1),"Token %s", tk);
        snprintf(c2,sizeof(c2),"模型 %s", wb.model.c_str());
        const int RIGHT = SCREEN_W - 10;            // 230，板块右缘
        int wt = fontW16(c1), wm = fontW16(c2);
        int room = RIGHT - 10 - wt - 6;             // 模型可用宽度（先给 Token 留出位置）
        if (room < 24) room = 24;
        if (wm > room) wm = room;                   // 模型名过长则裁剪，保证不越屏
        int mx = RIGHT - wm;
        drawText16Clip(c1, 10, top+53, th.sub, wt);
        drawText16Clip(c2, mx, top+53, th.sub, wm);
        {   // 布局自检：模型名变化时打印一次，确认 Token 贴左 / 模型右对齐后的实际坐标
            static char lastModel[48] = "";
            if (strcmp(lastModel, wb.model.c_str()) != 0) {
                snprintf(lastModel, sizeof(lastModel), "%s", wb.model.c_str());
                Serial.printf("[layout wbRow4] token x=10 w=%d end=%d | model '%s' x=%d w=%d end=%d (right=%d)\n",
                              wt, 10+wt, wb.model.c_str(), mx, wm, mx+wm, RIGHT);
            }
        }
    }
    drawAHintLine(th.sub, th.bg);
    k10.canvas->updateCanvas();
}

static void renderOverlayMem() {
    const Theme &th=THEMES[themeIndex]; drawBase("系统诊断"); char buf[64];
    snprintf(buf,sizeof(buf),"free heap %u",(unsigned)ESP.getFreeHeap());
    k10.canvas->canvasText(buf,10,48,th.text,k10.canvas->eCNAndENFont16,30,false);
    snprintf(buf,sizeof(buf),"free sram %u",(unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    k10.canvas->canvasText(buf,10,72,th.text,k10.canvas->eCNAndENFont16,30,false);
    k10.canvas->canvasText("60 秒后自动返回",10,286,th.sub,k10.canvas->eCNAndENFont16,30,false);
    k10.canvas->updateCanvas();
}

static void renderOverlaySensor() {
    const Theme &th=THEMES[themeIndex]; drawBase("传感器 / 电机"); char buf[72];
    snprintf(buf,sizeof(buf),"P2 人体    %d",digital_read(eP2)); k10.canvas->canvasText(buf,10,36,th.text,k10.canvas->eCNAndENFont16,30,false);
    snprintf(buf,sizeof(buf),"P3 气体    %d",digital_read(eP3)); k10.canvas->canvasText(buf,10,60,th.text,k10.canvas->eCNAndENFont16,30,false);
    snprintf(buf,sizeof(buf),"P4 气体    %d",digital_read(eP4)); k10.canvas->canvasText(buf,10,84,th.text,k10.canvas->eCNAndENFont16,30,false);
    snprintf(buf,sizeof(buf),"P6 气体    %d",digital_read(eP6)); k10.canvas->canvasText(buf,10,108,th.text,k10.canvas->eCNAndENFont16,30,false);
    snprintf(buf,sizeof(buf),"P10 气体   %d",digital_read(eP10)); k10.canvas->canvasText(buf,10,132,th.text,k10.canvas->eCNAndENFont16,30,false);
    snprintf(buf,sizeof(buf),"P13 气体   %d (原P12)",digital_read(eP13)); k10.canvas->canvasText(buf,10,156,th.text,k10.canvas->eCNAndENFont16,30,false);
    snprintf(buf,sizeof(buf),"P14 气体   %d",digital_read(eP14)); k10.canvas->canvasText(buf,10,180,th.text,k10.canvas->eCNAndENFont16,30,false);
    snprintf(buf,sizeof(buf),"P15 气体   %d",digital_read(eP15)); k10.canvas->canvasText(buf,10,204,th.text,k10.canvas->eCNAndENFont16,30,false);
    snprintf(buf,sizeof(buf),"P8/P9 电机 %d,%d",digital_read(eP8),digital_read(eP9)); k10.canvas->canvasText(buf,10,228,th.text,k10.canvas->eCNAndENFont16,30,false);
    k10.canvas->canvasText("P12与I2S冲突 P11/P5被按键占用",10,252,th.sub,k10.canvas->eCNAndENFont16,30,false);
    k10.canvas->canvasText("60 秒后自动返回",10,286,th.sub,k10.canvas->eCNAndENFont16,30,false);
    drawOverlayHintLine(th.sub, th.bg);
    k10.canvas->updateCanvas();
}

// ===== 光照读取（自实现，绕开库 readALS 的除零缺陷）=====
// 背景：UNIHIKER_K10::readALS() 内部 _als_ch1/(_als_ch0+_als_ch1) 在全黑时
// 分母为 0 → 除零异常（EXCVADDR=0x0）→ panic 重启（暗环境按 B 必崩）。
// 这里自己读 LTR303ALS（I2C 0x29，寄存器 0x88 起 4 字节），全程除零保护。
#define LTR303_ADDR   0x29
#define LTR303_REG_CH1 0x88
static uint16_t readLuxSafe() {
    uint8_t buf[4] = {0,0,0,0};
    Wire.beginTransmission(LTR303_ADDR);
    Wire.write((uint8_t)LTR303_REG_CH1);
    if (Wire.endTransmission() != 0) return 0;          // 器件不应答
    if (Wire.requestFrom((uint8_t)LTR303_ADDR, (uint8_t)4) != 4) return 0;
    for (uint8_t i = 0; i < 4; i++) buf[i] = (uint8_t)Wire.read();
    uint16_t ch1 = (uint16_t)((buf[1] << 8) | buf[0]);
    uint16_t ch0 = (uint16_t)((buf[3] << 8) | buf[2]);
    uint32_t sum = (uint32_t)ch0 + (uint32_t)ch1;
    if (sum == 0) return 0;                              // 全黑：除零保护
    float ratio = (float)ch1 / (float)sum;
    float als;
    if (ratio < 0.45f)      als = 1.7743f * ch0 + 1.1059f * ch1;
    else if (ratio < 0.64f) als = 4.2785f * ch0 - 1.9548f * ch1;
    else if (ratio < 0.85f) als = 0.5926f * ch0 + 0.1185f * ch1;
    else                    als = 0.0f;
    if (als < 0.0f) als = 0.0f;
    return (uint16_t)als;
}

// ============================================================================
// ★ 2026-12-18 运行事件环形缓冲（B 键第 4 屏「运行状态」用）
//
//   目的：让用户在设备上就能看到"最近发生了什么"，不用连串口看日志。
//   存最近 8 条中文短消息 + 发生时刻（时:分）。
//
//   【为什么用环形缓冲而不是全量日志】
//     全量日志要占几百字节内存，且要动态分配；
//     这里固定 8×28 字节 = 224 字节静态区，且永远只显示最近的几条。
//
//   【线程安全】
//     statusLog() 可能被 loopTask（按键）、netTask（网络自愈）同时调用。
//     写法上先填内容、最后才推进 head（单字节赋值在 ESP32 上是原子的），
//     读者只会读到"完整的一条"或"正在写的一条"（最坏显示半截，不崩溃）。
// ============================================================================
#define EVT_LOG_MAX   8
#define EVT_TEXT_LEN  24
struct EvtItem { uint16_t hh, mm; char text[EVT_TEXT_LEN]; };
static EvtItem s_evt[EVT_LOG_MAX];
static volatile uint8_t s_evtHead = 0;    // 下一个写入位置
static volatile uint8_t s_evtCount = 0;   // 已写入条数（≤ EVT_LOG_MAX）
static volatile bool     g_evtAddrChanged = false;  // 最近出现过"地址变更"（第 4 屏给建议用）

// 记一条运行事件（中文短句，建议 ≤ 8 个汉字）
static void statusLog(const char *msg) {
    if (!msg || !msg[0]) return;
    uint8_t slot = s_evtHead;
    time_t now = time(nullptr);
    struct tm tmL; localtime_r(&now, &tmL);
    s_evt[slot].hh = (uint16_t)tmL.tm_hour;
    s_evt[slot].mm = (uint16_t)tmL.tm_min;
    strncpy(s_evt[slot].text, msg, EVT_TEXT_LEN - 1);
    s_evt[slot].text[EVT_TEXT_LEN - 1] = 0;
    s_evtHead = (uint8_t)((slot + 1) % EVT_LOG_MAX);   // 最后推进 → 读者不会读到半条
    if (s_evtCount < EVT_LOG_MAX) s_evtCount++;
    if (strstr(msg, "地址已变更")) g_evtAddrChanged = true;
}

// 取第 n 条（n=0 是最新的一条）
static const EvtItem *statusLogGet(int n) {
    if (n < 0 || n >= (int)s_evtCount) return nullptr;
    uint8_t idx = (uint8_t)((s_evtHead + EVT_LOG_MAX - 1 - n) % EVT_LOG_MAX);
    return &s_evt[idx];
}

// 单击 B：环境传感器（左：温湿度光照 / 右：丰富内存信息，复刻之前项目 t_info）
static void renderOverlayEnv() {
    // 「环境及说明」：上半区放传感器信息（紧凑两栏），下半区放「别人怎么用」的一屏说明。
    // 目的：拿到设备的人不用看文档，按 B 就能在机器上看到怎么用。
    const Theme &th=THEMES[themeIndex]; drawBase("环境及说明"); char buf[96];
    float t=NAN, rh=NAN;
    if (aht20.startMeasurementReady(true)) { t=aht20.getTemperature_C(); rh=aht20.getHumidity_RH(); }
    uint16_t lux = readLuxSafe();
    uint32_t dim = midColor(th.text,th.sub);

    // ===== 上半区：传感器信息（紧凑，行距 20）=====
    // 左栏 x=10：温度 / 湿度 / 光照 / 芯片型号
    // 右栏 x=130：内存全景（剩余/总量、最大连续块、历史峰值占用）
    //   ★ 2026-12-18 用户要求：去掉「核心 2x240M」（对用户没意义），
    //     改成「当前剩余 / 总可用」这种看得懂的写法，并多给几项内存数据。
    const int LX=10, RX=130;
    const int S0=32, S1=52, S2=72, S3=92;
    if (isnan(t)||isinf(t)) snprintf(buf,sizeof(buf),"温度  --");
    else snprintf(buf,sizeof(buf),"温度  %.1fC",t);
    drawText16(buf,LX,S0,th.text);
    if (isnan(rh)||isinf(rh)) snprintf(buf,sizeof(buf),"湿度  --");
    else snprintf(buf,sizeof(buf),"湿度  %.1f%%",rh);   // 顺手修：原来是 %.1f%（% 未转义）
    drawText16(buf,LX,S1,th.text);
    snprintf(buf,sizeof(buf),"光照  %u",(unsigned)lux);
    drawText16(buf,LX,S2,dim);
    snprintf(buf,sizeof(buf),"芯片  %s",ESP.getChipModel());
    drawText16Clip(buf,LX,S3,dim,SCREEN_W-LX-8);

    // ① 内部堆：当前剩余 / 总可用
    //    （ESP.getHeapSize() 是内部堆总量，比标称 SRAM 更贴近"实际能拿来用的"）
    snprintf(buf,sizeof(buf),"内存  %u/%uKB",
             (unsigned)(ESP.getFreeHeap()/1024),
             (unsigned)(ESP.getHeapSize()/1024));
    drawText16Clip(buf,RX,S0,th.text,SCREEN_W-RX-8);
    // ② PSRAM：剩余 / 总量（外接内存，电台解码缓冲主要用它）
    snprintf(buf,sizeof(buf),"PSRAM %u/%uMB",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)/1048576),
             (unsigned)(ESP.getPsramSize()/1048576));
    drawText16Clip(buf,RX,S1,dim,SCREEN_W-RX-8);
    // ③ 最大连续可用块：内存碎片化时它会远小于剩余总量，
    //    真正决定"还能不能再分配一块大缓冲"
    snprintf(buf,sizeof(buf),"大块  %uKB",
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)/1024));
    drawText16Clip(buf,RX,S2,dim,SCREEN_W-RX-8);
    // ④ 历史最低剩余 = 迄今最省用的一次剩余量 → 反映"峰值占用"
    snprintf(buf,sizeof(buf),"峰值  %uKB",
             (unsigned)(esp_get_minimum_free_heap_size()/1024));
    drawText16Clip(buf,RX,S3,dim,SCREEN_W-RX-8);

    // 分隔线
    fillBitmap(10,110,SCREEN_W-20,1,dim);

    // ===== 下半区：使用说明（一屏写完）=====
    // 行距 18px：说明块共 5 行 + 底部 3 行配置入口 + 1 行返回提示，
    // 18*8 = 144px，从 138 起正好落到 282（+16 字高 = 298，不碰底部提示行 302）。
    drawText16("【怎么用】",10,118,th.accent);
    const char *lines[] = {
        "1 长按A+B 进配网页填WiFi",
        "2 浏览器开 k10.local 填Key",
        "3 PC双击 K10PushQuoteAI.exe",
        "4 IP变了不用管 会自动重找",
        "5 网页填一次就够 不用重复",
    };
    for (int i=0;i<5;i++) drawText16(lines[i],10,138+i*18,dim);

    // 底部：三个配置入口 + 能配什么 + 推送端口
    // （原来只写「k10.local / PC推送 80端口」，接手的人看不出是干什么用的，
    //   现在把 192.168.4.1 / k10.local / 设备IP/setup 三个地址和用途都写清）
    uint32_t faint = midColor(th.text,th.sub);
    drawText16("192.168.4.1  http://k10.local/",10,228,faint);
    drawText16("http://设备IP/setup",10,246,faint);
    drawText16("可配WiFi/PC IP/API Key  PC推送80端口",10,264,faint);
    drawText16("60 秒后自动返回",10,282,faint);

    drawOverlayHintLine(th.sub, th.bg);
    k10.canvas->updateCanvas();
}

// ★ 底部提示行的【排版】自检（开机跑一次，不依赖按键）
//   注意：不能拿"带空格的整行"去测宽度 —— 实际排版时各项之间插的是像素间距，
//   不是空格字符，测出来的数会偏大（实测偏大 30px）→ 误报"超宽"。
//   这里按真实排版算：文字总宽 + 段间间距×段数，必须 ≤ 屏宽。
static void checkHintLineWidth() {
    char vol[8]; snprintf(vol,sizeof(vol),"%u%%",(unsigned)sVolume);
    const char *home[6]  = {"A切换","B说明","长A主题","长B播放","双AB音量",vol};
    const char *ovl[5]   = {"B切换","长A主题","长B播放","双AB音量",vol};
    const char *radio[6] = {"A切换","B播放","长AB切台","三AB管理","双AB音量",vol};
    struct { const char *tag; const char *const *m; int n; } rows[3] = {
        {"首页/AI/状态", home, 6},
        {"浮层四屏",     ovl,  5},
        {"电台页",       radio,6},
    };
    for (int r = 0; r < 3; r++) {
        int sum = 0, w[8];
        for (int i = 0; i < rows[r].n; i++) { w[i] = hintStrW(rows[r].m[i]); sum += w[i]; }
        int gap = (SCREEN_W - sum) / (rows[r].n - 1);
        if (gap < 0) gap = 0;
        int total = sum + gap * (rows[r].n - 1);
        Serial.printf("[hintw] %-12s 文字 %3dpx + 间距 %dpx×%d = %3dpx / 屏宽 %d%s\n",
                      rows[r].tag, sum, gap, rows[r].n - 1, total, SCREEN_W,
                      total <= SCREEN_W ? "" : "  ★ 超宽！");
    }
}

// 环境屏字宽自检：开机就跑一次，不依赖按键（放在 setup 里调用）
static void checkEnvScreenWidth() {
    const char *probe[] = {
        "温度  --", "湿度  --", "光照  0", "芯片  ESP32-S3",
        "内存  19/96KB", "PSRAM 7/8MB", "大块  45KB", "峰值  12KB",
        // 底部提示行的排版宽度由 checkHintLineWidth() 专门报告（这里不重复测）
        "【怎么用】",
        "1 长按A+B 进配网页填WiFi",
        "2 浏览器开 k10.local 填Key",
        "3 PC双击 K10PushQuoteAI.exe",
        "4 IP变了不用管 会自动重找",
        "5 网页填一次就够 不用重复",
        "192.168.4.1  http://k10.local/",
        "http://设备IP/setup",
        "可配WiFi/PC IP/API Key  PC推送80端口",
        "60 秒后自动返回",
    };
    for (unsigned i=0;i<sizeof(probe)/sizeof(probe[0]);i++)
        Serial.printf("[envw] '%s' = %dpx%s\n", probe[i], fontW16(probe[i]),
                      fontW16(probe[i]) > 230 ? "  << TOO WIDE" : "");
}

static void renderOverlayNet() {
    const Theme &th=THEMES[themeIndex]; drawBase("网络信息"); char buf[80];
    bool conn = (WiFi.status()==WL_CONNECTED);
    snprintf(buf,sizeof(buf),"状态  %s",conn?"已连接":"未连接");
    k10.canvas->canvasText(buf,10,44,conn?th.accent:th.sub,k10.canvas->eCNAndENFont16,30,false);
    snprintf(buf,sizeof(buf),"SSID  %s",conn?WiFi.SSID().c_str():"--");
    k10.canvas->canvasText(buf,10,68,th.text,k10.canvas->eCNAndENFont16,30,false);
    snprintf(buf,sizeof(buf),"IP  %s",conn?WiFi.localIP().toString().c_str():"--");
    k10.canvas->canvasText(buf,10,92,th.text,k10.canvas->eCNAndENFont16,30,false);
    snprintf(buf,sizeof(buf),"RSSI %d dBm",conn?WiFi.RSSI():0);
    k10.canvas->canvasText(buf,10,116,th.text,k10.canvas->eCNAndENFont16,30,false);
    unsigned long sec=millis()/1000;
    snprintf(buf,sizeof(buf),"运行  %lum%02lus",(unsigned long)(sec/60),(unsigned long)(sec%60));
    k10.canvas->canvasText(buf,10,140,th.sub,k10.canvas->eCNAndENFont16,30,false);
    snprintf(buf,sizeof(buf),"空闲内存 %uKB",(unsigned)(ESP.getFreeHeap()/1024));
    k10.canvas->canvasText(buf,10,164,th.sub,k10.canvas->eCNAndENFont16,30,false);
    k10.canvas->canvasText("PC 推送本机 80 端口",10,196,th.sub,k10.canvas->eCNAndENFont16,30,false);
    k10.canvas->canvasText("/api/hermes /api/workbuddy",10,220,th.sub,k10.canvas->eCNAndENFont16,30,false);
    k10.canvas->canvasText("/api/ai /api/quote /api/health",10,244,th.sub,k10.canvas->eCNAndENFont16,30,false);
    k10.canvas->canvasText("60 秒后自动返回",10,286,th.sub,k10.canvas->eCNAndENFont16,30,false);
    drawOverlayHintLine(th.sub, th.bg);
    k10.canvas->updateCanvas();
}

// ★ 2026-12-18 B 键第 4 屏：「运行状态 / 故障诊断」
//
//   【设计目的】用户明确要求：不开电脑、不连串口，也能判断设备出了什么故障。
//   所以这一屏不是"参数罗列"，而是按【结论 → 定位 → 建议】三段来写：
//     ① 结论行：一句话说清现在有没有问题（正常=绿色，异常=橙色，最醒目）
//     ② 定位行：出问题时最需要的 5 个信息（时间/网络/地址/电台/内存）
//     ③ 最近事件：出问题时回溯"刚刚发生了什么"
//     ④ 建议行：告诉用户下一步该做什么（能照着做，不用问人）
//
//   【文案一律中文】
//     屏幕上不给用户看任何英文状态串：电台状态直接按状态码映射成中文，
//     不依赖底层返回的字符串（底层哪天改成英文，屏上也不会露出来）。
//     只有 IP 地址和 KB/MB/dBm 这类无法翻译的量词保留原样。
static const char *radioStateCn(uint8_t st, bool running, bool fetching) {
    switch (st) {
        // ★ 2026-12-23：IDLE 不再等于「一定没在下载」——
        //   radioStop() 只给拉流任务发【作废信号】，并不等它退出，
        //   停止后可能还有最多十几秒的下载收尾（DNS/TLS/connect 不可中断）。
        //   与 radioStateText()（串口 `radio` 命令用）保持同一套口径，
        //   避免同一台设备两处显示不一致。
        case RADIO_IDLE:
            if (running)  return "播放中";
            if (fetching) return "停止中";
            return "已停止";
        case RADIO_CONNECTING:return "连接中";
        case RADIO_BUFFERING: return "缓冲中";
        case RADIO_PLAYING:   return "播放中";
        case RADIO_STALLED:   return "断流重连";
        default:               return "出错";
    }
}
static void renderOverlayStatus() {
    const Theme &th=THEMES[themeIndex]; drawBase("运行状态"); char buf[128];
    uint32_t dim = midColor(th.text,th.sub);
    bool  conn = (WiFi.status()==WL_CONNECTED);
    const char *heal = radioNetHealText();
    RadioInfo ri = radioInfo();

    // ── ① 结论行 ──
    const char *statusTxt = "一切正常";
    uint32_t    statusCol = th.accent;
    const char *advice = "";
    if (!conn) {
        statusTxt = "网络断开"; statusCol = th.warn;
        advice = "检查路由器；长按A+B 可重新配网";
    } else if (heal && heal[0]) {
        statusTxt = "正在修复网络"; statusCol = th.warn;
        advice = "自愈中，请稍候";
    } else if (ri.state == RADIO_ERROR) {
        statusTxt = "电台出错"; statusCol = th.warn;
        advice = "切一台别的电台试试";
    } else if (ESP.getFreeHeap() < 12000) {
        statusTxt = "内存紧张"; statusCol = th.warn;
        advice = "重启一次可释放内存";
    } else if (g_evtAddrChanged) {
        advice = "地址已变更，请用上面新地址";
    }
    snprintf(buf,sizeof(buf),"状态  %s", statusTxt);
    drawText16(buf,10,36,statusCol);

    // ── ② 定位行 ──
    uint32_t sec = millis()/1000;
    snprintf(buf,sizeof(buf),"运行  %lu天%lu时%lu分",
             (unsigned long)(sec/86400), (unsigned long)((sec%86400)/3600),
             (unsigned long)((sec%3600)/60));
    drawText16(buf,10,58,th.text);

    snprintf(buf,sizeof(buf),"网络  %s %ddBm",
             conn?"已连接":"未连接", conn?(int)WiFi.RSSI():0);
    drawText16(buf,10,80,conn?th.text:th.warn);

    // 地址：网页打不开时，这一行就是用户最需要的东西（该用哪个 IP 去访问）
    snprintf(buf,sizeof(buf),"地址  %s",
             conn?WiFi.localIP().toString().c_str():"（无）");
    drawText16Clip(buf,10,102,th.text,SCREEN_W-20);

    const char *nm = radioName(ri.index);
    snprintf(buf,sizeof(buf),"电台  %s · %s", nm?nm:"--",
             radioStateCn(ri.state, radioIsRunning(), ri.fetching));
    drawText16Clip(buf,10,124,th.text,SCREEN_W-20);

    snprintf(buf,sizeof(buf),"内存  %u/%uKB",
             (unsigned)(ESP.getFreeHeap()/1024),
             (unsigned)(ESP.getHeapSize()/1024));
    drawText16(buf,10,146,dim);

    // ── 分隔线 ──
    fillBitmap(10,166,SCREEN_W-20,1,dim);

    // ── ③ 最近事件 ──
    drawText16("【最近事件】",10,174,th.accent);
    for (int i=0;i<3;i++) {
        const EvtItem *e = statusLogGet(i);
        if (!e) break;
        if (e->hh || e->mm) snprintf(buf,sizeof(buf),"%02u:%02u %s",
                                      (unsigned)e->hh,(unsigned)e->mm,e->text);
        else snprintf(buf,sizeof(buf),"        %s", e->text);
        drawText16Clip(buf,10,194+i*22,dim,SCREEN_W-20);
    }

    // ── ④ 建议 ──
    if (advice[0]) {
        snprintf(buf,sizeof(buf),"建议  %s", advice);
        drawText16Clip(buf,10,262,th.warn,SCREEN_W-20);
    }
    drawOverlayHintLine(th.sub, th.bg);
    k10.canvas->updateCanvas();
}

// ★ 2026-12-24 切主题提示页：全屏只显示【当前主题名】，
//   主题名画在【第一行（顶部行）水平居中】，16px 字库（与其它页面标题同字号）。
//   内存开销：0 —— 复用已有的 overlay / overlayUntil 机制，只多一个渲染函数（占 flash）。
static void renderOverlayTheme() {
    const Theme &th = THEMES[themeIndex];
    fillScreen(th.bg);
    drawLogo(th.bg);                       // 右上角 LOGO 与其它页面一致
    const char *nm = th.name;
    int w = fontW16(nm);
    int x = (SCREEN_W - w) / 2; if (x < 2) x = 2;
    drawText16(nm, x, 3, th.text);         // 第一行：主题名居中
    k10.canvas->updateCanvas();
}

// ============================================================
// ★ 2026-12-24【开机自动换一款主题】
// ------------------------------------------------------------
// 用户要求（原话，逐次澄清）：
//   「再增加6款…组成31款，然后设置为每天更换一款」
//   「每日切换，意思是每日开机在当前主题基础上向下顺序换一款」
//   「简单点，开机上电就换，不去计算每日」
//
// 【最终语义（按用户最后一次澄清定稿）】
//   每次【开机上电】时，在【当前主题】的基础上向下【顺序】换一款：
//       当前 3 → 4 → 5 → … → 30 → 0 → 1 → 2 → 3 …
//   完全【不涉及日期】：没有 dayId、没有 themeDay、没有跨天检测、没有 NTP 依赖。
//   设备一直不关 → 主题保持不变；一重启 → 就往后走一款。
//
// 【实现】
//   · NVS 只存 themeAuto（开关）+ theme（当前用的款）
//   · setup() 读回 NVS 后：themeAuto=1 → themeIndex = (themeIndex+1) % THEME_COUNT
//     并落盘（开机不弹主题名提示，避免一上电就闪屏）
//   · 手动切主题（长按 A / 串口 theme / 网页保存）照旧：落盘当前选中的款，
//     下次开机再在它基础上 +1。
// ============================================================

// 切到指定主题索引并落盘 NVS
static void applyThemeIndex(int idx, bool announce) {
    if (idx < 0 || idx >= THEME_COUNT) idx = 0;
    themeIndex = idx;
    k10.setScreenBackground(THEMES[themeIndex].bg);
    if (announce) {
        overlay = OVERLAY_THEME;                       // 全屏显示主题名 1.5 秒
        overlayUntil = millis() + THEME_TOAST_MS;
    }
    Serial.printf("[theme] -> %s (idx %d)\n", THEMES[themeIndex].name, themeIndex);
    DeviceConfig cfg; configLoad(cfg);
    cfg.theme = (uint8_t)themeIndex;
    configSave(cfg);
}

// 开机自动换一款：在当前主题基础上向下 +1（不弹主题名提示）
static void themeStepNextOnBoot() {
    applyThemeIndex((themeIndex + 1) % THEME_COUNT, false);
}

static void renderConfigScreen() {
    const Theme &th=THEMES[themeIndex]; drawBase("AP 配置模式");
    k10.canvas->canvasText("热点 k10-screen",10,40,th.text,k10.canvas->eCNAndENFont16,30,false);
    k10.canvas->canvasText("本机地址 192.168.4.1",10,64,th.accent,k10.canvas->eCNAndENFont16,30,false);
    k10.canvas->canvasText("手机/PC 连接热点后",10,92,th.sub,k10.canvas->eCNAndENFont16,30,false);
    k10.canvas->canvasText("浏览器打开 192.168.4.1",10,116,th.sub,k10.canvas->eCNAndENFont16,30,false);
    k10.canvas->canvasText("可设置 Wi-Fi / 主题 / 电台",10,142,th.sub,k10.canvas->eCNAndENFont16,30,false);
    k10.canvas->canvasText("保存后自动重启连 STA",10,168,th.sub,k10.canvas->eCNAndENFont16,30,false);
    k10.canvas->canvasText("A+B 长按可再次进入",10,194,th.warn,k10.canvas->eCNAndENFont16,30,false);
    k10.canvas->updateCanvas();
}

static void renderCurrentLocked() {
    if (apMode) { renderConfigScreen(); return; }
    if (overlay!=OVERLAY_NONE) {
        if (overlay==OVERLAY_MEM) renderOverlayMem();
        else if (overlay==OVERLAY_SENSOR) renderOverlaySensor();
        else if (overlay==OVERLAY_ENV) renderOverlayEnv();
        else if (overlay==OVERLAY_STATUS) renderOverlayStatus();
        else if (overlay==OVERLAY_THEME) renderOverlayTheme();   // ★ 2026-12-24 切主题提示
        else renderOverlayNet();
        return;
    }
    if (page==PAGE_HOME) renderHome();
    else if (page==PAGE_RADIO) renderRadio();
    else if (page==PAGE_AI) renderAi();
    else renderStatus();
}

// ★★★ 2026-12-14 播放卡顿修复：把周期性 UI 刷新搬离 core 1 ★★★
//
// 【问题】
//   core 1 上同时跑着：loopTask（优先级 1）+ radio 的 fetch/decode/write
//   音频链路（优先级 5/5/7）。电台页每刷新一帧波形，就要往屏上推 ~25KB~300KB
//   （实测单帧 ~60ms），loopTask 在推屏期间一直占着 core 1 不让出 →
//   音频链路被挤到断粮，实测出现「写音频任务空闲 4.58 秒」→ 播放卡顿。
//
// 【解法】
//   所有周期性 UI 刷新（波形快刷 / 右栏刷新 / 整页重绘）交给一个
//   固定在 core 0 的低优先级任务；core 1 只留音频链路和按键/网络处理。
//   core 0 上的 lwIP（优先级 18~23）随时能抢占 UI 任务（优先级 2），
//   网络传输不受影响。
//
//   画布操作全部经 xUiMutex 串行化（递归互斥量：renderCurrent 可能被嵌套调用）。
//   （xUiMutex / gUiFullRedraw 的实际声明在本文件前部 UI 任务处）

static void renderCurrent() {
    if (xUiMutex) xSemaphoreTake(xUiMutex, portMAX_DELAY);
    renderCurrentLocked();
    if (xUiMutex) xSemaphoreGive(xUiMutex);
}

static void showOverlay(Overlay o) { overlay=o; overlayUntil=millis()+OVERLAY_DURATION_MS; requestFullRedraw(); }

// ★★★ 2026-12-14 网络电台页按键重新定义（用户定稿）★★★
//
// 【为什么单独定义】
//   其它页：A 单击 = 切到下一页（循环），B 单击 = 弹浮层（环境/引脚/网络）。
//   电台页按用户定稿改成一套【电台专用】语义：
//       A 单击   → 返回首页（不再是"循环到下一页"）
//       B 单击   → 播放 / 停止（不再弹浮层）
//       双击 A   → 增大音量
//       双击 B   → 减小音量
//       长按 A   → 上一切台
//       长按 B   → 下一切台
//   （A+B 长按仍是"进配网模式"，全局不变）
//
// 【实现方式】
//   按键分发函数按【当前页】选择不同的一套回调，避免互相干扰。
//   电台页用自己的 pollOne 分支：single/double/long 全部指向电台专用实现。
static void onASingle() {
    overlay=OVERLAY_NONE;
    Page oldPage = (Page)page;
    if (page==PAGE_RADIO) {
        // ★ 2026-12-14 用户定稿：电台页 A 单击 = 返回首页，
        //   【播放状态保持不变】——正在播就继续在后台播，没播就不播。
        //   （旧版是切走就 radioStop()，会把正在播的电台掐掉。）
        page = PAGE_HOME;
        requestFullRedraw();
        return;
    }
    page=(Page)((page+1)%PAGE_COUNT);
    // ★ 2026-12-14 用户定稿：电台的播放状态【与页面无关】，切页不改变它。
    //   旧版：进入电台页自动 radioPlay()、离开自动 radioStop()，
    //         → 每次切页都把音乐掐断重启，声音断断续续，还抢网络带宽。
    //   新版：进入电台页时，若当前没在播 → 保持"没播"（用户可按 B 单击起播）；
    //         若已在播 → 继续播（后台播），切页不动它。
    //   radioToggle() 本身是幂等的开关，已在播就不重复调用。
    if (page==PAGE_RADIO && !radioIsRunning()) {
        // 未播放 → 保持停止状态，由用户在电台页按 B 单击起播
    }
    requestFullRedraw();
}
// ★ 2026-12-15 修音量回绕：
//   旧：双击 A → sVolume+=10，超过 100 直接跳回 0（会突然变静音）；
//       双击 B → (sVolume+90)%100，sVolume=0 时算成 90 → 【调到 0 反而更响】。
//   新：A 加到 100 为止（封顶），B 减到 0 为止（下限 0 = 静音）。
static void onADouble() {
    if (sVolume > 90) sVolume = 100; else sVolume += 10;
    Serial.printf("[vol] %u%%\n",sVolume); radioSetVolume(sVolume); requestFullRedraw();
}
static void onALong() {
    if (page==PAGE_RADIO) { radioPrev(); statusLogRadio("切换"); }  // ★ 电台页：长按 A = 上一切台
    else {
        // ★ 2026-12-24：手动切主题。
        //   走 applyThemeIndex() 统一处理（切索引 + 换底色 + 落盘 NVS + 显示主题名）。
        //   下次开机时会在这个手动选的款基础上再自动往后走一款。
        applyThemeIndex((themeIndex + 1) % THEME_COUNT, true);
    }
    requestFullRedraw();
}
// 静音开关（长按 B 触发，内部复用）
static void toggleMute() {
    muted = !muted;
    if (muted) { sVolumeSave = sVolume; sVolume = 0; }
    else { sVolume = sVolumeSave; }
    Serial.printf("[mute] %s vol=%u%%\n", muted?"ON":"OFF", sVolume);
    radioSetVolume(sVolume);   // K10 板无数字音量寄存器，实测音量靠软件缩放 PCM
    requestFullRedraw();
}
static bool aht20Inited = false;   // AHT20 是否已成功初始化
// 电台相关事件记进「最近事件」（B 键第 4 屏可见）
static void statusLogRadio(const char *what) {
    char m[EVT_TEXT_LEN];
    snprintf(m,sizeof(m),"%s 第%u台", what, (unsigned)(radioInfo().index+1));
    statusLog(m);
}
static void onBSingle() {   // B 单击循环：环境 → 引脚 → 网络 → 运行状态 → 回首页
    // ★ 电台页：B 单击 = 播放 / 停止（不再弹浮层）
    if (page==PAGE_RADIO) {
        overlay = OVERLAY_NONE;
        radioToggle();
        statusLogRadio(radioIsRunning() ? "播放" : "停止");
        requestFullRedraw();
        return;
    }
    if (!aht20Inited) {           // 初始化失败过则重试一次
        uint8_t st = aht20.begin();
        Serial.printf("[aht20] reinit status=%u (0=OK)\n", (unsigned)st);
        if (st == 0) aht20Inited = true;
    }
    // ★ 2026-12-18 B 键第 4 屏：运行状态（运行时长 / 当前台 / 网络 / 最近事件）
    //   顺序：环境 → 引脚 → 网络 → 运行状态 → 回首页
    static const Overlay bOrder[4] = { OVERLAY_ENV, OVERLAY_SENSOR, OVERLAY_NET, OVERLAY_STATUS };
    if (bCycle < 4) {
        overlay = bOrder[bCycle];
        bCycle++;
    } else {
        overlay = OVERLAY_NONE;   // 第 5 次回首页
        bCycle = 0;
    }
    overlayUntil = millis() + OVERLAY_DURATION_MS; requestFullRedraw();
}
static void onBDouble() {
    if (sVolume < 10) sVolume = 0; else sVolume -= 10;
    Serial.printf("[vol] %u%%\n",sVolume); radioSetVolume(sVolume); requestFullRedraw();
}
static void onBLong() {   // B 长按：电台页 = 下一切台；其它页 = 播放/停止最后停留的电台
    // ★★★ 2026-12-14 用户定稿：长按 B 语义变更 ★★★
    //   旧：其它页长按 B = 静音开关（toggleMute）
    //   新：其它页长按 B = 播放 / 停止【最后停留的电台】
    //       radioToggle() 操作的正是 g_curIndex（电台页退出时保留的那一台），
    //       所以在任意页面长按 B 都能控制"上次听的那台"，与电台页 B 单击一致。
    if (page==PAGE_RADIO) { radioNext(); statusLogRadio("切换"); requestFullRedraw(); return; }
    radioToggle();
    statusLogRadio(radioIsRunning() ? "播放" : "停止");
    Serial.printf("[btn] 长按B → 播放/停止电台（台 %d）\n", radioIndex()+1);
    requestFullRedraw();
}
static void onABLong() { requestApMode(); }

// ★ 2026-12-17 三击（仅电台页有意义）
//   A 三击 = 当前台【置顶】；B 三击 = 当前台【后移一位】
//   两者都改的是「台单顺序」，改完立刻落盘 NVS（radioMove* 内部会 save）。
//   正在播的台不会因此断流 —— 只是它在列表里的位置变了。
static void onATriple() {
    if (page != PAGE_RADIO) return;                 // 三击只在电台页有意义
    int idx = radioIndex();
    const char *nm = radioName(idx);
    if (idx <= 0) {
        Serial.printf("[btn] A 三击 → 台「%s」已在第 1 位，无需置顶\n", nm);
        requestFullRedraw();
        return;
    }
    radioMoveToTop(idx);
    Serial.printf("[btn] A 三击 → 台「%s」置顶\n", nm);
    requestFullRedraw();
}
static void onBTriple() {
    if (page != PAGE_RADIO) return;
    int idx = radioIndex();
    int n = radioCount();
    const char *nm = radioName(idx);
    if (idx < 0 || idx + 1 >= n) {
        Serial.printf("[btn] B 三击 → 台「%s」已在末位，无法后移\n", nm);
        requestFullRedraw();
        return;
    }
    radioMoveDown(idx);
    Serial.printf("[btn] B 三击 → 台「%s」后移一位\n", nm);
    requestFullRedraw();
}

// ★ 2026-12-17 三击支持（仅电台页有意义）
//
// 【为什么要有三击】
//   电台页 A 单击 = 返回首页、A 双击 = 音量+、A 长按 = 上一台；
//   用户还想要「当前台置顶」，已经没有空闲手势了 → 只能加三击。
//   B 同理：B 单击 = 播放/停、B 双击 = 音量−、B 长按 = 下一台，
//   三击 = 当前台后移一位。
//
// 【判定方式】
//   三击 = 【连续单击三次】，即每次抬起后 DOUBLE_CLICK_MS(350ms) 内按下下一次。
//   为了能区分「2 击」和「3 击」，本函数在【电台页】会延后判定：
//     · 旧行为：第 2 次抬起【立刻】触发 dbl()，单击在 350ms 后触发。
//     · 新行为（仅当 tri 回调非空时）：单击/双击都【延后】到窗口结束再判定，
//       第 3 次抬起时【立刻】触发 tri()。
//   → 代价：电台页的单击/双击响应会慢最多 350ms。
//   → 非电台页 tri == nullptr → 走【完全等价于旧版】的分支，行为零变化。
//
// 【参数】
//   tri == nullptr → 旧语义（2 击立即触发）
//   tri != nullptr → 启用延后判定，支持 3 击
static void pollOne(ButtonState &s, bool pressed, uint32_t now,
                    void(*single)(), void(*dbl)(), void(*lng)(), void(*tri)()) {
    if (pressed&&!s.prev){s.down=now;s.longFired=false;}
    if (pressed&&!s.longFired&&now-s.down>=LONG_PRESS_MS){s.longFired=true;lng();}
    if (!pressed&&s.prev){
        if(!s.longFired){
            s.clicks++;s.lastUp=now;
            if (tri) {
                // 三击模式：第 3 次抬起立刻触发三击；1/2 击延后判定
                if (s.clicks>=3){ s.clicks=0; tri(); }
            } else {
                // 旧语义：第 2 次抬起立刻触发双击
                if(s.clicks>=2){s.clicks=0;dbl();}
            }
        }
    }
    if (!pressed && s.clicks>=1 && now-s.lastUp>=DOUBLE_CLICK_MS) {
        if (s.clicks==1){ s.clicks=0; single(); }
        else if (s.clicks==2 && tri){ s.clicks=0; dbl(); }
        // clicks==2 且 tri==nullptr 的情况不会走到这里（第 2 次抬起已立即触发并清零）
    }
    s.prev=pressed;
}

static void pollButtons() {
    uint32_t now=millis();
    // ★★★ 2026-12-13 按键诊断：分别给 A / B 的 isPressed() 计时 ★★★
    //   官方 Button::isPressed() 在引脚读回低电平时会做 5 次 delay(5) 消抖
    //   → 单次最多阻塞 25ms。若引脚【常读低】（未按键也读低），每轮都会走满
    //     消抖 → 按键状态永远停在「按下」→ 边沿不再出现 → 按键失灵。
    //   实测：poll 段累计 1307ms/2s，而 isPressed 上限只有 25ms×2 → 必须行级定位。
    uint32_t tA = esp_timer_get_time();
    bool a = k10.buttonA->isPressed();
    uint32_t tB = esp_timer_get_time();
    bool b = k10.buttonB->isPressed();
    uint32_t tC = esp_timer_get_time();
    {
        static uint32_t s_usA=0, s_usB=0, s_cnt=0, s_last=0, s_pressA=0, s_pressB=0;
        s_usA += (uint32_t)(tB - tA);
        s_usB += (uint32_t)(tC - tB);
        s_cnt++;
        if (a) s_pressA++;
        if (b) s_pressB++;
        uint32_t tNow = millis();
        if (tNow - s_last >= 2000) {
            Serial.printf("[按键诊断] isPressed: A 平均 %u us（读低 %u/%u 轮）| "
                          "B 平均 %u us（读低 %u/%u 轮）| 轮数 %u\n",
                          (unsigned)(s_cnt ? s_usA / s_cnt : 0), (unsigned)s_pressA, (unsigned)s_cnt,
                          (unsigned)(s_cnt ? s_usB / s_cnt : 0), (unsigned)s_pressB, (unsigned)s_cnt,
                          (unsigned)s_cnt);
            s_usA = s_usB = s_cnt = s_pressA = s_pressB = 0;
            s_last = tNow;
        }
    }
    bool both=a&&b;
    if (both&&!bothPrev){bothDown=now;bothLongFired=false;}
    if (both&&!bothLongFired&&now-bothDown>=LONG_PRESS_MS){bothLongFired=true;btnA.longFired=true;btnB.longFired=true;onABLong();}
    bothPrev=both;
    // ★ 2026-12-17 三击只在【电台页】启用
    //   非电台页传 nullptr → pollOne 走旧语义（双击立即触发），行为零变化。
    bool radioPage = (page == PAGE_RADIO);
    pollOne(btnA,a,now,onASingle,onADouble,onALong, radioPage ? onATriple : nullptr);
    pollOne(btnB,b,now,onBSingle,onBDouble,onBLong, radioPage ? onBTriple : nullptr);
}

// ===== 网络获取任务：与主循环解耦 =====
// HTTPS 失败时 fetchJson 会重试 3 轮（超时 15s+8s），若在 setup/loop 里同步调用，
// 会阻塞 40~60 秒 → 屏幕不刷新、按键无响应（表现为"死机"）。
// 放到独立任务里跑，主循环只负责按键与渲染。
static volatile bool gNetDirty = false;
// ============================================================================
// ★★★ 2026-12-18「网页失联自愈」—— 全量重写（旧版是故障源，必须推翻）★★★
//
// 【老版做了什么（2026-12-17 版）】
//   每 10 秒做一次「HTTP GET http://<自己IP>/api/health」自检，
//   连续 3 次失败就判定失联 → 重建 WiFi 关联（WiFi.disconnect + WiFi.begin）。
//
// 【老版的三个致命问题】
//   ① 探针写法就是错的：老代码是
//          HTTPClient hc; hc.setTimeout(3000); hc.setConnectTimeout(2000);
//          int code = hc.GET();          // ★ 少了 hc.begin(url)
//      HTTPClient 没有 begin() → 内部 _client == NULL → connect() 必然失败
//      → 每次恒返回 -1 → 自检永远「失败」。
//      实测（.work/watch6.log）：设备每 ~35 秒就打印一次
//          [net] ★ HTTP 自检失败 3/3 code=-1 → 判定失联 → 重建 WiFi 关联
//      一共误重建 13 次。
//   ② 即使把 begin() 补对也没意义：它连的是【自己的 IP】，走本机回环，
//      根本测不出「PC 连不上我」（幽灵 IP / 路由器不转发）。
//   ③ 最要命：老版自愈把 WiFi 拆了又建
//      （WiFi.disconnect(false) + WiFi.begin() → 重新 DHCP 握手，
//        这几秒里设备对 PC 完全不可见：ARP 表项被清、监听套接字失效、
//        IP 甚至可能变）→ 自愈本身就是故障源。
//      用户观察到的「开机跑 4~5 分钟后网页失灵」正是它干的：
//      35 秒 × 8 ≈ 4.7 分钟，与现象完全吻合。
//
// 【新版的判据】
//   每 30 秒做一次【自写 UDP DNS 探针】（3 秒超时）：
//     · 自己构造 A 记录查询，直接发给 WiFi.dnsIP()。
//     · 不用 Arduino 的 WiFi.hostByName()：它内部
//         waitStatusBits(WIFI_DNS_IDLE_BIT,16000)
//       + waitStatusBits(WIFI_DNS_DONE_BIT,15000)
//       → DNS 服务器不可达时【单次阻塞 30 秒】；而且 WIFI_DNS_IDLE_BIT
//       是全局位，会和电台任务的 DNS 解析互相排队。
//       放在 loopTask 里会直接把网页服务卡死 30 秒
//       （.work/watch5.log 实测 render 段 19066ms / 27956ms）。
//     · 附带好处：每 30 秒往网关 53 端口发一个 UDP 包 → 路由器刷新本机
//       ARP 表项，避免「路由器 ARP 老化 → PC 解析不到设备」。
//   连续 3 次失败（≈90 秒）才判定失联 → 重建 WiFi 关联（重取 DHCP 租约）。
//   重建之间有退避；连续重建失败 5 次才重启设备（真兜底）。
//   累计重建 10 次后进入 5 分钟冷却，避免和坏路由器死磕。
//
// 【硬约束】探针必须在 netTask 里跑，绝不能放 loopTask：
//   WebServer 是单线程的（server.handleClient() 在 loopTask 里），
//   在 loopTask 做同步网络探测 = 自己等自己 → 网页直接失联。
// ============================================================================
static uint32_t s_netProbeAt     = 0;    // 上次 DNS 探针时刻
static uint32_t s_netFailCount   = 0;    // 连续 DNS 探针失败次数
static uint32_t s_netRebuildFail = 0;    // 连续重建失败次数
static uint32_t s_netRebuildCnt  = 0;    // 累计重建次数（用于冷却）
static uint32_t s_netNoFixCnt    = 0;    // 连续「重建了但 DNS 依旧不通」次数
static bool     s_netFaulted     = false;// 是否正处于故障态（用于恢复日志的边沿触发）
static uint32_t s_netCoolUntil   = 0;    // 冷却截止时刻
// ★ 2026-12-22 上次重建 WiFi 关联的时刻（ms，0 = 从未重建过）。
//   用途：AI 用量自取要发 HTTPS，WiFi 重建会拆断正在跑的 TLS → panic 复位，
//   → 自取前要避开这个窗口（2 分钟保护期）。
//
//   【为什么在本文件记录，而不是去 radio.cpp 取】
//   重建 WiFi 有两个触发口：
//     ① radio 侧的 radioTryNetHeal —— 开头就是 if (!g_run) return false;
//        即电台没播时电台侧根本不会重建。
//     ② 本文件的 httpSelfCheck() —— 每 2 分钟 DNS 探针，连续 3 次失败就拆网，
//        【电台没播也会走】。
//   而 AI 自取只在【电台没播】时发起 → 自取期间唯一可能拆 WiFi 的是 ②，
//   ② 就在本文件 → 在这里记时刻即可，不需要改动 radio.cpp/radio.h。
static uint32_t s_lastWifiRebuildMs = 0;

static void httpSelfCheck() {
    if (apMode) return;                       // AP 模式不查（软 AP 自成网络）
    IPAddress lip = WiFi.localIP();
    if (lip == IPAddress(0,0,0,0)) return;    // 还没拿到 IP
    // ★ 2026-12-18 通用化：WiFi 没关联上就别探了。
    //   （没关联 ≠ 网络坏，探针必然失败 → 会误触发拆网）
    if (WiFi.status() != WL_CONNECTED) {
        s_netFailCount = 0;
        return;
    }

    uint32_t now = millis();
    // ★ 量产版：探针周期 2 分钟。
    //   网络没问题时，绝大多数探针结果都是"正常"——这类常态日志没有价值，
    //   只会淹没真正的故障信息，所以【成功时一行都不打印】，
    //   只在"从故障恢复"时打一行。频率压到 2 分钟也让设备几乎感觉不到。
    if ((int32_t)(now - s_netProbeAt) < 120000) return;
    s_netProbeAt = now;
    if ((int32_t)(now - s_netCoolUntil) < 0) return;     // 冷却中，不折腾

    uint32_t rtt = 0;
    int pr = radioDnsProbe(2000, &rtt);
    if (pr == 1) {                            // DNS 链路正常
        // 只在「从故障态恢复」这一个边沿打一次恢复日志。
        // 不能用 s_netFailCount/s_netRebuildFail 当条件：它们在恢复后仍可能非 0，
        // 会导致恢复后每次探针都重复刷屏（实测出现过连打 3 行）。
        if (s_netFaulted) {
            Serial.printf("[net] ★ 网络恢复正常（DNS %ums，此前重建 %u 次）\n",
                          rtt, (unsigned)s_netRebuildCnt);
            statusLog("网络已恢复");
        }
        s_netFaulted = false;
        s_netFailCount = 0;
        s_netRebuildFail = 0;
        s_netNoFixCnt = 0;
        return;
    }
    if (pr < 0) {
        // ★ 这套网络没下发任何 DNS 服务器（静态 IP 且未配 DNS 等）
        //   → 无法判定网络好坏，绝不能当成失败去拆 WiFi。
        if (s_netFailCount || s_netRebuildFail)
            Serial.println("[net] ★ 本网络未下发 DNS 服务器 → 跳过自愈判定");
        s_netFailCount = 0;
        s_netRebuildFail = 0;
        return;
    }

    s_netFailCount++;
    s_netFaulted = true;                 // 进入故障态 → 恢复时打一行日志
    Serial.printf("[net] ★ DNS 探针失败 %u/3（%ums）ip=%s wifi=%d dns=%s rssi=%d\n",
                  (unsigned)s_netFailCount, rtt, lip.toString().c_str(),
                  (int)WiFi.status(), WiFi.dnsIP().toString().c_str(),
                  (int)WiFi.RSSI());
    if (s_netFailCount < 3) return;           // 单次抖动不拆 WiFi
    s_netFailCount = 0;

    // ★ 通用化：如果连续重建了 2 次都修不好 DNS，说明【这套网络本身就不通】
    //   （比如校园网/企业网禁外网 DNS、或者运营商 DNS 长时间挂），
    //   再拆一百次 WiFi 也没用，只会不停打断正在播放的电台。
    //   → 进入 30 分钟长冷却，只打日志，不再自动重连。
    if (s_netNoFixCnt >= 2) {
        s_netCoolUntil = now + 1800000;
        s_netNoFixCnt = 0;
        Serial.println("[net] ★★★ 连续 2 次重建仍未恢复 DNS → 判定当前网络不可用，"
                       "冷却 30 分钟（不再自动重连，避免打断播放）");
        statusLog("网络不通，暂不重连");
        return;
    }

    if (s_netRebuildCnt >= 10) {              // 重建太多次 → 冷却 5 分钟
        s_netRebuildCnt = 0;
        s_netCoolUntil = now + 300000;
        Serial.println("[net] ★ 重建次数过多 → 冷却 5 分钟后重试");
        return;
    }
    s_netRebuildCnt++;
    Serial.printf("[net] ★ 判定失联 → 重建 WiFi 关联（第 %u 次）\n",
                  (unsigned)s_netRebuildCnt);
    statusLog("网络异常，修复中");
    String oldIp = lip.toString();
    s_lastWifiRebuildMs = millis();   // ★ 2026-12-22 AI 自取要避开这个窗口
    bool ok = radioWifiReassociate();
    if (ok) {
        // IP 可能变了 → 监听套接字已失效 → 让 loopTask 重启 HTTP 服务
        httpRestartRequest();
        Serial.printf("[net] ★ 网络已重建，IP=%s → 已请求重启 HTTP 服务\n",
                      WiFi.localIP().toString().c_str());
        if (WiFi.localIP().toString() != oldIp) {
            Serial.printf("[net] ★★ IP 变了！%s → %s（PC 需改用新 IP）\n",
                          oldIp.c_str(), WiFi.localIP().toString().c_str());
            statusLog("地址已变更");
        }
        s_netRebuildFail = 0;
    } else {
        s_netRebuildFail++;
        s_netNoFixCnt++;
        Serial.printf("[net] ★ 重建失败 %u/5（连续未修好 %u/2）\n",
                      (unsigned)s_netRebuildFail, (unsigned)s_netNoFixCnt);
        statusLog("网络仍未恢复");
        if (s_netRebuildFail >= 5) {
            Serial.println("[net] ★★★ 连续重建失败 5 次 → 重启设备（兜底）");
            statusLog("设备重启中");
            delay(200);
            ESP.restart();
        }
    }
}

// ============================================================
// ★ 2026-12-22 AI 用量设备端自取
//
// 【触发条件】全部满足才发起，缺一即跳过本轮（下一个 10 秒再判）：
//   ① 停在 AI 用量屏【或】网络电台屏（★ 2026-12-23 放宽：
//                                 用户需求「切到电台屏，电台未播放就持续更新用量并显示」）
//   ② 电台稳定空闲 ≥5 秒      （★ 关键：电台在任意页面都在后台播放，
//                                 只看页面挡不住「AI 屏 + 后台正在拉流」这个组合；
//                                 也是「完全不影响播放」的唯一可靠保证）
//   ③ 距上次自取 ≥3 分钟      （冷却）
//   ④ 距上次 WiFi 重建 ≥2 分钟（避免 TLS 被拆断 → panic 复位）
//   ⑤ 内部 SRAM 最大连续块 ≥6KB 且 PSRAM 最大块 ≥64KB
//   ⑥ NVS 里至少有一个 API Key
//   ⑦ PC 推送的数据已不在保鲜期内（★ 2026-12-23 新增：
//                                 PC 在线时设备完全不自取，省掉 2 次 TLS 握手）
//
// 【为什么不问 radio 要状态】
//   电台在播 → 用 radioIsRunning() 判，这是唯一必须问的（判据②）。
//   其余全部在本文件内自闭环：
//   · WiFi 重建时刻记在本文件的 s_lastWifiRebuildMs ——
//     因为自取只在电台没播时发起，而电台侧自愈 radioTryNetHeal 开头就是
//     `if (!g_run) return false;` → 电台没播时电台侧不会重建 WiFi；
//     唯一能在自取期间拆 WiFi 的是本文件的 httpSelfCheck（2 分钟 DNS 探针）。
//   · 不需要「当前台是不是 HTTPS」这类判断：电台没播时它不会持有 TLS，
//     而电台没播正是判据②已经保证的事 —— 多加一条只会造成误伤。
//
// 【执行位置】★ 2026-12-23 起改为在 netTask 里【同步】执行（见 aiFetchRunInline）。
//   原来的独立 task 方案已废弃：任务栈必须在内部 SRAM 连续块里申请，
//   而自取时刻最大连续块只有 7668 字节 → 建不出能跑 mbedtls 握手的栈。
//
// 【为什么不能新建任务】
//   FreeRTOS 的任务栈由 pvPortMalloc 分配，IDF 的实现是：
//     pvPortMallocStack → pvPortMalloc → heap_caps_malloc(size, MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)
//   → 任务栈【必须】落在内部 SRAM，且要求【一块连续的】内存。
//   实机证据：栈 12288 / 8192 均创建失败（pdFAIL），6144 能建但跑不动握手。
//   实测：WiFi 连接后内部 SRAM 余 ~20KB，最大连续块只有 7668。
//
// ★★ 为什么不把 lwIP 的 TCP_SND_BUF/TCP_WND 调回小值？★★
//   那两处 32768 是电台 HLS 拉流速度的来源（当初为了提速才改的），
//   动它会影响电台播放 —— 用户明确要求【不碰】。
//   → 因此走「零额外内存」路线：复用 netTask 已有的栈，不新建任何任务。
//
// 【同步执行的代价】
//   一轮自取（两家 API）最长约 16 秒（TLS 8 秒超时 × 2），
//   期间 netTask 不做天气/新闻轮询 → 下一次刷新延后十几秒，可接受。
//   ★ 电台不受影响：电台有自己的三个任务（fetch/dec/write），与 netTask 无关。
static volatile bool s_aiFetchBusy = false;
static uint32_t s_aiFetchStartMs = 0;
#define AI_FETCH_TASK_TIMEOUT_MS 30000UL

// 自取在 netTask 里【同步】执行（不新建任务）
static void aiFetchRunInline(void) {
    AiFetchResult r;
    bool ok = aiFetchOnce(r);
    if (ok) aiApplySelfFetch(r);
    s_aiFetchBusy = false;
}

// ★★★ 2026-12-22 用户需求：「第一次进入 AI 用量屏就触发自取」★★★
// 【为什么要专门做】
//   原来只有「冷却期到了」才自取 → 用户切到 AI 屏后，
//   屏幕上一直显示「等待设备获取用量数据」，要等最多一个冷却周期才有反应。
//   → 改成：检测到「页面从别处切进 AI 屏（或电台屏）」的那一刻，【立刻】触发一次，
//     绕过冷却期（但【不绕过】电台在播 / 无 Key / 内存守卫这些实质条件）。
//
// 【怎么检测】
//   page 是 volatile int，按键轮转和串口命令都会改它。
//   在自取 tick 里记住上一次看到的 page 值 → 出现「切进目标页」的跃迁即触发。
//
// ★ 2026-12-23【改为 latch 语义】
//   旧实现把 s_aiLastSeenPage 无条件更新在函数开头，再在后面判「刚进入」：
//   只要这一轮因「电台不满足空闲 5 秒」提前 return，跃迁信号就永久丢失
//   → 用户切进 AI 屏时电台恰好在忙，之后只能干等冷却期（曾实测 lastFetchMs 不更新）。
//   新实现：跃迁时置 latch（s_aiEnterPending），等所有实质条件都满足才真正触发；
//   latch 在「真正发起一次自取」时清掉（失败也清，靠冷却期节流，避免 10 秒一次的重试风暴）。
static int s_aiLastSeenPage = -1;
static bool s_aiEnterPending = false;

// ★★★ 2026-12-23【关键加固】：radio 空闲【稳定性】守卫 ★★★
//
// 【为什么 radioIsRunning() 不够】
//   实机日志抓到的崩溃现场：自取握手的同一秒，radio 也发起了自己的 TLS 连接
//   （切台重连）。两个 TLS 握手并发 → 内部 SRAM（含 esp-sha 的 DMA 子池、
//   i2c 的 8bit 子池）被两边同时抢占 → 一边分配失败 →
//   i2c 驱动对残缺命令链解引用 NULL → panic。
//   那一刻 radioIsRunning() 返回的是 false（radio 正在"停止→重连"的间隙），
//   所以单纯的 g_run 判断【漏掉了】这个最危险的窗口。
//
// 【本守卫的判据】
//   要求 radio 的状态机【连续 5 秒】都停在 RADIO_IDLE / RADIO_ERROR，
//   也就是"既不在播、也不在连接、也不在切台重连"。
//   5 秒是经验值：radio 的切台重连周期是「连续 3 次失败 → 自动切台」，
//   每次握手失败到重试的间隔在秒级，5 秒足以覆盖它。
//
// 【为什么不改 radio.cpp】
//   用户明确要求 radio.cpp 零改动 → 这里完全在 main.cpp 侧用【只读】接口
//   （radioInfo() / radioIsRunning()）实现，不碰电台的任何逻辑。
static uint8_t  s_aiRadioIdleSinceValid = 0;
static uint32_t s_aiRadioIdleSinceMs = 0;
#define AI_RADIO_IDLE_STABLE_MS 5000UL

// radio 当前是否处于「稳定空闲」：连续 AI_RADIO_IDLE_STABLE_MS 都没有在播/连接
static bool aiRadioIdleStable() {
    uint8_t st = radioInfo().state;
    bool idleNow = (st == RADIO_IDLE || st == RADIO_ERROR) && !radioIsRunning();
    uint32_t now = millis();
    if (!idleNow) {
        s_aiRadioIdleSinceValid = 0;
        s_aiRadioIdleSinceMs = 0;
        return false;
    }
    if (!s_aiRadioIdleSinceValid) {
        s_aiRadioIdleSinceValid = 1;
        s_aiRadioIdleSinceMs = now;
        return false;               // 刚开始计时，本轮先不取
    }
    if ((uint32_t)(now - s_aiRadioIdleSinceMs) < AI_RADIO_IDLE_STABLE_MS) {
        return false;
    }
    return true;
}

static void aiSelfFetchTick() {
    // ① 上一轮还在跑。超过 30 秒还没结束就复位 busy，避免这里永久静默。
    // ★ 2026-12-23：超时复位 busy 时【不能】再置请求标志，
    //   否则旧请求还没跑完又会排一个新请求 → 两个 TLS 握手并发 → 互相踩内存。
    if (s_aiFetchBusy) {
        uint32_t elapsed = millis() - s_aiFetchStartMs;
        if (elapsed > AI_FETCH_TASK_TIMEOUT_MS) {
            s_aiFetchBusy = false;
        } else {
            return;
        }
    }

    // ★★★ 2026-12-23【页面跃迁检测 —— 改为 latch 语义，修掉「跃迁被吞」缺陷】★★★
    // 【旧实现的缺陷】
    //   旧代码在函数开头就把 s_aiLastSeenPage 更新掉，再在后面判「刚进入」。
    //   只要这一轮因为「电台不满足空闲 5 秒」而提前 return，跃迁信号就丢了
    //   → 用户切进 AI 屏时电台恰好在忙 → 之后只能干等冷却期（曾实测 lastFetchMs 不更新）。
    // 【新实现】
    //   检测到跃迁 → 置【latch】s_aiEnterPending（不立即消费）；
    //   等到本轮所有实质条件都满足时才真正触发。
    //   latch 在「真正发起一次自取」时清掉（失败也清，靠冷却期节流，避免 10 秒一次的重试风暴）。
    const bool onTargetPage = (page == PAGE_AI || page == PAGE_RADIO);
    if (page != s_aiLastSeenPage) {
        s_aiLastSeenPage = page;
        if (onTargetPage) s_aiEnterPending = true;   // 刚切进 AI 屏 / 电台屏
    }

    // ① 只在 AI 用量屏 或 网络电台屏
    //   ★ 2026-12-23 放宽：用户需求「切到电台屏，电台未播放就持续更新用量并显示」。
    if (!onTargetPage) return;
    // ★ 2026-12-23：从「radioIsRunning()」升级为「radio 稳定空闲 ≥5 秒」。
    //   播放中 → 完全不自取（用户需求：播放中完全不自取，避免影响播放）。
    if (!aiRadioIdleStable()) return;

    // ★ 2026-12-23【判据⑦】：PC 推送的数据还在保鲜期内 → 本轮不发起自取。
    //   【为什么必须在这里拦，而不是只在 aiApplySelfFetch 里丢弃结果】
    //     旧逻辑：自取照跑（2 次 TLS 握手），跑完发现「PC 数据更新」→ 把结果丢掉。
    //     → 白跑 2 次握手，纯浪费。PC 推送默认 60 秒一次、保鲜期 3 分钟
    //       → 只要 PC 在跑，设备每一次自取都会被丢弃。
    //   【新逻辑】PC 在线时设备完全不自取；PC 一停（保鲜期到期）设备才开始接管。
    //   这正是「PC 优先、设备兜底」的正确分工。
    if (aiPcDataFresh()) {
        // PC 的数据够新 → 本轮不需要自取，latch 也清掉
        // （否则 latch 残留会让下一次自取绕过冷却期，破坏 3 分钟节拍）。
        s_aiEnterPending = false;
        return;
    }

    // ★ 「刚进入 AI 屏 / 电台屏」→ 立刻补一次（绕过冷却期）
    //   仅当屏幕上的数据已经过期时才补 —— 数据还新鲜就没必要多打一次 TLS。
    if (s_aiEnterPending) {
        if (!aiIsFresh()) aiFetchForceNow();
    }
    if (!aiFetchCooldownReady()) return;             // ③ 冷却（正常节流）
    if (!aiFetchWifiGuardReady(s_lastWifiRebuildMs)) return;   // ④ 避开 WiFi 重建窗口
    {
        DeviceConfig cfg; configLoad(cfg);
        s_aiSelfCapable = (cfg.dsKey.length() > 0 || cfg.mmKey.length() > 0);
        if (!s_aiSelfCapable) return;                // ⑥ 无 Key
    }
    if (!aiFetchHeapOk()) return;                    // ⑤ 内存守卫
    // ★ 2026-12-23：TLS 内存路由改到【开机】就准备（见 setup 里的 aiFetchPrepareTls），
    //   这里只做幂等的补装（万一 setup 之后被谁重置过）。
    aiFetchPrepareTls();

    // ★ latch 在【真正发起】这一刻清掉（失败也清）。
    //   失败后靠冷却期（3 分钟）节流，避免 10 秒一次的重试风暴。
    s_aiEnterPending = false;
    s_aiFetchBusy = true;
    s_aiFetchStartMs = millis();
    // ★ 2026-12-23：自取改为在 netTask 里【同步】执行，不新建任何任务。
    aiFetchRunInline();
}

// ★★★ 2026-12-24【新闻/热搜抓取分档调度 · 方案 A2】★★★
//   用户需求（逐字）：「同时播放时新闻热搜7行半小时一更新，未播放依旧10分钟一更新」
//
// 【为什么要改】
//   newsFetch() 是全工程唯一【没有任何 radioBusy 判断】的外网抓取：
//     · quoteFetch()   → radioBusy 时降级到纯 http 源（src/main.cpp:1906）
//     · aiSelfFetchTick() → 要求电台稳定空闲 ≥5 秒才发起（src/main.cpp:7021）
//     · newsFetch()    → 10 分钟一到无条件执行
//   一轮 newsFetch 要解析 4~6 个域名 + 建 4~6 条新 TCP 连接 + 最多 20KB 响应体，
//   而 lwIP 的 DNS 解析表【只有 4 个槽位】（DNS_TABLE_SIZE=4，
//   tools/lwip_rebuild/esp-lwip/src/include/lwip/opt.h:1130），
//   电台自己并行抽签连接就最多占 4 条（RADIO_PAR_CONN_MAX=4）。
//   → 撞车时电台的 radioResolveAll()（阻塞式 getaddrinfo）拿不到 DNS 槽位
//     → g_dnsFailCount++ → 连续 3 次达到 RADIO_DNS_FAIL_THRESHOLD
//     → radioTryNetHeal() → radioWifiReassociate()【拆 WiFi 重建】
//     → 人为造成第二次中断（12-17 报告确认的放大链）。
//
// 【本次改法（最小改动，不丢内容）】
//   把「固定 10 分钟时钟槽」换成「按播放状态的实际间隔」：
//     · 电台【正在播放】→ 30 分钟一轮（NEWS_INTERVAL_PLAYING_MS）
//     · 电台【未播放】    → 10 分钟一轮（NEWS_INTERVAL_IDLE_MS）
//   ★ 停止播放后【立即补抓】一次（不必等满 30 分钟）——
//     用户要求「未播放依旧 10 分钟一更新」，若等满 30 分钟会显得"新闻不更新了"。
//     判据：从「正在播放」翻转到「未播放」的那一刻，立刻抓一轮。
//
// 【为什么不用时钟槽而用实际间隔】
//   原游标是「当天第几个 10 分钟」，天然只能表达 10 分钟粒度。
//   要表达 30 分钟粒度必须改用「距上次抓取过了多久」，
//   否则 30 分钟档会与 10 分钟时钟槽打架（slot 每 10 分钟都变 → 永远满足条件）。
//
// 【不影响其它逻辑】
//   · quoteFetch()（鸡汤）仍保持 10 分钟一次，不受本改动影响
//   · fetchWeather()（天气）仍是每 60 秒一次
//   · 仅 newsFetch() 的触发时机改变，抓取内容与解析逻辑完全不动
#define NEWS_INTERVAL_PLAYING_MS (30UL * 60UL * 1000UL)   // 播放中：30 分钟
#define NEWS_INTERVAL_IDLE_MS    (10UL * 60UL * 1000UL)   // 未播放：10 分钟

static void netTask(void *arg) {
    // ★ 2026-12-13 用户需求：鸡汤/热榜取样间隔 一小时 → 十分钟 ★
    // ★ 2026-12-24 方案 A2：改为按【播放状态】分档（播放中 30 分钟 / 未播放 10 分钟）
    //   「距上次抓取的实际时长」游标，取代原来的「当天第几个 10 分钟」时钟槽。
    uint32_t lastSlot = 0;
    uint32_t lastNewsAt = 0;            // 上次 newsFetch 完成的时刻
    bool     newsPending = false;       // 停止播放 → 需要立刻补抓一轮
    {
        time_t now = time(nullptr); struct tm tmL; localtime_r(&now, &tmL);
        lastSlot = (uint32_t)tmL.tm_hour * 6 + (uint32_t)(tmL.tm_min / 10);
    }
    bool firstRound = true;
    for (;;) {
        // AP 配网模式下不联网：此时射频要留给 softAP，
        // 而且切 AP 时正在跑的 TLS 连接会被拆断 → 触发 panic 复位。
        // 所以 AP 模式下只空转，等设备重启回 STA 模式后自然恢复。
        if (apMode) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        fetchWeather(); gNetDirty = true;
        if (firstRound) {
            // 开机立刻取一次在线鸡汤 + 热榜：
            // 保证开机就有 4 行兜底（3 行汤 + 1 行热点），不等到第一个 10 分钟。
            firstRound = false;
            quoteFetch(); newsFetch(); gNetDirty = true;
            // ★ 2026-12-24 方案 A2：同步对齐新闻游标，
            //   否则 lastNewsAt=0 会让下一轮【立刻】再抓一次（开机瞬间抓两轮）。
            lastNewsAt = millis();
        }
        for (int i = 0; i < 10; i++) {              // 每分钟检查一次，10 分钟后取天气
            // ★ 拆成 6 × 10 秒：保持「每 60 秒一轮」的原节奏，
            //   同时让 HTTP 自检每 10 秒跑一次（自愈反应要快）。
            for (int k = 0; k < 6; k++) {
                vTaskDelay(pdMS_TO_TICKS(10000));
                if (apMode) {
                    // AP 模式：重新对齐游标，避免退出 AP 后一次性触发多轮刷新
                    time_t n2 = time(nullptr); struct tm t2; localtime_r(&n2, &t2);
                    lastSlot = (uint32_t)t2.tm_hour * 6 + (uint32_t)(t2.tm_min / 10);
                    break;
                }
                httpSelfCheck();
                // ★ 2026-12-22 AI 用量设备自取：只在 AI 用量屏 + 电台未播放时发起。
                //   放在 10 秒粒度上，响应够快；本函数内部只做条件判断。
                // ★ 2026-12-23：自取改为在本任务里【同步】执行（不新建任务），
                //   因为任务栈必须在内部 SRAM 连续块申请，自取时刻开不出来。
                aiSelfFetchTick();
            }
            if (apMode) continue;
            time_t now = time(nullptr); struct tm tmL; localtime_r(&now, &tmL);
            uint32_t slot = (uint32_t)tmL.tm_hour * 6 + (uint32_t)(tmL.tm_min / 10);
            if (slot != lastSlot) {           // 每 10 分钟刷新一次鸡汤（时机不变）
                lastSlot = slot;
                quoteFetch(); gNetDirty = true;
            }
            // ★ 2026-12-24 方案 A2：新闻/热搜按播放状态分档调度。
            //   播放中 30 分钟一轮，未播放 10 分钟一轮；停止播放后立刻补抓一次。
            {
                const bool playing = radioIsRunning() || radioFetchActive();
                const uint32_t interval = playing ? NEWS_INTERVAL_PLAYING_MS
                                                 : NEWS_INTERVAL_IDLE_MS;
                const uint32_t elapsed  = millis() - lastNewsAt;
                // ★ 停止播放 → 立刻补抓（用户要求「未播放依旧 10 分钟一更新」，
                //   若死等满 30 分钟会显得新闻不更新了）
                const bool justStopped = newsPending && !playing;
                if (justStopped || elapsed >= interval) {
                    newsPending = false;
                    lastNewsAt = millis();
                    newsFetch(); gNetDirty = true;
                    Serial.printf("[news] 抓取完成（%s，距上次 %u 秒）\n",
                                  playing ? "播放中·30分钟档" : "未播放·10分钟档",
                                  (unsigned)(elapsed / 1000));
                }
                // 记录「播放中」状态，等它翻转为「未播放」时触发补抓
                if (playing) newsPending = true;
            }
        }
    }
}

void setup() {
    // ★★ 2026-12-15 修「拔USB/停止串口监控后音频咔咔卡顿」★★
    //   根因：USB CDC 的 TX 环形缓冲默认只有 256 字节；host 首次取走数据后
    //   ISR 会把 tx_timeout_ms 置为 100ms，write() 在缓冲满时每次阻塞最长 100ms。
    //   本工程 radioWriteTask（core1, prio7，音频关键路径）内每 2 秒打印一次
    //   「颤抖诊断」，其中包络 RMS 是 24 次独立 Serial.printf → 一次诊断最多
    //   27 次 USB 写。host 停止读取（拔线或关掉监控脚本）时缓冲写满，
    //   每次写阻塞 100ms → 写出任务被饿死最长 20s → I2S 断粮 → 听感"咔咔咔"。
    //   对照实验：host 在读时写出周期 45ms/空闲 1ms 正常；拔掉 USB 后不卡。
    //   修法：显式设置 TX 超时为 0（永不阻塞，满则丢弃）+ 放大 TX 缓冲。
    //   setTxTimeoutMs 会置 tx_timeout_change_request=true，阻止 ISR 改回 100ms。
    //   setTxBufferSize 必须在 begin() 之前调用，begin() 见 tx_ring_buf 非空就不会覆盖。
    Serial.setTxBufferSize(4096);
    Serial.setTxTimeoutMs(0);
    Serial.begin(115200); delay(300);
    Serial.println("=== K10 screen boot ===");
    // 复位原因：排查「刚进 AP 就重启」这类 panic（1=上电，3=软件，6=panic/wdt）
    Serial.printf("[boot] reset_reason=%d\n", (int)esp_reset_reason());
    Serial.printf("chip=%s flash=%u free=%u psram=%d\n",ESP.getChipModel(),(unsigned)ESP.getFlashChipSize(),(unsigned)ESP.getFreeHeap(),(int)psramFound());
    k10.begin(); k10.initScreen(2); k10.creatCanvas();
    // ★ 2026-12-25：开机先把三个鸡汤槽位填成随机三条本地词库内容。
    //   必须放在 UI 任务启动【之前】—— UI 任务一启动就会渲染首页，
    //   晚一步的话首页第一帧仍是编译期初值那三句（"不积跬步…"等）。
    //   放在这里（联网之前）→ 开机第一屏就是随机的，不会有固定三句的空窗期。
    quoteInitRandomSlots();
    // ★ 2026-12-14 UI 刷新任务（core 0）：所有周期性重绘都放这里，
    //   core 1 留给 radio 音频链路（fetch/decode/write，prio 5/5/7），
    //   避免推屏长阻塞把音频挤到断粮（实测卡顿 4.58 秒）。
    xUiMutex = xSemaphoreCreateRecursiveMutex();
    if (xUiMutex) {
        BaseType_t ok = xTaskCreatePinnedToCore(uiRadioTask, "ui_radio", 8192,
                                                 nullptr, 2, nullptr, 0);
        Serial.printf("[ui] UI 任务 core0 启动=%d\n", (int)ok);
    }
    // ★★★ 2026-12-23【关键】在 radioInit() 之前就把 TLS 内存路由准备好 ★★★
    //   【为什么必须在这个位置】
    //     radio 开机后不久就会尝试 HTTPS 接入点。若此时 mbedtls 分配器还没换掉，
    //     握手缓冲（16KB×2）会向内部 SRAM 申请 → 内部 SRAM 不足
    //     → radio 报 (-32512) SSL - Memory allocation failed
    //     → radio 降级 HTTP(80) 并反复切台重连
    //   【装上之后】
    //     radio 与设备端自取共用同一套「mbedtls 全部分配走 PSRAM」的策略，
    //     两边的 TLS 都不再吃内部 SRAM → 内部 SRAM 的 DMA 子池留给 esp-sha 与 i2c。
    //   【幂等】重复调用无副作用。
    aiFetchPrepareTls();
    // ★★★ 2026-12-25【AP 配网模式关闭电台】★★★
    //   apMode 标志要等到下面 WiFi 连接段才由 enterApModeNow() 置位，
    //   而 radioInit() 在此之前，所以这里提前读一次 NVS 判断。
    //   radio 三任务栈 + 运行时缓冲会吃掉约 76KB 内部 SRAM（ESP32-S3 的
    //   FreeRTOS 栈不能放 PSRAM），导致配网网页 GET/POST 间歇失败。
    //   仅在 cfg.apMode 为真时跳过电台初始化；正常启动（STA）路径完全不变，
    //   radioInit() / radioSetVolume() 照旧执行，播放功能零影响。
    DeviceConfig cfgPre; configLoad(cfgPre);
    if (cfgPre.apMode) {
        Serial.println("[ap] 配网模式：跳过电台初始化（把内部 SRAM 让给网页服务）");
    } else {
        // 网络电台：一次性预分配缓冲 + 重装 I2S（官方 DMA 缓冲仅 20ms，是断断续续的根因）
        radioInit();
        radioSetVolume(sVolume);   // 软件音量（K10 板无数字音量寄存器）
    }
    // AHT20 初始化：用 DFRobot_AHT20 原始类（无库自带后台任务），
    // 开机一次性初始化；失败不阻塞，后续按 B 时重试。
    { uint8_t st = aht20.begin();
      Serial.printf("[aht20] init status=%u (0=OK)\n", (unsigned)st);
      aht20Inited = (st == 0); }
    configTime(GMT_OFFSET_SEC, GMT_OFFSET_SEC, NTP_SERVER_1, NTP_SERVER_2);
    DeviceConfig cfg; configLoad(cfg); themeIndex = cfg.theme;
    // ★ 2026-12-24：主题数从 15 增到 20，NVS 里存的值做一次边界钳制，
    //   避免外部写坏 NVS 导致 THEMES[] 越界读（themeIndex 用作数组下标）。
    if (themeIndex < 0 || themeIndex >= THEME_COUNT) themeIndex = 0;
    // ★ 2026-12-24【开机自动换一款】：从 NVS 读回开关。
    sThemeAuto = (cfg.themeAuto != 0);
    Serial.printf("[theme] boot idx=%d %s auto=%d\n",
                  themeIndex, THEMES[themeIndex].name, (int)sThemeAuto);
    // ★ 2026-12-24【开机上电就换】：开关打开时，在当前主题基础上向下顺序换一款。
    //   不做任何日期计算（用户明确要求「不上算每日」），也不弹主题名提示
    //   （一上电就闪屏不好看）。换完立刻落盘，下次开机在此基础上再 +1。
    if (sThemeAuto) {
        themeStepNextOnBoot();
        Serial.printf("[theme] boot auto-step -> idx=%d %s\n",
                      themeIndex, THEMES[themeIndex].name);
    }
    // ★ 2026-12-22：开机即判定「设备端能不能自取」（配了 DeepSeek/MiniMax Key）。
    //   决定 AI 屏在还没取到数时显示「等待设备获取」还是「未配 API Key，请配置」。
    s_aiSelfCapable = (cfg.dsKey.length() > 0 || cfg.mmKey.length() > 0);
    // ★ 2026-12-17 运行时有序台单：一次性装载
    //   radioLoadStations() 内部会：
    //     ① 从 NVS(namespace "radio", key "custom") 读回自建台；
    //     ② 从 NVS(key "order") 读回用户排好的顺序（脏数据自动回退默认顺序）；
    //     ③ 若 NVS 里还没有自建台 → 从老的 stationsJson（JSON 数组）导入一次，
    //        导入后立即转存到 NVS，此后以 NVS 为准（老机制只作存量入口）。
    radioLoadStations(cfg.stationsJson.c_str());
    k10.setScreenBackground(THEMES[themeIndex].bg);
    // NVS 里存了 apMode 标志（长按 A+B / 串口 ap 命令置的）→ 开机直接进 AP 模式。
    // 这样 WebServer 是在路由注册完之后才 begin，绑定的网卡正确，
    // AP 下的 192.168.4.1 网页才能真正访问到。
    if (cfg.apMode) {
        Serial.println("[wifi] apMode flag set -> AP mode at boot");
        enterApModeNow();
    } else if (strlen(cfg.ssid.c_str())>0) {
        WiFi.mode(WIFI_STA); WiFi.setSleep(false); WiFi.begin(cfg.ssid.c_str(),cfg.pass.c_str());
        unsigned long t0=millis();
        while (WiFi.status()!=WL_CONNECTED&&millis()-t0<15000) delay(200);
        // 二次确认：ESP32 在密码错误时可能短暂上报 WL_CONNECTED（DHCP 已拿到 IP
        // 但 802.11 认证未通过），随后又掉线 —— 若只看第一次状态会误判为「连上了」，
        // 设备于是既不进 AP 模式、也没有网络，用户直接失联。
        // 这里再等 3 秒复查，掉线就自动进 AP 模式，让人能连热点重新配网。
        if (WiFi.status()==WL_CONNECTED) {
            delay(3000);
            if (WiFi.status()!=WL_CONNECTED) {
                Serial.println("[wifi] connect dropped after 3s -> AP mode");
                WiFi.disconnect(true);
                enterApModeNow();
            } else {
                Serial.printf("[wifi] IP=%s RSSI=%d\n",WiFi.localIP().toString().c_str(),WiFi.RSSI());
            }
        } else {
            Serial.println("[wifi] connect failed -> AP mode");
            enterApModeNow();
        }
    } else enterApModeNow();
    // 自动发现服务：PC 端靠它找到设备，IP 变了也不用改 PC 配置
    if (WiFi.status()==WL_CONNECTED) startDiscovery();
    // AP 模式诊断：把 httpd 实际监听的 socket 信息打出来，
    // 以及从设备内部请求 192.168.4.1 能否成功（自检网页服务是否真的活着）。
    if (apMode) {
        Serial.printf("[ap] server begun, apip=%s localip=%s\n",
                      WiFi.softAPIP().toString().c_str(),
                      WiFi.localIP().toString().c_str());
        delay(1500);
        HTTPClient hc; hc.setTimeout(5000);
        hc.begin("http://192.168.4.1/api/health");
        int code = hc.GET();
        Serial.printf("[ap] selfcheck http=%d\n", code);
        if (code > 0) { String b = hc.getString(); Serial.printf("[ap] body=%s\n", b.substring(0,140).c_str()); }
        hc.end();
    }
    server.on("/",HTTP_GET,handleIndex);
    server.on("/api/health",HTTP_GET,handleHealth);
    server.on("/api/hermes",HTTP_POST,handleHermes);
    server.on("/api/workbuddy",HTTP_POST,handleWorkBuddy);
    server.on("/api/ai",HTTP_POST,handleAi);
    server.on("/api/status",HTTP_POST,handleStatus);
    server.on("/api/quote",HTTP_POST,handleQuote);
    server.on("/setup",HTTP_GET,handleSetup);
    // ★ 2026-12-17 电台管理 API
    server.on("/api/radio/list",HTTP_GET,handleRadioList);
    // ★ 2026-12-18 PC 拉流歌词：当前台（极轻量）+ 歌词推送/查询
    server.on("/api/current",HTTP_GET,handleRadioCurrent);
    server.on("/api/lyrics",HTTP_POST,handleLyrics);
    server.on("/api/lyrics",HTTP_GET,handleLyricsGet);
    server.on("/api/radio/add",HTTP_POST,handleRadioAdd);
    server.on("/api/radio/delete",HTTP_POST,handleRadioDelete);
    server.on("/api/radio/move",HTTP_POST,handleRadioMove);
    server.on("/api/radio/restore",HTTP_POST,handleRadioRestore);
    server.on("/api/config",HTTP_POST,handleConfigSave);
    server.on("/api/pcconfig",HTTP_POST,handlePcConfigSave);
    server.on("/api/pcconfig",HTTP_GET,handlePcConfigGet);
    server.on("/api/wifi",HTTP_POST,handleWifiSave);
    // enterApMode() 可能已经 begin 过（AP 启动路径），这里统一 close 再 begin，
    // 保证路由注册完且只监听一次。
    server.close();
    server.begin();
    // 网络获取移到独立任务（netTask）：HTTPS 失败重试会阻塞 40~60s，
    // 若放在 setup/loop 里会导致屏幕不刷新、按键无响应（用户误以为死机）
    { time_t now=time(nullptr); struct tm tmL; localtime_r(&now,&tmL); gQuoteHour=tmL.tm_hour; }
    updateLunarTerm();   // 农历/节气的时区依赖 NTP，放在联网之后算
    Serial.printf("[lunar] %s%s  term=%s\n", gGanzhi, gLunar, gSolarTerm);
    statusLog("系统启动");
    checkEnvScreenWidth();   // 环境及说明屏的字宽自检
    checkHintLineWidth();    // 底部提示行的排版自检（真实占宽 + 间距）
    // 字宽自检：16px 字体的 ASCII 宽度来自字库芯片表，离线无法推算，开机打印一次
    { const char *probe[] = {"Token 48k", "模型 MiniMax M2.7", "模型 MiniMax M3.1",
                             "HERMES", "WORKBUDDY", "待办 3", "会话 6",
                             "剩余 92%", "周窗口 77%  重置 4D9H"};   // 末两项=AI 屏 MiniMax 行
      for (unsigned i = 0; i < sizeof(probe)/sizeof(probe[0]); i++)
          Serial.printf("[w16] '%s' = %dpx\n", probe[i], fontW16(probe[i]));
      // 关键字符的字宽：空格和 % 若为 0 会导致字段粘连 / 百分号看不见
      Serial.printf("[w16] space=%d percent=%d digit='9'=%d\n",
                    ASCII_GetInterval(' ', ASCII_12_A),
                    ASCII_GetInterval('%',  ASCII_12_A),
                    ASCII_GetInterval('9',  ASCII_12_A));
      // 缓冲区截断自检：中文 3 字节/字，缓冲区过小会把模型名截断
      char small[16], big[40];
      snprintf(small, sizeof(small), "模型 %s", "MiniMax M2.7");
      snprintf(big,   sizeof(big),   "模型 %s", "MiniMax M2.7");
      Serial.printf("[buf] 16字节='%s'(%d)  40字节='%s'(%d)\n",
                    small, (int)strlen(small), big, (int)strlen(big));
    }
    // ★★★ 2026-12-13 崩溃根治：netTask 绑到 core1 ★★★
    //   【实测铁证】logs_repro_toggle.log：
    //     E task_wdt: Task watchdog got triggered.
    //        - IDLE (CPU 0)
    //        Tasks currently running: CPU 0: net
    //     → 任务名 "net" 就是本工程 netTask（main.cpp:2650）。
    //     xTaskCreate 不绑核 → 落在 core0 → 开机时它连续跑
    //     fetchWeather + quoteFetch + newsFetch（3 个 HTTPS 请求）
    //     → DNS/TLS 握手把 core0 占满 → IDLE 任务得不到运行
    //     → 任务看门狗超时 → 整机硬复位（用户看到的「无声时必崩溃」）。
    //
    //   【为什么「无声时」才崩】netTask 开机立刻跑 HTTPS，
    //     而电台通常也是这时开始播放；网络一好就开始拉数据，
    //     core0 被占满的窗口恰好覆盖「还没出声」的那几秒。
    //
    //   【修法】绑到 core1，与电台三任务（fetch/decode/write）同核。
    //     core1 归我们自己的任务，core0 留给 WiFi 协议栈的 IDLE。
    //
    // 【栈大小】14336：AI 用量自取要在本任务里同步跑 mbedtls TLS 握手，
    //   需要与 radio 的 radioFetchTask（RADIO_FETCH_STACK = 16384，实测栈余量 6980）
    //   同量级的栈。
    //   ★ 2026-12-23：从 12288 提到 14336。
    //     依据：aiFetchRunInline 实测在 16384 栈下【栈余量 8904 字节】
    //     （即峰值占用约 7.5KB）→ 14336 仍余约 6.8KB，足够。
    //   ★ 但本任务是在【WiFi 已连上】之后才创建的 —— 此时内部 SRAM 已被自编 lwIP
    //     的两块 32768 缓冲切碎（实测最大连续块只剩 7~32KB，波动大）。
    //     → 直接申请 14336 有可能失败（pdFAIL）→ 整个网络功能全废。
    //   → 用【回落】：14336 → 12288 → 8192，谁成功用谁。
    {
        static const uint32_t kStackTry[] = {14336, 12288, 8192};
        for (unsigned i = 0; i < sizeof(kStackTry)/sizeof(kStackTry[0]); i++) {
            if (xTaskCreatePinnedToCore(netTask, "net", kStackTry[i], NULL, 1, NULL, 1) == pdPASS) {
                break;
            }
        }
    }

    // ★★★ 2026-12-23：AI 用量自取【不再单独建任务】★★★
    // 【为什么】
    //   ① FreeRTOS 任务栈由 pvPortMalloc 分配 → IDF 实现是
    //      heap_caps_malloc(size, MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)
    //      → 栈必须落在【内部 SRAM】且要求【一块连续的】内存。
    //      实测：
    //        自取时刻（WiFi 已连上）：内部 SRAM 最大连续块只有 ~7.6KB ✘
    //      连续块从 69KB 掉到 7.6KB，是因为自编 lwIP 把 TCP_SND_BUF/TCP_WND
    //      都调到了 32768 → 两块 32KB 缓冲把内部 SRAM 切碎。
    //   ② 更好的做法是【把 netTask 的栈提到 14336，自取直接在 netTask 里同步执行】。
    //      → 零常驻额外内存、零新建任务，且栈用量与 radio 的 TLS 场景同量级。
}

// ===== 串口命令：设备失联时的最后救赎手段 =====
// 通过 USB 串口（115200）直接改 WiFi，不必依赖网页（网页在没网/密码错时打不开）。
// 命令格式（以换行结尾）：
//   wifi <ssid> <pass>        设置 WiFi 并保存到 Flash（不重启）
//   wifi clear                清除已保存的密码（连开放网络）
//   wifisave                  保存当前 ssid/密码并重启
//   status                    打印当前状态
// 用途：网页填错密码导致失联时，用串口一条命令就能救回来。
static void serialCmdLoop() {
    static char buf[160]; static uint8_t n = 0;
    // ★ 模拟流模式（dlsim）：串口此刻是【二进制音频数据通道】，绝不能按行解析，
    //   否则音频字节里的 0x0A 会被当成命令换行，命令解析会彻底错乱。
    if (radioOfflineActive()) { radioOfflineFeed(); return; }
    while (Serial.available()) {
        char c = (char)Serial.read();
        if (c == '\r') continue;
        if (c != '\n') {
            if (n < sizeof(buf) - 1) buf[n++] = c;
            continue;
        }
        buf[n] = 0; n = 0;
        if (buf[0] == 0) continue;
        Serial.printf("[cmd] %s\n", buf);
        if (strncmp(buf, "wifi ", 5) == 0) {
            char ssid[64] = {0}, pass[64] = {0};
            const char *p = buf + 5;
            int i = 0; while (*p && *p != ' ' && i < 63) ssid[i++] = *p++;
            ssid[i] = 0; while (*p == ' ') p++;
            i = 0; while (*p && *p != ' ' && i < 63) pass[i++] = *p++;
            pass[i] = 0;
            DeviceConfig cfg; configLoad(cfg);
            if (ssid[0]) cfg.ssid = ssid;
            if (strcmp(pass, "clear") == 0) cfg.pass = "";
            else if (pass[0]) cfg.pass = pass;
            cfg.apMode = 0;   // 串口设完 WiFi 顺手清掉「开机进 AP」标志，
                              // 这样 wifisave 重启后直接回到 STA，不用再长按 A+B
            configSave(cfg);
            Serial.printf("[cmd] saved ssid=%s pass=%d (执行 wifisave 重启生效)\n",
                          cfg.ssid.c_str(), (int)(cfg.pass.length() > 0));
        } else if (strcmp(buf, "wifisave") == 0) {
            Serial.println("[cmd] rebooting...");
            delay(300); ESP.restart();
        } else if (strcmp(buf, "status") == 0) {
            DeviceConfig cfg; configLoad(cfg);
            Serial.printf("[cmd] ssid=%s ip=%s mode=%s\n", cfg.ssid.c_str(),
                          WiFi.localIP().toString().c_str(),
                          apMode ? "AP" : "STA");
        } else if (strcmp(buf, "page") == 0 || strncmp(buf, "page ", 5) == 0) {
            // ★ 调试用：远程切页（实机无人值守时也能把电台页拉出来看排版）
            //   page home | page radio | page ai | page status | page 0..3
            const char *a = (buf[4] == ' ') ? buf + 5 : "";
            int p = PAGE_HOME;
            if (a[0]) {
                if      (!strcmp(a, "home"))   p = PAGE_HOME;
                else if (!strcmp(a, "radio"))  p = PAGE_RADIO;
                else if (!strcmp(a, "ai"))     p = PAGE_AI;
                else if (!strcmp(a, "status")) p = PAGE_STATUS;
                else                           p = atoi(a);
            }
            if (p < 0 || p >= PAGE_COUNT) p = PAGE_HOME;
            page = (Page)p;
            requestFullRedraw();
            Serial.printf("[cmd] page=%d\n", (int)page);
        } else if (strcmp(buf, "theme") == 0 || strncmp(buf, "theme ", 6) == 0) {
            // 远程切主题（与长按 A 走同一条路径）：theme [序号]
            //   theme      → 下一款
            //   theme 7    → 跳到第 8 款（序号从 0 开始，与网页下拉一致）
            const char *a = (buf[5] == ' ') ? buf + 6 : "";
            int t;
            if (a[0]) {
                t = atoi(a);
                if (t < 0 || t >= THEME_COUNT) {
                    Serial.printf("[cmd] theme idx %d out of range (0..%d)\n", t, THEME_COUNT - 1);
                    t = themeIndex;
                }
            } else {
                t = (themeIndex + 1) % THEME_COUNT;
            }
            applyThemeIndex(t, true);                   // ★ 与长按 A 一致：换底色+落盘+显示主题名
            requestFullRedraw();
            Serial.printf("[cmd] theme=%d %s\n", themeIndex, THEMES[themeIndex].name);
        } else if (strcmp(buf, "themeauto") == 0 || strncmp(buf, "themeauto ", 10) == 0) {
            // ★ 2026-12-24 开机自动换一款的开关
            //   themeauto       → 打印当前状态
            //   themeauto on|1  → 开启（每次开机换下一款）
            //   themeauto off|0 → 关闭（固定用当前主题）
            const char *a = (buf[9] == ' ') ? buf + 10 : "";
            if (a[0]) {
                bool on = (strcmp(a, "on") == 0 || strcmp(a, "1") == 0 ||
                           strcmp(a, "ON") == 0);
                sThemeAuto = on;
                DeviceConfig cfg; configLoad(cfg);
                cfg.themeAuto = on ? 1 : 0;
                configSave(cfg);
                Serial.printf("[cmd] themeauto=%d\n", (int)sThemeAuto);
            } else {
                Serial.printf("[cmd] themeauto=%d cur=%d %s\n",
                              (int)sThemeAuto, themeIndex, THEMES[themeIndex].name);
            }
        } else if (strcmp(buf, "ap") == 0) {
            // 远程进入 AP 配网模式：不用长按按键，接上串口敲一条命令即可。
            // 用于「WiFi 密码填错 / 想换网 / 想用网页改配置」的场景。
            Serial.println("[cmd] entering AP mode, open 192.168.4.1");
            requestApMode();
        } else if (strcmp(buf, "radio") == 0 || strcmp(buf, "rplay") == 0 ||
                   strcmp(buf, "rstop") == 0 || strcmp(buf, "rnext") == 0 ||
                   strncmp(buf, "rsel ", 5) == 0 ||                    strcmp(buf, "rmem") == 0 ||
                   strcmp(buf, "rt") == 0 ||
                   strcmp(buf, "rlay") == 0 ||
                   strncmp(buf, "rurl ", 5) == 0) {
            // 电台调试命令：
            //   radio          打印当前状态
            //   rplay / rstop  播放 / 停止
            //   rnext / rsel N 下一台 / 跳到第 N 台（台号与屏幕一致，从 1 开始）
            //   rmem           打印内存水位
            // 注意：这里必须逐条列出命令，旧的守卫 strncmp(buf,"radio",5)==0
            // 只匹配 "radio" 开头，导致 rplay/rstop/rnext/rsel/rmem 全被吞进 else
            // 打印 unknown，电台子命令实际从来没被派发过。
            if (strcmp(buf, "radio") == 0) {
                RadioInfo ri = radioInfo();
                Serial.printf("[cmd] radio: %s 台=%d/%d %s hz=%u ch=%u kbps=%u layer=%u i2s=%u\n",
                              radioStateText(), ri.index + 1, ri.total,
                              radioName(ri.index), ri.sampleRate, ri.channels, ri.bitrateKbps,
                              ri.layer, ri.i2sHz);
                Serial.printf("[cmd]   收=%u 帧=%u 缓冲=%ums 网络=%ukbps 重连=%u 断流=%u 纠错=%u 失败=%u http=%d %s\n",
                              (unsigned)ri.bytesIn, (unsigned)ri.framesOut, ri.pcmMs,
                              (unsigned)ri.netKbps, (unsigned)ri.reconnects, (unsigned)ri.underruns,
                              (unsigned)ri.resyncs, ri.failCount, ri.httpCode, ri.err);
                // 字宽诊断：右栏只有 RADIO_COL_W 宽，放不下的文案会被裁掉
                Serial.printf("[cmd]   字宽(栏宽=%d) '网络 525kbps'=%d '网络 850kbps'=%d"
                              " '网络 572Mbps'=%d '网络 572Mb'=%d '网络 572M'=%d '电台 135/135'=%d\n",
                              RADIO_COL_W,
                              fontW16("网络 525kbps"), fontW16("网络 850kbps"),
                              fontW16("网络 572Mbps"), fontW16("网络 572Mb"),
                              fontW16("网络 572M"), fontW16("电台 135/135"));
            } else if (strcmp(buf, "rplay") == 0) {
                radioPlay();
            } else if (strncmp(buf, "rurl ", 5) == 0) {
                // 直接播任意 URL（调试新台源）：rurl https://.../stream
                bool ok = radioPlayUrl(buf + 5, "调试台");
                Serial.printf("[cmd] rurl %s\n", ok ? "开始播放" : "失败");
            } else if (strcmp(buf, "rstop") == 0) {
                radioStop();
            } else if (strcmp(buf, "rnext") == 0) {
                radioNext();
            } else if (strcmp(buf, "rmute") == 0) {
                // 静音开关：2026-12-14 起长按 B 改为播放/停止，
                // 静音改由串口命令触发（toggleMute 保留，避免功能丢失）
                toggleMute();
            } else if (strncmp(buf, "rsel ", 5) == 0) {
                int n = atoi(buf + 5);
                if (n < 1) n = 1;
                radioSetIndex(n - 1);              // 屏幕显示从 1 开始，这里保持一致
                Serial.printf("[cmd] rsel → 台 %d/%d %s\n", n, radioCount(),
                              radioName(radioIndex()));
            } else if (strcmp(buf, "rmem") == 0) {
                Serial.printf("[cmd] 内部堆 free=%u 最大连续块=%u 内部free=%u 最大块=%u PSRAM=%u\n",
                              (unsigned)ESP.getFreeHeap(),
                              (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                              (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                              (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                              (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
            } else if (strcmp(buf, "rlay") == 0) {
                // 电台页排版诊断：打印各行文案的实际像素宽 vs 可用宽
                const int lw = RADIO_AI_LW - 4, rw = RADIO_AI_RW - 4;
                char r5h[24], rwk[24], bal[32];
                fmtResetShortCN(ai.minimax.reset5h,  r5h, sizeof(r5h));
                fmtResetShortCN(ai.minimax.resetWeek, rwk, sizeof(rwk));
                fmtBalanceCN(ai.deepseek.balance, bal, sizeof(bal));
                char segW[16], segP[16];
                snprintf(segW, sizeof(segW), "周");
                snprintf(segP, sizeof(segP), "余%s%%", ai.minimax.winWeek);
                Serial.printf("[cmd] 左块 x=%d..%d 文字区=%d\n",
                              RADIO_AI_LX, RADIO_AI_LX + RADIO_AI_LW, lw);
                Serial.printf("[cmd] 左行1 'MINIMAX剩余%s%%'=%d(限%d)\n",
                              ai.minimax.win5h, fontW16("MINIMAX剩余90%"), lw);
                Serial.printf("[cmd] 左行2 '5小时'(%d)+12+'%s'(%d)=%d(限%d)\n",
                              fontW16("5小时"), r5h, fontW16(r5h),
                              fontW16("5小时") + 12 + fontW16(r5h), lw);
                int wW = fontW16(segW), wP = fontW16(segP), wR = fontW16(rwk);
                int gap3 = (lw - wW - wP - wR) / 2; if (gap3 < 3) gap3 = 3;
                Serial.printf("[cmd] 左行3 '%s'(%d) +%d+ '%s'(%d) +%d+ '%s'(%d) =%d(限%d)\n",
                              segW, wW, gap3, segP, wP, gap3, rwk, wR,
                              wW + wP + wR + 2 * gap3, lw);
                Serial.printf("[cmd] 右块 x=%d..%d 文字区=%d 名称'DEEPSEEK'=%d 金额'%s'=%d\n",
                              RADIO_AI_RX, RADIO_AI_RX + RADIO_AI_RW, rw,
                              fontW16("DEEPSEEK"), bal, fontW16(bal));
                // 典型值
                const char *tip2 = "5小时  3时47分";
                const char *tip3 = "周 余71% 4天23时";
                Serial.printf("[cmd] 典型值: '%s'=%d  '%s'=%d  '31.44元'=%d(限%d) 最坏'100.00元'=%d\n",
                              tip2, fontW16(tip2), tip3, fontW16(tip3),
                              fontW16("31.44元"), rw, fontW16("100.00元"));
                // 日期行
                time_t now = time(nullptr);
                struct tm tmv;
                localtime_r(&now, &tmv);
                static const char *wkd[] = {"日","一","二","三","四","五","六"};
                char ds[48], wtxt[12];
                snprintf(ds, sizeof(ds), "%d年%02d月%02d日",
                         tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
                snprintf(wtxt, sizeof(wtxt), "星期%s", wkd[tmv.tm_wday]);
                const char *mp = strchr(gLunar, '月');
                int lwid = mp ? fontW16(mp + 1) : 0;
                int ww = fontW16(wtxt);
                Serial.printf("[cmd] 日期'%s'(%d) x=%d..%d  农历日'%s'(%d) x=%d  星期'%s'(%d) x=%d..%d\n",
                              ds, fontW16(ds), RADIO_SIDE_X, RADIO_SIDE_X + fontW16(ds),
                              mp ? mp + 1 : "-", lwid, RADIO_SIDE_RIGHT - ww - (lwid ? lwid + 6 : 0),
                              wtxt, ww, RADIO_SIDE_RIGHT - ww, RADIO_SIDE_RIGHT);
                // 天气行五要素
                char cCity[16], cTemp[16], cMM[16], cWx[16], cAqi[16];
                if (isnan(weather.temp) || isinf(weather.temp)) {
                    snprintf(cCity, sizeof(cCity), "--"); cTemp[0] = 0; cMM[0] = 0;
                } else {
                    snprintf(cCity, sizeof(cCity), "%s", CITY_NAME);
                    snprintf(cTemp, sizeof(cTemp), "%.0f\u00b0", weather.temp);
                    snprintf(cMM, sizeof(cMM), "%.0f\u00b0/%.0f\u00b0", weather.todayMin, weather.todayMax);
                }
                snprintf(cWx, sizeof(cWx), "%s", weatherText(weather.code));
                snprintf(cAqi, sizeof(cAqi), "AQI %d", weather.aqi);
                const char *sg[5] = { cCity, cTemp, cMM, cWx, cAqi };
                int ww5[5], sum5 = 0;
                for (int i = 0; i < 5; i++) { ww5[i] = fontW16Wx(sg[i]); sum5 += ww5[i]; }
                int gp = (RADIO_SIDE_RIGHT - RADIO_SIDE_X - sum5) / 4; if (gp < 2) gp = 2;
                Serial.printf("[cmd] 天气: '%s'(%d) '%s'(%d) '%s'(%d) '%s'(%d) '%s'(%d) 间隙=%d 合计=%d(限%d)\n",
                              cCity, ww5[0], cTemp, ww5[1], cMM, ww5[2], cWx, ww5[3], cAqi, ww5[4],
                              gp, sum5 + 4 * gp, RADIO_SIDE_RIGHT - RADIO_SIDE_X);
                Serial.printf("[cmd] 度号: 自建字库下标=%d 步进宽=%d  '3°/5°'宽=%d(旧16px字库算法=%d)\n",
                              wxIndex(0xB0), degWxWidth(),
                              fontW16Wx("3\u00b0/5\u00b0"), fontW16("3\u00b0/5\u00b0"));
                Serial.printf("[cmd] 几何: 时间块 %d..%d  日期行 y=%d  天气行 y=%d  AI顶=%d\n",
                              RADIO_TIME_Y, RADIO_TIME_Y + 24,
                              RADIO_SIDE_Y1, RADIO_SIDE_Y2, RADIO_AI_TOP);
            } else if (strcmp(buf, "rt") == 0) {
                // 传输层 A/B 对照：Arduino WiFiClient  vs  原生 lwIP socket
                Serial.println("[cmd] rt 传输层 A/B 对照（约需 12 秒）");
                radioDiagSpeed();
            } else {
                Serial.println("[cmd] radio 用法: radio | rplay | rstop | rnext | rsel N | rmem");
            }
        } else if (strcmp(buf, "aexp") == 0) {
            // 诊断：模拟「AI 推送已过期」（灌假数据 + 时间拨到 3 分钟前）
            //   预期：uiRadioTask 检测到 新鲜→过期 跃迁 → 整页重绘 → 底部恢复 7 行新闻
            aiInjectStaleForDiag();
            gAiWasFresh = true;      // 强制让 core0 检测到「新鲜 → 过期」跃迁
            Serial.printf("[cmd] aexp: 已注入过期数据 valid=%d fresh=%d age=%lums\n",
                          (int)ai.valid, (int)aiIsFresh(),
                          (unsigned long)(millis() - ai.updatedMs));
        } else if (strcmp(buf, "afrs") == 0) {
            // 诊断：把 AI 数据改成「刚刚收到」→ 应立刻切回 3 行 + AI 板块
            aiInjectStaleForDiag();
            ai.updatedMs = millis();
            Serial.printf("[cmd] afrs: 已刷新为新鲜数据 valid=%d fresh=%d\n",
                          (int)ai.valid, (int)aiIsFresh());
            requestFullRedraw();
        } else if (strcmp(buf, "hq") == 0) {
            // 诊断（只读，不改任何逻辑、不含 HTTP）：按【现有渲染逻辑】模拟首页汤区，
            //   报告第 4 行实际显示的是什么、来源是谁。
            //   ★ 与 renderHome() 的填充顺序一致：Q1 → Q2 → Q3 → 热搜。
            //   ★ 缓冲只有 512B（单块复用）—— 诊断代码不能撑大 .bss（红线 +2KB）。
            //   ★ 省略项：显示层去重、sTip/本地词库兜底（两者都只会让鸡汤少占行，
            //     即【更可能】让热搜上第 4 行，结论方向不变）。
            static char hbuf[4][128];
            const char *srcs[4] = { sQuote, sQuote2, sQuote3, sNews };
            const char *tags[4] = { "鸡汤1", "鸡汤2", "鸡汤3", "热搜"  };
            Serial.printf("[hq] 热搜写入至今 %lums\n", (unsigned long)(millis() - sHotUpdatedMs));
            int nShown = 0;
            bool hotShown = false;
            for (int i=0;i<4;i++) {
                if (!srcs[i][0]) continue;
                int r = wrapByWidth(srcs[i], &hbuf[0][0], 4, 128, nullptr, nullptr);
                Serial.printf("[hq] %s(%d行): %s\n", tags[i], r, srcs[i]);
                for (int j=0;j<r;j++) {
                    if (i == 3) {                       // 热搜：nShown<=3 才画在第 4 行
                        if (nShown <= 3) {
                            Serial.printf("[hq]   行%d <- 热搜  : %s\n", nShown+1, hbuf[j]);
                            nShown++; hotShown = true;
                        }
                        break;
                    }
                    if (nShown >= 4) continue;
                    Serial.printf("[hq]   行%d <- %-6s: %s\n", nShown+1, tags[i], hbuf[j]);
                    nShown++;
                }
            }
            Serial.printf("[hq] 结论：第 4 行 = %s\n",
                          hotShown ? "热搜" : (nShown>=4 ? "鸡汤（热搜被挤掉）" : "空"));
        } else if (strcmp(buf, "ailay") == 0) {
            // 诊断（只读、不改逻辑）：AI 屏新布局的排版核算
            //   左栏 MINIMAX 双环 + 右栏 DEEPSEEK / GEMINI 的每行宽度 vs 可用宽
            char r5[24], rw2[24], bal[32], tod[32], val[12];
            fmtResetShortCN(ai.minimax.reset5h,  r5, sizeof(r5));
            fmtResetShortCN(ai.minimax.resetWeek, rw2, sizeof(rw2));
            fmtBalanceCN(ai.deepseek.balance, bal, sizeof(bal));
            if (ai.deepseek.today[0]) fmtBalanceCN(ai.deepseek.today, tod, sizeof(tod));
            else                      snprintf(tod, sizeof(tod), "--");
            const int L_X = 4, L_W = 116, R_X = 122, R_W = 114;
            const int RX = R_X + 3 + 6, RW = R_X + R_W - 4 - RX;
            const int RING_CX = L_X + 4 + RING_OUTER, LAB_MIN_X = RING_CX + RING_OUTER + 2;
            const int LAB_RIGHT = L_X + L_W, LAB_AVAIL = LAB_RIGHT - LAB_MIN_X;
            Serial.printf("[cmd] 左栏 x=%d..%d  环心x=%d y=207/261  标签左x=%d 右边界=%d 可用宽=%d\n",
                          L_X, L_X + L_W, RING_CX, LAB_MIN_X, LAB_RIGHT, LAB_AVAIL);
            Serial.printf("[cmd] 环心 '用量'16px(%d) 百分比16px'100%%'(%d) 环内径=%d 环宽=%d 用量y=cy-13 百分比y=cy-1 行距12\n",
                          fontW16("用量"), fontW16("100%"),
                          (RING_OUTER - RING_STROKE) * 2, RING_STROKE);
            Serial.printf("[cmd] 环右 '5h窗口'(%d) '周窗口'(%d)  当前'剩%s'(%d) '剩%s'(%d)\n",
                          fontW16("5h窗口"), fontW16("周窗口"),
                          r5, fontW16(r5), rw2, fontW16(rw2));
            Serial.printf("[cmd] 环右最坏值 '剩5时59分'(%d) '剩4天23时'(%d) 限=%d 余量=%d\n",
                          fontW16("剩5时59分"), fontW16("剩4天23时"), LAB_AVAIL,
                          LAB_AVAIL - fontW16("剩4天23时"));
            Serial.printf("[cmd] 右栏 x=%d..%d 文字区=%d（竖条3 + 间隙6）\n",
                          R_X, R_X + R_W, RW);
            Serial.printf("[cmd] DS行1 'DEEPSEEK'(%d)  DS行2 '余额 %s'(%d) '余额最坏100.00元'(%d)\n",
                          fontW16("DEEPSEEK"), bal, fontW16("余额 31.44元"),
                          fontW16("余额 100.00元"));
            Serial.printf("[cmd] DS行3 '今日 0.00元'(%d)  DS行4 '请求 -- Token --'(%d)\n",
                          fontW16("今日 0.00元"), fontW16("请求 -- Token --"));
            Serial.printf("[cmd] GM行1 'GEMINI'(%d)+'手填额度'(%d)=%d  行2 '余额 --'(%d)  行3 '网页 /setup 修改'(%d)\n",
                          fontW16("GEMINI"), fontW16("手填额度"),
                          fontW16("GEMINI") + fontW16("手填额度"),
                          fontW16("余额 --"), fontW16("网页 /setup 修改"));
            snprintf(val, sizeof(val), "%d%%", 100);
            int _r5 = aiPct(ai.minimax.win5h), _rW = aiPct(ai.minimax.winWeek);
            Serial.printf("[cmd] 当前用量 5h=%d%% 周=%d%% 环内百分比 '%s'(%d) '用量'(%d) 来源=%s\n",
                          (_r5 < 0) ? -1 : (100 - _r5),
                          (_rW < 0) ? -1 : (100 - _rW),
                          val, fontW16(val), fontW16("用量"),
                          ai.srcFromSelf ? "自取" : "推送");
        } else if (strncmp(buf, "rvol ", 5) == 0) {
            // 直接设定音量（0..100），用于验证 0% 是否真静音
            int v = atoi(buf + 5);
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            sVolume = (uint8_t)v;
            radioSetVolume(sVolume);
            radioRequestVolDiag();   // 打印缩放后 PCM 峰值：0% 时必须为 0
            Serial.printf("[cmd] rvol → %u%% (g_volume=%u)\n",
                          (unsigned)sVolume, (unsigned)radioVolume());
        } else if (strcmp(buf, "nlist") == 0) {
            // 诊断：只【打印】当前新闻池，不发任何网络请求、不触发重绘。
            //   ★ 绝不能在这里调 newsFetch()（含 HTTP）——在 loopTask 同步调会
            //     阻塞按键，且与 netTask 并发操作共享 plainClient 会搅坏
            //     WiFi 连接状态（全网 DNS 失败）。2026-12-16 已踩过这个坑。
            Serial.printf("[cmd] 新闻候选池 count=%d round=%u\n", sCandCount, (unsigned)sNewsRound);
            for (int i = 0; i < sCandCount; i++) {
                Serial.printf("[cmd]   %2d: %s  ||  %s\n", i + 1, sCandT[i], sCandS[i]);
            }
            Serial.printf("[cmd] 热搜行(sHot): %s\n", sHot);
            Serial.printf("[cmd] 游标起点(start)=%d\n",
                          sCandCount > 0 ? (int)(sNewsRound % (uint32_t)sCandCount) : 0);
        } else if (strcmp(buf, "rnet") == 0) {
            // 网络自愈（WiFi/DNS 失效）调试：
            //   rnet      打印当前网络状态
            //   rnet fix  手动触发一次网络自愈（重建 WiFi 关联）
            Serial.printf("[cmd] 网络自愈状态: heal=%u dnsFail=%u WiFi=%d IP=%s\n",
                          (unsigned)radioInfo().netHeal,
                          (unsigned)(WiFi.status() == WL_CONNECTED ? 0 : 1),
                          (int)WiFi.status(),
                          WiFi.localIP().toString().c_str());
            if (strncmp(buf, "rnet fix", 8) == 0) {
                Serial.println("[cmd] 手动触发网络自愈…");
                radioNetHealTrigger();
                Serial.printf("[cmd] 自愈后: WiFi=%d IP=%s\n",
                              (int)WiFi.status(),
                              WiFi.localIP().toString().c_str());
            }
        } else if (strncmp(buf, "par ", 4) == 0) {
            int n = atoi(buf + 4);
            radioSetPar(n);
        } else if (strncmp(buf, "hdr ", 4) == 0) {
            // 请求头模式对照：hdr 0=裸 1=Accept 2=Range 3=Accept+Range
            radioSetHdrMode(atoi(buf + 4));
        } else if (strncmp(buf, "aprot ", 6) == 0) {            // 接入点轮换开关：aprot 0=按原 URL 原样连接（可测 https）
            radioSetApRotate(atoi(buf + 6));
        } else if (strncmp(buf, "dlsim ", 6) == 0) {
            // ★ 模拟流：用串口替代网络，按指定速率灌入已知良好的 MP3 字节
            //   dlsim <字节数> [Bps]
            //   例：dlsim 128792 8000   → 模拟 8000 B/s 的 64kbps MP3 直播流
            uint32_t len = (uint32_t)strtoul(buf + 6, NULL, 10);
            uint32_t bps = 8000;
            const char *sp = strchr(buf + 6, ' ');
            if (sp) bps = (uint32_t)strtoul(sp + 1, NULL, 10);
            Serial.printf("[cmd] dlsim len=%u bps=%u\n", (unsigned)len, (unsigned)bps);
            radioOfflineStart(len, bps);
        } else {
            Serial.println("[cmd] unknown. 可用: wifi <ssid> <pass> | wifi clear | wifisave | status | ap | radio");
        }
    }
}

void loop() {
    // ★ 2026-12-17：HTTP 服务热重启（由 netTask / 电台自愈置位）
    //   只有 loopTask 会调 server.handleClient()，所以重启动作必须在这里做，
    //   否则会和正在处理请求的线程抢同一个监听套接字。
    if (g_httpRestartReq) {
        g_httpRestartReq = 0;
        server.begin();                 // WebServer::begin 内部先 close 再重新 listen
        Serial.printf("[http] ★ HTTP 服务已重启（监听端口 %d）\n", (int)HTTP_PORT);
    }
    // ★★★ 2026-12-13「颤抖时按键失灵」诊断：loopTask 心跳 ★★★
    //   按键由 pollButtons() 在 loop() 里轮询 → loop() 得不到 CPU = 按键失灵。
    //   打印【本轮 loop 的实际耗时】与【两次 loop 之间的间隔】：
    //   - 间隔应 ≈ 10ms（loop 末尾有 delay(10)）
    //   - 若间隔暴涨到几百 ms → loopTask 被高优先级任务饿死 → 实锤。
    static uint32_t s_loopLast = 0;
    static uint32_t s_loopMaxGap = 0;
    static uint32_t s_loopMaxWork = 0;
    static uint32_t s_loopTick = 0;
    static uint32_t s_segServer = 0, s_segPoll = 0, s_segRadio = 0;
    static uint32_t s_segUdp = 0, s_segRender = 0, s_segOther = 0;
    uint32_t now = millis();
    uint32_t workStart = esp_timer_get_time();
    if (s_loopLast) {
        uint32_t gap = now - s_loopLast;
        if (gap > s_loopMaxGap) s_loopMaxGap = gap;
    }
    s_loopLast = now;
    // ★ 分段计时：找出 loop 单轮那 9~11 秒到底卡在哪一段 ★
    uint32_t tSeg = esp_timer_get_time();
    server.handleClient();
    s_segServer += (uint32_t)(esp_timer_get_time() - tSeg); tSeg = esp_timer_get_time();
    pollButtons();
    s_segPoll += (uint32_t)(esp_timer_get_time() - tSeg); tSeg = esp_timer_get_time();
    serialCmdLoop();
    s_segOther += (uint32_t)(esp_timer_get_time() - tSeg); tSeg = esp_timer_get_time();
    radioTick(); // 刷新 RSSI 缓存（radio 任务不能直接调 WiFi API，会 panic）
    s_segRadio += (uint32_t)(esp_timer_get_time() - tSeg); tSeg = esp_timer_get_time();
    udpLoop();   // 回应 PC 端的自动发现广播
    s_segUdp += (uint32_t)(esp_timer_get_time() - tSeg); tSeg = esp_timer_get_time();
    if (gNetDirty) { gNetDirty = false; renderVersion++; }
    if (overlay!=OVERLAY_NONE&&millis()>overlayUntil){overlay=OVERLAY_NONE;requestFullRedraw();}
    // 覆盖页驻留期间每秒重绘一次：让传感器/电机读数、环境页温湿度光照保持实时刷新
    // （否则画面是"按 B 那一刻"的快照，8 秒内数值不会变）
    if (overlay!=OVERLAY_NONE){
        static uint32_t lastOvRefresh=0;
        if (millis()-lastOvRefresh>=1000){ lastOvRefresh=millis(); renderVersion++; }
    }
    // 电台页结构指纹检测（★ 2026-12-14）
    //   结构变了（换台/换状态/换主题/网络自愈文案变化）→ 请求整页重绘。
    //   整页重绘实际由 core0 的 UI 任务执行 → core1 不再被 260ms 的推屏阻塞。
    //   波形快刷、右栏刷新也都在 UI 任务里，core1 完全不碰画布。
    if (page==PAGE_RADIO && overlay==OVERLAY_NONE){
        static uint32_t lastRadioRefresh=0;
        if (millis()-lastRadioRefresh>=500){
            lastRadioRefresh=millis();
            char key[160];
            radioLayoutKey(key, sizeof(key));
            if (strcmp(key, sRadioKey)!=0){
                strncpy(sRadioKey, key, sizeof(sRadioKey)-1);   // 结构变了 → 整页重绘
                gUiFullRedraw = true;                           // 交由 core0 的 UI 任务执行
            }
        }
    } else {
        lastRadioKeyReset();                 // 离开电台页 → 下次进来强制整页重绘
    }
    // 网络获取已移到 netTask，主循环不再同步阻塞
    { time_t now=time(nullptr); struct tm tmL; localtime_r(&now,&tmL);
      gQuoteHour=tmL.tm_hour; }
    // ★ 网络状态轻量巡检（2026-12-17）：IP 变了 / 掉线了就打一行，便于事后复盘
    // ★★ 2026-12-18 升级为【网络事件侦测 + HTTP 监听自愈】：
    //   WebServer 的监听套接字是【一次性】的 —— WiFi 断线时 lwIP 会把接口
    //   关闭，监听 socket 随之失效；ESP32 自动重连后接口恢复，但 socket
    //   不会自己回来 → 【设备一切正常，网页却永远打不开】。
    //   这个场景在别人家里非常常见：路由器重启、AP 信号抖动、
    //   DHCP 租约到期被改派 IP…… 只要发生过一次断线就必须重开监听。
    //   → 这里每 2 秒采样一次 status / IP，检测到
    //      ① 掉线又回来   ② IP 变了
    //     就请求 loopTask 执行 server.begin() 重开监听。
    {
        static uint32_t s_lastNetDiag = 0;
        static String   s_lastIp;
        static int      s_lastWifi = -1;
        static bool     s_dropSeen = false;
        static wl_status_t s_prevSt = (wl_status_t)0xFF;

        wl_status_t st = WiFi.status();
        bool connected = (st == WL_CONNECTED);
        String ipStr = connected ? WiFi.localIP().toString() : String("");

        // ① 刚掉线 → 记一笔（等它回来时再重开监听）
        if (s_prevSt != (wl_status_t)0xFF && s_prevSt == WL_CONNECTED && !connected) {
            Serial.printf("[net] ★ WiFi 掉线（status=%d）→ 回来后会重开 HTTP 监听\n", (int)st);
            statusLog("网络已断开");
            s_dropSeen = true;
        }
        // ② 已连上：掉线恢复 / IP 变化 → 重开监听
        if (connected) {
            if (s_dropSeen) {
                s_dropSeen = false;
                Serial.printf("[net] ★ WiFi 已恢复（IP=%s）→ 重开 HTTP 监听\n", ipStr.c_str());
                statusLog("网络已连接");
                httpRestartRequest();
            } else if (s_lastIp.length() && ipStr != s_lastIp) {
                Serial.printf("[net] ★★ IP 变了：%s → %s → 重开 HTTP 监听\n",
                              s_lastIp.c_str(), ipStr.c_str());
                statusLog("地址已变更");
                httpRestartRequest();
            }
        }
        s_prevSt = st;

        if (millis() - s_lastNetDiag >= 30000) {
            s_lastNetDiag = millis();
            int wst = (int)st;
            if (ipStr != s_lastIp || wst != s_lastWifi) {
                Serial.printf("[net] wifi=%d ip=%s rssi=%d\n", wst, ipStr.c_str(), (int)WiFi.RSSI());
                s_lastIp = ipStr; s_lastWifi = wst;
            }
        }
    }
    // 农历/节气自愈：冷启动（断电重启）时 RTC 内存丢失，NTP 同步前 time() 拿到的是
    // 固件「构建时间」或 0，农历会算成 "--" 或差一天。NTP 同步后时间跳变，
    // 这里每 2 秒重算一次并检测变化，变化就重绘 —— 秒级自愈，不用等原来的 10 分钟。
    static unsigned long lastLunar=0;
    if (millis()-lastLunar>2000){
        lastLunar=millis();
        char oldG[16], oldL[16], oldT[8];
        snprintf(oldG,sizeof(oldG),"%s",gGanzhi);
        snprintf(oldL,sizeof(oldL),"%s",gLunar);
        snprintf(oldT,sizeof(oldT),"%s",gSolarTerm);
        updateLunarTerm();
        if (strcmp(oldG,gGanzhi)||strcmp(oldL,gLunar)||strcmp(oldT,gSolarTerm)){
            Serial.printf("[lunar] %s%s  term=%s\n", gGanzhi, gLunar, gSolarTerm);
            renderVersion++;                       // 日期/星期也会随之纠正
        }
    }
    static unsigned long lastClock=0;
    if (millis()-lastClock>20000){lastClock=millis();gUiClockRefresh=true;}  // ★ 2026-12-18 交 core0 画（见 uiRadioTask ①-2）
    static int lastRender=-1;
    if (renderVersion!=lastRender){lastRender=renderVersion;gUiFullRedraw=true;}
    s_segRender += (uint32_t)(esp_timer_get_time() - tSeg); tSeg = esp_timer_get_time();

    // ★ 2026-12-13 loopTask 调度心跳 + 分段计时：见上方注释 ★
    {
        uint32_t workUs = (uint32_t)(esp_timer_get_time() - workStart);
        if (workUs > s_loopMaxWork) s_loopMaxWork = workUs;
        if (now - s_loopTick >= 2000) {
            s_loopTick = now;
            Serial.printf("[按键诊断] loopTask: 本轮 %u us | 最大间隔 %u ms"
                          " | 分段(ms): server=%.0f poll=%.0f radio=%.0f udp=%.0f"
                          " render=%.0f other=%.0f\n",
                          (unsigned)workUs, (unsigned)s_loopMaxGap,
                          s_segServer/1000.0, s_segPoll/1000.0, s_segRadio/1000.0,
                          s_segUdp/1000.0, s_segRender/1000.0, s_segOther/1000.0);
            s_loopMaxGap = 0; s_loopMaxWork = 0;
            s_segServer = s_segPoll = s_segRadio = s_segUdp = s_segRender = s_segOther = 0;
        }
    }
    delay(10);
}
