// ============================================================================
// 轻量 HLS 直播客户端实现
// ============================================================================
#include "hls_client.h"
#include <esp_http_client.h>
#include <esp_heap_caps.h>
#include <string.h>
#include <stdio.h>

// playlist 缓存（PSRAM）
#define HLS_PLAYLIST_MAX (16 * 1024)
static char *s_playlist = NULL;
static size_t s_playlistLen = 0;

// 当前分段的 HTTP client
static esp_http_client_handle_t s_segClient = NULL;
static char s_segUrl[512] = {0};
static int  s_segIndex = 0;         // 当前分段的序号
static int  s_lastMediaSeq = -1;    // playlist 的 MEDIA-SEQUENCE

// 统计
static uint32_t s_segments = 0, s_playlists = 0, s_errors = 0;

static const char *HLS_UA = "Mozilla/5.0 (Windows NT 10.0; Win64; x64)";
static char s_m3u8Url[512] = {0};   // 全局保存 m3u8 地址，供分段读完时重新拉 playlist

// ---- HTTP GET 工具（esp_http_client）----
static int httpFetch(const char *url, char *out, size_t outSize, size_t *outLen) {
    esp_http_client_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = url;
    cfg.method = HTTP_METHOD_GET;
    cfg.timeout_ms = 8000;
    cfg.buffer_size = 4096;
    cfg.skip_cert_common_name_check = true;
    cfg.crt_bundle_attach = NULL;   // 用系统 CA（Arduino 已配置）
    //  Olympics: 用 ESP-IDF 证书束
    extern esp_err_t esp_crt_bundle_attach(void *conf);
    cfg.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return 0;
    esp_http_client_set_header(c, "User-Agent", HLS_UA);
    esp_http_client_set_header(c, "Accept", "*/*");
    esp_err_t err = esp_http_client_open(c, 0);
    if (err != ESP_OK) { esp_http_client_cleanup(c); return 0; }
    int code = esp_http_client_fetch_headers(c);
    if (code < 0 || esp_http_client_get_status_code(c) != 200) {
        esp_http_client_close(c); esp_http_client_cleanup(c); return 0;
    }
    size_t total = 0;
    while (total < outSize - 1) {
        int n = esp_http_client_read(c, out + total, outSize - 1 - total);
        if (n <= 0) break;
        total += (size_t)n;
    }
    out[total] = 0;
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    if (outLen) *outLen = total;
    return 1;
}

// ---- 拉取 playlist，提取分段 URL ----
static int fetchPlaylist(const char *m3u8Url) {
    if (!s_playlist) {
        s_playlist = (char *)heap_caps_malloc(HLS_PLAYLIST_MAX,
                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_playlist) return 0;
    }
    if (!httpFetch(m3u8Url, s_playlist, HLS_PLAYLIST_MAX, &s_playlistLen)) return 0;
    s_playlists++;

    // 解析 MEDIA-SEQUENCE
    s_lastMediaSeq = -1;
    char *p = strstr(s_playlist, "#EXT-X-MEDIA-SEQUENCE:");
    if (p) s_lastMediaSeq = atoi(p + strlen("#EXT-X-MEDIA-SEQUENCE:"));

    // 提取所有分段 URL（跳过 # 注释行）
    static char urls[16][512];
    int n = 0;
    char *line = s_playlist;
    while (line && line < s_playlist + s_playlistLen && n < 16) {
        char *eol = strchr(line, '\n');
        if (eol) *eol = 0;
        char *l = line;
        while (*l == ' ' || *l == '\r' || *l == '\t') l++;
        if (*l && *l != '#') {
            if (strstr(l, "http://") == l || strstr(l, "https://") == l) {
                strncpy(urls[n], l, sizeof(urls[0]) - 1);
                urls[n][sizeof(urls[0]) - 1] = 0;
            } else {
                // 相对 URL：基于 m3u8 URL 拼接
                const char *scheme = strstr(m3u8Url, "://");
                const char *slash = scheme ? strchr(scheme + 3, '/') : NULL;
                if (slash) {
                    snprintf(urls[n], sizeof(urls[0]), "%.*s%s",
                             (int)(slash - m3u8Url), m3u8Url, l);
                } else {
                    strncpy(urls[n], l, sizeof(urls[0]) - 1);
                }
            }
            n++;
        }
        if (!eol) break;
        line = eol + 1;
    }
    if (n == 0) return 0;

    // 直播流：取倒数第二个分段（最稳，避免拿到还没写完的最新段）
    int pick = (n >= 2) ? n - 2 : n - 1;
    strncpy(s_segUrl, urls[pick], sizeof(s_segUrl) - 1);
    s_segUrl[sizeof(s_segUrl) - 1] = 0;
    return 1;
}

