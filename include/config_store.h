#pragma once
#include <Arduino.h>
#include <Preferences.h>

struct DeviceConfig {
    String ssid;
    String pass;
    uint8_t theme;
    String stationsJson;
    // 供 k10.local 网页填写：PC 推送端连接用的固定 IP 与各平台 API Key。
    // 存设备端的意义：换 PC 时把这台设备的配置直接「导出」过去，不用重新抄。
    String pcIp;           // PC 推送端 IP（如 192.168.1.50）
    String dsKey;           // DeepSeek
    String mmKey;           // MiniMax
    String gmKey;           // Gemini
    // ★ 2026-12-22 Gemini 额度（手填文本，例如 "1200 次/月"）。
    //   Gemini 没有远程额度查询接口 → 由设备网页手填并存 NVS。
    String gemQuota;
    // AP 配网模式标志：长按 A+B 或网页填错密码时置 1，
    // 设备重启后开机直接进 AP 模式（此时 WebServer 尚未 begin，
    // 路由注册完再 begin，AP 网卡上的网页才能真正访问到）。
    uint8_t apMode;         // 0=正常启动，1=开机直接进 AP 配网模式
    // ★ 2026-12-24【开机自动换一款主题】
    //   themeAuto : 0=关闭（固定用 theme 指定的款），1=开启
    //               （每次开机上电时，在 theme 指定的款基础上向下顺序换一款）
    uint8_t themeAuto;
};

void configLoad(DeviceConfig &cfg);
void configSave(const DeviceConfig &cfg);
