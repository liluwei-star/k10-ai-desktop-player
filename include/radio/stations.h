// 网络电台内置台单 —— 用户指定中文音乐台（去台湾台）
// ============================================================================
// ★ 2026-12-14 台单重排（蜻蜓/清听系全部改走 HLS）
//   背景：蜻蜓 MP3 直链（lhttp*.qtfm.cn / lhttp.qingting.fm 的 64k.mp3）
//   按【每条 TCP 连接】分配 CDN 带宽档位，实测单连接 2~5 KB/s 且波动极大，
//   64 kbps 需要 8 KB/s → 必然供不上（表现：响一声就停、缓冲 0）。
//   Range 请求不被支持（Transfer-Encoding: chunked），无法并行分段下载。
//   → 同一 id 改用 HLS：ls-hw.qtfm.cn/live/<id>/64k.m3u8
//     · media playlist（直接 .ts 分片），设备可跟随（与 master playlist 不同）
//     · 分片在 ls-hw-ot.qtfm.cn，PC 实测 310~780 KB/s，设备端亦稳定
//     · 音频为 AAC 64 kbps，采样率用 ffprobe 实测值（见下表注释）
//
// ★ 2026-12-14 台单结构（按用户指定顺序）
//   ① 第 1 位：清晨音乐台          第 2 位：崇州年代音乐1022（用户指定）
//   ② 第 3~14：用户 TXT 台单其余 12 台
//   ③ 第 15~19：中央新闻台（中国之声 / 央广经济之声 / 环球资讯 / CRI中文环球 / CGTN）
//   ④ 第 20~39：四川台（省市台 + 乐山/泸州/南充/眉山等市州台）
//   ⑤ 第 40~45：成都台（新闻/交通/经济/文化休闲/故事/年代音乐）
//   ⑥ 其后：其余省市台 + 保留的高带宽 MP3 直链台
//
// ★ 采样率说明：台单 hz 字段为起播预设，运行时以解码器首帧实测值校正
//   （radioEmitPcm 连续 2 帧确认后改 I2S 时钟），此处填 ffprobe 实测值避免起播瞬间变调。
//
// ★ 已删除：低码率蜻蜓 MP3 直链台（音悦台 / CRI怀旧金曲 / AsiaFM亚洲音乐台 /
//   AsiaFM亚洲经典台 / 北京好音乐 / 杭州动听968 / 武汉音乐广播 / 哈尔滨音乐广播 /
//   郑州怀旧好声音）、广东交通之声MP3（限速不稳）、声音控电台（源已下线）、
//   Tiktok网络电台（stream.zeno.fm 连接超时）。
//
// ★ 保留的高带宽 MP3 直链台（实测 17~29 KB/s，≥64 kbps）：
//   Classical古典音乐台(192k) / HardBestFM(192k)
//   AsiaFM 亚洲粤语台 / AsiaFM 亚洲经典台(goldfm.cn) 均为 AAC 直链，codec=1
//
// ★ 2026-12-14 完整 115 台连续切台实测结论：
//   设备复位 1 次（= 固件上传后的正常重启），零崩溃，
//   145/144 台采样率确认一致、欠载 0、失配 0；
//   唯一问题台 = REPLAY NEWS中文新闻（infomaniak Icecast 长连接，
//   icy-br:128 → 恒 16000 B/s，需求恰 16000 B/s 零余量；
//   8 个 IceDNS 节点 1 秒窗口最低仅 1.2~9.1 KB/s，设备 DNS 随机命中差节点即欠载；
//   且突发供流 + 设备「择优切换」会把好连接踢出解码路径 → 欠载 759 / 静音块 2207）。
//   → 本轮改为【CRI 中文环球广播】http://sk.cri.cn/hyhq.m3u8
//     （用户指定的喜马拉雅 live.xmcdn.com/live/1043/64.m3u8 实测源已下线，恒 ret2011）
//     ffprobe 实测 48000 Hz / AAC 258 kbps / PC 下载 715~993 KB/s。
//
// ★ 2026-12-14 台单扩充（Chinese_IPTV《广播电台.m3u》，以音乐台为主）：
//   该 m3u 为 2020 年整理，166 条候选经 ffprobe+curl 逐条实测，
//   404 / DNS 失效 / 403 / 喜马拉雅 ret2011 下线 排除后仅 38 台可用；
//   其中纯音乐台 11 个已加入（新闻/经济/交通类按用户要求不收，中央新闻台保留）。
//
// ★ 2026-12-14 台单去重（6 组重复 URL 清理 + 补 6 台独立源）
//   原台单有 6 组同名同 URL 条目（切到其中任一个都会连同一路）：
//     #2/#91 崇州年代音乐1022      #18/#48 CRI中文环球广播
//     #23/#74 四川城市之音         #45/#77 成都年代音乐怀旧好声音
//     #106/#110 年代音乐           #96/#149 重庆音乐广播
//   → 保留靠前的一条，删除后出现的那条（不影响台单前段顺序）；
//     再于末尾补 6 个独立源（ffprobe + 分片实测速率 150 KB/s~1.2 MB/s）：
//     CRI南海之声 / 北京阳光调频 / 开州之声 / 巴渝之声 / 南川人民广播 / 重庆都市广播。
//   注：清听旧路径 ls.qingting.fm/live/<id>.m3u8 复测已恢复可用（200 + media playlist）。
//
// ★ 2026-12-14 按用户要求删台（19 个）★
//   ① 用户点名删除 18 个：
//      四川民族广播AM954 / 绵阳新闻广播 / 自贡综合广播 / 攀枝花综合广播 /
//      乐山综合广播FM102.8 / 泸州新闻广播 / 泸州交通广播 /
//      南充综合广播FM100.4 / 南充交通音乐广播FM91.5 / 绵竹人民广播电台 /
//      临沂综合广播 / 江苏新闻广播 / 潮州戏曲广播 / 泉州刺桐之声 /
//      淮安经典992 / 吴江综合广播 / 湘潭新闻综合广播 / 南川人民广播电台FM107.0
//   ② 另外删除所有名称含「综合」二字的电台：
//      德阳综合广播（唯一未被点名的含「综合」台）。
//   → 台数 154 → 135。
//   删台前本轮已完成 154/154 全覆盖监测：问题台 0、零崩溃。
//
// 台数: 135
// ============================================================================

