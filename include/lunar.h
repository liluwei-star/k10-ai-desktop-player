// 农历 + 二十四节气（2020-2035），勿手改。
// 农历表：每年 4 字节，bits[3:0]=闰月(0=无)，bit16=闰月大小，bits[15:4]=1-12 月大小(1=30天)
// 节气：通式寿星公式 day=int(Y*0.2422+C)-L，Y=年后两位，L=Y/4
#pragma once
#include <stdint.h>
#include <stdio.h>

static const uint32_t LUNAR_TABLE[] = {
    0x07954,0x06aa0,0x0ad50,0x05b52,0x04b60,0x0a6e6,0x0a4e0,0x0d260,
    0x0ea65,0x0d530,0x05aa0,0x076a3,0x096d0,0x04afb,0x04ad0,0x0a4d0,
};  // 2020..2035

// 2020-2035 春节（正月初一）公历日期 yyyymmdd
static const int SPRING_DAY[] = {
    20200125,20210212,20220201,20230122,20240210,20250129,20260217,
    20270206,20280126,20290213,20300301,20310219,20320128,20330215,
    20340305,20350223
};

static const char *LUNAR_MONTH[] = {"正","二","三","四","五","六","七","八","九","十","冬","腊"};
static const char *LUNAR_DAY[] = {
    "初一","初二","初三","初四","初五","初六","初七","初八","初九","初十",
    "十一","十二","十三","十四","十五","十六","十七","十八","十九","二十",
    "廿一","廿二","廿三","廿四","廿五","廿六","廿七","廿八","廿九","三十"
};

static const char *SOLAR_TERM[] = {
    "小寒","大寒","立春","雨水","惊蛰","春分","清明","谷雨",
    "立夏","小满","芒种","夏至","小暑","大暑","立秋","处暑",
    "白露","秋分","寒露","霜降","立冬","小雪","大雪","冬至"
};
static const double TERM_C[] = {
    5.4055,20.12,3.87,18.73,5.63,20.646,4.81,20.1,
    5.52,21.04,5.678,21.37,7.108,22.83,7.5,23.13,
    7.646,23.042,8.318,23.438,7.438,22.36,7.18,22.6
};

// 公历转天数（从 2020-01-01 起算）
static int gregToDay(int y, int m, int d) {
    static const int MD[] = {0,31,28,31,30,31,30,31,31,30,31,30,31};
    int days = 0;
    for (int yr = 2020; yr < y; yr++) {
        days += 365 + ((yr%4==0 && yr%100!=0) || yr%400==0);
    }
    for (int mo = 1; mo < m; mo++) days += MD[mo] + (mo==2 && ((y%4==0&&y%100!=0)||y%400==0));
    return days + d - 1;
}

// 天干/地支（每项都是完整 UTF-8 汉字，必须用 %s 拼接——%c 只会取第一个字节，把汉字截成乱码）
static const char *GAN10[] = {"甲","乙","丙","丁","戊","己","庚","辛","壬","癸"};
static const char *ZHI12[] = {"子","丑","寅","卯","辰","巳","午","未","申","酉","戌","亥"};

// 干支年（以正月初一/春节为界），如 2026 年 → 丙午年
static void ganzhiYear(int lunarYear, char *out, int len) {
    int g = (lunarYear - 4) % 60; if (g < 0) g += 60;
    snprintf(out, len, "%s%s年", GAN10[g % 10], ZHI12[g % 12]);
}

// 农历：干支年(gz，如"丙午年") + 月日(md，如"冬月初一")；year 2020-2035
static void lunarDate(int y, int m, int d, char *gz, int gzLen, char *md, int mdLen) {
    if (y < 2020 || y > 2035) { snprintf(gz, gzLen, "--"); snprintf(md, mdLen, "--"); return; }
    int idx = y - 2020;
    int spring = SPRING_DAY[idx];
    int sY = spring / 10000, sM = (spring / 100) % 100, sD = spring % 100;
    int diffDays = gregToDay(y, m, d) - gregToDay(sY, sM, sD);
    int lunarYear = y;
    if (diffDays < 0) {
        // 春节之前：属上一个农历年，用上一年的表继续算
        if (idx == 0) { snprintf(gz, gzLen, "--"); snprintf(md, mdLen, "--"); return; }
        idx -= 1;
        spring = SPRING_DAY[idx];
        sY = spring / 10000; sM = (spring / 100) % 100; sD = spring % 100;
        diffDays = gregToDay(y, m, d) - gregToDay(sY, sM, sD);
        lunarYear = y - 1;
    }
    uint32_t info = LUNAR_TABLE[idx];
    int leap = info & 0xF;
    int lunarM = 1, lunarD = 1;
    for (int mo = 1; mo <= 12; mo++) {
        int mdays = ((info >> (16 - mo)) & 1) ? 30 : 29;
        if (diffDays < mdays) { lunarM = mo; lunarD = diffDays + 1; break; }
        diffDays -= mdays;
        if (mo == leap && leap > 0) {
            int ldays = (info & 0x10000) ? 30 : 29;
            if (diffDays < ldays) { lunarM = leap; lunarD = diffDays + 1; break; }
            diffDays -= ldays;
        }
    }
    if (lunarM > 12) { snprintf(gz, gzLen, "--"); snprintf(md, mdLen, "--"); return; }
    ganzhiYear(lunarYear, gz, gzLen);
    snprintf(md, mdLen, "%s月%s", LUNAR_MONTH[lunarM - 1], LUNAR_DAY[lunarD - 1]);
}

// 当前节气名，如"大雪"；year 2020-2100
static const char *solarTerm(int y, int m, int d) {
    static const int monthOf[24] = {1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12};
    int Y = y % 100, L = Y / 4;
    int bestIdx = -1, bestDay = 0;
    for (int i = 0; i < 24; i++) {
        if (monthOf[i] != m) continue;
        int day = (int)(Y * 0.2422 + TERM_C[i] - L);
        if (day <= d && day > bestDay) { bestDay = day; bestIdx = i; }
    }
    return bestIdx >= 0 ? SOLAR_TERM[bestIdx] : "--";
}
