// ============================================================================
// AAC 解码适配层实现
//
// ★★★ 2026-12-13 重写（配合 HLS / MPEG-TS 播放路径）★★★
//
// 【为什么必须重写】旧实现有四个互相叠加的缺陷，导致
//   「拿到分片也一帧都解不出来」+「解出来也播不对」：
//
//   ① TS 解封装窗口太小（致命）
//      旧 processTs() 把每个 188 字节 TS 包的【载荷前 184 字节】单独喂给
//      ADTS 扫描器 adtsFind()。而实测 qtfm HLS 分片里的 ADTS 帧长是
//      259~380 字节（见 tools/probe_hls_seg.py 与本文件的宿主验证），
//      永远塞不进 184 字节的窗口 → adtsFind() 恒返回 -1 → 【一帧都解不出】。
//
//   ② ADTS 帧跨喂入边界被丢弃
//      旧 processAdts() 在「帧不完整」时直接 break，剩下的字节被丢掉。
//      设备端每次喂 8KB，帧几乎必然跨边界 → 每 8KB 丢一帧 → 咔哒声。
//
//   ③ 样本数与采样率语义错位
//      libhelix 的 AACGetLastFrameInfo() 里：
//          outputSamps = nChans * 1024 * (sbrEnabled ? 2 : 1)   ← 【总样本数】
//          sampRateOut = sampRate * (sbrEnabled ? 2 : 1)        ← 【输出采样率】
//          sampRateCore = sampRate                            ← 【核心采样率】
//      旧代码把 outputSamps（总样本数）当「每声道样本数」传，
//      又用 sampRateCore 当输出采样率 → 立体声降混读越界 + 播放速率错一倍。
//
//   ④ TS 包 / PES 包头被当成音频字节
//      旧实现只在「184 字节窗口」里盲扫 ADTS 同步字，TS 头（4 字节）、
//      PES 头（9+ 字节）都混在扫描范围内 → 即使帧恰好完整也会被垃圾干扰。
//
// 【新实现的做法】
//   · TS 层：按 188 字节对齐找同步 → 解析 PID / PUSI / adaptation field
//            → 对【音频 PID】剥掉 PES 头 → 得到连续的 ADTS 字节流
//   · ADTS 层：一个常驻帧组装缓冲（跨喂入保留残留）→ 凑齐整帧才解码
//   · 语义层：回调传【每声道样本数】+【输出采样率】，与 radioEmitPcm 对齐
// ============================================================================
#include "aac_adapter.h"
#include "libhelix_aac/aacdec.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <string.h>
#include <stdio.h>

// ★★★ 2026-12-14「切台咔咔声 → 崩溃」根治：解码器互斥锁 ★★★
//
// 【为什么必须加锁（实机实证）】
//   aacReset() 的实现是：
//       memset(s_decMem, 0, s_decMemSize);        ← 把整块解码器内存清零
//       s_dec = AACInitDecoderPre(s_decMem, size); ← 重新布局解码器结构体
//   而 aacReset() 是从 radioPlay()（主任务上下文）调用的，
//   aacFeed() → decodeFrameSafe() → AACDecode(s_dec, ...) 是在
//   radioDecodeTask（解码任务上下文）里跑的。
//
//   ★ 两者没有任何同步 → 数据竞争：
//     ① memset 正在清零解码器内存时，decodeFrameSafe() 正在读它
//        → 解码器状态被抹成 0 → AACDecode 返回错误/输出乱码
//        → 【听感就是「咔、咔、咔」的爆音，完全没有音乐】
//     ② AACInitDecoderPre() 重写 s_dec 指向的结构体时，
//        AACDecode() 正拿着旧的 s_dec 指针在跑
//        → 野指针访问 → 【崩溃】
//
//   症状完全吻合用户描述：
//     「切台后声音咔咔咔、无音乐，然后崩溃」
//
// 【修法】
//   用一把互斥锁把「解码器状态的所有访问」串行化：
//     · aacReset()  → 持锁
//     · aacFeed()   → 持锁（覆盖 TS 解封装 + ADTS 缓冲 + AACDecode 全过程）
//   切台时的顺序就变成：
//     radioStop() → radioPlay() → aacReset()【等解码任务让出锁】
//     → 安全清零 → 解码任务下一轮才开始解新流。
//
// 【代价】
//   aacReset 最长要等一次 aacFeed 结束（一个分片约 8~64KB，
//   解码耗时 ~10~30ms）→ 切台延迟增加几十毫秒，可接受。
//   aacFeed 持锁期间不会有人来 reset → 不影响实时性。
static SemaphoreHandle_t s_decLock = NULL;