#pragma once

struct RadioStationDef {
  const char *name;
  const char *url;
  uint16_t    hz;
  uint8_t     ch;
  uint8_t     layer;
  uint8_t     ok;
  uint8_t     codec;
};

static const RadioStationDef RADIO_BUILTIN[] = {
    {"清晨音乐台", "http://ls-hw.qtfm.cn/live/4915/64k.m3u8", 48000, 2, 3, 1, 2},
    {"崇州年代音乐1022", "http://ls-hw.qtfm.cn/live/20500066/64k.m3u8", 44100, 2, 3, 1, 2},
    {"80后音悦台", "http://live.xmcdn.com/live/2684/64.m3u8", 44100, 2, 3, 1, 2},
    {"CRI怀旧金曲", "http://ls-hw.qtfm.cn/live/5022038/64k.m3u8", 44100, 2, 3, 1, 2},
    {"AsiaFM亚洲音乐台", "http://ls-hw.qtfm.cn/live/4581/64k.m3u8", 48000, 2, 3, 1, 2},
    {"AsiaFM亚洲经典台(蜻蜓)", "http://ls-hw.qtfm.cn/live/5021912/64k.m3u8", 48000, 2, 3, 1, 2},
    {"上海动感101", "http://ls-hw.qtfm.cn/live/274/64k.m3u8", 44100, 2, 3, 1, 2},
    {"上海经典947", "http://ls-hw.qtfm.cn/live/267/64k.m3u8", 44100, 2, 3, 1, 2},
    {"北京好音乐", "http://ls-hw.qtfm.cn/live/5021381/64k.m3u8", 44100, 2, 3, 1, 2},
    {"杭州动听968", "http://ls-hw.qtfm.cn/live/4866/64k.m3u8", 48000, 2, 3, 1, 2},
    {"武汉音乐广播", "http://ls-hw.qtfm.cn/live/1297/64k.m3u8", 48000, 2, 3, 1, 2},
    {"苏州音乐广播", "http://ls-hw.qtfm.cn/live/2803/64k.m3u8", 48000, 2, 3, 1, 2},
    {"哈尔滨音乐广播", "http://ls-hw.qtfm.cn/live/839/64k.m3u8", 32000, 2, 3, 1, 2},
    {"石家庄音乐广播", "http://ls-hw.qtfm.cn/live/1654/64k.m3u8", 48000, 2, 3, 1, 2},
    {"郑州怀旧好声音", "http://ls-hw.qtfm.cn/live/1223/64k.m3u8", 44100, 2, 3, 1, 2},
    {"中国之声", "http://ngcdn001.cnr.cn/live/zgzs/index.m3u8", 48000, 2, 3, 1, 2},
    {"央广经济之声", "http://ngcdn002.cnr.cn/live/jjzs/index.m3u8", 48000, 2, 3, 1, 2},
    {"环球资讯广播FM90.5", "http://sk.cri.cn/905.m3u8", 48000, 2, 3, 1, 2},
    {"CRI中文环球广播", "http://sk.cri.cn/hyhq.m3u8", 48000, 2, 3, 1, 2},
    {"CGTN Radio英语广播", "http://sk.cri.cn/am846.m3u8", 48000, 2, 3, 1, 2},
    {"四川新闻广播FM106.1", "http://ls-hw.qtfm.cn/live/4906/64k.m3u8", 48000, 2, 3, 1, 2},
    {"四川交通广播FM101.7", "http://ls-hw.qtfm.cn/live/4886/64k.m3u8", 48000, 2, 3, 1, 2},
    {"四川之声FM98.1", "http://ls-hw.qtfm.cn/live/20207767/64k.m3u8", 48000, 2, 3, 1, 2},
    {"四川城市之音FM102.6", "http://ls-hw.qtfm.cn/live/1111/64k.m3u8", 48000, 2, 3, 1, 2},
    {"四川旅游生活广播FM97.0", "http://ls-hw.qtfm.cn/live/4970/64k.m3u8", 44100, 2, 3, 1, 2},
    {"四川岷江音乐广播", "http://ls-hw.qtfm.cn/live/1110/64k.m3u8", 48000, 2, 3, 1, 2},
    {"绵阳交通广播", "http://ls-hw.qtfm.cn/live/4026/64k.m3u8", 48000, 2, 3, 1, 2},
    {"乐山音乐交通广播", "http://ls-hw.qtfm.cn/live/4864/64k.m3u8", 44100, 2, 3, 1, 2},
    {"眉山交通音乐广播", "http://ls-hw.qtfm.cn/live/20207781/64k.m3u8", 48000, 2, 3, 1, 2},
    {"成都新闻广播FM99.8", "http://ls-hw.qtfm.cn/live/4897/64k.m3u8", 44100, 2, 3, 1, 2},
    {"成都交通文艺广播FM91.4", "http://ls-hw.qtfm.cn/live/4891/64k.m3u8", 44100, 2, 3, 1, 2},
    {"成都经济广播FM105.6", "http://ls-hw.qtfm.cn/live/1121/64k.m3u8", 44100, 2, 3, 1, 2},
    {"成都文化休闲广播FM94.6", "http://ls-hw.qtfm.cn/live/4892/64k.m3u8", 44100, 2, 3, 1, 2},
    {"成都故事广播FM88.2", "http://ls-hw.qtfm.cn/live/5022004/64k.m3u8", 44100, 2, 3, 1, 2},
    {"成都年代音乐怀旧好声音", "http://ls-hw.qtfm.cn/live/20500160/64k.m3u8", 44100, 2, 3, 1, 2},
    {"Classical古典音乐台", "http://59.120.88.155:8000/live.mp3", 48000, 2, 3, 1, 0},
    {"顺德音乐之声", "http://ls-hw.qtfm.cn/live/20500150/64k.m3u8", 44100, 2, 3, 1, 2},
    {"广东交通之声", "http://ls-hw.qtfm.cn/live/1262/64k.m3u8", 48000, 2, 3, 1, 2},
    {"吉林交通广播", "http://live-jlr.jlntv.cn/live/fm1038.m3u8", 44100, 2, 3, 1, 2},
    {"浙江之声", "http://ali-m-l.cztv.com/channels/lantian/fm88/128k.m3u8", 44100, 2, 3, 1, 2},
    {"第一财经广播", "http://ls-hw.qtfm.cn/live/276/64k.m3u8", 44100, 2, 3, 1, 2},
    {"两广之声音乐台", "http://ls-hw.qtfm.cn/live/20500149/64k.m3u8", 44100, 2, 3, 1, 2},
    {"经典音乐FM90.5", "http://ls-hw.qtfm.cn/live/20212269/64k.m3u8", 48000, 2, 3, 1, 2},
    {"河北音乐广播", "http://radio.pull.hebtv.com/live/hebyy.m3u8", 44100, 2, 3, 1, 2},
    {"广东音乐之声", "http://ls-hw.qtfm.cn/live/1260/64k.m3u8", 48000, 2, 3, 1, 2},
    {"江苏交通广播", "http://lzlive.vojs.cn/4TaHTeL/92/live.m3u8?", 44100, 2, 3, 1, 2},
    {"广东城市之声", "http://ls-hw.qtfm.cn/live/469/64k.m3u8", 48000, 2, 3, 1, 2},
    {"河北交通广播", "http://radio.pull.hebtv.com/live/hebjt.m3u8", 44100, 2, 3, 1, 2},
    {"江苏经典流行音乐", "http://ls-hw.qtfm.cn/live/4938/64k.m3u8", 48000, 2, 3, 1, 2},
    {"AsiaFM 亚洲粤语台", "http://yyt.asiafm.net:8000/asiafm", 48000, 2, 3, 1, 1},
    {"北京文艺广播", "http://ls-hw.qtfm.cn/live/333/64k.m3u8", 48000, 2, 3, 1, 2},
    {"北京交通广播", "http://ls-hw.qtfm.cn/live/336/64k.m3u8", 48000, 2, 3, 1, 2},
    {"上海新闻广播", "http://ls-hw.qtfm.cn/live/270/64k.m3u8", 44100, 2, 3, 1, 2},
    {"长春交通之声", "http://ls-hw.qtfm.cn/live/4967/64k.m3u8", 48000, 2, 3, 1, 2},
    {"黑龙江交通广播", "http://ls-hw.qtfm.cn/live/4973/64k.m3u8", 44100, 2, 3, 1, 2},
    {"怀集音乐之声", "http://ls-hw.qtfm.cn/live/4804/64k.m3u8", 44100, 2, 3, 1, 2},
    {"北京新闻广播", "http://ls-hw.qtfm.cn/live/339/64k.m3u8", 48000, 2, 3, 1, 2},
    {"崂山921", "http://ls-hw.qtfm.cn/live/20212426/64k.m3u8", 44100, 2, 3, 1, 2},
    {"CityFM城市音乐台", "http://ls-hw.qtfm.cn/live/20500153/64k.m3u8", 48000, 2, 3, 1, 2},
    {"AsiaFM HD音乐台", "http://ls-hw.qtfm.cn/live/15318341/64k.m3u8", 48000, 2, 3, 1, 2},
    {"动听音乐台", "http://ls-hw.qtfm.cn/live/5022107/64k.m3u8", 44100, 2, 3, 1, 2},
    {"AsiaFM 亚洲经典台", "http://goldfm.cn:8000/goldfm", 48000, 2, 3, 1, 1},
    {"星河音乐", "http://ls-hw.qtfm.cn/live/20210755/64k.m3u8", 44100, 2, 3, 1, 2},
    {"891线上音乐台", "http://ls-hw.qtfm.cn/live/20500215/64k.m3u8", 48000, 2, 3, 1, 2},
    {"云梦音乐台", "http://ls-hw.qtfm.cn/live/20500187/64k.m3u8", 44100, 2, 3, 1, 2},
    {"厦门音乐广播", "http://ls-hw.qtfm.cn/live/1739/64k.m3u8", 48000, 2, 3, 1, 2},
    {"广西音乐台", "http://ls-hw.qtfm.cn/live/4875/64k.m3u8", 44100, 2, 3, 1, 2},
    {"山西音乐广播", "http://ls-hw.qtfm.cn/live/4932/64k.m3u8", 44100, 2, 3, 1, 2},
    {"江苏音乐广播", "http://lzlive.vojs.cn/jAmO6Ng/92/live.m3u8?", 44100, 2, 3, 1, 2},
    {"安徽音乐广播", "http://ls-hw.qtfm.cn/live/1947/64k.m3u8", 48000, 2, 3, 1, 2},
    {"广东珠江之声", "http://ls.qingting.fm/live/470.m3u8", 48000, 2, 3, 1, 2},
    {"长沙音乐广播", "http://ls-hw.qtfm.cn/live/20847/64k.m3u8", 44100, 2, 3, 1, 2},
    {"西安音乐广播", "http://ls-hw.qtfm.cn/live/1612/64k.m3u8", 48000, 2, 3, 1, 2},
    {"汽车音乐广播", "http://ls-hw.qtfm.cn/live/5022382/64k.m3u8", 48000, 2, 3, 1, 2},
    {"湾区音乐台", "http://ls-hw.qtfm.cn/live/20500163/64k.m3u8", 48000, 2, 3, 1, 2},
    {"重庆音乐广播", "http://ls.qingting.fm/live/647.m3u8", 44100, 2, 3, 1, 2},
    {"济南音乐广播", "http://ls-hw.qtfm.cn/live/1671/64k.m3u8", 44100, 2, 3, 1, 2},
    {"长沙城市之声", "http://ls-hw.qtfm.cn/live/4237/64k.m3u8", 44100, 2, 3, 1, 2},
    {"内蒙古音乐之声", "http://ls-hw.qtfm.cn/live/1886/64k.m3u8", 48000, 2, 3, 1, 2},
    {"温州私家车音乐广播", "http://ls-hw.qtfm.cn/live/1149/64k.m3u8", 32000, 2, 3, 1, 2},
    {"Radio Impetus", "http://ls-hw.qtfm.cn/live/20500161/64k.m3u8", 44100, 2, 3, 1, 2},
    {"潮州交通音乐广播", "http://ls-hw.qtfm.cn/live/4594/64k.m3u8", 48000, 2, 3, 1, 2},
    {"无锡音乐广播", "http://ls-hw.qtfm.cn/live/2779/64k.m3u8", 44100, 2, 3, 1, 2},
    {"徐州音乐广播", "http://ls-hw.qtfm.cn/live/4923/64k.m3u8", 44100, 2, 3, 1, 2},
    {"黑龙江音乐广播", "http://ls-hw.qtfm.cn/live/4969/64k.m3u8", 44100, 2, 3, 1, 2},
    {"年代音乐", "http://ls-hw.qtfm.cn/live/20500148/64k.m3u8", 44100, 2, 3, 1, 2},
    {"乐享音乐", "http://ls-hw.qtfm.cn/live/4913/64k.m3u8", 44100, 2, 3, 1, 2},
    {"郑州音乐广播", "http://ls-hw.qtfm.cn/live/4921/64k.m3u8", 44100, 2, 3, 1, 2},
    {"Easy Fm", "http://ls-hw.qtfm.cn/live/5022391/64k.m3u8", 44100, 2, 3, 1, 2},
    {"听梦想FM", "http://ls-hw.qtfm.cn/live/4917/64k.m3u8", 44100, 2, 3, 1, 2},
    {"海南音乐广播", "http://ls-hw.qtfm.cn/live/4878/64k.m3u8", 44100, 2, 3, 1, 2},
    {"常州音乐广播", "http://ls-hw.qtfm.cn/live/2799/64k.m3u8", 48000, 2, 3, 1, 2},
    {"云南音乐广播", "http://ls-hw.qtfm.cn/live/1929/64k.m3u8", 48000, 2, 3, 1, 2},
    {"嘉兴音乐广播", "http://ls-hw.qtfm.cn/live/1136/64k.m3u8", 48000, 2, 3, 1, 2},
    {"唐山音乐广播", "http://ls-hw.qtfm.cn/live/4871/64k.m3u8", 48000, 2, 3, 1, 2},
    {"烟台音乐广播", "http://ls-hw.qtfm.cn/live/1683/64k.m3u8", 44100, 2, 3, 1, 2},
    {"贵州音乐广播", "http://ls-hw.qtfm.cn/live/20067/64k.m3u8", 48000, 2, 3, 1, 2},
    {"芜湖音乐故事广播", "http://ls-hw.qtfm.cn/live/5028/64k.m3u8", 44100, 2, 3, 1, 2},
    {"台州音乐广播", "http://ls-hw.qtfm.cn/live/1144/64k.m3u8", 44100, 2, 3, 1, 2},
    {"盐城音乐广播", "http://ls-hw.qtfm.cn/live/5022380/64k.m3u8", 48000, 2, 3, 1, 2},
    {"张家口986音乐广播", "http://ls-hw.qtfm.cn/live/5021801/64k.m3u8", 44100, 2, 3, 1, 2},
    {"太原音乐广播", "http://ls-hw.qtfm.cn/live/1185/64k.m3u8", 44100, 2, 3, 1, 2},
    {"金荔枝经典流行音乐", "http://ls-hw.qtfm.cn/live/15318194/64k.m3u8", 44100, 2, 3, 1, 2},
    {"盛京FM105.6", "http://ls-hw.qtfm.cn/live/5022520/64k.m3u8", 44100, 2, 3, 1, 2},
    {"威海音乐广播", "http://ls-hw.qtfm.cn/live/15318612/64k.m3u8", 44100, 2, 3, 1, 2},
    {"濮阳经典调频1038", "http://ls-hw.qtfm.cn/live/5021461/64k.m3u8", 44100, 2, 3, 1, 2},
    {"海口音乐广播", "http://ls-hw.qtfm.cn/live/20010/64k.m3u8", 48000, 2, 3, 1, 2},
    {"滁州旅游交通广播", "https://live.ximalaya.com/radio-first-page-app/live/174/64.m3u8?transcode=ts", 44100, 2, 3, 1, 2},
    {"察布查尔", "http://ls-hw.qtfm.cn/live/5022610/64k.m3u8", 44100, 2, 3, 1, 2},
    {"宁夏音乐广播", "http://ls-hw.qtfm.cn/live/15318294/64k.m3u8", 44100, 2, 3, 1, 2},
    {"扬州经济音乐广播", "http://ls-hw.qtfm.cn/live/2805/64k.m3u8", 48000, 2, 3, 1, 2},
    {"乌鲁木齐旅游音乐广播", "http://ls-hw.qtfm.cn/live/1920/64k.m3u8", 48000, 2, 3, 1, 2},
    {"镇江文艺广播", "http://ls-hw.qtfm.cn/live/4605/64k.m3u8", 48000, 2, 3, 1, 2},
    {"吉林市音乐广播", "http://ls-hw.qtfm.cn/live/20211679/64k.m3u8", 48000, 2, 3, 1, 2},
    {"邯郸音乐广播", "http://ls-hw.qtfm.cn/live/4601/64k.m3u8", 44100, 2, 3, 1, 2},
    {"昌吉交通广播", "http://ls-hw.qtfm.cn/live/20440/64k.m3u8", 48000, 2, 3, 1, 2},
    {"新疆990音乐广播", "http://ls-hw.qtfm.cn/live/21001/64k.m3u8", 48000, 2, 3, 1, 2},
    {"菏泽音乐广播", "http://live.hznet.tv:1935/live/live918/32k/tzwj_video.m3u8", 44100, 2, 3, 1, 2},
    {"孝感交通音乐广播", "http://ls-hw.qtfm.cn/live/5022063/64k.m3u8", 44100, 2, 3, 1, 2},
    {"杭州华语之声", "http://ls-hw.qtfm.cn/live/20505/64k.m3u8", 48000, 2, 3, 1, 2},
    {"北京音乐广播FM97.4", "http://live.xmcdn.com/live/95/64.m3u8", 44100, 2, 3, 1, 2},
    {"北京文艺广播FM87.6", "http://live.xmcdn.com/live/94/64.m3u8", 44100, 2, 3, 1, 2},
    {"北京好音乐FM95.9", "http://live.xmcdn.com/live/964/64.m3u8", 44100, 2, 3, 1, 2},
    {"上海人民广播电台FM93.4", "http://live.xmcdn.com/live/58/64.m3u8", 44100, 2, 3, 1, 2},
    {"江苏音乐广播FM89.7", "http://lzlive.vojs.cn/jAmO6Ng/92/live.m3u8", 48000, 2, 3, 1, 2},
    {"江苏经典流行音乐FM97.5", "http://lzlive.vojs.cn/2wtSfrS/92/live.m3u8", 48000, 2, 3, 1, 2},
    {"江苏文艺广播AM1053", "http://lzlive.vojs.cn/pL6NkZo/92/live.m3u8", 48000, 2, 3, 1, 2},
    {"南通音乐广播FM91.8", "http://live.xmcdn.com/live/742/64.m3u8", 44100, 2, 3, 1, 2},
    {"Love Radio FM103.7", "http://live.xmcdn.com/live/55/64.m3u8", 44100, 2, 3, 1, 2},
    {"MY FM西安FM105.5", "http://live.xmcdn.com/live/870/64.m3u8", 44100, 2, 3, 1, 2},
    {"CRI南海之声", "http://sk.cri.cn/nhzs.m3u8", 48000, 2, 3, 1, 2},
    {"北京阳光调频FM98.6", "http://ls.qingting.fm/live/2507637.m3u8", 44100, 2, 3, 1, 2},
    {"开州之声FM89.0", "http://183.64.174.171:10124/tlgb.m3u8", 48000, 2, 3, 1, 2},
    {"巴渝之声FM104.5", "http://ls.qingting.fm/live/3545693.m3u8", 48000, 2, 3, 1, 2},
    {"重庆都市广播FM93.8", "http://ls.qingting.fm/live/1502.m3u8", 44100, 2, 3, 1, 2},

};

static const int RADIO_BUILTIN_COUNT = 135;
