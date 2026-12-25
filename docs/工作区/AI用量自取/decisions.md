# 方案对比与推荐（2026-12-22）

## 核心矛盾
1. 两家余额接口都是 **HTTPS + Bearer**，不能像天气/新闻那样降级成 `http://`（会泄露 API Key）。
2. 设备端历史上正是因 `WiFiClientSecure` 要 40KB 连续内部 SRAM 与电台 TLS 冲突而**全面弃用 HTTPS**。
3. 但 `src/radio.cpp` 已验证 IDF `esp_http_client` + `esp-tls` 能在此硬件上跑 HTTPS（HLS playlist），内存模型优于老 Arduino 封装 → **并非不可做，而是必须走这条已验证路径 + 守卫**。
4. `AI_FRESH_MS` 仅 3 分钟；若设备低频自取（5~15 分钟），需同步改保鲜期或区分数据来源，否则屏幕大部分时间显示「已过期」并退回 7 行新闻。
5. PC EXE 每 60s 推一次，与设备自取会互相覆盖 → 必须二选一或设优先级。

## 方案 A：完整集成到设备（替代 AI 用量 EXE）
- 设备用 `esp_http_client` 主动取两家余额，停掉 PC 的 AI 推送（Hermes/WorkBuddy 仍需 PC，或一并放弃）。
- 改动：新增 HTTPS 取数模块 + NVS 每日基线 + 调整 `AI_FRESH_MS` + 与 PC 推送互斥。
- 内存：静态 .bss < 2KB 可达；但每次查询有 **30~40KB 瞬时内部 SRAM** 的 TLS 开销，与电台 TLS 握手并发时有风险。
- 结论：能做，但**与「完全不影响播放」的诉求有张力**，且一旦 TLS 内存冲突复现，排障代价高。

## 方案 B（推荐）：离线兜底式自取
- **PC EXE 在线时**：维持现状，设备不自取 → 内存与现在完全一致、播放零影响、外观零变化。
- **PC 超过阈值（如 5 分钟）未推送时**：设备判定 PC 离线，才进入自取模式，每 10~15 分钟用 `esp_http_client` 查一次（带内存守卫 + 与电台 TLS 互斥），写入现有 `ai` 结构与显示层。
- 一旦 PC 恢复推送，设备立即退回被动模式，不再发 HTTPS。
- 优点：常态零开销；只在「用户没开 EXE」时才付 TLS 成本，正好覆盖「不想一直开 PC 程序」的场景；可加开关随时关闭自取。
- 代价：需增加「来源标记 / 保鲜期区分」逻辑，避免 PC 刚停 3 分钟就闪回 7 行新闻。

## 方案 C：不改固件，优化 PC 侧
- 保持 PC EXE 推送，仅把 AI 取数合并进已有 EXE（如让歌词 EXE 顺带推 AI），减少一个常驻进程。
- 优点：零固件风险、零内存增量。缺点：仍依赖 PC 开机运行 EXE，未满足「集成在设备」的目标。

## 决策
- 本轮**不改任何程序**（用户要求先出方案）。
- 若后续实施，推荐 **方案 B**；若用户明确要彻底摆脱 PC 依赖且接受 TLS 风险，再走方案 A，但必须先做「电台播放中并发 HTTPS」的独立内存压测。

## 2026-12-22 追加评估：播放已经常断流的前提下，方案 B 是否会加重？
**结论：会存在明确加重风险，不建议在断流未缓解前实施。**

证据（`docs/断流监控分析报告_20261217.md` + `src/radio.cpp` + `src/main.cpp`）：
1. 断流主因**不是内存**：断流期堆余最低 4,648,967 B，比全时段最低还高 +7,596 B；
   机制一是网络侧（DNS 失败、TCP connect errno=119、HLS 分片速率最低 4881 B/s、3001~3004ms 空窗）
   **+ 网络自愈重建 WiFi 造成第二次人为中断**；机制二是本机调度/写出停顿（最大 2010ms）。
2. 电台刻意全走明文 HTTP，靠「多条连接叠加带宽」对抗 CDN 按连接分档限速
   （`src/radio.cpp:1405-1417`），并明确「TLS 每个实例要 40KB 连续内部 SRAM，多连接放不下」；
   `radioTlsNew()`（`:1460-1475`）按需 new `WiFiClientSecure`、同一时刻仅允许一条 TLS。
3. 方案 B 的 HTTPS 会同时踩中三个敏感点：
   - **并发带宽**：新增外网 TLS 与电台多条 HTTP 连接抢 WiFi/lwIP；443 握手实测 1.2~4.1s 且经常失败。
   - **瞬时内存撞车**：断流时 radio 正要重连/握手 TLS，恰是「PC 离线→设备自取」触发的时刻，最易撞 40KB 连续块。
   - **WiFi 重建 panic 风险**：`main.cpp:6065-6097,6189` 连续 3 次自检失败即 `WiFi.disconnect+begin`，
     `:6230-6237` 明确记载「正在跑的 TLS 连接会被拆断 → 触发 panic 复位」。
4. 对照：明文小请求（新闻 7 行抓取）经实测**不是**断流原因（断流分钟 fetch_events 0.25 vs 正常 0.21）；
   但 HTTPS 握手不是明文小请求，不能据此推断安全。

**若将来仍要实施，必须先满足的硬门槛**：
① 与电台断流/重连/自愈状态严格互斥，且只在「连续稳定播放 ≥N 分钟」时才允许发起查询；
② 查询前检查 `heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)` 余量，不足即跳过本轮；
③ 做 2 小时基线 vs 2 小时自取的 A/B 对照（断流段数/时长、PCM 最低水位、SSL 失败、WDT），任一恶化即回退。
**更优先动作**：先按报告优先级 B（自愈不重建 WiFi）缓解断流，再谈设备自取；或维持方案 C（PC 推 AI，零设备风险）。