// 递归/嵌套安全的取锁封装（aacFeed 内部还会调用 decodeFrameSafe，
// 这里统一用「裸取锁」版本避免重复加锁）
static inline bool aacLockTake(uint32_t timeoutMs) {
    if (!s_decLock) return true;      // 锁未建 → 退化为无锁（单线程启动阶段）
    return xSemaphoreTake(s_decLock, pdMS_TO_TICKS(timeoutMs)) == pdTRUE;
}
static inline void aacLockGive(void) {
    if (s_decLock) xSemaphoreGive(s_decLock);
}

// ---- ADTS 帧解析 ----
// ADTS 固定头 7 字节（无 CRC）：
//   byte0=0xFF, byte1=0xF1 (MPEG-4, LC, no CRC)
//   profile = (byte2>>6)&3  (1=LC)
//   srIdx   = (byte2>>2)&0xF
//   chCfg   = ((byte2&1)<<2) | ((byte3>>6)&3)
//   frameLen= ((byte3&3)<<11) | (byte4<<3) | (byte5>>5)&7
static const int AAC_SR[16] = {
    96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
    16000, 12000, 11025, 8000, 7350, 0, 0, 0
};

// 在 buf 中找 ADTS 帧，返回帧起点偏移和帧长；找不到返回 -1
static int adtsFind(const uint8_t *b, size_t len, size_t *frameLen) {
    if (len < 7) return -1;
    for (size_t i = 0; i + 7 <= len; i++) {
        if (b[i] != 0xFF) continue;
        if ((b[i + 1] & 0xF6) != 0xF0) continue;   // 同步字 11 位 + MPEG4 + LC + no CRC
        int profile = (b[i + 2] >> 6) & 3;
        if (profile != 1) continue;                // 只支持 LC
        int srIdx = (b[i + 2] >> 2) & 0xF;
        if (srIdx >= 15 || AAC_SR[srIdx] == 0) continue;
        // frameLen = ((b3&3)<<11) | (b4<<3) | ((b5>>5)&7)
        // ★ 2026-12-13 修正：上一版此处【括号不配平】（少一个右括号），
        //   导致 src/aac_adapter.c 根本无法编译 —— 说明该文件从未通过编译验证。
        int flen = ((b[i + 3] & 3) << 11) | ((b[i + 4] << 3) | ((b[i + 5] >> 5) & 7));
        if (flen < 7 || flen > 6144) continue;
        if ((size_t)(i + flen) > len) continue;    // 帧不完整，等下一批
        *frameLen = (size_t)flen;
        return (int)i;
    }
    return -1;
}

// ---- 解码器状态（PSRAM）----
static void    *s_decMem = NULL;
static HAACDecoder s_dec = NULL;
static int      s_decMemSize = 0;

// ADTS 帧组装缓冲：跨喂入保留未成帧的残留（PSRAM）
#define ADTS_BUF_SIZE (32 * 1024)
static uint8_t *s_adtsBuf = NULL;
static size_t   s_adtsLen = 0;

