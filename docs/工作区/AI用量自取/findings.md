# 调研事实清单（2026-12-22，只读）

## 固件端（src/main.cpp / src/radio.cpp / include/）
- AI 数据结构：`AiProv` `src/main.cpp:470`（8 个定长 char 字段）、`AiState` `:471-478`、全局 `ai` `:490`。
- `/api/ai`：`handleAi()` `:2762-2777`，body ≤2048B，`deserializeJson` → `parseAiDoc(root["providers"])` → `requestFullRedraw()`；路由 `:6364`。
- 字段映射：`parseAiDoc()` `:2709-2733`（balance / today_cost / requests / tokens / interval_remaining_pct / weekly_remaining_pct / interval_reset_in / weekly_reset_in）。
- `AI_FRESH_MS = 180000UL`（3 分钟）`:480-484`，`aiIsFresh()` `:492-495`；过期后 `:5039-5055` 强制整页重绘恢复 7 行新闻，AI 屏显示「用量数据已过期/等待 PC 推送」`:5221-5227`。
- 显示层：电台页底部 MINIMAX/DEEPSEEK 双块 `:4850-4853`、告警着色 `:5188-5216`、AI 三屏 `renderAi()` `:5218-5249`。**固件内无任何主动查询 AI 用量的代码**（`api.deepseek` / `minimaxi.cn` 在 `src/` 零命中）。
- Key 已在设备 NVS：`include/config_store.h:12-15` 定义 `dsKey/mmKey/gmKey`；`src/config_store.cpp:14-51` `configLoad/configSave` 用 Preferences 读写；Web 表单 `src/main.cpp:2841-2862`，`/api/pcconfig` `:3206-3230`。默认只回 `hasDs/hasMm/hasGm` 掩码，带 `confirm=1` 才回明文。
- HTTPS 现状：`src/main.cpp:5,8` 包含 `WiFiClientSecure.h`/`HTTPClient.h`，但 `:49-53` 明确注释「本文件不再使用 HTTPS」，全局只有 `static WiFiClient plainClient` `:53`；天气/新闻/热搜全部强制 `https://`→`http://`（`:1337-1345,1382-1385,1416-1424,1821-1822`）。
- 原因：`WiFiClientSecure` 构造内嵌 mbedtls 需约 **40KB 连续内部 SRAM**，握手 `mbedtls_ssl_setup` 再要 32KB in/out 缓冲 → 与电台 TLS 争内存报 `"SSL - Memory allocation failed"`（`:49-53,1337-1341`，实机复现 3 次）。
- **已验证可用的 HTTPS 路径**：`src/radio.cpp:68-82` 直接链接 IDF `libesp_http_client.a / libesp-tls.a` 用 `esp_http_client` + `esp-tls`（缓冲策略与内存复用优于老 Arduino 封装）；证书 `radioCertAttach()` `:2923-2930` 优先 `arduino_esp_crt_bundle_attach`，失败降级 `g_tlsNoVerify`。HLS playlist 下载仍用 `esp_http_client`（`:2116`）。
  - ★★ **2026-12-22 17:50 更正（影响方案选型）**：`esp_http_client` 已**弃用于主拉流**，
    `src/radio.cpp:309`「2026-12-12 修订：esp_http_client 已弃用于主拉流」、`:2359-2363`
    「2026-12-13 改用自研 HttpStream（不再用 esp_http_client）」。
    → 设备端自取 AI 用量若走 HTTPS，**不能复用主拉流的 HttpStream**（那是明文优先的音频流实现），
      应单独用 `esp_http_client` + `esp-tls`（HLS playlist 下载那条路径证明它在本机能跑 HTTPS）。