## 2026-12-22 17:45 回过头复评：断流已治理，方案 B 是否仍会扩大断流风险？
**背景变化**：本轮已完成「断流切台策略」改造并烧录实机（A/B 验证 + 5 分钟监控全绿：
欠载 0 / 静音 0 / I2S 超时 0 / 速率失配 0 / PCM 最低 90,112 B / 堆余最低 4.65 MB / DNS 失败 0 / 网络自愈 0）。
上一条「断流未缓解不建议实施」的前置条件已部分解除，需重新核对事实是否变化。

**复评结论：风险等级从「明确加重、不建议」下调为「仍然存在，但已可控、可实施**——
前提是严格遵守下面的 4 条硬门槛，否则结论不变。**

### 一、代码事实复核（本次重新逐行核对，含对 findings.md 的更正）

| 事实 | 证据 | 与旧记录的差异 |
|------|------|----------------|
| 电台主拉流**全走明文 HTTP(80)** | `src/radio.cpp:1425-1434` 注释「为什么用明文 HTTP 而不是 HTTPS」；`HttpStream.plain` 为默认成员 | 一致。但旧记录说「radio 已用 esp_http_client 跑 HTTPS playlist」不准确 |
| **esp_http_client 已被弃用**，主拉流改自研 HttpStream | `src/radio.cpp:2359-2363`「2026-12-13 改用自研 HttpStream（不再用 esp_http_client）」；`:309`「2026-12-12 修订：esp_http_client 已弃用于主拉流」 | **更正**：findings.md `:12` 的「已验证可用 HTTPS 路径 esp_http_client」需要修订。esp_http_client 仅在 HLS playlist 下载等处零星使用（`:2116`） |
| TLS 实例策略：**按需 new、用完 delete**，同一时刻仅允许 1 条 | `src/radio.cpp:1473-1483`「同一时刻只允许存在【一条】TLS 连接…secure 时按需 new 一个、用完 delete，绝不做成常驻单例」；`radioTlsNew()` `:1483` | 一致。**这条是方案 B 的核心约束：AI 自取的 TLS 会与电台的 TLS 抢同一个名额** |
| `WiFiClientSecure` 需约 **40KB 连续内部 SRAM** | `src/radio.cpp:1475-1477`「每个实例在 ssl_init() 时要【连续】申请约 40KB 内部 SRAM（整套 mbedtls context），内部 SRAM 只有 320KB 左右，抢不到连续块就报 "SSL - Memory allocation failed"」 | 一致 |
| 443 握手慢且常失败 | `src/radio.cpp:1479-1481`「80 端口握手只要 35~62ms，443 端口握手 1.2~4.1s 且经常失败」 | 一致。**这是方案 B 最硬的量化代价** |
| WiFi 重建会拆断正在跑的 TLS → panic 复位 | `src/main.cpp:6230-6237`「切 AP 时正在跑的 TLS 连接会被拆断 → 触发 panic 复位」；`radioWifiReassociateImpl()` `src/radio.cpp:3225+` 走 `WiFi.disconnect(false)` + `WiFi.mode(WIFI_STA)` + `WiFi.begin()` | 一致 |
| 电台自愈有「网络故障锁台不切台」语义 | `src/radio.cpp:3663-3680` | 一致 |

### 二、风险为什么比上一轮评估低

1. **触发窗口从「随时」收窄为「PC 离线时」**：方案 B 只在 PC 超过阈值未推送时自取。用户日常开着 EXE 时，设备**完全不发起 HTTPS**，与现状字节级一致 → 对「正常收听」零风险。
2. **断流主因已从「切台策略错误」改为「网络侧」**，而方案 B 的 HTTPS 只在**网络已判定恢复后**才发（需 DNS 探针通过），不与断流同时发生。
3. **今天 5 分钟基线显示网络侧完全健康**（DNS 失败 0、自愈 0、堆余 4.65 MB 稳定），说明设备在网络好时余量充足。
4. 旧评估里「并发带宽」风险的前提是「播放已经常断流」——该前提现在不成立。

### 三、仍然存在的风险（不可忽略）

1. **TLS 名额冲突（最高）**：电台若切到少数 HTTPS 直连台（如 stream.zeno.fm，`src/radio.cpp:3839` 走 `curSecure`），
   此时电台已持有一条 WiFiClientSecure；方案 B 再 new 一条 → 两条 40KB 连续块 = 80KB，
   而内部 SRAM 仅约 320KB 且要留给 WiFi → 有触发 "SSL - Memory allocation failed" 的可能，
   表现为**电台切台失败或音频中断**，正是用户最敏感的断流。
2. **443 握手 1.2~4.1s 且经常失败**：一次失败重试会占用 netTask 与 WiFi 通道数秒；连续两次可能把
   netTask 的 10 分钟轮询节奏拖歪，间接影响天气/新闻更新（不致命，但会累积）。
3. **WiFi 重建撞车**：若自取握手进行中恰好触发 `radioWifiReassociate()`（断流自愈路径），
   `WiFi.disconnect` 会拆断正在跑的 TLS → panic 复位（`src/main.cpp:6230-6237`）→ 设备重启。
   概率不高但后果最重（用户听感是「设备重启了」）。
4. **保鲜期语义冲突**：`AI_FRESH_MS = 180000`（3 分钟，`src/main.cpp:480-484`）远短于自取周期（10~15 分钟），
   不改则屏幕长期显示「用量数据已过期」并退回 7 行新闻（`src/main.cpp:5039-5055`、`5221-5227`）。

### 四、实施时必须遵守的 4 条硬门槛（缺一则风险回到上一轮结论）

1. **严格互斥**：自取前必须同时满足
   - 电台处于「已连接且稳定播放」状态（无 `g_fastFailReq`、无 `g_netHealState==1`、PCM 水位正常）；
   - 电台当前台**不是 HTTPS 直连台**（避免抢占唯一 TLS 名额）；
   - 距上次自取 ≥10 分钟，且距上次 WiFi 重建 ≥2 分钟（避开 panic 窗口）。
   任一不满足 → 跳过本轮，下个周期再试。