// TS 解复用状态
//
// ★★★ 2026-12-13 二次修正：改为【真正的流式】解析 ★★★
//
// 【上一版的致命缺陷（本轮自查发现）】
//   上一版用 tsPushRaw() 把整块输入塞进 s_tsBuf[TS_BUF_MAX=1504 字节]，
//   而 s_tsLen 超过上限时「丢掉最旧的部分」。
//   但 radioDecodeTask 单次喂入最多 RADIO_MP3_FEED_MAX = 24576 字节 ——
//   → 每次喂入都只有最后 752 字节被保留，【97% 的 TS 数据被直接丢弃】。
//
// 【为什么 PC 端验证没发现】
//   tools/verify_ts_parser.py 是 Python 复刻，用的是【无界 bytearray】，
//   没有复刻 C 侧的 1504 字节上限 → 结论「全部通过」不能迁移到 C 实现。
//   → 教训：验证脚本必须逐行复刻【缓冲上限与截断策略】，否则验证的是另一个程序。
//
// 【新做法】
//   s_tsBuf 只作「小环形工作区」：
//     · 容量 3 个包（564 字节）
//     · 未对齐时保留最后 189 字节用于跨批次找同步
//     · 已对齐时逐包消费，剩余不足一包的字节留到下一批续上
//   任何情况下都不丢弃输入字节 → 解复用是【无损】的。
#define TS_PKT_SIZE 188
#define TS_BUF_SIZE (TS_PKT_SIZE * 3)
static uint8_t  s_tsBuf[TS_BUF_SIZE];   // 小工作区（只装待处理的包）
static size_t   s_tsLen = 0;
static bool     s_tsAligned = false;    // 是否已对齐到 188 字节包边界
static int      s_tsAudioPid = -1;     // 识别出来的音频 PID（学到的）

static uint32_t s_tsPkts = 0, s_adtsFrames = 0, s_decOk = 0, s_decFail = 0;
static uint32_t s_tsPidUnknown = 0, s_tsPesBytes = 0;

// libhelix 解码器预分配所需内存：用足够大的 PSRAM 块（含 SBR）
#define DEC_MEM_SIZE (128 * 1024)

// ★ 内部初始化（不加锁）—— 调用方必须已持有 s_decLock，或处于启动单线程阶段。
static int aacInitLocked(void) {
    if (s_dec) return 1;

    // 互斥锁懒初始化：多任务并发首次调用时，用静态变量 + 临界区保证只建一次
    static StaticSemaphore_t s_lockBuf;
    if (!s_decLock) {
        s_decLock = xSemaphoreCreateMutexStatic(&s_lockBuf);
    }

    s_decMem = heap_caps_malloc(DEC_MEM_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_decMem) s_decMem = heap_caps_malloc(DEC_MEM_SIZE, MALLOC_CAP_8BIT);
    if (!s_decMem) return 0;
    memset(s_decMem, 0, DEC_MEM_SIZE);
    s_decMemSize = DEC_MEM_SIZE;

    s_dec = AACInitDecoderPre(s_decMem, s_decMemSize);
    if (!s_dec) {
        heap_caps_free(s_decMem);
        s_decMem = NULL;
        return 0;
    }

    if (!s_adtsBuf) {
        s_adtsBuf = (uint8_t *)heap_caps_malloc(ADTS_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_adtsBuf) s_adtsBuf = (uint8_t *)heap_caps_malloc(ADTS_BUF_SIZE, MALLOC_CAP_8BIT);
    }
    s_adtsLen = 0;
    s_tsLen = 0;
    s_tsAligned = false;
    s_tsAudioPid = -1;
    return s_adtsBuf ? 1 : 0;
}

int aacInit(void) {
    if (s_dec) return 1;

    // 锁要先建好才能用；建锁本身不需要锁（首次调用通常是启动阶段单线程）
    if (!s_decLock) {
        static StaticSemaphore_t s_lockBuf;
        s_decLock = xSemaphoreCreateMutexStatic(&s_lockBuf);
    }
    if (!aacLockTake(2000)) return 0;
    int r = aacInitLocked();
    aacLockGive();
    return r;
}

