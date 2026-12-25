# 代码事实清单（2026-12-22，只读）

## 断流机制（12-17 报告，147 分钟监控）
- 可听断流 5 段 / 490s / 7.22%，平均 25.7 分钟一次。
- 机制一（网络侧）：DNS 失败 + TCP connect errno=119 + 分片速率最低 4881 B/s + 3001~3004ms 空窗 → PCM 环空 → 欠载；**网络自愈重建 WiFi 造成第二次人为中断**。
- 机制二（本机调度）：14:01~14:10 无任何网络错误，playlist 滑动停滞（13:50~14:13 只下载 `5/5` 一片，每分钟重复下载 6~9 次）→ MP3 窗口周期性枯竭 → 写出侧等数据（空闲峰值 2010ms）→ 补静音块。
- 内存可排除：断流期堆余最低 4,648,967 B，比全时段最低还高 7,596 B。
- 新闻 7 行抓取不是触发器（断流分钟 0.25/样本 vs 正常 0.21，无差异）；整页重绘是后果，且已隔离到 core0 `uiRadioTask`（~260ms），loopTask render 段仅 6.4ms/2s。

## 12-18 已落地的自愈修复（不要重复劳动）
- `radioDnsProbe()`：自写 UDP DNS 查询 + `MSG_DONTWAIT`，不碰 lwIP 全局 DNS 状态位，不阻塞 30s。
- `httpSelfCheck()`（`src/main.cpp:6113-6205`）：2 分钟探一次 / 连续 3 次失败才动手 / 重建失败 5 次才重启 / 连续 2 次修不好 → 30 分钟长冷却。
- 掉线又回来 / IP 变了 → loopTask 自动 `server.begin()` 重开 HTTP 监听。
- 实测：静置 8 分钟零误重建；故障注入全链路命中；PC 侧 45 次采样 http=200。
- `radioWifiReassociate()`（`src/radio.cpp:3263`）有 `g_reassocBusy` 重入保护，两个调用方互斥。

## 仍存在的触发链（本次要核对）
- `radioTryNetHeal()`（`src/radio.cpp:3276`）：退避 8s→16s→30s，调用 `radioWifiReassociate()`（**仍会拆 WiFi**）。
- 触发点：WiFi 未连接 `:3392`、HLS 播放列表取不到 `:3449`、HLS 分片下载失败 `:3600`、兜底连接失败 `:3623`、所有接入点不可达 `:3893`、手动 `:6722`。
- 判据：`g_dnsFailCount >= RADIO_DNS_FAIL_THRESHOLD(3)` 或 `WiFi.status() != WL_CONNECTED`。
- `radioTryNetHeal` 与 `httpSelfCheck` 是**两个独立入口**，都有拆 WiFi 能力；前者退避更短（8s 起）。

## 12-22 实时采集（已完成，16:56~17:04）
- 串口 COM13，115200，`tools/mon_radio.py` 被动采集，92 个样本。
- 启动时刻 16:56：欠载=0、静音块=373（累计）、PCM=245760B、堆余=4.54M、产出 45.6kHz vs 实写 48.0kHz、写空闲 max=1~2ms（正常）。
- 全程欠载增量合计 353、静音块增量 353、I2S 超时 0、PCM 最低 0、堆余最低 4,455,759 B（内存依然可排除）。
- 用户反馈「刚才两次断流，分别发生在我启动歌词 exe 和切台」精确对齐后：