2. **内存守卫**：发起前检查 `heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)` ≥ 48KB，
   不足即跳过（`src/radio.cpp:669-673` 已有同类监控点可复用）。
3. **单条 TLS 串行**：自取用完立即 delete，绝不与电台 TLS 重叠；建议在 netTask 内独立小任务执行，
   不占 loopTask（`src/main.cpp:5044` 明确「DNS 探针/整页重绘禁止放 loopTask」）。
4. **保鲜期分离**：AI 数据增加「来源标记（PC 推送 / 设备自取）」，设备自取的数据用独立保鲜期
   （如 30 分钟），不与 PC 推送共用 3 分钟阈值，避免闪回 7 行新闻。

### 五、验证方法（实施后必做）

- **A/B 对照**：2 小时基线（不开自取）vs 2 小时自取，对比
  欠载增量 / 静音块 / I2S 超时 / PCM 最低水位 / 堆余最低值 / SSL 失败次数 / 断流段数与时长 / panic 次数。
  任一指标恶化即回退（方案 B 有开关，可一键关闭）。
- **最坏情况演练**：手动切到一个 HTTPS 直连台，同时触发自取，观察是否出现 SSL 分配失败或音频中断。

### 六、结论

- **现在实施方案 B 可以接受**，但必须带齐上面 4 条硬门槛，缺一条则维持「不建议」。
- 若追求**绝对零风险**，方案 C（PC 推 AI，或让歌词 EXE 顺带推 AI）依然是零固件风险选项；
  方案 B 的价值在于「用户不想一直开着 PC 程序」时设备仍能显示用量。
- **与方案 A 的关系**：方案 A（设备常态自取）风险显著高于 B（多一条「PC 在线就不自取」的短路），
  现阶段不建议直接上 A。

## 2026-12-22 18:00 最终方案（用户定稿）：AI 屏设备自取三模型用量

用户在方案 B 基础上进一步收窄并定稿。方案命名为**方案 D（AI 屏按需自取）**。

### 用户定稿的 5 条需求
1. 在 AI 用量屏（PAGE_AI）时，由设备自行获取三个模型用量。
2. 其他屏不动。
3. 切到网络电台页时，首先关闭自取。
4. PC 推送启动时，若设备正在 AI 用量屏，以 PC 推送为准。
5. Gemini 额度做成设备网页手填 + 存 NVS，设备自取时一并显示；未设置则空白显示。

### 与方案 B 的关系
方案 D 是方案 B 的**更严格版本**：把「PC 离线才自取」换成「**必须停在 AI 屏且电台没在播**才自取」，
并去掉「PC 离线」这个前置条件（改为与 PC 推送竞争、以 PC 为准）。
触发面比 B 窄得多 → 风险低于 B；同时覆盖了 B 无法覆盖的场景（PC 开着但没推 AI 用量时）。

### 需求 3 的实施修正（关键）
代码事实：**电台在任意页面都在后台播放**（`src/main.cpp:5854-5862`）。
只按「切到电台页」关闭，挡不住「在 AI 屏、后台电台正在播」这一最危险的组合。
→ **互斥判据统一用「电台没在播」**（`radioIsRunning()==false`），页面条件（`page==PAGE_AI`）作为第二条件。
→ 好处：不必实现「切页瞬间中断正在进行的自取」，只要每轮发起前检查即可，逻辑更简单更安全。

### 实施方案（5 个改动点）

| # | 位置 | 改动 | 说明 |
|---|------|------|------|
| 1 | `include/config_store.h` + `src/config_store.cpp` | 新增 `gemQuota`（Gemini 手填额度，String），NVS 键 `gemQuota` | 复用现有 configLoad/configSave 模式（`:23-25` 读、`:44-46` 写） |
| 2 | `src/main.cpp` 网页 | `pcConfigFormHtml` `:2846-2857` 增加「Gemini 额度」输入框；`handlePcConfigSave()` `:3222-3231` 读 `server.arg("gemQuota")`；`handlePcConfigGet()` `:3206` 回 `gemQuota` | 与现有 Key 表单同款；留空 = 未设置 = 空白显示 |
| 3 | 新增 `src/ai_fetch.cpp`（约 300 行） | 设备端 HTTPS 取 MiniMax + DeepSeek；`esp_http_client` + `esp-tls`；Bearer 认证；ArduinoJSON 解析 | 独立文件，不侵入 radio.cpp；不进 loopTask |
| 4 | `src/main.cpp` netTask `:6220+` | 每轮检查触发条件 → 满足则投递自取任务；任务用独立小 task（8KB 栈，core1，prio 低） | `main.cpp:5044` 纪律：DNS 探针/整页重绘禁止放 loopTask |
| 5 | `src/main.cpp` AI 数据层 | `AiState` 增加 `srcFromSelf`（0=PC推送 1=设备自取）；`aiIsFresh()` 按来源选保鲜期（PC 3 分钟 / 自取 30 分钟）；自取结果回填时不覆盖更新鲜的 PC 推送 | 满足需求 4 |

### 触发条件（全部满足才发起）
1. `page == PAGE_AI`
2. `radioIsRunning() == false`
3. 距上次自取 ≥ 10 分钟
4. 距上次 WiFi 重建 ≥ 2 分钟（避开 panic 窗口，`main.cpp:6230-6237`）
5. `heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) >= 48KB`（`radio.cpp:669-673` 有同类监控点可复用）
6. 该台不是 HTTPS 直连台（避免抢占唯一 TLS 名额，`radio.cpp:1473-1483`）
7. NVS 里 `dsKey` 或 `mmKey` 至少有一个非空
→ 任一不满足则跳过本轮，不重试到下个 10 分钟周期。