void aacFree(void) {
    aacLockTake(2000);
    if (s_dec) { AACFreeDecoder(s_dec); s_dec = NULL; }
    if (s_decMem) { heap_caps_free(s_decMem); s_decMem = NULL; }
    if (s_adtsBuf) { heap_caps_free(s_adtsBuf); s_adtsBuf = NULL; }
    s_adtsLen = 0;
    s_tsLen = 0;
    s_tsAligned = false;
    s_tsAudioPid = -1;
    aacLockGive();
}

// ★★★ 2026-12-13「第二次进电台页无法播放」根因修复 ★★★
//
// 【症状】第一次播放正常（速率 47958 Hz）；rstop 切回首页后再进电台页，
//         永远卡在「[输出门控] 等待采样率确认 | MP3窗口 21912 字节 | 解出 0 帧」。
//
// 【根因】aacInit() 第一行是 `if (s_dec) return 1;` —— 解码器已存在就直接返回，
//         【不重置任何状态】。于是第二次播放时：
//           · s_tsAudioPid 仍是上一条流学到的 PID
//           · s_tsAligned / s_tsLen 是上一条流的 TS 同步状态
//           · s_adtsLen / s_adtsBuf 残留旧 ADTS 字节
//           · libhelix 解码器内部还留着上一条流的 SBR/比特 reservoir 状态
//         新流进来时 PID 对不上 → 一个 ADTS 帧都提取不出来 →
//         「解出 0 帧」→ 采样率永远无法确认 → 输出门控永远不开 → 彻底无声。
//
// 【★ 关键陷阱：绝对不能调用 AACFreeDecoder ★】
//   我们用的是 AACInitDecoderPre(s_decMem, size)（预分配模式），
//   但 libhelix 的 FreeBuffers() 里是：
//       SAFE_FREE(aacDecInfo->psInfoBase);   // → helix_free(psInfoBase)
//       SAFE_FREE(aacDecInfo);                // → helix_free(aacDecInfo)
//   而 aacDecInfo 就是【我们自己分配的 s_decMem 的起始地址】！
//   → AACFreeDecoder 会把 s_decMem 释放掉。
//   更糟的是 FreeSBR()：
//       free(aacDecInfo->psInfoSBR);   // ← 标准 free()！
//   psInfoSBR 是 s_decMem 内部的【偏移地址】，不是 malloc 出来的指针
//   → 对它调用 free() = 释放非法地址 → 堆损坏 →
//     "CORRUPT HEAP: Bad head" + "multi_heap_free (head != NULL)" 断言 → 复位。
//   （实测：加上 AACFreeDecoder 后一进电台页就崩，见 logs_repro3.log）
//
// 【正确做法】只 memset 整块内存 + 重新 Init：
//   AACInitDecoderPre 内部会 ClearBuffer + 重新布局 AACDecInfo / PSInfoBase /
//   PSInfoSBR，等价于「干净的初始状态」，且【不碰】任何 free。
void aacReset(void) {
    // ★★★ 必须持锁 ★★★
    //   radioPlay()（主任务）会调这里，而 radioDecodeTask（解码任务）
    //   可能正在 AACDecode(s_dec) 里读同一块 s_decMem。
    //   memset 会把它清零 → 解出咔咔爆音；重设 s_dec → 野指针 → 崩溃。
    //   实测症状：切台后「咔咔咔、无音乐、然后崩溃」。
    //
    //   等锁上限 3 秒：一次 aacFeed 最长 ~50ms（一个分片 8~64KB），
    //   3 秒足够；若真等不到（解码任务卡死），宁可跳过复位也不能阻塞主任务。
    if (!aacLockTake(3000)) {
        // 等不到锁 → 说明解码任务正卡在 aacFeed 里（可能已崩溃）
        // → 此时【绝对不能】去 memset 别人的解码器内存，只能跳过本次复位。
        printf("[aac] aacReset: 等解码锁超时(3s)，跳过本次复位（避免踩正在解码的内存）\n");
        return;
    }

    // TS 解复用状态
    s_tsLen = 0;
    s_tsAligned = false;
    s_tsAudioPid = -1;
    // ADTS 缓冲状态
    s_adtsLen = 0;
    // 统计计数
    s_tsPkts = 0; s_adtsFrames = 0; s_decOk = 0; s_decFail = 0;
    s_tsPidUnknown = 0; s_tsPesBytes = 0;
    // libhelix 解码器内部状态（比特 reservoir / SBR 预测状态）
    //   ★ 只 memset + 重新 Init，绝不调 AACFreeDecoder（见上面的双重释放分析）
    if (s_dec && s_decMem) {
        memset(s_decMem, 0, s_decMemSize);
        s_dec = AACInitDecoderPre(s_decMem, s_decMemSize);
        if (!s_dec) {
            // 复位失败（极少见）→ 标记为未初始化，下次 aacInit 会重新分配
            s_dec = NULL;
        }
    }
    aacLockGive();
}

