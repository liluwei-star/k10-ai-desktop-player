#pragma once
#include <Arduino.h>

// ============================================================================
// ★ HTTP 服务热重启请求（2026-12-17）
//
// 【为什么需要】
//   ESP32 的 WebServer 监听套接字是在 WiFi 关联后创建的一次性 socket。
//   只要发生下面任一情况，这个 socket 就永久失效（且不报错）：
//     · DHCP 租约到期未续上，路由器把 IP 改派给别人（设备变成「幽灵 IP」）
//     · WiFi 断线重连（电台的网络自愈就会做 disconnect+begin）
//   结果：设备自己能出网，但 PC 侧连 ARP 都解析不到它 → 网页彻底打不开，
//   只能靠断电重启。
//
// 【怎么修】
//   netTask 定期用「访问本机 80 端口」自检；连续失败 → 重新关联 WiFi
//   （重新拿 DHCP 租约）→ 置位下面的标志，由 loopTask 统一执行
//   server.begin()（重新监听）。只有 loopTask 会调 handleClient，
//   所以重启动作必须放在 loopTask，避免与正在处理请求的线程抢 socket。
//
// 【为什么不在这里直接重启】
//   server.close()/begin() 会关掉正在被 loopTask 使用的连接套接字 → 竞态。
// ============================================================================
extern volatile uint8_t g_httpRestartReq;

// 请求重启 HTTP 服务（由 loopTask 择机执行）
void httpRestartRequest();