### Gemini 处理（需求 5）
- 无远程接口（`pc/push_k10.py:849`），靠网页手填 → NVS `gemQuota`。
- 自取时一并回填到 `ai.gemini.balance`。
- **未设置则空白显示**：`aiSetStr()` `:2681` 默认写 "--"，需为 Gemini 单独走「未设置 = 空串」分支，
  且 `renderAi()` `:5218-5250` 对空值不画占位符（避免出现 "--" 这种 PC 语义的占位）。
  → 实现上：Gemini 未设置时 `ai.gemini.balance[0]=0`（空串），`renderAi` 遇空串则该行留白。

### DeepSeek today_cost 的设备端复现
PC 端算法见 `pc/push_k10.py:733-756`。设备端需在 NVS 存当日基线（余额 + 日期），
首次采样返回 "--"，跨天或余额上升则重置基线。这是**每日首次自取返回 "--"** 的正常行为，不是 bug。

### 风险清单（按严重度）
| 风险 | 严重度 | 缓解 |
|------|--------|------|
| TLS 名额冲突（电台 HTTPS 直连台 + 自取各要 40KB 连续块） | 高 | 触发条件 6 排除；自取用完立即释放；自取任务与 radio 任务串行化 |
| 443 握手 1.2~4.1s 且常失败（`radio.cpp:1479-1481`） | 中 | 超时设 5s；失败即放弃本轮，不重试；不在 netTask 内阻塞 |
| WiFi 重建拆断 TLS → panic 复位（`main.cpp:6230-6237`） | 中 | 触发条件 4 避开窗口；自取任务可被中断标志取消 |
| 保鲜期语义冲突 | 低 | 改动 5 做来源分离 |
| Gemini 无远程数据 | 低 | 手填，未设置留白 |

### 验证计划
1. **编译验证**：`.bss` 增量 < 2KB，RAM 基线 189,412 B 不显著上升。
2. **功能验证**（AI 屏、电台停止）：串口日志确认两次接口都发起且解析成功；屏幕显示正确。
3. **互斥验证**：电台播放中在 AI 屏停留 ≥10 分钟 → 日志显示**零次**自取发起。
4. **优先级验证**：PC 推送后，AI 屏显示 PC 数据；等待自取周期后再看，仍是 PC 数据。
5. **回归验证**：2 小时基线 vs 2 小时带功能 A/B，对比欠载/静音/I2S 超时/PCM 最低/堆余最低/SSL 失败数。

### 执行顺序建议
1. 先做改动 1+2（Gemini 手填 + NVS），独立验证 → 风险最低、可单独回滚。
2. 再做改动 3+4（自取任务本体），先只取 DeepSeek（响应最简单，单一 JSON 字段）。
3. 最后做改动 5（保鲜期与来源标记）+ MiniMax + 完整验证。

---

## 2026-12-22 18:30 返工：撤回 radio 侧改动，从基线重做

### 为什么返工
用户质疑：「为何自取会和电台播放重建有关联。刚才不是说好，播放时关闭自取吗？」

核实后确认：**我确实改错了，而且是设计层面的错**，不只是判据写错。

第一版在 `src/radio.cpp` / `include/radio/radio.h` 加了三个接口：
- `radioCurrentIsHttps()` —— 判「当前台 URL 是 https」
- `radioNetHealTickMs()` —— 取上次 WiFi 重建时刻
- `g_lastWifiRebuildMs` —— 静态变量

**根本问题：这两件事都不需要问 radio。**

### 关键事实（本次核实）
1. `radioTryNetHeal()` 开头第一行就是 `if (!g_run) return false;`（`src/radio.cpp:3319`）
   → 电台侧的网络自愈**只在电台在播时**才可能触发。
2. AI 自取只在 `radioIsRunning() == false`（电台没播）时发起
   → **自取期间，电台侧根本不会重建 WiFi**。
3. 唯一可能在自取期间拆 WiFi 的是 `main.cpp` 自己的 `httpSelfCheck()`
   （2 分钟 DNS 探针，连续 3 次失败就 `radioWifiReassociate()`），
   而它**就在 main.cpp 里** → 重建时刻在 main.cpp 记即可，**不需要动 radio**。

### `radioCurrentIsHttps()` 为什么是错的
- 它判的是「当前选中台的 URL 是不是 https」，而电台没播时它根本不持有 TLS
  （`radioStop` → `httpClose` → `delete hs.tlsOwned` 已释放）。
- 所以它只在「电台已停、但当前台恰好是 https」时**白白拦住自取**，零保护作用。
- 正确做法：不需要这条判据 —— 「电台没播」已由 `radioIsRunning()` 保证，
  而电台没播时它不占 TLS 名额。多加一条只会误伤。

### 最终设计（返工后）
**radio.cpp / radio.h 零改动**（已用 `diff` 与 17:41 备份基线逐字节校验一致）。

| 改动 | 位置 | 说明 |
|------|------|------|
| 1 | `include/config_store.h` + `src/config_store.cpp` | `gemQuota` 字段 + NVS 键 `gemQuota` |
| 2 | `src/main.cpp` 网页表单/占位符/读写接口 | Gemini 额度手填 |
| 3 | `src/ai_fetch.cpp` + `include/ai_fetch.h`（新增） | HTTPS 自取，**不 include radio.h** |
| 4 | `src/main.cpp` `s_lastWifiRebuildMs` | 重建时刻记在 main.cpp（唯一触发点 httpSelfCheck 在此） |
| 5 | `src/main.cpp` netTask + AiState | 触发判据 + 来源标记 + 保鲜期分离 |

### 触发条件（返工后，6 条）
1. `page == PAGE_AI`
2. `!radioIsRunning()` ← 电台在播就不发起（**唯一必须问 radio 的判据**）
3. 距上次自取 ≥ 10 分钟
4. 距上次 WiFi 重建 ≥ 2 分钟（时刻来自 main.cpp 自己的 `s_lastWifiRebuildMs`）
5. `heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) >= 48KB`
6. NVS 里 `dsKey` 或 `mmKey` 至少一个非空

