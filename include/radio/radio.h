#pragma once
#include <Arduino.h>

// ============================================================================
// 网络电台 —— 对外接口
//
// 三任务分离架构（彻底隔离「网络抖动」与「音频输出」）：
//   [拉流任务 core0]  HTTP(chunked) ──► MP3 线性窗口 (PSRAM 128KB)
//        │
//   [解码任务 core1]  minimp3 帧解码 ──► PCM 环形缓冲 (PSRAM 256KB)
//        │
//   [输出任务 core1]  i2s_write ──► 功放
//
// 这样做的意义：网络卡顿只会让 MP3 缓冲短暂见底，PCM 缓冲仍有约 1.4 秒
// 余量，输出端不会断音；反之解码再慢也只影响缓冲水位，不会让 I2S 断供。
//
// 两条关键设计约束（来自 GitHub 实测案例）：
//  1) 解码器必须「看得见下一帧头」——minimp3 的 mp3d_find_frame 在输入恰好
//     等于一帧时会走短路分支跳过 mp3d_match_frame 的多帧一致性校验，
//     垃圾字节会被当成真帧解出噪音。故解码时始终保留尾部 2KB 不喂入。
//  2) I2S 采样率起播一次定死，播放中不再改时钟（muse-gadget/esp32-audioI2S）。
// ============================================================================

enum RadioState : uint8_t {
    RADIO_IDLE = 0,     // 未播放
    RADIO_CONNECTING,  // 正在连接服务器
    RADIO_BUFFERING,   // 已连接，正在缓冲首帧
    RADIO_PLAYING,     // 正常播放中
    RADIO_STALLED,     // 断流，正在重连 / 换台
    RADIO_ERROR        // 出错并已停止
};

struct RadioInfo {
    uint8_t  state;          // RadioState
    uint16_t sampleRate;     // 实测采样率 Hz（0 = 未知）
    uint8_t  channels;       // 声道数
    uint16_t bitrateKbps;    // 实测音频码率 kbps
    uint8_t  layer;          // MP3 层（1/2/3）
    uint16_t i2sHz;          // 当前 I2S 实际工作频率
    int      index;          // 当前台索引
    int      total;          // 台总数
    uint32_t bytesIn;        // 已拉取字节数
    uint32_t framesOut;      // 已输出 PCM 帧数
    uint32_t underruns;      // 断流（PCM 欠载）次数
    uint32_t reconnects;     // 重连次数
    uint32_t resyncs;        // MP3 帧同步纠错次数
    uint8_t  failCount;      // 当前台连续失败次数（达 3 次自动换台）
    uint32_t netKbps;        // 实测网络速率 kbps
    uint16_t pcmMs;          // PCM 缓冲水位（毫秒），越大越稳
    int      httpCode;       // HTTP 状态码
    char     err[40];        // 错误描述（UTF-8，空串表示无）
    uint8_t  netHeal;        // 网络自愈状态：0=正常 1=正在重连WiFi 2=刚刚恢复
    // ★ 2026-12-23：拉流任务是否【仍在网络上下载】（1=是 0=否）。
    //   用途：让状态文字如实反映「停止中」—— radioStop() 只作废会话、
    //   不等拉流任务退出，停止后可能还有最多十几秒的下载收尾
    //   （DNS/TLS/connect 都是不可中断的阻塞调用）。
    uint8_t  fetching;       // 拉流在途标志（0/1）
};