### 时间线 A（16:59:45 ~ 17:00:52，约 55s 静音）
- `16:59:45/48/51/54` 连续 4 次 `TCP connect 失败 broadcast.tx.xmcdn.com:80 errno=119`（每次 3000ms 超时）；同时 `[aqi] try0=-11 read Timeout`、`try1=-1 connection refused`、`try2=-1` → 上游网络整体劣化，早于歌词 EXE 启动（17:00:04.5 建锁）。
- `17:00:00` PCM=0（16:59:45 尚有 376832B ≈ 4.3s 库存）；`17:00:03` 写任务 `★ 连续静音 6001 ms → 请求快速切台`（`g_fastFailReq=1`）。
- `17:00:07/21/35/49` 4 次 `DNS 预解析失败（累计 1~4 次）`，每次间隔约 14s —— `hlsFetchSegmentAdaptive` 卡在 `httpOpen()`→`radioResolveAll()`→`getaddrinfo()` 的 ~14s 超时上；`g_dnsFailCount` 每次 +1。
- `17:00:22` `[WiFiUDP.cpp:185] endPacket(): could not send data: 12` + `[mdns] discover reply -> 192.168.1.101`：歌词 EXE 的 `k10.local` 探测失败后走 `find_device(cached_ip=None)`，发 UDP 广播 + /24 网段 254 个单播包，设备端 UDP 发送 ENOMEM；`device_ip.txt` 直到 `17:00:56` 才落盘（探测耗时约 50s）。
- `17:00:50` `g_dnsFailCount=4 >= 3` → `[radio] ★ HLS 分片下载失败 → 判定为网络故障，锁定当前台并自愈` → `radioTryNetHeal` 拆 WiFi 重建；`17:00:51` `[net] ★ 网络已恢复：DNS 链路正常（21474852ms）` —— RTT 明显是 32 位微秒截断溢出。
- `17:00:52` `radioTryFastSwitch()` 才终于消费掉 17:00:03 的请求：`★★ 断流快速切台（连续静音 55099 ms，第 15 次）` → 切到中国之声，恢复播放。

### 时间线 B（17:01:40 ~ 17:01:55，约 353 个欠载块）
- 切到中国之声后为 AAC-TS 85KB/片（约 6s 音频，需 ≥14KB/s），CDN 反复降到 4~11KB/s 触发「换连接重抽签」，`17:01:50` PCM=0，`17:01:55` 欠载 +353（约 8s），`17:01:52` 该片耗时 13079ms（6525 B/s）。属上游 CDN 限速长尾。

### 三条放大链（可修）
1. **快速切台检查点不可达**（`src/radio.cpp:2467` / `:3526`）：`radioTryFastSwitch()` 只在分片循环开头与外层检查，DNS 单次 ~14s × 8 次重抽签期间请求被压 49s。
2. **DNS 探针 32 位计时溢出**（`src/radio.cpp:3119`）：`uint32_t t0 = esp_timer_get_time()` 在开机 71.6 分钟（2^32 us）后错位，日志 `21474852ms` 即铁证；当前设备已运行 7 小时，探针等待窗口失效。
3. **PC 歌词 EXE 启动探测冲击**（`pc/k10_stream_lyrics.py:1473`）：`find_device(cached_ip=None)` 每次启动发 254 个 UDP 单播包 + mDNS，耗时约 50s；而 `device_ip.txt` 已存在且 `find_device` 本身支持 `cached_ip`。

## 12-22 修复后 A/B 实机验证（17:14~17:17）
- 固件编译 RAM `189404 → 189412` B（+8 B），烧录 `Hash of data verified`；歌词自检 27/27。
- **DNS 探针 32 位溢出修复实证**：自愈日志 RTT 由异常 `21474852ms` 变为 `16ms`。
- **开机自愈**：17:14:37 开机后 3 秒内 DNS 连续失败 3 次 → 17:14:40 `radioTryNetHeal` 重建 WiFi → 17:14:42 恢复（DNS 16ms），17:14:45 采样率确认、欠载 0。属开机 DNS 未就绪竞态，自愈 2 秒收敛。
- **PC 侧探测修复实证**：`resolve_device()` 耗时约 50s → 1.20s（直连 `device_ip.txt`）；新 EXE 17:16:20 启动 → 17:16:25 完成设备探测（5s），设备端全程无 `WiFiUDP endPacket errno=12`、无 mDNS 突发。
- **触发 A（启动歌词 EXE）**：17:16:20~17:17:00 欠载增量 0、PCM 241~364KB、堆余 4.69~4.71M、DNS 失败 0、自愈 0。
- **触发 B（切台 `rnext`）**：17:16:45 下发 → 17:16:53 采样率确认 44100Hz、分片下载完成、欠载 0；恢复约 8 秒（正常切台缓冲），无 DNS 失败、无自愈、无快速切台兜底。
- 待观察：≥15 分钟静置是否出现自然断流复发。