（删掉了第一版的「当前台不是 HTTPS 直连台」—— 它是误伤。）

### 编译结果
- 基线（17:41 备份稿，单独编译对照）：RAM 189,412 B / Flash 1,530,549 B
- 返工后：RAM 190,460 B / Flash 1,590,201 B
- **RAM 增量 +1,048 B < 2KB 红线 ✓**；Flash +59.7KB（esp_http_client + esp-tls 拉入）

### 教训
- **加接口前先问：这个信息真的只有对方有吗？** 本例中「WiFi 重建时刻」在
  radio.cpp 里也有，但自取真正需要的那个触发点在 main.cpp → 找错了主人。
- **判据要匹配真实资源占用，而不是表面特征。** 「当前台 URL 是 https」
  是表面特征；「此刻是否持有 TLS 实例」才是资源事实。而后者的等价条件
  （电台没播）已经被另一条判据保证了。
- 用户提「为何 X 和 Y 有关联」时，先做事实核实再回应 —— 本次核实结果是
  **用户对了，我错了**，且错的比预想更深（动了不该动的文件）。

---

# 2026-12-23 实机攻坚与收尾

## 背景
上一阶段实现了 AI 自取，但 MiniMax 始终解析失败（DeepSeek 能出，MiniMax 出不来），
且内部 SRAM 从 19KB 掉到 14KB，用户关心「内存怎么掉下去的」。

## 决策 1：流式解析取代响应体缓冲（删除 `s_body[1024]`）
- **做法**：`httpsGet` 改为返回 `HttpBodyStream`（继承 Arduino `Stream`），
  ArduinoJson 直接 `deserializeJson(doc, body)` 从 TLS 流里流式解析。
- **收益**：删除 1024 B `.bss`；消除 1024 B 截断上限；峰值内存不再随响应体增长。
- **代价**：必须实现 HTTP 分块/chunked 解析状态机（ArduinoJson 只认 JSON，不认 HTTP 框架）。

## 决策 2：实现 chunked 解码（MiniMax 的真根因）
- **实测证据**：PC 端真实 Key 直连 → DeepSeek 返回 `Content-Length: 133`，
  MiniMax 返回 `Transfer-Encoding: chunked`，解码后 body 990 字节。
- ★ **990 < 1023，没撞上 1024 上限** → 之前「缓冲区不够」的假设被证伪，
  真因是缺 chunked 解码 → 若继续加大缓冲区，只会白费内存。
- **实现**：`HttpBodyStream` 状态机 `S_CHUNK_SIZE / S_CHUNK_DATA / S_CHUNK_CRLF /
  S_TRAILER / S_LENGTH / S_CLOSE / S_DONE`，`raw_[128]` 放在栈上成员（不占静态内存）。

## 决策 3：ArduinoJson 注入 PSRAM 分配器
- `AiPsramAllocator : public ArduinoJson::Allocator`，`allocate` → `heap_caps_malloc(size, MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT)`，
  PSRAM 不足时兜底 `MALLOC_CAP_8BIT`。
- ★ **`reallocate(ptr, 0)` 必须返回 nullptr 且不释放 ptr**：
  ArduinoJson 的 `MemoryPool::shrinkToFit()` 语义是「返回 null = 放弃缩容，原内存仍归 slots_ 所有」。
  原实现释放了 ptr → `slots_` 悬垂 → `destroy()` 二次释放 → 崩溃。

## 决策 4：自取在 netTask 里同步执行（不新建任务）
- 原因：任务栈由 `pvPortMalloc` 分配 → 强制内部 SRAM 且要求**连续**块；
  实测自取时刻内部 SRAM 最大连续块仅 7,668 B → 8KB/12KB 栈任务创建必失败（pdFAIL）。
- 改为复用 netTask 已有的栈；netTask 栈 16384 → **14336**（回收 2048 B 内部 SRAM），
  并加回落链 `14336 → 12288 → 8192`，谁成功用谁。

## 决策 5：自取前内存快照 + `/api/diag` 纯 HTTP 诊断
- **约束**：不得再打开串口监视器（一开就 DTR/RTS 复位，复现不了现场）。
- 做法：新增 `/api/diag`（GET），返回内存分布 / netTask 栈水位 / AI 结果 / 未自取原因 /
  远程切页 `?page=` / 远程电台控制 `?radio=`。
- ★ **`handleDiag` 必须无副作用**：初版调用了 `aiRadioIdleStable()`（会改计时状态）、
  `aiFetchHeapOk()`（会刷串口）→ 改为直接读 `radioInfo().state` + `radioIsRunning()`、
  直接调 `heap_caps_get_largest_free_block`、直接算冷却时间。
- ★ **快照记录点必须与 `aiFetchMemDump()` 解耦**：`aiFetchMemDump()` 在开机 WiFi 初始化时也会被调用，
  若它顺手写快照会被开机数据覆盖 → 独立出 `aiFetchRecordPreSnapshot()`，只在自取发起前调用。

## 决策 6：诊断接口的 String 悬垂指针修正
- `server.arg("page").c_str()` 是**临时 String**，语句结束即析构 → 指针悬垂 → `strcmp` 读垃圾
  → 参数静默失效（表现为「切页没生效」）。
- 修法：先存具名 `String` 再取 `c_str()`。`?page=` 与 `?radio=` 两处都改。
  → 这是**通用的 Arduino WebServer 坑**，后续所有 `server.arg(...)` 用法都应遵守。

## 决策 7：自取判据保持不变（radio.cpp 依然零改动）
- 「电台在播就不自取」是硬约束，本次实测中 `/api/diag` 报 `radioBusy` 时自取被正确挡下，
  说明判据工作正常 → 用 `?radio=stop` 远程停电台即可放行，无需改 radio.cpp。