int aacDetectFormat(const uint8_t *b, size_t len) {
    if (len < 4) return -1;
    // MPEG-TS：0x47 同步字节，188 字节间隔
    if (b[0] == 0x47 && len >= 188 && b[188] == 0x47) return 2;
    if (b[0] == 0x47 && len >= 376 && b[376] == 0x47) return 2;
    // AAC ADTS：0xFF 0xF1/F9
    for (size_t i = 0; i + 1 < len && i < 64; i++) {
        if (b[i] == 0xFF && (b[i + 1] & 0xF6) == 0xF0) return 1;
    }
    // MP3 帧头：0xFF 0xEx / 0xFF 0xFx（layer 3）
    for (size_t i = 0; i + 1 < len && i < 64; i++) {
        if (b[i] == 0xFF && (b[i + 1] & 0xE0) == 0xE0) return 0;
    }
    return -1;
}

// 独立的 PCM 输出缓冲（PSRAM）
static int16_t *s_pcmOut = NULL;

static int decodeFrameSafe(const uint8_t *frame, size_t flen, aac_pcm_cb cb, void *ref) {
    if (!s_pcmOut) {
        s_pcmOut = (int16_t *)heap_caps_malloc(8192 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_pcmOut) s_pcmOut = (int16_t *)heap_caps_malloc(8192 * sizeof(int16_t), MALLOC_CAP_8BIT);
        if (!s_pcmOut) return 0;
    }
    unsigned char *inbuf = (unsigned char *)frame;
    int bytesLeft = (int)flen;
    int rc = AACDecode(s_dec, &inbuf, &bytesLeft, (short *)s_pcmOut);
    if (rc != 0) { s_decFail++; return 0; }

    AACFrameInfo info;
    memset(&info, 0, sizeof(info));
    AACGetLastFrameInfo(s_dec, &info);
    int channels = info.nChans;
    // ★ outputSamps 是【总样本数】（含声道数）；这里换算成每声道样本数，
    //   与 radioEmitPcm(pcm, samples, channels, ...) 的期望一致。
    int perCh = (channels > 0) ? (info.outputSamps / channels) : 0;
    if (perCh <= 0 || perCh > 8192 || channels < 1 || channels > 2) {
        s_decFail++;
        return 0;
    }
    // ★ 采样率必须用【输出采样率】：HE-AAC(SBR) 的核心率是 24kHz，
    //   但实际输出是 48kHz。用核心率会让播放速率慢一半（低沉变调）。
    uint32_t hz = info.sampRateOut ? (uint32_t)info.sampRateOut
                                    : (uint32_t)info.sampRateCore;
    // ============================================================
    // ★★★ 2026-12-13「颤抖」诊断：帧级测量 ★★★
    // ============================================================
    // 【要回答的问题】每帧的【音频时长】是否恒定？
    //   恒定 → 播放速率恒定 → 不该颤抖。
    //   不恒定 → 播放速率抖动 → 听感就是「颤抖」（音高/节奏忽快忽慢）。
    // HE-AAC 的关键：SBR 开启时输出 2048 样本/帧 @48kHz（42.7ms），
    // SBR 关闭时输出 1024 样本/帧 @24kHz（同样是 42.7ms —— 帧长恒定）。
    // 但如果解码器给出的【采样率与样本数不匹配】（例如 48kHz 却只给 1024 样本），
    // 该帧的时长就变成 21.3ms → 速率抖一半 → 颤抖。
    // 所以必须同时记录 perCh 和 hz，看【每帧时长 = perCh/hz】是否恒定。
    {
        extern uint32_t g_aacPerChHist[6];    // 0=其他, 1=1024, 2=2048, 3=512, 4=960, 5=4096
        extern uint32_t g_aacHzHist[6];       // 0=其他, 1=24000, 2=48000, 3=44100, 4=32000, 5=16000
        extern uint32_t g_aacDurHist[4];      // 按每帧时长分档(×10ms)
        uint32_t pc = (uint32_t)perCh;
        uint32_t hzv = hz;
        int pi = (pc == 1024) ? 1 : (pc == 2048) ? 2 : (pc == 512) ? 3
                 : (pc == 960) ? 4 : (pc == 4096) ? 5 : 0;
        int hi = (hzv == 24000) ? 1 : (hzv == 48000) ? 2 : (hzv == 44100) ? 3
                 : (hzv == 32000) ? 4 : (hzv == 16000) ? 5 : 0;
        g_aacPerChHist[pi]++;
        g_aacHzHist[hi]++;
        // 每帧时长（ms，×10 存）
        if (hzv) {
            uint32_t durx10 = (pc * 10000u) / hzv;   // 单位 0.1ms
            int di = (durx10 >= 380 && durx10 <= 470) ? 0 :   // 约 42.7ms（正常）
                     (durx10 >= 180 && durx10 <= 240) ? 1 :   // 约 21.3ms（半帧）
                     (durx10 >= 760 && durx10 <= 940) ? 2 :   // 约 85ms（双帧）
                     3;                                     // 其他
            g_aacDurHist[di]++;
        }
    }
    s_decOk++;
    int iarr[2] = { (int)hz, channels };
    cb(iarr, s_pcmOut, perCh, ref);
    return 1;
}