- 内存守卫：`radioAllocBuf()` `src/radio.cpp:684-702` 优先 PSRAM、内部 SRAM 仅当 >96KB 才允许回退；`:669-673` 监控 `heap_caps_get_free_size(MALLOC_CAP_INTERNAL)` 与 `largest_free_block`。
- 任务/栈：`loopTask` 8KB（`:4474`）、`netTask` 12KB/prio1/core1（`:6429`）、`uiRadioTask` 8KB/core0（`:6294`）；电台 fetch 16KB/prio5/core1、decode 32KB/prio5/core1、write 16KB/prio7/core1（`:136-146,207-209,241-243`）。
- 成文纪律：大缓冲走 PSRAM、播放期间不做 free（`radio.cpp:60-62`）；`getString()` 峰值≈2×响应体，「堆要留给电台解码」（`main.cpp:1808-1813`）；整页推屏 ~260ms 必须避开 core1 音频链路（`:4967-4995,5801-5807`）；DNS 探针/整页重绘禁止放 loopTask（`:5044,6090-6103`）。
- netTask 轮询（`main.cpp:6220-6267`）：每轮 `fetchWeather()`，每 10 分钟按 `hour*6+min/10` 游标 `quoteFetch()+newsFetch()`，内层 `6×10s` 休眠 + `httpSelfCheck()`（2 分钟节流 `:6125-6129`）。
- 设备在线健康：`http://192.168.1.101/api/health` → fw 1.5.2、ap=false、k10.local；本次只读未取 heap 详细数值。

## PC 端（push_quote_ai.py / push_k10.py / k10_http.py）
- EXE 入口：`pc/push_quote_ai.py:367,701-702`，默认每 60s 一轮（`DEFAULT_LOOP_SEC=60` `:57`）；打包 `tools/build_push_exe.py:20,36-56`。
- DeepSeek：`GET https://api.deepseek.com/user/balance`，`Authorization: Bearer {KEY}`（`pc/push_k10.py:38,767-769`）；解析 `balance_infos[0].total_balance` → `"%.2f CNY"`（`:770-778`）。`today_cost` 是本地算：当日首次余额作基线，跨天/充值重置（`:736-756`）；5h/周窗口、requests、tokens 为 `"--"` 占位（`:782-785`）。
- MiniMax：`GET https://www.minimax.cn/v1/token_plan/remains`，`Authorization: Bearer {KEY}`（`:39,802-804`）；`model_remains[]` 优先 `model_name=="general"`（`:805-814`）；取 `current_interval_remaining_percent`（5h 剩余%）、`current_weekly_remaining_percent`（周剩余%）、`remaining/total_points` → 余额文本、`remains_time/weekly_remains_time` 毫秒倒计时经 `_fmt_dur` 格式化（`:700-716,815-831`）。
- Gemini 无 HTTP 请求，纯本地配置/统计（`:849-857`）。
- 推送：`POST /api/ai` `{"providers":{"minimax":{...},"deepseek":{...},"gemini":{...}}}`（`push_quote_ai.py:635-636`；`push_k10.py:969`）；或合并 `POST /api/status`（`:861-871,972-973`）。
- Key 来源：`get_key()` = 环境变量 > `secrets.json`（`push_k10.py:76-78`）；EXE 固定 `%APPDATA%\K10Push\secrets.json`（`push_quote_ai.py:124-138`）；设备网页填 → NVS → exe `GET /api/pcconfig?confirm=1` 拉回（`push_quote_ai.py:307-364`）。每用户独立。
- AI 取数核心约 120 行（`:700-858`），全 Python 标准库 `urllib`，无第三方依赖。
- **不可移植部分**：Hermes（本机 `hermes` CLI + `~/.hermes/config.yaml`，`:537-643`）与 WorkBuddy（读 `~/.workbuddy` sqlite/jsonl，`:130-534`）数据源全在 PC 本机。

## 2026-12-22 17:50 补充事实（AI 屏设备自取方案所需）
- **页面状态机**：`src/main.cpp:58` `enum Page { PAGE_HOME=0, PAGE_AI, PAGE_STATUS, PAGE_RADIO, PAGE_COUNT }`；
  `page` 是 `volatile int`（`:524`），core1 写、core0 读。
  切换入口：`onASingle()` `:5853` `page=(page+1)%PAGE_COUNT`；电台页 A 单击回首页 `:5849`；
  串口 `page` 命令 `:6483-6491`。
