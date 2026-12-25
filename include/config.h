#pragma once

// 本地配置：不写密钥。Wi-Fi 凭据可用构建标志 -D WIFI_SSID=... 覆盖。
#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASS
#define WIFI_PASS ""
#endif

#define CITY_NAME "成都"
#define CITY_LAT 30.5728f
#define CITY_LON 104.0668f

#define GMT_OFFSET_SEC (8 * 3600)
#define NTP_SERVER_1 "ntp.aliyun.com"
#define NTP_SERVER_2 "pool.ntp.org"

#define HTTP_PORT 80
#define WEATHER_INTERVAL_MS (10 * 60 * 1000UL)
#define HOURLY_COUNT 6
// ★ 2026-12-24：原有 5 款 + 10 款 + 5 款大反差 + 5 款高亮高饱和 + 6 款自然色 = 31 款
#define THEME_COUNT 31
#define LONG_PRESS_MS 800UL
#define DOUBLE_CLICK_MS 350UL
#define OVERLAY_DURATION_MS 60000UL
// ★ 2026-12-24 切主题提示：全屏短暂显示主题名（第一行居中）的停留时长
#define THEME_TOAST_MS 1500UL

#define STA_HOST "wifi.sta"
#define DEVICE_NAME "k10-screen"

// 固件版本号：/api/health 会返回它，方便 PC 端识别设备与排查版本问题
#define FW_VERSION "1.5.2"

// PC 端自动发现用：设备在 UDP 上应答 "K10_DISCOVER"，返回自己的 IP。
// 好处：路由器重新分配 IP 后 PC 端不用改配置，交给别人用也不用手填 IP。
#define DISCOVERY_PORT 8267
#define DISCOVERY_MAGIC "K10_DISCOVER"
#define MDNS_HOST "k10"   // 局域网里可用 http://k10.local 直接访问

#define MIN_INTERNAL_HEAP_FOR_RADIO (30 * 1024U)