## 2026-12-24 代码事实（只读，为 A2/B3 提供依据）

### 「降低新闻热搜 7 行优先级」为何无效
- 7 行只在**整页重绘**时绘制（`src/main.cpp:5543-5546` 注释：局部擦除区只到 y=184，不覆盖 AI 面板 185..243）
- 整页重绘已隔离到 core0 `uiRadioTask`（prio 2，`src/main.cpp:5513-5524`）
- 音频链路 fetch/decode/write 全在 core1（prio 5/5/7），core0 上 lwIP 优先级 18~23 可随时抢占
  → **物理隔离已就绪，降渲染优先级收益≈0**

### 抓取层的既有互斥先例
| 抓取 | 互斥判据 | 位置 |
|---|---|---|
| `quoteFetch()` | `radioIsRunning() \|\| radioFetchActive()` → 电台忙时降级到纯 http 源 | `src/main.cpp:1906-1910` |
| `aiSelfFetchTick()` | 电台**稳定空闲 ≥5 秒**才发起 | `src/main.cpp:7019-7037` |
| `newsFetch()` | **无任何判断**（12-24 修改前） | `src/main.cpp:2825` |

### 撞车的定量瓶颈
- lwIP DNS 解析表：`DNS_TABLE_SIZE = 4`（`tools/lwip_rebuild/esp-lwip/src/include/lwip/opt.h:1130`）
- `DNS_MAX_SERVERS = 3`（`lwipopts.h:320`）、`CONFIG_LWIP_MAX_SOCKETS=16`（SDK sdkconfig:1824）
- `PBUF_POOL_SIZE = 16`、`MEMP_NUM_PBUF = 16`（`esp-lwip/src/include/lwip/opt.h:585,411`）→ 全协议栈仅 16 个 pbuf
- 电台并行抽签连接最多 4 条（`RADIO_PAR_CONN_MAX 4`）→ 电台自己就能占满 DNS 表
- 一轮 `newsFetch()`：新浪 20KB/6s（`fetchCappedStream`）+ 60s tip 4KB + 知乎 16KB 兜底 + 热搜 3 源 fallback
  = 解析 4~6 个域名、建 4~6 条新 TCP 连接

### B3 可用的判据（已存在于代码中，无需新增状态）
- `g_lastDataMs`：最后一次真正收到音频数据的时刻
  - 更新点：`src/radio.cpp:2684`（直连）/ `3774`（HLS 分片）/ `4090`
- `g_state`（`volatile uint8_t`，`src/radio.cpp:900`）可无锁读取；
  `RadioState` 已区分 `RADIO_CONNECTING`（建连接中 → 会做阻塞式 DNS）vs `RADIO_PLAYING`（稳定 → 不撞车）
- `radioInfo()` 会 `xSemaphoreTake(g_fifoLock, portMAX_DELAY)` → netTask 不可调用
  → 新增无锁接口 `radioState()`（`src/radio.cpp` / `include/radio/radio.h`）

### 12-24 实测暴露的耦合缺陷（已修）
- `quoteFetch()` 内部 TLS 握手可阻塞 3 分钟（20:47:29 打 `fetch:` → 20:50:27 才打 `got=`）
  → 开机首轮把 `newsFetch()` 排在 `quoteFetch()` **之前**（明文 http 快，鸡汤后抓）
- 初版 A2 避让条件写成「电台正在播放」→ 电台一直播放就一直让路 → **播放期间新闻永不更新**（违背用户本意）
  → 改为「电台**正在新建连接**」才让路
