#include "config_store.h"

#define NVS_NAMESPACE "k10cfg"
#define KEY_SSID "ssid"
#define KEY_PASS "pass"
#define KEY_THEME "theme"
#define KEY_STATIONS "stations"
#define KEY_PCIP   "pcIp"
#define KEY_DSKEY  "dsKey"
#define KEY_MMKEY  "mmKey"
#define KEY_GMKEY  "gmKey"
#define KEY_GMQUOTA "gemQuota"   // ★ 2026-12-22 Gemini 额度（手填）
#define KEY_APMODE "apMode"
#define KEY_THEME_AUTO "themeAuto"   // ★ 2026-12-24 开机自动换一款：开关

void configLoad(DeviceConfig &cfg)
{
    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, true);
    cfg.ssid = prefs.getString(KEY_SSID, "");
    cfg.pass = prefs.getString(KEY_PASS, "");
    cfg.theme = prefs.getUInt(KEY_THEME, 0);
    cfg.stationsJson = prefs.getString(KEY_STATIONS, "");
    cfg.pcIp  = prefs.getString(KEY_PCIP, "");
    cfg.dsKey = prefs.getString(KEY_DSKEY, "");
    cfg.mmKey = prefs.getString(KEY_MMKEY, "");
    cfg.gmKey = prefs.getString(KEY_GMKEY, "");
    cfg.gemQuota = prefs.getString(KEY_GMQUOTA, "");
    cfg.apMode = prefs.getUInt(KEY_APMODE, 0);
    // ★ 2026-12-24 开机自动换一款：themeAuto 默认 1（开箱即用「开机换下一款」）
    cfg.themeAuto = prefs.getUInt(KEY_THEME_AUTO, 1);
    prefs.end();
    Serial.printf("[nvs] load ssid=%s theme=%u pcIp=%s\n", cfg.ssid.c_str(), cfg.theme,
                  cfg.pcIp.c_str());
    // 公开发布版：不在串口打印 Wi-Fi 密码（防止接串口时泄露用户密码）。
    // 排查「连不上 WiFi」只需看上面的 ssid 与 IP，密码只保留在设备 NVS 中。
    Serial.printf("[nvs] wifi pass=*** (len=%u)\n", (unsigned)cfg.pass.length());
}

void configSave(const DeviceConfig &cfg)
{
    Preferences prefs;
    prefs.begin(NVS_NAMESPACE, false);
    bool ok1 = prefs.putString(KEY_SSID, cfg.ssid);
    bool ok2 = prefs.putString(KEY_PASS, cfg.pass);
    bool ok3 = prefs.putUInt(KEY_THEME, cfg.theme);
    bool ok4 = prefs.putString(KEY_STATIONS, cfg.stationsJson);
    bool ok5 = prefs.putString(KEY_PCIP, cfg.pcIp);
    bool ok6 = prefs.putString(KEY_DSKEY, cfg.dsKey);
    bool ok7 = prefs.putString(KEY_MMKEY, cfg.mmKey);
    bool ok8 = prefs.putString(KEY_GMKEY, cfg.gmKey);
    bool ok9 = prefs.putUInt(KEY_APMODE, cfg.apMode);
    bool ok10 = prefs.putString(KEY_GMQUOTA, cfg.gemQuota);
    // ★ 2026-12-24 开机自动换一款
    bool ok11 = prefs.putUInt(KEY_THEME_AUTO, cfg.themeAuto);
    prefs.end();
    Serial.printf("[nvs] save ssid=%s ok=%d%d%d%d%d%d%d%d%d%d%d\n", cfg.ssid.c_str(),
                  ok1, ok2, ok3, ok4, ok5, ok6, ok7, ok8, ok9, ok10, ok11);
}