- **★ 电台在任意页面都在后台播放**：`src/main.cpp:5854-5862` 明确「电台的播放状态【与页面无关】，切页不改变它」；
  `onBLong()` `:5926` 让用户在任意页面长按 B 起播/停止。→ 自取互斥必须用 `radioIsRunning()`，
  不能只看 `page`（`radioIsRunning()` 定义于 `src/radio.cpp:6715`，`radio.h:73` 已导出）。
- **AI 数据结构与写入**：`AiProv` `:470`（8 个定长 char 字段）、`AiState` `:471-478`（含 `valid`/`updatedMs`/三家 `AiProv`）、
  全局 `ai` `:490`。`parseAiDoc()` `:2709-2733` 开头 `memset(&ai,0,...)` 后整体填充
  → **PC 推送天然覆盖设备自取结果**（满足「以 PC 推送为准」），但需额外来源标记防止
  「慢到的自取结果覆盖新推送」。`aiSetStr()` `:2681` 统一处理 null→"--"。
- **保鲜期**：`AI_FRESH_MS 180000`（3 分钟）`:484`，`aiIsFresh()` `:492-495`；
  过期后 `renderAi()` `:5221-5227` 显示「用量数据已过期，请重新推送」；
  电台页 AI 块过期则让位给 7 行新闻 `:4837-4848`（`:5058` 另有跃迁检测重绘）。
  → 设备自取周期 10~15 分钟 > 3 分钟，必须做**来源分离的保鲜期**。
- **显示层**：`renderAi()` `:5218-5250`，三家各一块（MINIMAX 3 行、另两家 2 行），块高 56/34/34；
  电台页 AI 块 `:4850+` 只画 MINIMAX/DEEPSEEK 两块。
- **设备端已有的 HTTP 基础设施**：`main.cpp:53` `static WiFiClient plainClient`（全局单例），
  天气/新闻/热搜/AQI 全部走明文 `http://`（`:1337-1345,1382-1385,1416-1424,1821-1822`），
  由 `netTask` `:6220+` 驱动。**设备端目前没有任何 HTTPS 代码**（本文件即要新增的部分）。
- **API Key 已在设备 NVS**：`include/config_store.h:12-15` `dsKey/mmKey/gmKey`；
  `src/config_store.cpp:23-25` 读、`:44-46` 写；网页表单 `main.cpp:2846-2857`（`pcConfigFormHtml`）、
  `handlePcConfigGet()` `:3206-3220`（默认只回 has* 掩码，`confirm=1` 才回明文）、
  `handlePcConfigSave()` `:3222-3231`；路由 `:6379-6380`。
- **Gemini 无远程接口**：`pc/push_k10.py:849-856` 明确「Gemini API 不提供剩余额度，此处为本地统计/手工配置」，
  数据来自 `cfg.get("gemini_quota")` 等本地配置项 → 设备端必须靠网页手填（用户已定此方案）。
- **PC 端 today_cost 算法**（设备端需复现）：`deepseek_today_cost()` `pc/push_k10.py:733-756`
  —— 当日首次采样存基线返回 "--"；跨天重置基线；余额增加（充值）时重置基线并返回 "--"。
  MiniMax 无绝对余额，`balance` 用 `remaining`/`total_points` 或 5h 百分比（`:818-821`）。
- **断流治理成果（今天落地，已烧录验证）**：欠载 0 / 静音 0 / I2S 超时 0 / 速率失配 0 /
  PCM 最低 90,112 B / 堆余最低 4.65 MB / DNS 失败 0 / 网络自愈 0（5 分钟监控 61 样本）。
  → 新功能必须以「不劣化这些指标」为验收线。

## 硬约束（来自用户与交接文档）
- 内存红线：`.bss` 增量 < 2KB；基线 RAM 57.8% / 189,404 B；内部 SRAM 需为 WiFi/TLS 保留 40KB 连续块；loopTask 栈 8KB。
- 用户要求：「尽量少占内存、完全不影响播放」「不能影响现有成果、外观、特别是内存紧张」。

---

## 2026-12-23 实机验证阶段的关键事实