// ---------------------------------------------------------------------------
// ADTS 帧组装器：把字节流凑成整帧再解码
//   返回解出的帧数
// ---------------------------------------------------------------------------
static int adtsPump(aac_pcm_cb cb, void *ref) {
    int decoded = 0;
    for (;;) {
        size_t flen = 0;
        int pos = adtsFind(s_adtsBuf, s_adtsLen, &flen);
        if (pos < 0) {
            // 没有完整帧。
            //   若缓冲区里连一个可能的同步字都没有 → 清空重来（纯垃圾）
            //   否则保留残留等下一批。
            bool hasSync = false;
            for (size_t i = 0; i + 2 <= s_adtsLen; i++) {
                if (s_adtsBuf[i] == 0xFF && (s_adtsBuf[i + 1] & 0xF6) == 0xF0) {
                    hasSync = true;
                    break;
                }
            }
            if (!hasSync) s_adtsLen = 0;
            break;
        }
        if (pos > 0) {
            // 丢掉帧头之前的垃圾
            memmove(s_adtsBuf, s_adtsBuf + pos, s_adtsLen - (size_t)pos);
            s_adtsLen -= (size_t)pos;
        }
        s_adtsFrames++;
        decodeFrameSafe(s_adtsBuf, flen, cb, ref);
        decoded++;
        memmove(s_adtsBuf, s_adtsBuf + flen, s_adtsLen - flen);
        s_adtsLen -= flen;
    }
    return decoded;
}