## 验收结果（2026-12-23 实机）
- 用户确认：**「切AI用量窗口，两个用量就成功显示出来了」**。
- 实测数据：DeepSeek `4.24 CNY`；MiniMax `67%`（5h=67 / 周=42 / 重置 2h28m / 4d6h）。
- 内存：自取前内部 SRAM 空闲 **18,316 B**（旧基线 14,384 B，**+3,932 B**）；编译 RAM 189,468 B（+64 B vs 189,404 B）。
- 稳定性：HTTP 探活 25/25 全通，uptime 单调递增 0~165 秒，**无自发重启**。

## 教训
- **先实测接口真实响应，再决定改什么。** 差一点就去加大缓冲区（+1KB 内存），
  而真因只是缺 chunked 解码 —— 证据（990 < 1023）推翻了假设。
- **自定义 allocator 必须严格实现「返回 null = 放弃」的语义**，否则 double-free。
- **诊断接口要无副作用**，否则「观察」本身会改变被观察的状态。
- **C++ 临时对象的生命周期陷阱在嵌入式里同样致命**，且症状极隐蔽（参数静默失效）。

---

# 2026-12-23 17:50 梳理与回退重做（用户要求）

## 触发
用户指出：「从昨天开始，为了完成自取任务，对程序做了太多修改，加了太多诊断和测试内容」。
要求：**回退到 `K10_断流切台策略改后_20261222_174133.zip`（17:41 基线），
再把最后的改动应用上去**，且**诊断快照日志一律不许进**。

## 关键事实
- 17:41 基线**完全没有** `ai_fetch.cpp/h` → 自取功能整体是新增的，不是修改既有功能。
- 基线 vs 昨天最终版：`main.cpp` +632 行、`radio.cpp` +15 行、
  `config_store.cpp` +7 行、`config_store.h` +6 行。
- 其中 `radio.cpp` 的 15 行**纯粹是一条错误注释的订正**（40KB 归因），零逻辑改动。

## 执行方式
不是「在旧文件上删改」，而是**从基线重新叠加**（保证无残留）：
1. 恢复基线的 `main.cpp` / `radio.cpp` / `config_store.cpp` / `config_store.h` / `platformio.ini`
2. `ai_fetch.cpp/h` 保留（新增功能），但**剔除全部诊断接口**
3. 把 26 个 diff hunk 逐个分类：**核心功能**重新叠加，**诊断内容**整块跳过

## 剔除清单（★ 全部不进最终代码）
| 剔除项 | 位置 | 说明 |
|---|---|---|
| `handleDiag()` 整块 | main.cpp（129 行） | 纯诊断接口 |
| `/api/diag` 路由 | main.cpp | 诊断接口注册 |
| `?page=` / `?radio=` 远程控制 | main.cpp | 诊断用（串口 `page` 命令已是等价入口） |
| `aiFetchMemDump()` | ai_fetch.cpp/h | 内存分布打印 |
| `aiFetchRecordPreSnapshot()` / `aiFetchPreSnapshot()` | ai_fetch.cpp/h | 自取前内存快照 |
| 串口 `aifetch` 强制自取命令 | main.cpp | 测试命令 |
| tick 心跳日志 | main.cpp | 每 30 秒打一行 |
| `aiLogSkip()` 跳过原因日志 | main.cpp | 诊断 |
| 栈水位打印 | main.cpp | 诊断 |
| WiFi 连接前后内存快照 | main.cpp | 诊断 |
| 成功路径日志（余额/耗时/key 长度） | ai_fetch.cpp | 调试输出 |

## 保留清单（★ 功能必需）
- `ai_fetch.cpp/h` 全部自取逻辑：chunked 解码、流式解析、PSRAM 分配器、TLS 路由准备
- `main.cpp`：自取判据 6 条、netTask 同步执行、`aiApplySelfFetch` 回填（含 PC 优先）、
  保鲜期分离（PC 3min / 自取 30min）、Gemini 留白、AI 屏提示语区分、
  `s_lastWifiRebuildMs` WiFi 守卫、`s_aiSelfCapable`、netTask 栈 12288→14336（带回落）
- `config_store.*`：`gemQuota` 字段与 NVS 读写
- `radio.cpp`：仅一条注释订正

## 保留的错误日志（有意为之）
`ai_fetch.cpp` 保留 **11 条失败路径日志**（DNS 失败 / TLS 握手失败 / HTTP 非 200 /
JSON 解析失败 / 响应缺字段）。理由：这些是**功能本身的一部分**，
没有它们设备取数失败时会完全静默，用户无从判断问题。
成功路径的日志全部删除。

## 验证结果
- 编译：RAM **189,444 B (57.8%)** / Flash **1,554,053 B (29.6%)**
  （比带诊断版少 24 B RAM / 6,656 B Flash）
- `/api/diag` → HTTP 404（确认移除）；`/api/health` 正常
- 用户目测确认「自取正常」
- 备份：`backups/K10_主页定稿_20261223_180038.zip`
  sha256 `e4e92205fa52f6bcb0e06dc3ec91c2ab4dfca38572916271c7df40c1816a01f6`
- 回退前的工作副本保存在 `backups/before_rollback_20261223/`（含 diff）

## 教训
- **诊断代码要一开始就放在独立文件或独立接口里**，否则事后清理成本高、易残留。
- 用户看到「改了很多」时，正确的反应是**从基线重做**，而不是在旧文件上打补丁 ——
  前者能保证「没有残留」，后者不能。

---

# 2026-12-23 电台屏 AI 块按来源显隐 + 自取节拍 3 分钟

## 用户需求（原话）
> 切到电台屏，如果电台未播放就持续更新用量并显示，电台一旦播放，就不再显示，
> 回归热搜热点 7 行，直到 PC 推送
> 播放中 PC 推送到达的逻辑完全不改。
> 自取 3 分钟。