### ★ MiniMax 失败的真正根因（PC 端真实 Key 实测确认）
- DeepSeek `https://api.deepseek.com/user/balance` → 响应带 **`Content-Length: 133`**（非 chunked）。
- MiniMax `https://www.minimax.cn/v1/token_plan/remains` → 响应带 **`Transfer-Encoding: chunked`**，
  解码后 body 仅 **990 字节**。
- 旧实现把 chunk 框架（`1e3\r\n{...}\r\n0\r\n\r\n`）连同 body 一起喂给 ArduinoJson
  → 首字符非 `{` → `InvalidInput`。
- ★★ **990 < 1023，没有撞上 `AI_FETCH_BODY_MAX=1024` 的截断上限**
  → **根因是「缺 chunked 解码」，不是「缓冲不够」**。此前把精力放在加缓冲区上是错的方向。

### HTTP chunked 传输编码格式（已实现于 `HttpBodyStream`）
`chunk-size[;ext]\r\n` + `chunk-data` + `\r\n`，以 `0\r\n` + trailer + `\r\n` 结束。

### ArduinoJson 7.4.3 关键事实（逐文件核实）
- `ARDUINOJSON_ENABLE_ARDUINO_STREAM=1` → `deserializeJson(doc, stream)` 命中
  `Reader<Stream>` 特化（`ArduinoStreamReader.hpp`）。
- `Reader::read()` → `stream_->readBytes(&c, 1)`（框架注释明确：不要用 `stream_->read()`，它忽略 timeout）。
- `JsonDocument(Allocator* alloc = DefaultAllocator::instance())` → **explicit**。
- `MemoryPool::shrinkToFit` → `alloc->reallocate(slots_, slotsToBytes(usage_))`，
  语义是「返回非空才替换，返回 null 表示放弃缩容，原内存仍归 slots_ 所有」。
  → 自定义 allocator 的 `reallocate(ptr, 0)` **必须返回 nullptr 且不释放 ptr**，
    否则 `slots_` 成悬垂指针 → `destroy()` 二次释放 → 崩溃。
- `ARDUINOJSON_POOL_CAPACITY=128` / `INITIAL_POOL_COUNT=4` / `AUTO_SHRINK=1`。

### 框架 WiFiClientSecure 事实
- `read(uint8_t*, size_t)`：`avail<=0` → 返回 **-1**（不是 0）。
- `available()` → `data_to_read()` → 主动调 `mbedtls_ssl_read(&ctx,NULL,0)` + `mbedtls_ssl_get_bytes_avail()`（会拉数据）。
- `setTimeout(uint32_t seconds)` → `_timeout = seconds*1000`；
  **仅当 `sslclient->socket >= 0` 时才设 `SO_RCVTIMEO`** → connect 前调用无效。

### ★★ 一个隐蔽的 C++ 坑（本次实际踩到）
`server.arg("page").c_str()` —— `server.arg()` 返回**临时 `String`**，
语句结束即析构，`c_str()` 成为悬垂指针 → `strcmp` 读到垃圾 → **参数静默失效**。
修法：先 `String x = server.arg("page");` 再 `x.c_str()`。
→ 影响 `/api/diag` 的 `?page=` 与 `?radio=` 两个参数（一度以为切页逻辑有 bug）。

### 实机测量数据（`/api/diag`，2026-12-23）
| 项 | 旧基线（logs/tls_ab.log） | 改造后 |
|---|---|---|
| 自取前内部 SRAM 空闲 | 14,384 B | **18,316 B**（+3,932） |
| 内部 SRAM 最大连续块 | 7,668 B | 7,668 B（未变，被 lwIP 32768×2 切碎） |
| 自取后内部 SRAM 空闲 | — | 15,188 B（TLS 已释放，仍高于旧基线） |
| PSRAM 空闲 | — | 4,972,295 B |
| netTask 栈水位 | — | 4,984 B（14336 栈下） |
| 编译 RAM | 189,404 B | 189,468 B（+64 B） |