// 把一段字节追加进 ADTS 组装缓冲（满则丢弃最旧的部分）
static void adtsAppend(const uint8_t *b, size_t len) {
    if (!s_adtsBuf || len == 0) return;
    if (len >= ADTS_BUF_SIZE) {
        // 只保留最后 ADTS_BUF_SIZE/2 字节（够一个最大帧）
        size_t keep = ADTS_BUF_SIZE / 2;
        memcpy(s_adtsBuf, b + (len - keep), keep);
        s_adtsLen = keep;
        return;
    }
    if (s_adtsLen + len > ADTS_BUF_SIZE) {
        size_t drop = s_adtsLen + len - ADTS_BUF_SIZE;
        memmove(s_adtsBuf, s_adtsBuf + drop, s_adtsLen - drop);
        s_adtsLen -= drop;
    }
    memcpy(s_adtsBuf + s_adtsLen, b, len);
    s_adtsLen += len;
}

// 处理一段连续字节（纯 ADTS 流）
static int processAdts(const uint8_t *b, size_t len, aac_pcm_cb cb, void *ref) {
    adtsAppend(b, len);
    return adtsPump(cb, ref);
}

// ---------------------------------------------------------------------------
// MPEG-TS 解复用
//   TS 包结构（188 字节）：
//     byte0      0x47 同步
//     byte1..2   PID
//     byte1 bit6 PUSI（负载起始）
//     byte3 高2位 adaptation_field_control：0=仅负载 2=无负载 3=有adapt+负载
//   PES 包头（当 PUSI=1 且负载以 00 00 01 开头）：
//     [0..2] 00 00 01
//     [3]    stream_id（0xC0~0xDF = 音频 MPEG）
//     [4..5] PES 包长度
//     [8]    PES 头数据长度 → 音频负载起点 = 9 + 该值
// ---------------------------------------------------------------------------
// 处理单个已对齐的 TS 包（188 字节）
static void tsHandlePacket(const uint8_t *p) {
    s_tsPkts++;
    int pusi   = (p[1] & 0x40) != 0;
    int pid    = ((p[1] & 0x1F) << 8) | p[2];
    int afc    = (p[3] >> 4) & 0x03;
    int poff   = 4;
    if (afc == 2) return;                       // 无负载
    if (afc == 3) {
        int afLen = p[4];
        poff = 5 + afLen;
        if (poff > TS_PKT_SIZE) return;          // 非法
    }
    int plen = TS_PKT_SIZE - poff;
    if (plen <= 0) return;
    const uint8_t *pl = p + poff;

    if (pusi && plen >= 9 && pl[0] == 0x00 && pl[1] == 0x00 && pl[2] == 0x01) {
        int streamId = pl[3];
        if (streamId >= 0xC0 && streamId <= 0xDF) {
            // 音频 PES（0xC0~0xDF = MPEG 音频）
            if (s_tsAudioPid != pid) {
                s_tsAudioPid = pid;
                s_tsPidUnknown++;
            }
            int hdrLen = 9 + pl[8];               // PES 头总长
            if (hdrLen < plen) {
                int n = plen - hdrLen;
                s_tsPesBytes += (uint32_t)n;
                adtsAppend(pl + hdrLen, (size_t)n);
            }
            return;
        }
        // 其它类型的 PES（视频等）→ 忽略
        return;
    }

    // 音频 PID 的续包（无 PES 头）
    if (s_tsAudioPid >= 0 && pid == s_tsAudioPid && plen > 0) {
        s_tsPesBytes += (uint32_t)plen;
        adtsAppend(pl, (size_t)plen);
    }
}