## 关键依据：基线的「播放中 PC 推送到达」逻辑
用户要求先读 `backups/K10_断流切台策略改后_20261222_174133.zip` 确认。基线 `src/main.cpp`：
- `handleAi()` / `handleStatus()` → `parseAiDoc()` → `ai.updatedMs = millis()` → 无条件 `requestFullRedraw()`
- 渲染层只看时间：`aiIsFresh()` = `millis()-ai.updatedMs < AI_FRESH_MS(3min)`
- `drawRadioAiPair()`：`if(!aiIsFresh()) return;`
- `drawRadioNewsLines()`：`wide = !aiIsFresh();`
- **基线全程不看电台是否在播** → 播放中 PC 一推送，立刻切 3 行 + 画 AI 块

结论：这条路径**一行都不能动**。

## 最终规则表（新增的唯一规则）
| 数据来源 | 电台在播 | AI 块 | 新闻行数 |
|---|---|---|---|
| PC 推送 | 任意 | 显示 | 3 行（基线，不改） |
| 设备自取 | 否 | 显示 | 3 行 |
| 设备自取 | 是 | **不显示** | **7 行**（新增） |

实现：`radioAiBlockVisible()` 作为**单一事实来源**，
`drawRadioAiPair()` 与 `drawRadioNewsLines()` 的 `wide` 必须用同一个函数，
否则会开天窗（AI 块没了但 7 行也没出来）。

## 改动清单
- `include/ai_fetch.h`：`AI_FETCH_COOLDOWN_MS` 600000 → **180000（3 分钟）**
- `src/main.cpp`：`AI_SELF_FRESH_MS` 1800000 → **360000（6 分钟 = 2 个周期）**
- `src/main.cpp`：新增 `radioAiBlockVisible()` / `aiPcDataFresh()`
- `src/main.cpp`：`aiSelfFetchTick()` 判据①放宽为 `PAGE_AI || PAGE_RADIO`
- `src/main.cpp`：`aiSelfFetchTick()` 新增判据⑦「PC 数据仍新鲜 → 本轮不自取」
- `src/main.cpp`：`aiSelfFetchTick()` 跃迁检测改 **latch 语义**（修掉既有缺陷）
- `src/main.cpp`：`uiRadioTask` 新增「电台播放状态跃迁 → requestFullRedraw()」
- `src/radio.cpp`：**零改动**（沿用约定，全部走 `radioInfo()` / `radioIsRunning()` 只读接口）

## 频率选 3 分钟的依据
| 事实 | 位置 | 含义 |
|---|---|---|
| PC 推送默认 60 秒 | `pc/push_k10.py:919` | 自取快过 PC 就是浪费 |
| 实机推送间隔约 2 分 19 秒 | `pc/push_log.txt` | 实际比默认更慢 |
| 倒计时**无本地递减** | `ai_fetch.cpp:877` + `fmtResetShortCN` 纯字符串解析 | 刷新周期 = 倒计时误差上限 |
| 用量数值变化极慢 | DeepSeek 整数元 / MiniMax 整数百分比 | 1 分钟与 3 分钟取到的值大概率相同 |
| 一次自取 = 2 次 TLS 握手，netTask 内**同步**执行，最长约 16 秒 | `aiFetchRunInline` | 频率过高挤占天气/新闻轮询 |

→ 3 分钟：每天 960 次握手（1 分钟=2880，10 分钟=288），倒计时误差 ≤3 分钟。

## 顺带修掉的两个既有缺陷
1. **自取白跑**：旧逻辑下 PC 每 60 秒推送、保鲜期 3 分钟 → 设备每次自取的结果
   都被 `aiApplySelfFetch` 的「PC 优先」判定丢弃 → 白打 2 次 TLS 握手。
   修法：发起**之前**就判「PC 数据仍新鲜 → 本轮不发起」。
2. **跃迁被吞**：旧代码在函数开头无条件更新 `s_aiLastSeenPage`，
   若该轮因「电台不满足空闲 5 秒」提前 return，跃迁信号永久丢失
   （曾实测：切到 status 再切回 AI，`lastFetchMs` 不更新）。
   修法：latch 语义（`s_aiEnterPending`），条件满足才消费。

## 验证结果
- 编译：RAM **189,444 B (57.8%)** / Flash **1,554,213 B (29.6%)**（+160 B Flash）
- 已烧录（`upload_port = COM13`），设备 IP 192.168.1.101 恢复正常
- 用户目测确认「一切正常」
- 备份：`backups/K10_电台屏AI块按来源显隐_自取3分钟_20261223_184643.zip`
  - **19,170,378 B（19.2 MB）/ 1601 文件** / sha256 `fb54bbd78cbe3012f40071c537552e51e2809608669229520c0c612624cd8088`
  - 打包口径复刻旧包 `K10_主页定稿_20261223_173738.zip`（17.7 MB / 1577 文件）：
    顶层只取 `.gitignore README.md docs include partitions.csv pc platformio.ini src tasks tools` + 根目录 *.md；
    排除 `.pio` `backups` `.tmp_diff` `logs` `pc/run` `*.exe` `tools/ffmpeg*.zip`
  - 与旧包比对：缺失 0 项，新增 24 项均为当前工作目录的运行时产物（抓包样本 / 日志）
- 全仓库 grep 诊断关键词：源码零残留（仅命中 helix AAC 第三方库的编译器 pragma）

## 教训
- **改动基线行为前必须先读基线**：用户要求「播放中 PC 推送到达的逻辑完全不改」，
  而基线的这条逻辑是「完全不看电台状态」—— 不读基线就只能靠猜，
  很容易误判成「播放中也要隐藏 AI 块」而破坏基线。
- **两个必须用同一判据的渲染点要抽成单一函数**：
  `drawRadioAiPair()`（画 AI 块）与 `drawRadioNewsLines()`（画新闻行）
  一旦判据不同步就开天窗。