### 内存回收的来源分解
1. 删除 `static char s_body[1024]` → 回收 **1024 B** `.bss`（同时消除 1024 B 截断上限）。
2. netTask 栈 16384 → 14336 → 回收 **2048 B** 内部 SRAM（栈按 `MALLOC_CAP_INTERNAL` 连续分配）。
3. ArduinoJson 内存池注入 PSRAM 分配器 → 池落到 PSRAM，不再蚕食内部 SRAM。
→ 三项合计约 3,072 B，与实测 +3,932 B 的差额来自 PSRAM 路由释放的内部 SRAM 碎片。

---

## 附录：PhoneBox 的环形进度 + 燃耗预测（可借鉴性调研，2026-12-24）

### 事实（来源：phoneboxpc.com / GitHub ersinkoc/phonebox）
- PhoneBox = 把闲置安卓手机变成电脑桌面面板（电脑端 .NET Agent + 手机端 Kotlin/WebView）。
- **音乐是电脑本机的播放**（典型 SPOTIFY 磁贴：封面/歌名/歌手/进度/播放暂停切歌/音量），
  手机只读信息 + 发控制指令；**网络电台（internet radio）是另一个独立组件**（日常工具类）。
  → 架构与本工程相反（本工程是 ESP32 自己拉 HLS/AAC 流），**只能借鉴表现形式，不能照搬架构**。
- AI 额度用**圆环（ring）**呈现 Claude/Codex 的 5h 窗口与周限额，并给燃耗预测文案
  `At this pace: full in 4 d 1 h`、`On pace / Plenty left` —— **本地估算**（读本机会话记录推速度）。

### 本工程的硬约束（决定「能借鉴成什么样」）
| 事实 | 值 | 出处 |
|---|---|---|
| 屏幕 | **240×320 竖屏**（不是手机宽屏） | `src/main.cpp:34-35` |
| 已有圆形积木 | `drawDisc(cx,cy,r,color)`，逐行 fillBitmap | `src/main.cpp:758` |
| AI 屏版块几何 | MINIMAX y=162 h=56（3 行）／DEEPSEEK y=222 h=34／GEMINI y=260 h=34，宽 232 | `renderAi()` |
| MINIMAX 数据 | 5h 剩余% / 周剩余% / 两个重置时间 | `ai.minimax` |
| DEEPSEEK、GEMINI 数据 | 只有**余额 + 今日消费 + 请求数 + Token**，**没有总额度** | `AiProv` |
| 自取节拍 | 设备自取 3 分钟冷却；netTask 10 分钟档；PC 推送 60 秒一次 | `aiSelfFetchTick()` |

### 结论
1. **圆环技术上可行**：`drawDisc` + 背景色内圆即可挖成环；建议按 `sCellBuf` 那种做法在 RAM 里拼一张
   RGB565 小位图 → **一次 `canvasDrawBitmap` 上屏**（避免上百次 drawBitmap 调用）。
2. **尺寸必须缩到「迷你环」**：直径 22~28px、环心放 1~2 位数字。
   PhoneBox 那种 60~80px 的仪表盘在 240px 宽屏上放不下：三环 × 3 家 = 排不下，且会挤掉已定稿的三行文字排版。
3. **数据缺口**：DEEPSEEK / GEMINI 只有余额、没有上限 → 画不了「已用占比」；
   若要画，需照 Gemini 手填额度机制再加一个「总额度」手填项（NVS + 网页表单）。
4. **燃耗预测可行**：需时间序列 —— 每次自取/推送记一条 `(时刻, win5h%, winWeek%, balance, today)`，
   RAM 环形缓冲 16 条即够，算下降速率后出「按此速度 N 天用完 / 余额可用 N 天」；
   两次采样无变化时显示 `--`。注意周窗口会重置 → 跨窗口做差会得到错误速率，需按 `resetWeek` 归零处理。

### 未决（用户 2026-12-24 未选）
- 环形放哪一屏、画几个（AI 屏每家一个？只 MINIMAX 双环？电台页 AI 块是否也加？）
- 速率预测是否本次一起做
→ **本次未改任何 UI 代码**（AI 屏与电台页排版是 2026-12-15 用户定稿第三轮，不擅自动）。

---

## 2026-12-24 AI 屏新布局（用户定稿，已实现）

