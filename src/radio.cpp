// ============================================================================
// 网络电台播放实现（v2：修噪音 / 修断流 / 采样率一次定死 / 坏台自动跳过）
//
// 本版针对实机暴露的问题做了结构性修改，每一条都有源码或 GitHub 案例依据：
//
// 【问题1】声音是噪音
//   根因：旧版解码任务自己扫描单帧头（hdr_valid），再把「恰好一帧」的数据整块
//         喂给 mp3dec_decode_frame。minimp3 的 mp3d_find_frame 里有一条短路分支：
//             (!i && frame_and_padding == mp3_bytes)
//         当输入长度正好等于一帧时命中该分支，直接跳过 mp3d_match_frame 的
//         「连续多帧头一致性校验」，伪帧头 / 垃圾字节被当真帧解出满屏噪音。
//   修法：不再自己找帧。改为「连续数据整块喂入 + 尾部保留 4KB 不喂入」，
//         让 minimp3 走 mp3d_find_frame → mp3d_match_frame 正规路径，
//         并且它能「看得见下一帧头」做一致性校验（等价 dr_mp3 的 MP3_HOLD 机制）。
//
// 【问题2】接收超时 / 频繁断流
//   根因1：hs.sock.setTimeout(15000) —— Arduino WiFiClient::setTimeout 的参数单位
//          是「秒」，实际设成了 15000 秒（4 小时），连接失败时长时间卡在「连接中」。
//   根因2：拉流缓冲只有 1KB，服务端推送抖动时一读一断。
//   根因3：请求头缺 Connection: close。
//   修法：拉流缓冲 8KB（放 PSRAM）、connect(host, 80, 15000) 毫秒超时、
//         setTimeout(15)、加 Connection: close、空闲超时 15s→25s、
//         缓冲满时背压等待（不丢音频）。
//   依据：MzrQ1/Audio_esp32_stream（HTTP_BUF_SIZE=4096 + 大环形）、
//         mydazy/esp_mp3_player（128KB PSRAM 环形 + 解码任务独立）。
//
// 【问题3】采样率中途跳变
//   根因：旧版在播放过程中动态 i2s_set_sample_rates，切时钟必然有一瞬杂音。
//   修法：起播时用台单预置采样率定死；第一帧解出真实 hz 后在「PCM 尚未输出前」
//         校正一次；之后播放期间锁定不再改时钟。
//   依据：muse-gadget/esp32-audioI2S（不要在播放中动态改 I2S 时钟）、
//         leonardou/leo-radio（切台必须重开 codec）。
//
// 【问题4】坏台一直重连同一个台
//   修法：连续 3 次连接/读取失败自动切到下一台（leonardou/leo-radio 模式）。
//
// 【问题5】所有台出声都是噪音（实机 2026-12 复现）
//   根因：采样率校正失败被【静默吞掉】。
//         i2sApplyHz() 里 xSemaphoreTake(xI2SMutex, 300ms) 失败 → 直接 return false，
//         于是 I2S 时钟还停在 16000/44100 Hz，喂进去的却是 48000 Hz 的 PCM
//         → 严重变速 → 听感是一片噪音。
//         为什么抢不到锁：write 任务优先级 6、decode 任务优先级 4，两者同在 core 1；
//         write 任务持锁做 i2s_write(portMAX_DELAY) 后立刻重抢，
//         decode 任务发起的校正被彻底饿死 → 300ms 必然超时。
//   修法：① 输出门控 g_outEnabled：采样率定死前 write 任务不碰 I2S；
//        ② 取锁重试 4×500ms，最后一次长等 10s；
//        ③ 检查 i2s_set_sample_rates 返回值；
//        ④ 仍然失败 → 作废本台（绝不带着错时钟播），自动切下一台。
//
// 【问题6】设备随时随机重启
//   候选根因（已按可能性逐个修）：
//   a) 解码栈余量不足：mp3dec_decode_frame 实测需 17392 字节（mp3dec_scratch_t
//      16236B 是局部变量），旧版栈只有 24576 → 余量 ~7KB。已提到 32768，
//      并在 write 任务里每 5 秒打印三个任务的栈余量（uxTaskGetStackHighWaterMark）。
//   b) g_activeSock 指向拉流任务的【栈上局部对象】WiFiClient，radioStop() 里
//      随时 stop() → 悬垂指针 → 随机崩溃。已改为全局唯一 socket（s_sock）。
//   c) i2s_write(portMAX_DELAY) 长期霸占 I2S 互斥量。已改为 1000ms 有限超时。
//
// 连续内存策略（不变）：
//   - I2S DMA 缓冲必须内部 SRAM（MALLOC_CAP_DMA），靠块数扩展总量。
//   - 所有大缓冲放 PSRAM，mp3dec_t 放静态区（编译期一次性分配，无碎片）。
//   - 播放期间不做任何 free。
// ============================================================================

#include <Arduino.h>
#include <WiFi.h>
#include "httprestart.h"
#include <WiFiClientSecure.h>
// ★ 改用 IDF 原生的 HTTP/TLS 栈（与参照项目 NaturDetective 完全同款）：
//   framework-arduinounihiker 的 SDK 里自带 libesp_http_client.a / libesp-tls.a，
//   且平台构建脚本已把它们加进链接列表（-lesp_http_client -lesp-tls），
//   所以在 Arduino 工程里直接调用 IDF 组件即可，【不需要迁移到 ESP-IDF】。
//   为什么换：Arduino 的 WiFiClientSecure 是 2019 年的老封装，构造函数里
//   `new sslclient_context`（内嵌整套 mbedtls，约 40KB 连续内部堆），
//   握手时 mbedtls_ssl_setup 再要 32KB in/out 缓冲 → 与其它模块抢内部 SRAM
//   时直接报 "SSL - Memory allocation failed (-32512)"（实机已复现）。
//   IDF 的 esp_http_client 用 esp-tls，缓冲策略与内存复用都好得多。
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
// 通用 DNS 链路探针（radioDnsProbe）要用裸 lwip UDP socket
#include <lwip/sockets.h>
#include <errno.h>

#include <unihiker_k10.h>

#include "radio/radio.h"
#include "radio/stations.h"
// ★ 2026-12-14 网络自愈：需要读 NVS 里保存的 WiFi 凭据来重建关联
#include "config_store.h"
// ★ 2026-12-17 台单导入：从老的 stationsJson（JSON 数组）迁移自建台
#include <ArduinoJson.h>

// minimp3 单头文件解码器（CC0 公共领域）。带 MINIMP3_IMPLEMENTATION 引入实现段后，
// 其内部的 hdr_valid / hdr_compare / hdr_frame_bytes 等静态函数在本文件可直接调用，
// 这样帧长计算与解码器内部完全一致。
// 注意：不要定义 MINIMP3_ONLY_MP3 —— 否则 Layer I / Layer II 的解码分支被裁掉。
#define MINIMP3_IMPLEMENTATION
#include "radio/minimp3.h"
// ★ AAC 解码支持（libhelix，PSRAM 分配）——用于播放图中那些非蜻蜓台
#include "aac_adapter.h"

// ★★★ 官方静态库 libmodules.a 导出的 ES7243E 录音 codec 控制函数 ★★★
//   用于关闭右上角绿色录音 LED（该 LED 由 codec 硬件驱动，不是 GPIO）。
//   符号在库里是 C 链接名（nm 确认类型 T），必须 extern "C" 声明，
//   否则 C++ 名字改编会导致链接失败。
//   参数：addr = 0x21（内部会 slli 1 → 0x42，即 ES7243E 的 I2C 地址）；
//         state = 0 → STOP（关掉录音通道），非 0 → START。
//   反汇编依据：entry a1,80 / extui a2,a2,0,8 / slli a2,a2,1 /
//                extui a3,a3,0,8 / beqz a3, 34d   ← a3==0 走 STOP 分支
extern "C" int es7243e_adc_ctrl_state(int addr, int state);

// ★ 关闭录音 codec（右上角绿色录音 LED）的独立任务。
//   必须在 radioInit() 之前声明：es7243e_adc_ctrl_state() 内部要拿 I2C 互斥量
//   并做重试，同步调用会卡死初始化流程（实测 radioInit 日志断在中途）。
static void radioMicLedTask(void *arg);

// ---------------------------------------------------------------- 配置常量
// 拉流栈：★ 本版起走 HTTPS，WiFiClientSecure::connect() 内部跑 esp-tls/mbedtls
// 握手，峰值栈需求 8~10KB。旧值 4096 → 握手时栈 canary 触发 → panic 重启，
// 而重启后若自动进电台页就会再次握手 → 无限重启循环（实机已复现）。
// 提到 16384 留足握手峰值余量。
#define RADIO_FETCH_STACK   16384            // 实测 radioFetchTask 用 2288 字节
// 解码栈：minimp3 的 mp3dec_decode_frame 实测需 17392 字节（mp3dec_scratch_t 16236B
// 是它的局部变量，在栈上）。旧版只给 24576 → 余量仅约 7KB，切台/重连时叠加调用
// 很容易踩到栈溢出 → panic → 设备重启。提到 32768 留足余量。
#define RADIO_DECODE_STACK  32768
#define RADIO_WRITE_STACK   16384            // ★ 崩溃修复：原 4096 太小，实测栈余量仅剩 2088 字节
                                              //   症状：IllegalInstruction panic（PC 落在函数尾 retw.n），
                                              //   回溯只有一帧 → 栈已损坏踩坏内核结构。
                                              //   原因：radioWriteTask 内有 fade[64](栈 128B)、
                                              //   Serial.printf 格式化、s_stereoBuf 拷贝等，
                                              //   4096 字节余量太紧。
// ★★★ 拉流任务必须放在 core1（不能放 core0）★★★
// 【崩溃根因（2026-12-12 实机定位，定论）】
//   IDF 的任务看门狗（TWDT）在这个 SDK 里的配置是：
//     CONFIG_ESP_TASK_WDT=y
//     CONFIG_ESP_TASK_WDT_TIMEOUT_S=5
//     CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0=y    ← 只检查 core0 的 idle 任务
//     # CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1 is not set  ← core1 不检查
//   Arduino 框架的 enableCore0WDT() 会把 core0 的 idle 任务订阅进 TWDT。
//   而拉流任务在 core0 上、优先级 5，只要它【连续 5 秒不让出 CPU】，
//   core0 的 idle 任务就永远拿不到运行机会 → 无法喂狗 → TWDT 触发 → 整机复位。
//
// 【实机证据（crash.log，2026-12-12 抓取）】
//   E (257893) esp-tls: [sock=51] select() timeout
//   E (257893) TRANSPORT_BASE: Failed to open a new connection: 32774
//   E (257894) HTTP_CLIENT: Connection failed, sock < 0
//   [radio] >> 总速率不足 1395 B/s（门槛 6500）→ 并行连接已满/失败
//   ... 15 秒后 ...
//   E (272923) esp-tls: [sock=51] select() timeout
//   ← 两次「建并行连接」各阻塞了 15.03 秒（257893 → 272923），
//     期间拉流任务在 core0 上一直不让出 CPU → core0 idle 喂不到狗 → 复位。
//   崩溃日志里没有任何 panic / Guru Meditation / Backtrace 记录，
//   正是【硬复位（TWDT）】而非【软件 panic】的典型特征。
//
// 【修法】
//   把拉流任务挪到 core1：core1 没有 idle TWDT 检查，
//   任何长时间的阻塞式网络操作都不会再触发看门狗复位。
//   core1 上已有 decode(prio6) + write(prio6)，fetch(prio5) 优先级最低，
//   不会抢占 I2S 输出与解码的 CPU 时间。
// ★★★ 2026-12-13「颤抖 + 按键失灵」根因修复：任务分核 ★★★
//
// 【实测证据（本轮实机测量）】
//   ① write 任务：i2s_write 阻塞 33ms + 两次写出之间的空闲 33ms
//      → 写出周期 66ms，而写出 8192 字节只够 42.7ms 音频
//      → 实际供给 37kHz，需求 48kHz → DAC 周期性断粮 → 听感「颤抖」。
//   ② loopTask 分段计时（13.5 秒的那一轮）：
//        server=49ms  poll=7987ms  radio=1197ms  render=5463ms
//      poll/render 段各暴涨到秒级 —— 不是 CPU 不够，而是【被抢占】：
//      官方 Button::isPressed() 内部是 `delay(5)` 消抖（最多 5 次 = 25ms），
//      loop 末尾还有 delay(10)。FreeRTOS 的时间片只在【同级】任务间轮转，
//      优先级更高的 write 一旦就绪就【一直抢占】loopTask，
//      直到 write 自己阻塞在 i2s_write 上。
//      → 每次 delay 都可能推迟一整个 write 阻塞窗口，累积成秒级 → 按键失灵。
//   ③ 解码帧全部正常（42.7ms/2048样本/48kHz，零异常帧）→ 数据侧无罪。
//   ④ 把 fetch 降到优先级 4 后出现 8 次分片连接失败（DNS 超时/errno=119）
//      → 阻塞式 getaddrinfo 饿死在低优先级上 → 必须回滚。
//
// 【最终方案：分核】
//   core1：decode(5) + fetch(5) + loopTask(1) + gesture(5) + aht20(2)
//          → 最高优先级只有 5，loopTask 能正常拿到时间片 → 按键恢复
//   core0：WiFi 协议栈 + netTask(1)
//          → ★ core0 【不能】放 write 任务 ★
//            实测崩溃铁证（logs_repro_toggle.log）：
//              E task_wdt: Task watchdog got triggered.
//                 - IDLE (CPU 0)
//                 Tasks currently running: CPU 0: net
//            → core0 被 WiFi 协议栈（net，优先级 23）占满时，
//              空闲任务得不到运行 → 任务看门狗复位（整机重启）。
//              而 write 任务（优先级 7）一旦也放在 core0，
//              它的 40ms 级 i2s_write 阻塞会进一步挤掉 IDLE。
//          → 所以 write 回到 core1，与 decode / fetch 同核（靠优先级区分）。
#define RADIO_FETCH_CORE    1
#define RADIO_DECODE_CORE   1
#define RADIO_WRITE_CORE    1
// ★★★ 2026-12-13「颤抖 + 按键失灵」根因修复：优先级重新分层 ★★★
//
// 【实测证据（本轮实机测量）】
//   ① write 任务：i2s_write 阻塞 33ms + 两次写出之间的空闲 33ms
//      → 写出周期 66ms，而写出 8192 字节只够 42.7ms 音频
//      → 实际供给 37kHz，需求 48kHz → DAC 周期性断粮 → 听感「颤抖」。
//   ② loopTask：单轮耗时 9.7 秒、两轮间隔 11 秒 → loopTask 被彻底饿死
//      → 按键（pollButtons 在 loop 里）完全失灵。
//   ③ PCM 环常年满（1568768 / 1572864）→ 消费速度慢于生产速度，
//      正是「write 任务抢不到 CPU」的旁证。
//   ④ 解码帧全部正常（42.7ms/2048样本/48kHz，零异常帧）→ 数据侧无罪。
//
// 【根因】core1 上 decode 与 write 同为优先级 6：
//   decode 是重 CPU 任务（HE-AAC + SBR），同核同级轮转下把 write 的
//   时间片吃掉 → DMA 供料不及 → 颤抖；同时把 loopTask(prio1) 挤到
//   几乎拿不到时间 → 按键失灵。两个症状同源。
//
// 【新分层】
//   write = 7：I2S 喂料是最高优先级的实时任务，任何时候都要先喂饱 DMA。
//              DMA 缓冲只有 900 帧 = 18.75ms，容错极小。
//   decode = 5：比 write 低一级。它只要跟上实时速度即可（23.4 帧/秒，
//              每帧解码约 3~6ms，CPU 占用很低），降到 5 不影响解码，
//              但能把时间片让给 write 与 loopTask。
//   fetch = 5：★ 必须与 decode 同级，不能再降 ★
//              【实测教训】把它降到 4 后，岷江台出现 8 次分片连接失败
//              （DNS 预解析失败 / 读响应头超时 5s / TCP connect errno=119
//              EHOSTUNREACH），PCM 环被清零 → 播放中断十秒。
//              原因：radioResolveAll() 用的是【阻塞式 getaddrinfo】，
//              fetch 优先级过低时，DNS 响应处理被 WiFi 协议栈回调饿死，
//              连带后续所有分片连接都超时。
//              → 网络拉流对时延敏感，绝不能低于 decode。
#define RADIO_DECODE_PRIO   5
#define RADIO_WRITE_PRIO    7
#define RADIO_FETCH_PRIO    5

// ★ 2026-12-13 256KB → 384KB：CDN 抽签运气差时单片可能拖到 10 秒以上，
//   压缩数据缓冲越深，越能顶住这种长尾（384KB ≈ 36 秒 @10.4KB/s 的 AAC 流）。
#define RADIO_MP3_FIFO_BYTES  (384 * 1024)   // PSRAM
// PCM 缓冲：广播流是「实时推送 + 突发式供流」，实测上游会突然停 3~8 秒。
// PCM 缓冲太浅（0.5~1 秒）时，一次空洞就欠载 → 直接切入静音 → 听感是
// 「一顿一顿 + 尖锐噪音」。这里给到 1MB ≈ 5.3 秒 @48k 立体声，用来扛住空洞。
// ★ 2026-12-13 1MB → 1.5MB：PCM 环是「音频时间」维度的缓冲，
//   1MB 只有 5.3 秒，扛不住换连接重抽签的判定延迟（最坏 3~6 秒）。
//   1.5MB ≈ 8 秒，可覆盖「一次坏签 + 换签」的窗口。
#define RADIO_PCM_FIFO_BYTES  (1536 * 1024)
// 输出预填充门限：起播后先攒够 ~3 秒的 PCM 再开声。
// 这样后面遇到上游空洞时，缓冲里还有余量可以继续播，不会断流。
// ★ 2026-12-13 调整：0.5 秒 → 2 秒
//   单声道 44100Hz = 88200 B/s，96000 字节只有 ~1.1 秒。
//   CDN 供数天然抖动（供 2800、停 200 ms、再供 3000），
//   1.1 秒的初始余量一抖就空 → 补静音 → 听感「颤动」。
//   2 秒余量（176400 字节）能把常见的抖动全部吸收掉，
//   起播延迟增加约 2 秒，换来的是真正连贯的音乐。
// ★ 2026-12-15 调整：3 秒 → 1 秒（264600 → 88200 字节）
//   【为什么】切台时 radioPlay() 会清空 PCM 环，而开声门限要求重新攒够
//   RADIO_PREFILL_MIN 字节 → 门限越大，切台的静音空窗越长。
//   实测：3 秒门限下切台「空闲」最大 2111 ms（用户反馈：切台卡顿）。
//   降到 1 秒 → 空窗预期缩到 ~0.8 秒。
//   （起播余量仍留 1 秒，足以吸收 CDN 常见的供数抖动；欠载由日志持续监控。）
#define RADIO_PREFILL_MIN    88200           // 预填充 ~1 秒（单声道 44100Hz）
#define RADIO_PREFILL_TIMEOUT_MS 12000       // 上游太慢时 12 秒后强制开声

// TCP 接收窗口（socket 层）：lwIP 通告窗口已由重编的 liblwip.a 提到 32768
// （原 SDK 编译期焊死 CONFIG_LWIP_TCP_WND_DEFAULT=5744）。
// socket 层 SO_RCVBUF 只能再往上加一点余量；实测 65536 会耗尽 pbuf 导致
// 吞吐归零（反而更差），32768 是实测的最优点。
#define RADIO_SOCK_RCVBUF     32768
// （RADIO_CONNECT_TIMEOUT_MS 已挪到下面「拉流客户端」区块统一定义为 3000）

#define RADIO_I2S_DMA_COUNT  6
#define RADIO_I2S_DMA_LEN    512             // 帧 → 512*2ch*2B = 2048 字节/块
#define RADIO_I2S_BLOCK_MAX  4092            // legacy I2S 单块 DMA 上限
#define RADIO_I2S_DEFAULT_HZ 16000           // 与官方 initI2S 一致 → 保护 TF 录音

#define RADIO_OUT_CHUNK      4096            // 每次 i2s_write 的字节数
// I2S 互斥量（xI2SMutex，与 unihiker_k10 库共用）的抢锁策略：
// 旧版只等 300ms，拿不到就静默失败 → I2S 时钟仍停在 16000/44100 Hz，
// 却拿 48000 Hz 的 PCM 去播 → 严重变速 → 听感就是一片噪音。
#define RADIO_I2S_LOCK_TRY_MS   500           // 单次等待
#define RADIO_I2S_LOCK_TRIES    4             // 重试次数（合计 2 秒）
#define RADIO_I2S_LOCK_FINAL_MS 10000         // 最后一次长等待（等库里的提示音/录音任务让出锁）
#define RADIO_RETRY_DELAY_MS 1500            // 断流重连间隔
#define RADIO_IDLE_TIMEOUT_MS 60000          // 连续无数据多久判定断流（上游实测空窗可达 8 秒）
#define RADIO_SOCK_READ_MS   1000            // 单次 socket 读的等待上限（缩短是为了切台/停播时能快速察觉会话作废）
#define RADIO_HTTP_TIMEOUT_MS 5000           // 仅 HLS 分片用的 esp_http_client 读阻塞上限（ms）
// TCP 连接超时。
// ★ 从 20000 收紧到 3000：esp_http_client_open() 在握手失败时会一路卡到
//   esp-tls 的 select() 超时（实测 15.03 秒），
//   这 15 秒里拉流任务不让出 CPU → core0 的 idle 任务喂不到看门狗
//   → CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0 触发 → 整机硬复位（无 panic 日志）。
//   自研 socket 客户端的 connect 超时由这里控制，3 秒足够覆盖实测 35~62ms 的
//   正常握手，也足够快速切换到下一个接入点。
#define RADIO_CONNECT_TIMEOUT_MS 3000
// ★ 2026-12-22 前移到常量区：hlsFetchSegmentAdaptive 也要用，避免前向引用未定义宏
#define RADIO_DNS_FAIL_THRESHOLD 3     // 连续几次 DNS 解析失败 → 判定 DNS 失效
#define RADIO_NET_HEAL_COOLDOWN  8000  // 自愈冷却（毫秒），最小间隔
#define RADIO_NET_HEAL_BACKOFF_MAX 30000 // 自愈退避上限（毫秒）

// ============================================================
// ★★★ 2026-12-12 修订：esp_http_client 已弃用于主拉流 ★★★
//
// 【原结论（已被推翻）】
//   曾经认为「chunk 恰好 4096 字节，buffer_size 必须 > 4096」，
//   于是把 buffer_size 从 4096 提到 8192。实测无效，主连接照样停摆。
//
// 【真正的根因（PC 端严格 chunked 解析 + IDF 源码定位）】
//   1) 蜻蜓 CDN 的 chunk 大小是【随机变化】的，实测 96 个 chunk：
//        1399 / 1400 / 2799 / 2800 / 5766 / 7000 / 8646 / 11394 / 11542 / 14449 …
//      并不是固定的 4096。
//   2) IDF 4.4 的 esp_http_client_read() 内部：
//        int need_read = len - ridx;
//        while (need_read > 0 && is_data_remain) {
//            rlen = esp_transport_read(..., byte_to_read, timeout_ms);
//            http_parser_execute(...);
//            ridx += res_buffer->raw_len;      // ← 只有解析器【吐净数据】才计数
//            need_read -= res_buffer->raw_len;
//        }
//      而 http_parser 在 chunked 模式下【收满整个 chunk 才回调 http_on_body】
//      （on_body 里 raw_len += length）。
//   3) ⇒ 只要 chunk 大于「一次传输读」的上限，http_parser 就永远吐不出 raw_len
//      → need_read 永不归零 → 读循环每次都【阻塞满 timeout_ms 后返回 0】。
//
// 【实机症状（完全吻合 crash.log）】
//   [radio] 拉流: 422 B/s | 读调用 1 次(平均 4187 B/次)
//   → 主连接首读拿到 4187 字节（恰好是第一个 chunk 的净数据）后就再无数据；
//   [radio] 拉流: 0 B/s | 读调用 0 次(平均 0 B/次) 空等 1 次
//   → 主连接一次都没成功，全部字节都来自辅助连接。
//
// 【结论】
//   不是 buffer_size 不够，而是 http_parser 的「整块回调」语义 + 读循环必须凑满 len
//   共同导致永久返回 0。
//   → 主拉流改用 radio.cpp 内自研的裸 socket + 流式 chunked 状态机
//     （见下方 httpOpen / httpRead），chunk 大小从此完全不重要。
//   → 这里保留 buffer_size 只是给 HLS 分片下载用（它读的是有限长度的文件流）。
#define RADIO_HTTP_BUF_SIZE   8192

// ---- 新增：帧同步相关 ----
// ★★★ 2026-12-13 重构：取消「尾部保留 4KB」的切窗口方式 ★★★
// 【旧方式的致命问题（实机日志定位）】
//   旧定义 RADIO_MP3_HOLD_BYTES=4096，每轮喂入量 = 窗口水位 - 4096。
//   实机窗口水位恒定 4215 字节 → 每轮实际只喂 119 字节，
//   而 64kbps@44.1kHz 的 MP3 一帧长 208 字节、还需再看到下一帧头 4 字节，
//   → 【永远凑不齐一帧】→ 帧同步判「数据不足」→ 每轮白等，
//   → 窗口水位永远卡在 4KB、解码产出仅 7kHz（需求 48kHz）、
//     且帧对齐失败让 minimp3 每帧走 memset(dec) 慢路径（2877us/帧）→ 白噪音。
//
// 【新方式】
//   整段喂入，【只在「帧头合法 + 下一帧头一致」时才消费字节】；
//   尾部不足一帧的部分自然留在窗口里等下一轮补齐，不丢任何字节。
#define RADIO_MP3_FEED_MAX   24576           // 单次喂给解码器的最大字节数
#define RADIO_MP3_MIN_AVAIL  4096            // 窗口至少这么多字节才动手解码（够找帧）
#define RADIO_MIN_FRAME      64              // 一帧的最小长度（用于判断剩余量）
// ★ 帧同步：缓冲小于这个值时，「找不到可自证帧头」判定为【数据不足】而非【垃圾】。
//   蜻蜓 64kbps@48kHz 的帧长 = 1152*64000/48000/8 = 192 字节；
//   要自证一帧需要「本帧 + 下一帧头」= 192+192+4 ≈ 388 字节。
//   取 4096 是为了让「找帧 + 连续解几帧」一轮能做，容错足够。
#define RADIO_SYNC_MIN_BUF   4096
#define RADIO_FETCH_BUF      8192            // 拉流读缓冲（PSRAM）
#define RADIO_FAIL_MAX       3               // 连续失败多少次自动换台

// ★★★ 2026-12-17 断流后快速切台 / 2026-12-22 改为「尽量保住当前台」★★★
//
// 【2026-12-22 需求变更】用户要求：断流时尽量保持电台不切，
//   只有确认是【电台侧问题】才切台。
//   → 6s 静音只触发「同台自救 + 网络侧判定」，不切台；
//     ≥15s 静音且 radioIsNetFault()==false（网络正常、唯独本台拉不到流）
//     才认定电台侧故障并切台；网络侧故障一律锁台自愈。
//
// 【原需求（2026-12-17）】断流后尽快换台，减小音乐中断时间。
//
// 【现状问题】
//   断流后没有「主动切台」这条路径：
//   · 写任务发现 PCM 空 → 补静音（g_underruns++），但只是被动补静音；
//   · 拉流侧靠 RADIO_IDLE_TIMEOUT_MS(60 秒) 或「PC枯竭」判定才重连，
//     60 秒里用户听到的是【持续静音】，而不是「换一台接着听」。
//
// 【本方案】
//   写任务（最先发现 PCM 空的一方）统计【连续静音时长】，
//   超过 RADIO_FASTFAIL_MS(6 秒) 就置位 g_fastFailReq；
//   fetch 任务（下一次主循环）看到该标志 → 立即 radioAutoNextStation()。
//
// 【★ 计时起点的精确语义（2026-12-17 纠正）】
//   s_silentSince 只在写任务 n==0（PCM 库存耗尽）时启动，
//   n>0（有数据）时清零 —— 所以【静音计时起点 = 库存耗尽时刻】，不是断流时刻。
//   用户真正感知的中断 = 静音判定(6 秒) + 切台后重预填充(1 秒) ≈ 7 秒（原 60 秒）。
//
// 【为什么阈值取 6 秒 —— 「平衡档」】
//   A1 后 PCM 库存实测：中位 299008 B / 最小 241664 B（44100Hz 单声道 16bit）
//   → 库存深度 3.4 秒 / 最小 2.74 秒。
//   ★ 关键推论：同台重连的可用窗口由【库存深度】决定（3.4 秒），
//     不由本阈值决定 —— 阈值只决定「何时放弃同台、切换台」。
//   阈值 6 秒 = 库存耗尽后仍给同台重连【额外 6 秒】，
//     期间重连成功 → 重建库存需 1 秒预填充 → 中断仅约 1 秒（同台内容不中断）；
//     6 秒内没救回来 → 才切台，中断 7 秒。
//   对比 3.5 秒档：重连必须抢在 3.4 秒库存耗尽前成功，否则 3.5 秒即切台，中断 4.5 秒。
//   取舍本质：宁可多等 2.5 秒，也要保住「同台内容不中断」——
//   换台虽能续上声音，但节目内容已变，体感比停 7 秒更差。
//
// 【为什么切台动作放在 fetch 任务】
//   radioAutoNextStation() → radioStop() + radioPlay() 是重操作
//   （停 I2S、重新握手 TLS、分配缓冲），绝不能在写任务（音频链路）里做 ——
//   那会让本就缺数据的音频链路进一步饥饿。
//
// 【防切台风暴】
//   ① 复用 radioAutoNextStation() 内已有的 8 秒切台冷却；
//      ★ 快速切台路径【前置检查】该冷却：命中时不丢弃请求、留到下一轮再试，
//        否则会出现「请求被 8 秒冷却静默吞掉 → 本次断流白白等满 6 秒」。
//   ② 额外要求「上一次快速切台后至少经过 RADIO_FASTFAIL_RETRY_MS(20 秒)」才允许再快速切台；
//   ③ 每次快速切台后清零连续静音计时器。
#define RADIO_FASTFAIL_MS        6000        // 连续静音多久判定为断流（毫秒）
#define RADIO_FASTFAIL_RETRY_MS  20000       // 两次快速切台之间的最小间隔
#define RADIO_FASTFAIL_SIL_BYTES 2048        // 判定「静音」的 PCM 阈值（补静音块大小）
// ★★★ 2026-12-22 尽量保住当前台：电台侧故障确认门槛 ★★★
//   断流 6s 只启动「同台自救 + 网络判定」，【不切台】；
//   只有连续静音 ≥ 15s 且网络探针确认链路正常（= 就这台拉不到流），
//   才认定电台侧故障并切台。网络侧故障一律锁台自愈，绝不切台。
#define RADIO_STATION_BAD_MS     15000       // 网络正常时，连续静音多久才认定电台侧故障

// ★★★ 2026-12-17 同一台「整段重连」次数上限 ★★★
//
// 【要解决的问题】
//   连接级重连（拉流中断后重建整个会话）原先【没有任何次数上限】，
//   于是会形成「重抽签 → 仍慢 → 整段重连 → 仍慢」的无限循环，
//   每轮耗时 3~6 秒，而同台重连的可用窗口只有【缓冲深度 3.4 秒】
//   → 循环会吃光窗口 → 快速切台退化成「①②全部无效后的兜底收尸」。
//
// 【机制分层（三层，缺一不可）】
//   ① 分片级换连接重抽签（速率 < 12000 B/s 或 3 秒无字节）—— 不消耗本预算
//   ② 连接级整段重连（本预算，≤ 2 次）—— 超过即认定「这台拉不动」
//   ③ 台级快速切台（连续静音 ≥ 6 秒）—— 最后手段
//   本上限的意义：让 ③ 的语义从「①②无效后的收尸」变成「同台已用尽 2 次抽签机会」。
//
// 【为什么是 2 次】
//   每轮整段重连 3~6 秒，2 次 ≈ 6~12 秒，已超过缓冲深度 3.4 秒 ——
//   再多给机会也只是延长用户的静音，不如直接换台。
#define RADIO_CONN_RETRY_MAX    2            // 同一台连续「整段重连」上限，超过就换台


// ★★★ 2026-12-13「断流 → 崩溃」根治：PCM 环高水位 ★★★
//
// 【实测因果链（全部来自设备端日志）】
//   ① 解码产出 95~97 kHz，而 I2S 只消费 48 kHz → 解码快 2 倍
//      → PCM 环一路涨到 1.5MB 上限（= 15.6 秒的陈旧音频！）
//   ② PCM 环满 → radioEmitPcm 背压等待 → 2 秒超时 → g_underruns++
//      → 界面显示「断流 N 次」
//   ③ MP3 窗口同时被顶满 384KB → 拉流任务写不进去（背压）
//      → 实测分片下载「速率」从 240000 B/s 掉到 9959 B/s
//        （64kbps 流的断流临界点只有 8000 B/s）
//   ④ 拉流侧背压超过 10 秒 → 【整个分片被丢弃】（radio.cpp 的 10000ms 兜底）
//      → 流数据丢失 → PCM 环被吃空 → 欠载飙升 → 断流 → 崩溃
//
// 【修法：让解码按【实时速率】工作】
//   PCM 环水位高于高水位就暂停解码，等写任务消费掉再继续。
//   这样整条链路按 48kHz 实时流动：
//     · PCM 环稳定在 ~0.5 秒（不再是 15.6 秒的陈旧音频，延迟大幅下降）
//     · MP3 窗口不再顶满 → 拉流任务不再背压 → 分片不再被丢弃
//     · 欠载计数不再飙升 → 界面不再显示「断流」
// ★★★ 2026-12-17 A1 修复：PCM 缓冲深度从 2.6 秒 → 4.5~7 秒 ★★★
//
// 【原实测问题】
//   稳态水位实测 P25=110592 / 中位=139264 / P99=221184 / 最大=229376 B，
//   而 PCM 环设计容量是 1572864 B（1.5MB）。**只用到设计值的 15%**。
//   换算：229376 / 88200 B/s = 2.60 秒 —— 而上游实测空窗可达 8~16 秒，
//   2.6 秒缓冲必然被打穿 → 欠载 → 断流。
//   （144 分钟监控：23 次断流中 18 次在断流前 60s PCM 曾跌破 1 秒水位。）
//
// 【根因：解码节流把水位锁死】
//   1) 高低水位阈值太小（48000 / 24000 = 0.5s / 0.25s）。
//   2) 节流检查在【解码迭代开头】，产出在【迭代末尾】→
//      单轮喂 RADIO_MP3_FEED_MAX(24576B 压缩) = 3.07 秒音频
//      → 一次性灌入 270950 B PCM，节流要等下一轮才检查得到 → 锯齿。
//   3) ★ 更隐蔽：三分支里第一分支 `pcmNow < RADIO_PREFILL_MIN(88200)`
//      优先级最高，且会在水位低于 88200 时【强制解锁】，
//      导致 else 分支的 LOW_WATER 判断永远走不到
//      （进入 else 时必然 pcmNow ≥ 88200，不可能 < 24000）。
//      → 解锁点被硬锁在 1 秒，与 LOW_WATER 无关。
//
// 【本修法】
//   高低水位【同时】拉高到 320KB / 240KB（3.6 秒 / 2.7 秒），
//   形成 2.7~3.6 秒的有效锯齿 + 峰值余量，
//   配合下面把 PREFILL_MIN 的预填充豁免改为「仅在启动阶段生效」，
//   使解锁点真正落在 LOW_WATER 上，缓冲下沿从 1 秒 → 2.7 秒。
//   ★ 不能只提高水位：只提高高水位会让缓冲一直攒到上限，
//     而低水位决定「断供后还能撑多久」——这才是抗空洞的关键。
#define RADIO_PCM_HIGH_WATER 320000          // 3.6 秒 @44.1kHz 单声道 16bit
#define RADIO_PCM_LOW_WATER  240000          // 2.7 秒（低于此值才继续解码）
// 连续读到 0 字节多少次就判定「流已结束」：
// 服务器发完 Content-Length 后 esp_http_client_read 会【立即返回 0】，
// 此时必须退出读流循环，否则空转死循环 → task_wdt 看门狗超时 → 设备复位。
// 25 次 × 20ms 延迟 ≈ 0.5 秒，足够容忍网络抖动又不至于空转。
#define RADIO_ZERO_READ_MAX  25
// 【带宽不足洗牌】连续多少轮「PCM 枯竭但上游还在送数据」就主动重连换档位。
// 每轮 5 秒（诊断周期），2 轮 = 10 秒无有效播放即换连接。
// 太短会频繁重连反而更卡，太长用户会以为死了。
#define RADIO_STALL_MAX      2

// ============================================================
// ★★★ 2026-12-12 参考项目（NaturDetective）对照后的重大修订 ★★★
//
// 【参考项目是怎么做的】
//   main/boards/common/esp32_music.cc:833
//     current_music_url_ = "https://lhttp-hw.qtfm.cn/live/" + radio_id + "/64k.mp3";
//   它【完全没有】任何测速、重连、接入点轮换逻辑：
//     - 就一条连接，Open 成功就一直 Read(4096)
//     - 下载线程 + 播放线程 + 96KB 缓冲，靠 condition_variable 同步
//     - 每帧单独 MP3Decode，喂给 Application 的音频队列
//
// 【PC 端对照实测（2026-12-12，绕过代理）】
//   HTTP  :80  audio/mpeg 成功率 10/10，中位 5561 B/s，最高 8767
//   HTTPS:443  audio/mpeg 成功率  6/10（TLS 握手超时占多数），中位 6239
//   → 协议不是关键：两者速率分布几乎一致，HTTPS 握手成功率反而更差。
//
// 【CDN 的真实限速机制（推翻此前判断）】
//   蜻蜓 CDN 按【每一条 TCP 连接】随机分配带宽档位：
//     同一域名 lhttp-hw.qtfm.cn，连续 8 次连接速率 =
//       13714 / 139 / 0(连不上) / 8092 / 5297 / 4604 / 2796 / 828  B/s
//     中位仅 4~5 KB/s，而 64kbps MP3 需要 8000 B/s 才不断流。
//   ★ 换域名 / 换 IP / 换 UA / 加请求头 【都不能改变档位】——
//     实测 .qtfm.com 系域名解析到的 103.120.80.111 永远返回 HTML 停放页
//     （Content-Type: text/html），根本无法用于拉流；
//     唯一能返回 audio/mpeg 的节点是 123.60.16.94。
//   ★ 只有【重新建立连接】才能重抽一次档位。
//   ★ 而【并行多条连接】可以把档位叠加：
//     实测 3 条并发连接合计 18094 B/s（单条分别 7601 / 1233 / 9260）。
//
// 【所以本版的策略】
//   ① 主连接：连上就持续拉，【不再因为速率偏低就断开重连】
//      —— 参考项目正是这样做到流畅的；我们反复重连反而把
//         已经攒下的音频缓冲全丢掉，永远攒不满。
//   ② 速率判定改为【看 PCM 缓冲水位】而不是【看瞬时 B/s】：
//      只有当 PCM 环真的被吃空、且拉流侧还在送数据时才补一条并行连接。
//   ③ 并行连接：主连接撑不住时，额外开一条连接把字节灌进同一个 MP3 窗口
//      （★ 2026-12-13 起已废弃：多连接字节混灌会打断帧链，改为只测速不混灌。）
//
// ============================================================

// 64kbps MP3 的持续速率需求 = 64000/8 = 8000 B/s
// 留一点余量（突发供流的窗口抖动），判定「这条连接够用」的门槛
//
// ★★★ 2026-12-14 下调 6500 → 4000 ★★★
//   实测（PC 侧 25 秒长测，蜻蜓 MP3 直链真直播流）：
//     lhttp.qtfm.cn      后半段持续 5010 B/s
//     lhttp-hw.qtfm.cn   后半段持续 9863 B/s
//     lhttp.qingting.fm  后半段持续 9911 B/s
//   设备侧实测：主连接 466 秒里有 254 秒是 0 B/s（断续 trickle 形态），
//   剩下的一半速率在 2000~9800 B/s 起伏。
//   ⇒ 门槛若定 6500，会把「慢但够用」的连接判成「带宽不足」而反复重连。
//   ⇒ 4000 只作为「明显供不上」的判据（<4000 连 4000 都不够，音频必断）。
#define RADIO_MIN_STREAM_BPS 4000
// 连续多少秒低于门槛才重连（每轮 1 秒测速）。
//
// ★★★ 2026-12-13 大幅放宽：2 → 12 ★★★
//   【为什么必须放宽】
//     蜻蜓 CDN 的供流是【突发式】的：PC 侧 60 秒长测显示
//     前 3 秒倾泻 49KB，之后长时间 trickle（每秒 200~2700 B/s 起伏），
//     全程平均只有 2711 B/s —— 远低于 8000 B/s 需求。
//     旧策略「连续 2 轮慢就断开重连」在这种供流形态下等于【自杀】：
//       ① 每次重连要走 3 秒连接超时 × 多个接入点（实测 20~40 秒才轮到下一条成功）；
//          这段时间【一个字节都收不到】→ PCM 环被吃空 → 听感就是「无声」。
//       ② 重连后从 CDN 重新抽档，抽到的还是慢档 → 再次触发重连 → 无限循环。
//     实机日志完全印证：「主 2786 B/s → 第 2 轮 → 换接入点 → 连接失败 → 再换 →
//     再失败 → ……」，整段时间零数据。
//   【新策略】
//     ★ 慢档【不再触发重连】——只在【速率够但 PCM 环却在枯竭】时才动，
//       也就是真正出现「供不上」时才换接入点。
//     ★ 12 秒的滑动窗口把突发的平均值也纳入，不会被瞬时空档误判。
#define RADIO_SLOW_ROUNDS     10
// 滑动窗口长度（秒）：把 CDN 的突发供流也计入平均，避免误判
#define RADIO_RATE_WINDOW     12

// ★ 并行连接（治「单连接档位不够」）
//   实测 3 条并发连接合计 18094 B/s，单条分别 7601 / 1233 / 9260 B/s。
//   → CDN 的档位是【按连接】分配的，并行可以把多条连接的带宽叠加。
//   PC 实测 4 条并发合计 13972 B/s（64kbps MP3 需要 8000 B/s）。
//   提到 4：蜻蜓单连接中位只有 4~5 KB/s，2 条不足以覆盖 8000 B/s 需求。
#define RADIO_PAR_CONN_MAX    4
// 并行连接的单条读缓冲（每条都要独立的缓冲，不能共用 fetchBuf）
#define RADIO_PAR_FETCH_BUF   4096

#define RADIO_DEC_BATCH      12              // 单轮最多解多少帧（控制持锁时长）

#define RADIO_CUSTOM_MAX 16

// ============================================================
// ★★★ 2026-12-17 运行时有序台单（支持增删 / 排序 / 置顶）★★★
// ============================================================
//
// 【为什么需要】
//   内置台是【编译期 static const 数组】（include/radio/stations.h，135 个），
//   写死在固件里 → 运行时既不能增删，也不能改顺序。
//   而用户需求是：三击置顶/后移 + setup 网页手动增删排序。
//
// 【设计：有序索引表（order table）】
//   s_order[i] = 【逻辑位置 i】对应的【源索引】
//     源索引 0..134    → 内置台 RADIO_BUILTIN[]
//     源索引 135..150  → 自定义台 s_custom*[]
//   台单的所有访问函数（radioCount / radioName / radioUrl / radioPreset*）
//   统一改走这张表 → 增删排序只改表，不动数据本体。
//
// 【持久化】NVS namespace "radio"
//   key "custom" : 自定义台数组（台名+地址）—— 权威来源
//   key "order"  : 顺序表（int16 数组）
//   ★ stationsJson（老机制）保留为【存量导入入口】：
//     仅当 NVS 的 custom 表为空时导入一次，导入后以 NVS 为准。
//
// 【默认顺序】内置台按 stations.h 原序，自定义台接在后面。
//   —— 与历史行为完全一致（老固件就是「内置 135 + 自定义 N」）。
#define RADIO_ORDER_MAX   (RADIO_BUILTIN_COUNT + RADIO_CUSTOM_MAX)
#define NVS_NS_RADIO      "radio"
#define NVS_KEY_CUSTOM    "custom"
#define NVS_KEY_ORDER     "order"
#define NVS_KEY_DELMASK   "delmask"
#define NVS_KEY_DELPOS    "delpos"

static int16_t  s_order[RADIO_ORDER_MAX];      // 逻辑位置 → 源索引
static uint16_t s_orderCount = 0;

// ★ 已删除内置台的位掩码（持久化）
//   内置台的数据本体写死在固件里，删掉后如果只从顺序表移除，
//   重启时 radioOrderDefault() 会把它【原样加回来】—— 用户会发现"删不掉"。
//   → 用位掩码记住"哪些内置台被用户删了"，NVS key "delmask"（18 字节）。
//   自建台不存在这个问题（删了就是从数组里真的删掉）。
#define RADIO_DELMASK_BYTES ((RADIO_BUILTIN_COUNT + 7) / 8)
static uint8_t  s_delMask[RADIO_DELMASK_BYTES] = {0};

// ★ 被删除内置台【原来的逻辑位置】（持久化，NVS key "delpos"）
//   用途：点「恢复」时把台放回它被删掉的那一格，而不是按内置台原始顺序插。
//   编码：0 = 没记录；n>0 → 原来的逻辑位置 = n-1。
//   （不用 int8 存位置是因为 0 既是合法位置又是"无记录"，会打架。）
#define RADIO_DELPOS_BYTES RADIO_BUILTIN_COUNT
static uint8_t  s_delPos[RADIO_DELPOS_BYTES] = {0};

static inline bool radioIsDeleted(int builtinIdx) {
    if (builtinIdx < 0 || builtinIdx >= RADIO_BUILTIN_COUNT) return false;
    return (s_delMask[builtinIdx >> 3] >> (builtinIdx & 7)) & 1;
}
static inline void radioMarkDeleted(int builtinIdx) {
    if (builtinIdx < 0 || builtinIdx >= RADIO_BUILTIN_COUNT) return;
    s_delMask[builtinIdx >> 3] |= (uint8_t)(1 << (builtinIdx & 7));
}
static inline void radioUnmarkDeleted(int builtinIdx) {
    if (builtinIdx < 0 || builtinIdx >= RADIO_BUILTIN_COUNT) return;
    s_delMask[builtinIdx >> 3] &= (uint8_t)~(1 << (builtinIdx & 7));
}

// 调试台 override（radioPlayUrl 用）
//   不占用 s_custom 槽位、不进顺序表、不落盘 —— 避免污染用户的台单。
static char s_overrideUrl[300] = {0};
static char s_overrideName[32] = {0};
static bool s_overrideOn = false;

// ---------------------------------------------------------------- 内存诊断
//
// 【为什么要单独盯「内部 SRAM」】—— 参考项目 NaturDetective 的教训：
// 它在播电台前后专门打印 esp_get_free_heap_size() /
// esp_get_minimum_free_heap_size() / heap_caps_get_free_size(MALLOC_CAP_INTERNAL)
// 四个值，说明它踩过「电台播放把内存吃光」的坑。
//
// esp_get_free_heap_size() 把 PSRAM 一起算进去（我们日志显示「堆余 5728603」，
// 看着很充裕），但 K10 的**内部 SRAM 只有 320KB 左右**（开机日志 free=272792），
// 而 WiFi 协议栈 + lwIP + TLS 握手全靠内部 SRAM。
// 一旦某个大缓冲没拿到 PSRAM、回退到内部 SRAM，就会把协议栈的内存抢光 →
// 连接假死 → 「彻底无声」；或者直接分配失败 → panic 重启。
//
// 所以两个值都要盯：
//   堆余     = 总剩余（含 PSRAM）
//   内部余量 = MALLOC_CAP_INTERNAL 剩余（真正紧张的量）
//   最小堆   = 历史最小剩余（低水位一旦创纪录就说明踩过内存坑）
static uint32_t g_minHeapEver = 0xFFFFFFFF;   // 历史最小内部 SRAM 余量
static uint32_t g_lowMemEvents = 0;           // 内部 SRAM 低水位告警次数

static void radioMemCheck(const char *tag) {
    uint32_t heap = esp_get_free_heap_size();
    uint32_t minHeap = esp_get_minimum_free_heap_size();
    uint32_t internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    uint32_t minInternal = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    if (internal < g_minHeapEver) g_minHeapEver = internal;
    // 内部 SRAM 低于 24KB 视为危险（WiFi 协议栈会开始出问题）
    if (internal < 24 * 1024) {
        g_lowMemEvents++;
        Serial.printf("[radio] !! 内部 SRAM 告急：%u 字节（tag=%s，最小堆 %u）\n",
                      (unsigned)internal, tag, (unsigned)minHeap);
    }
    Serial.printf("[radio] 内存[%s]: 堆余 %u | 内部 SRAM 余 %u | 内部最大连续块 %u | 最小堆 %u | 最小内部 %u\n",
                  tag, (unsigned)heap, (unsigned)internal,
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                  (unsigned)minHeap, (unsigned)minInternal);
}

// 分配缓冲区：优先 PSRAM；**但如果内部 SRAM 已经紧张，就宁可不分配**，
// 也绝不让大缓冲回退到内部 SRAM 去抢协议栈的内存。
// 旧版逻辑是「PSRAM 失败就回退内部」→ 1MB PCM 缓冲 + 256KB MP3 缓冲
// 会直接吃掉 K10 的全部内部 SRAM → WiFi 假死 / panic。
static uint8_t *radioAllocBuf(size_t bytes, const char *tag) {
    uint32_t internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    uint8_t *p = (uint8_t *)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p) return p;
    // PSRAM 分配失败：只有在内部 SRAM 还很充裕时才允许回退
    if (internal > 96 * 1024) {
        p = (uint8_t *)heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
        if (p) {
            Serial.printf("[radio] %s(%u 字节) 回退到内部 SRAM（当前内部余 %u）\n",
                          tag, (unsigned)bytes, (unsigned)internal);
            return p;
        }
    }
    Serial.printf("[radio] %s(%u 字节) 分配失败（PSRAM 不足，内部 SRAM 仅 %u，放弃回退）\n",
                  tag, (unsigned)bytes, (unsigned)internal);
    return nullptr;
}

// ---------------------------------------------------------------- 线性窗口
// MP3 缓冲不能用环形：喂给解码器的数据必须「连续」，否则 minimp3 的
// mp3d_find_frame 会在跨尾部拼接处看到假帧头。
// 线性窗口 = buf[head .. head+count) 连续可用；尾部空间不足时把数据搬到头部。
//
// ★★★ 2026-12-13 关键修复：改为【真环形】，消除持锁 memmove ★★★
//
// 【旧实现的病根】旧版是「线性窗口 + 归并」：写指针越过尾部时
//   memmove(buf, buf+head, count) 把全部数据搬到开头。
//   MP3 窗口容量 384 KB，稳态水位实测长期在 300 KB 以上
//   （日志「MP3=390404」已超过容量，说明持续触发归并）
//   → 每次 write 都要 memmove 300+ KB ≈ 8~12 ms，
//     而且这段 memmove 是在【持有 g_fifoLock】的状态下做的
//     → decode 任务长时间霸占锁 → fetch/loopTask 被饿死
//     → 按键失灵 + 拉流速率波动。
//
// 【为什么可以改成环形】唯一需要「连续数据」的地方是解码器：
//   radio.cpp:3991 memcpy(s_mp3Copy, g_mp3Win.data(), feed)
//   但它本来就要拷到本地副本 s_mp3Copy 里逐帧解码
//   → 窗口内部是否连续【根本不重要】！
//   改成环形后，data() 换成 copyOut()（分段拷贝到调用方缓冲），
//   语义完全不变，但写侧永远不需要 memmove。
struct ByteWindow {
    uint8_t *buf = nullptr;
    size_t   cap = 0, head = 0, count = 0;

    bool init(size_t bytes, const char *tag) {
        buf = radioAllocBuf(bytes, tag);
        if (!buf) {
            Serial.printf("[radio] 缓冲 %s 分配失败 (%u 字节)\n", tag, (unsigned)bytes);
            return false;
        }
        cap = bytes; head = 0; count = 0;
        Serial.printf("[radio] 缓冲 %s: %u 字节 @ %s\n", tag, (unsigned)bytes,
                      (buf >= (uint8_t *)0x3C000000) ? "PSRAM" : "内部");
        return true;
    }
    void clear() { head = 0; count = 0; }
    size_t size() const { return count; }
    // 「还能装多少数据」——用于拉流任务的背压判断（数据占用量语义）
    size_t freeSpace() const { return cap - count; }

    // ★ 从窗口头部拷出 n 字节到 dst（分段拷贝，支持跨尾部）。
    //   返回实际拷贝量。调用方【必须在持锁状态下】调用（与旧 data() 等价）。
    size_t copyOut(uint8_t *dst, size_t n) {
        if (n > count) n = count;
        if (!n) return 0;
        size_t first = cap - head;
        if (first > n) first = n;
        memcpy(dst, buf + head, first);
        if (n > first) memcpy(dst + first, buf, n - first);
        return n;
    }

    // 写入 n 字节（可能跨尾部，分两段拷贝）。返回实际写入量。
    // ★ 不做任何 memmove：耗时只与 n 成正比，与缓冲水位无关。
    size_t write(const uint8_t *d, size_t n) {
        if (n > cap - count) n = cap - count;      // 数据量真的装不下 → 截断（调用方应背压）
        if (!n) return 0;
        size_t wpos = (head + count) % cap;         // 写指针
        size_t first = cap - wpos;
        if (first > n) first = n;
        memcpy(buf + wpos, d, first);
        if (n > first) memcpy(buf, d + first, n - first);
        count += n;
        return n;
    }
    void skip(size_t n) {
        if (n > count) n = count;
        head = (head + n) % cap;
        count -= n;
        if (!count) head = 0;
    }
};

// ---------------------------------------------------------------- 环形缓冲
// PCM 侧用环形缓冲：写入按整帧、读取按固定块，跨尾部无妨。
//
// ★★★ 2026-12-13 关键修复：真正的环形（免 memmove 归并）★★★
//
// 【旧实现的病根】旧版是一个【线性窗口 + 归并】：写指针越过尾部时，
//   memmove(buf, buf+head, count) 把全部数据搬到开头再写。
//   PCM 环容量 = 1.5 MB，稳定播放时长期【写满】→ 每一次 write 都要
//   memmove 1.5 MB。而这 1.5 MB 位于 PSRAM，memmove 1.5MB 实测要
//   【30~35 ms】——正好等于实测到的「写出间隔空闲 33 ms」。
//
// 【为什么这是颤抖的根因】
//   write 任务的循环周期 = 空闲(33ms，memmove) + 阻塞(33ms，i2s_write 等 DMA)
//                        = 66 ms
//   但每次只写了 42.7 ms 的音频 → 实际播放速率 = 42.7 / 66 = 64.7%
//   → 48000 × 0.647 = 31.1 kHz
//   实测「有效速率：解码产出 29862 Hz vs I2S 实写 29458 Hz」——完全吻合。
//   → 音频被【恒定降速 35%】播放，同时 DMA 周期性断粮 → 听感就是颤抖。
//
// 【修法】改成真正的环形缓冲：
//   写指针 = (head + count) % cap，读指针 = head，
//   跨尾部时【分段拷贝】，永远不做 memmove。
//   每次 write 的耗时只与「本次写入量」成正比（几 KB），与缓冲水位无关。
//
// 【附带收益】write 不再长时间持有 g_fifoLock → loopTask 的 radioStop()
//   不会被 1.5MB memmove 堵死 33ms → 按键不再「按了没反应」。
struct ByteRing {
    uint8_t *buf = nullptr;
    size_t   cap = 0, head = 0, count = 0;   // head = 读指针, count = 有效字节数

    bool init(size_t bytes, const char *tag) {
        buf = radioAllocBuf(bytes, tag);
        if (!buf) {
            Serial.printf("[radio] 缓冲 %s 分配失败 (%u 字节)\n", tag, (unsigned)bytes);
            return false;
        }
        cap = bytes; head = 0; count = 0;
        Serial.printf("[radio] 缓冲 %s: %u 字节 @ %s\n", tag, (unsigned)bytes,
                      (buf >= (uint8_t *)0x3C000000) ? "PSRAM" : "内部");
        return true;
    }
    void clear() { head = 0; count = 0; }
    size_t available() const { return count; }
    size_t freeSpace() const { return cap - count; }

    // 写入 n 字节（可能跨尾部，分两段拷贝）。返回实际写入量。
    // ★ 不做任何 memmove：耗时只与 n 成正比，与缓冲水位无关。
    size_t write(const uint8_t *d, size_t n) {
        if (n > cap - count) n = cap - count;   // 空间不足 → 截断（调用方应背压）
        if (!n) return 0;
        size_t wpos = (head + count) % cap;      // 写指针
        size_t first = cap - wpos;
        if (first > n) first = n;
        memcpy(buf + wpos, d, first);
        if (n > first) memcpy(buf, d + first, n - first);
        count += n;
        return n;
    }
    void skip(size_t n) {
        if (n > count) n = count;
        head = (head + n) % cap;
        count -= n;
        if (!count) head = 0;
    }
    size_t read(uint8_t *d, size_t n) {
        if (n > count) n = count;
        if (!n) return 0;
        size_t first = cap - head;
        if (first > n) first = n;
        memcpy(d, buf + head, first);
        if (n > first) memcpy(d + first, buf, n - first);
        skip(n);
        return n;
    }
};

// ---------------------------------------------------------------- 全局状态
static ByteWindow g_mp3Win;                 // MP3 线性窗口（连续，可直接喂解码器）
static ByteRing   g_pcmRing;                // PCM 环形缓冲
static SemaphoreHandle_t g_fifoLock = nullptr;

static uint8_t *s_fetchBuf = nullptr;       // 拉流读缓冲（PSRAM，8KB）
static uint8_t *s_mp3Copy = nullptr;        // 解码用的本地副本（PSRAM，24KB）

static volatile bool     g_run = false;      // 播放总开关

// ★ 模拟流模式（2026-12-13）：用串口灌入 MP3 字节，替代网络拉流。
//   目的：把「无声」的根因在【网络带宽】与【设备端解码/播放链路】之间一刀切开。
//   开启后：fetch 任务完全不联网（不碰 g_mp3Win），decode/write 任务照常工作。
static volatile bool     g_dlSim = false;

// ★ 并行抽签连接数（串口命令 "par N" 可调，0 = 只用主连接）
//   用途：做「单连接 vs 多连接」对照实验 —— 判定 CDN 限速是按连接分配，
//   还是多连接反而互相拖累。
//
// ★★★ 2026-12-14 2 → 3：增加抽签机会 ★★★
//   实测：蜻蜓 MP3 直链的带宽档位按【TCP 连接】随机分配，
//   同一时刻各连接实测 0 / 4194 / 9783 / 19325 B/s —— 差异极大。
//   实测 466 秒里有 254 秒主连接是 0 B/s，而【辅助连接同时在跑】。
//   → 多开一条连接 = 多一次抽签机会，能显著提高「拿到好档位」的概率。
//   代价：多一个 socket + 4KB 读缓冲（PSRAM），可接受。
static volatile int      g_parMax = 3;
static volatile uint32_t g_gen = 0;          // 会话代次：每次播放/停止都 +1
static volatile bool     g_connected = false;
static volatile uint8_t  g_state = RADIO_IDLE;
// ★★★ 2026-12-23：拉流任务是否【仍在网络上下载】★★★
//
// 【解决什么问题】——「状态标志与实际流水脱节」
//   g_state 是【控制面意图】（谁调用了 stop、切到哪一步），
//   g_run  是【会话开关】，两者都 ≠ 【数据面事实】（此刻是否还在下载字节）。
//   radioStop() 会【立刻】把 g_state 置成 RADIO_IDLE，但它只给拉流任务
//   发了一个【作废信号】（g_run=false + g_gen++），并不等它退出：
//   拉流任务要等当前这次阻塞调用返回才会发现作废。期间 socket 还在下载。
//   不可中断的阻塞点（实测耗时）：
//     · getaddrinfo 阻塞式 DNS   ≈14 s（radioResolveAll）
//     · TLS 握手 setTimeout(3)   ≈3  s
//     · TCP connect              =3  s（RADIO_CONNECT_TIMEOUT_MS）
//     · httpRead 单次读          =1  s（RADIO_SOCK_READ_MS）
//   → 对外就出现「radio 命令报『已停止』，实际还在下载」。
//
// 【本标志的用法（刻意收窄到最低风险）】
//   只用于【状态文字】的准确性，不参与任何控制流 → 零回归风险。
//   置位/清零全部由拉流任务自己做（它才知道自己还在不在下载）。
static volatile bool     g_fetchActive = false;
static volatile int      g_curIndex = 0;
static volatile uint32_t g_bytesIn = 0, g_framesOut = 0;
static volatile uint32_t g_underruns = 0, g_reconnects = 0, g_resyncs = 0;
static volatile uint16_t g_hz = 0, g_kbps = 0;
// ★ 2026-12-15：URL 声明的内容码率（AAC-TS 拿不到帧头码率时的来源，见 radioUrlKbps）
static volatile uint16_t g_urlKbps = 0;
static volatile uint8_t  g_ch = 0;
// ★ 输出声道数：降混后固定为 1（单声道），与参考项目一致。
//   g_ch 保留 MP3 原始声道数（用于显示），g_outCh 是真正写进 I2S 的格式。
static volatile uint8_t  g_outCh = 1;
static volatile uint8_t  g_layer = 0;
// ★ 当前台的编码格式：0=MP3 1=AAC-ADTS 2=AAC-TS（由台单 codec 或 URL 推断）
static volatile uint8_t  g_codec = 0;
// ★ 编码格式是否已由【运行时内容嗅探】锁定。
//   URL/台单只能给「猜测」，真实格式必须看字节：
//   蜻蜓的 MP3 直链全都含 "/live/"（曾被误判成 AAC-TS → 永久无声）。
//   解码任务拿到第一批数据后会嗅探一次，锁定后不再改。
static volatile bool     g_codecLocked = false;
// ★ 2026-12-15：改为 uint32_t —— 直连实测速率可到 181 KB/s（×8 ≈ 1.45 M kbps），
//   uint16_t 会在 65535 处溢出成错误的小值。
static volatile uint32_t g_netKbps = 0;
static volatile int      g_httpCode = 0;
static volatile uint32_t g_lastDataMs = 0;
static volatile uint16_t g_appliedHz = 0;    // I2S 当前工作频率（播放期间锁定）
static volatile bool     g_hzVerified = false; // 首帧是否已校正过采样率
// 输出门控：采样率定死之前，write 任务禁止碰 I2S。
// 这是噪音修复的关键——write 任务优先级 6、decode 任务优先级 4 且同在 core 1，
// write 任务一旦持锁做 i2s_write(portMAX_DELAY)，decode 任务发起的采样率校正
// 会被直接饿死（300ms 必然超时）→ 时钟与数据采样率不匹配 → 全台噪音。
static volatile bool     g_outEnabled = false; // 允许把 PCM 写进 I2S
static volatile bool     g_hzError = false;     // 采样率校正失败 → 本台作废
static volatile uint8_t  g_failCount = 0;    // 当前台连续失败次数
static volatile uint8_t  g_stallRounds = 0;  // 连续「带宽不足」轮数（触发主动重连洗牌）
// ★★★ 2026-12-14 WiFi/DNS 自愈状态 ★★★
//   【实测背景】设备连续运行约 10 分钟后，DNS 全面失效：
//     hostByName(): DNS Failed for api.open-meteo.com / v1.hitokoto.cn /
//     stream.hrbtv.net / ls-hw.qtfm.cn …（连天气、词典这些无关服务也解析不了）
//   → 此时所有电台台都连不上（岷江台也播不了），
//     但【音频链路本身是好的】——纯粹是网络层掉了。
//   → 必须在网络电台页做「自愈」：重新拉起 WiFi 关联，DNS 通常随之恢复。
//
//   g_dnsFailCount : 连续 DNS 解析失败次数（拉流侧累加，成功即清零）
//   g_netHealMs    : 下次允许执行网络自愈的时间戳（退避用）
//   g_netHealCount : 本次会话已执行的自愈次数（用于退避递增 + 日志）
static volatile uint8_t  g_dnsFailCount = 0;
static volatile uint32_t g_netHealMs = 0;
static volatile uint8_t  g_netHealCount = 0;
// 本次自愈是否正在执行（避免重复进入）
static volatile bool     g_netHealing = false;
// 供 UI 显示：「正在修复网络…」
static volatile uint8_t  g_netHealState = 0; // 0=正常 1=正在重连WiFi 2=已恢复
// ★ 连续「速率过低」秒数（拉流侧测速，触发换接入点 → 换 CDN 节点 → 换限速档位）
static volatile uint8_t  g_slowRounds = 0;
// ★ 主连接被换成备用连接时置位：解码任务需要复位 mp3dec_t
//   （bit reservoir 必须清零，否则解出的是上一条流的残响 → 噪音）
static volatile bool     g_decReset = false;
static volatile uint32_t g_decFail = 0;      // 解码失败（帧头合法但解不出）的帧数
static volatile uint32_t g_decOk = 0;        // 成功解码的帧数
// RSSI 缓存：radio 任务【不能】直接调 WiFi.RSSI()。
// 实测在 radio 任务里调 WiFi.RSSI() → esp_wifi_sta_get_ap_info() →
// Core 1 panic (StoreProhibited) → 设备随机重启（addr2line 实测回溯：
// radioWriteTask → WiFiSTAClass::RSSI → esp_wifi_sta_get_ap_info）。
// 改为由主循环 radioTick() 读取并缓存，radio 任务只读缓存。
static volatile int      g_rssi = 0;
// 会话代次：解码器状态只由解码任务按代次自行初始化（避免主任务与解码任务
// 并发操作 mp3dec_t → 数据竞争 → 解出乱码）
static volatile uint32_t g_decGen = 0;
// ★ 2026-12-14：解码任务【独占】的当前会话代次。
//   只有解码任务会写它（radioDecodeTask），主任务绝不碰 → 不存在竞态窗口。
static volatile uint32_t g_decEmitGen = 0;
// ★ 2026-12-14：本批（copyOut 取出的那一段）数据所属的会话代次。
//   解码任务在 copyOut 之前写入，radioEmitPcm 只读比对。
//   切台瞬间取到的旧字节 → 代次随后变化 → 只丢这一批 PCM，
//   而【不是】整轮丢弃 → 对已验证通过的 AAC 台播放零影响。
static volatile uint32_t g_decBatchGen = 0;
// ★ 2026-12-14：因切台而丢弃的「过期」字节批次计数（诊断用）
static volatile uint32_t g_staleFeed = 0;
static volatile uint32_t g_startMs = 0;   // 起播时刻（用于输出预填充门限的兜底超时）
// ★ 2026-12-17 断流后快速切台：
//   g_fastFailReq 由【写任务】置位（它最先发现 PCM 空），
//   由【fetch 任务】消费并执行切台 —— 跨任务只传标志，不传数据，无竞态。
static volatile uint8_t  g_fastFailReq = 0;   // 1 = 请求快速切台
static volatile uint32_t g_fastFailMs = 0;     // 连续静音时长（诊断用）
static volatile uint32_t g_fastSwitches = 0;   // 快速切台次数（诊断用）
static uint32_t g_lastFastSwitchMs = 0;       // 上次快速切台时刻（非 volatile，仅 fetch 任务访问）
// ★ 2026-12-17：同一台连续「整段重连」次数（上限 RADIO_CONN_RETRY_MAX）。
//   连上即清零；切台时清零（新台新预算）。
static volatile uint8_t  g_connRetry = 0;

// 音频流水诊断（定位「不连贯」）：解码产出 vs 输出取走 vs I2S 实际写入
static volatile uint32_t g_pcmProduced = 0;  // 解码写入 PCM 环的总字节
static volatile uint32_t g_pcmTaken = 0;     // 输出任务从 PCM 环取走的总字节
static volatile uint32_t g_i2sWritten = 0;   // i2s_write 实际写进 DMA 的总字节
static volatile uint32_t g_i2sTimeout = 0;   // i2s_write 超时次数
static volatile uint32_t g_silWrites = 0;  // 欠载补静音写入次数（诊断用）
static volatile uint32_t g_framesDecoded = 0;// 已解出的帧数（用于算每帧产出字节）
static volatile uint16_t g_i2sRealHz = 0;    // 硬件【实际】生效的 I2S 采样率（i2s_get_clk 读回）
static volatile bool     g_hzMismatch = false;// 硬件速率 != 数据速率 → 需要软件重采样
static volatile uint8_t  g_volume = 25;       // 软件音量百分比（K10 板无数字音量调节，只能软缩放；调试期压到 25%）
static volatile bool     s_volDiagPending = false; // 请求打印缩放后 PCM 峰值（验证 0% 真静音）
static volatile uint32_t g_decUs = 0;         // 解码累计耗时（微秒）
static volatile uint32_t g_decTimerFrames = 0;// 计入耗时的帧数
// 拉流诊断：定位「拉得慢」到底卡在哪一步
static volatile uint32_t g_fetchCalls = 0;   // httpRead 成功次数
static volatile uint32_t g_fetchTimeouts = 0;// 空读次数（本轮无数据）
// ★ 主连接单独累计的字节数（★ 修速率重复计数）：
//   g_bytesIn 含【所有】连接（主 + 辅助），若用它算"主连接速率"，
//   再把辅助的增量加一遍 → 总数翻倍 → 日志里"主 1379 + 辅助 1379"
//   数值完全相同（正是这个 bug 的指纹）。
static volatile uint32_t g_mainBytes = 0;
// 连续「读到 0 字节」的次数：服务器把 Content-Length 读完时 read 立即返回 0，
// 不加保护会变成空转死循环 → task_wdt 看门狗超时 → 设备复位。
static volatile uint32_t g_zeroReads = 0;
static volatile uint32_t g_chunkLines = 0;   // 解析 chunk 长度行的次数
static volatile uint32_t g_chunkBytes = 0;   // 最后一个 chunk 的长度
static char     g_err[40] = {0};
static char     g_url[160] = {0};
static char     g_host[64] = {0};
static char     g_path[128] = {0};
static char     s_connUrl[160] = {0};

// 三个任务的句柄（用于打印栈余量，定位栈溢出）
static TaskHandle_t s_taskFetch = nullptr;
static TaskHandle_t s_taskDecode = nullptr;
static TaskHandle_t s_taskWrite = nullptr;

// PCM 幅度诊断（用于实机判断「是音乐还是噪音」）
static uint64_t g_pcmSqAcc = 0;
static uint32_t g_pcmCnt = 0;
static uint16_t g_pcmPeak = 0;
// 过零率（Zero-Crossing Rate）—— 客观区分「音乐」与「白噪声」的判据：
//   白噪声：每个采样点几乎都变号 → 过零率 ≈ 采样率的一半（44.1kHz → ~22000 Hz）
//   音乐  ：波形有低频包络，过零率通常只有 1000~6000 Hz
// 噪音 bug（bit reservoir 被 memset 清零）修复后，这个值会从「接近采样率一半」
// 掉到正常音乐区间，是不靠耳朵也能看出来的硬证据。
static uint32_t g_pcmZc = 0;
static uint32_t g_rmsMin = 0xFFFFFFFF, g_rmsMax = 0;
static uint32_t g_statTick = 0;

static mp3dec_t g_dec;                      // 解码器状态（静态分配，不占堆）

static int16_t  s_pcmFrame[1152 * 2];        // 单帧 PCM 输出
static uint8_t  s_outBuf[RADIO_OUT_CHUNK];// ★ 单声道 PCM → 立体声帧的转换目标缓冲（L==R）。
//   【★★★ 2026-12-13 关键修复：之前这里写错了 2 倍，是「一直颤抖」的真凶 ★★★】
//   s_outBuf 是 RADIO_OUT_CHUNK 字节的【单声道】PCM
//       → 单声道样本数 = RADIO_OUT_CHUNK / 2
//   每个单声道样本要复制成 2 个 int16（L、R），
//       → 立体声帧数 = RADIO_OUT_CHUNK / 2
//       → 需要的 int16 个数 = RADIO_OUT_CHUNK / 2 × 2 = RADIO_OUT_CHUNK
//   旧代码声明 s_stereoBuf[RADIO_OUT_CHUNK / 2]（只有一半空间），
//   于是 write 任务里的上限判断把 nFrames 截到 RADIO_OUT_CHUNK/4，
//   每轮【丢掉一半 PCM】，I2S 实际写入速率只有真实值的一半
//   → 播放速率错乱 → 听感就是「一直颤抖、无法听」。
static int16_t  s_stereoBuf[RADIO_OUT_CHUNK];
static uint8_t  s_silenceBuf[1024] = {0};  // 欠载补静音用
// 淡入淡出：欠载时不要「音乐→静音」硬切（那一声就是刺耳噪音），
// 而是用 32 帧斜坡淡出到 0；恢复播放时再用 32 帧斜坡淡入。
static int16_t  s_fadeTail[64];        // 上次写出的最后 32 个立体声帧
static int32_t  s_fadeLevel = 32;      // 0=全静，32=全音量

// ============================================================
// ★★★ 2026-12-14 波形采集（时域示波器）★★★
// ============================================================
// 【数据从哪来】
//   write 任务里 dst[] 是【即将写进 I2S 的真实 PCM】：
//     单声道 → 立体声复制(L==R) → 软件音量缩放 → 淡入淡出
//   全部做完之后的 dst[i*2]（L 槽）就是耳朵实际听到的那一路信号。
//   ★ 采样点必须落在音量缩放与淡入【之后】，否则画出来的波形
//     和听到的声音对不上（用户看着波形大、听着没声，或反过来）。
//   ★ 只读 dst[]，不改动它一个字节 → 音频链路完全不受影响。
//
// 【为什么用环形缓冲而不是每次现取】
//   PCM 是流式的，写任务每 42.7ms 才产出一批。主循环要画的是
//   「最近 20ms 的一个时间窗」，所以必须把最近 4096 个样本留住，
//   随时可以回看。4096 样本 @44.1kHz ≈ 93ms，足够画 20ms 窗。
//
// 【并发安全】
//   写侧只写、写的是环形缓冲的单个位置；读侧读的是整段。
//   读到的样本可能是「半个旧半个新」，但只影响显示，
//   不会破坏任何东西 → 不需要互斥量（加锁反而会跟写任务抢时间）。
static int16_t  s_waveRing[4096];     // 最近 4096 个单声道样本（L 槽）
static volatile uint32_t s_waveWr = 0;   // 写指针（单调递增）
static volatile uint32_t s_waveFilled = 0;// 已写入样本数（饱和在 4096）


// ============================================================
// ★★★ 2026-12-13「颤抖」诊断量（write 任务专用）★★★
// ============================================================
// 【为什么要有这些量】
//   现象：播放 5 秒后开始颤抖，且此时按键全部失灵。
//   两个症状同时出现，强烈指向【CPU 调度被饿死】，而非音频数据本身有问题。
//   但必须用测量确认，不能靠推理。
//
// 【s_i2sGap* 的含义】
//   两次 i2s_write 调用【开始时刻】之间的间隔。
//   正常值：outBytes(8192) / (48000Hz × 4B) = 42.7 ms
//   - 若 gap 稳定在 42.7ms 附近 → 供给节奏正常，问题不在写侧。
//   - 若出现远大于 42.7ms 的 gap（且 written == outBytes）→
//     说明 write 任务两次运行之间隔了很久 → 期间 PCM 没写进 DMA →
//     DAC 断粮 → 听感颤抖。
//
// 【s_env* 的含义】
//   真正写进 I2S 的【音频包络】：每轮写出后算一次 RMS，连续记录 24 个。
//   - 包络平滑连续 → PCM 内容本身没问题，故障在 I2S/DMA 侧。
//   - 包络出现周期性凹陷/尖峰 → PCM 内容本身有问题，故障在数据侧。
// 【s_i2s* 的含义（★ 2026-12-13 修正：区分「空闲」与「周期」）★】
//   写出循环的【真实周期】= 空闲(idle) + 阻塞(block)
//     · idle  = 上次写完 → 本次开始写 之间的空档
//               （这一段是 CPU 侧准备工作：取 PCM、凑立体声、算音量、
//                以及【曾经的 1.5MB memmove】—— memmove 被消除后应 ≈ 0）
//     · block = i2s_write 内部等待 DMA 消化的时间
//               （这一段【是正常的】，写 8192B 就要等 42.7ms）
//   周期必须 ≈ 42.7ms。周期 > 42.7ms → 播放被降速 → 听感颤抖。
static uint32_t s_i2sLastWriteMs = 0;
static uint32_t s_i2sGapCount = 0;
static uint32_t s_i2sGapSum = 0;        // 累加【周期】
static uint32_t s_i2sGapMin = 0xFFFFFFFF;
static uint32_t s_i2sGapMax = 0;
static uint32_t s_i2sGapMax2 = 0;
static uint32_t s_i2sGapMaxTime = 0;
static uint32_t s_i2sBlockSum = 0;
static uint32_t s_i2sBlockMax = 0;
static uint32_t s_i2sIdleSum = 0;       // ★ 累加【空闲】
static uint32_t s_i2sIdleMax = 0;       // ★ 空闲最大值
// 音频包络（最近 24 轮写出的 RMS）
static uint32_t s_env[24];
static uint8_t  s_envIdx = 0;
static uint8_t  s_envFilled = 0;
static uint32_t s_envTick = 0;

// ============================================================
// ★★★ 2026-12-13 AAC 帧级诊断（由 aac_adapter.c 更新）★★★
// ============================================================
// 每帧的「每声道样本数」分布：0=其他 1=1024 2=2048 3=512 4=960 5=4096
uint32_t g_aacPerChHist[6] = {0};
// 每帧的「输出采样率」分布：0=其他 1=24000 2=48000 3=44100 4=32000 5=16000
uint32_t g_aacHzHist[6] = {0};
// 每帧「时长」分布（×0.1ms）：0=约42.7ms(正常) 1=约21.3ms(半帧) 2=约85ms(双帧) 3=其他
uint32_t g_aacDurHist[4] = {0};

// 自定义台（来自 NVS）
static char s_customName[RADIO_CUSTOM_MAX][32];
static char s_customUrl[RADIO_CUSTOM_MAX][96];
static int  s_customCount = 0;

// ---------------------------------------------------------------- 有序台单辅助
// 逻辑位置 → 源索引。越界返回 -1。
static inline int radioSrcOf(int logical) {
    if (logical < 0 || logical >= (int)s_orderCount) return -1;
    return s_order[logical];
}
// 源索引是否指向自定义台
static inline bool radioSrcIsCustom(int src) { return src >= RADIO_BUILTIN_COUNT; }
// 自定义台的槽位号（0..RADIO_CUSTOM_MAX-1）；不是自定义台返回 -1
static inline int radioCustomSlot(int src) {
    if (!radioSrcIsCustom(src)) return -1;
    int slot = src - RADIO_BUILTIN_COUNT;
    if (slot < 0 || slot >= s_customCount) return -1;
    return slot;
}


static inline void setState(uint8_t s) { g_state = s; }

// ---------------------------------------------------------------- I2S 采样率设置
//
// ★★ 崩溃根因（已由 panic 回溯确认）★★
//   旧版在 radioInit() 里调用 i2s_driver_uninstall() 把【官方库装的 I2S 驱动】
//   卸载掉，再自己 i2s_driver_install() 一套。
//   但官方库（libunihiker_k10.a）里的 Music::playTone / playMusic /
//   playTFCardAudio / stopPlayAudio 全部通过 xI2SMutex + i2s_write/i2s_read
//   操作【同一个 I2S 外设】。我们换掉驱动后，官方库再调用 i2s_write 时
//   驱动状态已失效 → 外设错乱 → IllegalInstruction panic → 设备重启。
//   实测回溯：Guru Meditation / Core 1 / IllegalInstruction / radioWriteTask。
//
//   证据：libunihiker_k10.a 符号表含 i2s_write / i2s_read / i2s_driver_install，
//        且 Music 类有 playTFCardAudio（TF 卡播放）等接口。
//
// 【修复】
//   彻底【不卸载】官方驱动，只用 i2s_set_sample_rates() 改采样率。
//   DMA 缓冲小（官方约 20ms）导致的断断续续，改用「小步写出 + PCM 预填充」
//   解决 —— 音频连续性由【软件缓冲】保证，不依赖 DMA 块大小。
//
// 【附加：关闭 I2S RX 通道 → 右上角绿色录音 LED 熄灭】
//   官方 initI2S() 开了 I2S_MODE_RX，DMA 持续把麦克风数据（DSIN=GPIO39）
//   搬进内存，板上的录音指示灯因此常亮（与是否播音无关，开机就在亮）。
//   办法：i2s_set_pin() 把 data_in_num 设为 -1 → RX 引脚断开 → RX DMA 无数据可搬
//   → LED 熄灭。TX 通道完全不受影响，电台播放正常。
//   代价：官方库的 TF 卡录音（Music::recordSaveToTFCard，用 i2s_read）失效。
//   本项目不使用录音功能，可以接受。
static bool i2sReinstallRadio(void) {
    // 只做诊断，不再卸载/重装驱动
    size_t dmaBlock = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
    Serial.printf("[radio] 沿用官方 I2S 驱动（不卸载，避免与 Music/TF 卡冲突）"
                  " | 内部 DMA 最大连续块 %u 字节\n", (unsigned)dmaBlock);

    // ★★★ 关闭右上角绿色录音 LED ★★★
    //
    // 【结论（2026-12-12，经反汇编确认）】
    //   1) 不能用 i2s_set_pin(data_in_num = -1)：
    //      IDF 4.4 legacy 驱动在 RX 引脚为 -1 时判定配置非法 → i2s_set_pin 失败
    //      且驱动状态损坏 → 播放报 hdr=-1(ESP_FAIL)，严重时直接崩溃。
    //      （上一版就是这么翻车的：LED 没灭、电台也没声了。）
    //
    //   2) 绿色 LED 不是 GPIO 控制的，而是【ES7243E 录音 codec 芯片】的硬件指示：
    //        官方 initI2S() 开了 I2S_MODE_RX，DMA 一直在搬麦克风数据（DSIN=GPIO39），
    //        codec 处于工作状态 → 板上的录音指示灯常亮。
    //        官方 init_board() 其实【尝试过】发 STOP，但失败了，
    //        所以启动日志里能看到「Es7243e STOP failed!」。
    //
    //   3) 官方为什么失败：init_board() 在板级初始化阶段发 STOP，
    //      那时 I2C 驱动/上电时序还没完全就绪。
    //      反汇编实测 es7243e_adc_ctrl_state 的入口：
    //        entry a1,80 / extui a2,a2,0,8 / slli a2,a2,1 / extui a3,a3,0,8
    //        / beqz a3, 34d      ← 第二个参数为 0 时走 STOP 分支
    //      官方传的地址参数是 0x21（内部会左移一位 → 0x42）。
    //
    // 【修法】我们自己再发一次 STOP：
    //   直接调用官方静态库 libmodules.a 里【已导出】的 es7243e_adc_ctrl_state
    //   （nm 确认类型为 T，全局可见），参数取官方同样的 0x21，
    //   第二个参数传 0 → 走 STOP 分支（写寄存器 + 复位）。
    //   我们在 I2C 完全稳定时才发，成功率远高于官方的早期调用。
    //
    //   ★ 安全性：ES7243E 是【录音输入】codec（ADC），只影响麦克风采集；
    //     播放走功放（eAmp_Gain）→ 不受影响。
    //     代价：官方库的 TF 卡录音（Music::recordSaveToTFCard，用 i2s_read）失效，
    //     本项目不用录音功能，可以接受。
    //
    // ★★ 实测教训：不能在这里【同步】调用 ★★
    //   上一版直接在这里调 es7243e_adc_ctrl_state()，结果 radioInit() 卡死了：
    //   日志停在「缓冲 PCM: 1048576 字节」之后，再也没有
    //   「沿用官方 I2S 驱动」「初始化完成：内置台 N 个」这两行。
    //   → 原因：该函数内部要拿 I2C 互斥量并做多次重试，
    //     官方那次调用失败时它内部还会重试很久 → 阻塞整个初始化流程。
    //   → 修法：放到【独立低优先级任务】里跑，主流程完全不等待它。
    {
        xTaskCreatePinnedToCore(radioMicLedTask, "radio_mic",
                                4096, nullptr, 1, nullptr, 0);
    }
    return true;
}

// 关闭录音 codec 的独立任务（低优先级、core0）。
// 必须独立成任务：es7243e_adc_ctrl_state() 内部会拿 I2C 互斥量并重试，
// 同步调用会卡死 radioInit()（实测日志断在初始化中途）。
static void radioMicLedTask(void *arg) {
    vTaskDelay(pdMS_TO_TICKS(1500));      // 等 I2C / 上电彻底稳定
    for (int attempt = 0; attempt < 3; attempt++) {
        int r = es7243e_adc_ctrl_state(0x21, 0);      // 0 = STOP（关掉录音 codec）
        Serial.printf("[radio] 关闭录音 codec(ES7243E) STOP 第 %d 次 → 返回 %d %s\n",
                      attempt + 1, r, (r == 0) ? "（成功，录音 LED 应熄灭）" : "（失败）");
        if (r == 0) break;
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    vTaskDelete(NULL);
}

// ★★★ 2026-12-13 崩溃根治：安全地改 I2S 采样率 ★★★
//
// 【实测崩溃回溯（2026-12-13 23:35 抓到，用户手动切台必崩）】
//   Guru Meditation Error: Core  0 panic'ed (StoreProhibited). Exception was unhandled.
//   EXCVADDR: 0x08000006
//   Backtrace: 0x4038378d remove_free_block        (heap/heap_tlsf.c:206)
//             ← 0x403840d5 multi_heap_malloc_impl   (heap/multi_heap.c:200)
//             ← 0x40384314 multi_heap_malloc        (heap/heap_poisoning.c:230)
//             ← 0x40378701 heap_caps_malloc_base    (heap/heap_caps.c:154)
//             ← 0x403787d2 heap_caps_malloc_prefer  (heap/heap_caps.c:269)
//             ← 0x4037845d wifi_malloc               (esp_wifi/esp_adapter.c:71)
//
// 【解读 —— 这是堆元数据被写坏，不是普通的空指针】
//   崩溃点是【内部 DRAM 堆的 TLSF 空闲链表】：
//   remove_free_block() 往 previous->next_free 写，而 previous 已经是野指针
//   0x08000006 → StoreProhibited。
//   → 说明在【更早的时候】有人越界写了内部堆，把 TLSF 空闲链表的元数据踩坏了；
//     直到 WiFi 协议栈调用 wifi_malloc 时才暴露。
//
// 【真凶：DMA 描述符在 DMA 引擎运行中被重置】
//   切台 = radioStop() + radioPlay() 背靠背：
//     radioStop() → i2s_set_sample_rates(16000)   ← DMA 还在搬音频时改时钟
//     radioPlay() → i2sApplyHz() → i2s_set_sample_rates(48000)
//                                → i2s_zero_dma_buffer()   ★★★ 元凶 ★★★
//   ESP-IDF legacy 驱动的 i2s_set_sample_rates() 与 i2s_zero_dma_buffer()
//   都会【重置 DMA 描述符链】。在 DMA 引擎仍在搬运时重置 →
//   DMA 拿着半旧的描述符继续写 → 写到野地址 → 踩坏内部堆元数据。
//
//   ★ 工程自己的注释早就写过这件事★
//     「【切台崩溃修复】去掉 i2s_zero_dma_buffer：DMA 正在跑时清零缓冲区
//       会触发 DMA 通道崩溃。」
//     但那个修复当时只做在了 radioStop() 里，i2sApplyHz() 里的同一句
//     原封不动留着 → 切台的【另一半】路径照样崩。
//
// 【修法】
//   ① 改时钟一律走【停 DMA → 改时钟 → 清缓冲 → 起 DMA】的安全序列，
//      绝不在 DMA 跑着时重置描述符。
//   ② radioStop() 彻底【不碰】I2S 时钟（本项目不用 TF 卡录音，
//      没有理由把时钟降回 16000Hz，少改一次少一次风险）。
//
// 【为什么起播时改时钟是安全的】
//   官方 initI2S() 的序列就是 driver_install → set_pin → zero_dma_buffer，
//   此刻 DMA 还没开始搬运，所以官方那句 zero_dma_buffer 完全没问题。
//   我们这里多停/起一次 DMA，等价于把它搬到一个「DMA 静止」的窗口里做。
static esp_err_t i2sSafeSetRate(uint32_t hz) {
    i2s_stop(I2S_NUM_0);                      // ① 停 DMA（dma_engine_disable）
    esp_err_t err = i2s_set_sample_rates(I2S_NUM_0, hz);   // ② DMA 静止时改时钟
    if (err == ESP_OK) {
        i2s_zero_dma_buffer(I2S_NUM_0);       // ③ 静止时清缓冲是安全的
    }
    i2s_start(I2S_NUM_0);                     // ④ 恢复 DMA（官方 initI2S 是启动态）
    return err;
}

// 设置 I2S 采样率。整个播放会话里只调用「起播一次 + 首帧校正一次」，
// 播放中不再改时钟（muse-gadget/esp32-audioI2S）。
//
// 【噪音根因与修法】
//   旧版：等锁只有 300ms，拿不到就【静默 return false】→ I2S 时钟仍停在
//   16000/44100 Hz，却把 48000 Hz 的 PCM 喂进去 → 严重变速 → 听感是一片噪音。
//   修法：① 输出门控（g_outEnabled）：采样率定死前 write 任务不碰 I2S，
//        实际上几乎不会与本函数抢锁；
//        ② 多次重试（4×500ms）；
//        ③ 最后一次长等待 10s（库里的提示音/录音任务持锁时间有限，等它让出即可）；
//        ④ 检查 i2s_set_sample_rates 的返回值，失败要报错；
//        ⑤ 仍然失败 → 交由调用方作废本台，绝不带着错时钟继续播（否则又是噪音）。
static bool i2sApplyHz(uint32_t hz) {
    if (!hz) return false;
    for (int i = 0; i < RADIO_I2S_LOCK_TRIES; i++) {
        if (xSemaphoreTake(xI2SMutex, pdMS_TO_TICKS(RADIO_I2S_LOCK_TRY_MS)) == pdTRUE) {
            esp_err_t err = i2sSafeSetRate(hz);
            if (err == ESP_OK) {
                float real = i2s_get_clk(I2S_NUM_0);   // 读回硬件【实际】生效的采样率
                xSemaphoreGive(xI2SMutex);
                g_appliedHz = (uint16_t)hz;
                g_i2sRealHz = (uint16_t)(real + 0.5f);
                Serial.printf("[radio] I2S 采样率：设定 %u Hz → 硬件实际 %u Hz\n",
                              (unsigned)hz, (unsigned)g_i2sRealHz);
                if (g_i2sRealHz == 0 || abs((int)g_i2sRealHz - (int)hz) * 100 / (int)hz > 1) {
                    // 硬件无法精确产生目标速率（ESP32-S3 无 APLL，legacy 驱动会量化）
                    // → 必须软件重采样，否则播放速度不对 → 缓冲堆积 → 断续 + 刺耳噪音
                    g_hzMismatch = true;
                    Serial.printf("[radio] !! 硬件采样率与数据不符，需软件重采样\n");
                }
                return true;
            }
            xSemaphoreGive(xI2SMutex);
            Serial.printf("[radio] i2s_set_sample_rates(%u) 失败：%s\n",
                          (unsigned)hz, esp_err_to_name(err));
            return false;
        }
        Serial.printf("[radio] 取 I2S 互斥量超时（第 %d 次），重试设置 %u Hz\n",
                      i + 1, (unsigned)hz);
    }
    // 最后一次长等待：库里的 Music::taskLoop 持锁播提示音、录音持锁整个时长，
    // 它们都会自己释放；等一会儿就能拿到。
    if (xSemaphoreTake(xI2SMutex, pdMS_TO_TICKS(RADIO_I2S_LOCK_FINAL_MS)) == pdTRUE) {
        esp_err_t err = i2sSafeSetRate(hz);
        if (err == ESP_OK) {
            float real = i2s_get_clk(I2S_NUM_0);
            xSemaphoreGive(xI2SMutex);
            g_appliedHz = (uint16_t)hz;
            g_i2sRealHz = (uint16_t)(real + 0.5f);
            Serial.printf("[radio] I2S 采样率：设定 %u Hz → 硬件实际 %u Hz\n",
                          (unsigned)hz, (unsigned)g_i2sRealHz);
            if (g_i2sRealHz == 0 || abs((int)g_i2sRealHz - (int)hz) * 100 / (int)hz > 1) {
                g_hzMismatch = true;
                Serial.printf("[radio] !! 硬件采样率与数据不符，需软件重采样\n");
            }
            return true;
        }
        xSemaphoreGive(xI2SMutex);
        Serial.printf("[radio] i2s_set_sample_rates(%u) 失败：%s\n",
                      (unsigned)hz, esp_err_to_name(err));
        return false;
    }
    Serial.printf("[radio] 无法设置采样率 %u Hz（I2S 互斥量被长期占用）\n", (unsigned)hz);
    return false;
}

// ---------------------------------------------------------------- 原始 HTTP 流
// 自己实现极简 HTTP/1.1 GET + chunked 解块，不依赖 esp_http_client：
//  · 各版本 IDF 的 esp_http_client API 差异大，自己实现可控且省内存。
//  · 蜻蜓FM 返回 Transfer-Encoding: chunked，这里手工按块长度还原出纯 MP3 字节流。
// ★★★ 2026-12-12 重大修订：本块重新启用 ★★★
//
// 【为什么弃用 esp_http_client（实机定位的根因）】
//   IDF 4.4 的 esp_http_client_read() 内部是：
//       int need_read = len - ridx;
//       while (need_read > 0 && is_data_remain) {
//           rlen = esp_transport_read(..., byte_to_read, timeout_ms);
//           http_parser_execute(...);
//           ridx += res_buffer->raw_len;      // ← 只有解析器【吐净数据】才计数
//           need_read -= res_buffer->raw_len;
//       }
//   而 http_parser 在 chunked 模式下，是【收满整个 chunk 才回调 http_on_body】
//   （on_body 里 raw_len += length）。
//   蜻蜓 CDN 的 chunk 大小【随机变化】（PC 端严格解析实测 96 个 chunk：
//     1399 / 1400 / 2799 / 2800 / 5766 / 7000 / 8646 / 11394 / 11542 / 14449 …），
//   最大 14449 字节。
//   → 只要 chunk 大于 esp_http_client 的一次传输读上限，
//     http_parser 就永远吐不出 raw_len → need_read 永不归零 →
//     esp_http_client_read() 每次都【阻塞满 timeout_ms 后返回 0】。
//
//   【实机症状（完全吻合 crash.log）】
//     [radio] 拉流: 422 B/s（主 422 + 辅助 0, 并行 0 条） | 读调用 1 次(平均 4187 B/次)
//     → 主连接首读拿到 4187 字节（恰好是第一个 chunk 的净数据），
//       之后再无数据，每秒「空等 1 次」，而且每次空等都阻塞 5 秒。
//     [radio] 拉流: 0 B/s … | 读调用 0 次(平均 0 B/次) 空等 1 次
//     → 主连接「读调用 0 次」＝ 一次都没成功；全部字节来自辅助连接。
//
//   ★ 同时解释了「无声」与「崩溃」：
//     无声 ＝ 主连接吐不出数据 → PCM 环被吃空 → 欠载计数飙到 2 万+
//     崩溃 ＝ 主连接的每次 esp_http_client_read 阻塞 5 秒，
//             而 esp_http_client_open() 失败时还要再阻塞 15 秒
//             （esp-tls select() timeout 实测 15.03 秒）→
//             core0 的 idle 任务连续 5 秒拿不到 CPU →
//             CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0 触发 → 整机硬复位。
//             （崩溃日志里没有任何 panic/Guru/Backtrace，正是硬复位的特征）
//
// 【本实现的正确做法】
//   自己按 HTTP/1.1 解析 chunked：读到 chunk 头就立刻把【已收到的部分】
//   吐出来，剩下多少留到下次 —— 这就是参考项目
//   docs/components/78__esp-ml307/src/http_client.cc 的流式状态机思路。
//   于是 chunk 大小完全不再重要，且每条连接只占几 KB 内存，
//   可以轻松开多条连接叠加 CDN 的「按连接分档」带宽。
//
// 【为什么用明文 HTTP 而不是 HTTPS】
//   · PC 端实测：HTTP 与 HTTPS 的速率分布几乎一致（HTTPS 握手成功率反而更低）。
//   · WiFiClientSecure 每个实例需要约 40KB 【连续】内部 SRAM 装下整套 mbedtls，
//     多连接并行根本放不下；明文 HTTP 每条连接只要几 KB。
//   · 蜻蜓的 HTTP(80) 与 HTTPS(443) 返回的都是同一路 audio/mpeg。
//   → 所以本版统一走 HTTP(80)，把内存和 CPU 都留给「多条连接叠加带宽」。
struct HttpStream {
    // 只用明文 HTTP：TLS 每个实例要 40KB 连续内部 SRAM，多连接放不下。
    // （PC 实测 HTTP 与 HTTPS 速率分布几乎一致，HTTPS 握手成功率反而更低。）
    WiFiClient        plain;
    // 自有的 TLS 实例（仅 secure=true 时创建）。
    // 不能用全局单例：TLS 单例只能维持【一条】连接，
    // 而本实现需要「主连接 + 若干并行连接」同时在线。
    // → secure 时按需 new，用完 delete。
    WiFiClientSecure *tlsOwned = nullptr;
    Client           *sock = nullptr;   // 当前实际使用的连接（=&plain 或 =tlsOwned）
    bool  chunked = false;
    int   remain  = 0;      // 当前 chunk 剩余字节数
    bool  eof     = false;
    // ★★★ 2026-12-13 新增：Content-Length 跟踪（治「分片读完不结束」）★★★
    //   HLS 分片是【定长静态文件】（Content-Length 明确，服务器 keep-alive 不关连接）。
    //   旧实现没有长度概念 → 读完最后一个字节后 httpGet 永远返回 0
    //   （socket 仍 connected）→ 外层循环一直等到 RADIO_IDLE_TIMEOUT_MS=60 秒
    //   才放弃本片 → 【每 7 秒音频之间插 60 秒空白】
    //   → 听感就是「响一秒停几秒」。
    //   现在：记录 Content-Length，累计已读字节，达到长度即判定 EOF。
    int   contentLen = 0;    // Content-Length（0 = 服务器没给，按流式处理）
    long  bodyRead   = 0;    // 已读到的 body 字节数
    long  totalLen   = 0;    // ★ Content-Range 里的【整片总长】（断点续传用）
    int   code    = 0;      // HTTP 状态码
    // ICY 元数据（icecast 常见）：每 metaint 个音频字节后插入 1 字节长度 + 文本块。
    // 不剥离的话这些字节会被当成音频喂给解码器 → 帧对齐被打乱 → 反复重同步。
    int   metaint = 0;      // 0 = 服务端不发元数据
    int   metaCnt = 0;      // 距离下一段元数据还差多少音频字节
    bool  metaLen = false;  // true = 正在等元数据块的长度字节
    int   metaSkip = 0;     // 还需丢弃多少字节的元数据内容
    // 【本连接专属的收包缓冲】
    //   ★ 为什么必须有它：
    //   读 chunk size 行和读 chunk 数据体【必须走同一个缓冲】，
    //   否则读"行"时顺手多读进来的二进制音频字节会被丢掉（当成行内容吃掉），
    //   音频流就出现空洞 → 帧错位 → 噪音。
    //   旧实现直接在 socket 上读行、读数据各走各的，正是这个坑。
    uint8_t rbuf[4096];
    int    rlen = 0;         // rbuf 里有效字节数
    int    rpos = 0;         // rbuf 里已消费的字节数
    bool   isTls = false;    // 是否 TLS（决定单次 read 的限幅策略）
};

// ---------------------------------------------------------------- TLS 实例
// 【为什么不用全局单例】
//   ★ 2026-12-23 订正：原注释写「ssl_init() 时要【连续】申请约 40KB 内部 SRAM
//     （整套 mbedtls context）」——【归因是错的】。
//     实测 sizeof(sslclient_context) 只有 2176 字节（见
//     docs/内存与TLS占用分析_20261222.md 第四节），ssl_init() 并不申请 40KB。
//     真正的 40KB 在【握手期动态分配】：
//       MBEDTLS_SSL_MAX_CONTENT_LEN(16384) × 输入缓冲 + 输出缓冲
//       + mbedtls_ssl_setup 内部的拷贝
//     而这些分配走的是 IDF 的 esp_mbedtls_mem_calloc（caps 硬编码 MALLOC_CAP_INTERNAL）
//     → 必须落在内部 SRAM。
//   → 结论不变：同一时刻只允许存在【一条】TLS 连接（内部 SRAM 抢不到连续块就报
//     "SSL - Memory allocation failed"），但数字来自握手期而非 ssl_init()。
//   但蜻蜓台全部走明文 HTTP(80)（PC 实测与 HTTPS 同源同速，80 端口握手只要 35~62ms，
//   443 端口握手 1.2~4.1s 且经常失败）；
//   只有少数非蜻蜓直连台（如 Tiktok / stream.zeno.fm）才有 HTTPS。
//   → secure 时按需 new 一个、用完 delete，绝不做成常驻单例。
static WiFiClientSecure *radioTlsNew() {
    WiFiClientSecure *t = new WiFiClientSecure();
    t->setInsecure();               // 蜻蜓证书链不全，校验必然失败
    // ★★ 单位陷阱（刚核过源码）：
    //   WiFiClientSecure::setTimeout(uint32_t seconds)        → _timeout = seconds*1000
    //   WiFiClientSecure::setHandshakeTimeout(unsigned long s) → handshake_timeout = s*1000
    //   两个接口【都是秒】，传毫秒会大 1000 倍（setHandshakeTimeout(3000) = 50 分钟！）
    t->setTimeout(3);               // socket 收发超时 3 秒（connect 的 select 超时同值）
    t->setHandshakeTimeout(3);      // 握手超时 3 秒
    return t;
}

// ★★★ 本轮（2026-12-13）重写：每连接自带收包缓冲 + 完全非阻塞 ★★★
//
// 【旧实现的致命问题（本轮实机定位）】
//   旧版是"轮询等待"式：available()==0 就 delay(2) 再查，最多等 timeoutMs(1 秒)。
//   而读流循环是【串行】的：主连接等满 1 秒 → 才轮到辅助连接 1 → 辅助 2 → 辅助 3。
//   → 每条连接平均【4 秒才被服务一次】。lwIP 的 TCP 通告窗口只有 5744 字节，
//   4 秒才取一次 → 5744/4 ≈ 1.4 KB/s —— 与实测 1379 B/s 【完全吻合】！
//   （PC 同 URL 实测 28~49 KB/s，差 20 倍 → 瓶颈在设备侧，不在 CDN。）
//
// 【新实现的三个要点】
//   ① 完全非阻塞：available()==0 立刻返回，绝不 delay。
//   ② 每条连接一个 rbuf：读 chunk size 行和读 chunk 数据体【共用同一个缓冲】，
//      杜绝"读行时把随后的二进制音频字节当行内容吃掉"造成音频空洞。
//   ③ 上层改成【轮转】：每轮依次问所有连接"有货吗"，有货立刻取走；
//      全部没货才统一睡 2~5 ms。这样 5 条连接是真正并行的。
//
// 【为什么必须用 rbuf 而不是直接在 socket 上读行】
//   chunked 的行（"1a3b\r\n"）与随后的 chunk 数据在同一条字节流里。
//   若"读行"和"读数据"分别直接操作 socket，读行时多读进来的音频字节就丢了。
//   rbuf 把两者统一成一条字节流：行从 rbuf 里切，数据也从 rbuf 里切。

// 把已消费的部分前移，给新数据腾空间（只在有空间压力时做）
static inline void httpCompact(HttpStream &hs) {
    if (hs.rpos <= 0) return;
    if (hs.rpos < hs.rlen) {
        memmove(hs.rbuf, hs.rbuf + hs.rpos, (size_t)(hs.rlen - hs.rpos));
    }
    hs.rlen -= hs.rpos;
    hs.rpos = 0;
}

// 从 socket 往 rbuf 里灌数据（非阻塞）。
// 返回本次灌入的字节数；0 = 暂时没有更多数据。
static int httpFill(HttpStream &hs) {
    httpCompact(hs);
    if (hs.rlen >= (int)sizeof(hs.rbuf)) return 0;
    // ★ 只在 available()>0 时才 read()：
    //   明文 WiFiClient::read() 内部用 MSG_DONTWAIT，不会阻塞；
    //   但 WiFiClientSecure::read() → mbedtls_ssl_read() 会【阻塞等数据】，
    //   最多等 socket_timeout（3 秒）→ 必须先确认有货再读。
    int avail = hs.sock->available();
    if (avail <= 0) return 0;
    int space = (int)sizeof(hs.rbuf) - hs.rlen;
    int want = (avail < space) ? avail : space;
    // ★ 明文连接额外限幅到 1024 字节/次：
    //   Arduino WiFiClientRxBuffer 内部只有 1436 字节缓冲，
    //   read(buf, want>1436) 会进入 while(left) 循环反复 fillBuffer()，
    //   在数据 trickle 的慢速档位下会【空转烧 CPU】，挤掉同核的解码/输出任务。
    //   实测这正是"速率只有 1.4KB/s + 整机卡死重启"的另一半原因。
    if (!hs.isTls && want > 1024) want = 1024;
    if (want <= 0) return 0;
    int r = hs.sock->read(hs.rbuf + hs.rlen, (size_t)want);
    if (r <= 0) return 0;
    hs.rlen += r;
    return r;
}

// 从 rbuf 里取走最多 len 字节。返回取到的字节数（0 = rbuf 已空）。
static int httpTake(HttpStream &hs, uint8_t *buf, int len) {
    int have = hs.rlen - hs.rpos;
    if (have <= 0) return 0;
    int n = (have < len) ? have : len;
    memcpy(buf, hs.rbuf + hs.rpos, (size_t)n);
    hs.rpos += n;
    if (hs.rpos >= hs.rlen) { hs.rpos = 0; hs.rlen = 0; }
    return n;
}

// 取数据 + 必要时灌数据，直到取满 len 或 socket 里没货了。
// 返回取到的字节数（0 = 暂时没数据；-1 = 连接断开）。
static int httpGet(HttpStream &hs, uint8_t *buf, int len) {
    int total = 0;
    while (total < len) {
        int n = httpTake(hs, buf + total, len - total);
        if (n > 0) { total += n; continue; }
        // rbuf 空了 → 去 socket 灌
        if (httpFill(hs) <= 0) {
            if (!hs.sock->connected()) return -1;
            break;
        }
    }
    return total;
}

// 读一行文本（自动跳过 \r，空行返回 line 为空串）。
// 返回值：1 = 读到一行；0 = 超时且暂时无数据（可重试）；-1 = 连接已断开。
// ★ 为什么要区分「超时」和「断开」：
//   蜻蜓的 chunk 最大 14449 字节，按实测 4~5 KB/s 的档位，
//   收满一个 chunk 要 3~6 秒。chunk 边界处 CRLF 与 size 行可能姗姗来迟，
//   如果把「超时」当成「流结束」就会误杀一条好连接。
//
// ★★★ 本轮重写为【基于 rbuf 的非阻塞读行】★★★
//   旧版逐字节 read()，每读 1 字节都要过一次 available() 判断，
//   且行首字节到达前会空等 —— 在串行循环里等于又加了延迟。
//   新版：
//     · 行和 chunk 数据都从【同一个 rbuf】里切 —— 绝不丢字节；
//     · 行没读全时，剩下的字节留在 rbuf 里，下次接着切；
//     · 没有完整行时立刻返回 0，绝不阻塞。
//   返回值：1 = 读到一行；0 = 暂时没数据（可重试）；-1 = 连接已断开。
static int httpReadLine(HttpStream &hs, char *line, int maxLen, uint32_t timeoutMs) {
    (void)timeoutMs;          // ★ 完全非阻塞：不等待
    for (;;) {
        // 在 rbuf 里找换行
        int nl = -1;
        for (int i = hs.rpos; i < hs.rlen; i++) {
            if (hs.rbuf[i] == '\n') { nl = i; break; }
        }
        if (nl >= 0) {
            int li = 0;
            for (int i = hs.rpos; i < nl; i++) {
                if (hs.rbuf[i] != '\r' && li < maxLen - 1) line[li++] = (char)hs.rbuf[i];
            }
            line[li] = 0;
            hs.rpos = nl + 1;          // 消费到换行（含）
            if (hs.rpos >= hs.rlen) { hs.rpos = 0; hs.rlen = 0; }
            return 1;
        }
        // rbuf 里没有完整行 → 去 socket 灌
        if (httpFill(hs) <= 0) {
            if (!hs.sock->connected()) return -1;
            return 0;                  // 暂时没数据（不是结束！）
        }
    }
}

// 大小写不敏感子串查找
static const char *strCasestr(const char *hay, const char *needle) {
    size_t nl = strlen(needle);
    if (!nl) return hay;
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] &&
               ((p[i] | 0x20) == (needle[i] | 0x20))) i++;
        if (i == nl) return p;
    }
    return nullptr;
}

// ---------------------------------------------------------------- 接入点轮换开关
// ★ 2026-12-13 新增：对照实验开关 ★★★
//   参考项目 NaturDetective（esp32_music.cc:833）用的是
//       https://lhttp-hw.qtfm.cn/live/<id>/64k.mp3
//   而我们的蜻蜓分支会【强行改写成 http:// + 在接入点表里轮换】，
//   导致「rurl https://...」也被降级成 http，永远测不到参考项目那条路。
//   g_apRotate = 0 → 完全按用户给的 URL 原样连接（host/path/port/scheme 都不改）
//   g_apRotate = 1 → 原有行为（蜻蜓接入点轮换）
static volatile int g_apRotate = 1;
void radioSetApRotate(int n) {
    g_apRotate = n ? 1 : 0;
    Serial.printf("[radio] 接入点轮换=%d（0=按原 URL 原样连接）\n", g_apRotate);
}

// ---------------------------------------------------------------- 请求头模式
// ★★★ 2026-12-13 新增：对照实验开关 ★★★
//   参考项目 NaturDetective（esp32_music.cc:731-741）拉电台流用的请求头是：
//       User-Agent: ESP32-Music-Player/1.0
//       Accept: */*
//       Range: bytes=0-
//   而我们早期版本把这三个头全部去掉了（依据是当时的测速结论）。
//   那个结论可能只在「特定组合」下成立，必须逐项对照。
//   模式位：
//     bit0 = 发 Accept: */*
//     bit1 = 发 Range: bytes=0-
// ★★★ 2026-12-13 关键修正：默认改为【hdr 3 = Accept + Range】★★★
//   旧结论「Accept 会让 CDN 限速」已被 PC 侧 30 秒长测推翻：
//     PC → 123.60.16.94:80 + Host: lhttp-hw.qtfm.cn
//       · 带 Accept: */*（无 Range）→ 连续 30 秒 8856 B/s，每秒桶全非零，0 断流
//       · 不带 Accept          → 总 138965 B，每秒桶 [14021, 0, 16800, 0]（一半时间完全断流）
//     ⇒ Accept: */* 是【连续供流】的关键头，必须默认带上。
//   Range: bytes=0- 保留：设备端 hdr 3 实测首秒冲到 10702 B/s，
//     与 PC 侧 10671 B/s 完全一致 → 证明设备 TCP 链路本身健康，
//     随后的断流纯属 lwIP 小窗口 + 3 秒 RTO 问题（已用补丁库修复）。
static volatile uint8_t g_hdrMode = 3;
void radioSetHdrMode(int m) {
    if (m < 0) m = 0;
    if (m > 3) m = 3;
    g_hdrMode = (uint8_t)m;
    Serial.printf("[radio] 请求头模式=%u（bit0=Accept:*/*  bit1=Range:bytes=0-）\n",
                  (unsigned)g_hdrMode);
}

// ---------------------------------------------------------------- DNS 前向声明
// httpOpen() 需要先解析 IP 再连（避免 Arduino 的 hostByName 最长阻塞 15 秒）
static int radioResolveAll(const char *host, char ips[][16], int maxIp);
// 2026-12-22：断流快速切台消费函数（定义在 fetch 任务段），
//   供慢 DNS / 慢分片重试期间及时消费写任务置位的切台请求
static bool radioTryFastSwitch();

// 建立连接并读掉响应头。成功返回 true，code 为 HTTP 状态码。
// secure=true 时走 TLS（复用全局单例 WiFiClientSecure）。
// httpOpen 最近一次失败的阶段原因（供并行连接失败时打印）
static char g_httpErrStage[96] = {0};
static void httpSetErr(const char *s) { snprintf(g_httpErrStage, sizeof(g_httpErrStage), "%s", s); }

// rangeStart >= 0 时发 "Range: bytes=<rangeStart>-"（断点续传）；
// rangeStart <  0 时沿用 g_hdrMode 的既有行为。
//
// ★ 2026-12-25 新增参数 useIp：
//   非空时【跳过 DNS 解析】直接连这个 IP（Host 头仍写 host，CDN 按 Host 分流）。
//   用途：设备端 DNS 表只有 4 槽、且 radioResolveAll 只取前 4 个 IP 而 httpOpen
//   原本只用 ips[0] —— 同一个域名在不同 DNS 视图下第 1 个 IP 可能是不可达节点
//   （历史上就踩过 16.2.1.187 SYN 无响应 errno=113）。
//   → 由 httpOpenAnyIp() 把该域名的多个 A 记录逐个试一遍，
//     任何一个通就能用，不依赖「第一个 IP 恰好是好的」。
static bool httpOpen(HttpStream &hs, const char *host, const char *path, uint16_t port,
                     bool secure, long rangeStart = -1, const char *useIp = nullptr) {
    httpSetErr("未进入");
    if (secure) {
        // ★ TLS 分支要点（全部来自框架源码实测）：
        //   1) 不用 connect(host,...)：它内部走 WiFi.hostByName() → 最长阻塞 15 秒
        //      → core0 idle 饿死 → TWDT 硬复位（这就是之前的崩溃）。
        //   2) 改用 public 重载 connect(ip, port, host, CA, cert, key)：
        //      自己 getaddrinfo 拿 IP（毫秒级），把域名作为 host 传进去，
        //      框架内部 mbedtls_ssl_set_hostname(ctx, hostname) → SNI 正确，
        //      CDN 不会因为 SNI=IP 而拒绝。
        //      （IP 直连 + 不传 host 的重载会让 SNI 变成 IP 字符串，CDN 会 403。）
        //   3) 一个 TLS 实例只能维持一条连接（stop_ssl_socket 会 memset 掉整个
        //      sslclient_context），所以并行 TLS 连接必须各自 new 一个实例。
        IPAddress ip;
        bool haveIp = false;
        char ips[4][16] = {{0}};
        if (useIp && *useIp) {
            if (ip.fromString(useIp)) haveIp = true;
        } else {
            int nIp = radioResolveAll(host, ips, 4);
            if (nIp > 0 && ip.fromString(ips[0])) haveIp = true;
        }

        WiFiClientSecure *tls = radioTlsNew();
        if (!tls) { httpSetErr("TLS 实例分配失败"); return false; }
        bool ok;
        if (haveIp) {
            g_dnsFailCount = 0;           // ★ 解析成功 → DNS 正常，清零计数
            ok = (tls->connect(ip, port, host, nullptr, nullptr, nullptr) == 1);
        } else {
            // ★ 2026-12-14 自愈：TLS 分支的 DNS 失败也要计数
            g_dnsFailCount++;
            // 解析失败时只能退回域名连接（会阻塞 15 秒，但这种情形极少）
            ok = (tls->connect(host, port, nullptr, nullptr, nullptr) == 1);
        }
        if (!ok) {
            delete tls;
            httpSetErr("TLS connect 返回非1");
            Serial.printf("[radio] TLS 连接失败 %s:%u\n", host, (unsigned)port);
            return false;
        }
        hs.tlsOwned = tls;
        hs.sock = tls;
        Serial.printf("[radio] TLS 已连接 %s:%u（IP直连+SNI，握手完成）\n", host, (unsigned)port);
    } else {
        // ★ 明文 HTTP：先解析 IP 再连。
        //   原因：Arduino 的 WiFiClient::connect(host,...) 内部走 hostByName()，
        //   而 hostByName() 在 DNS 服务器不可达时会【阻塞整整 15 秒】
        //   （waitStatusBits(WIFI_DNS_DONE_BIT, 15000)）→ 拉流任务长时间不让出 CPU。
        //   自己 getaddrinfo 一次（毫秒级，设备 DNS 实测 <100ms 命中），
        //   再用 IP 连接，既避免长阻塞，Host 头仍写域名（CDN 按 Host 分流）。
        IPAddress ip;
        bool haveIp = false;
        char ips[4][16] = {{0}};
        if (useIp && *useIp) {
            // ★ 2026-12-25：指定 IP 路径（由 httpOpenAnyIp 逐个 A 记录尝试时传入）
            if (ip.fromString(useIp)) haveIp = true;
        } else {
            int nIp = radioResolveAll(host, ips, 4);
            if (nIp > 0 && ip.fromString(ips[0])) haveIp = true;
        }

        // 注意：Arduino WiFiClient::setTimeout 的参数单位是「秒」！
        // 旧代码 setTimeout(15000) 实际是 15000 秒（4 小时），连接失败会长时间卡在「连接中」。
        hs.plain.setTimeout(5);
        // ★★★ 2026-12-13 崩溃修复：DNS 解析失败时【绝不】退回域名连接 ★★★
        //   Arduino 的 WiFiClient::connect(host, port, timeout) 内部会走
        //   WiFi.hostByName(host)，而它在 DNS 服务器不可达时会
        //   waitStatusBits(WIFI_DNS_DONE_BIT, 15000) —— 【阻塞整整 15 秒】。
        //   这 15 秒里 core0 的 idle 任务饿死 → task_wdt → 【整机硬复位重启】。
        //   实机日志铁证：
        //     [radio] 接入点 lhttp-sh.qtfm.cn 预解析无结果，仍尝试连接
        //     [E][WiFiGeneric.cpp:1476] hostByName(): DNS Failed for lhttp-sh.qtfm.cn
        //     → 15 秒阻塞 → 复位
        //   修法：预解析失败 = 这个接入点不可用，【直接放弃这个接入点】，
        //        换下一个（接入点列表里还有 6 个备选）。
        //        绝不调用 connect(host,...) 这条会阻塞的路径。
        if (!haveIp) {
            httpSetErr("DNS 预解析失败");
            // ★ 2026-12-14 自愈：DNS 解析失败计数（连续失败 → 判定 DNS 失效 → 重建 WiFi）
            g_dnsFailCount++;
            Serial.printf("[radio]   DNS 预解析失败（累计 %u 次），跳过该接入点（避免 hostByName 阻塞 15 秒）\n",
                          (unsigned)g_dnsFailCount);
            return false;
        }
        // ★ 解析成功 → DNS 是好的，清零计数
        g_dnsFailCount = 0;
        bool ok = (hs.plain.connect(ip, port, RADIO_CONNECT_TIMEOUT_MS) != 0);
        if (!ok) {
            httpSetErr("TCP connect 失败/超时");
            Serial.printf("[radio]   TCP connect 失败 %s:%u errno=%d\n",
                          host, (unsigned)port, errno);
            return false;
        }
        hs.sock = &hs.plain;
    }

    // TCP 通告窗口已在 lwIP 编译期提到 32768（重编 liblwip.a，见 tools/lwip_rebuild/）。
    // 这里 SO_RCVBUF 只调 socket 层 pbuf 缓冲，不能突破通告窗口（原 SDK 焊死 5744）。
    // 注意：lwIP 未实现 SO_SNDBUF（setsockopt 会返回 ENOPROTOOPT），不要设它。
    if (!secure) {
        int rcv = RADIO_SOCK_RCVBUF;
        int rc = hs.plain.setSocketOption(SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
        if (rc != 0) Serial.printf("[radio] SO_RCVBUF 生效=%d (errno=%d)\n", rc, errno);
    }

    char req[320];
    // 【UA 与请求头：蜻蜓 CDN 按 UA 分档限速】
    // 实测（同一台 4915，同一时刻，不同 UA）：
    //   ESP32-Music-Player/1.0 → 7972 B/s  ← 参考项目（NaturDetective）的 UA，稳定在高速档
    //   curl/7.88.1              → 8539 B/s
    //   Mozilla/5.0 (Windows NT) → 2709 B/s  ← 慢档
    //   K10Radio/2.0            → 1556~9258 B/s（波动大）
    // 结论：CDN 对不同 UA 分配不同带宽档位。这里直接采用参考项目的 UA。
    //
    // 【Range: bytes=0-】也是必需项：实测去掉它，速率从 7972 掉到 623 B/s。
    // 原理：带 Range 的请求走 CDN 的「大块传输」分支，供流是整块突发下发；
    // 不带 Range 走的是「直播流」分支，CDN 按极低速限流。
    //
    // ★ 不要发 Accept-Encoding / Icy-MetaData：实测这两个头会让蜻蜓 CDN
    //   切到限速分支（UA+Range=10098 B/s，加了 Accept-Encoding 直接 0 B/s）。
    //   64kbps MP3 需要 8000 B/s，所以这两个头必须去掉。
    //
    // ★★★ 2026-12-13 关键修正：删掉 Range 头 ★★★
    //
    // 【旧结论（错）】"Range 必须留，否则速率从 7972 掉到 623 B/s"
    //   —— 那是【短窗口 3~5 秒】测出来的假象：Range 走 CDN 的「定长块」分支，
    //      开局几秒能飙到 10 KB/s，看起来像高速档。
    //
    // 【PC 侧 60 秒长测实锤（2026-12-13 11:47）】
    //   带 Range: bytes=0- ，逐秒抓包：
    //     1s..10s  每秒 +2800~4200 B（累计 74200 B）
    //     11s..60s 【整整 50 秒一个字节都没有】（recv 超时，不是慢，是完全停推）
    //   ⇒ Range 拿到的不是【直播流】，是【一段定长音频文件】！
    //     推完 74200 字节就结束 —— 这正是设备端
    //     「拉流先快后 0 B/s → PCM 吃空 → 无限重连」的【真凶】。
    //
    // 【去掉 Range 后的实测（40 秒连续）】
    //   lhttp.qtfm.cn      + ESP32-Music-Player/1.0 → 4739~6879 B/s（持续不断）
    //   lhttp.qingting.fm  + ESP32-Music-Player/1.0 → 6453~7253 B/s（持续不断）
    //   lhttp.qingting.fm  + curl/7.88.1            → 6666 B/s
    //   ⇒ 无 Range 才是【真直播流】：字节持续到达，形态是「持续 trickle」。
    //
    // 【注意】64kbps MP3 需要 8000 B/s 才刚好不断流，
    //   接入点/UA 不同会在 2.4~7.4 KB/s 之间浮动 → 靠【多接入点轮换】抽高速档。
    //   Accept / Connection: close 同样不要（会把 CDN 打到限速分支）。
    // ★ 请求头模式（对照实验开关，见 g_hdrMode 注释）
    //   默认 0 = 只发 UA（保持之前已验证行为不变）
    //   bit0 = Accept: */*   bit1 = Range: bytes=0-
    //   参考项目发的就是 bit1|bit0 全带。
    char extra[160];
    extra[0] = 0;
    if (g_hdrMode & 0x01) snprintf(extra, sizeof(extra), "Accept: */*\r\n");
    if (rangeStart >= 0) {
        // ★ 断点续传：从 rangeStart 继续取（206 Partial Content）
        size_t l = strlen(extra);
        snprintf(extra + l, sizeof(extra) - l, "Range: bytes=%ld-\r\n", rangeStart);
    } else if (g_hdrMode & 0x02) {
        size_t l = strlen(extra);
        snprintf(extra + l, sizeof(extra) - l, "Range: bytes=0-\r\n");
    }
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "User-Agent: ESP32-Music-Player/1.0\r\n"
                     "%s"
                     "\r\n", path, host, extra);
    if (hs.sock->write((const uint8_t *)req, (size_t)n) != (size_t)n) {
        httpSetErr("请求头写入失败");
        hs.sock->stop();
        return false;
    }

    // ★★★ 2026-12-14 响应头缓冲扩容 800 → 2048 ★★★
    //   起因：喜马拉雅 CDN（broadcast.tx.xmcdn.com / live.ximalaya.com）的
    //   响应头实测 898~975 字节，超过原 800 上限 → 读头循环溢出 →
    //   报「响应头未收全」→ 该台【永远起不了播】（分片全部下载失败）。
    //   实测全台单 154 台的响应头长度：
    //     · 超 800 的 9 个台全是喜马拉雅系（xmcdn 8 个 + ximalaya 1 个）
    //     · 其余 145 个台是 787~799 字节，只差 1~13 字节就超限！
    //       （CDN 多加一个 Set-Cookie / X-Request-Id，或负载均衡换节点，
    //        就会集体从「能播」变成「起播失败」）
    //   → 扩到 2048：一次修掉 9 个坏台，并给其余 145 个台留足安全余量。
    //   栈影响：fetch 任务栈 16384 字节，实测余量 5948，
    //           加 1248 字节后仍剩约 4700 字节，安全。
    //   ★ 未触碰任何 AAC 代码。
    char hdr[2048];
    int hi = 0;
    bool done = false;
    uint32_t t0 = millis();
    while (hi < (int)sizeof(hdr) - 1) {
        int c = -1;
        if (hs.sock->available() > 0) c = hs.sock->read();
        if (c < 0) {
            if (!hs.sock->connected() || millis() - t0 > 5000) {
                httpSetErr(hs.sock->connected() ? "读响应头超时(5s)" : "读响应头时连接断开");
                hs.sock->stop(); return false;
            }
            delay(2);
            continue;
        }
        hdr[hi++] = (char)c;
        if (hi >= 4 && hdr[hi - 2] == '\r' && hdr[hi - 1] == '\n' &&
            hdr[hi - 4] == '\r' && hdr[hi - 3] == '\n') { done = true; break; }
    }
    hdr[hi] = 0;
    if (!done) { httpSetErr("响应头未收全"); hs.sock->stop(); return false; }

    if (strncmp(hdr, "HTTP/1.", 7) != 0) { httpSetErr("响应不是HTTP/1.x"); hs.sock->stop(); return false; }
    hs.code = atoi(hdr + 9);
    hs.chunked = (strCasestr(hdr, "chunked") != nullptr);
    if (hs.code != 200 && hs.code != 206) {
        httpSetErr("HTTP 状态码非200/206");
        hs.sock->stop(); return false;
    }
    hs.eof = false;
    hs.remain = 0;
    hs.isTls = secure;
    hs.rlen = 0;
    hs.rpos = 0;
    hs.contentLen = 0;
    hs.bodyRead = 0;
    // ★ Content-Length 解析（HLS 分片靠它判定「本片读完」）
    {
        const char *cl = strCasestr(hdr, "content-length:");
        if (cl) {
            long v = atol(cl + 15);
            if (v > 0 && v < (1L << 30)) hs.contentLen = (int)v;
        }
    }
    // ★ Content-Range: bytes <start>-<end>/<total> → 拿整片总长（断点续传必需）
    {
        const char *cr = strCasestr(hdr, "content-range:");
        if (cr) {
            const char *sl = strchr(cr, '/');
            if (sl) {
                long v = atol(sl + 1);
                if (v > 0 && v < (1L << 30)) hs.totalLen = v;
            }
        }
    }
    // icy-metaint：icecast 会在音频流里周期性插入元数据块，必须剥离
    {
        const char *mi = strCasestr(hdr, "icy-metaint:");
        if (mi) {
            hs.metaint = atoi(mi + 13);
            if (hs.metaint < 0) hs.metaint = 0;
            hs.metaCnt = hs.metaint;      // 距下一段元数据的音频字节计数
            Serial.printf("[radio] ICY 元数据间隔 %d 字节（已启用剥离）\n", hs.metaint);
        }
    }
    return true;
}

// 读一段数据。返回 >0 字节数，0 表示暂时没数据（需重试），-1 表示流结束。
//
// ★ 本轮（2026-12-13）全部改为走 rbuf，不再直接操作 socket：
//   好处一：非阻塞，绝不 delay（消除串行阻塞 → 1.4 KB/s 的真凶）。
//   好处二：行与数据共用一条字节流，绝不丢字节（消除"读行吃掉音频"）。
static int httpRead(HttpStream &hs, uint8_t *buf, int len) {
    if (hs.eof) return -1;
    if (!hs.chunked) {
        // ICY 元数据剥离：服务端每 metaint 个音频字节插一段元数据，
        // 元数据 = 1 字节长度 + 长度字节的内容，必须整段丢掉。
        if (!hs.metaint) {
            int n = httpGet(hs, buf, len);
            if (n < 0) { hs.eof = true; return -1; }
            if (n > 0) {
                hs.bodyRead += n;
                // ★ 读到 Content-Length 即本片读完（服务器 keep-alive 不会关连接）
                if (hs.contentLen > 0 && hs.bodyRead >= hs.contentLen) {
                    hs.eof = true;
                }
            }
            return n;
        }
        for (;;) {
            if (hs.metaSkip > 0) {                 // 丢弃元数据内容
                uint8_t tmp[128];
                int want = hs.metaSkip < (int)sizeof(tmp) ? hs.metaSkip : (int)sizeof(tmp);
                int n = httpGet(hs, tmp, want);
                if (n < 0) { hs.eof = true; return -1; }
                if (n == 0) return 0;
                hs.metaSkip -= n;
                continue;
            }
            if (hs.metaLen) {                     // 读元数据块长度字节
                uint8_t lb = 0;
                int n = httpGet(hs, &lb, 1);
                if (n < 0) { hs.eof = true; return -1; }
                if (n == 0) return 0;
                hs.metaLen = false;
                hs.metaSkip = lb;
                if (lb == 0) {                    // 长度 0 = 本轮结束，继续读音频
                    hs.metaCnt = hs.metaint;
                    continue;
                }
                continue;
            }
            // 正常读音频，但要卡住 metaint 边界
            int want = len;
            if (hs.metaCnt > 0 && hs.metaCnt < want) want = hs.metaCnt;
            int n = httpGet(hs, buf, want);
            if (n < 0) { hs.eof = true; return -1; }
            if (n == 0) return 0;
            hs.metaCnt -= n;
            if (hs.metaCnt <= 0) { hs.metaCnt = hs.metaint; hs.metaLen = true; }
            return n;
        }
    }
    // ============ chunked 流式解析（★ 本实现的核心）============
    //
    // 【与 esp_http_client 的根本区别】
    //   esp_http_client：解析器收满【整个 chunk】才回调 on_body，
    //                     且读循环必须凑满调用方给的 len 才返回 → 永久返回 0。
    //   本实现：读到 chunk size 行后，立刻把 socket 里【已有的那部分】吐出来，
    //           剩下的留到下次（hs.remain 记账）。
    //   → chunk 大小完全不重要（实测 1399~14449 随机），也不怕慢速供流。
    if (hs.remain == 0) {
        char line[48];
        int lr = httpReadLine(hs, line, sizeof(line), RADIO_SOCK_READ_MS);
        if (lr < 0) { hs.eof = true; return -1; }
        if (lr == 0) return 0;                   // 暂时没数据，等下一轮（★ 不算结束）
        if (line[0] == 0) {                       // 空行（chunk 尾随 CRLF），再读一行
            lr = httpReadLine(hs, line, sizeof(line), RADIO_SOCK_READ_MS);
            if (lr < 0) { hs.eof = true; return -1; }
            if (lr == 0) return 0;
        }
        char *semi = strchr(line, ';');   // 去掉 chunk 扩展（;ext=value）
        if (semi) *semi = 0;
        long sz = strtol(line, nullptr, 16);
        if (sz <= 0) { hs.eof = true; return -1; }
        hs.remain = (int)sz;
        g_chunkLines++;
        g_chunkBytes = (uint32_t)sz;
    }
    int want = (len < hs.remain) ? len : hs.remain;
    int n = httpGet(hs, buf, want);
    if (n < 0) { hs.eof = true; return -1; }
    if (n == 0) return 0;               // 暂时没数据，不代表结束
    hs.remain -= n;
    return n;
}

// 关闭一个 HTTP 流（连接 + 其独占的 TLS 实例）。
// ★ TLS 实例不可复用：WiFiClientSecure::stop_ssl_socket() 会把整个
//   sslclient_context memset 掉，所以每条 TLS 连接必须用完即弃。
static void httpClose(HttpStream &hs) {
    if (hs.sock) {
        hs.sock->stop();
        hs.sock = nullptr;
    }
    if (hs.tlsOwned) {
        delete hs.tlsOwned;      // 析构里会 stop_ssl_socket()
        hs.tlsOwned = nullptr;
    }
    hs.eof = false;
    hs.remain = 0;
    hs.chunked = false;
    hs.code = 0;
    hs.metaint = 0;
    hs.metaCnt = 0;
    hs.metaLen = false;
    hs.metaSkip = 0;
    hs.totalLen = 0;
}

// ---------------------------------------------------------------- 多 IP 逐个尝试
// （需要 httpClose 做连接状态清理，前置声明）
static void httpClose(HttpStream &hs);
//
// ★ 2026-12-25 新增：解决「PC 能访问、设备端不一定」的真实差异。
//
// 【问题】
//   httpOpen() 原本只解析一次域名，且【只用 ips[0]] 去连。
//   PC 的 curl 会把域名的全部 A 记录轮询一遍，所以：
//     · PC 能取到  →  只说明「至少有一个节点可达」
//     · 设备能取到 →  还要求「设备 DNS 视图里的第 1 个 A 记录恰好可达」
//   两者的 DNS 视图可能不同（运营商 DNS/EDNS/缓存都可能给不同顺序），
//   历史故障就出现过：设备 DNS 把域名解析到不可达节点，SYN 无响应、errno=113。
//
// 【修法】
//   解析出该主机的全部 A 记录（最多 8 个），
//   逐个 IP 直连（Host 头仍写域名，CDN 按 Host 分流，语义不变），
//   第一个能建连的就用它。
//
// 【代价】
//   每个失败 IP 最多阻塞 RADIO_CONNECT_TIMEOUT_MS(3s)。
//   只在【当前主机所有 IP 都试过】后才判定失败 ——
//   8 个 IP 最坏 24 秒，所以这里最多取 4 个 IP（12 秒上限，与原行为同量级）。
//   正常情况下第一个 IP 就通，额外开销为 0。
//
// 【与「换主机」正交】
//   换主机 = 换故障域（CDN 集群）；多 IP = 换集群内的节点。
//   两者叠加才是完整的设备端可达性保障。
static bool httpOpenAnyIp(HttpStream &hs, const char *host, const char *path,
                           uint16_t port, bool secure, long rangeStart = -1) {
    char ips[8][16] = {{0}};
    int nIp = radioResolveAll(host, ips, 8);
    if (nIp <= 0) {
        // DNS 完全解析不出来 → 走原路径（会正确计数 g_dnsFailCount 并返回失败）
        return httpOpen(hs, host, path, port, secure, rangeStart);
    }
    if (nIp > 4) nIp = 4;      // 控制最坏耗时（4 × 3s = 12s，与原行为同量级）

    for (int i = 0; i < nIp; i++) {
        if (httpOpen(hs, host, path, port, secure, rangeStart, ips[i])) {
            if (i > 0) {
                Serial.printf("[radio]   节点 %s 不可达，改用 %s 连接成功\n",
                              host, ips[i]);
            }
            return true;
        }
        // 换下一个 A 记录前要清干净上一条连接的状态
        httpClose(hs);
    }
    httpSetErr("该主机全部 A 记录均不可达");
    return false;
}

// ---------------------------------------------------------------- 切台辅助
// 把 URL 拆成 host / port / path。
// 【HTTPS 支持】https:// 走 TLS（WiFiClientSecure）。
// 参考项目 NaturDetective 实测：蜻蜓的某些台（尤其 lhttp-hw 接入点）
// 在 https 下的供流比 http 稳定得多，所以必须支持 https。
// 注：旧版这里有一行孤立的 #endif（启用本块时漏删），会让预处理直接报错。
// 已移除；本块（HttpStream/sockRead/httpOpen/httpRead）为【启用】状态。

static uint16_t g_port = 80;
static bool     g_secure = false;

static bool splitUrl(const char *url) {
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    g_secure = (strncmp(url, "https://", 8) == 0);
    const char *slash = strchr(p, '/');
    size_t hl = slash ? (size_t)(slash - p) : strlen(p);
    if (hl >= sizeof(g_host)) hl = sizeof(g_host) - 1;
    memcpy(g_host, p, hl);
    g_host[hl] = 0;
    // 端口：host:port 中的冒号（IPv6 字面量 [::1]:80 不支持）
    g_port = g_secure ? 443 : 80;
    char *colon = strchr(g_host, ':');
    if (colon) {
        *colon = 0;
        int v = atoi(colon + 1);
        if (v > 0 && v < 65536) g_port = (uint16_t)v;
    }
    if (slash) {
        strncpy(g_path, slash, sizeof(g_path) - 1);
        g_path[sizeof(g_path) - 1] = 0;
    } else {
        strcpy(g_path, "/");
    }
    return g_host[0] != 0;
}

// 连续失败自动换台（leonardou/leo-radio 模式）：优先挑一个台单实测可播的台
// ★★★ 2026-12-13 崩溃根治：加切台冷却 ★★★
//   崩溃日志里反复出现 "[radio] 连续 3 次失败，自动切台" 循环 → 切台风暴：
//   每次切台都会 radioStop()+radioPlay() → i2s_set_sample_rates 在
//   16000/44100/48000 之间频繁切换 + 触发新的 TLS 握手（3 秒超时阻塞）。
//   连续快速切换会让 I2S 驱动与 WiFi 任务同时抢占 CPU，最终触发 TWDT 硬复位
//   （崩溃日志无 Guru Meditation/Backtrace，正是 TWDT 的特征）。
//   措施：两次切台之间至少间隔 8 秒，避免风暴；且切台时【不重置 I2S 时钟】。
static uint32_t g_lastSwitchMs = 0;
#define RADIO_SWITCH_COOLDOWN_MS 8000
static void radioAutoNextStation() {
    uint32_t now = millis();
    if (now - g_lastSwitchMs < RADIO_SWITCH_COOLDOWN_MS) {
        Serial.printf("[radio] 切台冷却中（%u ms 前刚切过），暂不切换\n",
                      (unsigned)(RADIO_SWITCH_COOLDOWN_MS - (now - g_lastSwitchMs)));
        return;
    }
    int n = radioCount();
    for (int k = 1; k <= n; k++) {
        int i = (g_curIndex + k) % n;
        if (i < RADIO_BUILTIN_COUNT && !radioPresetOk(i)) continue;
        g_curIndex = i;
        g_failCount = 0;
        g_lastSwitchMs = now;
        Serial.printf("[radio] 连续 %d 次失败，自动切台 → %s\n", RADIO_FAIL_MAX, radioName(i));
        radioStop();
        delay(150);
        radioPlay();
        return;
    }
    Serial.println("[radio] 所有台都不可用，停止播放");
    radioStop();
}

#if 0   // ==== 旧版 Arduino TLS 实现（g_port/g_secure/splitUrl 部分）====
#endif  // ==== 旧版 Arduino TLS 实现结束 ====

// ============================================================
// ★ HLS / m3u8 支持
// ----------------------------------------------------------------
// 【为什么必须单独实现】
//   m3u8 不是音频流，是「播放列表」——一段文本，列出若干个分片(.ts/.aac) 的 URL。
//   直接把它当音频流读，esp_http_client_read 读完 Content-Length 后【立即返回 0】，
//   旧代码没有等待 → 内层 for(;;) 空转死循环 → task_wdt 看门狗超时 → 设备复位。
//   实测证据：哈尔滨音乐台 →「拉流: 0 B/s 空等 355192 次」+ task_wdt: radio_fetch。
//
// 【实现】
//   1) 用 esp_http_client 下载 playlist 文本（通常 < 4KB）
//   2) 解析出分片 URL（支持绝对 URL 与相对路径两种）
//   3) 逐个拉取分片，每个分片是有限长度的二进制流（读到尾返回 0 是正常的）
//   4) 分片用完后重新下载 playlist 取下一批（直播场景）
//
// 【格式判定】
//   分片后缀 .ts   → AAC-TS（codec 2）   188 字节包，内含 ADTS
//   分片后缀 .aac  → AAC-ADTS（codec 1）
//   分片后缀 .mp3  → MP3（codec 0）
// ==========================================================================

#define HLS_PLAYLIST_MAX   8192            // playlist 文本上限
// ★★★ 2026-12-13：实测蜻蜓 playlist 固定 8 个分片 → 上限提到 12 留余量 ★★★
#define HLS_SEG_MAX        12              // 一次解析最多保存的分片数
#define HLS_URL_MAX        256             // 分片 URL 长度上限

// 前向声明（定义在下方「拉流任务」章节）
static bool g_tlsNoVerify = false;
static esp_err_t radioCertAttach(void *conf);

static char *s_hlsPlaylist = nullptr;      // playlist 文本缓冲（PSRAM）
static char *s_hlsSegUrl[HLS_SEG_MAX] = {nullptr};  // 分片 URL（PSRAM）
static char  s_hlsBase[256] = {0};         // 用于把相对路径拼成绝对 URL
static int   s_hlsSegCount = 0;            // 已解析出的分片数
static int   s_hlsSegIdx = 0;              // 当前用到第几个分片
// ★★★ 2026-12-13「断流」根治：记住最后下载成功的分片 URL ★★★
//   播放列表是【滑动窗口】（直播）：每刷新一次，列表整体前移 1~2 个分片。
//   旧逻辑每次刷新后都从 s_hlsSegIdx = 0 重新开始 → 把已经下过的分片
//   又下了一遍 → 白白吃掉带宽，并把 MP3 窗口塞满 → 背压 → 丢片 → 断流。
//   现在记住最后成功的分片 URL，刷新后从它的【下一个】继续下。
static char  s_hlsLastSegUrl[HLS_URL_MAX] = {0};

// ★★★ MP3 窗口高水位（编码后的字节）★★★
//   64kbps 流的码率 ≈ 8000 B/s → 96000 字节 ≈ 12 秒的缓冲。
//   拉流任务按这个水位【自我配速】：窗口满了就等解码任务消费掉再继续下载，
//   这样既不会把窗口撑爆（丢片），又能一直保持十几秒的抗抖动余量。
#define RADIO_MP3_HIGH_WATER  96000

// 把相对路径拼成绝对 URL：base = "http://host/path/dir/file.m3u8"
//   seg = "seg1.ts" → "http://host/path/dir/seg1.ts"
//
// ★★★ 2026-12-13 新增：协议相对 URL（//host/path）★★★
//   实测蜻蜓 HLS playlist 的分片地址就是这种形式：
//     #EXTINF:7.04, no desc
//     //ls-hw-ot.qtfm.cn/live/1262/64k/20261213/17/5049-675-1660625.ts
//   旧实现只认「以 http 开头」和「以 / 开头」两种，
//   于是把 "//ls-hw-ot.qtfm.cn/..." 当成「以 / 开头的绝对路径」，
//   拼出 "http://ls-hw.qtfm.cn//ls-hw-ot.qtfm.cn/live/..." → 必然 404。
//   → HLS 分片一个都下不下来 → 电台「一片都播不出」。
static void hlsResolveUrl(const char *base, const char *seg, char *out, size_t outLen) {
    if (!base || !seg || !out || outLen == 0) return;
    out[0] = 0;
    if (seg[0] == 'h' && seg[1] == 't' && seg[2] == 't' && seg[3] == 'p') {
        strncpy(out, seg, outLen - 1);
        out[outLen - 1] = 0;
        return;
    }
    // ★ 协议相对 URL：//host/path → 取 base 的 scheme + seg+2
    if (seg[0] == '/' && seg[1] == '/') {
        // base 的 scheme（"https://" 或 "http://"）
        const char *sp = strstr(base, "://");
        size_t schemeLen = sp ? (size_t)(sp - base) + 3 : 7;   // 无 scheme 时默认 http
        if (schemeLen >= outLen) schemeLen = outLen - 1;
        memcpy(out, base, schemeLen);
        out[schemeLen] = 0;
        strncat(out, seg + 2, outLen - strlen(out) - 1);
        return;
    }
    if (seg[0] == '/') {
        // 绝对路径：取 base 的 scheme://host
        const char *p = strstr(base, "://");
        const char *slash = p ? strchr(p + 3, '/') : NULL;
        size_t keep = slash ? (size_t)(slash - base) : strlen(base);
        if (keep >= outLen) keep = outLen - 1;
        memcpy(out, base, keep);
        out[keep] = 0;
        strncat(out, seg, outLen - strlen(out) - 1);
        return;
    }
    // 相对路径：取 base 去掉最后一段（到最后一个 '/' 为止）
    const char *lastSlash = strrchr(base, '/');
    if (lastSlash) {
        size_t keep = (size_t)(lastSlash - base) + 1;
        if (keep >= outLen) keep = outLen - 1;
        memcpy(out, base, keep);
        out[keep] = 0;
    } else {
        strncpy(out, base, outLen - 1);
        out[outLen - 1] = 0;
    }
    strncat(out, seg, outLen - strlen(out) - 1);
}

// 判断 URL 是否是 m3u8
static bool hlsIsPlaylist(const char *url) {
    return url && strstr(url, ".m3u8") != nullptr;
}

// 根据分片 URL 后缀推断 codec：0=MP3 1=AAC-ADTS 2=AAC-TS
static int hlsCodecOfSeg(const char *segUrl) {
    if (!segUrl) return 0;
    if (strstr(segUrl, ".ts"))   return 2;   // MPEG-TS
    if (strstr(segUrl, ".aac"))  return 1;   // ADTS
    if (strstr(segUrl, ".mp3"))  return 0;   // MP3
    if (strstr(segUrl, ".m4s"))  return 1;   // fMP4 → 按 ADTS 试
    return 0;
}

// 解析 m3u8 文本 → 提取分片 URL
// m3u8 格式：
//   #EXTM3U
//   #EXT-X-VERSION:3
//   #EXT-X-TARGETDURATION:6
//   #EXTINF:6.0,
//   seg1.ts
//   #EXTINF:6.0,
//   seg2.ts
//   #EXT-X-ENDLIST
// 只取 #EXTINF 之后的第一条非注释行（= 分片 URI）。
static int hlsParsePlaylist(const char *text, size_t len) {
    s_hlsSegCount = 0;
    s_hlsSegIdx = 0;
    if (!text || len == 0) return 0;

    bool expectSeg = false;
    size_t i = 0;
    while (i < len && s_hlsSegCount < HLS_SEG_MAX) {
        // 找一行
        size_t lineStart = i;
        while (i < len && text[i] != '\n' && text[i] != '\r') i++;
        size_t lineLen = i - lineStart;
        // 跳过行尾的 \r\n
        while (i < len && (text[i] == '\n' || text[i] == '\r')) i++;

        if (lineLen == 0) continue;
        bool isComment = (text[lineStart] == '#');

        if (!isComment) {
            // 普通行：如果是分片 URI（前一个 #EXTINF 标记过）就收集
            if (expectSeg) {
                size_t urlLen = lineLen;
                // 去掉行内空白
                while (urlLen > 0 && (text[lineStart + urlLen - 1] == ' ' ||
                                       text[lineStart + urlLen - 1] == '\t')) urlLen--;
                if (urlLen > 0 && urlLen < HLS_URL_MAX) {
                    char *dst = s_hlsSegUrl[s_hlsSegCount];
                    if (!dst) {
                        dst = (char *)radioAllocBuf(HLS_URL_MAX, "HLS分片URL");
                        if (!dst) return s_hlsSegCount;
                        s_hlsSegUrl[s_hlsSegCount] = dst;
                    }
                    // ★★★ 2026-12-13：在此处就【解析成绝对 URL】★★★
                    //   实测蜻蜓 playlist 的分片是协议相对地址：
                    //     //ls-hw-ot.qtfm.cn/live/1262/64k/20261213/17/xxx.ts
                    //   若原样存入，下载层的 radioSplitUrl() 解析出空 host
                    //   → 每个分片都连不上 → HLS 路径完全不可用。
                    //   base 用 s_hlsBase（playlist 自身 URL），在 hlsFetchPlaylist
                    //   中于解析之前设置。
                    char raw[HLS_URL_MAX] = {0};
                    memcpy(raw, text + lineStart, urlLen);
                    raw[urlLen] = 0;
                    hlsResolveUrl(s_hlsBase, raw, dst, HLS_URL_MAX);
                    if (!dst[0]) {
                        memcpy(dst, raw, urlLen);
                        dst[urlLen] = 0;
                    }
                    s_hlsSegCount++;
                }
                expectSeg = false;
            }
        } else {
            // #EXTINF: 后面跟分片 URI
            if (strncmp(text + lineStart, "#EXTINF", 7) == 0) expectSeg = true;
        }
    }
    return s_hlsSegCount;
}

// 把 URL 拆成 host / path / port / scheme —— 【不写任何全局变量】
// 与 splitUrl 的区别：splitUrl 会改 g_host/g_path/g_port/g_secure，
// 那几个全局被主拉流路径使用，HLS 路径（可能并行）不能去动它们。
// 返回 false = URL 里没有合法 host。
static bool radioSplitUrl(const char *url, char *host, size_t hostLen,
                          char *path, size_t pathLen, uint16_t *port, bool *secure) {
    if (!url || !host || !path || hostLen == 0 || pathLen == 0) return false;
    host[0] = 0; path[0] = 0;
    *port = 80;
    *secure = false;

    const char *p = strstr(url, "://");
    bool sec = (strncmp(url, "https://", 8) == 0);
    *secure = sec;
    *port = sec ? 443 : 80;
    const char *start = p ? p + 3 : url;

    // host 到第一个 '/' 为止
    const char *slash = strchr(start, '/');
    size_t hl = slash ? (size_t)(slash - start) : strlen(start);
    // 去掉 :port
    const char *colon = (const char *)memchr(start, ':', hl);
    if (colon) hl = (size_t)(colon - start);
    if (hl == 0) return false;
    if (hl >= hostLen) hl = hostLen - 1;
    memcpy(host, start, hl);
    host[hl] = 0;

    if (colon) {
        int v = atoi(colon + 1);
        if (v > 0 && v < 65536) *port = (uint16_t)v;
    }
    if (slash) {
        size_t pl = strlen(slash);
        if (pl >= pathLen) pl = pathLen - 1;
        memcpy(path, slash, pl);
        path[pl] = 0;
    } else {
        path[0] = '/';
        path[1] = 0;
    }
    return host[0] != 0;
}

// 下载 m3u8 playlist 并解析分片
// 返回分片数；0 = 失败
//
// ★★★ 2026-12-13 改用自研 HttpStream（不再用 esp_http_client）★★★
//   理由：
//   ① esp_http_client 的 chunked 解析要「收满整个 chunk 才回调」，
//      而 playlist/分片虽然是 Content-Length 定长，但我们的实测数据显示
//      蜻蜓 CDN 对某些路径仍会给 chunked → esp_http_client_read 永远返回 0
//      → 读不到任何内容（旧代码里 playlist 恒为 0 字节的根因）。
//   ② 自研 httpOpen/httpRead 已在主拉流路径上验证可靠（非阻塞、按字节吐）。
//   ③ playlist 与分片都是 HTTP/1.1 + Content-Length + 非 chunked，
//      自研客户端可以直接处理（httpRead 在非 chunked 分支就是按字节读）。
static int hlsFetchPlaylist(const char *playlistUrl, uint32_t myGen) {
    if (!s_hlsPlaylist) {
        s_hlsPlaylist = (char *)radioAllocBuf(HLS_PLAYLIST_MAX, "HLS playlist");
        if (!s_hlsPlaylist) return 0;
    }
    // 记录 base（用于相对 URL 拼接）
    strncpy(s_hlsBase, playlistUrl, sizeof(s_hlsBase) - 1);
    s_hlsBase[sizeof(s_hlsBase) - 1] = 0;

    // 拆 URL → host / path / port / scheme
    char host[128] = {0};
    char path[320] = {0};
    uint16_t port = 80;
    bool secure = false;
    if (!radioSplitUrl(playlistUrl, host, sizeof(host), path, sizeof(path), &port, &secure))
        return 0;

    // ★★★ 2026-12-13 崩溃修复：绝不能 memset 整个 HttpStream ★★★
    //   HttpStream 内嵌 `WiFiClient plain`，而 WiFiClient 里有
    //     std::shared_ptr<WiFiClientSocketHandle> clientSocketHandle;
    //     std::shared_ptr<WiFiClientRxBuffer>    _rxBuffer;
    //   memset 会把这两个 shared_ptr 的内部指针清零 →
    //   之后 WiFiClient::setTimeout() 里 fd() 解引用空指针 →
    //   LoadProhibited, EXCVADDR 0x54 → 整机 panic 重启。
    //   实机铁证（addr2line）：
    //     WiFiClient::setTimeout → httpOpen(radio.cpp:1179) → radioFetchTask
    //   正确做法：让 HttpStream 走【默认构造】（shared_ptr 正常初始化），
    //   只把需要复位的标量字段手动清零。
    HttpStream hs;              // 默认构造：shared_ptr 等自动初始化
    hs.tlsOwned = nullptr;
    hs.sock = nullptr;
    hs.chunked = false;  hs.remain = 0;  hs.eof = false;  hs.code = 0;
    hs.metaint = 0; hs.metaCnt = 0; hs.metaLen = false; hs.metaSkip = 0;
    hs.rlen = 0; hs.rpos = 0; hs.isTls = secure;
    // ★ 2026-12-25：playlist 也逐个 A 记录尝试
    //   理由：playlist 正是【主域名 ls-hw.qtfm.cn】，
    //   而它要下发的分片却指向【ot 域名】。
    //   → 兜底路径要能退到主域名，前提就是 playlist 本身能从主域名取到。
    //   → 只连 ips[0] 时，设备端 DNS 若把主域名解析到不可达节点，
    //     整条兜底链路（主域名取分片）根本走不到。
    if (!httpOpenAnyIp(hs, host, path, port, secure)) {
        Serial.printf("[radio] HLS playlist 连接失败：%s（阶段：%s）\n", playlistUrl, g_httpErrStage);
        return 0;
    }
    g_httpCode = hs.code;

    // 读满 playlist（服务器给 Content-Length，读到短读即视为结束）
    int total = 0;
    uint32_t t0 = millis();
    while (total < HLS_PLAYLIST_MAX - 1) {
        if (!g_run || g_gen != myGen) { httpClose(hs); return 0; }
        int n = httpRead(hs, (uint8_t *)s_hlsPlaylist + total, HLS_PLAYLIST_MAX - 1 - total);
        if (n > 0) { total += n; continue; }
        if (n < 0) break;                       // 流结束
        if (millis() - t0 > RADIO_HTTP_TIMEOUT_MS) break;   // 超时
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    httpClose(hs);
    s_hlsPlaylist[total] = 0;
    if (total == 0) {
        Serial.printf("[radio] HLS playlist 为空（%s）\n", playlistUrl);
        return 0;
    }
    return hlsParsePlaylist(s_hlsPlaylist, (size_t)total);
}

// ===================================================================
// ★★★ 2026-12-13 HLS 分片「速率自适应 + 换连接重抽签」下载器 ★★★
//
// 【要解决的问题 —— 「响一秒停几秒」的最终根因】
//   实机日志：
//     HLS 分片 1/8：72756 字节，用时  2472 ms   → 29.4 KB/s
//     HLS 分片 6/8：73320 字节，用时 10895 ms   →  6.7 KB/s
//     HLS 分片 7/8：73320 字节，用时 20308 ms   →  3.6 KB/s
//   本流实时需求只有 ~10.4 KB/s。抽到低速档的那一片要下 20 秒，
//   期间 PCM 环被吃空 → 欠载 465 / 1390 次 → 补静音 → 听感「响一下停」。
//
// 【根因：CDN 按【每条 TCP 连接】随机分配带宽档位（抽签）】
//   设备端实测（同一份代码、同一个分片，不同时刻）：
//     181 KB/s / 38 KB/s / 24 KB/s / 3.6 KB/s ……
//   PC 端对照（tools/probe_par_seg.py）：同一分片每片新建一条连接，
//   速率 26.7 ~ 220.1 KB/s（差 8 倍）。
//   ⇒ 不是设备 TCP 的问题，是「抽签运气」的问题。
//
// 【为什么不能靠「多开连接」解决（实测否决）】
//   并发 3 条连接各拉整片（竞速），PC 端最快 0.20 s；设备端实测中位数
//   却退化到 ~5 s，单连接反而能跑出 181 KB/s。
//   ⇒ 设备端并发连接会互相摊薄带宽，【并发是负收益】。
//
// 【最终方案：单连接 + 速率不达标就换连接重抽签（Range 断点续传）】
//   ① 一次只保持一条连接（不摊薄带宽）。
//   ② 每 400 ms 评估一次该连接的窗口速率；低于阈值（15 KB/s）就【换连接】。
//   ③ 换连接时用 "Range: bytes=<已收字节>-" 续传（CDN 实测支持 206），
//      已收字节【全部保留】，不浪费、不重复下载。
//   ④ 每次换连接 = 重抽一次签 → 把「运气问题」变成「多次抽签取最优」。
//   ⑤ 单片最多换 6 次；最后一次不再换，务必把本片下完。
//
// 【数据依据】
//   · Range 支持：PC 端 HTTP/1.1 206 Partial Content，
//     Content-Range: bytes 0-999/71628，首字节 47（'G' = MPEG-TS 同步）✔
//   · 传输层不是瓶颈：A 路（Arduino WiFiClient）实测最高 181 KB/s，
//     原生 socket 对照没有优势 → 保留现有 WiFiClient 通路，不做重写。
// ===================================================================
#define HLS_ROTATE_WIN_MS    400      // 速率评估周期
#define HLS_ROTATE_EVAL_BYTES 8192    // ★ 至少收到这么多字节才做一次速率判定
#define HLS_ROTATE_MIN_BPS   12000    // 平均速率低于此值 → 换连接重抽签
#define HLS_ROTATE_GRACE_MS  600      // 新连接前 600 ms 不判定（握手 + TCP 慢启动）
#define HLS_ROTATE_STALL_MS  3000     // 连续 3 秒一个字节都没有 → 换连接
#define HLS_ROTATE_MAX       8        // 每片最多换几次连接

// ★ 2026-12-25 新增：在【当前主机】上连续【连接失败】达到此次数 → 切到备用主机
//   （qtfm：ls-hw-ot.qtfm.cn ↔ ls-hw.qtfm.cn，两个完全不同的 CDN 集群）。
//   背景：8 次重抽签全部打在同一个 ot 域名上 = 8 次都赌同一个故障域。
// ★ 2026-12-25 修正：低速【不计入】此计数。
//   实测（设备端 20 轮 / 各 25 样本）：主域名上限高 4 倍但 2/25 塌到 2k~14k B/s，
//   换集群对低速无净收益，且会多占 lwIP 4 槽 DNS 表 → 挤压新闻刷新。
//   → 只有【连接彻底失败】（连不上 / 长时间无数据）才换集群。
#define HLS_HOST_SWITCH_AFTER 3       // 同一主机连续连接失败几次后换主机

// ★ 2026-12-25 新增：同路径的备用主机（换 CDN 故障域用）。
//   qtfm 系的两个主机分属完全独立的 CDN 集群：
//     ls-hw-ot.qtfm.cn → 火山引擎 CDN（volcgslb/chinamobile）
//     ls-hw.qtfm.cn    → 华为云 CDN（cnhwcoem01）
//   实测两个主机用【同一路径】能取到同一分片（Content-Length 与 MD5 都一致），
//   且都支持 Range(206) → 跨主机续传安全。
static const char *radioSegAltHost(const char *host) {
    if (!host) return nullptr;
    if (strcmp(host, "ls-hw-ot.qtfm.cn") == 0) return "ls-hw.qtfm.cn";
    if (strcmp(host, "ls-hw.qtfm.cn") == 0)    return "ls-hw-ot.qtfm.cn";
    return nullptr;
}

// 分片缓冲（跨分片复用，只增不减）
static uint8_t *s_hlsSegBuf = nullptr;
static size_t   s_hlsSegCap = 0;

// ===================================================================
// ★ 2026-12-25：分片下载中的【主机切换】决策
// ===================================================================
// 返回本轮应该改用的主机名；返回 NULL 表示不切换（继续用 curHost）。
//
// 【为什么需要】
//   自适应下载原本 8 次重抽签全部打在【同一个】分片主机上，
//   等于把 8 次赌注都押在同一个 CDN 故障域里 —— 抽签再多也没用。
//   qtfm 系的两个主机分属完全独立的 CDN 集群（华为云 vs 火山引擎），
//   所以「换主机」比「再抽一次签」更能改变命运。
//
// 【参数】
//   origHost : 本片最初的 hostname（playlist 下发的那个）
//   curHost  : 当前正在用的 hostname
//   altHost  : radioSegAltHost() 给出的同路径备用主机（可能为 NULL）
//   hostFail : 当前主机上的连续失败【片数】（引用，跨片累计）
//   switches : 本片已换主机次数（引用，最多 2 次：orig→alt→orig）
//
// 【为什么换主机后可以继续断点续传】
//   两个主机的同一路径是同一份文件（MD5 已验证一致），
//   且两边都支持 Range（206）→ 跨主机续传安全。
//
// ★★★ 计数必须是【跨片累计】的 ★★★
//   【原实现的缺陷】hostFail 原本是 hlsFetchSegmentAdaptive() 的局部变量，
//   每片下载结束就丢失 → 语义退化成「同一片内连续失败 3 次」。
//   【实测这个语义几乎不可能达成】
//     低速判定每片通常只命中 1 次（命中后立刻 break → 换连接重抽签 → 本片成功），
//     所以「连续 3 次」永远攒不到 → **换主机逻辑实际上从未触发过**。
//   【正确的语义】连续 3【片】都在同一主机上【连接失败】→ 说明这个 CDN 集群
//     整体不可用 → 此时换到另一个集群才真正有意义。
//   → 故把计数提到【分片循环之外】的静态变量，由分片循环每片重置/累加。
//
// ★ 低速【不计入】这个计数
//   低速是 CDN「按连接随机分档」的结果，正解是【同域名内换一条连接重抽签】，
//   而不是换一个 CDN 集群（实测主域名上限高 4 倍但 2/25 会塌到 2k~14k B/s）。
//   → 本函数只应被【连接失败 / 无数据】路径调用。
static const char *radioSegSwitchHost(const char *origHost, const char *curHost,
                                      const char *altHost, int *hostFail,
                                      int *switches, const char *reason) {
    if (!altHost) return nullptr;
    if (*switches >= 2) return nullptr;          // 最多换 2 次，避免来回抖动
    // *hostFail = 此前已累计的片数；本片也算 1 片 → 用 +1 判定
    if (*hostFail + 1 < HLS_HOST_SWITCH_AFTER) return nullptr;
    const char *next = (strcmp(curHost, altHost) == 0) ? origHost : altHost;
    (*switches)++;
    *hostFail = 0;
    Serial.printf("[radio] ★ HLS 分片换主机（%s）：%s → %s（第 %d 次切换）\n",
                  reason, curHost, next, *switches);
    return next;
}

// 跨片累计的「当前主机连续连接失败次数」。
// 【为什么在函数外】见上面 radioSegSwitchHost() 的注释：
//   计数必须是【跨片】的，否则「连续 3 片连接失败才换 CDN 集群」永远触发不了。
// 【谁维护】由分片循环（hlsFetchSegmentAdaptive）每片结束时根据本片结果累加/清零；
//   radioSegSwitchHost() 只读改它。
static int s_segHostFail = 0;         // 当前主机上连续连接失败的片数
static char s_segHostName[32] = {0};  // 当前计数对应的主机名（换主机时重置）

// 下载一个 HLS 分片。成功返回写入 g_mp3Win 的字节数；失败返回 -1。
static int hlsFetchSegmentAdaptive(const char *host, const char *path, uint16_t port, bool secure,
                                   uint32_t myGen, uint32_t *outMs) {
    uint32_t t0 = millis();
    long   total = 0;          // 整片总长
    size_t pos = 0;            // 已收到并写入缓冲的字节数
    int    attempt = 0;
    uint8_t *buf = nullptr;

    // ★ 2026-12-25：换主机（跨 CDN 故障域）
    //   origHost = playlist 下发的分片主机（qtfm 系固定是 ls-hw-ot.qtfm.cn）
    //   altHost  = 同路径的备用主机（ls-hw.qtfm.cn，华为云集群，与 ot 完全独立）
    //   8 次重抽签若都打在同一个故障域里，抽签再多也没用 → 连续失败 3 片就换域。
    const char *curHost = host;
    const char *altHost = radioSegAltHost(host);
    //   ★ 计数是【跨片累计】的（s_segHostFail），语义：
    //     连续 3【片】在同一主机上【连接失败】→ 换到另一个 CDN 集群。
    //   ★ 低速片【不计入】这个计数（低速 → 同域名内重抽签，不换集群）。
    int hostSwitches = 0;        // 本片已换主机次数（上限 2，防来回抖动）
    bool segHadConnFail = false; // 本片是否出现过【连接失败】（只有它计入换主机计数）
    // 若上一次累计计数对应的主机与本片起始主机不同 → 该计数已失效，从 0 开始
    if (s_segHostName[0] && strcmp(s_segHostName, host) != 0) {
        s_segHostFail = 0;
        s_segHostName[0] = 0;
    }
    strncpy(s_segHostName, host, sizeof(s_segHostName) - 1);
    s_segHostName[sizeof(s_segHostName) - 1] = 0;

    while (attempt < HLS_ROTATE_MAX) {
        if (!g_run || g_gen != myGen) break;
        attempt++;

        // ★★★ 2026-12-22 断流修复：慢 DNS / 慢连接重试期间也要消费快速切台请求 ★★★
        //   实测：getaddrinfo 单次 DNS 超时约 14s × 最多 8 次抽签，
        //   写任务 6s 就置位的 g_fastFailReq 被压 49s 才生效
        //   （17:00:03 判定静音 → 17:00:52 才真正切台，用户静音 55s）。
        //   这里每次抽签前消费一次：切台会递增 g_gen，下面立即退出本片。
        //   ★ 网络故障优先于换台：DNS 连续失败已达阈值时直接退出，
        //     交回外层 radioTryNetHeal 重建 WiFi，不做无意义的换台。
        if (g_dnsFailCount >= RADIO_DNS_FAIL_THRESHOLD ||
            WiFi.status() != WL_CONNECTED) {
            break;
        }
        radioTryFastSwitch();
        if (!g_run || g_gen != myGen) break;

        HttpStream *hs = new HttpStream();
        if (!hs) break;
        // pos>0 → 用 Range 从断点续传；否则沿用默认头（Range: bytes=0-）
        long rstart = (pos > 0) ? (long)pos : -1;
        // ★ 2026-12-25：逐个 A 记录尝试（设备端 DNS 视图的第 1 个节点未必可达）
        if (!httpOpenAnyIp(*hs, curHost, path, port, secure, rstart)) {
            Serial.printf("[radio] HLS 分片连接失败（%s）主机 %s\n", g_httpErrStage, curHost);
            httpClose(*hs); delete hs;
            segHadConnFail = true;   // ★ 2026-12-25：只有【连接失败】计入换主机计数
            const char *nh = radioSegSwitchHost(host, curHost, altHost,
                                                &s_segHostFail, &hostSwitches, "连接失败");
            if (nh) { curHost = nh; strncpy(s_segHostName, nh, sizeof(s_segHostName) - 1); }
            continue;
        }
        if (hs->code != 200 && hs->code != 206) {
            Serial.printf("[radio] HLS 分片 HTTP %d\n", hs->code);
            httpClose(*hs); delete hs;
            continue;
        }

        // ---- 续传合法性检查：服务器没认 Range（回 200）或总长变了 → 从头再来 ----
        if (rstart > 0 && hs->code == 200) {
            Serial.printf("[radio] HLS 分片不支持断点续传（回 200），本片重头下\n");
            httpClose(*hs); delete hs;
            pos = 0;
            continue;
        }
        if (total > 0 && hs->totalLen > 0 && hs->totalLen != total) {
            Serial.printf("[radio] HLS 分片长度变化（%ld → %ld），本片重头下\n",
                          total, hs->totalLen);
            httpClose(*hs); delete hs;
            pos = 0; total = 0;
            continue;
        }

        // ---- 首次连接：拿到整片总长并分配缓冲 ----
        if (total <= 0) {
            total = (hs->totalLen > 0) ? hs->totalLen : hs->contentLen;
            if (total <= 0) {
                Serial.printf("[radio] HLS 分片长度未知，无法续传\n");
                httpClose(*hs); delete hs;
                break;
            }
            if (s_hlsSegBuf && s_hlsSegCap >= (size_t)total) {
                buf = s_hlsSegBuf;
            } else {
                uint8_t *nb = (uint8_t *)heap_caps_malloc((size_t)total,
                                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (!nb) {
                    Serial.printf("[radio] HLS 分片缓冲分配失败（%ld 字节）\n", total);
                    httpClose(*hs); delete hs;
                    break;
                }
                if (s_hlsSegBuf) heap_caps_free(s_hlsSegBuf);
                s_hlsSegBuf = nb;
                s_hlsSegCap = (size_t)total;
                buf = nb;
            }
        }

        g_connected = true;
        g_lastDataMs = millis();
        if (g_state == RADIO_BUFFERING || g_state == RADIO_CONNECTING) setState(RADIO_PLAYING);

        uint32_t connT0 = millis();
        uint32_t winT0  = millis();
        size_t   winPos = pos;
        bool     rotated = false;

        while (g_run && g_gen == myGen) {
            // 2026-12-22：慢片卡读（httpRead 单次最多 1s）时也不积压切台请求
            if (g_fastFailReq) radioTryFastSwitch();
            if (pos >= (size_t)total) break;            // 本片已下完
            size_t room = (size_t)total - pos;
            int want = (int)((room < (size_t)RADIO_FETCH_BUF) ? room : (size_t)RADIO_FETCH_BUF);
            int n = httpRead(*hs, buf + pos, want);
            if (n > 0) {
                pos += (size_t)n;
                g_fetchCalls++;
                g_zeroReads = 0;
                g_mainBytes += (uint32_t)n;
                g_lastDataMs = millis();
                uint32_t now = millis();
                // ★ 判定必须按【字节量】而不是【时间窗】：
                //   CDN 是突发式投递（3 秒送一次 20KB）。按时间窗算，每次突发
                //   都会显示「很快」，平均速率其实只有 2.5 KB/s → 慢片换不掉
                //   （实测出现过单片 28 秒 / 2535 B/s）。按字节量算，
                //   8KB 至少要花 3 秒才收得齐，真实速率立刻暴露。
                if (now - winT0 >= HLS_ROTATE_WIN_MS &&
                    (pos - winPos) >= (size_t)HLS_ROTATE_EVAL_BYTES) {
                    uint32_t dt = now - winT0;
                    uint32_t bps = (uint32_t)((pos - winPos) * 1000 / (dt ? dt : 1));
                    bool canRotate = (attempt < HLS_ROTATE_MAX) &&
                                     (now - connT0 > HLS_ROTATE_GRACE_MS) &&
                                     (pos < (size_t)total);      // ★ 已收满就别再判慢
                    if (canRotate && bps < HLS_ROTATE_MIN_BPS) {
                        Serial.printf("[radio] HLS 分片速率仅 %u B/s → 换连接重抽签（已收 %u/%ld，主机 %s）\n",
                                      (unsigned)bps, (unsigned)pos, total, curHost);
                        // ★★★ 2026-12-25 修正：低速【不】触发换主机 ★★★
                        //   【为什么】低速是 CDN「按连接随机分档」的结果，
                        //     正解是【同域名内换一条连接重抽签】（就是上面这一行），
                        //     而不是换一个 CDN 集群。
                        //   【实测依据】设备端 20 轮 / 各 25 样本对比：
                        //     ot 域名 39.136.x   ：min 42273 / 中位 135634 / max 190256，0 次 <25k
                        //     主域名 125.70.174.x：min  2176 / 中位 103934 / max 790300，2 次塌到 2k~14k
                        //   → 主域名【上限高 4 倍但会塌】，换过去并不保证更好，
                        //     甚至可能更糟（2k B/s 远低于 64kbps 所需的 8000 B/s）。
                        //   【DNS 约束】用户定调「以对新闻刷新造成的被动影响最小为主」：
                        //     lwIP DNS 表只有 4 槽（opt.h:1130 DNS_TABLE_SIZE=4），
                        //     newsFetch 每轮要占 2 槽（zhibo.sina.com.cn + 60s.b23.run），
                        //     电台再占 2 槽 → 新闻解析时可用槽为 0 →
                        //     radioResolveAll 饿死 → g_dnsFailCount++ → 拆 WiFi 重建
                        //     → 人为造成第二次中断（12-17 报告确认的放大链）。
                        //     → 跨 CDN 换主机只在【连接彻底失败】时才做（上面的失败分支）。
                        rotated = true;
                        break;
                    }
                    winT0 = now;
                    winPos = pos;
                }
            } else if (n < 0) {
                break;                                   // 连接结束（够长就是下完）
            } else {
                // 0 = 暂时没数据。连续 3 秒没有字节 → 连接多半是废了（CDN 限速档
                //   甚至会直接停推），换一条连接重抽签，而不是干等 60 秒超时。
                uint32_t idle = millis() - g_lastDataMs;
                if (idle > HLS_ROTATE_STALL_MS) {
                    Serial.printf("[radio] HLS 分片连接 %u ms 无数据 → 换连接重抽签（已收 %u/%ld，主机 %s）\n",
                                  (unsigned)idle, (unsigned)pos, total, curHost);
                    // ★ 2026-12-25：长时间无数据 = 连接彻底失败 → 计入换主机计数
                    //   （与「连接失败」同义：这条连接已经废了，不是随机限速）。
                    segHadConnFail = true;
                    const char *nh = radioSegSwitchHost(host, curHost, altHost,
                                                        &s_segHostFail, &hostSwitches, "长时间无数据");
                    if (nh) { curHost = nh; strncpy(s_segHostName, nh, sizeof(s_segHostName) - 1); }
                    rotated = true;
                    break;
                }
                if (idle > RADIO_IDLE_TIMEOUT_MS) break;
                vTaskDelay(pdMS_TO_TICKS(4));
            }
        }
        httpClose(*hs);
        delete hs;
        g_connected = false;

        if (pos >= (size_t)total) break;                // ✔ 本片下完
        if (!rotated) {
            Serial.printf("[radio] HLS 分片连接中断（已收 %u/%ld）→ 换连接续传\n",
                          (unsigned)pos, total);
        }
    }

    // ★ 2026-12-25：跨片计数的片末结算
    //   【语义】s_segHostFail = 「当前主机上连续【连接失败】的片数」。
    //   ★ 低速【不计入】这个计数。
    //     低速是 CDN 按连接随机分档 → 正解是同域名内重抽签（已在低速分支处理），
    //     换 CDN 集群对低速无净收益（实测主域名上限高 4 倍但 2/25 塌到 2k~14k），
    //     且会多占 lwIP 4 槽 DNS 表 → 挤压新闻刷新。
    //     → 只有【连接彻底失败】（连不上/无数据）才累计，才允许换集群。
    if (segHadConnFail) {
        s_segHostFail++;
        if (s_segHostFail == HLS_HOST_SWITCH_AFTER - 1) {
            Serial.printf("[radio] ★ HLS 主机 %s 连续连接失败 %d 片，再有一片将换主机\n",
                          s_segHostName, s_segHostFail);
        }
    } else if (s_segHostFail > 0) {
        s_segHostFail = 0;
    }

    if (!buf || pos < (size_t)total) {
        if (outMs) *outMs = millis() - t0;
        return -1;                                      // 本片没下完 → 交给兜底路径
    }

    // ---- 把整片字节【顺序】写入 MP3 窗口（带背压）----
    int written = 0;
    size_t off = 0;
    while (off < pos) {
        if (!g_run || g_gen != myGen) break;
        size_t chunk = pos - off;
        if (chunk > (size_t)RADIO_FETCH_BUF) chunk = (size_t)RADIO_FETCH_BUF;
        uint32_t wait0 = millis();
        for (;;) {
            xSemaphoreTake(g_fifoLock, portMAX_DELAY);
            size_t fs = g_mp3Win.freeSpace();
            xSemaphoreGive(g_fifoLock);
            if (fs >= chunk) break;
            if (!g_run || g_gen != myGen) break;
            if (millis() - wait0 > 10000) break;
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        xSemaphoreTake(g_fifoLock, portMAX_DELAY);
        size_t wrote = g_mp3Win.write(buf + off, chunk);
        xSemaphoreGive(g_fifoLock);
        if (wrote == 0) break;
        off += wrote;
        written += (int)wrote;
        g_bytesIn += wrote;
        g_lastDataMs = millis();
    }

    uint32_t dlMs = millis() - t0;
    if (outMs) *outMs = dlMs;

    // ★ 2026-12-15：HLS 路径也上报网络速率。
    //   【根因】g_netKbps 原本只在【直连长连接】路径里每秒测速回写一次，
    //   而中文台实际走的是 HLS 分片路径 —— 分片速率只打印到串口，从不回写，
    //   于是右栏「网络 x kbps」恒为 0。
    //   【单位】bit/ms = kbit/s（与直连路径 mainBytes*8/dt 同一口径），
    //   实测 70688 字节 / 1076 ms → 65.3 KB/s → 523 kbps。
    //   ⚠️ 不要写成 pos*8*1000/dlMs —— 那是 bit/s，会把值放大 1000 倍。
    //   【为什么做平滑】分片是突发下载（一片 ~70 KB / 0.3~2 s），
    //   直接用瞬时速率会让显示在两个数量级之间狂跳；这里用 7:3 的指数平滑。
    {
        uint32_t kbps = (uint32_t)((uint64_t)pos * 8 / (dlMs ? dlMs : 1));
        g_netKbps = g_netKbps
            ? (uint32_t)(((uint64_t)g_netKbps * 7 + (uint64_t)kbps * 3) / 10)
            : kbps;
    }

    Serial.printf("[radio] HLS 分片下载完成：%u 字节 / %u ms（%u B/s，%d 次连接）\n",
                  (unsigned)pos, (unsigned)dlMs,
                  (unsigned)(pos * 1000 / (dlMs ? dlMs : 1)), attempt);
    if (written <= 0) return -1;
    return written;
}

// ===================================================================
// ★ 传输层 A/B 对照诊断（串口命令 "rt"）
//
// 【要回答的问题】
//   PC 端下载同一个 HLS 分片：最快 0.20 s / 71816 B（359 KB/s）。
//   设备端竞速 3 连接：最快 2933 ms / 72380 B（24.7 KB/s）。
//   差 14 倍 → 设备端除 CDN 分档外【还有独立瓶颈】。
//
// 【怀疑对象：Arduino 的 WiFiClient 收发层】
//   framework-arduinounihiker/libraries/WiFi/src/WiFiClient.cpp：
//     · WiFiClientRxBuffer 的缓冲只有 1436 字节（_size=1436）
//     · available() = _fill - _pos + r_available()
//       而 r_available() 每次都做一次 lwip_ioctl(FIONREAD)
//       → lwIP 的 FIONREAD 要【遍历接收 pbuf 链表】累加长度，
//         窗口 32 KB 时 pbuf 数量可观 → 每个字节都摊上一次链表遍历。
//     · read(buf,len) 每次最多做【一次】recv（fillBuffer 里只有一次 recv）。
//   ⇒ 每轮轮询都要付「若干次 FIONREAD + 一次 recv」的代价，
//     而我们把单次 read 限幅到 1024 字节 → 有效吞吐被锁在几十 KB/s。
//
// 【本诊断】
//   对【同一个分片 URL】用两条路径各跑 N 毫秒：
//     A. 现有自研 httpOpen/httpRead（基于 Arduino WiFiClient）
//     B. 原生 lwIP socket（socket/connect/recv，无 FIONREAD、无 1436 限制）
//   若 B 明显快 → 传输层必须重写；若两者相当 → 瓶颈在 WiFi/路由，勿改。
// ===================================================================

// 原生 socket GET：把收到的全部字节（含响应头）写进 buf。返回字节数。
static int diagRawGet(const char *host, const char *path, uint16_t port,
                      uint8_t *buf, size_t cap, uint32_t ms, bool closeConn = true) {
    char ips[4][16] = {{0}};
    int nIp = radioResolveAll(host, ips, 4);
    if (nIp <= 0) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port   = htons(port);
    if (inet_pton(AF_INET, ips[0], &addr.sin_addr) != 1) return -1;

    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) return -1;
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    int cr = connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (cr != 0 && errno != EINPROGRESS) { close(fd); return -1; }
    fd_set wset;
    FD_ZERO(&wset);
    FD_SET(fd, &wset);
    struct timeval tv = {3, 0};
    if (select(fd + 1, nullptr, &wset, nullptr, &tv) <= 0) { close(fd); return -1; }
    int soErr = 0;
    socklen_t elen = sizeof(soErr);
    getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &elen);
    if (soErr != 0) { close(fd); return -1; }

    int rcv = RADIO_SOCK_RCVBUF;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));

    char req[320];
    int rn = snprintf(req, sizeof(req),
                      "GET %s HTTP/1.1\r\nHost: %s\r\n"
                      "User-Agent: ESP32-Music-Player/1.0\r\n"
                      "Accept: */*\r\n%s\r\n", path, host,
                      closeConn ? "Connection: close" : "Keep-Alive: timeout=5");
    if (send(fd, req, (size_t)rn, 0) != rn) { close(fd); return -1; }

    uint32_t t0 = millis();
    size_t got = 0;
    while (millis() - t0 < ms && got < cap) {
        int k = recv(fd, buf + got, cap - got, MSG_DONTWAIT);
        if (k > 0) { got += (size_t)k; continue; }
        if (k == 0) break;                                   // 服务器关闭
        if (errno != EWOULDBLOCK && errno != EAGAIN) break;
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    close(fd);
    return (int)got;
}

static void radioDiagTask(void *arg);   // 前置声明

void radioDiagSpeed(void) {
    // ★ 必须放到独立任务里跑：
    //   本函数要在栈上/堆上处理 HttpStream（内含 4096 字节 rbuf）与若干缓冲，
    //   而 Arduino 的 loopTask 默认栈只有 8KB → 直接在 loop() 里调用会
    //   触发 "Stack canary watchpoint triggered (loopTask)" 复位（实测已复现）。
    Serial.println("[cmd] rt 传输层 A/B 对照已在后台启动（约需 12 秒）");
    xTaskCreatePinnedToCore(radioDiagTask, "radio_diag", 12288, nullptr, 5, nullptr, 1);
}

// 诊断任务体（独立栈 12KB）
static void radioDiagTask(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(200));   // 避开命令下发瞬间
    Serial.println("[diag] === 传输层 A/B 对照 ===");
    // ① 取播放列表（原生 socket）
    const char *plHost = "ls-hw.qtfm.cn";
    const char *plPath = "/live/1110/64k.m3u8";
    uint8_t *plBuf = (uint8_t *)malloc(4096);
    if (!plBuf) { Serial.println("[diag] 内存不足"); vTaskDelete(NULL); return; }
    int plLen = diagRawGet(plHost, plPath, 80, plBuf, 4095, 5000);
    if (plLen <= 0) {
        Serial.printf("[diag] playlist 拉取失败 (%d)\n", plLen);
        free(plBuf);
        vTaskDelete(NULL);
        return;
    }
    plBuf[plLen] = 0;
    // ② 解析第一个分片 URL（★ 必须先跳过 HTTP 响应头，否则会把
    //    "HTTP/1.1 200 OK" 当成分片 URL）
    char segUrl[320] = {0};
    {
        char *p = (char *)plBuf;
        // 找 "\r\n\r\n"，其后的才是 m3u8 正文
        for (int i = 0; i + 3 < plLen; i++) {
            if (plBuf[i] == '\r' && plBuf[i+1] == '\n' && plBuf[i+2] == '\r' && plBuf[i+3] == '\n') {
                p = (char *)plBuf + i + 4;
                break;
            }
        }
        while (p && *p) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = 0;
            while (*p == '\r' || *p == ' ') p++;
            if (p[0] && p[0] != '#') {
                if (strncmp(p, "//", 2) == 0) snprintf(segUrl, sizeof(segUrl), "http:%s", p);
                else snprintf(segUrl, sizeof(segUrl), "%s", p);
                break;
            }
            p = nl ? nl + 1 : nullptr;
        }
    }
    free(plBuf);
    if (!segUrl[0]) { Serial.println("[diag] 未解析到分片 URL"); vTaskDelete(NULL); return; }
    Serial.printf("[diag] 分片 URL: %s\n", segUrl);

    // ③ 拆 host / path
    char host[128] = {0};
    char path[320] = {0};
    uint16_t port = 80;
    bool secure = false;
    if (!radioSplitUrl(segUrl, host, sizeof(host), path, sizeof(path), &port, &secure)) {
        Serial.println("[diag] URL 解析失败");
        vTaskDelete(NULL);
        return;
    }

    const uint32_t TEST_MS = 5000;

    // ④ A 路：Arduino WiFiClient（现有 httpOpen/httpRead）
    {
        HttpStream *hs = new HttpStream();      // ★ 必须堆分配：HttpStream 有 4KB rbuf
        if (hs) {
            hs->tlsOwned = nullptr; hs->sock = nullptr;
            hs->chunked = false; hs->remain = 0; hs->eof = false; hs->code = 0;
            hs->metaint = 0; hs->metaCnt = 0; hs->metaLen = false; hs->metaSkip = 0;
            hs->rlen = 0; hs->rpos = 0; hs->isTls = false;
            if (!httpOpen(*hs, host, path, port, false)) {
                Serial.printf("[diag] A 路打开失败：%s\n", g_httpErrStage);
            } else {
                uint8_t *buf = (uint8_t *)malloc(2048);
                uint32_t t0 = millis();
                size_t got = 0;
                while (millis() - t0 < TEST_MS && buf) {
                    int n = httpRead(*hs, buf, 2048);
                    if (n > 0) { got += (size_t)n; continue; }
                    if (n < 0) break;
                    vTaskDelay(pdMS_TO_TICKS(2));
                }
                uint32_t el = millis() - t0;
                httpClose(*hs);
                free(buf);
                Serial.printf("[diag] A 路(WiFiClient) : %u 字节（Content-Length=%d）/ %u ms = %u B/s\n",
                              (unsigned)got, hs->contentLen, (unsigned)el,
                              (unsigned)(got * 1000 / (el ? el : 1)));
            }
            delete hs;
        }
    }

    // ⑤ B 路：原生 lwIP socket（64KB 缓冲，观察是否能收全整片）
    {
        uint8_t *buf = (uint8_t *)malloc(65536);
        if (!buf) { Serial.println("[diag] 内存不足"); vTaskDelete(NULL); return; }
        uint32_t t0 = millis();
        int got = diagRawGet(host, path, port, buf, 65536, TEST_MS);
        uint32_t el = millis() - t0;
        // 解析响应头：状态行 + Content-Length
        int body = got;
        int cl = 0;
        for (int i = 0; i + 3 < got; i++) {
            if (buf[i] == '\r' && buf[i+1] == '\n' && buf[i+2] == '\r' && buf[i+3] == '\n') {
                body = got - (i + 4);
                buf[i + 3] = 0;
                Serial.printf("[diag] B 路响应头: %.120s\n", (char *)buf);
                const char *clp = strCasestr((char *)buf, "content-length:");
                if (clp) cl = atoi(clp + 15);
                break;
            }
        }
        free(buf);
        Serial.printf("[diag] B 路(原生socket) : 收到 %d 字节（Content-Length=%d，应收 %d）/ %u ms = %u B/s\n",
                      body, cl, cl, (unsigned)el, (unsigned)((uint32_t)body * 1000 / (el ? el : 1)));
        Serial.printf("[diag] B 路判定: %s\n",
                      (cl > 0 && body >= cl) ? "★ 收全了" : "✗ 未收全（连接提前关闭）");
    }

    // ⑥ C 路：原生 socket + keep-alive（不发 Connection: close）
    {
        uint8_t *buf = (uint8_t *)malloc(65536);
        if (!buf) { Serial.println("[diag] 内存不足"); vTaskDelete(NULL); return; }
        uint32_t t0 = millis();
        int got = diagRawGet(host, path, port, buf, 65536, TEST_MS, false);
        uint32_t el = millis() - t0;
        int body = got, cl = 0;
        for (int i = 0; i + 3 < got; i++) {
            if (buf[i] == '\r' && buf[i+1] == '\n' && buf[i+2] == '\r' && buf[i+3] == '\n') {
                body = got - (i + 4);
                buf[i + 3] = 0;
                const char *clp = strCasestr((char *)buf, "content-length:");
                if (clp) cl = atoi(clp + 15);
                break;
            }
        }
        free(buf);
        Serial.printf("[diag] C 路(原生+keepalive): 收到 %d 字节（Content-Length=%d）/ %u ms = %u B/s → %s\n",
                      body, cl, (unsigned)el, (unsigned)((uint32_t)body * 1000 / (el ? el : 1)),
                      (cl > 0 && body >= cl) ? "★ 收全了" : "✗ 未收全");
    }
    Serial.println("[diag] === 对照结束 ===");
    vTaskDelete(NULL);
}

// ---------------------------------------------------------------- 拉流任务
// 证书策略：先用系统 CA bundle 校验；若握手失败（蜻蜓证书链不全），
// 自动降级为「不校验证书」重试一次（等价于 Arduino 的 setInsecure）。// （g_tlsNoVerify / radioCertAttach 已在上方 HLS 模块前向声明）
static esp_err_t radioCertAttach(void *conf) {
    if (g_tlsNoVerify) {
        // 不加载任何信任根 → mbedtls 无链可验 → 跳过证书校验
        return ESP_OK;
    }
    // 用 Arduino 版 bundle（与 IDF 版同一份 x509_crt_bundle 数据，
    // 只是函数被改名以避免与 IDF 符号冲突）
    return arduino_esp_crt_bundle_attach(conf);
}

// ============================================================
// ★ 多接入点 + 多 IP 轮询（参照项目没有、但我们实机诊断出的必需容错）
// ============================================================
// 【实测诊断结论】
//   设备 DNS 把 lhttp-hw.qtfm.cn 解析到 16.2.1.187，
//   而 PC 端同域名解析到 123.60.16.94 —— 同一个 CDN 的不同节点。
//   从本网络连 16.2.1.187:443 → SYN 无响应 → TCP 超时 18 秒（errno=113）。
//   表现：连接「建了」但一个字节都收不到 → 听感是「彻底无声」。
//   而同一时刻另一个节点是通的 → 说明不是网络不通，是节点不可达。
//
// 【修法】
//   ① 多接入点：lhttp-hw.qtfm.cn（参照项目用的，实测最快）
//                lhttp.qtfm.cn / lhttp.qingting.fm 作为备选
//   ② 多 IP：对每个接入点做 getaddrinfo 拿到【全部】A 记录，逐个尝试，
//      哪个通就用哪个；一个都不通才换接入点。
//   ③ 单次 connect 超时从 18 秒压到 8 秒，快速换节点。
//
// 参考项目的 Http 封装底层也是 esp_http_client，行为与本实现一致。
//
// ★ 2026-12-12 参考项目对照后的修订：
//   参考项目只用了一个接入点：lhttp-hw.qtfm.cn（esp32_music.cc:833），
//   而且【从不重连】——就死磕这一条连接，靠 CDN 随机分到的档位吃饭。
//   本项目保留多个接入点作为「连不上时」的兜底，
//   但由于所有 .cn/.fm 域名都解析到同一个 IP 123.60.16.94，
//   换接入点并不能换到别的节点，只是换了个 Host 头（实测速率分布完全重叠）。
//   → 真正的手段是【重连抽档】和【并行多条连接叠加档位】。
static const char *RADIO_ACCESS_POINTS[] = {
    "lhttp-hw.qtfm.cn",     // ★ 参考项目使用的接入点，优先
    "lhttp.qtfm.cn",
    "lhttp.qingting.fm",
    // 备选接入点（PC 端实测这些域名可解析，但都指向同一 IP，
    // 主要用于「主域名连不上」时换一个 Host 头再试）。
    "lhttp-sh.qtfm.cn",
    "lhttp-sz.qtfm.cn",
    "lhttp-bj.qtfm.cn",
    "lhttp-gz.qtfm.cn",
};
#define RADIO_AP_COUNT (sizeof(RADIO_ACCESS_POINTS) / sizeof(RADIO_ACCESS_POINTS[0]))

// ★ 接入点轮换游标（持久化）
//   原来每次重连都从 apIdx=0 开始 → 总是撞回同一个 CDN 节点 →
//   限速档位不变 → 「重连洗牌」完全无效（这正是缓冲始终为 0 的原因）。
//   现在把游标做成全局静态变量，重连时从上次的位置继续，
//   并且【一个接入点连不上就立刻换下一个】，而不是等它连上再慢慢发现太慢。
static uint8_t g_apCursor = 0;
// 本次连接实际用到的接入点下标（读流阶段要靠它判断「该不该换节点」）
static uint8_t g_apUsed = 0;
// ★ 主连接的目标（host + path）。并行辅助连接复用同一目标：
//   并行连接的价值在于「多一条 TCP 连接 = 多抽一个 CDN 带宽档位」，
//   而 CDN 的档位是【按连接】分配的，与 Host 头无关
//   （PC 实测：同一 URL 开 4 条连接，合计 13972 B/s；单条中位仅 4~5 KB/s）。
//   → 所以并行连接【用同一个 Host】，不必换接入点（换接入点反而有 404 风险）。
static char g_connHost[80] = {0};
static char g_connPath[256] = {0};
static uint16_t g_connPort = 80;
static bool g_connSecure = false;

// 解析域名 → 全部 A 记录（最多 4 个）
static int radioResolveAll(const char *host, char ips[][16], int maxIp) {
    struct addrinfo hints; memset(&hints, 0, sizeof(hints));
    struct addrinfo *res = nullptr;
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    int rc = getaddrinfo(host, "443", &hints, &res);
    if (rc != 0 || !res) return 0;
    int n = 0;
    for (struct addrinfo *p = res; p && n < maxIp; p = p->ai_next) {
        struct sockaddr_in *sa = (struct sockaddr_in *)p->ai_addr;
        if (!sa) continue;
        if (!inet_ntop(AF_INET, &sa->sin_addr, ips[n], 16)) continue;
        n++;
    }
    freeaddrinfo(res);
    return n;
}

// 判断 URL 是否为蜻蜓接入点（需要多接入点轮询的台）
//
// ★★★ 2026-12-13 修正：lhttp.qtfm.cn 也要走接入点轮换 ★★★
//   PC 端裸 socket 40 秒长测（绕过 HTTP_PROXY）实测平均速率：
//     lhttp-hw.qtfm.cn  →  9133 B/s   ← 单连接就够 8000 B/s 的需求
//     lhttp.qtfm.cn     →  3403 B/s   ← 远不够
//     lhttp.qingting.fm →  连接超时
//   → 台单里绝大多数台写的是 lhttp.qtfm.cn（慢档），
//     必须让它也走接入点列表，优先用 lhttp-hw.qtfm.cn（参考项目同款）。
//   注：这些域名都解析到同一个 CDN IP，Host 头不同但后端节点相同，
//       速率差异来自 CDN 按【连接】分配的随机档位 —— 所以「换一个 Host 重连」
//       本身就是一次抽签动作，是有效的。
static bool radioIsQingting(const char *url) {
    return strstr(url, "qtfm.cn") != nullptr || strstr(url, "qingting.fm") != nullptr;
}

// 【节点可达性诊断】
// 设备 DNS 会把 lhttp-hw.qtfm.cn 解析到不可达节点（16.2.1.187，
// 实测 TCP connect 18s 超时 errno=113），而同一时刻其它节点是通的。
// Arduino 版 IDF 4.4 的 esp_http_client_config_t 没有 common_name 字段，
// esp-tls 也没有 esp_tls_set_hostname → 直连 IP 会让 SNI 变成 IP，
// 蜻蜓 CDN 的证书 CN 校验必然失败（我们已用 skip_cert_common_name_check
// 跳过 CN 校验，但 SNI 仍是 IP，CDN 可能直接拒绝）。
// → 【最终形态】用域名连接（SNI 正确），靠切换 3 个接入点
//   （不同接入点解析到不同 CDN 节点）实现节点轮换；
//   radioResolveAll 仅作诊断：把该接入点解析到的全部节点 IP 打出来，
//   便于现场判断「到底是哪个节点不通」。
// ★ 真正的 IP 直连 + 域名 SNI 放到 IDF v6.1.1 版做（那里有 common_name）。

// ============================================================================
// ★★★ 2026-12-14 网络自愈（WiFi / DNS 失效自动恢复）★★★
// ============================================================================
//
// 【实测故障现场】
//   设备连续运行约 10 分半后，DNS 【全面失效】：
//     [E][WiFiGeneric.cpp:1476] hostByName(): DNS Failed for api.open-meteo.com
//     [E][WiFiGeneric.cpp:1476] hostByName(): DNS Failed for v1.hitokoto.cn
//     [E][WiFiGeneric.cpp:1476] hostByName(): DNS Failed for stream.hrbtv.net
//     [radio]   DNS 预解析失败，跳过该接入点（避免 hostByName 阻塞 15 秒）
//   注意连【天气 / 词典 / 哈尔滨台】这些跟电台无关的服务也解析不了 ——
//   说明不是某个站点的源问题，而是【设备 DNS 客户端层面挂了】。
//   表现：所有电台台都连不上（含已验证通过的岷江 AAC 台），
//         日志里 HLS playlist 连接失败（阶段：DNS 预解析失败）连续刷屏。
//
// 【为什么必须自愈，而不是让用户手动重启】
//   · 音频链路是好的，坏的只是 DNS —— 重启确实能好，但用户不该为此重启；
//   · DNS 挂掉通常发生在长时间运行后（DHCP 租约/DNS 服务器连接老化），
//     手动重连 WiFi 往往就能让 DNS 客户端重建；
//   · 设备是「摆在那儿听歌」的家电，必须自己能爬起来。
//
// 【自愈策略：分级 + 退避】
//   级别 0（DNS 抖动）：偶发 1~2 次解析失败 → 什么都不做，继续重试。
//   级别 1（WiFi 掉线）：WiFi.status() != WL_CONNECTED
//                        → 重新关联 WiFi（WiFi.reconnect / disconnect+begin）。
//   级别 2（DNS 失效）：连续 N 次 DNS 解析失败（即使 WiFi 显示已连接）
//                        → 强制重建 WiFi 关联（这是 DNS 客户端唯一可靠的重建方式），
//                          然后重新解析验证。
//   级别 3（仍不恢复）：连续自愈仍失败 → 退避（5s → 10s → 20s → 30s 上限），
//                        避免疯狂重连把设备拖垮；同时【不切台】——
//                        因为这不是「这个台坏了」，而是网络坏了，换台也没用。
//
// 【重要：不切台的语义】
//   原逻辑：连续失败 RADIO_FAIL_MAX 次 → radioAutoNextStation()（自动跳下一台）。
//   在 DNS 全挂的情况下，这会导致【不停换台】，用户看到的是「电台一直在跳」，
//   却永远没有声音。→ 所以网络类故障要【锁住当前台】，只修网络。
//
// ============================================================================

// （RADIO_DNS_FAIL_THRESHOLD / RADIO_NET_HEAL_COOLDOWN /
//   RADIO_NET_HEAL_BACKOFF_MAX 已前移到文件头部常量区）

// ============================================================================
// ★ 2026-12-18：通用 DNS 链路探针
// ---------------------------------------------------------------------------
// 【为什么放在 radio.cpp】
//   main.cpp 的网络自愈、radioWifiReassociate 的「重建后验 DNS」都要用，
//   放一处避免两份实现漂移。
//
// 【设计目标：换一台路由器 / 换一套网络也必须成立】
//   ① 不假设 DNS 服务器就是网关：本机实测拿到的 DNS 是 61.139.2.69
//      （运营商公网 DNS），网关是 192.168.1.1。
//      → 逐个试路由器下发的 0/1/2 号 DNS（WiFi.dnsIP(k)）。
//   ② 不假设某个域名一定可用：候选域名逐个试，任一有应答即通过。
//   ③ 判据【刻意放宽】：只要 DNS 服务器【有应答】就算链路通，
//      不要求 rcode=0、不要求有 A 记录。
//      原因：被墙/被污染时 DNS 会回 SERVFAIL 或假地址，但链路本身是好的；
//      这种情况下拆 WiFi 毫无意义，反而打断正在播放的电台。
//   ④ 不用 Arduino 的 WiFi.hostByName()：它 DNS 不可达时【阻塞 30 秒】
//      （waitStatusBits 16s + 15s），而且 WIFI_DNS_IDLE_BIT 是全局位，
//      会和电台任务自己的 DNS 解析互相排队。
//   ⑤ 没有任何可用 DNS 服务器时（静态 IP 且没配 DNS）→ 返回 -1「无法判定」，
//      调用方据此【不计入失败】，避免在这种网络里无休止地拆 WiFi。
//
// 【返回值】
//    1 = DNS 服务器有应答 → 链路正常
//    0 = 有 DNS 服务器但一个都没应答 → 链路真的坏了
//   -1 = 没有任何可用 DNS 服务器 → 无法判定（不算失败）
// ============================================================================

// 候选域名：只要 DNS 服务器对其中任意一个有应答，就说明 DNS 链路是通的。
static const char *kDnsProbeHosts[] = { "www.baidu.com", "www.qq.com" };
#define DNS_PROBE_HOST_NUM 2

// 对某一个 DNS 服务器发一次 A 记录查询，budgetMs 内等到"事务 ID 匹配"的应答
// 即算这个服务器有响应（不检查 rcode —— 见上文【判据刻意放宽】）。
static bool dnsProbeOneServer(IPAddress dns, const char *host,
                               uint32_t budgetMs, uint32_t *rttMs) {
    if (dns == IPAddress(0,0,0,0)) return false;

    // ---- 组包：标准查询，RD=1，QTYPE=A，QCLASS=IN ----
    uint8_t q[96];
    uint8_t n = 0;
    uint16_t id = (uint16_t)(esp_random() & 0xFFFF);
    q[n++] = (uint8_t)(id >> 8);  q[n++] = (uint8_t)(id & 0xFF);
    q[n++] = 0x01; q[n++] = 0x00;            // 标准查询, RD=1
    q[n++] = 0x00; q[n++] = 0x01;            // QDCOUNT = 1
    q[n++] = 0x00; q[n++] = 0x00;            // ANCOUNT = 0
    q[n++] = 0x00; q[n++] = 0x00;            // NSCOUNT = 0
    q[n++] = 0x00; q[n++] = 0x00;            // ARCOUNT = 0
    const char *p = host;
    while (*p) {
        const char *dot = strchr(p, '.');
        int len = dot ? (int)(dot - p) : (int)strlen(p);
        if (len <= 0 || len > 63 || n + len + 2 > (int)sizeof(q)) return false;
        q[n++] = (uint8_t)len;
        memcpy(q + n, p, (size_t)len); n += (uint8_t)len;
        if (!dot) break;
        p = dot + 1;
    }
    q[n++] = 0x00;                            // 根标签
    q[n++] = 0x00; q[n++] = 0x01;             // QTYPE  = A
    q[n++] = 0x00; q[n++] = 0x01;             // QCLASS = IN

    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return false;

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family      = AF_INET;
    dst.sin_port        = htons(53);
    dst.sin_addr.s_addr = (uint32_t)dns;      // IPAddress 原始值即网络字节序

    // ★ 2026-12-22：必须是 int64_t。esp_timer_get_time() 返回 64 位微秒，
    //   截断成 uint32_t 会在开机 71.6 分钟（2^32 us）后错位，
    //   实测日志出现「DNS 链路正常（21474852ms）」且探针等待窗口失效。
    int64_t t0 = esp_timer_get_time();
    bool ok = false;
    if (sendto(fd, q, n, 0, (struct sockaddr *)&dst, sizeof(dst)) == (int)n) {
        uint8_t rb[512];
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        // 非阻塞轮询：lwip 的 UDP recvfrom 不支持 SO_RCVTIMEO，
        // 必须 MSG_DONTWAIT + 自己看门钟。
        while ((uint32_t)(esp_timer_get_time() - t0) < budgetMs * 1000ULL) {
            int got = recvfrom(fd, rb, sizeof(rb), MSG_DONTWAIT,
                               (struct sockaddr *)&from, &flen);
            if (got >= 12) {
                uint16_t rid = (uint16_t)((rb[0] << 8) | rb[1]);
                if (rid != id) continue;      // 不是本次事务 → 继续等
                ok = true;                     // 有应答即算链路通
                break;
            }
            if (got < 0 && errno != EWOULDBLOCK && errno != EAGAIN) break;
            delay(5);
        }
    }
    close(fd);
    if (rttMs) *rttMs = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    return ok;
}

// ---------------------------------------------------------------------------
// DNS 链路探针（量产版 · 2026-12-18 定稿）
//
//   作用：判断「这台设备现在还能不能出网」，作为自愈的判据。
//   ★ 这里刻意【不提供】故障注入开关（原 dnsprobe <ip> 串口命令）：
//     那是验证用的临时手段，量产固件不该留 ——
//     ① 留着等于留了一个「让设备故意断网」的后门；
//     ② 用户装到别人机器上后，误敲一次就会让设备反复拆 WiFi。
//
//   探针本身要足够"安静"：一次成功只发 1~2 个小 UDP 包，
//   成功时不打印任何日志（由调用方在真正异常时才记日志）。
// ---------------------------------------------------------------------------
int radioDnsProbe(uint32_t timeoutMs, uint32_t *rttMs) {
    if (rttMs) *rttMs = 0;
    bool haveDns = false;
    uint32_t per = timeoutMs / 2;             // 单次尝试的等待预算
    if (per < 300) per = 300;

    for (uint8_t k = 0; k < 3; k++) {
        IPAddress dns = WiFi.dnsIP(k);
        if (dns == IPAddress(0,0,0,0)) continue;
        haveDns = true;
        for (int d = 0; d < DNS_PROBE_HOST_NUM; d++) {
            uint32_t rtt = 0;
            if (dnsProbeOneServer(dns, kDnsProbeHosts[d], per, &rtt)) {
                if (rttMs) *rttMs = rtt;
                return 1;
            }
        }
    }
    return haveDns ? 0 : -1;                  // 0=真坏 / -1=无法判定
}

// 重新关联 WiFi：这是让 DNS 客户端重建的唯一可靠手段。
// 返回 true 表示至少尝试过一次。
//
// ★ 2026-12-18：加【重入保护】——
//   现在有两个调用方会触发重建：① netTask 的网络自愈探针
//   ② radioTryNetHeal（电台拉流失败）。两者若同时触发，
//   会出现「一个正在 disconnect/begin，另一个又来一次」→
//   WiFi 状态机被打乱、IP 来回变、监听套接字彻底失效。
//   → 用 g_reassocBusy 做互斥：正在重建时后来的调用直接返回 false。
static volatile bool g_reassocBusy = false;

static bool radioWifiReassociateImpl() {
    // 读配置里的 ssid/pass（来自 NVS）
    DeviceConfig cfg;
    configLoad(cfg);
    if (cfg.ssid.length() == 0) {
        Serial.println("[net] ★ 自愈中止：没有保存的 WiFi 配置");
        return false;
    }
    // ★ 2026-12-14 修复：AP 模式不再直接放弃！
    //   旧逻辑：WiFi.getMode() == WIFI_AP → 直接 return false，
    //   但设备可能因开机 WiFi 失败而【自动回退到 AP 模式】（非用户主动配网），
    //   此时自愈应该尝试切回 STA 重连，而不是放弃。
    //   修复：AP 模式下也有凭据 → 强制切回 STA 模式重连。
    wifi_mode_t wm = WiFi.getMode();
    if (wm == WIFI_AP || wm == WIFI_AP_STA) {
        Serial.println("[net] ★ 当前是 AP 模式，尝试切回 STA 重连…");
        // 停掉 AP（不停 WebServer，因为自愈后如果 WiFi 成功就继续用；
        // 如果失败，下次开机还会自动进 AP 模式）
        WiFi.mode(WIFI_OFF);
        vTaskDelay(pdMS_TO_TICKS(300));
    }
    Serial.printf("[net] ★ 正在重建 WiFi 关联（SSID=%s）…\n", cfg.ssid.c_str());
    g_netHealState = 1;                 // UI 显示「正在修复网络…」
    digital_write(eAmp_Gain, 0);        // 自愈期间静音，避免噪声
    // 先断开再重连：ESP32 单纯 reconnect() 有时不会重建 DHCP/DNS 客户端
    WiFi.disconnect(false);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());

    // 等待关联成功（最多 20 秒）
    uint32_t t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (WiFi.status() != WL_CONNECTED) {
        Serial.printf("[net] ★ WiFi 重连失败（%u ms）\n", (unsigned)(millis() - t0));
        g_netHealState = 0;
        return false;
    }
    // 关联成功 ≠ DNS 可用 → 必须实测一次才算真的恢复
    // （实测：WiFi 已连接但 DNS 全挂的情况真实存在）
    //
    // ★ 2026-12-18 通用化：不再用 radioResolveAll("www.baidu.com")
    //   （它绑定某一个域名 + 走 getaddrinfo，超时不可控），
    //   改用统一的 radioDnsProbe：
    //   · 逐个试路由器下发的多个 DNS（不假设 DNS 就是网关）
    //   · 判据放宽为"服务器有应答"（被墙/被污染也算链路通 → 不该拆网）
    //   · 返回 -1 = 这套网络没下发 DNS（静态 IP 未配）→ 无法判定，
    //     这种情况下【不能算重建失败】（否则会陷入无休止的重连+重启）。
    vTaskDelay(pdMS_TO_TICKS(600));    // 给 DHCP 一点时间下发 DNS 服务器
    uint32_t dnsRtt = 0;
    int dr = radioDnsProbe(3000, &dnsRtt);
    if (dr == 0) {
        Serial.println("[net] ★ WiFi 已重连，但 DNS 仍不可用");
        g_netHealState = 0;
        return false;
    }
    if (dr < 0) {
        Serial.println("[net] ★ WiFi 已重连；本网络未下发 DNS 服务器，跳过 DNS 校验");
    } else {
        Serial.printf("[net] ★ 网络已恢复：IP=%s DNS 链路正常（%ums）\n",
                      WiFi.localIP().toString().c_str(), dnsRtt);
    }
    // ★ 2026-12-17：重新关联后 IP 可能变了 → WebServer 的监听套接字已失效，
    //   必须让 loopTask 重启 HTTP 服务，否则网页再也打不开。
    httpRestartRequest();
    g_netHealState = 2;                // UI 显示「网络已恢复」
    g_dnsFailCount = 0;
    g_failCount = 0;                   // 网络问题不该计入「这个台坏了」
    return true;
}

// 对外入口：带重入保护的包装
bool radioWifiReassociate() {
    if (g_reassocBusy) {
        Serial.println("[net] ★ 重建 WiFi 正在进行中，本次请求跳过");
        return false;
    }
    g_reassocBusy = true;
    bool r = radioWifiReassociateImpl();
    g_reassocBusy = false;
    return r;
}

// 网络自愈主入口：在【拉流失败】与【连接前检查】两个地方调用。
// 返回 true 表示网络已被修复，可以继续尝试当前台。
//
// ★★★ 2026-12-24 方案 B3【稳定播放期不拆 WiFi】★★★
//   【要拦的是什么】
//     12-17 断流报告确认的放大链：偶发的 DNS 解析失败 → g_dnsFailCount 累加到 3
//     → radioTryNetHeal() → radioWifiReassociate()【拆 WiFi 重建】
//     → 人为造成【第二次】中断。
//     用户反馈的「新闻刷新瞬间偶发断流」正是这条链：
//     新闻抓取占用 lwIP 仅有的 4 个 DNS 槽位 → 电台解析失败 → 拆网。
//
//   【判据：g_lastDataMs】
//     g_lastDataMs = 最后一次真正收到音频数据的时刻（直连与 HLS 两条路径都更新，
//     见 src/radio.cpp:2684 / 3774 / 4090）。
//     · 「刚刚还在正常收数据」（距今 < RADIO_NET_HEAL_GUARD_MS）
//       → 说明链路本来是通的，只是【瞬时抖动】→ 拆网不但没必要，
//         反而会主动掐断一条正在工作的连接 → 【不拆】，让重连逻辑自己恢复。
//     · 「已经很久没收到数据」→ 真断网 → 照常自愈，不受本保护影响。
//
//   【为什么不用 PCM 库存做判据】
//     radioTryNetHeal() 的调用时机是【拉流已经失败之后】，那一刻 PCM 环通常已空
//     → 用库存判断会把「瞬时抖动」和「真断网」一起拦掉，真故障就永远不自愈了。
//     g_lastDataMs 记录的是「故障发生前最后的好时刻」，正好能区分这两者。
//
//   【为什么不用「连续静音时长」做判据】
//     g_fastFailMs 同样是故障后才累加的，语义与 PCM 库存等价，不更优。
//
//   【代价】
//     真·瞬时抖动时多等一会儿（重连退避最多 30 秒）才自愈，
//     换来的是「不会因为一次 DNS 抖动就把正在播放的电台拆掉」。
#define RADIO_NET_HEAL_GUARD_MS 5000UL   // 5 秒内还在收数据 → 视为瞬时抖动，不拆网

static bool radioTryNetHeal(const char *reason) {
    if (!g_run) return false;
    if (g_netHealing) return false;                 // 正在自愈，别重入
    uint32_t now = millis();
    if (g_netHealMs && (int32_t)(now - g_netHealMs) < 0) {
        return false;                                // 还在冷却期
    }
    // ★ 2026-12-24 方案 B3：稳定播放期不拆 WiFi（见上方注释）
    if (g_lastDataMs && (uint32_t)(now - g_lastDataMs) < RADIO_NET_HEAL_GUARD_MS) {
        Serial.printf("[net] ★ 刚刚仍在正常收数据（%u ms 前），判定为瞬时抖动 → "
                      "本次不拆 WiFi（原因：%s）\n",
                      (unsigned)(now - g_lastDataMs), reason ? reason : "未知");
        // 不递增 g_netHealCount、不设退避 → 避免把偶发抖动计入自愈次数
        return false;
    }
    // 退避：第 1 次 8 秒，第 2 次 16 秒，第 3 次起 30 秒
    uint32_t backoff = RADIO_NET_HEAL_COOLDOWN;
    if (g_netHealCount >= 1) backoff = RADIO_NET_HEAL_COOLDOWN * 2;
    if (g_netHealCount >= 2) backoff = RADIO_NET_HEAL_BACKOFF_MAX;
    g_netHealMs = now + backoff;
    g_netHealCount++;
    g_netHealing = true;

    Serial.printf("[net] ★ 触发网络自愈（第 %u 次，原因：%s）\n",
                  (unsigned)g_netHealCount, reason ? reason : "未知");
    bool ok = radioWifiReassociate();
    g_netHealing = false;
    g_netHealState = 0;
    return ok;
}

// 供 UI 查询：当前是否处于「网络故障中」
bool radioNetDown() {
    return (g_dnsFailCount >= RADIO_DNS_FAIL_THRESHOLD) ||
           (g_netHealState == 1);
}

// ★★★ 2026-12-22 网络侧 / 电台侧故障区分（切台决策的唯一判据）★★★
//   返回 true  = 网络侧故障 → 锁住当前台、只修网络，【绝不切台】
//   返回 false = 网络链路正常 → 若本台仍拉不到流，归咎于电台侧，允许切台
//
//   判据：① WiFi 断开；② 连续 DNS 解析失败达阈值；
//         ③ radioDnsProbe 实测 DNS 服务器全部无应答（覆盖「DNS 还没来得及
//            累计 3 次」或「getaddrinfo 超时与探针不同步」的窗口）。
//   注：探针返回 -1（本网络未下发 DNS）不算网络故障，避免静态 IP 环境永久锁台。
static bool radioIsNetFault() {
    if (WiFi.status() != WL_CONNECTED) return true;
    if (g_dnsFailCount >= RADIO_DNS_FAIL_THRESHOLD) return true;
    uint32_t rtt = 0;
    return radioDnsProbe(1200, &rtt) == 0;
}

// ============================================================
// ★★★ 2026-12-17 断流后快速切台：消费写任务置位的请求 ★★★
// ============================================================
// 【必须放在 fetch 任务里】
//   radioAutoNextStation() → radioStop()+radioPlay() 是重操作
//   （停/启 I2S、重新 TLS 握手、重新分配缓冲），
//   放在写任务（音频链路）里做会让本就缺数据的链路进一步饥饿。
//
// 【★★ 2026-12-17 根因修复：检查点位置错误 → 该功能从未生效】
//   原实现把检查点放在 fetch 外层 `for(;;)` 的开头，
//   但拉流主体是一个【正常播放时永不退出的内层循环】
//       while (g_run && g_gen == myGen) { ... }
//   → 外层检查点实际上【永远到不了】→ 快速切台是死代码。
//   （实测：受控模拟断流 → 阈值判定正确打印「请求快速切台」，
//     但 37 秒后仍未切台，因 fetch 一直在内层循环里拉分片。）
//   现改为在【分片循环】内每个分片开始前检查一次，
//   切台延迟上限 = 一个分片的下载时间（实测 1~7 秒）。
//
// 【防切台风暴】
//   · radioAutoNextStation() 内部已有 8 秒切台冷却 → 这里【前置检查】，
//     命中时【保留请求】下一轮再试（否则请求被静默吞掉 → 本次断流白等）；
//   · 再加一道 20 秒闸门（RADIO_FASTFAIL_RETRY_MS）。
//
// 返回 true = 已执行切台，调用方应立即退出当前会话循环。
static bool radioTryFastSwitch() {
    if (!g_fastFailReq) return false;
    uint32_t nowMs = millis();
    uint32_t sinceLast = nowMs - g_lastFastSwitchMs;
    if (sinceLast < RADIO_FASTFAIL_RETRY_MS) {
        // 闸门未开：清标志并等下一轮（不要在这里死等）
        g_fastFailReq = 0;
        Serial.printf("[radio] 快速切台闸门未开（距上次 %u ms < %u ms），本轮跳过\n",
                      (unsigned)sinceLast, (unsigned)RADIO_FASTFAIL_RETRY_MS);
        return false;
    }
    if (nowMs - g_lastSwitchMs < RADIO_SWITCH_COOLDOWN_MS) {
        // 处于 radioAutoNextStation() 的 8 秒切台冷却内 →
        //   【保留请求】，下一轮再试（否则请求被静默吞掉）。
        uint32_t waitMs = RADIO_SWITCH_COOLDOWN_MS - (nowMs - g_lastSwitchMs);
        Serial.printf("[radio] 快速切台等待切台冷却结束（还有 %u ms），保留请求\n",
                      (unsigned)waitMs);
        return false;
    }
    // ★★★ 2026-12-22 决策改为「尽量保住当前台」★★★
    //   6s 连续静音不再直接切台，而是进入分层判定：
    //     ① 网络侧故障（WiFi 断 / DNS 失败 / 探针无应答）→ 锁台自愈，不切台；
    //     ② 静音 < 15s → 按「短时网络抖动」处理，保留请求继续同台重试，不切台；
    //     ③ 静音 ≥ 15s 且网络探针正常 → 才确认是电台侧问题，切到下一台。
    uint32_t silentMs = g_fastFailMs;
    if (radioIsNetFault()) {
        g_fastFailReq = 0;
        g_fastFailMs = 0;
        Serial.printf("[radio] 断流 %u ms，判定网络侧故障 → 锁台自愈，不切台\n",
                      (unsigned)silentMs);
        radioTryNetHeal("断流-网络侧故障");
        return false;
    }
    if (silentMs < RADIO_STATION_BAD_MS) {
        Serial.printf("[radio] 断流 %u ms，网络正常 → 继续同台自救，暂不切台\n",
                      (unsigned)silentMs);
        return false;
    }
    g_fastFailReq = 0;
    g_lastFastSwitchMs = nowMs;
    g_fastSwitches++;
    Serial.printf("[radio] ★★ 电台侧故障确认（连续静音 %u ms，网络正常）→ 切台第 %u 次\n",
                  (unsigned)silentMs, (unsigned)g_fastSwitches);
    g_fastFailMs = 0;
    radioAutoNextStation();
    return true;
}

static void radioFetchTask(void *arg) {
    // lastMainBytes：上次测速时主连接的累计字节（★ 与 g_mainBytes 配对，
    //   不能再用 g_bytesIn —— g_bytesIn 含全部连接，会把辅助的字节算两遍）
    uint32_t lastMainBytes = 0, lastTick = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(20));
        if (!g_run) continue;
        // ★ 2026-12-23：有会话在跑 → 标记「拉流任务在线」（只用于状态文字）
        g_fetchActive = true;
        // ★ 模拟流模式：完全绕开网络。字节由串口喂进来（见 radioOfflineFeed）。
        //   若不拦这一下，fetch 任务会一边联网拉流一边往 g_mp3Win 里灌字节，
        //   和串口喂进来的字节交错 → 帧链断裂 → 解出噪音，测试就白做了。
        //   模拟模式【不联网】→ 拉流标志必须清掉。
        if (g_dlSim) { g_fetchActive = false; vTaskDelay(pdMS_TO_TICKS(20)); continue; }

        // ============================================================
        // ★★★ 2026-12-17 断流后快速切台（消费写任务置位的请求）★★★
        // ============================================================
        // 说明：真正的检查点在【分片循环】内（见 radioTryFastSwitch 的注释）——
        //   拉流主体是永不退出的内层循环，外层这里几乎不可达，只作兜底。
        if (radioTryFastSwitch()) {
            vTaskDelay(pdMS_TO_TICKS(300));
            continue;
        }

        // 【崩溃防护】WiFi 还没连上就别握手：
        //   握手既吃栈又吃时间，失败还会走 800ms 重试循环；
        //   开机时 radioInit 在配网之前跑，若此时自动起播就会反复握手 → 崩溃循环。
        //
        // ★★★ 2026-12-14 自愈：WiFi 掉线时【主动重连】，而不是干等 ★★★
        //   实测：设备跑久了 WiFi 可能自己掉线（RSSI 弱/路由器老化），
        //   旧逻辑在这里只是 500ms 轮询等它自己恢复 —— 永远不会恢复。
        //   → 这里主动触发自愈（带退避，不会疯狂重连）。
        if (WiFi.status() != WL_CONNECTED) {
            strncpy(g_err, "WiFi断开，正在修复", sizeof(g_err) - 1);
            setState(RADIO_CONNECTING);
            radioTryNetHeal("WiFi 未连接");
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        setState(RADIO_CONNECTING);
        // ★★★ 崩溃修复（切台即重启的第二独立根因）★★★
        //
        // 原来这里有一段【一次性诊断】代码：getaddrinfo + 裸 socket + connect()。
        // 它是当初排查「连不上」时加的，任务完成后本该删掉，结果一直留着。
        //
        // 实测它做了什么：
        //   [diag] connect(123.60.16.94:443) = -1 errno=113 耗时 18152ms
        // —— connect() 在 TCP 握手被丢弃时【阻塞了整整 18 秒】。
        //
        // 为什么这会导致整机复位：
        //   radio_fetch 任务被固定在 core0（RADIO_FETCH_CORE = 0），
        //   而 Arduino 框架的 enableCore0WDT() 会把 core0 的 idle 任务
        //   订阅到任务看门狗（CONFIG_ESP_TASK_WDT_TIMEOUT_S = 5）。
        //   fetch 任务 18 秒不让出 CPU → core0 的 idle 任务拿不到运行机会
        //   → 无法喂狗 → 5 秒超时 → TWDT 触发 → 整机复位。
        //
        // 也就是说：只要第一次连接走到这段诊断代码，设备必崩，
        //   而用户看到的现象正是「一连接就崩 / 切台就崩」。
        //
        // 【修法】整段删除。诊断信息（接入点、状态码）后面已由
        //   「[radio] 接入点 xxx → N 个节点」「open=... hdr=... code=...」
        //   等正式日志覆盖，不再需要这段探针代码。
        strncpy(s_connUrl, g_url, sizeof(s_connUrl) - 1);
        s_connUrl[sizeof(s_connUrl) - 1] = 0;
        uint32_t myGen = g_gen;               // 本次连接的会话代次

        // ============================================================
        // ★ HLS（m3u8）分支 —— 走完全独立的拉流路径
        //   m3u8 是播放列表（文本），不能当音频流直接读：
        //     读完 Content-Length 后 read() 立即返回 0 → 空转死循环 → 看门狗复位。
        //   这里：下载 playlist → 解析分片 URL → 逐片拉取 → 用完再取下一批。
        // ============================================================
        if (hlsIsPlaylist(s_connUrl)) {
            setState(RADIO_CONNECTING);
            bool hlsConnected = false;
            while (g_run && g_gen == myGen) {
                // ---- 取分片列表 ----
                int segTotal = hlsFetchPlaylist(s_connUrl, myGen);
                if (segTotal <= 0) {
                    // ★★★ 2026-12-14 网络自愈：HLS 分片列表取不到 ★★★
                    //   岷江台等 HLS 台在 DNS 失效时，就是卡在这里
                    //   （日志：「HLS playlist 连接失败：…（阶段：DNS 预解析失败）」）。
                    //   → 判定为网络故障 → 锁住当前台、自愈网络，【不切台】。
                    if (g_dnsFailCount >= RADIO_DNS_FAIL_THRESHOLD ||
                        WiFi.status() != WL_CONNECTED) {
                        strncpy(g_err, "网络失效，正在修复", sizeof(g_err) - 1);
                        setState(RADIO_STALLED);
                        Serial.printf("[radio] ★ HLS 播放列表取不到（DNS 失败 %u 次 / WiFi=%d）"
                                      " → 判定为网络故障，锁定当前台并自愈\n",
                                      (unsigned)g_dnsFailCount, (int)WiFi.status());
                        g_failCount = 0;
                        radioTryNetHeal("HLS 播放列表取不到");
                        vTaskDelay(pdMS_TO_TICKS(600));
                        continue;                    // 不切台，修好网络后重取
                    }
                    // ★ 2026-12-22：网络侧故障一律锁台自愈，不切台
                    if (radioIsNetFault()) {
                        g_failCount = 0;
                        radioTryNetHeal("HLS 播放列表-网络故障");
                        vTaskDelay(pdMS_TO_TICKS(600));
                        continue;
                    }
                    strncpy(g_err, "播放列表为空", sizeof(g_err) - 1);
                    setState(RADIO_ERROR);
                    vTaskDelay(pdMS_TO_TICKS(600));
                    if (++g_failCount >= RADIO_FAIL_MAX) { radioAutoNextStation(); }
                    break;
                }
                if (!hlsConnected) {
                    // 第一个分片决定编码格式
                    g_codec = hlsCodecOfSeg(s_hlsSegUrl[0]);
                    // ★ HLS 的分片扩展名（.ts/.aac）本身就是权威依据，
                    //   不再让解码任务去嗅探（TS 负载里可能偶然出现形似 MP3 的字节，
                    //   嗅探反而会误判）。
                    g_codecLocked = true;
                    Serial.printf("[radio] HLS 播放列表：%d 个分片，格式 %s\n",
                                  segTotal,
                                  g_codec == 2 ? "AAC-TS" :
                                  g_codec == 1 ? "AAC-ADTS" : "MP3");
                    setState(RADIO_BUFFERING);
                    hlsConnected = true;
                }

                // ★★★ 2026-12-13「断流」根治：跳过【已经下载过】的分片 ★★★
                //   直播播放列表是滑动窗口，每刷新一次整体前移 1~2 片。
                //   旧逻辑每次都从 s_hlsSegIdx = 0 重新开始 → 把窗口里已有的分片
                //   又下了一遍（白吃带宽）→ 窗口更快顶满 → 背压 → 丢片 → 断流。
                //   现在用 s_hlsLastSegUrl 找到上次下到的位置，从【下一个】继续。
                //   找不到（列表滑得太快 / 换了新流）→ 从最后一个分片开始（直播边缘）。
                int segStart = 0;
                if (s_hlsLastSegUrl[0]) {
                    int found = -1;
                    for (int i = 0; i < s_hlsSegCount; i++) {
                        if (s_hlsSegUrl[i] && strcmp(s_hlsSegUrl[i], s_hlsLastSegUrl) == 0) {
                            found = i; break;
                        }
                    }
                    if (found >= 0 && found + 1 < s_hlsSegCount) {
                        segStart = found + 1;
                        Serial.printf("[radio] 播放列表已刷新：从第 %d/%d 个分片续传\n",
                                      segStart + 1, s_hlsSegCount);
                    } else if (found >= 0) {
                        // 已经是最后一个 → 本轮没有新分片，等列表滑动
                        Serial.printf("[radio] 播放列表已刷新：暂无新分片，等待列表滑动\n");
                        vTaskDelay(pdMS_TO_TICKS(300));
                        continue;
                    } else {
                        segStart = s_hlsSegCount - 1;   // 找不到 → 从直播边缘开始
                        if (segStart < 0) segStart = 0;
                        Serial.printf("[radio] 播放列表已刷新：未匹配上次分片，从第 %d/%d 片开始\n",
                                      segStart + 1, s_hlsSegCount);
                    }
                }

                // ---- 逐个拉取分片 ----
                //
                // ★★★ 2026-12-13 改用自研 HttpStream + 协议相对 URL 解析 ★★★
                //
                // 【实测依据（决定性）】
                //   PC 端实测蜻蜓 HLS 分片下载速率 = 2 200 000 ~ 2 500 000 B/s，
                //   而同平台的直播长连接只有 ~420 B/s（被 CDN 按连接限速）。
                //   分片是【静态文件】走另一台主机（ls-hw-ot.qtfm.cn），
                //   完全不受直播限速影响 —— 这是 HLS 路径能救 88 个中文台的根本原因。
                //
                // 【分片是有限长度的定长文件】
                //   Content-Length 明确（如 69936），非 chunked。
                //   自研 httpRead 在非 chunked 分支按字节吐，读到 0/断开即本片结束。
                for (s_hlsSegIdx = segStart; s_hlsSegIdx < s_hlsSegCount; s_hlsSegIdx++) {
                    if (!g_run || g_gen != myGen) break;

                    // ★★★ 2026-12-17 断流后快速切台：真正可达的检查点 ★★★
                    //   必须放在【分片循环】内：拉流主体 while (g_run && g_gen == myGen)
                    //   在正常播放时永不退出，外层检查点不可达（详见 radioTryFastSwitch）。
                    //   radioAutoNextStation() 内部 radioStop() 会递增 g_gen，
                    //   → 下面的 myGen 立即失配 → 跳出内层 while → 回到外层重新拉新台。
                    if (radioTryFastSwitch()) {
                        break;
                    }

                    const char *segUrl = s_hlsSegUrl[s_hlsSegIdx];
                    if (!segUrl) continue;

                    // ★★★ 2026-12-13「断流」根治：拉流侧【自我配速】★★★
                    //   旧行为：一口气把播放列表里【所有】分片都下完塞进窗口
                    //          （8 片 × 70KB ≈ 560KB，而窗口只有 384KB）
                    //   → 窗口顶满 → 拉流任务背压 → 「分片下载速率」掉到
                    //     9959 B/s → 背压超 10 秒 → 整个分片被丢弃
                    //     → 流数据丢失 → PCM 吃空 → 界面显示「断流」→ 崩溃。
                    //   新行为：窗口超过高水位(12 秒)就【等解码任务消费】，
                    //          下载速度自动跟随播放速度 → 窗口永不顶满、
                    //          分片永不丢、播放列表也能定期刷新（跟上直播进度）。
                    {
                        uint32_t wait0 = millis();
                        for (;;) {
                            xSemaphoreTake(g_fifoLock, portMAX_DELAY);
                            size_t winNow = g_mp3Win.size();
                            xSemaphoreGive(g_fifoLock);
                            if (winNow < RADIO_MP3_HIGH_WATER) break;
                            if (!g_run || g_gen != myGen) break;
                            if (millis() - wait0 > 30000) break;   // 兜底：不无限等
                            vTaskDelay(pdMS_TO_TICKS(50));
                        }
                    }

                    // ---- 解析分片 URL（可能是协议相对 //host/path）----
                    char segHost[128] = {0};
                    char segPath[320] = {0};
                    uint16_t segPort = 80;
                    bool segSecure = false;
                    if (!radioSplitUrl(segUrl, segHost, sizeof(segHost),
                                       segPath, sizeof(segPath), &segPort, &segSecure)) {
                        Serial.printf("[radio] HLS 分片 URL 无法解析：%s\n", segUrl);
                        continue;
                    }

                    // ★★★ 2026-12-13 速率自适应下载（主路径）★★★
                    //   单连接 + 速率不达标就换连接重抽签（Range 断点续传）。
                    //   解决 CDN「按连接随机分档」导致的长尾（20 秒慢片 → PCM 吃空）。
                    uint32_t segMs = 0;
                    int segGot = hlsFetchSegmentAdaptive(segHost, segPath, segPort, segSecure,
                                                         myGen, &segMs);
                    if (segGot > 0) {
                        Serial.printf("[radio] HLS 分片 %d/%d：%d 字节，下载 %u ms（%u B/s）\n",
                                      s_hlsSegIdx + 1, s_hlsSegCount, segGot,
                                      (unsigned)segMs,
                                      (unsigned)((uint32_t)segGot * 1000 / (segMs ? segMs : 1)));
                        // 记住这个分片 → 刷新播放列表后从它的下一个继续下，
                        // 不重复下载已经在窗口里的分片。
                        strncpy(s_hlsLastSegUrl, segUrl, sizeof(s_hlsLastSegUrl) - 1);
                        s_hlsLastSegUrl[sizeof(s_hlsLastSegUrl) - 1] = 0;
                        g_connected = false;
                        vTaskDelay(pdMS_TO_TICKS(2));
                        continue;
                    }

                    // ★★★ 2026-12-14 自愈：HLS 分片下载失败 → 检查是否网络故障 ★★★
                    //   实测现场：DNS 失效时播放列表能取到（可能用了缓存 IP），
                    //   但分片下载全部失败（TCP connect timeout errno=119），
                    //   旧逻辑只 continue 换下一个分片 → 永远在死循环里，
                    //   g_dnsFailCount 累加到 8+ 也不触发自愈。
                    //   → 判定为网络故障 → 锁住当前台、自愈网络，【不切台】。
                    if (g_dnsFailCount >= RADIO_DNS_FAIL_THRESHOLD ||
                        WiFi.status() != WL_CONNECTED) {
                        strncpy(g_err, "网络失效，正在修复", sizeof(g_err) - 1);
                        setState(RADIO_STALLED);
                        Serial.printf("[radio] ★ HLS 分片下载失败（DNS 失败 %u 次 / WiFi=%d）"
                                      " → 判定为网络故障，锁定当前台并自愈\n",
                                      (unsigned)g_dnsFailCount, (int)WiFi.status());
                        g_failCount = 0;
                        radioTryNetHeal("HLS 分片下载失败");
                        vTaskDelay(pdMS_TO_TICKS(600));
                        break;   // 跳出分片循环，回到外层重新取播放列表
                    }

                    // ---- 兜底：竞速模式不可用（无 Content-Length / 缓冲不足）----
                    //   退回单连接串行下载，行为与旧版一致。
                    // ★ 2026-12-25：兜底不再死守【同一个】主机。
                    //   【原缺陷】自适应失败 → 兜底用的还是同一个 segHost（ot 域名），
                    //     等于「退到同一个正在超时的域名」→ 10:31:46 实测兜底紧接着又超时。
                    //   【修法】兜底按【主机候选列表】依次尝试：
                    //     先试备用主机（ls-hw.qtfm.cn，华为云集群，与 ot 的火山引擎集群独立），
                    //     再试原主机。path / port / scheme 都不变（同一路径同一文件，
                    //     实测 Content-Length 与 MD5 都一致，且都支持 Range(206)）。
                    {
                    const char *segAlt = radioSegAltHost(segHost);
                    //   候选顺序：备用主机优先（换故障域），再退原主机。
                    //   【注意】原主机【必须】在候选里 —— 没有备用主机时只能用它。
                    const char *segHosts[2] = { segAlt, segHost };
                    int segHostN = 0;
                    if (segAlt) segHosts[segHostN++] = segAlt;
                    segHosts[segHostN++] = segHost;
                    HttpStream *segHs = nullptr;
                    const char *segUsedHost = segHost;   // 连接成功时更新为实际主机
                    bool segOk = false;
                    for (int hi = 0; hi < segHostN && !segOk; hi++) {
                        const char *tryHost = segHosts[hi];
                        if (!tryHost) continue;
                        Serial.printf("[radio] HLS 自适应下载失败，退回单连接流式下载 %s（主机 %s）\n",
                                      segUrl, tryHost);
                        segHs = new HttpStream();
                        if (!segHs) break;
                        // ★ 逐个 A 记录尝试（设备端 DNS 视图的第 1 个节点未必可达）
                        if (!httpOpenAnyIp(*segHs, tryHost, segPath, segPort, segSecure)) {
                            Serial.printf("[radio] HLS 分片连接失败 %s（%s，主机 %s）\n",
                                          segUrl, g_httpErrStage, tryHost);
                            httpClose(*segHs);
                            delete segHs;
                            segHs = nullptr;
                            // ★★★ 2026-12-14 自愈：兜底连接也失败 → 同样检查网络故障 ★★★
                            if (g_dnsFailCount >= RADIO_DNS_FAIL_THRESHOLD ||
                                WiFi.status() != WL_CONNECTED) {
                                strncpy(g_err, "网络失效，正在修复", sizeof(g_err) - 1);
                                setState(RADIO_STALLED);
                                Serial.printf("[radio] ★ HLS 兜底连接也失败（DNS 失败 %u 次 / WiFi=%d）"
                                              " → 判定为网络故障，锁定当前台并自愈\n",
                                              (unsigned)g_dnsFailCount, (int)WiFi.status());
                                g_failCount = 0;
                                radioTryNetHeal("HLS 兜底连接失败");
                                vTaskDelay(pdMS_TO_TICKS(600));
                                break;   // 跳出分片循环
                            }
                            continue;   // 试下一个候选主机
                        }
                        g_httpCode = segHs->code;
                        if (segHs->code != 200 && segHs->code != 206) {
                            Serial.printf("[radio] HLS 分片 HTTP %d：%s\n", segHs->code, segUrl);
                            httpClose(*segHs);
                            delete segHs;
                            segHs = nullptr;
                            continue;
                        }
                        segUsedHost = tryHost;   // 记录实际用上的主机（供日志）
                        segOk = true;
                    }
                    if (!segOk || !segHs) {
                        continue;   // 所有候选主机都失败 → 换下一个分片
                    }

                    g_connected = true;
                    g_lastDataMs = millis();
                    if (g_state == RADIO_BUFFERING || g_state == RADIO_CONNECTING)
                        setState(RADIO_PLAYING);

                    // 分片是有限长度的流：读到 -1（断开）即本片读完（正常）
                    uint32_t segBytes = 0;
                    uint32_t segT0 = millis();
                    for (;;) {
                        if (!g_run || g_gen != myGen) break;
                        int n = httpRead(*segHs, s_fetchBuf, RADIO_FETCH_BUF);
                        if (n > 0) {
                            g_fetchCalls++;
                            g_zeroReads = 0;
                            g_mainBytes += (uint32_t)n;
                            segBytes += (uint32_t)n;
                            // 背压：等 MP3 窗口腾出空间（最多 10 秒）
                            uint32_t wait0 = millis();
                            for (;;) {
                                xSemaphoreTake(g_fifoLock, portMAX_DELAY);
                                size_t fs = g_mp3Win.freeSpace();
                                xSemaphoreGive(g_fifoLock);
                                if (fs >= (size_t)n) break;
                                if (!g_run || g_gen != myGen) break;
                                if (millis() - wait0 > 10000) break;
                                vTaskDelay(pdMS_TO_TICKS(20));
                            }
                            xSemaphoreTake(g_fifoLock, portMAX_DELAY);
                            size_t wrote = g_mp3Win.write(s_fetchBuf, n);
                            xSemaphoreGive(g_fifoLock);
                            g_bytesIn += wrote;
                            g_lastDataMs = millis();
                        } else if (n < 0) {
                            break;              // 本片读完（正常结束）
                        } else {
                            // 0 = 暂时没数据（不是结束！）。分片是定长文件，
                            //   若长时间没数据说明连接异常 → 超时放弃本片。
                            if (millis() - segT0 > RADIO_IDLE_TIMEOUT_MS) break;
                            vTaskDelay(pdMS_TO_TICKS(10));
                        }
                    }
                    Serial.printf("[radio] HLS 分片 %d/%d：%u 字节，用时 %u ms（单连接兜底，主机 %s）\n",
                                  s_hlsSegIdx + 1, s_hlsSegCount,
                                  (unsigned)segBytes, (unsigned)(millis() - segT0), segUsedHost);
                    httpClose(*segHs);
                    delete segHs;
                    g_connected = false;
                    vTaskDelay(pdMS_TO_TICKS(10));
                    }
                }
                // 一批分片播完 → 重新取 playlist（直播场景会拿到新分片）
                s_hlsSegCount = 0;
                if (g_run && g_gen == myGen) {
                    vTaskDelay(pdMS_TO_TICKS(200));
                }
            }
            if (!g_run || g_gen != myGen) {
                // ★ 2026-12-23：会话作废 → HLS 分片的连接各自已关（httpClose），
                //   拉流到此结束 → 清标志（状态文字据此显示「停止中」而非「已停止」）
                g_fetchActive = false;
                continue;
            }
            g_reconnects++;
            continue;
        }

        // ============================================================
        // ★ 主拉流改用【自研裸 socket + 流式 chunked 状态机】
        //   （httpOpen / httpRead，见本文件上方实现）
        //
        //   为什么不用 IDF 的 esp_http_client（这是"缓冲恒为 0"的根因）：
        //     IDF 4.4 的 esp_http_client_read() 内部：
        //         need_read = len - ridx;
        //         while (need_read > 0 && is_data_remain) {
        //             rlen = esp_transport_read(...);
        //             http_parser_execute(...);
        //             ridx += res_buffer->raw_len;   // 只有解析器吐净数据才计数
        //             need_read -= res_buffer->raw_len;
        //         }
        //     而 http_parser 在 chunked 模式下【收满整个 chunk 才回调 on_body】。
        //     蜻蜓 CDN 的 chunk 大小随机（实测 1399~14449），
        //     → 解析器吐不出 raw_len → need_read 永不归零
        //     → 每次阻塞满 timeout_ms 后返回 0。
        //     实机日志完全吻合：「读调用 0 次 空等 1 次」「拉流: 0 B/s」。
        //
        //   自研实现读到 chunk 头就立刻吐出【已收到的部分】，
        //   chunk 大小从此完全不重要。
        // ============================================================
        bool isQingting = radioIsQingting(s_connUrl);
        // ★ aprot 0 → 原样连接（不轮换接入点、不改 scheme）
        bool apRotate = g_apRotate ? isQingting : false;
        int  apTotal    = apRotate ? (int)RADIO_AP_COUNT : 1;
        bool connected  = false;
        // ★ 主连接用【指针】而不是值：
        //   HttpStream 内含 WiFiClient，而 WiFiClient::operator= 会共享
        //   socket handle（shared_ptr）→ 按值搬运会串连接。
        HttpStream *mainHs = nullptr;

        for (int apIdx = 0; apIdx < apTotal && !connected; apIdx++) {
            // ★ 接入点轮换：从【上次的位置】继续，而不是每次都从 0 开始。
            //   否则重连永远撞回同一个 CDN 节点 → 限速档位不变 → 白重连。
            const int apReal = (g_apCursor + apIdx) % apTotal;
            char curHost[64] = {0};       // 纯域名（DNS + Host 头 + SNI）
            char curPath[256] = {0};      // 请求路径（含查询串）
            uint16_t curPort = 80;        // 目标端口
            bool    curSecure = false;    // 是否走 TLS

            // ---- 构造本轮的目标（host / path / port / scheme）----
            if (apRotate) {
                // 从原 URL 反推 id：https://<ap>/live/<id>/64k.mp3
                static char idbuf[32];
                const char *p = strstr(s_connUrl, "/live/");
                const char *id = "";
                if (p) {
                    const char *s2 = p + 6;
                    const char *e = strchr(s2, '/');
                    size_t l = e ? (size_t)(e - s2) : strlen(s2);
                    if (l >= sizeof(idbuf)) l = sizeof(idbuf) - 1;
                    memcpy(idbuf, s2, l); idbuf[l] = 0;
                    id = idbuf;
                }
                snprintf(curPath, sizeof(curPath), "/live/%s/64k.mp3", id);
                strncpy(curHost, RADIO_ACCESS_POINTS[apReal], sizeof(curHost) - 1);
                curPort = 80;
                curSecure = false;   // ★ HTTP 优先（见下方 scheme 循环说明）
                // 保留一份"人类可读"的完整 URL（用于日志/UI 显示）
                snprintf(s_connUrl, sizeof(s_connUrl), "http://%s%s",
                         curHost, curPath);
            } else {
                // 直连源：从 URL 里取 host / path / port / scheme
                //   例：https://stream.zeno.fm/xxx  或  http://yyt.asiafm.net:8000/live
                curSecure = (strncmp(s_connUrl, "https://", 8) == 0);
                const char *h = strstr(s_connUrl, "://");
                h = h ? h + 3 : s_connUrl;
                const char *slash = strchr(h, '/');
                size_t l = slash ? (size_t)(slash - h) : strlen(h);
                // curHost 剥离端口（DNS 只能用纯域名）
                const char *colon = (const char *)memchr(h, ':', l);
                if (colon) {
                    int v = atoi(colon + 1);
                    if (v > 0 && v < 65536) curPort = (uint16_t)v;
                    l = (size_t)(colon - h);
                }
                if (l >= sizeof(curHost)) l = sizeof(curHost) - 1;
                memcpy(curHost, h, l); curHost[l] = 0;
                // path：斜杠及其之后（含查询串）
                if (slash) {
                    strncpy(curPath, slash, sizeof(curPath) - 1);
                    curPath[sizeof(curPath) - 1] = 0;
                } else {
                    strcpy(curPath, "/");
                }
                if (curPort == 80) curPort = curSecure ? 443 : 80;
                if (!curSecure && curPort == 80) curPort = 80;
            }
            // ---- 解析该接入点的全部 A 记录（诊断 + 供 httpOpen 直连 IP）----
            char ips[4][16] = {{0}};
            int  ipCount = radioResolveAll(curHost, ips, 4);
            if (ipCount == 0) {
                // 自定义源（尤其带端口）预解析失败不代表连不上——
                // httpOpen 内部还有域名直连的兜底路径。
                Serial.printf("[radio] 接入点 %s 预解析无结果，仍尝试连接\n", curHost);
            } else {
                Serial.printf("[radio] 接入点 %s → %d 个节点:", curHost, ipCount);
                for (int i = 0; i < ipCount; i++) Serial.printf(" %s", ips[i]);
                Serial.println();
            }

            // ---- 协议顺序：先 HTTP(80)，再 HTTPS(443) ----
            //   PC 端实测（同一台 20500150，各 6~8 次抽样）：
            //     http://  → 200 成功 6/8，速率 1748~9823 B/s
            //     https:// → 200 成功 2/8，速率 279~5497 B/s（另有连接直接失败）
            //   原因：蜻蜓 CDN 的 443 端口握手慢（1.2~4.1s）且经常失败，
            //   80 端口连接只需 35~62ms。64kbps MP3 要 8000 B/s，
            //   HTTP 明显更容易拿到高速档 → 所以【HTTP 优先】。
            //
            //   直连源（非蜻蜓）只试它原本的 scheme（不擅自改协议）。
            const int schemeCount = apRotate ? 2 : 1;
            for (int scheme = 0; scheme < schemeCount; scheme++) {
                if (!g_run || g_gen != myGen) break;
                const bool useTls = apRotate ? (scheme == 1) : curSecure;
                uint16_t usePort = apRotate ? (useTls ? 443 : 80) : curPort;
                Serial.printf("[radio] 连接接入点 %s (%s:%u)\n", curHost,
                              useTls ? "HTTPS" : "HTTP", (unsigned)usePort);

                // ---- 连接（失败时降级协议 / 换接入点）----
                // ★ 用自研 httpOpen：自己解析 IP（避开 15 秒 DNS 阻塞）+
                //   自研流式 chunked 解析（避开 esp_http_client 的"整块回调"死锁）。
                if (mainHs) { httpClose(*mainHs); delete mainHs; mainHs = nullptr; }
                mainHs = new HttpStream();
                if (!mainHs) {
                    Serial.printf("[radio]   HttpStream 分配失败，换下一个节点\n");
                    continue;
                }
                if (!httpOpen(*mainHs, curHost, curPath, usePort, useTls)) {
                    Serial.printf("[radio]   接入点 %s (%s) 连接失败\n",
                                  curHost, useTls ? "HTTPS" : "HTTP");
                    httpClose(*mainHs); delete mainHs; mainHs = nullptr;
                    g_httpCode = 0;
                    // TLS 失败 → 降级 HTTP(80) 再试（蜻蜓 443 握手成功率只有 25%）
                    if (useTls) {
                        Serial.println("[radio] HTTPS 不可用 → 降级 HTTP(80)");
                        vTaskDelay(pdMS_TO_TICKS(200));
                        continue;
                    }
                    Serial.printf("[radio]   接入点 %s HTTP 也不可用，换下一个\n", curHost);
                    break;
                }

                int code = mainHs->code;
                if (code != 200 && code != 206) {
                    Serial.printf("[radio]   HTTP %d，连接失败\n", code);
                    strncpy(g_err, "连接失败", sizeof(g_err) - 1);
                    g_httpCode = code;
                    httpClose(*mainHs); delete mainHs; mainHs = nullptr;
                    if (useTls) { vTaskDelay(pdMS_TO_TICKS(200)); continue; }
                    break;
                }

                g_httpCode = code;
                g_connected = true;
                g_failCount = 0;                       // 连上了就清零失败计数
                g_connRetry = 0;                       // 连上了就清零「整段重连」预算
                g_lastDataMs = millis();
                lastMainBytes = g_mainBytes; lastTick = millis();
                g_apUsed = (uint8_t)apReal;            // 记录本次用的接入点，供测速判断
                // ★ 记录主连接目标（并行辅助连接复用同一目标：
                //   CDN 的带宽档位是【按连接】分配的，与 Host 无关）
                strncpy(g_connHost, curHost, sizeof(g_connHost) - 1);
                strncpy(g_connPath, curPath, sizeof(g_connPath) - 1);
                g_connPort = usePort;
                g_connSecure = useTls;
                setState(RADIO_BUFFERING);            // 已连接，等待首帧
                Serial.printf("[radio] 已连接 %s://%s%s (HTTP %d, 接入点 %s, %s)\n",
                              useTls ? "https" : "http", curHost, curPath, code, curHost,
                              useTls ? "HTTPS" : "HTTP");
                connected = true;
                break;      // 跳出节点循环，进入读流循环
            }
            if (!g_run || g_gen != myGen) break;
        }

        if (!g_run || g_gen != myGen) continue;
        if (!connected) {
            // ============================================================
            // ★★★ 2026-12-14 网络自愈接入点 ★★★
            // 【为什么要在这里区分「网络坏了」和「这个台坏了」】
            //   实测现场：DNS 全面失效时，所有接入点都连不上，
            //   旧逻辑会连续失败 3 次 → radioAutoNextStation() 自动跳下一台
            //   → 用户看到「电台一直在跳」却【永远没有声音】（换台也没用，
            //     因为坏的��网络不是源）。
            //   → 判定为网络故障时：锁住当前台，只修网络，修好再继续。
            // ============================================================
            bool netDown = (g_dnsFailCount >= RADIO_DNS_FAIL_THRESHOLD) ||
                           (WiFi.status() != WL_CONNECTED);
            if (netDown) {
                strncpy(g_err, "网络失效，正在修复", sizeof(g_err) - 1);
                setState(RADIO_STALLED);          // 显示「断流重连」→ 自愈中
                Serial.printf("[radio] ★ 所有接入点均不可达（DNS 失败 %u 次 / WiFi=%d）"
                              " → 判定为网络故障，锁定当前台并自愈\n",
                              (unsigned)g_dnsFailCount, (int)WiFi.status());
                g_failCount = 0;                  // 网络问题不计入「台坏了」
                radioTryNetHeal("所有接入点不可达");
                continue;                          // 不切台，修好网络后重连本台
            }
            // ★ 2026-12-22：网络侧故障一律锁台自愈，不切台
            if (radioIsNetFault()) {
                g_failCount = 0;
                radioTryNetHeal("所有接入点不可达-网络故障");
                vTaskDelay(pdMS_TO_TICKS(400));
                continue;
            }
            strncpy(g_err, "所有接入点/节点均不可达", sizeof(g_err) - 1);
            setState(RADIO_ERROR);
            vTaskDelay(pdMS_TO_TICKS(400));
            g_reconnects++;
            if (++g_failCount >= RADIO_FAIL_MAX) { radioAutoNextStation(); continue; }
            continue;
        }

        // ============================================================
        // ---- 读流循环：主连接 + 并行辅助连接 ----
        //
        // ★★★ 2026-12-12 参考项目对照后的重构 ★★★
        //
        // 【旧做法的问题】
        //   单连接 + 每秒测速 + 低于门槛就断开重连。
        //   致命缺陷：重连会【丢掉已经攒进 MP3 窗口的音频】，
        //   而 CDN 的档位中位数只有 4~5 KB/s（需求 8000 B/s），
        //   → 永远抽不到高速档 → 永远攒不满缓冲 → 用户永远看到「缓冲 0」。
        //   数字上：8000 B/s 的需求 vs 3 秒窗口均 4000 B/s，缺口 50%，
        //   靠「重连抽签」的概率太低了。
        //
        // 【新做法（对齐参考项目 + 叠加档位）】
        //   ① 主连接连上就【一直拉】，不再因为速率低而断开
        //      —— 参考项目 esp32_music.cc 就是这么做的，它能流畅播放。
        //   ② 主连接速率不足时，【并行开一条辅助连接】，
        //      两条连接的字节一起灌进同一个 MP3 窗口。
        //      实测 3 条并发连接合计 18094 B/s，单条分别 7601/1233/9260
        //      —— CDN 档位是按连接分配的，并行可以叠加！
        //   ③ 辅助连接有自己的读缓冲和速率统计；
        //      主连接恢复正常后关闭辅助连接，把带宽还给主连接。
        //
        // 【为什么多连接的字节能拼在一起解】
        //   MP3 是自同步帧流，每帧都有帧头 + 帧长。
        //   多连接字节拼接后，帧边界可能被打断，
        //   但 radioFindSync() 会按【帧头 + 下一帧帧头一致】重新定位，
        //   最多丢几帧重新同步，不会出噪音。
        // ============================================================
        bool broke = false;

        // ---- 并行辅助连接（最多 RADIO_PAR_CONN_MAX 条）----
        // ---- 并行辅助连接（最多 RADIO_PAR_CONN_MAX 条）----
        // ★★ 用【指针】存 HttpStream，不要用值 ★★
        //   HttpStream 里含 WiFiClient，而 WiFiClient::operator= 会
        //   【共享 socket handle】（shared_ptr）→ 按值搬移会把两条连接串成一条！
        //   所以：HttpStream 用 new/delete 管理，数组只存指针。
        struct ParConn {
            HttpStream *hs   = nullptr;    // 自研 HTTP 流（不可拷贝，用指针）
            uint8_t *buf = nullptr;          // 独立读缓冲（不能共用 s_fetchBuf）
            uint32_t bytes = 0;              // 累计收到的字节
            uint32_t lastBytes = 0;          // 上次统计时的字节数
            uint32_t lastTick = 0;           // 上次统计时刻
            uint32_t bps = 0;                // 最近一秒的速率
            uint32_t discarded = 0;          // 已读取但【故意丢弃】的字节（不参与解码）
            bool     alive = false;          // 连接是否可用
            uint8_t  zeroReads = 0;
        };
        static ParConn par[RADIO_PAR_CONN_MAX];
        static uint8_t *parBuf[RADIO_PAR_CONN_MAX] = {nullptr};
        uint8_t parCount = 0;                // 已建立的辅助连接数

        // 把一段字节写进 MP3 窗口（背压等待空间）
        auto pushToWindow = [&](const uint8_t *d, size_t n) -> bool {
            uint32_t wait0 = millis();
            for (;;) {
                xSemaphoreTake(g_fifoLock, portMAX_DELAY);
                size_t fs = g_mp3Win.freeSpace();
                xSemaphoreGive(g_fifoLock);
                if (fs >= n) break;
                if (!g_run || g_gen != myGen) return false;
                if (millis() - wait0 > 10000) return false;
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            xSemaphoreTake(g_fifoLock, portMAX_DELAY);
            size_t wrote = g_mp3Win.write(d, n);
            xSemaphoreGive(g_fifoLock);
            g_bytesIn += wrote;
            g_lastDataMs = millis();
            return true;
        };

        // 建立一条辅助连接
        //   ★ 与主连接【同一个目标】（g_connHost / g_connPath）：
        //     CDN 的带宽档位是【按 TCP 连接】分配的，与 Host 头无关
        //     （PC 实测：同一 URL 开 4 条连接，合计 13972 B/s；
        //      单条中位仅 4~5 KB/s）。换 Host 反而有 404 风险。
        //   ★ TLS 场景：每条连接各自 new 一个 WiFiClientSecure
        //     （TLS 实例不可复用：stop_ssl_socket 会 memset 整个 context）。
        auto openParConn = [&](const char *host, const char *path,
                               uint16_t port, bool secure) -> bool {
            // 找空闲槽位（★ 固定索引 + alive 标记，绝不做数组前移：
            //   HttpStream 不可拷贝，前移会破坏 socket 归属）
            int idx = -1;
            for (uint8_t i = 0; i < RADIO_PAR_CONN_MAX; i++) {
                if (!par[i].alive) { idx = i; break; }
            }
            if (idx < 0) return false;          // 已满
            if (!parBuf[idx]) {
                parBuf[idx] = radioAllocBuf(RADIO_PAR_FETCH_BUF, "并行读缓冲");
                if (!parBuf[idx]) return false;
            }
            HttpStream *hs = new HttpStream();
            if (!hs) return false;
            // httpOpen 内部已带 UA / Accept / Range 请求头，
            // 与主连接完全一致（不发 Accept-Encoding / Icy-MetaData）。
            if (!httpOpen(*hs, host, path, port, secure)) {
                Serial.printf("[radio] !! 并行连接建立失败：%s://%s%s （原因：%s）\n",
                              secure ? "https" : "http", host, path, g_httpErrStage);
                httpClose(*hs);
                delete hs;
                return false;
            }
            par[idx].hs   = hs;
            par[idx].buf     = parBuf[idx];
            par[idx].bytes   = 0;
            par[idx].lastBytes = 0;
            par[idx].lastTick = millis();
            par[idx].bps     = 0;
            par[idx].alive   = true;
            par[idx].zeroReads = 0;
            // 重新统计存活条数
            uint8_t c = 0;
            for (uint8_t i = 0; i < RADIO_PAR_CONN_MAX; i++) if (par[i].alive) c++;
            parCount = c;
            Serial.printf("[radio] >> 并行辅助连接 #%d 已建立（%s://%s%s, HTTP %d）"
                          "，当前并行 %u 条\n",
                          idx, secure ? "https" : "http", host, path,
                          hs->code, (unsigned)parCount);
            return true;
        };

        // 关闭一条辅助连接
        auto closeParConn = [&](uint8_t idx) {
            if (!par[idx].alive) return;
            if (par[idx].hs) {
                httpClose(*par[idx].hs);
                delete par[idx].hs;
                par[idx].hs = nullptr;
            }
            par[idx].alive  = false;
            par[idx].bytes  = 0;
            uint8_t c = 0;
            for (uint8_t i = 0; i < RADIO_PAR_CONN_MAX; i++) if (par[i].alive) c++;
            parCount = c;
            Serial.printf("[radio] << 并行辅助连接已关闭，剩余 %u 条\n", (unsigned)parCount);
        };

        // ============================================================
        // ★★★ 并行「抽签」连接：一次性开满多条，择优使用 ★★★
        //
        // 【为什么必须有】
        //   CDN 的带宽档位是【按 TCP 连接】随机分配的，实测同一时刻同一 URL：
        //     单连接 120 秒均值仅 2528 B/s（需求 8000 B/s，缺口 68%）
        //     4 条并发：各自 8081 / 4688 / 3014 / 3577 B/s
        //   ⇒ 单连接【永远】不够，必须并发多条才可能抽到 ≥8000 B/s 的档位。
        //
        // 【为什么不能把多条连接的字节混进同一个 MP3 窗口】
        //   多条连接播的是【同一个广播的不同缓冲位置】，字节一交错，
        //   帧链立刻断裂、bit reservoir 失效 → 解出白噪音。
        //   ⇒ 正确做法：【只让最快的那一条连接进解码器】，其余连接只测速。
        //
        // 【本实现】
        //   主连接 + 3 条备用连接同时拉流，每秒测速；
        //   备用连接速率明显高于主连接时【就地提升】为主连接（换指针，不丢缓冲），
        //   旧主连接降级为备用继续留着 → 下一轮还能再换回来。
        //   ⇒ 效果等于「实时择优」，比断开重连快得多（不用等 3 秒握手）。
        // ============================================================
        if (g_parMax > 0 && parCount == 0) {
            Serial.printf("[radio] 开始建立抽签连接（%u 条）：host=%s path=%s port=%u secure=%d\n",
                          (unsigned)g_parMax, g_connHost, g_connPath,
                          (unsigned)g_connPort, (int)g_connSecure);
            for (uint8_t i = 0; i < (uint8_t)g_parMax; i++) {
                if (!openParConn(g_connHost, g_connPath, g_connPort, g_connSecure)) break;
            }
            if (parCount > 0) {
                Serial.printf("[radio] ★ 已并行建立 %u 条抽签连接（含主连接共 %u 条）"
                              "，择优使用最快的一条解码\n",
                              (unsigned)parCount, (unsigned)(parCount + 1));
            }
        }

        for (;;) {
            if (!g_run || g_gen != myGen) { broke = true; break; }

            // ============================================================
            // ★★★ 并行连接的「择优切换」★★★
            //   CDN 带宽档位按【TCP 连接】分配，一旦分配就固定不变。
            //   实测同一时刻 4 条并发：8081 / 4688 / 3014 / 3577 B/s
            //   ⇒ 只有「最快的一条」能喂饱 64kbps（需 8000 B/s）。
            //   所以：其余连接照常拉流（保持它们的档位不变、也避免 TCP 窗口闲置），
            //   但它们的字节【丢弃】；一旦发现某条明显更快 → 就地把它提升为主连接。
            //
            //   【切换怎么做才不伤帧链】
            //   切换 = 主连接与备用连接【交换 HttpStream 指针】：
            //     · HttpStream 的内部 rbuf 跟着指针走 → 新主连接的缓冲数据不丢；
            //     · 旧的 MP3 窗口内容属于另一条流（字节偏移不同）→ 必须清空，
            //       并让解码器复位（bit reservoir 必须清，否则解出的是旧帧的残响）；
            //     · MP3 是自同步帧流，清空后重新 radioFindSync 即可对齐。
            //
            //   注：本段每轮都跑，但 par[i].bps 只在每秒测速块里更新，
            //       所以实际切换频率是 1 Hz —— 足够（切换有清窗代价，不宜频繁）。
            // ============================================================
            {
                // ============================================================
                // ★★★ 2026-12-13 修复：择优切换【振荡】导致电台永不发声 ★★★
                //
                // 【症状】实机日志：
                //   [radio] ★ 择优切换：主连接换成备用 #1（8290 B/s，旧主 0 B/s）…
                //   同一行连续刷 1498 次；期间「拉流: 主 0 B/s」一直为 0。
                //
                // 【根因】本段在【每一轮循环】（~1 ms）都执行，而 par[i].bps
                //   只在【每秒测速块】里更新 —— 两者节奏不一致：
                //     第 1 轮：bestPar=#1（bps=8290），mainBpsNow=0 → 触发切换
                //              → main 变成 #1，par[#1] 变成旧主，par[#1].bps 仍是 8290
                //     第 2 轮：bestPar 还是 #1（bps 未刷新）→ 又触发切换 → 换回去
                //     …… 于是每毫秒来回横跳一次。
                //   每次横跳都要【清空 MP3 窗口 + 复位解码器】，
                //   → 帧链永远建立不起来 → PCM 恒 0 → 【完全无声】。
                //
                // 【修法】判定挪到【每秒测速块之后】，用刚测出的真实速率，
                //   并且切换后把被降级那条的 bps 作废 + 2 s 冷却，杜绝立刻切回。
                //   （具体实现见下方测速块末尾的「择优切换」段）
                // ============================================================
            }

            // ============================================================
            // ★★★ 本轮（2026-12-13）核心改动：读流循环改为【轮转式】★★★
            //
            // 【旧结构的致命问题】
            //   旧结构是「串行」：主连接 httpRead 阻塞等满 1 秒 → 才轮到辅助 1
            //   → 辅助 2 → 辅助 3 → 回到主连接。
            //   → 每条连接平均【4 秒才被服务一次】。
            //   lwIP 的 TCP 通告窗口只有 5744 字节（CONFIG_LWIP_TCP_WND_DEFAULT），
            //   4 秒才取一次 → 5744 / 4 ≈ 1.4 KB/s —— 与实测 1379 B/s 完全吻合！
            //   （PC 同 URL 实测 28~49 KB/s，差 20 倍 → 瓶颈在设备侧，不在 CDN。）
            //
            // 【新结构】
            //   每轮依次【问】所有连接"有货吗"，有货立刻取走（单次调用非阻塞，
            //   最多几毫秒就返回），全部没货才统一睡 2 ms。
            //   → 5 条连接的服务间隔从 4 秒降到 ~10 毫秒 → 速率提升两个数量级。
            // ============================================================
            bool gotAny = false;

            // ---- 主连接 ----
            // 返回值：>0 = 拿到字节；0 = 暂时没数据（【不是】流结束！）；<0 = 连接断开。
            int n = mainHs ? httpRead(*mainHs, s_fetchBuf, RADIO_FETCH_BUF) : -1;
            if (n > 0) {
                g_fetchCalls++;
                g_zeroReads = 0;                     // 有数据 → 清零空等计数
                g_mainBytes += (uint32_t)n;          // ★ 主连接单独累计（修速率重复计数）
                gotAny = true;
                if (!pushToWindow(s_fetchBuf, (size_t)n)) { broke = true; break; }
            } else if (n < 0) {
                strncpy(g_err, "网络流中断", sizeof(g_err) - 1);
                broke = true; break;
            } else {
                // 0 = 本轮没拿到数据（网络暂时空档）。
                //   ★【关键】不能当成"流结束"：
                //     自研 httpRead 在 chunk 边界处/slow 档位下经常几百毫秒没数据，
                //     若立即判死会把好连接误杀（老代码就是这么变成"缓冲恒 0"的）。
                //   判定流结束的唯一依据是【累计空闲时长】超过 RADIO_IDLE_TIMEOUT_MS。
                g_fetchTimeouts++;
                g_zeroReads++;
            }

            // ---- 辅助连接（轮转）----
            //   ★★★ 2026-12-13 重大修正：辅助连接的字节【不再灌进主 MP3 窗口】★★★
            //
            //   【为什么必须改】
            //     多连接灌进同一个 MP3 窗口 → 字节级交错 → 帧链彻底断裂。
            //     实测两条并发连接的内容相差 8399 字节（≈1.05 秒），
            //     交错后每一处切换点都是半个帧 → 帧链 100% 断裂。
            //     → 解码器永远重同步失败 → 「缓冲恒为 0 / 无声」。
            //     而且 MP3 的 bit reservoir 也随之失效 → 就算解出来也是白噪音。
            //
            //   【新策略：辅助连接只做「测速 + 抢档」，不参与解码】
            //     ① 辅助连接照常拉流并统计速率（用于判断该不该重连换档）；
            //     ② 但它的字节【不写入 g_mp3Win】，
            //        主连接的字节流保持纯净，帧链永不被破坏；
            //     ③ 如果主连接速率太低 → 直接断开主连接重连（换档位），
            //        而不是靠并行连接硬凑带宽。
            //
            //   【实测依据（2026-12-13，PC 裸 socket 40 秒长测，绕过代理）】
            //     lhttp-hw.qtfm.cn  →  9133 B/s   ← 单连接就超过 8000 B/s 需求
            //     lhttp.qtfm.cn     →  3403 B/s
            //     lhttp.qingting.fm →  连接超时
            //     ⇒ 参考项目用的 lhttp-hw.qtfm.cn 单流本来就够用，
            //       之前「必须多连接」的结论是 HTTP_PROXY 污染测速造成的假象。
            for (uint8_t i = 0; i < RADIO_PAR_CONN_MAX && !broke; i++) {
                if (!par[i].alive) continue;
                int pn = par[i].hs ? httpRead(*par[i].hs, par[i].buf, RADIO_PAR_FETCH_BUF) : -1;
                if (pn > 0) {
                    par[i].bytes += (uint32_t)pn;
                    par[i].zeroReads = 0;
                    gotAny = true;
                    // ★ 字节丢弃，不进 MP3 窗口（见上方说明）
                    par[i].discarded += (uint32_t)pn;
                } else if (pn < 0) {
                    Serial.printf("[radio] !! 并行连接 #%u 断开\n", (unsigned)i);
                    closeParConn(i);
                } else {
                    // 0 = 暂时没数据，【不是】流结束 → 只累计计数，不关连接
                    par[i].zeroReads++;
                }
            }
            if (broke) break;

            // 全部连接都没货 → 让出 CPU 一小会儿（别把同核的解码/输出任务饿死）
            //
            // ★★★ 2026-12-14 回退：恢复 vTaskDelay(2)，不用 taskYIELD ★★★
            //
            // 【为什么回退】
            //   我曾把空等改成 taskYIELD()（想提高探测频率），实测造成【回归】：
            //     「空等 9314 次/秒」（原来 500 次/秒）
            //   fetch 任务在同核（core1，与 decode/write 同核）以 9000+ 次/秒空转，
            //   把 decode(prio5) 与 write(prio7) 的时间片挤掉 →
            //   PCM 产出反而更差（实测解码产出从 35942 Hz 掉到 0 Hz）。
            //   → 空等时必须【真正让出 CPU】，让同核的解码/输出任务能跑。
            //   2ms 延迟不是问题所在，问题的根源在【供给本身】（见下文带宽分析）。
            if (!gotAny) {
                vTaskDelay(pdMS_TO_TICKS(2));
                if (millis() - g_lastDataMs > RADIO_IDLE_TIMEOUT_MS) {
                    strncpy(g_err, "接收超时", sizeof(g_err) - 1);
                    broke = true; break;
                }
            } else {
                vTaskDelay(pdMS_TO_TICKS(1));
            }

            // 实测网络速率（主连接为主，辅助只作参考）
            uint32_t now = millis();
            if (now - lastTick >= 1000) {
                uint32_t dt = now - lastTick;
                uint32_t mainBytes = g_mainBytes - lastMainBytes;
                uint32_t parBytes = 0;
                for (uint8_t i = 0; i < RADIO_PAR_CONN_MAX; i++) {
                    if (!par[i].alive) continue;
                    par[i].bps = (uint32_t)((par[i].bytes - par[i].lastBytes) * 1000 / dt);
                    parBytes += par[i].bytes - par[i].lastBytes;
                    par[i].lastBytes = par[i].bytes;
                    par[i].lastTick  = now;
                }
                // ★ 只有【主连接】的字节进了 MP3 窗口，
                //   所以判断「够不够用」只能看主连接速率。
                uint32_t bps = (uint32_t)(mainBytes * 1000 / dt);
                g_netKbps = (uint32_t)(mainBytes * 8 / dt);

                // ============================================================
                // ★★★ 择优切换（放在每秒测速之后，用刚测出的真实速率判定）★★★
                //   【为什么必须放这里】原实现在循环开头每毫秒判定一次，
                //   而 par[i].bps 每秒才刷新 → 同一份陈旧数据被反复判定为
                //   「值得切换」→ 每毫秒来回横跳 → 每次都清空 MP3 窗口并复位解码器
                //   → 帧链永远建不起来 → 完全无声（实机日志：择优切换刷屏 1498 次）。
                //   现在改成：每 1 秒用【最新 bps】判定一次，且切换后
                //   ① 把被降级那条的 bps 置 0（它带着旧的高速值会立刻被换回来）
                //   ② 2 秒冷却，防止反复横跳。
                // ============================================================
                {
                    static uint32_t lastSwitchMs = 0;
                    int    bestPar = -1;
                    uint32_t bestBps = 0;
                    for (uint8_t i = 0; i < RADIO_PAR_CONN_MAX; i++) {
                        if (!par[i].alive) continue;
                        if (par[i].bps > bestBps) { bestBps = par[i].bps; bestPar = (int)i; }
                    }
                    // 备用连接比主连接快 25% 以上且绝对值够高 → 提升
                    //
                    // ★★★ 2026-12-14 修正：切换门槛与冷却【放宽】★★★
                    //   实测 MP3 直链供给断续 → 主连接经常是 0 B/s 而辅助是 9783 B/s。
                    //   原门槛 bestBps > 6500 在断续供给下【误杀】：
                    //     辅助那次测到 9783 B/s，下一秒就掉到 0 → 切换时机全靠运气。
                    //   改法：
                    //     · 绝对门槛 6500 → 4000（与 RADIO_MIN_STREAM_BPS 一致）
                    //     · 相对门槛 1.25 倍 → 1.5 倍（要求明显更快才换，避免抖动）
                    //     · 冷却 2000ms → 5000ms（切换本身会丢解码状态，别太频繁）
                    if (bestPar >= 0 && bestBps > 4000 && bestBps > bps * 3 / 2 &&
                        (now - lastSwitchMs) >= 5000) {
                        uint8_t k = (uint8_t)bestPar;
                        // 交换 HttpStream 指针（缓冲随指针走，数据不丢）
                        HttpStream *tmpHs = mainHs;
                        mainHs = par[k].hs;
                        par[k].hs = tmpHs;
                        // 交换字节计数（速率统计跟着流走）
                        uint32_t tmpB = g_mainBytes;
                        g_mainBytes = par[k].bytes;
                        par[k].bytes = tmpB;
                        par[k].lastBytes = par[k].bytes;
                        // ★ 被降级那条的速率立即作废 —— 否则它会继续以旧的高 bps
                        //   出现在 bestPar 候选里，下一秒又把它换回来（振荡）。
                        par[k].bps = 0;
                        // ★★★ 2026-12-14 关键修正：切换时【不清空 MP3 窗口】★★★
                        //
                        // 【为什么原来要清】注释写的是「旧窗口属于另一条流」。
                        //   但 MP3 是【自同步帧流】：新连接的字节接在旧缓冲后面，
                        //   解码器靠 radioFindSync 重新找到帧起点即可对齐，
                        //   已攒下的音频不会丢。
                        //
                        // 【实测代价有多大】实机日志：
                        //   40 次择优切换，每次都「清空 MP3 窗口并复位解码器」。
                        //   而 MP3 直链的供给是【断续的】（实测 466 秒里有 254 秒是 0 B/s），
                        //   → 每当慢一点就切换一次 → 每切换一次就把攒下的音频全扔了
                        //   → PCM 永远攒不起来 → 「欠载 33115 / PCM 恒 0 / 发一声就没声」。
                        //   实测：切换到 19325 B/s 的好档位后，PCM 仍是 0。
                        //
                        // 【改法】
                        //   · 不清空 g_mp3Win —— 让已下载的音频留着，
                        //     新连接字节接在后面，解码器靠帧同步重新对齐。
                        //   · 但【必须】复位解码器：bit reservoir 里存的是上一条流的后半帧，
                        //     不清零的话新流解出来的是「旧帧尾巴 + 新帧头」的错位音频 → 噪音。
                        //     （复位解码器不影响已下载的字节，只影响解码状态。）
                        g_decReset = true;
                        lastMainBytes = g_mainBytes;
                        lastSwitchMs = now;
                        Serial.printf("[radio] ★ 择优切换：主连接换成备用 #%u"
                                      "（%u B/s，旧主 %u B/s），保留已下载音频，复位解码器\n",
                                      (unsigned)k, (unsigned)bestBps, (unsigned)bps);
                    }
                }
                Serial.printf("[radio] 拉流: 主 %u B/s | 辅助 %u B/s（%u 条，仅测速不混灌）"
                              " | 读调用 %u 次(平均 %u B/次) 空等 %u 次\n",
                              (unsigned)bps,
                              (unsigned)(parBytes * 1000 / dt),
                              (unsigned)parCount,
                              (unsigned)g_fetchCalls,
                              (unsigned)g_fetchCalls ? (mainBytes / g_fetchCalls) : 0,
                              (unsigned)g_fetchTimeouts);

                // ★★★ 档位管理：主连接慢 → 断开重连抽档 ★★★
                //
                // 【为什么不再「补并行连接」】
                //   辅助连接的字节不能进同一个 MP3 窗口（会打断帧链），
                //   所以并行连接对「带宽」毫无贡献 —— 它唯一的价值是
                //   【证明这条 CDN 整体带宽够】。
                //
                // 【新策略】
                //   主连接速率持续低于门槛 → 断开重连：
                //     ① 换一个接入点（Host 头变了 = 换了 CDN 节点）
                //     ② 换一个 IP（同一个 CDN 的不同边缘节点）
                //   每次重连都是一次「抽签」，直到抽到高速档。
                //
                //   【为什么重连不会导致「缓冲永远攒不满」】
                //   旧版的致命缺陷是「测速重连」把【已攒下的 MP3 窗口】也丢了，
                //   而中位速率只有需求的一半 → 永远攒不满 → 缓冲恒 0。
                //   现在：① 门槛下调到 6500 B/s（64kbps 需 8000，留 20% 余量）；
                //        ② 接入点优先用实测 9133 B/s 的 lhttp-hw.qtfm.cn；
                //        ③ 重连后【不清空 MP3 窗口】——
                //           MP3 是自同步帧流，新连接的字节接在旧缓冲后面，
                //           解码器靠 radioFindSync 重新找到帧起点即可，
                //           已攒下的音频不丢。
                if (isQingting) {
                    // 12 秒滑动窗口：把 CDN 的突发供流也计入平均，
                    // 避免「突发后长时间 trickle」被误判成断流。
                    static uint32_t win[RADIO_RATE_WINDOW] = {0};
                    static uint8_t  winIdx = 0;
                    win[winIdx] = mainBytes;
                    winIdx = (uint8_t)((winIdx + 1) % RADIO_RATE_WINDOW);
                    uint32_t winSum = 0;
                    for (uint8_t i = 0; i < RADIO_RATE_WINDOW; i++) winSum += win[i];
                    uint32_t avgBps = winSum / RADIO_RATE_WINDOW;

                    // ★★★ 2026-12-13 判定逻辑重写 ★★★
                    // 【旧逻辑的问题】
                    //   「滑动平均 < 6500 B/s 连续 2 轮 → 断开重连」。
                    //   在 CDN 的突发供流形态下，这是【无限重启循环】：
                    //     慢 → 重连 → 3 秒超时×多接入点（期间零数据）→ PCM 吃空 → 无声
                    //     → 新连接还是慢 → 再重连 → ……
                    //   实机日志：「主 2786 B/s → 第 2 轮 → 换接入点 → 连接失败 →
                    //   再换 → 再失败 → ……」，整段零数据，听感就是「一直无声」。
                    //
                    // 【新逻辑：慢档【绝不】单独触发重连】
                    //   只有【真的供不上】才动，也就是：滑动平均仍低
                    //   【且】PCM 环已经枯竭（avail 很小）—— 这才说明
                    //   带宽真的不够，而不是「暂时没数据」。
                    //   慢但 PCM 还够放 → 继续攒，绝不重启。
                    // ★★★ 2026-12-13 修正：判定基准从「主连接」改成「最快连接」★★★
                    //   因为择优切换后，主连接随时可能不是最快的那条；
                    //   而且多条连接里只要有一条够快，就够喂饱解码器。
                    uint32_t bestRate = avgBps;
                    for (uint8_t i = 0; i < RADIO_PAR_CONN_MAX; i++) {
                        if (!par[i].alive) continue;
                        if (par[i].bps > bestRate) bestRate = par[i].bps;
                    }
                    if (bestRate < RADIO_MIN_STREAM_BPS) {
                        g_slowRounds++;
                        uint32_t pcmLeft = (uint32_t)g_pcmRing.available();
                        Serial.printf("[radio] >> 最快连接偏慢 %u B/s（门槛 %u）第 %u 轮"
                                      " | PCM 余量 %u 字节 | 并行 %u 条\n",
                                      (unsigned)bestRate, (unsigned)RADIO_MIN_STREAM_BPS,
                                      (unsigned)g_slowRounds, (unsigned)pcmLeft,
                                      (unsigned)parCount);
                    // ★★★ 2026-12-14 终极修正：MP3 直链【禁用】重连换档 ★★★
                    //   根因：其他设备（PC/手机/VLC）能播同一个 MP3 源，
                    //   说明源本身没问题。问题出在我们自己：
                    //     · 速率低 → 断连重连 → 3 秒零数据 → PCM 吃空 → 无声
                    //     · 重连后新连接可能更慢 → 又触发重连 → 恶性循环
                    //   其他设备的做法：【不断连】，慢慢攒，速率低也继续播。
                    //   我们的 PCM 环 1.5MB ≈ 8 秒，足够吸收间歇性供给。
                    //   真正要断连的场景是【完全无数据】（连接死了），
                    //   那由 60 秒空闲超时（RADIO_IDLE_TIMEOUT_MS）兜底。
                    //
                    //   AAC/HLS 路径不受影响（走文件下载，带宽判定仍有意义）。
                    if (g_codec == 0) {
                        // MP3 直链：速率低也不断连，只记录日志
                        Serial.printf("[radio] >> MP3 直链速率 %u B/s（门槛 %u）"
                                      " | PCM 余量 %u 字节 — 不重连，继续攒\n",
                                      (unsigned)bestRate, (unsigned)RADIO_MIN_STREAM_BPS,
                                      (unsigned)pcmLeft);
                        g_slowRounds = 0;   // 不累计，不触发重连
                    } else if (bestRate < RADIO_MIN_STREAM_BPS) {
                        // AAC/HLS：保留原有重连换档逻辑
                        g_slowRounds++;
                        Serial.printf("[radio] >> 最快连接偏慢 %u B/s（门槛 %u）第 %u 轮"
                                      " | PCM 余量 %u 字节 | 并行 %u 条\n",
                                      (unsigned)bestRate, (unsigned)RADIO_MIN_STREAM_BPS,
                                      (unsigned)g_slowRounds, (unsigned)pcmLeft,
                                      (unsigned)parCount);
                        if (g_slowRounds >= RADIO_SLOW_ROUNDS && pcmLeft < 24576) {
                            g_slowRounds = 0;
                            strncpy(g_err, "带宽不足，重连换档", sizeof(g_err) - 1);
                            broke = true;
                            break;
                        }
                    } else {
                        g_slowRounds = 0;      // 最快连接达标 → 计数清零
                        // ★★★ 关键改动：不再关闭辅助连接 ★★★
                        //   辅助连接是【备用档位来源】，关掉就等于放弃了抽签机会。
                        //   CDN 档位按连接分配且不随时间改善，
                        //   备用连接留着才可能在下一轮被择优提升。
                    }
                    }   // ← 关闭外层 if (bestRate < RADIO_MIN_STREAM_BPS)
                }
                g_fetchCalls = 0; g_fetchTimeouts = 0;
                lastMainBytes = g_mainBytes; lastTick = now;
            }
        }

        // 收尾：关掉所有辅助连接 + 主连接
        for (uint8_t i = 0; i < RADIO_PAR_CONN_MAX; i++) {
            if (par[i].alive) closeParConn(i);
        }
        if (mainHs) {
            httpClose(*mainHs);
            delete mainHs;
            mainHs = nullptr;
        }

        g_connected = false;
        // ★ 2026-12-23：所有连接已 close → 拉流真正结束（状态文字用）
        g_fetchActive = false;

        if (!g_run || g_gen != myGen) continue;   // 正常停止或已切台，不算断流
        g_reconnects++;

        // ★★★ 2026-12-17 同一台「整段重连」次数上限 ★★★
        //   连续重连 RADIO_CONN_RETRY_MAX(2) 次仍拉不动这一台 → 直接换台。
        //   目的：不让「重抽签 → 仍慢 → 整段重连 → 仍慢」的无限循环
        //   把【同台重连窗口 = 缓冲深度 3.4 秒】吃光，
        //   否则快速切台会退化成「①②全部无效后的兜底收尸」。
        g_connRetry++;
        if (g_connRetry >= RADIO_CONN_RETRY_MAX) {
            g_connRetry = 0;
            // ★ 2026-12-22：先区分网络侧 / 电台侧，网络坏了绝不切台
            if (radioIsNetFault()) {
                Serial.printf("[radio] 整段重连 %u 次失败，判定网络侧故障 → 锁台自愈，不切台\n",
                              (unsigned)RADIO_CONN_RETRY_MAX);
                radioTryNetHeal("整段重连-网络故障");
                vTaskDelay(pdMS_TO_TICKS(300));
                continue;
            }
            Serial.printf("[radio] ★ 电台侧故障确认（连续整段重连 %u 次、网络正常）→ 换台\n",
                          (unsigned)RADIO_CONN_RETRY_MAX);
            g_failCount = 0;                  // 换台是主动决策，不算「台坏了」
            radioAutoNextStation();
            vTaskDelay(pdMS_TO_TICKS(300));
            continue;
        }

        setState(RADIO_STALLED);
        vTaskDelay(pdMS_TO_TICKS(300));
    }
}

// ---------------------------------------------------------------- 解码任务
// v2 核心：不再自己扫帧头、不再「整帧喂入」。
//   1) 从线性窗口取出一段连续数据（整段取，只消费已确认的帧）；
//   2) 整段喂给 mp3dec_decode_frame，由 minimp3 自己做
//      mp3d_find_frame（定位）+ mp3d_match_frame（连续帧头一致性校验）；
//   3) 用 info.frame_bytes 决定消费多少字节（它已经把前面的垃圾一起算进去了）。
// 这样伪帧头会被 mp3d_match_frame 拒绝，噪音根因被消除。
//
// 【2026 噪音根因 · 最终定案】上面那条路其实是错的，代价很大：
//   minimp3 的 mp3dec_decode_frame 有两条路：
//     快速路：dec->header 与当前帧头一致 → 直接算 frame_size；
//     慢速路：memset(dec, 0, sizeof(mp3dec_t)) 后重新 mp3d_find_frame。
//   快速路还有个硬前提：`frame_size + HDR_SIZE <= mp3_bytes`
//   —— 也就是「喂进去的字节里必须还看得到下一帧的帧头」。
//   喂的字节末尾若切在半帧中间（拉流慢时窗口里只有几 KB，切点随机落在帧中间，
//   实测重同步率高达 33%），快速路失败 → minimp3 执行
//   memset(dec, 0, sizeof(mp3dec_t)) → **bit reservoir（dec->reserv_buf）被清零**
//   → 下一帧 Layer III 缺少 reservoir 数据 → 解出来是白噪声。
//   实机症状：PCM rms/peak 看着正常（是真实音乐幅度），但听感「全是噪音、太刺耳」。
//
//   修法：自己先做帧对齐，每次只把「恰好一帧」喂给解码器。
//   mp3_bytes == frame_size 时 minimp3 一定走快速路 → 永不 memset → reservoir 保住。
//
// ---------------------------------------------------------------- 帧同步
// ============================================================
// ★★★ 2026-12-13 重写：把「找帧」和「解码」彻底分离 ★★★
//
// 【旧设计的三个致命问题】
//   ① radioFindFrame() 里用 `if (len - p < 2048) return 0;` 这个魔数
//      来区分「数据不足」和「伪帧头」—— 2048 与帧长（192）毫无关系。
//      实机窗口水位恒定 4215 字节，旧取法是 feed = avail - 4096 = 119 字节，
//      → 每轮只喂 119 字节 → 永远凑不齐一帧（192 字节）
//      → 每轮都判「数据不足」→ 一个字节也消费不掉
//      → 缓冲恒为 0、解码产出恒为 0。★这就是「无声」的根因★
//   ② 旧代码【没有校验当前帧的下一帧头】，靠 minimp3 慢路径兜底；
//      而慢路径会 memset(dec) 清掉 bit reservoir → 白噪音。
//   ③ 多连接字节混灌会把帧链彻底打乱（两条流内容相差 8399 字节 ≈ 1 秒）。
//
// 【新设计】
//   radioFindSync()  只做一件事：在缓冲里找出【可自证的帧起点】。
//     自证 = 本帧头合法  AND  本帧长度之后紧接着的下一个帧头
//             也合法且参数一致（hdr_compare）。
//     → 伪帧头（音频数据里偶然出现的 0xFF Ex）会被直接排除，
//       因为它后面那个位置几乎不可能再出现一个一致的帧头。
//
//   解码循环：找到同步点后【链式推进】——
//     每帧位置 = 上一帧位置 + 上一帧长度；
//     每一帧都重新验证「本帧头 + 下一帧头一致」，
//     一旦不一致（说明字节流被插入了别的数据 / 断了）→ 立即重新同步。
//     同时每帧都喂「恰好一帧」给 minimp3 → 走快路径 → 不 memset(dec)
//     → bit reservoir 保住 → 解出来是音乐而不是白噪音。
// ============================================================
// 返回：1 = 找到（start/frameLen 有效）
//       0 = 数据不足，保留缓冲等更多字节
//      -1 = 整段都找不到可信帧头（当缓冲已很大时视为垃圾）
static int radioFindSync(const uint8_t *buf, size_t len, size_t &start, int &frameLen) {
    for (size_t p = 0; p + 4 <= len; p++) {
        if (!hdr_valid(buf + p)) continue;
        int fb = hdr_frame_bytes(buf + p, 0);
        if (fb <= 0) continue;                        // 自由格式（bitrate=0）本实现不支持
        int total = fb + hdr_padding(buf + p);
        if (total <= 0) continue;
        if (p + (size_t)total + 4 > len) {
            // 看不到下一帧头 → 无法自证。
            //   缓冲还小 → 数据不足，等下一轮；
            //   缓冲已大 → 这一大片都没有可自证的帧，多半是垃圾 → 跳过继续找。
            if (len < RADIO_SYNC_MIN_BUF) return 0;
            continue;
        }
        if (!hdr_compare(buf + p, buf + p + total)) continue;   // 伪帧头 → 排除
        start = p;
        frameLen = total;
        return 1;
    }
    // 整段扫完都没找到可自证的帧。
    //   缓冲小 → 数据不足；缓冲大 → 整段是垃圾。
    return (len < RADIO_SYNC_MIN_BUF) ? 0 : -1;
}

// ============================================================================
// 运行时编码嗅探：只看【字节内容】判定流格式，不看 URL
// ----------------------------------------------------------------------------
// 返回：0=MP3  1=AAC-ADTS  2=AAC-TS  -1=看不出来
//
// ★★★ 为什么必须有这个（2026-12-13 根因修复）★★★
//   蜻蜓/清听的 MP3 直链【全部】是 /live/<id>/64k.mp3 形式，
//   旧代码看到 "/live/" 就判成 AAC-TS → MP3 字节喂给 AAC 解封装器
//   → 一帧都解不出 → PCM 恒为 0 → 彻底无声。
//   URL 猜测本质上不可靠（扩展名可伪造、CDN 可改路径、m3u8 分片格式各异），
//   只有字节内容是权威的。
//
// 【判定依据的强度】
//   ① MPEG-TS：连续三个 0x47、间隔 188 字节 —— 极强特征
//   ② MP3：用 radioFindSync() 的【双帧互证】（帧头合法 + 下一帧头参数一致）
//      —— 伪帧头几乎不可能连续两次都对得上
//   ③ AAC-ADTS：0xFF 0xFx + profile=LC
static int radioSniffCodec(const uint8_t *buf, size_t len) {
    if (!buf || len < 64) return -1;

    size_t scan = (len > 8192) ? 8192 : len;

    // ① MP3（证据最强：帧头合法 + 下一帧头参数一致，双帧互证）
    //    顺序放在最前：MP3 的判定门槛远高于 TS 的「几个 0x47」，
    //    误判率更低。反过来先判 TS 会有约万分之一的概率被 MP3 音频数据撞上。
    {
        size_t sp = 0; int sl = 0;
        if (radioFindSync(buf, len, sp, sl) == 1) return 0;
    }

    // ② MPEG-TS（188 字节包）：要求连续 4 个 0x47，杜绝巧合
    for (size_t i = 0; i + 3 * 188 <= scan; i++) {
        if (buf[i] == 0x47 && buf[i + 188] == 0x47 &&
            buf[i + 376] == 0x47 && buf[i + 564] == 0x47) return 2;
    }

    // ③ AAC-ADTS：0xFF 0xFx + profile=LC
    for (size_t i = 0; i + 7 <= scan; i++) {
        if (buf[i] == 0xFF && (buf[i + 1] & 0xF6) == 0xF0) {
            if (((buf[i + 2] >> 6) & 3) == 1) return 1;   // profile = LC
        }
    }
    return -1;
}

// 编码格式的可读名字（仅用于日志）
static const char *radioCodecName(uint8_t c) {
    return (c == 0) ? "MP3" : (c == 1) ? "AAC-ADTS" : "AAC-TS";
}

// ============================================================================
// ★★★ 模拟流模式（2026-12-13）：用串口替代网络喂 MP3 字节 ★★★
// ----------------------------------------------------------------------------
// 【要解决的问题】
//   线上现象：无声 + 「带宽不足」+ 崩溃重启。病灶有三种可能：
//     ① CDN 给的字节本身有问题
//     ② 设备端 minimp3 / 喂字节链路有问题
//     ③ 网络带宽真的不够
//   本模式把【网络】换成【串口】：PC 端按指定速率（默认 8000 B/s，正好喂饱
//   64kbps MP3）把一段【已在 PC 上验证可解、听感正常】的 MP3 字节灌进设备，
//   走的是和线上【完全相同】的链路：
//        字节 → g_mp3Win → radioDecodeTask → radioEmitPcm → g_pcmRing
//             → radioWriteTask → I2S → 功放
//   于是：
//     · 能持续出声 → 解码器 + 播放链路 OK，病灶 100% 在网络侧
//     · 出不来声   → 设备端链路有 bug（与网络无关）
//
// 【PC 基准（同一段字节）】
//   ffmpeg 解码零错误：64kbps / 44100Hz / 立体声 / 16.09s
//   RMS = -24.4 dB ≈ 1877，Peak = -7.0 dB ≈ 14630
// ============================================================================
static uint8_t *s_dlBuf    = nullptr;   // 串口收到的原始字节（优先 PSRAM）
static volatile uint32_t s_dlLen    = 0;    // 总长度
static volatile uint32_t s_dlGot    = 0;    // 已收到
static uint32_t s_dlSent   = 0;         // 已喂进 g_mp3Win
static uint32_t s_dlBps    = 8000;      // 模拟速率（字节/秒）
static uint32_t s_dlLastMs = 0;         // 上次投喂时刻
static bool    s_dlDone    = false;     // 是否已全部投喂完
static volatile bool s_dlCrcDone = false; // 是否已算过 CRC（收满即算）
static bool s_dlRxStarted = false;        // 串口读任务是否已创建

// ----------------------------------------------------------------
// ★ 串口接收任务（专门给「模拟流」用）
//
// 【为什么必须有它】ESP32-S3 的 USB CDC 接收缓冲（FIFO）只有 64 字节。
//   设备主循环里有 LCD 整屏重绘、HTTP 服务、UDP 发现等重活，
//   一次阻塞几十毫秒很正常 —— 这期间 CDC FIFO 溢出 → **静默丢字节**。
//   实测：PC 端发 128792 字节，设备只收到一部分（CRC32 对不上），
//   字节流被破坏 → MP3 帧链断裂 → 解出的是噪音而不是音乐。
//
//   所以：把「读串口」从主循环搬到独立任务（core0，优先级 5，比主循环高），
//   主循环再忙也抢不走串口数据。
// ----------------------------------------------------------------
static void radioDlRxTask(void *arg) {
    (void)arg;
    for (;;) {
        if (!g_dlSim) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
        // 尽量一次抽干 FIFO（每轮最多 2048 字节，避免长时间占 CPU）
        int guard = 2048;
        while (guard-- > 0 && Serial.available() && s_dlGot < s_dlLen) {
            int c = Serial.read();
            if (c < 0) break;
            s_dlBuf[s_dlGot++] = (uint8_t)c;
        }
        // 收满即校验 CRC32：PC 端算同样的值，两边对不上 = 串口丢包
        if (!s_dlCrcDone && s_dlGot >= s_dlLen) {
            s_dlCrcDone = true;
            uint32_t crc = 0xFFFFFFFFu;
            for (uint32_t i = 0; i < s_dlLen; i++) {
                crc ^= s_dlBuf[i];
                for (int k = 0; k < 8; k++) {
                    crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1)));
                }
            }
            crc ^= 0xFFFFFFFFu;
            Serial.printf("[sim] ★ 收满 %u 字节，CRC32=0x%08X\n", (unsigned)s_dlLen, (unsigned)crc);
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
}

// 设置并行抽签连接数（0 = 只用主连接）
//   用途：对照实验「单连接 vs 多连接」——判定 CDN 限速是按连接分配档位，
//   还是多连接互相拖累。
void radioSetPar(int n) {
    if (n < 0) n = 0;
    if (n > RADIO_PAR_CONN_MAX) n = RADIO_PAR_CONN_MAX;
    g_parMax = n;
    Serial.printf("[radio] 并行抽签连接数设为 %d\n", n);
}

// 开始模拟流：分配缓冲 + 复位解码会话 + 打开各任务门控
bool radioOfflineStart(uint32_t len, uint32_t bps) {
    if (len == 0 || len > (4u * 1024 * 1024)) {
        Serial.printf("[sim] 长度非法：%u\n", (unsigned)len);
        return false;
    }
    if (s_dlBuf) { free(s_dlBuf); s_dlBuf = nullptr; }
    s_dlBuf = (uint8_t *)heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
    const char *where = "PSRAM";
    if (!s_dlBuf) {
        s_dlBuf = (uint8_t *)malloc(len);
        where = "内部堆";
    }
    if (!s_dlBuf) { Serial.println("[sim] 缓冲分配失败"); return false; }

    s_dlLen = len; s_dlGot = 0; s_dlSent = 0;
    s_dlBps  = bps ? bps : 8000;
    s_dlLastMs = millis();
    s_dlDone = false;
    s_dlCrcDone = false;

    // 复位解码会话：清窗口、清 PCM 环、重置解码器与采样率门控
    xSemaphoreTake(g_fifoLock, portMAX_DELAY);
    g_mp3Win.clear();
    g_pcmRing.clear();
    xSemaphoreGive(g_fifoLock);
    g_decGen++;            // 解码任务会 mp3dec_init + 清 g_hzVerified
    g_codecLocked = false; // 让编码嗅探重新按字节内容判定
    g_hzVerified = false;
    g_outEnabled = false;
    g_framesDecoded = 0;
    g_framesOut = 0;
    g_bytesIn = 0;

    g_dlSim = true;        // 打开 decode / write 任务门控，fetch 任务自动让位
    setState(RADIO_PLAYING);

    // 启动专用串口读任务（core0，优先级 5）
    if (!s_dlRxStarted) {
        if (xTaskCreate(radioDlRxTask, "dl_rx", 4096, nullptr, 5, nullptr) != pdPASS) {
            Serial.println("[sim] !! 读任务创建失败");
            g_dlSim = false;
            free(s_dlBuf); s_dlBuf = nullptr;
            return false;
        }
        s_dlRxStarted = true;
    }

    Serial.printf("[sim] ★ READY 长度=%u 字节，模拟速率=%u B/s，缓冲在%s\n",
                  (unsigned)len, (unsigned)s_dlBps, where);
    return true;
}

// 模拟流是否在运行（main 循环据此把串口当【二进制通道】处理）
bool radioOfflineActive() { return g_dlSim; }

// 前置声明（radioOfflineFeed 的超时自愈会用到）
void radioOfflineStop();

// 从串口收字节 + 按速率喂进 g_mp3Win（走生产链路）
bool radioOfflineFeed() {
    if (!g_dlSim) return false;

    // ① 收字节：【已移交 radioDlRxTask 专用任务】
    //   主循环里有 LCD 整屏重绘 / HTTP / UDP 等重活，一次能阻塞几十毫秒；
    //   USB CDC 接收 FIFO 只有 64 字节 → 这段时间必然丢字节。
    //   （实测：PC 发 128792 字节，设备只收到一部分，CRC32 对不上，
    //     字节流被破坏 → MP3 帧链断裂 → 解出噪音而不是音乐。）
    //   所以读串口必须由独立高优先级任务干，主循环只负责「按节奏投喂」。

    // ①b 收满即校验 CRC32 —— 也已移交读任务完成（它在收满的瞬间算）。

    // ①c 超时自愈：开启后若 3 秒一个字节都没收到（PC 脚本崩了/串口断了），
    //     自动退出模拟模式，否则设备会永远卡在「串口是二进制通道」状态，
    //     正常命令（rplay/rstop）再也发不进去 —— 调试会彻底失去入口。
    if (s_dlGot == 0 && (millis() - s_dlLastMs) > 3000) {
        Serial.println("[sim] 3 秒未收到任何字节，退出模拟模式");
        radioOfflineStop();
        return true;
    }

    // ② 按速率投喂：每 100ms 最多投 s_dlBps/10 字节，模拟真实网络节奏
    uint32_t now = millis();
    uint32_t elapsed = now - s_dlLastMs;
    if (elapsed >= 100) {
        s_dlLastMs = now;
        uint32_t allow = s_dlBps / 10;            // 100ms 的配额
        uint32_t pending = s_dlGot - s_dlSent;
        if (allow > pending) allow = pending;
        if (allow > 0) {
            xSemaphoreTake(g_fifoLock, portMAX_DELAY);
            size_t fs = g_mp3Win.freeSpace();
            if (fs < allow) allow = (uint32_t)fs;   // 背压：窗口满就少喂
            if (allow > 0) {
                size_t wrote = g_mp3Win.write(s_dlBuf + s_dlSent, allow);
                s_dlSent += (uint32_t)wrote;
                g_bytesIn += (uint32_t)wrote;
            }
            xSemaphoreGive(g_fifoLock);
        }
    }

    // ③ 全部投喂完
    if (!s_dlDone && s_dlSent >= s_dlLen && s_dlGot >= s_dlLen) {
        s_dlDone = true;
        Serial.printf("[sim] ★ 字节已全部投喂（%u 字节，模拟 %u B/s）\n",
                      (unsigned)s_dlSent, (unsigned)s_dlBps);
        Serial.printf("[sim] 解码帧数=%u 输出样本=%u PCM 余量=%u 字节\n",
                      (unsigned)g_framesDecoded, (unsigned)g_framesOut,
                      (unsigned)g_pcmRing.available());
    }
    return true;
}

// 结束模拟流（PCM 播完之后由 main 循环调用）
void radioOfflineStop() {
    if (!g_dlSim) return;
    g_dlSim = false;
    if (s_dlBuf) { free(s_dlBuf); s_dlBuf = nullptr; }
    s_dlLen = s_dlGot = s_dlSent = 0;
    setState(RADIO_IDLE);
    Serial.println("[sim] 模拟流结束");
}

// ============================================================================
// 公共 PCM 输出：MP3 与 AAC 两条解码路径共用
// ----------------------------------------------------------------------------
// 职责：首帧采样率校正 → 立体声降混为单声道 → 幅度/过零统计 → 写 PCM 环。
// 这样 MP3 分支和 AAC 分支的处理完全一致，避免两套逻辑漂移。
// 注意：pcm 指向交错存放的样本，samples 是「样本帧数」×声道数之前的帧数。
static void radioEmitPcm(int16_t *pcm, int samples, int channels, uint32_t hz,
                         uint16_t bitrateKbps, uint8_t layer) {
    if (samples <= 0 || channels < 1 || channels > 2) return;

    // ★★★ 2026-12-14「切台后声音是上一台的 / 咔咔声」根治：会话代次校验 ★★★
    //
    // 【为什么必须校验】
    //   radioStop() 只是 g_run=false + g_gen++，【不会】中断正在进行的解码：
    //     解码任务正在 aacFeed() 里解上一台的帧，
    //     解出来的 PCM 通过 aacPcmCallback → radioEmitPcm 写进 PCM 环。
    //   如果这时 radioPlay() 已经清空并重开 PCM 环，
    //   那么【上一台的 PCM 会被写进新台的 PCM 环】→
    //     → 新台起播的头几百毫秒播的是上一台的音乐（串台）
    //     → 采样率也对不上（上一台 44100，新台 48000）→ 变速/变调
    //
    // ★★★ 2026-12-14 修正：改为【按批次】判定，绝不整轮丢弃 ★★★
    //   【前一版踩的坑】
    //     第一版用共享变量 g_decEmitGen（radioPlay() 置 0、解码任务同步）：
    //       radioPlay() 先 g_decGen++ 再 g_decEmitGen=0，
    //       而解码任务可能正好在两行之间跑完一轮 → 那一轮解出的 PCM 被全丢。
    //     实测症状：MP3 直链台「连上了发一声、然后即没声、显示缓冲中」，
    //       欠载计数涨到 28674，环内 PCM 恒为 0，解码帧数却在涨。
    //     第二版改成「代次变化那一轮整轮丢弃」——仍然太粗，
    //       会连【新会话的第一批 PCM】一起丢（AAC 台已验证通过，不能受影响）。
    //
    //   【现在的做法：按【批次】判定】
    //     解码任务在 copyOut 之前记下当时的代次 g_decBatchGen，
    //     这一批数据解码出的 PCM 只在【代次没变】时才允许进 PCM 环。
    //     · 稳定态（AAC 台正常播放）→ 代次不变 → PCM 照常产出，零影响。
    //     · 切台瞬间 → copyOut 拿到的是旧字节，代次随后变了 → 只丢这一批。
    //   ★ g_decBatchGen 由解码任务独占写，radioEmitPcm 只读 → 无竞态。
    if (g_decBatchGen != g_decGen) return;   // 这一批 PCM 属于过期会话 → 丢弃

    g_decOk++;
    g_hz = (uint16_t)hz;
    g_ch = (uint8_t)channels;
    g_layer = layer;
    g_kbps = bitrateKbps;

    // 采样率：起播时已按台单预置；第一帧解出真实值后，
    // 在 PCM 尚未输出前校正一次，之后整个会话锁定不再改时钟。
    //
    // ★★★ 2026-12-12 修正：不能只信第一帧 ★★★
    //   实机日志：「首帧校正采样率：44100 → 48000 Hz」，
    //   但同一会话后面一直显示「数据 44100」——
    //   说明【第一帧解的是伪帧/残留字节】，minimp3 从垃圾字节里
    //   读出了一个错误的采样率（48000）。
    //   而蜻蜓 64k.mp3 实测就是 44100 Hz。
    //   后果：I2S 被设成 48000 播 44100 的数据 → 慢 8.8%、声音变调，
    //   听感就是「不好听」。所以第一帧绝不能直接拿来定时钟。
    //
    // 【修法】连续 2 帧解出【相同的】合法采样率，才校正时钟；
    //        且只接受标准采样率集合，非法值直接忽略。
    if (!g_hzVerified) {
        static uint32_t hzPrev = 0;
        static uint8_t  hzSame = 0;
        bool legal = (hz == 8000 || hz == 11025 || hz == 16000 ||
                      hz == 22050 || hz == 24000 || hz == 32000 ||
                      hz == 44100 || hz == 48000);
        if (legal && hz == hzPrev) {
            if (hzSame < 255) hzSame++;
        } else {
            hzPrev = hz;
            hzSame = legal ? 1 : 0;
        }
        // 需要连续 2 帧一致才认定（首帧 + 次帧）
        if (hzSame < 2) {
            // 还没确认 → 这一帧先不输出 PCM（避免用错误时钟播）
            //   ★ 不再重复 g_decOk++（上面已计过一次），
            //     否则解帧计数虚高一倍，日志里「解码 N 帧」对不上。
            return;
        }
        g_hzVerified = true;
        uint32_t realHz = hz;
        if (realHz && realHz != (uint32_t)g_appliedHz) {
            uint32_t oldHz = g_appliedHz;
            if (i2sApplyHz(realHz)) {
                Serial.printf("[radio] 首帧校正采样率：%u → %u Hz（连续 2 帧确认）\n",
                              (unsigned)oldHz, (unsigned)realHz);
            } else {
                Serial.printf("[radio] 采样率校正失败（真实 %u / 当前 %u Hz），沿用预设\n",
                              (unsigned)realHz, (unsigned)oldHz);
                g_hzError = true;
            }
        } else {
            Serial.printf("[radio] 采样率确认 %u Hz（与预设一致）\n", (unsigned)realHz);
        }
        g_outEnabled = !g_hzError;
        if (g_hzError) {
            strncpy(g_err, "采样率校正失败", sizeof(g_err)-1);
            setState(RADIO_ERROR);
            g_run = false;
            g_gen++;
            return;
        }
    }

    // 立体声 → 单声道降混（对齐参考项目 NaturDetective）
    //
    // ★★★ 2026-12-13 修正：【samples 不是「总样本数」而是「每声道样本数」★★★
    //   minimp3 的 mp3dec_decode_frame() 返回值文档明写：
    //       @return number of PCM samples per channel
    //   MPEG-1 Layer III = 1152（每声道）。
    //   PCM 缓冲区里是 samples*channels 个【交错】int16。
    //
    //   旧代码写的是 `int n = samples / 2;` → 每帧只产出 576 个单声道样本
    //   （1152 字节），而 I2S 按 48000 Hz 消费 → 需要 96000 字节/秒，
    //   实际只有 48000 字节/秒 → 【生产速率只有需求的一半】
    //   → PCM 环永远欠载 → 「缓冲恒为 0」+ 播放速度慢一倍（变调）。
    //   实机日志「每帧 1152 字节」正是这个 bug 的铁证。
    //
    //   正确做法：n = samples（1152），每帧产出 1152 个单声道样本 = 2304 字节。
    int outCh = channels;
    if (outCh == 2) {
        int n = samples;
        for (int i = 0; i < n; i++) {
            int16_t l = pcm[i*2], r = pcm[i*2+1];
            pcm[i] = (int16_t)(((int32_t)l + (int32_t)r) / 2);
        }
        samples = n;
        outCh = 1;
    }
    g_outCh = (uint8_t)outCh;

    // 幅度统计
    for (int i = 0; i < samples * outCh; i++) {
        int16_t v = pcm[i];
        int32_t a = (v < 0) ? -v : v;
        if (a > 32767) a = 32767;
        if ((uint16_t)a > g_pcmPeak) g_pcmPeak = (uint16_t)a;
        g_pcmSqAcc += (uint64_t)((int32_t)v * (int32_t)v);
    }
    // 过零统计
    for (int c = 0; c < outCh; c++) {
        int16_t prev = 0; bool first = true;
        for (int i = c; i < samples * outCh; i += outCh) {
            int16_t v = pcm[i];
            if (!first && ((v >= 0) != (prev >= 0))) g_pcmZc++;
            prev = v; first = false;
        }
    }
    g_pcmCnt += (uint32_t)samples;

    size_t bytes = (size_t)samples * outCh * sizeof(int16_t);
    // ★★★ 2026-12-13 关键修复：PCM 环满时【绝不能丢帧】★★★
    //   旧行为：freeSpace() < bytes → 直接丢弃整帧（g_underruns++，数据不要）。
    //   后果：网络供数只要抖动一下（哪怕 100 ms），PCM 环就满 →
    //         接下来的帧【全部被丢掉】 → 解码器持续丢帧 →
    //         听感就是「一直颤动」（音乐在，但节奏被切碎）。
    //   实机日志铁证：局域网 9000 B/s 稳态下「欠载 174 静音块 174」持续增长，
    //         而「拉流 8500 B/s」明明是够的 —— 抖动全变成了丢帧。
    //   正确做法：【背压等待】—— 消费端（I2S 写任务）会持续取走 PCM，
    //   等几十毫秒空间就出来了。解码任务被拖慢一点完全可接受
    //   （实时只需要 38 帧/秒，每帧耗时 3~6 ms，有充足余量）。
    //   只有在【等待超过 2 秒】仍无空间（I2S 真卡死了）才丢弃，
    //   并且此时解码器已经反压到 MP3 窗口 → 网络拉流也会自然减速。
    uint32_t wait0 = millis();
    for (;;) {
        xSemaphoreTake(g_fifoLock, portMAX_DELAY);
        size_t fs = g_pcmRing.freeSpace();
        if (fs >= bytes) {
            // ★★★ 2026-12-13：写入必须【写满】，不能接受静默截断 ★★★
            //   ByteRing::write() 内部是 `if (n > cap-count) n = cap-count;`
            //   —— 空间不足时会【悄悄少写】，返回值才是实际写入量。
            //   旧代码忽略返回值 → PCM 被剪掉一截 → 波形跳变 → 听感颤抖。
            //   现在先判 freeSpace 足够再写，并校验返回值，不足则等。
            size_t wrote = g_pcmRing.write((const uint8_t *)pcm, bytes);
            if (wrote == bytes) {
                g_pcmProduced += (uint32_t)bytes;
                g_framesDecoded++;
                g_framesOut += (uint32_t)samples;
                xSemaphoreGive(g_fifoLock);
                break;
            }
            // 理论上到不了这里（fs>=bytes 已保证），保险起见回退并重试
            g_pcmRing.skip(wrote);
            xSemaphoreGive(g_fifoLock);
        } else {
            xSemaphoreGive(g_fifoLock);
        }
        if (millis() - wait0 > 2000) {
            // 2 秒都没有空间 → I2S 侧真出问题了，丢弃这帧并计数
            xSemaphoreTake(g_fifoLock, portMAX_DELAY);
            g_underruns++;
            xSemaphoreGive(g_fifoLock);
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }

    if (g_state == RADIO_BUFFERING || g_state == RADIO_CONNECTING)
        setState(RADIO_PLAYING);
}

// AAC 解码回调：libhelix 解出的 PCM 直接交给公共输出函数
static void aacPcmCallback(const int *info, const int16_t *pcm, int samples, void *ref) {
    (void)ref;
    // info[0]=采样率 info[1]=声道数
    // radioEmitPcm 会就地降混，所以先拷到可写缓冲
    static int16_t aacPcm[8192];
    int n = samples * info[1];
    if (n > 8192) n = 8192;
    memcpy(aacPcm, pcm, (size_t)n * sizeof(int16_t));
    radioEmitPcm(aacPcm, samples, info[1], (uint32_t)info[0], 0, 0);
}

static void radioDecodeTask(void *arg) {
    uint32_t decGenSeen = 0;                 // 本任务已初始化的会话代次
    for (;;) {
        if (!g_run && !g_dlSim) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }

        // 解码器状态只在本任务里初始化（主任务不碰 mp3dec_t，避免数据竞争）
        if (g_decGen != decGenSeen) {
            decGenSeen = g_decGen;
            // ★ 2026-12-14：代次由本任务独占同步，主任务绝不写这些变量
            //   （那个竞态窗口正是 MP3 台「发一声后即没声」的根因）。
            g_decEmitGen = decGenSeen;
            mp3dec_init(&g_dec);
            g_hzVerified = false;            // 新会话要重新校正采样率
        }

        // ★ 主连接被换掉（择优切换）→ 必须复位解码器：
        //   mp3dec_t 里的 bit reservoir 存着【上一条流】的后半帧，
        //   不清零的话新流解出来的是「旧帧尾巴 + 新帧头」的错位音频 → 噪音。
        if (g_decReset) {
            g_decReset = false;
            memset(&g_dec, 0, sizeof(g_dec));
            mp3dec_init(&g_dec);
            Serial.println("[radio] ★ 解码器已复位（主连接切换）");
        }

        // ★★★ 2026-12-13「断流 → 崩溃」根治：解码节流 ★★★
        //
        // 【为什么要节流】
        //   实测：解码产出 95~97 kHz，而 I2S 只消费 48 kHz —— 解码快整整 2 倍。
        //   于是 PCM 环一路涨到 1.5MB 上限（= 15.6 秒的陈旧音频），
        //   连带把 MP3 窗口也顶满 → 拉流任务写不进去（背压）
        //   → 分片下载速率从 240000 B/s 掉到 9959 B/s（断流临界点只有 8000 B/s）
        //   → 背压超 10 秒 → 整个分片被丢弃 → 流数据丢失
        //   → PCM 环被吃空 → 欠载飙升 → 界面显示「断流」→ 崩溃。
        //
        // 【节流逻辑】
        //   PCM 环水位 > 高水位(0.5s) → 暂停解码，等写任务消费
        //   PCM 环水位 < 低水位(0.25s) → 恢复解码
        //   （带迟滞，避免在阈值附近反复唤醒）
        //   效果：整条链路按【实时速率】流动，缓冲不再堆积。
        {
            static bool s_decThrottled = false;
            // ★ 2026-12-17 A1：预填充是否已完成的标志（见下方节流三分支注释）
            static bool s_prefillDone = false;
            // ★ 2026-12-17 A1：换台后必须把 s_prefillDone 归位。
            //   否则新会话第一轮就沿用旧会话的「已完成」状态 →
            //   新会话 PCM 还是 0 时就进入高/低水位判定 → 低水位永远不满足 →
            //   解码被卡住 → 新会话起播即无声。
            //   用会话代次 g_decGen 判定换台（换台必然递增代次）。
            static uint32_t s_prefillGen = 0xFFFFFFFFUL;
            if (g_decGen != s_prefillGen) {
                s_prefillGen = g_decGen;
                s_prefillDone = false;
                s_decThrottled = false;
            }
            xSemaphoreTake(g_fifoLock, portMAX_DELAY);
            size_t pcmNow = g_pcmRing.available();
            xSemaphoreGive(g_fifoLock);
            // ★★★ 2026-12-14 预填充阶段禁用节流 ★★★
            //   PCM 还没到预填充门限时，【不节流】，让解码持续填。
            //   写到预填充门限后，恢复正常节流（高水位 / 低水位）。
            //
            // ★★★ 2026-12-17 A1 修正：预填充豁免【只在启动阶段生效】★★★
            //   【原 bug】`pcmNow < RADIO_PREFILL_MIN` 这一分支优先级最高，
            //   且在水位低于 88200 时【强制解锁】→ 于是 else 分支的
            //   LOW_WATER 判断永远走不到（进入 else 时必然 pcmNow ≥ 88200）。
            //   结果：解锁点被硬锁在 1 秒，无论 LOW_WATER 设多大都无效。
            //   【修法】用 s_prefillDone 标志：只有「本次会话还没到预填充门限」
            //   时才豁免节流；一旦越过门限，就完全交给高/低水位控制。
            //   这样 LOW_WATER(240000 = 2.7 秒) 才真正生效。
            if (!s_prefillDone) {
                if (pcmNow >= RADIO_PREFILL_MIN) {
                    s_prefillDone = true;    // 越过预填充门限 → 交回水位控制
                } else {
                    s_decThrottled = false;  // 预填充阶段：持续解码
                }
            } else if (!s_decThrottled) {
                if (pcmNow > RADIO_PCM_HIGH_WATER) s_decThrottled = true;
            } else {
                if (pcmNow < RADIO_PCM_LOW_WATER) s_decThrottled = false;
            }
            if (s_decThrottled) {
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;          // 本轮不取窗口数据、不解码
            }
        }

        // --- 阶段 1：取一段连续数据（持锁拷贝到本地副本，之后解锁再解码） ---
        // ★★★ 2026-12-13 修正：不再「尾部保留 4KB」 ★★★
        //   旧写法 feed = avail - RADIO_MP3_HOLD_BYTES(=4096)：
        //   实机窗口水位恒定 4215 → 每轮只喂 119 字节，
        //   而一帧是 192 字节 → 永远凑不齐 → 每轮都判「数据不足」
        //   → 一个字节也消费不掉 → 缓冲恒为 0、解码产出恒为 0。
        //   新写法：整段喂进去（最多 FEED_MAX），只消费「已确认解完」的字节。
        // ★★★ 2026-12-14：记下【本批数据所属的会话代次】★★★
        //   ★ 必须在 copyOut 【之前】取！
        //   原因：本批字节是在 copyOut 那一刻才从窗口里取出来的，
        //   它属于「copyOut 之前那一刻」的会话。
        //   若在 copyOut 之后才记代次，切台恰好发生在两者之间时，
        //   g_decBatchGen 会取到【新】代次 → 本批（旧会话）的 PCM
        //   就能通过 radioEmitPcm 的检查 → 旧音频泄漏进新会话 → 串台。
        //   在 copyOut 之前取 → 本批恒为旧代次 → 切台时被丢弃 ✓
        //   ★ 稳定态下代次不变 → PCM 照常产出 → 对 AAC 台零影响。
        g_decBatchGen = g_decGen;

        xSemaphoreTake(g_fifoLock, portMAX_DELAY);
        size_t avail = g_mp3Win.size();
        size_t feed = 0;
        if (avail >= RADIO_MP3_MIN_AVAIL) {
            feed = avail > RADIO_MP3_FEED_MAX ? RADIO_MP3_FEED_MAX : avail;
            // ★ 窗口已改为真环形 → 用 copyOut 分段拷贝到本地副本
            //   （语义与旧 memcpy(dst, data(), feed) 完全一致）
            feed = g_mp3Win.copyOut(s_mp3Copy, feed);
        }
        xSemaphoreGive(g_fifoLock);

        if (feed < RADIO_MP3_MIN_AVAIL) { vTaskDelay(pdMS_TO_TICKS(5)); continue; }

        // ★★★ 2026-12-14「切台爆音」根治：拷贝后校验代次 ★★★
        //   上面 copyOut 出来的这批字节，可能来自【上一台】（切台发生在
        //   copyOut 之后、aacFeed 之前）。
        //   把旧台的 AAC 帧喂给新会话的解码器 → 上一台的比特 reservoir
        //   与新台的数据混在一起 → 输出「咔咔咔」爆音，完全没有音乐。
        //   代次一变就丢弃这批字节（它们本来也是作废会话的）。
        if (g_decGen != decGenSeen) {
            g_staleFeed++;
            continue;      // 不喂、不消费，等下一轮取新会话的数据
        }

        // ============================================================
        // ★★★ 2026-12-13 新增：运行时编码嗅探（治「无声」根因）★★★
        // ============================================================
        // 【为什么放在这里、且必须在 AAC 分支之前】
        //   旧代码按 URL/台单猜编码，猜错就整条解码路径走错：
        //     蜻蜓 MP3 直链含 "/live/" → 被猜成 AAC-TS → MP3 字节喂给
        //     AAC 解封装器 → 一帧都解不出 → PCM 恒为 0 → 彻底无声。
        //   而且 AAC 分支直接 continue，MP3 的解码诊断【根本不会执行】，
        //   所以日志里一条解码诊断都没有 → 排查时完全瞎了。
        //
        // 【新做法】
        //   拿到第一批真实字节后，用 radioSniffCodec() 按【内容】判定格式，
        //   与猜测不一致就纠正并打印醒目日志。嗅探一次即锁定，后续不再改
        //   （避免中途误判导致解码器状态错乱）。
        if (!g_codecLocked) {
            int sniffed = radioSniffCodec(s_mp3Copy, feed);
            if (sniffed >= 0) {
                uint8_t old = g_codec;
                g_codec = (uint8_t)sniffed;
                g_codecLocked = true;
                if (old != g_codec) {
                    Serial.printf("[radio] ★ 编码嗅探纠正：原判 %s → 实测 %s"
                                  "（URL/台单不可靠，按字节内容为准）\n",
                                  radioCodecName(old), radioCodecName(g_codec));
                    // ★ 格式变了 → 解码器内部状态（TS PID / ADTS 缓冲 /
                    //   比特 reservoir）必须清零，否则新格式一帧都解不出来。
                    if (g_codec) { aacInit(); aacReset(); }
                } else {
                    Serial.printf("[radio] 编码嗅探确认：%s\n", radioCodecName(g_codec));
                    if (g_codec) aacInit();   // AAC 分支需要先预热解码器
                }
            }
        }

        // ============================================================
        // ★ AAC 分支（非蜻蜓台：图中手机 APP 可播的那些音乐台）★
        // ============================================================
        if (g_codec == 1 || g_codec == 2) {
            int fed = aacFeed(s_mp3Copy, feed, g_codec, aacPcmCallback, NULL);
            if (fed > 0) {
                xSemaphoreTake(g_fifoLock, portMAX_DELAY);
                g_mp3Win.skip((size_t)fed);
                xSemaphoreGive(g_fifoLock);
                // ★★★ 2026-12-13「颤抖」修复：解码后【主动让出时间片】★★★
                // 【为什么必须让】
                //   实测：岷江台（AAC/TS）播放时，decode 任务解完一轮就
                //   立即 continue 回到 for(;;) 顶部，全程【不让出 CPU】。
                //   core1 上 decode 与 write 同为优先级 6 → decode 霸占时间片
                //   → write 喂不饱 DMA（实测供给 37kHz < 需求 48kHz）
                //   → DAC 断粮 → 听感颤抖；
                //   → loopTask(prio1) 更是被挤到 9.7 秒才跑一轮 → 按键失灵。
                //   让出 1ms 后：write(prio7) 能及时喂 DMA，loopTask 也能插进来。
                // 【代价】解码吞吐略降（每轮多 1ms），但实时只需 23.4 帧/秒，
                //   远未触及上限，实测每轮解 30+ 帧，1ms 让出完全够。
                vTaskDelay(1);
            } else {
                vTaskDelay(pdMS_TO_TICKS(3));
            }
            continue;
        }

        // --- 阶段 2：解码（不持锁） ---
        //
        // ★★★ 2026-12-13 重写：从「每轮重新找帧」改成「同步点 + 链式推进」★★★
        //
        // 【为什么不能每轮都重新找帧】
        //   旧循环每轮都从 off=0 调用 radioFindFrame()，靠它扫描找帧。
        //   但扫描的前提是「能看到下一帧头」，而每次扫描都从缓冲开头开始 →
        //   开头的垃圾字节要反复扫描（O(n) 每次），且一旦中途判定「数据不足」
        //   就整轮放弃 → 消费不掉任何字节。
        //
        // 【新循环】
        //   ① 先用 radioFindSync() 找一个【可自证】的帧起点（只在开头找一次）。
        //   ② 之后【链式推进】：下一帧位置 = 当前位置 + 当前帧长度。
        //      每一帧都重新验证「本帧头合法 + 下一帧头一致」，
        //      不一致 → 说明字节流被插入了别的数据（多连接混灌）或断了
        //      → 立刻回到 ① 重新同步。
        //   ③ 每一帧都【恰好一帧】喂给 minimp3：
        //        mp3_bytes == frame_size 时 minimp3 的快速路径短路，
        //        不会 memset(dec) → bit reservoir 保住 → 解出音乐而非白噪音。
        //        （注意：minimp3 的快路径还要求 dec->header 与当前帧头一致，
        //          也就是「上一帧的帧头」必须存在 —— 链式推进天然满足。）
        size_t off = 0;
        int frames = 0;
        int64_t decT0 = esp_timer_get_time();   // 统计解码耗时（定位解码是否成为瓶颈）

        // --- ① 找同步点 ---
        size_t syncPos = 0;
        int    syncLen = 0;
        int    fr = radioFindSync(s_mp3Copy, feed, syncPos, syncLen);
        // ★★★ 2026-12-13 诊断：定位「一帧都解不出」的卡点 ★★★
        //   每 2 秒打印一次：喂进去多少、窗口里有多少、同步点在哪、
        //   解出几帧、失败几帧、重同步几次。
        //   （这段诊断不受 g_outEnabled 门控 —— write 任务的诊断被门控挡住，
        //     正是它让我们看不到「解码其实一次都没跑起来」这个事实。）
        {
            static uint32_t lastDecDbg = 0;
            uint32_t nowDbg = millis();
            if (nowDbg - lastDecDbg >= 2000) {
                lastDecDbg = nowDbg;
                Serial.printf("[radio][解码诊断] 窗口 %u 字节 | 喂入 %u | 同步=%d 位置=%u 帧长=%d"
                              " | 解出 %d 帧 | 解码失败 %u | 重同步 %u | 采样率 %u Hz(已确认=%d)\n",
                              (unsigned)avail, (unsigned)feed, fr, (unsigned)syncPos, syncLen,
                              frames, (unsigned)g_decFail, (unsigned)g_resyncs,
                              (unsigned)g_hz, g_hzVerified ? 1 : 0);
                // 把喂入数据的前 32 字节打出来，肉眼确认是不是 MP3 帧头
                if (feed >= 8) {
                    Serial.printf("[radio][解码诊断] 头 16 字节: %02x %02x %02x %02x "
                                  "%02x %02x %02x %02x  %02x %02x %02x %02x "
                                  "%02x %02x %02x %02x\n",
                                  s_mp3Copy[0], s_mp3Copy[1], s_mp3Copy[2], s_mp3Copy[3],
                                  s_mp3Copy[4], s_mp3Copy[5], s_mp3Copy[6], s_mp3Copy[7],
                                  s_mp3Copy[8], s_mp3Copy[9], s_mp3Copy[10], s_mp3Copy[11],
                                  s_mp3Copy[12], s_mp3Copy[13], s_mp3Copy[14], s_mp3Copy[15]);
                }
            }
        }
        if (fr == 0) {
            // 数据不足 → 什么都不消费，等下一轮补齐
            vTaskDelay(pdMS_TO_TICKS(3));
            continue;
        }
        if (fr < 0) {
            // 整段都是垃圾 → 丢掉，重新同步
            g_resyncs++;
            xSemaphoreTake(g_fifoLock, portMAX_DELAY);
            g_mp3Win.skip(feed);
            xSemaphoreGive(g_fifoLock);
            vTaskDelay(pdMS_TO_TICKS(3));
            continue;
        }
        if (syncPos > 0) g_resyncs++;          // 帧头之前有垃圾字节（仅诊断用）
        // 注意：不再用 syncPos 作为起点 —— 真正的起帧交给 minimp3 自己判断。

        // --- ② 整块喂给 minimp3，让它自己找帧、自己推进 ---
        //
        // ★★★ 2026-12-13 根因修复：不能「每帧只喂一帧」★★★
        //
        // 【旧做法（错）】自己算帧长、自己切帧，然后每次只把「恰好一帧」
        //   （209 字节）喂给 mp3dec_decode_frame()。
        //
        // 【为什么必然失败】minimp3 的 mp3d_match_frame() 要在缓冲区里
        //   【看到后续帧头】才能确认当前帧是真的：
        //       i += hdr_frame_bytes(hdr + i, frame_bytes) + hdr_padding(hdr + i);
        //       if (i + HDR_SIZE > mp3_bytes) return nmatch > 0;   // ← 看不到下一帧头 → 失败
        //   只喂一帧时，i 一步就走到缓冲区末尾 → nmatch 还是 0 → 返回 0
        //   → 候选帧被否 → 一帧都解不出来。
        //   实机日志铁证：「解出 0 帧 / 解码失败 25 次 / 重同步 136 次」，
        //   听感就是「断断续续的噪声」——那不是网络问题，是喂法错了。
        //
        // 【正确做法】（与 ffmpeg / minimp3 官方示例一致）：
        //   把【连续一大段】交给 mp3dec_decode_frame()，让它自己定位帧、
        //   自己校验、自己算帧长（它对 padding/帧长比自己算更可靠），
        //   然后用返回的 info.frame_bytes 前进。
        //   它返回 0 时 info.frame_bytes 仍然是「已消耗/可跳过的字节数」，
        //   照着前进就能跳过垃圾；只有 frame_bytes==0 才说明数据还不够，
        //   等下一轮补齐即可。
        while (off + 4 <= feed) {
            mp3dec_frame_info_t info;
            memset(&info, 0, sizeof(info));
            // ★ 整块喂（不是一帧）：这是本次修复的核心
            int samples = mp3dec_decode_frame(&g_dec, s_mp3Copy + off,
                                              (int)(feed - off), s_pcmFrame, &info);
            int used = info.frame_bytes;

            if (samples > 0) {
                if (used <= 0) used = 1;          // 兜底：绝不能原地打转
                off += (size_t)used;
                radioEmitPcm(s_pcmFrame, samples, info.channels, info.hz,
                             info.bitrate_kbps, info.layer);
                frames++;
                if (g_state == RADIO_BUFFERING || g_state == RADIO_CONNECTING) {
                    setState(RADIO_PLAYING);
                }
            } else if (used > 0) {
                // 解不出音频，但 minimp3 明确告诉了我们「跳过了多少字节」
                //   → 说明这里是垃圾/别的格式的数据 → 跳过去继续找
                off += (size_t)used;
                g_resyncs++;
                g_decFail++;
            } else {
                // frame_bytes == 0：剩下的数据还凑不出一整帧
                //   → 不消费，等下一轮补齐（网络在持续供流，很快就会够）
                //   但若窗口已经很大还解不出，说明整段都不是 MP3 →
                //   丢掉一部分，避免窗口无限膨胀把任务拖死。
                if (feed >= 8192) {
                    g_resyncs++;
                    g_decFail++;
                    off += feed / 4;
                } else {
                    g_decFail++;
                    break;
                }
            }

            if (frames >= RADIO_DEC_BATCH) break;       // 控制单轮持锁时长
        }
        if (frames) {
            g_decUs += (uint32_t)(esp_timer_get_time() - decT0);
            g_decTimerFrames += (uint32_t)frames;
        }

        // --- 阶段 3：消费掉已处理的字节 ---
        if (off) {
            xSemaphoreTake(g_fifoLock, portMAX_DELAY);
            g_mp3Win.skip(off);
            xSemaphoreGive(g_fifoLock);
        }
        if (frames == 0) vTaskDelay(pdMS_TO_TICKS(2));
    }

    // ★★★ 兜底：任务函数绝不能返回（同 radioWriteTask 的说明）★★★
    Serial.println("[radio] !! radioDecodeTask 意外退出，进入兜底死循环");
    for (;;) { vTaskDelay(pdMS_TO_TICKS(100)); }
}

// ---------------------------------------------------------------- 输出任务
// 职责：从 PCM 环形缓冲取数据 → i2s_write → 功放。
// 采样率不在这里改：v2 里采样率由解码任务在首帧前定死，这里只负责搬运。
static void radioWriteTask(void *arg) {
    uint32_t lastDiag = 0, lastI2s = 0, lastProd = 0;
    uint32_t lastBytesSeen = 0;   // 上一次诊断时的累计拉流字节（用于判断「上游仍在送数据」）
    // ★ 2026-12-17 断流快速切台：连续静音起始时刻（0 = 当前不在静音）。
    //   n==0 分支累加时长，n>0 分支清零 —— 两条路径共用这一个变量。
    uint32_t s_silentSince = 0;
    for (;;) {
        if (!g_run && !g_dlSim) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }

        // 【噪音修复·输出门控】采样率还没定死（或已作废）时，禁止碰 I2S。
        // 原因：write 任务优先级 6、decode 任务优先级 4，且两者同在 core 1。
        // write 任务一旦持锁做 i2s_write(portMAX_DELAY)，decode 任务发起的
        // 采样率校正会被彻底饿死 → 300ms 必然超时 → 时钟与数据不匹配 → 噪音。
        if (!g_outEnabled) {
            // ★ 2026-12-13：门控期间【也要打诊断】。
            //   之前这里直接 continue，导致「PCM 恒为 0」时看不到任何
            //   解码/缓冲指标 → 排查时完全没有信息可用。
            //   现在门控期间也每 2 秒打印一次关键指标。
            static uint32_t lastGateDbg = 0;
            uint32_t nowG = millis();
            if (nowG - lastGateDbg >= 2000) {
                lastGateDbg = nowG;
                Serial.printf("[radio][输出门控] 等待采样率确认 | MP3窗口 %u 字节"
                              " | PCM %u 字节 | 解出 %u 帧 | 失败 %u | 重同步 %u\n",
                              (unsigned)g_mp3Win.size(), (unsigned)g_pcmRing.available(),
                              (unsigned)g_framesDecoded, (unsigned)g_decFail,
                              (unsigned)g_resyncs);
            }
            vTaskDelay(pdMS_TO_TICKS(5)); continue;
        }

        // 输出预填充门限：起播后先攒够 ~125ms 的 PCM 再开声。
        // 直接开声的话，解码还没产出第一批数据，I2S 只能吃静音/欠载 → 起播一顿一顿。
        if (g_pcmRing.available() < RADIO_PREFILL_MIN &&
            (int32_t)(millis() - g_startMs) < RADIO_PREFILL_TIMEOUT_MS) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }

        // 栈余量 / 堆余量监控：用于定位「随机重启」（栈溢出 → panic → 重启）
        {
            uint32_t now = millis();
            if (now - lastDiag >= 5000) {
                uint32_t dt = now - lastDiag;
                uint32_t dI2s = g_i2sWritten - lastI2s;
                lastI2s = g_i2sWritten;
                uint32_t dProd = g_pcmProduced - lastProd;
                lastProd = g_pcmProduced;
                // 实测有效播放采样率 = I2S 实际写出字节 / Δt / (声道×2)
                // ★ 输出永远是【立体声 16bit】= 每帧 4 字节，与 MP3 原始声道数无关。
                //   旧代码用 g_ch（MP3 原始声道）做分母，单声道源时算出的 realHz 会大一倍，
                //   掩盖真实速率。
                uint32_t realHz = 0;
                if (dt) realHz = dI2s * 1000 / dt / 4;
                uint32_t prodHz = 0;
                // ★ 分母必须用【实际写进 PCM 环的声道数】(g_outCh)，
                //   不是 MP3 原始声道数 (g_ch)。
                //   解码侧已降混成单声道（g_outCh==1），用 g_ch(2) 会算出
                //   「产出速率只有真实值一半」→ 误判成带宽不足。
                if (dt && g_outCh) prodHz = dProd * 1000 / dt / (uint32_t)(g_outCh * 2);
                lastDiag = now;
                Serial.printf("[radio]   欠载 %u 静音块 %u I2S超时 %u 环内PCM=%u\n",
                              (unsigned)g_underruns, (unsigned)g_silWrites,
                              (unsigned)g_i2sTimeout,
                              (unsigned)g_pcmRing.available());
                Serial.printf("[radio] 栈余量 fetch=%u dec=%u out=%u 字节 | 堆余 %u | "
                              "MP3=%u PCM=%u 字节 | 解帧 %u（每帧 %u 字节）\n"
                              "[radio]   有效速率：解码产出 %u Hz vs I2S 实写 %u Hz "
                              "(设定 %u / 硬件实际 %u / 数据 %u) 失配=%d\n",
                              (unsigned)uxTaskGetStackHighWaterMark(s_taskFetch),
                              (unsigned)uxTaskGetStackHighWaterMark(s_taskDecode),
                              (unsigned)uxTaskGetStackHighWaterMark(s_taskWrite),
                              (unsigned)esp_get_free_heap_size(),
                              (unsigned)g_mp3Win.size(), (unsigned)g_pcmRing.available(),
                              (unsigned)g_framesDecoded,
                              (unsigned)(g_framesDecoded ? g_pcmProduced / g_framesDecoded : 0),
                              (unsigned)prodHz, (unsigned)realHz,
                              (unsigned)g_appliedHz, (unsigned)g_i2sRealHz, (unsigned)g_hz,
                              g_hzMismatch ? 1 : 0);
                if (g_decTimerFrames) {
                    Serial.printf("[radio]   解码耗时 %u us/帧（实时需要 %u 帧/秒）\n",
                                  (unsigned)(g_decUs / g_decTimerFrames),
                                  (unsigned)(g_hz ? g_hz / 1152 : 0));
                    g_decUs = 0; g_decTimerFrames = 0;
                }

                // 【★ 治「彻底无声、只能重新打开」的核心机制】
                //
                // 【★ 2026-12-12 重构：重连判定统一到「拉流侧测速」】
                //
                // 原来这里也有一套重连逻辑（PCM 空 + 上游有数据 → 主动重连）。
                // 现在【去掉】，原因有二：
                //   ① 与拉流侧的测速换连接【重复且打架】：
                //      write 侧每 5 秒判一次、fetch 侧每 1 秒判一次，
                //      两边各自 g_gen++ 作废会话 → 会话被反复打断，
                //      结果是「一直在重连、一直抽不到高速档」。
                //   ② write 侧判据不精确：它只能看到「PCM 空 + 有数据」，
                //      分不清是「上游慢」还是「解码器卡住」。
                //      拉流侧直接测速率，能准确区分。
                // 现在这里只做统计与提示，不触发重连。
                {
                    uint32_t pcmNow = g_pcmRing.available();
                    bool starved = (pcmNow < 2048) && (g_underruns > 0);
                    bool throttling = starved && (g_bytesIn > lastBytesSeen);
                    if (throttling) {
                        Serial.printf("[radio] .. 带宽不足（PCM=%u 字节 欠载=%u 拉流仍有数据）"
                                      "，等待拉流侧测速换连接\n",
                                      (unsigned)pcmNow, (unsigned)g_underruns);
                    }
                    lastBytesSeen = g_bytesIn;  // 供下一轮比较「上游是否仍在送数据」
                }
            }
        }

        size_t n = 0;
        xSemaphoreTake(g_fifoLock, portMAX_DELAY);
        n = g_pcmRing.read(s_outBuf, sizeof(s_outBuf));
        // ★★★ 2026-12-13：读出的字节数必须【是偶数】= 完整样本 ★★★
        //   PCM 是 int16 样本。若 n 是奇数，s_outBuf 末尾就是半个样本，
        //   下面按 int16 解释时会把最后一个样本与下一个块的首样本拼在一起
        //   → 波形错位 → 听感颤抖。
        //   正常情况下写入的 bytes 恒为偶数（samples×ch×2），这里做防御。
        if (n & 1) {
            // 多读了一个字节 → 退回 1 字节，保持样本对齐
            g_pcmRing.skip(1);
            n--;
        }
        g_pcmTaken += (uint32_t)n;
        xSemaphoreGive(g_fifoLock);

        if (n == 0) {
            // 顺带打印音频幅度统计（每 2 秒一次）
            uint32_t now = millis();
            if (now - g_statTick >= 2000) {
                g_statTick = now;
                if (g_pcmCnt) {
                    uint32_t rms = (uint32_t)sqrt((double)g_pcmSqAcc / (double)g_pcmCnt);
                    if (rms < g_rmsMin) g_rmsMin = rms;
                    if (rms > g_rmsMax) g_rmsMax = rms;
                    uint32_t zcHz = g_hz ? (uint32_t)((uint64_t)g_pcmZc * g_hz / g_pcmCnt) : 0;
                    Serial.printf("[radio] PCM: rms=%u peak=%u 过零=%u Hz%s (2s 窗 min=%u max=%u) "
                                  "解码 %u 帧 / 失败 %u 帧 / 重同步 %u 次 RSSI=%d\n",
                                  (unsigned)rms, (unsigned)g_pcmPeak,
                                  (unsigned)zcHz,
                                  zcHz && zcHz > g_hz / 2 ? "【像白噪声】" : "",
                                  (unsigned)(g_rmsMin == 0xFFFFFFFF ? 0 : g_rmsMin),
                                  (unsigned)g_rmsMax,
                                  (unsigned)g_decOk, (unsigned)g_decFail, (unsigned)g_resyncs,
                                  g_rssi);
                }
                g_pcmSqAcc = 0; g_pcmCnt = 0; g_pcmPeak = 0; g_pcmZc = 0;
                g_rmsMin = 0xFFFFFFFF; g_rmsMax = 0;
            }
            // 欠载补静音：缓冲空时写一段零数据，让 I2S 时钟连续跑。
            // 否则 DMA 断供 → 缓冲欠载 → 再恢复时是「一顿一顿」的咔哒声，
            // 而补静音只是短暂无声，听感好得多。
            //
            // ★★★ 2026-12-17 断流后快速切台：连续静音计时 ★★★
            //   n == 0 表示这一轮【没从 PCM 环里读到任何数据】= 用户正在听静音。
            //   连续静音超过 RADIO_FASTFAIL_MS(3.5 秒) → 判定断流 → 置位请求切台。
            //   标志由 fetch 任务消费（那里做 radioStop/radioPlay 才安全）。
            //   ★ s_silentSince 是【写任务级】变量，两条分支共用同一个：
            //     n==0 分支累加时长，n>0 分支清零。
            {
                uint32_t nowMs = millis();
                if (s_silentSince == 0) {
                    s_silentSince = nowMs;         // 本轮开始静音
                } else {
                    uint32_t silentMs = nowMs - s_silentSince;
                    g_fastFailMs = silentMs;
                    if (silentMs >= RADIO_FASTFAIL_MS && !g_fastFailReq) {
                        g_fastFailReq = 1;
                        Serial.printf("[radio] ★ 连续静音 %u ms（>= %u ms）→ 请求快速切台\n",
                                      (unsigned)silentMs, (unsigned)RADIO_FASTFAIL_MS);
                    }
                }
            }
            //
            // 【尖锐噪音的修法】不要「音乐 → 全零」硬切：
            // 幅度突变的那一下就是刺耳噪音。先用 32 帧斜坡把上一次的尾巴淡出到 0，
            // 再接纯静音；恢复播放时再用 32 帧斜坡淡入。
            if (g_run && g_connected) {
                if (xSemaphoreTake(xI2SMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                    size_t written = 0;
                    // 淡出块：上一次的尾 32 帧 × 递减系数
                    // 【崩溃修复】用静态缓冲而非栈上数组：write 任务栈紧张，
                    //   栈上再分配 128 字节会加剧溢出风险。
                    if (s_fadeLevel > 0) {
                        static int16_t fade[64];   // 只在 write 任务用，静态安全
                        for (int i = 0; i < 32; i++) {
                            int32_t k = (32 - i) * (int32_t)s_fadeLevel / 32;
                            fade[i * 2]     = (int16_t)(((int32_t)s_fadeTail[i * 2] * k) / 32);
                            fade[i * 2 + 1] = (int16_t)(((int32_t)s_fadeTail[i * 2 + 1] * k) / 32);
                        }
                        i2s_write(I2S_NUM_0, (const uint8_t *)fade, sizeof(fade), &written,
                                  pdMS_TO_TICKS(1000));
                        s_fadeLevel = 0;
                        g_i2sWritten += (uint32_t)written;
                    }
                    // 有限超时：不要用 portMAX_DELAY 长时间霸占 I2S 互斥量
                    // （库里的 TF 卡播放/录音也要这把锁）。
                    i2s_write(I2S_NUM_0, s_silenceBuf, sizeof(s_silenceBuf), &written,
                              pdMS_TO_TICKS(1000));
                    xSemaphoreGive(xI2SMutex);
                    g_silWrites++;
                    g_underruns++;
                }
            } else {
                vTaskDelay(pdMS_TO_TICKS(2));
            }
            continue;
        }

        // ============================================================
        // ★ 单声道 → 立体声帧（对齐参考项目 k10_audio_codec.cc）★
        // ============================================================
        // 解码侧已降混成单声道（g_outCh==1），而 I2S 配的是
        // I2S_CHANNEL_FMT_RIGHT_LEFT（双声道交错），所以这里把每个单声道样本
        // 复制成 L==R 两个槽位。
        //
        // 参照项目 k10_audio_codec.cc::Write 的做法：
        //     buffer[i*2] = buffer[i*2+1] = sample;   // 单声道复制成双槽
        // 完全一致。
        //
        // 【为什么不能直接把单声道字节丢给 I2S】
        //   那样 L 声道会拿到第 1、3、5…个样本、R 声道拿到第 2、4、6…个样本，
        //   变成「左右错位」的双声道 → 听感是相位抵消的闷响 + 高速嘶声。
        int16_t *src = (int16_t *)s_outBuf;
        int16_t *dst = s_stereoBuf;
        size_t nSamples = n / sizeof(int16_t);       // 单声道样本数
        size_t nFrames  = nSamples;                  // 输出立体声帧数
        if (nFrames > (sizeof(s_stereoBuf) / sizeof(int16_t)) / 2) {
            nFrames = (sizeof(s_stereoBuf) / sizeof(int16_t)) / 2;
            nSamples = nFrames;
        }
        for (size_t i = 0; i < nFrames; i++) {
            int16_t v = src[i];
            dst[i * 2]     = v;
            dst[i * 2 + 1] = v;
        }

        // 软件音量：K10 板没有数字音量控制（只有功放开关 eAmp_Gain），
        // 要降音量只能对 PCM 做整数缩放。默认 50%（用户要求，避免刺耳噪音）。
        {
            uint8_t vol = g_volume;
            // ★ 2026-12-15 修「双击 B 音量调到 0 反而更响」：
            //   旧条件 `vol != 100 && vol > 0` 在 vol==0 时【不缩放】，
            //   等于输出 100% 音量 → 调到 0 反而最大声。
            //   现在只要不是 100% 就按比例缩放，0% 即完全静音。
            if (vol != 100) {
                for (size_t i = 0; i < nFrames * 2; i++) {
                    dst[i] = (int16_t)(((int32_t)dst[i] * (int32_t)vol) / 100);
                }
            }
        }

        // ★ 确定性验证：被请求时打印【缩放后】PCM 峰值。
        //   音量 0% 时该值必须为 0（即输出全零 → 真静音）；
        //   若非 0，说明缩放条件又写错了。
        if (s_volDiagPending) {
            s_volDiagPending = false;
            int32_t peak = 0;
            for (size_t i = 0; i < nFrames * 2; i++) {
                int32_t a = dst[i];
                if (a < 0) a = -a;
                if (a > peak) peak = a;
            }
            Serial.printf("[pcm] vol=%u%% 缩放后峰值=%ld 帧数=%u\n",
                          (unsigned)g_volume, (long)peak, (unsigned)nFrames);
        }

        // 恢复播放时的淡入：刚欠载完直接灌满音量会有「啪」的一声，
        // 用前 32 帧线性斜坡升起来。
        if (s_fadeLevel < 32) {
            for (size_t i = 0; i < 32 && i < nFrames; i++) {
                int32_t k = (int32_t)((i + 1) * 32 / 32);
                dst[i * 2]     = (int16_t)(((int32_t)dst[i * 2]     * k) / 32);
                dst[i * 2 + 1] = (int16_t)(((int32_t)dst[i * 2 + 1] * k) / 32);
            }
            s_fadeLevel = 32;
        }
        // 记下这次写出的最后 32 帧，欠载时用它做淡出
        if (nFrames >= 32) memcpy(s_fadeTail, dst + (nFrames - 32) * 2, 32 * 2 * sizeof(int16_t));

        // ============================================================
        // ★ 2026-12-14 波形采集：旁路读取真实 PCM（不改 dst 一个字节）
        // ============================================================
        // 采样点选在【软件音量缩放 + 淡入淡出】之后 → 与耳朵听到的完全一致。
        // 只读 dst[i*2]（L 槽，L==R），写入环形缓冲供 UI 侧画示波器。
        {
            uint32_t wr = s_waveWr;
            for (size_t i = 0; i < nFrames; i++) {
                s_waveRing[wr & 4095] = dst[i * 2];   // L 槽
                wr++;
            }
            s_waveWr = wr;
            uint32_t f = s_waveFilled + (uint32_t)nFrames;
            s_waveFilled = f > 4096 ? 4096 : f;
        }

        size_t outBytes = nFrames * 2 * sizeof(int16_t);

        // ★ 2026-12-17 断流快速切台：读到真实数据 → 清零连续静音计时器。
        //   （s_silentSince 是写任务级变量，n==0 分支累加，这里清零，两者共用同一个）
        //   nFrames > 0 才算「有声音在播」；转换后帧数仍 > 0 即视为恢复。
        if (nFrames > 0) {
            s_silentSince = 0;
            g_fastFailMs = 0;
        }

        if (xSemaphoreTake(xI2SMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            size_t written = 0;
            // ============================================================
            // ★★★ 2026-12-13 颤抖诊断：写出节奏测量 ★★★
            // ============================================================
            // 【要回答的问题】DAC（硬件 48kHz）是否被断粮？
            //
            // ★★★ 2026-12-13 关键修正：区分【空闲】与【周期】★★★ ★★★
            //   旧版把「上次写完 → 本次开始写」的空闲时间叫"间隔"，
            //   期望值写成 42.7ms —— 这是【概念错误】：
            //     一次 i2s_write(8192B) 会【阻塞】约 42.7ms（等 DMA 消化），
            //     这段阻塞本身就是"正确的"节奏。
            //   真正的循环周期 = 空闲 + 阻塞，必须 ≈ 42.7ms。
            //     若周期 > 42.7ms → 每次循环写了 42.7ms 的音频却花了更多时间
            //                 → 播放被【降速】→ 听感就是颤抖/变调。
            //   举例（实测坏值）：空闲 33ms + 阻塞 33ms = 周期 66ms
            //     → 实际速率 = 42.7/66 = 64.7% → 48000×0.647 = 31 kHz
            //     与实测「解码产出 29862 Hz」完全吻合 ✔
            //
            //   所以本诊断必须同时给出【空闲】【阻塞】【周期】三个数。
            {
                uint32_t nowMs = millis();
                uint32_t t0 = esp_timer_get_time();
                i2s_write(I2S_NUM_0, (const uint8_t *)dst, outBytes, &written, pdMS_TO_TICKS(1000));
                uint32_t t1 = esp_timer_get_time();
                uint32_t blockMs = (uint32_t)((t1 - t0) / 1000);
                // idleMs = 本次写【开始】前 - 上次写【结束】后的空闲时间
                uint32_t idleMs = s_i2sLastWriteMs ? (nowMs - s_i2sLastWriteMs) : 0;
                // ★ 关键：s_i2sLastWriteMs 存的是【上次写完】的时刻。
                //   本行的 millis() 在 i2s_write【之后】调用 → 就是写完时刻 ✔
                //   下一轮 nowMs（本次写开始） - 上次写完 = 本轮空闲时间。
                //   （之前误写成 millis() + blockMs，多加了一个阻塞时长
                //     → 空闲算出负数 → 无符号下溢成 4294967295。）
                s_i2sLastWriteMs = millis();
                // 周期 = 空闲 + 阻塞
                uint32_t cycleMs = idleMs + blockMs;
                if (idleMs) {
                    s_i2sGapCount++;
                    s_i2sGapSum += cycleMs;          // 累加【周期】
                    if (cycleMs > s_i2sGapMax) s_i2sGapMax = cycleMs;
                    if (cycleMs > s_i2sGapMax2) { s_i2sGapMax2 = s_i2sGapMax; s_i2sGapMaxTime = nowMs; }
                    if (cycleMs < s_i2sGapMin) s_i2sGapMin = cycleMs;
                    s_i2sIdleSum += idleMs;
                    s_i2sBlockSum += blockMs;
                    if (blockMs > s_i2sBlockMax) s_i2sBlockMax = blockMs;
                    if (idleMs > s_i2sIdleMax) s_i2sIdleMax = idleMs;
                }
            }
            xSemaphoreGive(xI2SMutex);
            g_i2sWritten += (uint32_t)written;
            if (written < outBytes) { g_underruns++; g_i2sTimeout++; }

            // ★★★ 音频包络（真正写进 DAC 的内容）★★★ ★★★
            //   对【写出去的 dst】算 RMS（含音量缩放与淡入淡出后的最终值），
            //   这是 DAC 实际收到的信号 → 周期性凹陷即数据侧有问题。
            {
                uint32_t acc = 0;
                for (size_t i = 0; i < nFrames * 2; i++) {
                    int32_t v = dst[i];
                    acc += (uint32_t)(v * v);
                }
                uint32_t rms = (nFrames > 0)
                    ? (uint32_t)sqrt((double)acc / (double)(nFrames * 2)) : 0;
                s_env[s_envIdx] = rms;
                s_envIdx = (uint8_t)((s_envIdx + 1) % 24);
                if (s_envFilled < 24) s_envFilled++;
            }
        } else {
            g_underruns++;                              // 拿不到 I2S 互斥量（TF 卡正在播音）
        }

        // ★★★ 每 2 秒打印一次诊断：gap 统计 + 24 轮包络 ★★★
        {
            uint32_t now = millis();
            if (now - s_envTick >= 2000) {
                s_envTick = now;
                uint32_t avgGap = s_i2sGapCount ? (s_i2sGapSum / s_i2sGapCount) : 0;
                uint32_t avgBlk = s_i2sGapCount ? (s_i2sBlockSum / s_i2sGapCount) : 0;
                uint32_t avgIdle = s_i2sGapCount ? (s_i2sIdleSum / s_i2sGapCount) : 0;
                // ★ 修正后语义：
                //   周期 = 空闲 + 阻塞，必须 ≈ 42.7ms
                //   空闲 = CPU 侧准备时间（memmove 消除后应 ≈ 0~2ms）
                //   阻塞 = i2s_write 等 DMA（正常应 ≈ 33~42ms）
                Serial.printf("[颤抖诊断] 写出周期: 平均 %u ms | 最小 %u | 最大 %u"
                              " | 次大 %u @%u ms | 期望 42.7 ms"
                              " | 空闲: 平均 %u ms 最大 %u ms"
                              " | 阻塞: 平均 %u ms 最大 %u ms | 次数 %u\n",
                              (unsigned)avgGap,
                              (unsigned)(s_i2sGapMin == 0xFFFFFFFF ? 0 : s_i2sGapMin),
                              (unsigned)s_i2sGapMax,
                              (unsigned)s_i2sGapMax2, (unsigned)s_i2sGapMaxTime,
                              (unsigned)avgIdle, (unsigned)s_i2sIdleMax,
                              (unsigned)avgBlk, (unsigned)s_i2sBlockMax,
                              (unsigned)s_i2sGapCount);
                // 包络：24 个 RMS 连成一条线，肉眼直接看有没有周期性凹陷
                // ★ 2026-12-15：原来这里是 24 次独立 Serial.printf（=24 次 USB 写）。
                //   host 停止读取时每次写阻塞 100ms → 一次诊断最长阻塞 2.7s，
                //   直接饿死本任务（core1 prio7）→ I2S 断粮 → 咔咔卡顿。
                //   改为：先用 snprintf 拼成整串，再写出去（27 次 → 3 次）。
                {
                    char envBuf[24 * 8 + 32];
                    int ep = 0;
                    envBuf[ep++] = '[';
                    for (uint8_t i = 0; i < s_envFilled; i++) {
                        uint8_t k = (uint8_t)((s_envIdx + i) % 24);
                        if (i) envBuf[ep++] = ' ';
                        ep += snprintf(envBuf + ep, sizeof(envBuf) - ep, "%u",
                                       (unsigned)s_env[k]);
                    }
                    envBuf[ep++] = ']';
                    envBuf[ep] = 0;
                    Serial.print("[颤抖诊断] 包络RMS:");
                    Serial.print(envBuf);
                    Serial.println();
                }
                // ★★★ AAC 帧级分布：判定「每帧时长是否恒定」★★★
                //   时长分档：0=42.7ms(正常) 1=21.3ms(半帧) 2=85ms(双帧) 3=其他
                //   若「半帧/双帧/其他」占比高 → 播放速率抖动 → 颤抖。
                Serial.printf("[颤抖诊断] AAC帧: 时长 42.7ms=%u 21.3ms=%u 85ms=%u 其他=%u"
                              " | 样本数 1024=%u 2048=%u 512=%u 960=%u 其他=%u"
                              " | 采样率 24k=%u 48k=%u 44.1k=%u 32k=%u 其他=%u\n",
                              (unsigned)g_aacDurHist[0], (unsigned)g_aacDurHist[1],
                              (unsigned)g_aacDurHist[2], (unsigned)g_aacDurHist[3],
                              (unsigned)g_aacPerChHist[1], (unsigned)g_aacPerChHist[2],
                              (unsigned)g_aacPerChHist[3], (unsigned)g_aacPerChHist[4],
                              (unsigned)g_aacPerChHist[0],
                              (unsigned)g_aacHzHist[1], (unsigned)g_aacHzHist[2],
                              (unsigned)g_aacHzHist[3], (unsigned)g_aacHzHist[4],
                              (unsigned)g_aacHzHist[0]);
                g_aacDurHist[0] = g_aacDurHist[1] = g_aacDurHist[2] = g_aacDurHist[3] = 0;
                g_aacPerChHist[0] = g_aacPerChHist[1] = g_aacPerChHist[2] = 0;
                g_aacPerChHist[3] = g_aacPerChHist[4] = g_aacPerChHist[5] = 0;
                g_aacHzHist[0] = g_aacHzHist[1] = g_aacHzHist[2] = 0;
                g_aacHzHist[3] = g_aacHzHist[4] = g_aacHzHist[5] = 0;
                // 复位统计（保留 max2 作为历史最大）
                s_i2sGapCount = 0; s_i2sGapSum = 0;
                s_i2sGapMin = 0xFFFFFFFF; s_i2sGapMax = 0;
                s_i2sBlockSum = 0; s_i2sBlockMax = 0;
                s_i2sIdleSum = 0; s_i2sIdleMax = 0;
            }
        }
    }

    // ★★★ 兜底：任务函数【绝不能返回】★★★
    // FreeRTOS 里任务函数一旦 return，任务控制块被清理后 CPU 会跳到
    // 一个无效地址 → IllegalInstruction panic（实测 EXCVADDR=0）。
    // 理论上本函数不会走到这里（上面是 for(;;)），但只要有人日后误加一个
    // break/return，就会复现同样的崩溃。用死循环兜死。
    Serial.println("[radio] !! radioWriteTask 意外退出，进入兜底死循环");
    for (;;) { vTaskDelay(pdMS_TO_TICKS(100)); }
}

// ---------------------------------------------------------------- 公共接口
void radioInit() {
    Serial.println("[radio] 初始化：预分配缓冲 + 重装 I2S + 启动三任务");

    if (!g_mp3Win.init(RADIO_MP3_FIFO_BYTES, "MP3窗口")) return;
    if (!g_pcmRing.init(RADIO_PCM_FIFO_BYTES, "PCM")) return;

    s_fetchBuf = radioAllocBuf(RADIO_FETCH_BUF, "拉流缓冲");
    s_mp3Copy  = radioAllocBuf(RADIO_MP3_FEED_MAX, "解码副本");
    if (!s_fetchBuf || !s_mp3Copy) {
        Serial.println("[radio] 工作缓冲分配失败");
        return;
    }

    g_fifoLock = xSemaphoreCreateMutex();
    if (!g_fifoLock) { Serial.println("[radio] 互斥量创建失败"); return; }

    mp3dec_init(&g_dec);
    i2sReinstallRadio();

    xTaskCreatePinnedToCore(radioFetchTask, "radio_fetch", RADIO_FETCH_STACK, nullptr, RADIO_FETCH_PRIO, &s_taskFetch, RADIO_FETCH_CORE);
    xTaskCreatePinnedToCore(radioDecodeTask, "radio_dec",  RADIO_DECODE_STACK, nullptr, RADIO_DECODE_PRIO, &s_taskDecode, RADIO_DECODE_CORE);
    xTaskCreatePinnedToCore(radioWriteTask,  "radio_out",  RADIO_WRITE_STACK,  nullptr, RADIO_WRITE_PRIO,  &s_taskWrite,  RADIO_WRITE_CORE);

    radioMemCheck("初始化后");
    Serial.printf("[radio] 初始化完成：内置台 %d 个\n", RADIO_BUILTIN_COUNT);
}

int radioCount() { return s_orderCount; }

// 软件音量（0~100）。K10 板没有数字音量寄存器，只能对输出 PCM 做整数缩放。
void radioSetVolume(uint8_t pct) {
    if (pct > 100) pct = 100;
    g_volume = pct;
    Serial.printf("[radio] 软件音量设为 %u%%\n", (unsigned)pct);
}
uint8_t radioVolume() { return g_volume; }

// 请求打印下一帧【音量缩放后】的 PCM 峰值。
// 用途：确定性验证「音量 0% → 输出全零（静音）」，不依赖人耳听感。
void radioRequestVolDiag() { s_volDiagPending = true; }

// 主循环里周期调用：刷新 RSSI 缓存。
// radio 的三个任务只读缓存，绝不直接调 WiFi API（见 g_rssi 处的注释）。
void radioTick() {
    static uint32_t last = 0;
    uint32_t now = millis();
    if (now - last < 2000) return;
    last = now;
    // 未连接时不要调 esp_wifi_sta_get_ap_info（STA 配置可能尚未就绪）
    if (WiFi.status() == WL_CONNECTED) g_rssi = (int)WiFi.RSSI();
    else g_rssi = 0;
}

const char *radioName(int i) {
    int src = radioSrcOf(i);
    if (src < 0) return "—";
    if (src < RADIO_BUILTIN_COUNT) return RADIO_BUILTIN[src].name;
    int slot = radioCustomSlot(src);
    return slot < 0 ? "—" : s_customName[slot];
}

// 该逻辑位置是否为「用户自建台」（false = 内置台）
bool radioIsCustom(int i) {
    int src = radioSrcOf(i);
    return src >= RADIO_BUILTIN_COUNT;
}

uint16_t radioPresetHz(int i) {
    int src = radioSrcOf(i);
    if (src < 0 || src >= RADIO_BUILTIN_COUNT) return 0;
    return RADIO_BUILTIN[src].hz;
}

uint8_t radioPresetCh(int i) {
    int src = radioSrcOf(i);
    if (src < 0 || src >= RADIO_BUILTIN_COUNT) return 0;
    return RADIO_BUILTIN[src].ch;
}

uint8_t radioPresetLayer(int i) {
    int src = radioSrcOf(i);
    if (src < 0 || src >= RADIO_BUILTIN_COUNT) return 0;
    return RADIO_BUILTIN[src].layer;
}

bool radioPresetOk(int i) {
    int src = radioSrcOf(i);
    if (src < 0) return true;
    if (src >= RADIO_BUILTIN_COUNT) return true;   // 自定义台无法预知
    return RADIO_BUILTIN[src].ok != 0;
}

const char *radioUrl(int i) {
    static char url[300];
    int src = radioSrcOf(i);
    if (src < 0) { url[0] = 0; return url; }
    if (src < RADIO_BUILTIN_COUNT) {
        // 新台单所有台都自带完整 URL
        strncpy(url, RADIO_BUILTIN[src].url, sizeof(url) - 1);
        url[sizeof(url) - 1] = 0;
    } else {
        int slot = radioCustomSlot(src);
        if (slot < 0) { url[0] = 0; return url; }
        strncpy(url, s_customUrl[slot], sizeof(url) - 1);
        url[sizeof(url) - 1] = 0;
    }
    return url;
}

// ★ 2026-12-15：从 URL 末段文件名解析【音频内容码率】(kbps)
//
// 【为什么需要】
//   状态行第三项显示的是【音频码率】（内容本身的 kbit/s），与右栏的
//   【网络速率】（拉流多快）是两个量。
//   MP3 分支能从 minimp3 的帧头拿到真实码率（info.bitrate_kbps），
//   但 AAC-TS 路径的 radioEmitPcm 调用把码率写死为 0
//   （radio.cpp: radioEmitPcm(aacPcm, samples, info[1], info[0], 0, 0)），
//   而中文台实际都走 AAC-TS → 状态行恒显「0 kbps」。
//   要精确解析 AAC-TS 的真实码率必须改 aac_adapter.c（ADTS 帧头解析），
//   但 AAC 相关代码不动是既定规矩 → 改用【源自己声明的码率】：
//   蜻蜓/清听的地址里本来就写着码率：
//       http://ls-hw.qtfm.cn/live/4915/64k.m3u8   → 64
//       http://live.xmcdn.com/live/2684/64.m3u8    → 64
//   解析不出来（如 CRI 的 hyhq.m3u8）才显示 0。
//
// 【解析规则】取 URL 最后一段文件名开头的数字串：
//   "64k.m3u8" / "64.m3u8" → 64；"hyhq.m3u8" → 0。
//   合理范围限制在 8~320 kbps，避免把 ID 之类的数字误当码率。
static uint16_t radioUrlKbps(const char *url) {
    if (!url || !url[0]) return 0;
    const char *slash = strrchr(url, '/');
    if (!slash) return 0;
    const char *p = slash + 1;
    if (*p < '0' || *p > '9') return 0;          // 末段必须以数字开头
    uint32_t v = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (uint32_t)(*p - '0');
        p++;
        if (v > 1000) return 0;
    }
    if (*p == 'k' || *p == 'K') p++;             // "64k"
    if (*p != '.' && *p != '\0' && *p != '?' && *p != '/') return 0;
    if (v < 8 || v > 320) return 0;             // 合理范围
    return (uint16_t)v;
}

void radioAddCustom(const char *name, const char *url) {
    if (s_customCount >= RADIO_CUSTOM_MAX || !name || !url) return;
    strncpy(s_customName[s_customCount], name, sizeof(s_customName[0]) - 1);
    s_customName[s_customCount][sizeof(s_customName[0]) - 1] = 0;
    strncpy(s_customUrl[s_customCount], url, sizeof(s_customUrl[0]) - 1);
    s_customUrl[s_customCount][sizeof(s_customUrl[0]) - 1] = 0;
    s_customCount++;
}

// ============================================================
// ★★★ 2026-12-17 有序台单：持久化与增删排序 ★★★
// ============================================================

// 恢复默认顺序：内置台按 stations.h 原序，自定义台接在后面。
// ★ 与历史行为完全一致（老固件就是「内置 135 + 自定义 N」）。
static void radioOrderDefault() {
    s_orderCount = 0;
    for (int i = 0; i < RADIO_BUILTIN_COUNT; i++) {
        if (radioIsDeleted(i)) continue;          // ★ 用户删掉的内置台不再复活
        if (s_orderCount < RADIO_ORDER_MAX) s_order[s_orderCount++] = (int16_t)i;
    }
    for (int i = 0; i < s_customCount; i++) {
        if (s_orderCount < RADIO_ORDER_MAX) s_order[s_orderCount++] = (int16_t)(RADIO_BUILTIN_COUNT + i);
    }
}

// 删除掩码 ↔ NVS（key "delmask"）
void radioSaveDelMask() {
    Preferences p;
    p.begin(NVS_NS_RADIO, false);
    p.putBytes(NVS_KEY_DELMASK, s_delMask, RADIO_DELMASK_BYTES);
    p.end();
}
void radioLoadDelMask() {
    Preferences p;
    p.begin(NVS_NS_RADIO, true);
    size_t n = p.getBytesLength(NVS_KEY_DELMASK);
    memset(s_delMask, 0, sizeof(s_delMask));
    if (n >= RADIO_DELMASK_BYTES) {
        uint8_t *tmp = (uint8_t *)heap_caps_malloc(RADIO_DELMASK_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!tmp) tmp = (uint8_t *)malloc(RADIO_DELMASK_BYTES);
        if (tmp) {
            size_t got = p.getBytes(NVS_KEY_DELMASK, tmp, RADIO_DELMASK_BYTES);
            if (got >= RADIO_DELMASK_BYTES) memcpy(s_delMask, tmp, RADIO_DELMASK_BYTES);
            free(tmp);
        }
    }
    p.end();
}

// ★ 被删内置台的原逻辑位置 ↔ NVS（key "delpos"）
//   与 delmask 分开存：delmask 回答"删没删"，delpos 回答"原来在第几格"。
void radioSaveDelPos() {
    Preferences p;
    p.begin(NVS_NS_RADIO, false);
    p.putBytes(NVS_KEY_DELPOS, s_delPos, RADIO_DELPOS_BYTES);
    p.end();
}
void radioLoadDelPos() {
    Preferences p;
    p.begin(NVS_NS_RADIO, true);
    size_t n = p.getBytesLength(NVS_KEY_DELPOS);
    memset(s_delPos, 0, sizeof(s_delPos));
    if (n >= RADIO_DELPOS_BYTES) {
        // 临时缓冲走堆（优先 PSRAM），用完立刻释放 → 不占 .bss
        uint8_t *tmp = (uint8_t *)heap_caps_malloc(RADIO_DELPOS_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!tmp) tmp = (uint8_t *)malloc(RADIO_DELPOS_BYTES);
        if (tmp) {
            size_t got = p.getBytes(NVS_KEY_DELPOS, tmp, RADIO_DELPOS_BYTES);
            if (got >= RADIO_DELPOS_BYTES) memcpy(s_delPos, tmp, RADIO_DELPOS_BYTES);
            free(tmp);
        }
    }
    p.end();
}

// 把源索引 src 追加到顺序表末尾（若已存在则不重复添加）
static bool radioOrderAppendSrc(int src) {
    if (s_orderCount >= RADIO_ORDER_MAX) return false;
    for (uint16_t i = 0; i < s_orderCount; i++) {
        if (s_order[i] == (int16_t)src) return false;
    }
    s_order[s_orderCount++] = (int16_t)src;
    return true;
}

// 自定义台数组 → NVS（key "custom"）
//
// ★ 2026-12-17 内存纪律：持久化缓冲走【堆】，不放 .bss ★
//   原做法是 static uint8_t buf[2+16*128] = 2050 B，两处（存/取）就是 4100 B .bss，
//   直接违反「.bss 增量 < 2KB」的硬约束。
//   改成按【实际长度】临时分配（优先 PSRAM），用完立刻释放 → .bss 增量为 0。
void radioSaveCustom() {
    if (s_customCount <= 0) {
        // 没有自建台 → 把 NVS 里的记录清掉，避免残留旧数据
        Preferences p0;
        p0.begin(NVS_NS_RADIO, false);
        p0.remove(NVS_KEY_CUSTOM);
        p0.end();
        return;
    }
    const size_t itemSize = 32 + 96;
    const size_t need = 2 + (size_t)s_customCount * itemSize;
    uint8_t *buf = (uint8_t *)heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = (uint8_t *)malloc(need);
    if (!buf) { Serial.println("[radio] 保存自建台失败：内存不足"); return; }
    buf[0] = (uint8_t)(s_customCount & 0xFF);
    buf[1] = (uint8_t)((s_customCount >> 8) & 0xFF);
    for (int i = 0; i < s_customCount; i++) {
        uint8_t *dst = buf + 2 + i * itemSize;
        memset(dst, 0, itemSize);
        strncpy((char *)dst, s_customName[i], 31);
        strncpy((char *)dst + 32, s_customUrl[i], 95);
    }
    Preferences p;
    p.begin(NVS_NS_RADIO, false);
    p.putBytes(NVS_KEY_CUSTOM, buf, need);
    p.end();
    free(buf);
    Serial.printf("[radio] 已保存 %d 个自定义台到 NVS\n", s_customCount);
}

// NVS → 自定义台数组（key "custom"）。返回读到的个数。
int radioLoadCustom() {
    Preferences p;
    p.begin(NVS_NS_RADIO, true);
    size_t n = p.getBytesLength(NVS_KEY_CUSTOM);
    s_customCount = 0;
    if (n >= 2) {
        // 按实际长度分配（不放 .bss）
        size_t alloc = (n < 2 + RADIO_CUSTOM_MAX * (32 + 96)) ? n : (2 + RADIO_CUSTOM_MAX * (32 + 96));
        uint8_t *buf = (uint8_t *)heap_caps_malloc(alloc, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!buf) buf = (uint8_t *)malloc(alloc);
        if (!buf) { p.end(); Serial.println("[radio] 读自建台失败：内存不足"); return 0; }
        size_t got = p.getBytes(NVS_KEY_CUSTOM, buf, alloc);
        if (got >= 2) {
            uint16_t cnt = (uint16_t)(buf[0] | (buf[1] << 8));
            if (cnt > RADIO_CUSTOM_MAX) cnt = RADIO_CUSTOM_MAX;
            const size_t itemSize = 32 + 96;
            size_t need = 2 + (size_t)cnt * itemSize;
            if (got >= need) {
                for (uint16_t i = 0; i < cnt; i++) {
                    const uint8_t *src = buf + 2 + i * itemSize;
                    strncpy(s_customName[i], (const char *)src, 31);
                    s_customName[i][31] = 0;
                    strncpy(s_customUrl[i], (const char *)(src + 32), 95);
                    s_customUrl[i][95] = 0;
                }
                s_customCount = cnt;
            }
        }
        free(buf);
    }
    p.end();
    return s_customCount;
}

// 顺序表 → NVS（key "order"）
// 缓冲走堆（不放 .bss），用完即释放。
void radioSaveOrder() {
    const size_t need = 2 + (size_t)s_orderCount * 2;
    uint8_t *buf = (uint8_t *)heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = (uint8_t *)malloc(need);
    if (!buf) { Serial.println("[radio] 保存台单顺序失败：内存不足"); return; }
    buf[0] = (uint8_t)(s_orderCount & 0xFF);
    buf[1] = (uint8_t)((s_orderCount >> 8) & 0xFF);
    for (uint16_t i = 0; i < s_orderCount; i++) {
        buf[2 + i * 2]     = (uint8_t)(s_order[i] & 0xFF);
        buf[3 + i * 2]     = (uint8_t)((s_order[i] >> 8) & 0xFF);
    }
    Preferences p;
    p.begin(NVS_NS_RADIO, false);
    p.putBytes(NVS_KEY_ORDER, buf, need);
    p.end();
    free(buf);
}

// NVS → 顺序表（key "order"）。
// 校验：每个源索引必须在 [0, RADIO_BUILTIN_COUNT+s_customCount) 且不重复；
//       任一条不满足 → 整个表作废，回退默认顺序（保证不会因为脏数据开不了机）。
void radioLoadOrder() {
    radioOrderDefault();
    Preferences p;
    p.begin(NVS_NS_RADIO, true);
    size_t n = p.getBytesLength(NVS_KEY_ORDER);
    if (n >= 2) {
        const size_t cap = 2 + (size_t)RADIO_ORDER_MAX * 2;
        size_t alloc = (n < cap) ? n : cap;
        uint8_t *buf = (uint8_t *)heap_caps_malloc(alloc, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!buf) buf = (uint8_t *)malloc(alloc);
        if (!buf) { p.end(); Serial.println("[radio] 读台单顺序失败：内存不足"); return; }
        size_t got = p.getBytes(NVS_KEY_ORDER, buf, alloc);
        if (got >= 2) {
            uint16_t cnt = (uint16_t)(buf[0] | (buf[1] << 8));
            if (cnt > RADIO_ORDER_MAX) cnt = RADIO_ORDER_MAX;
            size_t need = 2 + (size_t)cnt * 2;
            if (cnt > 0 && got >= need) {
                // tmp 用栈即可（最多 302 B），避免再占 .bss
                int16_t tmp[RADIO_ORDER_MAX];
                uint16_t nTmp = 0;
                bool ok = true;
                int maxSrc = RADIO_BUILTIN_COUNT + s_customCount;
                for (uint16_t i = 0; i < cnt && ok; i++) {
                    int16_t v = (int16_t)((uint16_t)buf[2 + i * 2] | ((uint16_t)buf[3 + i * 2] << 8));
                    if (v < 0 || v >= maxSrc) { ok = false; break; }
                    // ★ 被删除的内置台若还留在旧顺序表里 → 跳过它（而不是整表作废）
                    if (v < RADIO_BUILTIN_COUNT && radioIsDeleted(v)) continue;
                    for (uint16_t j = 0; j < nTmp; j++) if (tmp[j] == v) { ok = false; break; }
                    if (!ok) break;
                    tmp[nTmp++] = v;
                }
                if (ok && nTmp > 0) {
                    s_orderCount = nTmp;
                    for (uint16_t i = 0; i < nTmp; i++) s_order[i] = tmp[i];
                    Serial.printf("[radio] 已载入用户台单顺序：%u 个台\n", (unsigned)s_orderCount);
                } else {
                    Serial.println("[radio] 台单顺序表校验失败 → 回退默认顺序");
                }
            }
        }
        free(buf);
    }
    p.end();
}

// 开机装载：自定义台 → 顺序表。
// legacyJson：老的 stationsJson 原文（可为 NULL）。仅当 NVS 里【还没有】自建台时导入一次，
//             导入后立即转存到 NVS 的 custom 表，从此以 NVS 为准。
void radioLoadStations(const char *legacyJson) {
    radioLoadDelMask();        // 先读「已删除内置台」掩码
    radioLoadDelPos();         // 再读「被删台原来的逻辑位置」（恢复时放回原位）
    radioLoadCustom();
    radioLoadOrder();          // 先把顺序表建好（内置台在内），导入时才能接在后面
    if (s_customCount == 0 && legacyJson && legacyJson[0]) {
        radioImportStationsJson(legacyJson);
    }
    Serial.printf("[radio] 台单就绪：共 %u 个台（内置 %d + 自建 %d，未删内置台 %d 个）\n",
                  (unsigned)s_orderCount, RADIO_BUILTIN_COUNT, s_customCount,
                  radioBuiltinAliveCount());
}

// 还在台单里的内置台数量（= 未被用户删除的）
int radioBuiltinAliveCount() {
    int n = 0;
    for (int i = 0; i < RADIO_BUILTIN_COUNT; i++) if (!radioIsDeleted(i)) n++;
    return n;
}

// 恢复被删除的内置台
//   插回【内置台区】中按源索引排序的正确位置（而不是末尾），
//   这样恢复后的台单跟"从未删过"时完全一致。
int radioRestoreBuiltin(int builtinIdx) {
    if (builtinIdx < 0 || builtinIdx >= RADIO_BUILTIN_COUNT) return 0;
    if (!radioIsDeleted(builtinIdx)) return 0;
    if (s_orderCount >= RADIO_ORDER_MAX) return 0;

    // 找插入点：优先用【删除时记下的原逻辑位置】——用户期望"放回原来那一格"。
    // 记不下（老数据/没记录）时，退回按内置台原始顺序插入。
    uint16_t ins;
    if (s_delPos[builtinIdx] != 0) {
        int pos = (int)s_delPos[builtinIdx] - 1;
        if (pos < 0) pos = 0;
        if (pos > (int)s_orderCount) pos = (int)s_orderCount;
        ins = (uint16_t)pos;
    } else {
        // 第一个源索引 > builtinIdx 的【内置台】位置
        ins = s_orderCount;
        for (uint16_t i = 0; i < s_orderCount; i++) {
            int src = s_order[i];
            if (src < RADIO_BUILTIN_COUNT && src > builtinIdx) { ins = i; break; }
        }
        // 若没找到更大的内置台，则插在最后一个内置台之后（自建台之前）
        if (ins == s_orderCount) {
            ins = s_orderCount;
            for (uint16_t i = 0; i < s_orderCount; i++) {
                if (s_order[i] >= RADIO_BUILTIN_COUNT) { ins = i; break; }
            }
        }
    }
    // 后移插入
    for (uint16_t i = s_orderCount; i > ins; i--) s_order[i] = s_order[i - 1];
    s_order[ins] = (int16_t)builtinIdx;
    s_orderCount++;

    radioUnmarkDeleted(builtinIdx);
    s_delPos[builtinIdx] = 0;          // 位置记录用掉了，清掉
    radioSaveDelMask();
    radioSaveDelPos();
    radioSaveOrder();
    Serial.printf("[radio] 已恢复内置台「%s」→ 逻辑位置 %u\n",
                  RADIO_BUILTIN[builtinIdx].name, (unsigned)ins);
    return 1;
}

// 列出被删除的内置台（供网页「恢复已删除台」用）
int radioDeletedBuiltinCount() {
    int n = 0;
    for (int i = 0; i < RADIO_BUILTIN_COUNT; i++) if (radioIsDeleted(i)) n++;
    return n;
}
const char *radioDeletedBuiltinName(int k) {
    if (k < 0) return "";
    for (int i = 0; i < RADIO_BUILTIN_COUNT; i++) {
        if (radioIsDeleted(i)) { if (k == 0) return RADIO_BUILTIN[i].name; k--; }
    }
    return "";
}
int radioDeletedBuiltinSrc(int k) {
    if (k < 0) return -1;
    for (int i = 0; i < RADIO_BUILTIN_COUNT; i++) {
        if (radioIsDeleted(i)) { if (k == 0) return i; k--; }
    }
    return -1;
}

// 新增自定义台（并入顺序表末尾 + 持久化）
bool radioAddStation(const char *name, const char *url) {
    if (!name || !url || !name[0] || !url[0]) return false;
    if (s_customCount >= RADIO_CUSTOM_MAX) {
        Serial.printf("[radio] 自建台已达上限 %d 个\n", RADIO_CUSTOM_MAX);
        return false;
    }
    radioAddCustom(name, url);
    int slot = s_customCount - 1;
    radioOrderAppendSrc(RADIO_BUILTIN_COUNT + slot);
    radioSaveCustom();
    radioSaveOrder();
    Serial.printf("[radio] 新增台「%s」→ 逻辑位置 %u\n", name, (unsigned)(s_orderCount - 1));
    return true;
}

// 置顶：把逻辑位置 idx 的台移到第 0 位
bool radioMoveToTop(int idx) {
    if (idx <= 0 || idx >= (int)s_orderCount) return false;
    int16_t v = s_order[idx];
    for (int i = idx; i > 0; i--) s_order[i] = s_order[i - 1];
    s_order[0] = v;
    // ★ 当前台的逻辑位置同步（台本身没变，只是挪了位置）
    if (g_curIndex == idx) g_curIndex = 0;
    radioSaveOrder();
    Serial.printf("[radio] 台「%s」置顶 → 逻辑位置 0\n", radioName(0));
    return true;
}

// 后移一位：与下一位交换
bool radioMoveDown(int idx) {
    if (idx < 0 || idx + 1 >= (int)s_orderCount) return false;
    char nm[32]; strncpy(nm, radioName(idx), sizeof(nm) - 1); nm[sizeof(nm)-1] = 0;
    int16_t t = s_order[idx]; s_order[idx] = s_order[idx + 1]; s_order[idx + 1] = t;
    // ★ 交换后当前台的位置跟着换
    if (g_curIndex == idx) g_curIndex = idx + 1;
    else if (g_curIndex == idx + 1) g_curIndex = idx;
    radioSaveOrder();
    Serial.printf("[radio] 台「%s」后移 → 逻辑位置 %d\n", nm, idx + 1);
    return true;
}

// 上移一位：与上一位交换（网页「上移」按钮用）
bool radioMoveUp(int idx) {
    if (idx <= 0 || idx >= (int)s_orderCount) return false;
    char nm[32]; strncpy(nm, radioName(idx), sizeof(nm) - 1); nm[sizeof(nm)-1] = 0;
    int16_t t = s_order[idx]; s_order[idx] = s_order[idx - 1]; s_order[idx - 1] = t;
    if (g_curIndex == idx) g_curIndex = idx - 1;
    else if (g_curIndex == idx - 1) g_curIndex = idx;
    radioSaveOrder();
    Serial.printf("[radio] 台「%s」上移 → 逻辑位置 %d\n", nm, idx - 1);
    return true;
}

// 删除：把逻辑位置 idx 的台从列表中移除。
//   自定义台 → 同时从 s_custom 数组里删掉（后面的槽位前移），
//              并把顺序表里所有指向后续槽位的源索引 -1。
//   内置台   → 只从顺序表移除（数据本体在固件里，重启可恢复）。
bool radioDeleteStation(int idx) {
    if (idx < 0 || idx >= (int)s_orderCount) return false;
    int src = s_order[idx];
    bool isCustom = radioSrcIsCustom(src);
    int slot = radioCustomSlot(src);

    // 1) 从顺序表移除
    for (uint16_t i = idx; i + 1 < s_orderCount; i++) s_order[i] = s_order[i + 1];
    s_orderCount--;

    // 2) 自定义台：删掉数组项并修正后续源索引
    if (isCustom && slot >= 0) {
        for (int i = slot; i + 1 < s_customCount; i++) {
            strncpy(s_customName[i], s_customName[i + 1], sizeof(s_customName[0]) - 1);
            s_customName[i][sizeof(s_customName[0]) - 1] = 0;
            strncpy(s_customUrl[i], s_customUrl[i + 1], sizeof(s_customUrl[0]) - 1);
            s_customUrl[i][sizeof(s_customUrl[0]) - 1] = 0;
        }
        s_customCount--;
        // 顺序表里所有 > 被删槽位 的自定义源索引 -1
        for (uint16_t i = 0; i < s_orderCount; i++) {
            if (radioSrcIsCustom(s_order[i]) && s_order[i] > (int16_t)(RADIO_BUILTIN_COUNT + slot)) {
                s_order[i]--;
            }
        }
        radioSaveCustom();
    } else if (!isCustom && src >= 0 && src < RADIO_BUILTIN_COUNT) {
        // ★ 内置台：数据本体在固件里，删了必须用掩码记住，否则重启会复活
        radioMarkDeleted(src);
        // 同时记下它【原来在第几格】，这样「恢复」能放回原位置
        if (idx >= 0 && idx < 255) s_delPos[src] = (uint8_t)(idx + 1);
        radioSaveDelMask();
        radioSaveDelPos();
    }

    // 3) 当前播的是被删的台 → 停在有效位置
    if (g_curIndex == idx) {
        if (s_orderCount == 0) g_curIndex = 0;
        else if (g_curIndex >= (int)s_orderCount) g_curIndex = s_orderCount - 1;
    } else if (g_curIndex > idx) {
        g_curIndex--;                 // 删的是前面的台 → 逻辑下标前移
    }

    radioSaveOrder();
    Serial.printf("[radio] 已删除逻辑位置 %d 的台，剩余 %u 个\n", idx, (unsigned)s_orderCount);
    return true;
}

// 从老的 stationsJson（JSON 数组）导入自定义台。仅当 NVS 里还没有自建台时调用。
// 导入后立即持久化到 NVS 的 custom 表（权威来源）。
bool radioImportStationsJson(const char *json) {
    if (!json || !json[0]) return false;
    if (s_customCount > 0) return false;          // 已有自建台 → 不重复导入
    JsonDocument doc;
    if (deserializeJson(doc, json)) return false;
    JsonArray arr = doc.as<JsonArray>();
    if (arr.isNull()) return false;
    int n = arr.size();
    int added = 0;
    for (int i = 0; i < n; i++) {
        const char *nm = arr[i]["name"] | "";
        const char *url = arr[i]["url"] | "";
        if (!url || !url[0]) continue;
        if (s_customCount >= RADIO_CUSTOM_MAX) break;
        radioAddCustom(nm, url);
        radioOrderAppendSrc(RADIO_BUILTIN_COUNT + (s_customCount - 1));
        added++;
    }
    if (added > 0) {
        radioSaveCustom();
        radioSaveOrder();
        Serial.printf("[radio] 已从 stationsJson 导入 %d 个自建台\n", added);
    }
    return added > 0;
}

int radioIndex() { return g_curIndex; }

void radioSetIndex(int i) {
    if (i < 0 || i >= radioCount()) return;
    if (i == g_curIndex) return;
    // ★ 2026-12-17：一旦切台，调试 override 立即失效（否则会一直播那个临时 URL）
    s_overrideOn = false;
    g_curIndex = i;
    // 【切台崩溃修复】去掉 delay(120)：阻塞主循环 120ms 会触发任务看门狗。
    // radioStop 已设 g_run=false + g_gen++，拉流任务会自行退出。
    // radioPlay 会再次 g_gen++ 开新会话，不需要额外延迟。
    if (g_run) { radioStop(); radioPlay(); }
}

bool radioPlay() {
    if (g_run) return true;
    if (!g_fifoLock) { strncpy(g_err, "模块未初始化", sizeof(g_err) - 1); setState(RADIO_ERROR); return false; }

    // ★ 2026-12-17：调试 override 优先（radioPlayUrl 走这条路）
    const char *useUrl = s_overrideOn ? s_overrideUrl : radioUrl(g_curIndex);
    strncpy(g_url, useUrl, sizeof(g_url) - 1);
    g_url[sizeof(g_url) - 1] = 0;
    if (!g_url[0]) { strncpy(g_err, "该台无地址", sizeof(g_err) - 1); setState(RADIO_ERROR); return false; }

    // ★ 编码格式：内置台用台单 codec；自定义台从 URL 后缀推断 ★
    //
    // ★★★ 2026-12-13 根因修复：删掉 "/live/" 判据 ★★★
    //   旧判据：strstr(u, ".m3u8") || strstr(u, "/live/") → g_codec = 2(AAC-TS)
    //   实机后果（无声的直接原因）：
    //     蜻蜓/清听的 MP3 直链【全部】是 /live/<id>/64k.mp3 这种形式，例如
    //       https://lhttp.qtfm.cn/live/20500150/64k.mp3
    //     → 自定义台（rurl）被判成 AAC-TS → MP3 字节被喂给 AAC/TS 解封装器
    //     → 一帧都解不出来 → PCM 恒为 0 → 彻底无声。
    //     而且 AAC 分支在解码诊断【之前】就 continue 了，
    //     导致日志里连一条 MP3 解码诊断都没有 → 排查时完全瞎了。
    //   现在：URL 只按【扩展名】猜（.aac/.m3u8），其余一律先当 MP3；
    //         真正的格式由【运行时内容嗅探】radioSniffCodec() 裁决（见解码任务）。
    int curSrc = radioSrcOf(g_curIndex);
    if (!s_overrideOn && curSrc >= 0 && curSrc < RADIO_BUILTIN_COUNT) {
        g_codec = RADIO_BUILTIN[curSrc].codec;
    } else {
        g_codec = 0;
        const char *u = g_url;
        if (strstr(u, ".aac")) g_codec = 1;
        else if (strstr(u, ".m3u8")) g_codec = 2;   // m3u8 → HLS，分片格式在 HLS 分支里定
    }
    g_codecLocked = false;                          // 允许运行时嗅探纠正

    // ★★★ 2026-12-14 顺序修正：作废旧会话必须【最先】做 ★★★
    //
    // 【为什么必须提前】
    //   radioStop() 只置 g_run=false 并作废 g_gen，【不会】打断正在进行的解码：
    //     解码任务可能已经 copyOut 了一批【上一台的】字节到本地副本 s_mp3Copy，
    //     正准备喂给 aacFeed()。
    //   如果在这之后才复位解码器（aacReset），那一批旧字节就会被喂进
    //   【刚复位的】解码器 → 上一台的 AAC 帧用新状态解 → 输出乱码
    //   → 听感就是「咔、咔、咔」的爆音，完全没有音乐。
    //   解码任务侧会用 g_decGen 做二次校验（见 radioDecodeTask），
    //   但代次必须【先】递增，否则那个校验也拦不住。
    g_decGen++;
    // ★ 2026-12-14：主任务【不】再写 g_decEmitGen / g_decStaleGen。
    //   这两个变量由解码任务独占读写；主任务去写会制造竞态窗口，
    //   实测导致 MP3 台「发一声后即没声」（PCM 被整轮丢弃）。
    //   主任务只负责递增 g_decGen（单调递增的"作废信号"），
    //   解码任务看到变化后自己进入"丢弃本轮"状态。

    // ★★★ 2026-12-13「第二次进电台页无法播放」根因修复 ★★★
    //   aacInit() 是幂等的（`if (s_dec) return 1;`）→ 第二次播放时
    //   解码器【不重置】，上一条流的 TS PID / ADTS 缓冲 /
    //   libhelix 比特 reservoir 全部残留 → 新流一帧都解不出来
    //   → 永远卡在「输出门控：等待采样率确认」→ 彻底无声。
    //   所以每次起播都要显式 aacReset() 清掉流状态。
    //   ★ aacReset() 内部会等解码锁 → 正在进行的 aacFeed 必然先跑完 → 不会踩到半解码状态。
    if (g_codec) { aacInit(); aacReset(); }   // 预热 PSRAM 解码器 + 清残留状态
    if (!splitUrl(g_url)) {
        strncpy(g_err, "仅支持 http 台单", sizeof(g_err) - 1);
        setState(RADIO_ERROR);
        return false;
    }

    xSemaphoreTake(g_fifoLock, portMAX_DELAY);
    g_mp3Win.clear();
    g_pcmRing.clear();
    xSemaphoreGive(g_fifoLock);

    g_bytesIn = 0; g_framesOut = 0; g_underruns = 0; g_reconnects = 0;
    g_mainBytes = 0;
    s_hlsLastSegUrl[0] = 0;                  // 新会话 → 清掉上一台的「最后分片」
    g_resyncs = 0; g_hz = 0; g_ch = 0; g_kbps = 0; g_netKbps = 0;
    g_urlKbps = 0;
    // ★ 2026-12-15：会话状态清完，再从 URL 取【音频内容码率】。
    //   （必须放在复位之后 —— 之前误放在复位之前，被下面的复位行清成 0，
    //     导致状态行恒显「0 kbps」。）
    //   MP3 分支的 g_kbps 由解码器帧头给出真值；AAC-TS 拿不到 → 用 URL 声明值。
    g_urlKbps = radioUrlKbps(g_url);
    if (g_urlKbps) {
        Serial.printf("[radio] 码率（URL 声明）= %u kbps（来源 %s）\n",
                      (unsigned)g_urlKbps, g_url);
    }
    g_layer = 0; g_decFail = 0; g_decOk = 0; g_failCount = 0;
    g_stallRounds = 0; g_slowRounds = 0;
    // 接入点游标：换台时重置，让新台从第一个接入点开始试。
    // （同一台内重连时不重置 —— 那正是「换 CDN 节点换限速档位」的关键。）
    g_apCursor = 0;
    g_pcmProduced = 0; g_pcmTaken = 0; g_i2sWritten = 0; g_i2sTimeout = 0;
    g_framesDecoded = 0;
    g_err[0] = 0;
    g_pcmSqAcc = 0; g_pcmCnt = 0; g_pcmPeak = 0; g_pcmZc = 0;
    g_rmsMin = 0xFFFFFFFF; g_rmsMax = 0; g_statTick = millis();
    // 【崩溃修复】这里原来调 mp3dec_init(&g_dec)：
    // 但 g_dec 同时被解码任务使用，主任务和解码任务并发写同一个解码器状态
    // → 数据竞争 → 解出乱码（听起来就是噪音）/ 行为不可控。
    // 现在：解码器只由解码任务自己初始化（按会话代次 g_decGen 判断）。
    // ★ g_decGen++ 已提前到本函数开头（作废旧会话必须先于 aacReset）。

    // 采样率一次定死：起播先用台单预置值设好，首帧解出真实值后再校正一次。
    // 注意：先关输出门控 —— 预置值设置期间 write 任务不许碰 I2S，
    // 否则 write 任务（prio 6）会持锁阻塞写，把这里的取锁饿死。
    uint16_t preset = radioPresetHz(g_curIndex);
    g_hzVerified = false;
    g_hzError = false;
    g_appliedHz = 0;
    g_outEnabled = false;
    if (preset) {
        if (!i2sApplyHz(preset)) {
            Serial.printf("[radio] 预置采样率 %u Hz 设置失败，等首帧真实值再定\n",
                          (unsigned)preset);
        }
    }

    digital_write(eAmp_Gain, 1);        // 开功放
    g_connected = false;
    setState(RADIO_CONNECTING);
    g_gen++;                           // 新会话：让旧拉流循环立即作废
    g_startMs = millis();              // 输出预填充门限的起点
    g_run = true;
    Serial.printf("[radio] 开始播放：%s (%s) 预置采样率 %u Hz\n",
                  radioName(g_curIndex), g_url, (unsigned)preset);
    return true;
}

void radioStop() {
    // 注意：这里【不能】再写 `if (!g_run) return;`。
    bool wasRunning = g_run;
    g_run = false;
    g_outEnabled = false;                      // 先关输出门控，别再写 I2S
    g_gen++;                                    // 作废当前会话
    g_connRetry = 0;                            // 换台 → 新台，重连预算重置
    // 【切台崩溃修复】不要 delay(60)：阻塞主循环 60ms 会触发任务看门狗。
    // 拉流任务会在下一次循环（读超时 ≤ RADIO_SOCK_READ_MS）里察觉会话作废并自行关闭。
    digital_write(eAmp_Gain, 0);                // 关功放
    // ★★★ 2026-12-13 崩溃修复：有限超时，不要 portMAX_DELAY ★★★
    //   radioStop() 可能在【fetch 任务】上下文被调用
    //   （radioAutoNextStation → radio.cpp:2625）。
    //   fetch 任务与 decode 任务【同级（prio 5）且同在 core1】，
    //   靠时间片轮转；而 decode 持 g_fifoLock 时会做【大块内存操作】，
    //   fetch 拿到时间片后 xSemaphoreTake(portMAX_DELAY) 可能被反复饿死
    //   → radioStop 迟迟不返回 → radioPlay 不执行 → 状态机卡在中间态
    //   → 用户看到的「完全没声音 + 死机」。
    //   修法：锁只等 200ms；拿不到就直接放弃清理（本会话已作废，
    //   残留数据会在下次 radioPlay 的 clear() 里被清掉）。
    if (xSemaphoreTake(g_fifoLock, pdMS_TO_TICKS(200)) == pdTRUE) {
        g_mp3Win.clear();
        g_pcmRing.clear();
        xSemaphoreGive(g_fifoLock);
    } else {
        Serial.println("[radio] radioStop: 缓冲锁等待超时，跳过清理（会话已作废）");
    }
    // ★★★ 2026-12-13 崩溃根治：radioStop() 彻底【不再改 I2S 时钟】★★★
    //
    // 【实测崩溃回溯】
    //   Core 0 panic'ed (StoreProhibited) EXCVADDR=0x08000006
    //   remove_free_block ← tlsf_malloc ← ... ← wifi_malloc
    //   → 内部 DRAM 堆的 TLSF 空闲链表被写坏。
    //
    // 【为什么这里改时钟会坏堆】
    //   旧代码在【DMA 还在搬运音频】的状态下调用 i2s_set_sample_rates(16000)。
    //   legacy 驱动改采样率时会重置 DMA 描述符链 → DMA 引擎带着半旧的描述符
    //   继续搬运 → 写到野地址 → 踩坏堆元数据 → 0.4 秒后 WiFi 栈 malloc 时崩溃。
    //   切台是「radioStop + radioPlay」背靠背 → 两条路径各改一次时钟 → 必崩。
    //
    // 【为什么不降回 16000Hz】
    //   降回 16000Hz 唯一的用途是官方库的 TF 卡录音（i2s_read），
    //   而本项目明确不用录音功能（见 i2sReinstallRadio 的注释）。
    //   → 没有任何理由在这里改时钟，删掉即少一条崩溃路径。
    //   → 下次 radioPlay() 会通过 i2sApplyHz() 用【安全序列】设成正确采样率。
    //
    //   保留 g_appliedHz 原值，不做任何赋值（避免误导后续判断）。
    if (g_appliedHz != RADIO_I2S_DEFAULT_HZ) {
        Serial.printf("[radio] 停止播放：保留 I2S 时钟 %u Hz（不再热改时钟，避免 DMA 踩坏堆）\n",
                      (unsigned)g_appliedHz);
    }
    if (g_hzError) {
        setState(RADIO_ERROR);
        g_hzError = false;
    } else {
        setState(RADIO_IDLE);
    }
    if (wasRunning) Serial.println("[radio] 已停止（不再改 I2S 时钟，避免 DMA 踩坏堆）");
}

void radioToggle() { if (g_run) radioStop(); else radioPlay(); }

// ★ 2026-12-14：查询当前是否在播放（供 UI 判断"电台是否该保持播放状态"）
bool radioIsRunning() { return g_run; }

// ★ 2026-12-24：见 radio.h 的说明。
//   只暴露 g_fetchActive 这一个事实标志，不做任何加锁/拷贝 → 调用方（netTask）永不阻塞。
bool radioFetchActive() { return g_fetchActive; }

void radioNext() {
    int n = radioCount();
    if (n <= 0) return;
    radioSetIndex((g_curIndex + 1) % n);
}

void radioPrev() {
    int n = radioCount();
    if (n <= 0) return;
    radioSetIndex((g_curIndex + n - 1) % n);
}

const char *radioStateText() {
    switch (g_state) {
        // ★ 2026-12-23：RADIO_IDLE 不再等于「一定没在下载」。
        //   radioStop() 只给拉流任务发【作废信号】，不等它退出 →
        //   停止后可能还有最多十几秒的下载收尾（DNS/TLS/connect 都是
        //   不可中断的阻塞调用）。此时如实显示「停止中」，
        //   避免「命令报已停止、实际还在下载」的误导。
        //   反之若 g_run 仍为 true（模拟流收尾等路径覆盖了状态），
        //   以会话为准显示「播放中」。
        case RADIO_IDLE:
            if (g_run) return "播放中";
            if (g_fetchActive) return "停止中";
            return "已停止";
        case RADIO_CONNECTING:return "连接中";
        case RADIO_BUFFERING:  return "缓冲中";
        case RADIO_PLAYING:    return "播放中";
        case RADIO_STALLED:    return "断流重连";
        default:               return "出错";
    }
}

RadioInfo radioInfo() {
    RadioInfo r;
    r.state       = g_state;
    r.sampleRate  = g_hz;
    r.channels    = g_ch;
    // 音频码率：MP3 帧头真值优先；AAC-TS 拿不到 → 用 URL 声明的码率（源自己声明）
    r.bitrateKbps = g_kbps ? g_kbps : g_urlKbps;
    r.layer       = g_layer;
    r.i2sHz       = g_appliedHz;
    r.index       = g_curIndex;
    r.total       = radioCount();
    r.bytesIn     = g_bytesIn;
    r.framesOut   = g_framesOut;
    r.underruns   = g_underruns;
    r.reconnects  = g_reconnects;
    r.resyncs     = g_resyncs;
    r.failCount   = g_failCount;
    r.netKbps     = g_netKbps;
    // PCM 缓冲水位（毫秒）：字节数 ÷ (采样率 × 声道 × 2)
    r.pcmMs = 0;
    if (g_hz && g_ch) {
        uint32_t bytesPerSec = (uint32_t)g_hz * g_ch * 2;
        size_t avail;
        xSemaphoreTake(g_fifoLock, portMAX_DELAY);
        avail = g_pcmRing.available();
        xSemaphoreGive(g_fifoLock);
        r.pcmMs = (uint16_t)(avail * 1000 / bytesPerSec);
    }
    r.httpCode    = g_httpCode;
    memcpy(r.err, g_err, sizeof(r.err));
    r.err[sizeof(r.err) - 1] = 0;
    r.netHeal     = g_netHealState;
    r.fetching    = g_fetchActive ? 1 : 0;   // ★ 2026-12-23：拉流是否仍在下载
    return r;
}

// ★ 2026-12-14 网络自愈：状态中文描述（空串 = 正常，无需提示）
const char *radioNetHealText() {
    if (g_netHealState == 1) return "正在修复网络";
    if (g_netHealState == 2) return "网络已恢复";
    if (g_dnsFailCount >= RADIO_DNS_FAIL_THRESHOLD) return "网络异常";
    return "";
}

// ============================================================
// ★ 2026-12-14 波形读取：给 UI 侧画示波器用
// ============================================================
// 【只读，不改任何东西】
//   s_waveRing 是 write 任务旁路写入的真实 PCM（音量缩放 + 淡入淡出之后），
//   本函数只是把它按时间顺序拷贝出来。
//
// 【为什么不做互斥量】
//   写侧写的是环形缓冲的单个位置，读侧读整段 —— 读到的可能是
//   「半个旧半个新」，但那只会让波形多一条毛刺，绝不会破坏数据。
//   加锁反而会跟 write 任务抢时间 → 可能引入抖动（颤抖），
//   得不偿失。UI 侧还有一层「过零触发」兜底，偶发毛刺看不出来。
int radioWavePeek(int16_t *out, int maxSamples) {
    uint32_t wr = s_waveWr;
    uint32_t filled = s_waveFilled;
    if (filled > 4096) filled = 4096;
    if (maxSamples > (int)filled) maxSamples = (int)filled;
    if (maxSamples <= 0) return 0;
    // 取最近 maxSamples 个：位置 wr-maxSamples … wr-1（按写指针回绕）
    uint32_t start = wr - (uint32_t)maxSamples;
    for (int i = 0; i < maxSamples; i++) {
        out[i] = s_waveRing[(start + (uint32_t)i) & 4095];
    }
    return maxSamples;
}

// ★ 2026-12-14 网络自愈：手动触发一次（串口调试 / 页面按键用）
void radioNetHealTrigger() {
    // 绕过冷却限制，强制执行一次
    g_netHealMs = 0;
    g_netHealCount = 0;
    radioTryNetHeal("手动触发");
}
// 直接播放任意 URL（调试用）
//
// ★ 2026-12-17 改造：不再占用 s_custom 槽位 ★
//   老做法：把 URL 写进最后一个自定义槽位，并把 s_customCount 顶到 RADIO_CUSTOM_MAX。
//   问题（在引入有序台单后暴露）：
//     ① 会让用户真实自建台数量被撑大到 16；
//     ② 调试台可能混进顺序表，之后一次「置顶/排序」就把它写进 NVS，
//        下次开机就变成一个"用户自建台"。
//   新做法：用一对独立的 override 缓冲直接喂给 radioPlay()，
//        完全不碰 s_custom / s_order，也不落盘。
//   （s_override* 变量声明在上方「有序台单」区）

// 调试台当前是否生效（供 UI 显示）
bool radioHasOverride() { return s_overrideOn; }
const char *radioOverrideName() { return s_overrideName; }

bool radioPlayUrl(const char *url, const char *name) {
    if (!url || !url[0]) return false;
    if (g_run) radioStop();
    strncpy(s_overrideUrl, url, sizeof(s_overrideUrl) - 1);
    s_overrideUrl[sizeof(s_overrideUrl) - 1] = 0;
    strncpy(s_overrideName, name ? name : "调试台", sizeof(s_overrideName) - 1);
    s_overrideName[sizeof(s_overrideName) - 1] = 0;
    s_overrideOn = true;
    // g_curIndex 保持不变（override 只改「播什么」，不改「当前台序号」）
    return radioPlay();
}