void        radioInit();                 // 预分配缓冲 + 重装 I2S + 起三个任务
void        radioTick();                 // 主循环里调用：刷新 RSSI 缓存（radio 任务不得直接调 WiFi API）
void        radioSetVolume(uint8_t pct);  // 软件音量 0~100（K10 板无数字音量寄存器）
uint8_t     radioVolume();               // 当前软件音量
void        radioRequestVolDiag();       // 请求打印下一帧【缩放后】PCM 峰值（验证 0% 是否真静音）
int         radioCount();                // 台总数
const char *radioName(int i);            // 台名
const char *radioUrl(int i);             // 播放 URL（返回内部缓冲，立即使用）
uint16_t    radioPresetHz(int i);        // 台单预置采样率（0 = 该台已失效）
uint8_t     radioPresetCh(int i);        // 台单预置声道数
uint8_t     radioPresetLayer(int i);     // 台单预置 MP3 层
bool        radioPresetOk(int i);        // 台单是否实测可用
bool        radioIsCustom(int i);        // 该台是否为用户自建台（false = 内置台）
int         radioIndex();                // 当前台索引
void        radioSetIndex(int i);        // 切台（播放中会重连到新台）
bool        radioPlay();                 // 开始播放当前台
void        radioStop();                 // 停止播放
void        radioToggle();               // 播放/暂停切换
bool        radioIsRunning();            // 当前是否在播放（切页不改播放状态用）
// ★ 2026-12-24：拉流是否仍在进行（含 radioStop() 之后的收尾期，最长十几秒）。
//   语义 = 内部 g_fetchActive 事实标志：电台停止后拉流任务还没退出，
//   那段时间 DNS/TLS/connect 都不可中断 → 外部不能误以为"电台已完全空闲"。
//   ★ 为什么单独开这个函数而不用 radioInfo().fetching：
//     radioInfo() 在有音频流时会 xSemaphoreTake(g_fifoLock, portMAX_DELAY)
//     → 无限等待。netTask（如首页取鸡汤）调用它有被信号量卡死的风险。
//     本函数只读一个 volatile bool，纳秒级、绝不阻塞。
bool        radioFetchActive();          // 拉流是否仍在进行（无锁）
void        radioNext();                 // 下一台
void        radioPrev();                 // 上一台（长按 B 下切台用）
RadioInfo   radioInfo();                 // 状态快照
const char *radioStateText();            // 状态中文描述

// ★ 2026-12-14 波形（时域示波器）读取接口
//   数据源是【即将写进 I2S 的真实 PCM】（音量缩放 + 淡入淡出之后），
//   由 write 任务旁路写入环形缓冲，本接口只读不改。
//   out[] 按时间顺序填入【最近 n 个样本】（最旧在前、最新在后）。
//   返回实际取到的样本数（0 = 还没有数据）。
int  radioWavePeek(int16_t *out, int maxSamples);

// ★ 2026-12-14 网络自愈（WiFi / DNS 失效自动恢复）
//   实测设备长时间运行后 DNS 客户端会整体失效（连天气/词典域名都解析不了），
//   表现为所有电台台都连不上（含已验证通过的岷江 AAC 台）。
//   → 电台页检测到网络故障后自动重建 WiFi 关联，DNS 通常随之恢复。
bool        radioNetDown();              // 当前是否处于网络故障中
const char *radioNetHealText();          // 自愈状态中文描述（空串=正常）
void        radioNetHealTrigger();        // 手动触发一次网络自愈（串口调试用）

// 追加一个自定义台（NVS 里用户自己配的），必须建在 radioInit() 之后
void radioAddCustom(const char *name, const char *url);

// ★ 2026-12-17 运行时有序台单（增删 / 排序 / 置顶）
//
// 【为什么需要】
//   内置台是编译期 static const 数组，写死在固件里 → 运行时改不了顺序。
//   本组接口用一张「有序索引表」把【逻辑位置】映射到【源索引】：
//     源索引 0..134   = 内置台
//     源索引 135..150 = 自建台
//   所有访问函数（radioCount/radioName/radioUrl/radioPreset*）统一走这张表。
//
// 【开机装载】radioLoadStations() 必须在 radioInit() 之后调用一次，
//   它会读 NVS（namespace "radio"，key "custom"/"order"）重建台单；
//   若 NVS 里还没有自建台，会尝试从老的 stationsJson（JSON 数组）导入一次。
void        radioLoadStations(const char *legacyJson = NULL);  // 开机装载台单（custom + order）
bool        radioAddStation(const char *name, const char *url);  // 新增自建台（追加到末尾）
bool        radioMoveToTop(int idx);         // 置顶：逻辑位置 idx → 0
bool        radioMoveUp(int idx);            // 上移一位（与上一位交换）
bool        radioMoveDown(int idx);          // 后移一位（与下一位交换）
bool        radioDeleteStation(int idx);     // 删除逻辑位置 idx 的台
int         radioBuiltinAliveCount();       // 未被删除的内置台数量
int         radioRestoreBuiltin(int builtinIdx);  // 恢复某个被删的内置台（返回 1=成功）
int         radioDeletedBuiltinCount();     // 被删除的内置台数量
const char *radioDeletedBuiltinName(int k); // 第 k 个被删内置台的台名
int         radioDeletedBuiltinSrc(int k);  // 第 k 个被删内置台的源索引
void        radioSaveDelMask();              // 删除掩码落盘（内部用）
void        radioLoadDelMask();              // 删除掩码读回（内部用）
bool        radioImportStationsJson(const char *json);  // 从老 stationsJson 导入自建台
void        radioSaveOrder();                // 顺序表落盘（内部用）
void        radioLoadOrder();                // 顺序表读回（内部用）
int         radioLoadCustom();               // 自建台读回（内部用）
void        radioSaveCustom();               // 自建台落盘（内部用）