### 用户定稿的取舍
| 决策点 | 定稿 |
|---|---|
| 环的归属 | **只给 MINIMAX 画环**（DEEPSEEK/GEMINI 没有上限额度 → 画不出占比，即方案 C） |
| 环的口径 | 翻成 **用量% = 100 − 剩余%**（越空越安全），颜色三级区分 |
| 环的位置 | **重排下半屏**：MINIMAX 占左 1/2（上下两个大环），右 1/2 上下堆 DEEPSEEK / GEMINI |
| GEMINI | **未填额度也把栏目画出来**（不再留白） |
| 环心内容 | 两行：**用量 + 百分比** |
| DEEPSEEK 行 | 余额 / 今日 / 请求+Token 三行 **+ 来源与更新时刻** |
| GEMINI 空态 | 显示「余额 --」 |
| 电台页 | **PAGE_RADIO 的 AI 块不动** |
| 速率预测 | **不做**（用户明确「预测就不做了」） |

### 实现要点（`src/main.cpp`）
- 新增绘图积木 `drawRingGauge(cx,cy,pct,arc,track,bg)`：51×51 RGB565 小位图 → 一次 `canvasDrawBitmap`
  （Canvas 无逐像素 API，`drawDisc` 只能画实心圆 → 必须自己拼环）。
  静态缓冲 `sRingBuf[51*51*2]` = **5202 B .bss**（一次性，无运行时分配）。
  角度：正上方为 0，顺时针增长；`pct<0` 表示无数据，只画轨道。
- 新增 `aiColorUsage(th, usePct)`：`<40%` 主题色 / `40~70%` 警告色 / `>=70%` 危险色。
  ⚠ 与电台页用的 `aiColor5h/aiColorWeek`（**剩余%口径、低值告警**）是两套，互不影响。
- ~~`AiState` 新增 `uint32_t updatedUnix`（墙钟 UNIX 秒）~~ → 已随「自取 hh:mm」行一起删除（见下方「被用户定稿删掉的两处」）。
- ~~新增 `fmtAiClockCN()`（UNIX 秒 → `hh:mm`）~~ → 同上，一并移除。

### 澄清：「播放中 AI 用量还显示」这件事（2026-12-24 用户提问 → 确认保持现状）
用户问：「现在 AI 用量屏即使播放状态也显示，之前的逻辑是播放时就退出 AI 显示，
但现在发觉即使播放，AI 用量显示也未影响播放。」—— 核对代码后确认：**用户观察正确**，
且这是基线行为。关键是要把【显示】和【取数】分成两层看：

| 位置 | 判据 | 播放中的表现 |
|---|---|---|
| `renderAi()`（AI 用量屏 PAGE_AI） | 只看保鲜期 `aiIsFresh()`，**从不判 `radioIsRunning()`** | 一直正常显示（基线） |
| `radioAiBlockVisible()`（电台页里的 AI 块） | `src/main.cpp:560`：`ai.srcFromSelf && radioIsRunning()` → 隐藏 | 只有**自取数据**退让（让位给 7 行新闻）；**PC 推送数据照常显示** |
| `aiSelfFetchTick()`（设备端自取） | `src/main.cpp:6960`：`aiRadioIdleStable()`（电台稳定空闲 ≥5 秒） | 播放中**完全不自取** |

- 「显示」零成本：AI 屏只是画控件 + 一次上屏，**不影响播放**（用户观察成立）。
- 「取数」有代价：设备端自取走 HTTPS，mbedtls 握手要 ~40KB 连续内部 SRAM，
  与电台解码抢连续块 → 实机复现过 3 次 `"SSL - Memory allocation failed"`
  → 这才是「播放中完全不自取」的真正原因。
- 播放中数据过期的提示语按来源区分（`renderAi()` 内）：
  PC 来源 → 「用量数据已过期，请重新推送」（3 分钟保鲜期）；
  自取来源 → 「网络电台正在播放中，用量数据暂停推送」（6 分钟保鲜期）。

**决策（用户 2026-12-24 明确）**：保持现状，不改这三层判据。