- **「先判断再动作」比「动作后丢弃」省**：PC 优先判定放在发起前，
  每天省下 2×(推送频率/自取频率) 次 TLS 握手。

## 2026-12-23 电台状态标志与实际流水对齐 + AI 屏播放中提示语

### 需求（用户原话）
- 「按最低风险修改这个遗留。」（遗留条目：radio 状态标志与实际流水脱节 —— `radio` 命令报「已停止」但实际在下载）
- 「播放中切到AI用量屏，显示"用量数据已过期，请重新推送"，建议此时提示词改为"网络电台正在播放中，用量数据暂停推送"」

### 根因（走查 src/radio.cpp）
电台有**两套真值**，都不等于「数据面事实」：

| 真值 | 变量 | 含义 |
|---|---|---|
| 状态机标志 | `g_state`（radio.cpp:900） | 控制面意图（谁调用了 stop） |
| 播放总开关 | `g_run`（radio.cpp:880） | 会话是否存活 |
| 实际拉流 | **（原本缺失）** | 此刻 socket 是否还在下载 |

`radioStop()` 会**立刻**把 `g_state` 置成 `RADIO_IDLE`，但它只给拉流任务发【作废信号】
（`g_run=false` + `g_gen++`），**并不等它退出**。拉流任务要等当前这次阻塞调用返回才发现作废，
期间 socket 还在下载。不可中断的阻塞点（实测耗时）：

- `getaddrinfo` 阻塞式 DNS ≈14 s（`radioResolveAll`，radio.cpp:3004；耗时见 radio.cpp:2497 注释）
- TLS 握手 `setTimeout(3)` ≈3 s（radio.cpp:1497）
- TCP connect = 3 s（`RADIO_CONNECT_TIMEOUT_MS`，radio.cpp:302）
- `httpRead` 单次读 = 1 s（`RADIO_SOCK_READ_MS`，radio.cpp:293）

HLS 抽签路径更糟：`hlsFetchSegmentAdaptive` 最多抽 8 次签（`HLS_ROTATE_MAX`），
而 `g_run` 只在**每次抽签之前**才检查一次（radio.cpp:2493）→ 最坏可累积到几十秒。

### 修法（刻意选最低风险的一档）
**不动任何控制流**，只补一个「事实标志」并让**状态文字**如实反映：

1. `src/radio.cpp` 新增 `static volatile bool g_fetchActive = false;`（radio.cpp:919）
   - 置位：拉流任务外层 `if (!g_run) continue;` 之后（radio.cpp:3463）=「正在拉流」
   - 清零三处：模拟流模式（3468，模拟不联网）、HLS 会话作废出口（3801）、
     MP3 主路径收尾（4561，所有连接 httpClose 之后）
2. `radioStateText()`（radio.cpp:6765）RADIO_IDLE 分支细化：
   `g_run` 为真 →「播放中」；否则 `g_fetchActive` →「停止中」；否则「已停止」
3. `include/radio/radio.h` 的 `RadioInfo` 加 `uint8_t fetching`（radio.cpp:6818 填充）
4. `src/main.cpp` 的 `radioStateCn()`（main.cpp:5911）同步同一套口径
   —— 运行状态浮层与 `radio` 命令不再一处说「停止中」一处说「已停止」

**为什么不动 `radioStop()` 的置位时机**（把 IDLE 落定推迟到拉流任务真正退出属于方案 ①，风险更高）：
拉流任务若异常未退出，状态会永久卡在 PLAYING/停止中 → 用户看到「播放中」却没声音，
比现在更糟。本次只让**文字**说真话，不改**控制**。

### AI 屏提示语
`renderAi()`（main.cpp:5420）的 `!aiIsFresh()` 分支：电台播放中时显示
「用量数据已过期，请重新推送」是误导（真实原因是**设备端自取被抑制**，PC 推送其实照常工作）
→ 改为「网络电台正在播放中，用量数据暂停推送」。

- 只在 `ai.valid`（已有数据但过期）时改；`ai.valid=false` 的分支原样保留
  （「未配 API Key，请在设备网页配置」不能被「电台在播」掩盖）
- 字宽核对：汉字 12 px（`fontW16`），19 字 = 228 px，起点 x=6，屏幕 320 → 放得下
  （`drawText16` 另有 `fitText` 兜底截断）

### 验证
- 编译：RAM **189,444 B (57.8%)**（未变）/ Flash **1,554,433 B (29.6%)**（+220 B）
- 已烧录（COM13），`/api/health` 返回 `ok:true`，IP 192.168.1.101
- 打包口径与历史基线包逐项比对：**1601 文件，缺失 0 / 新增 0**
- 备份：`backups/K10_电台状态标志对齐_AI屏播放中提示_20261223_185733.zip`
  - **18,912,202 B（18.0 MB）/ 1601 文件**
  - sha256 `07b33c0f6de8c1f9d1d3d03e20fd9d93a666ff5b0f222ca048fcbb3a2de77d54` / CRC 全通过
- **待用户目测**：① 电台播放中 + 串口 `aexp` 注入过期数据 → AI 屏应显示新文案；
  ② 串口 `rstop` 瞬间 `radio` 命令可能显示「停止中」（窗口 ≤1 s，多数来不及看）

### 顺带完成
- `tools/make_backup.py` 重做为**精确顶层清单**口径（原来整工程 walk 会打进
  `tools/ffmpeg*.zip` 两个 83 MB 的构建期尾包 + `.tmp_diff/` + `logs/`），
  并内置打包后 CRC 自检。todo 里「重做备份 zip」这条待办同时关闭。

### 教训
- **状态机标志不等于事实**：只要存在「异步作废 + 不可中断阻塞调用」的组合，
  状态标志就必然会在事实之前落定。要么让事实参与决策，要么让文字如实反映事实。
- **两处显示同一状态必须共用一套口径**：本次差点出现
  「串口命令说停止中、屏幕浮层说已停止」的新矛盾 —— 改一处必须找齐另一处。