// ---- 打开分段 HTTP 连接 ----
static int openSegment(void) {
    if (s_segClient) {
        esp_http_client_close(s_segClient);
        esp_http_client_cleanup(s_segClient);
        s_segClient = NULL;
    }
    esp_http_client_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.url = s_segUrl;
    cfg.method = HTTP_METHOD_GET;
    cfg.timeout_ms = 6000;
    cfg.buffer_size = 4096;
    cfg.skip_cert_common_name_check = true;
    extern esp_err_t esp_crt_bundle_attach(void *conf);
    cfg.crt_bundle_attach = esp_crt_bundle_attach;

    s_segClient = esp_http_client_init(&cfg);
    if (!s_segClient) return 0;
    esp_http_client_set_header(s_segClient, "User-Agent", HLS_UA);
    esp_http_client_set_header(s_segClient, "Accept", "*/*");
    esp_err_t err = esp_http_client_open(s_segClient, 0);
    if (err != ESP_OK) {
        esp_http_client_cleanup(s_segClient); s_segClient = NULL;
        return 0;
    }
    int code = esp_http_client_fetch_headers(s_segClient);
    if (code < 0 || (esp_http_client_get_status_code(s_segClient) != 200 &&
                     esp_http_client_get_status_code(s_segClient) != 206)) {
        esp_http_client_close(s_segClient);
        esp_http_client_cleanup(s_segClient); s_segClient = NULL;
        return 0;
    }
    s_segments++;
    return 1;
}

int hlsClientOpen(const char *m3u8Url) {
    hlsClientClose();
    if (!m3u8Url || !strstr(m3u8Url, "m3u8")) return 0;
    // 保存 URL 供后续重新拉 playlist
    strncpy(s_m3u8Url, m3u8Url, sizeof(s_m3u8Url) - 1);
    s_m3u8Url[sizeof(s_m3u8Url) - 1] = 0;
    if (!fetchPlaylist(s_m3u8Url)) { s_errors++; return 0; }
    if (!openSegment()) { s_errors++; return 0; }
    return 1;
}

int hlsClientRead(uint8_t *buf, size_t len) {
    if (!s_segClient) return -1;
    int n = esp_http_client_read(s_segClient, (char *)buf, (int)len);
    if (n > 0) return n;

    // 分段读完 → 重新拉 playlist 取新分段
    if (fetchPlaylist(s_m3u8Url) && openSegment()) {
        return esp_http_client_read(s_segClient, (char *)buf, (int)len);
    }
    s_errors++;
    return -1;
}

void hlsClientClose(void) {
    if (s_segClient) {
        esp_http_client_close(s_segClient);
        esp_http_client_cleanup(s_segClient);
        s_segClient = NULL;
    }
    s_segUrl[0] = 0;
    s_segIndex = 0;
}

void hlsClientStats(uint32_t *segments, uint32_t *playlists, uint32_t *errors) {
    if (segments) *segments = s_segments;
    if (playlists) *playlists = s_playlists;
    if (errors) *errors = s_errors;
}
