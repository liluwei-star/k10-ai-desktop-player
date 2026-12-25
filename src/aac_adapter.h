#pragma once
// ============================================================================
// AAC 解码适配层（libhelix-aac，PSRAM 分配）
// ----------------------------------------------------------------------------
// 支持两种流：
//   1) ADTS 裸流（喜马拉雅/部分台）：0xFF 0xF1 ... 帧同步字
//   2) MPEG-TS 流（江苏/北京/河北等台）：188 字节包，内含 AAC ADTS
//
// 与 radio.cpp 的对接方式：
//   - radioDecodeTask 检测到 AAC 流后，把 s_mp3Copy 里的数据喂给
//     aacFeed()，回调里拿到 PCM，再走与原 MP3 分支相同的降混/统计/PCM 环。
//   - 台单 codec 字段：0=MP3, 1=AAC-ADTS, 2=AAC-TS
// ============================================================================
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// 流格式探测：返回 0=MP3, 1=AAC-ADTS, 2=AAC-TS, -1=未知（数据不足）
int  aacDetectFormat(const uint8_t *buf, size_t len);

// 初始化解码器（幂等）。所有大块状态分配在 PSRAM。
// 返回 1=成功, 0=失败
int  aacInit(void);

// 释放解码器
void aacFree(void);

// ★ 2026-12-13 新增：重置【流相关状态】，但保留已分配的内存。
//   必须在每次起播（radioPlay）前调用 —— 否则上一条流的 TS PID /
//   ADTS 缓冲 / libhelix 比特 reservoir 残留 → 新流一帧都解不出来
//   → 卡在「等待采样率确认」→ 第二次进电台页彻底无声。
void aacReset(void);

// 喂入压缩数据，回调输出 PCM。
//   fmt: 1=ADTS, 2=TS
//   onPcm(info, pcm, samples): info[0]=采样率 info[1]=声道数
// 返回：处理的字节数
typedef void (*aac_pcm_cb)(const int *info, const int16_t *pcm, int samples, void *ref);
int  aacFeed(const uint8_t *buf, size_t len, int fmt, aac_pcm_cb cb, void *ref);

// TS 解封装统计（诊断用）
void aacStats(uint32_t *tsPackets, uint32_t *adtsFrames, uint32_t *decodeOk, uint32_t *decodeFail);

#ifdef __cplusplus
}
#endif