// 直接播放任意 URL（调试用）：自动推断编码格式（.m3u8/.aac → AAC，其余 MP3）
bool radioPlayUrl(const char *url, const char *name = "调试台");

// ★ 模拟流模式：用串口替代网络，按指定速率把 MP3 字节喂进【生产解码链路】
//   （g_mp3Win → radioDecodeTask → radioEmitPcm → g_pcmRing → radioWriteTask → I2S）
//   用途：把「无声」的根因在【网络带宽】与【设备端链路】之间一刀切开。
bool radioOfflineStart(uint32_t len, uint32_t bps);
bool radioOfflineActive();
bool radioOfflineFeed();
void radioOfflineStop();

// 设置并行抽签连接数（0 = 只用主连接）；用于「单连接 vs 多连接」对照实验
void radioSetPar(int n);

// 请求头模式对照实验：
//   bit0 = 发 "Accept: */*"
//   bit1 = 发 "Range: bytes=0-"
void radioSetHdrMode(int m);

// 接入点轮换开关：0 = 按原 URL 原样连接（host/path/scheme 都不改）
void radioSetApRotate(int n);

// 传输层 A/B 对照诊断：同一分片分别用 Arduino WiFiClient 与原生 lwIP socket
// 各跑 5 秒，打印两者速率。用于判断设备端瓶颈到底在 CDN 分档还是在传输层。
void radioDiagSpeed();

// ★ 重新关联 WiFi（重取 DHCP 租约）—— 2026-12-17
//   供「网页失联自愈」调用：连续探测不到自己的 HTTP 服务时用它修复网络。
//   成功后会顺带请求重启 HTTP 服务（IP 变了 → 监听套接字失效）。
bool radioWifiReassociate();

// ★ 通用 DNS 链路探针 —— 2026-12-18
//   向路由器下发的 DNS 服务器发一次标准 A 记录查询，
//   看"服务器有没有应答"，用来判断"DNS 链路是否还通"。
//   【为什么不直接用 WiFi.hostByName()】它 DNS 不可达时阻塞 30 秒，
//   且 WIFI_DNS_IDLE_BIT 是全局位，会和电台任务自己的解析互相排队。
//   【为什么不要求解析成功】被墙/被污染时 DNS 会回 SERVFAIL 或假地址，
//   但链路本身是好的 —— 这种情况下拆 WiFi 只会打断播放，没有意义。
//   【通用性】不假设 DNS 就是网关（本机实测是运营商公网 DNS 61.139.2.69），
//   逐个试 dnsIP(0..2)；候选域名逐个试，任一有应答即通过；
//   没有可用 DNS 服务器（静态 IP 没配 DNS）时返回 -1「无法判定」，
//   调用方不应把它当成失败。
//   返回：1 = 有应答（正常） / 0 = 有 DNS 但都没应答（真坏） / -1 = 无法判定
//   rttMs：可选，输出本次往返毫秒数
int radioDnsProbe(uint32_t timeoutMs, uint32_t *rttMs);