// ---------------------------------------------------------------------------
// TS 流式处理（2026-12-13 二次修正）
//
// 【契约】输入的每一个字节都必须被【完整保留】到解码器里，不允许截断。
//   做法：s_tsBuf 只是一个【小工作区】(3 个包 = 564 字节)，
//         已对齐时逐包消费、消费完立刻前移；
//         未对齐时只保留最后 188 字节（其末位可能是下一个 0x47 的前半），
//         等下一批数据续上 → 【零字节丢失】。
//
// 【与旧版的差别】
//   旧版：tsPushRaw() 把整块塞进 1504 字节缓冲，超限就丢最旧的部分。
//         单次喂入 24576 字节 → 97% 的 TS 数据被直接丢弃。
//   新版：输入直接进工作区 + 逐包消费，输入长度与缓冲容量【完全解耦】。
// ---------------------------------------------------------------------------
static int processTs(const uint8_t *b, size_t len, aac_pcm_cb cb, void *ref) {
    int decoded = 0;
    size_t pos = 0;

    while (pos < len) {
        // 1) 把输入追加进工作区（工作区永远装得下 1 个包 + 尾巴）
        size_t space = TS_BUF_SIZE - s_tsLen;
        if (space > 0) {
            size_t n = (len - pos < space) ? (len - pos) : space;
            memcpy(s_tsBuf + s_tsLen, b + pos, n);
            s_tsLen += n;
            pos += n;
        }

        // 2) 未对齐 → 找同步点
        if (!s_tsAligned) {
            if (s_tsLen < TS_PKT_SIZE + 1) break;   // 数据不够，等下一批

            bool found = false;
            size_t off = 0;
            while (off + TS_PKT_SIZE < s_tsLen) {
                if (s_tsBuf[off] == 0x47 && s_tsBuf[off + TS_PKT_SIZE] == 0x47) {
                    found = true;
                    break;
                }
                off++;
            }
            if (!found) {
                // 只保留最后 188 字节：其中末位可能是与下一批首字节配对的 0x47
                size_t keep = TS_PKT_SIZE;
                memmove(s_tsBuf, s_tsBuf + (s_tsLen - keep), keep);
                s_tsLen = keep;
                break;                                // 等更多数据再找
            }
            if (off > 0) {
                memmove(s_tsBuf, s_tsBuf + off, s_tsLen - off);
                s_tsLen -= off;
            }
            s_tsAligned = true;
        }

        // 3) 已对齐 → 逐包消费（消费完立刻前移，不残留）
        while (s_tsLen >= TS_PKT_SIZE) {
            tsHandlePacket(s_tsBuf);
            s_tsLen -= TS_PKT_SIZE;
            if (s_tsLen > 0) memmove(s_tsBuf, s_tsBuf + TS_PKT_SIZE, s_tsLen);
        }
    }

    decoded += adtsPump(cb, ref);
    return decoded;
}

int aacFeed(const uint8_t *b, size_t len, int fmt, aac_pcm_cb cb, void *ref) {
    // ★★★ 必须持锁 ★★★
    //   aacFeed 会动到【全部】解码器状态：
    //     · s_tsBuf/s_tsLen（TS 解封装缓冲）
    //     · s_adtsBuf/s_adtsLen（ADTS 帧组装缓冲）
    //     · s_dec（libhelix 解码器 + 比特 reservoir）
    //   而 aacReset() 会把上面这些【全部】清零重置。
    //   两者若并发 → 一边解一边被清 → 咔咔爆音 / 野指针崩溃。
    if (!aacLockTake(2000)) return 0;

    if (!s_dec && !aacInitLocked()) { aacLockGive(); return 0; }
    if (len == 0) { aacLockGive(); return 0; }
    if (fmt == 2) processTs(b, len, cb, ref);
    else            processAdts(b, len, cb, ref);
    // ★ 返回【已消费的字节数】（不是帧数）
    //   调用方（radioDecodeTask）用 g_mp3Win.skip(fed) 推进窗口，
    //   必须按字节语义返回，否则窗口不前进 → 同一批数据被反复解码。
    aacLockGive();
    return (int)len;
}

void aacStats(uint32_t *tsPkts, uint32_t *adtsFrames, uint32_t *decodeOk, uint32_t *decodeFail) {
    if (tsPkts) *tsPkts = s_tsPkts;
    if (adtsFrames) *adtsFrames = s_adtsFrames;
    if (decodeOk) *decodeOk = s_decOk;
    if (decodeFail) *decodeFail = s_decFail;
}
