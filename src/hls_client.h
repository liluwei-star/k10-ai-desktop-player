#pragma once
// ============================================================================
// 轻量 HLS 直播客户端（针对网络电台优化）
// ----------------------------------------------------------------------------
// 只处理「直播 playlist」：每次拉 playlist，取最后一个分段（最新），
// 下载完立即重新拉 playlist（分段 URL 会滚动更新）。
//
// 接口：
//   hlsClientOpen(url)   —— 打开 m3u8，返回是否成功
//   hlsClientRead(buf,len) —— 读当前分段的字节流（跨分段连续）
//   hlsClientClose()
// ============================================================================
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

int  hlsClientOpen(const char *m3u8Url);
int  hlsClientRead(uint8_t *buf, size_t len);   // 返回读取字节数，0=无数据，-1=错误
void hlsClientClose(void);
void hlsClientStats(uint32_t *segments, uint32_t *playlists, uint32_t *errors);

#ifdef __cplusplus
}
#endif