### 几何（AI 屏下半屏 y=162..294）—— ★ 2026-12-24 用户四轮定稿后
```
左栏 MINIMAX x=4..119           右栏 x=122..235（竖条3px + 文字间隙6px）
  MINIMAX                       DEEPSEEK  y=162..233
   ○ 环1 cy=207 (5h)             DEEPSEEK
     5h窗口 剩2时35分              余额 31.44元      ← 第二行，带「元」
   ○ 环2 cy=261 (周)              今日 0.00元
     周窗口 剩4天23时              请求 -- Token --
                                GEMINI   y=236..293
                                 GEMINI        手填额度
                                 余额 --
                                 网页 /setup 修改
```
- 左右两栏**各占 1/2**（左 116px / 右 114px，中间 2px 间隔；此前右栏比左栏窄）。
- 环：**外径 52（外半径 26）/ 环宽 7** → 内径 38；环心 x=34。
- 环心两行：都是 16px 库字体（字号不变），**行距 12px**（原 16px），整组**居中在环心**：
  `用量` y=cy-13（字框 cy-13..cy-2）、`百分比` y=cy-1（字框 cy-1..cy+12）→ 两框中点 = cy。
  ★ 修正记录：初版 cy-14 / cy-2 实机看下来整组偏上 1px → 整体下移 1px。
- 环右侧标签：**两行都左对齐**，起点 x=62（环右缘 60，间隙 2px），可用宽 58px；
  最坏值「剩2时11分」「剩4天23时」= 57px → 「分」字仍然顶到板块右边界（结束于 x=119）。
  （中途试过「时长右对齐到板块右边界」，用户定稿改回左对齐——右对齐会随数值长短左右跳。）

### ★ 16px 库里【数字是 7px 宽】（不是 6px）—— 一个会吃掉字的坑
- `fontW16()` 对 ASCII 查 `ASCII_GetInterval(c, ASCII_12_A)`，**数字步进是 7px**，
  小数点是 3px；而 CJK 恒为 12px。
- 后果：「剩2时35分」= 12 + 7 + 12 + 7 + 7 + 12 = **57px**，不是按 6px 估的 54px。
  原标签可用宽只有 56px → 实机看到最后的「分」被裁掉 1px。
- 修法：时长**右对齐**到板块右边界 + 左右栏各占 1/2 → 可用宽 58px，余量 1px。
- 教训：算排版宽度一律用 `fontW16()` 实测，不要按「ASCII 6px」手估。

### 12px 点阵字库新增「用」字（2026-12-24，已回退但字库保留）
- 曾试过把环心「用量」改成 12px → **与 16px 百分比行重叠**（12px 字框 cy-13..cy-2
  与 16px 百分比字框 cy-7..cy+8 在 dy=-7..-2 相交）→ 已按用户定稿回退 16px。
- 字库改动保留：`tools/gen_hintfont.py` 的 `CHARS` 末尾追加「用」→ 重新生成 `include/hintfont.h`。
  末尾追加保证既有字符下标完全不变（diff 验证：只多 1 个字宽项 + 1 行字形数据）。
  旧字库备份：`backups/hintfont.h.bak_20261224_加用字`。


### 被用户定稿删掉的两处（避免留下死代码）
1. DEEPSEEK 的「自取 hh:mm」行 → 删；连带 `AiState.updatedUnix` 字段与 `fmtAiClockCN()` 一并移除
   （`updatedMs` 是 millis，算不出钟点；既然不显示时刻，就不必存墙钟时间戳）。
2. DEEPSEEK 标题行右对齐余额 → 改到**第二行**并带单位（`fmtBalanceCN` 已把 CNY 改成「元」）。

### 排版诊断
新增串口命令 `ailay`（只读、不改逻辑）打印各行实际像素宽 vs 可用宽，
用于在烧录前核对是否越界（与既有 `rlay` 同一套路）。
实机核对（2026-12-24）：环心 '用量'12px=24 / 百分比 '100%'=30 / 内径38 / 环宽7；
环右标签限 56（最坏 45）；右栏文字区 95（DS '请求 -- Token --'=84、'余额 100.00元'=77、
GM '网页 /setup 修改'=89、'GEMINI'+'手填额度'=87）→ **全部不越界**。


