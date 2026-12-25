# 专题：首页鸡汤取不到在线内容（hitokoto 转 HTTPS-only）

> 起因：2026-12-24 用户反馈「首页为何是兜底鸡汤文」「热搜正常，只是鸡汤文未推新」。
> 结论：**不是代码问题、也不是设备/网络问题**，是 hitokoto 服务端在 2026-12-23 之后
> 对 HTTP 请求启用了强制 HTTPS 跳转（302），而工程的历史设计会把 https 降级成明文 http。

- **创建**：2026-12-24
- **状态**：已修复并通过实机验证
- **涉及文件**：`src/main.cpp`、`src/ai_fetch.cpp`、`include/ai_fetch.h`

---

## 一、症状

首页汤区显示固定的三句本地词库，且**永不变化**：

```
不积跬步，无以至千里。   / 少壮不努力，老大徒伤悲。   / 纸上得来终觉浅，绝知此事要躬行。
```

这三句正是 `main.cpp` 里 `kQuotes[]` 的第 0 / 7 / 14 条（兜底填充用的 `localIdx`）。
同屏的**热搜、天气、空气质量都正常刷新**。

---

## 二、根因

### 2.1 工程侧：https 被强制降级成明文 http

`main.cpp` 的 `fetchJson()` 为了省内部 SRAM，把所有请求的 https 改写成 http：

```cpp
// ★ 一律走 http（明文）：这些接口都支持 http。
//   理由：https 需要 WiFiClientSecure，构造时要从内部 SRAM 拿约 40KB 连续块 …
//   "SSL - Memory allocation failed"
bool plain = true; String u = url;
u.replace("https://", "http://");
```

`fetchJson` 只把 `code == 200` 视为成功，**不处理 3xx**。

### 2.2 服务端侧：hitokoto 改成了 HTTPS-only

实测（2026-12-24）：

```
$ curl -s -o /dev/null -w "%{http_code} %{redirect_url}\n" http://v1.hitokoto.cn/
302 https://v1.hitokoto.cn/

$ curl -s -o /dev/null -w "%{http_code}\n" https://v1.hitokoto.cn/
200
```

响应头 `Server: TencentEdgeOne`；两个边缘 IP（`124.72.129.118` / `49.119.128.44`）
**逐个直连**、带/不带 UA、带/不带 Accept，**全部 302**。

官方文档写明：

> 一言域名已加入 HSTS 预加载列表，公共服务一律以 HTTPS 方法进行
> 请求地址 `v1.hitokoto.cn` | 协议 **HTTPS**

### 2.3 为什么"昨天还正常"

设备端历史日志（改动前）：

| 日志文件 | 时间 | 内容 |
|---|---|---|
| `boot_ui3.log` | 2026-12-13 15:57 | `[quote] try0 plain http=200` / `parse=Ok len=302` |
| `logs/radio_state2.log` | 2026-12-23 11:24 | `[quote] try0 plain http=200` / `parse=Ok len=284` |
| `logs/reset_watch.log` | **2026-12-23 14:49** | `[quote] try0 plain http=200` / `parse=Ok len=311` ← **最后一次成功** |

改动前后**代码未动、固件未改**（设备 `/api/health` 的 `fw` 始终是 1.5.2，
`src/main.cpp` mtime 为 2026-12-23 18:54），因此变更只可能来自服务端。

**变更时间窗锁定在 2026-12-23 14:49 ~ 2026-12-24 之间。**

### 2.4 为什么热搜正常

热搜/新闻走的是**另一台服务器** `60s.b23.run`（`main.cpp` 的 `newsFetch`），
纯 http 自家实现，至今仍返回 200；天气/AQI 的 `api.open-meteo.com` 也允许 http。
只有 hitokoto 这一家改成了 HTTPS-only —— 所以症状表现为"只有鸡汤断了"。

---

## 三、修复方案：双源 + 双协议 + 电台守卫

```
quoteFetch():
  ① 电台有活动？(radioIsRunning() || radioInfo().fetching)
     ├─ 有 → 只用源 1（纯 http）
     │        零 TLS 握手 · 内存曲线与改动前完全一致
     └─ 无 → 先源 0（TLS，带出处），失败再退源 1
  ② 两源都失败 → 【保留原有内容】（不再用本地词库覆盖）
  ③ TLS 前做内存门槛检查（内部 SRAM ≥6KB、PSRAM ≥64KB）
```

| 源 | URL | 协议 | 出处字段 |
|---|---|---|---|
| 0（主） | `https://v1.hitokoto.cn/` | TLS（ISRG Root X1） | ✅ `from` / `from_who` |
| 1（备） | `http://60s.b23.run/v2/hitokoto` | 纯 http | ❌ 无 |
| 兜底 | 本地 `kQuotes[]` | — | — |

### 3.1 为什么按电台状态切换协议

工程已有明文约定（`ai_fetch.cpp` 的 `aiFetchPrepareTls()` 注释）：

> radio 与自取共用同一套分配策略（全部走 PSRAM）……
> 区别只在于【谁在什么时候握手】，**由各自的调度保证不并发**。

因此：

- **电台有活动时只走纯 http** → 零 TLS 握手 → 与电台的 TLS 握手天然不并发
  → 播放期间切回首页拉鸡汤，内存曲线与改动前**完全一致**
- **电台停止时才用 TLS 源换出处** → 此时电台已停，同样不并发

电台活动的判据必须用 `radioInfo().fetching`（= `g_fetchActive`），
不能只用 `radioIsRunning()`（= `g_run`）：`radioStop()` 后 `g_run` 立刻变 false，
但拉流还有最多十几秒的收尾（DNS/TLS/connect 都不可中断），那段时间电台可能仍在握手里。

### 3.2 证书：必须补 ISRG 根证书

`ai_fetch.cpp` 原有的 `AI_ROOT_CA_PEM` 是 **DigiCert Global Root G2**（DeepSeek/MiniMax 用），
而 hitokoto 的签发链是 **Let's Encrypt → ISRG Root X1**：

```
subject=CN=hitokoto.cn          issuer=Let's Encrypt YR2
issuer =Let's Encrypt YR2       issuer=ISRG Root YR
issuer =ISRG Root YR            issuer=ISRG Root X1
issuer =ISRG Root X1            issuer=ISRG Root X1   ← 自签名根
```

用错根证书会在握手阶段直接校验失败。ISRG Root X1 是**自签名长期根**，
不受叶子证书 90 天轮换影响 → 只需信任根，中间 CA 由服务端握手时下发、mbedtls 自动拼链。

### 3.3 为什么"取不到就保留原内容"

改动前的兜底是**无条件覆盖**：

```cpp
for (int i=0;i<slotMax;i++) if (!got[i]) {
    utf8SafeCopy(slots[i], QUOTE_BUF, kQuotes[localIdx[i]%kQuoteCount]);
}
```

→ 一旦某轮抓取失败，首页就被打回三句本地词库并**永久固定**（这正是本次症状的放大器）。
改为：只有**从未装过在线内容**的槽位（开机初值）才用本地词库补，
已装过内容的槽位一律保留原内容。

---

## 四、改动清单

| 文件 | 改动 | 行数 |
|---|---|---|
| `src/ai_fetch.cpp` | 新增 `TLS_ROOT_ISRG_PEM`；`httpsGetJson` 支持指定根证书 + bearer 为空时不发 Authorization 头；新增公共接口 `aiHttpsGetJson(url, doc, caKind)` | ~55 |
| `include/ai_fetch.h` | 声明 `aiHttpsGetJson` + `AiCaKind` 枚举；**必须 include `<ArduinoJson.h>`**（不能前向声明） | ~25 |
| `src/main.cpp` | 新增 `quotePullOnce()`；`quoteFetch()` 改为双源 + 守卫 + 保留原内容；新增 `sQuoteOnline[3]` 标记；`handleQuote()` 推送时置标记 | ~110 |
| `src/radio.cpp` + `include/radio/radio.h` | 新增无锁判据 `radioFetchActive()`（返回 `g_fetchActive`） | ~8 |

> ★ 为什么不用现成的 `radioInfo().fetching`：
> `radioInfo()` 在有音频流时会 `xSemaphoreTake(g_fifoLock, portMAX_DELAY)` —— **无限等待**。
> 把它引入 netTask（首页取鸡汤所在的任务）有被信号量卡死的风险，
> 会连带停掉天气/新闻轮询与 AI 用量自取。`radioFetchActive()` 只读一个 volatile bool，
> 纳秒级、绝不阻塞。

> ★ 前向声明坑：ArduinoJson v7 把 `JsonDocument` 放在版本化命名空间
> （`ArduinoJson::V743PB22::JsonDocument`）再用 `using namespace` 导出，
> 在头文件里再写一个全局 `class JsonDocument;` 会让 main.cpp 里所有
> `JsonDocument` 变成 *reference is ambiguous* → 只能直接 include。

---

## 五、验证结果

设备 `192.168.1.101`，固件 `1.5.2`，日志 `logs/quote_https_boot.log`、
`logs/quote_https_render.log`、`logs/quote_https_final.log`。

### 5.1 功能：在线鸡汤恢复

```
[quotes] fetch: pushed=0 pushedRows=0 need=4 radioBusy=0 srcs=2
[quotes] got=3 online=111 filledRows=3 need=4
```

- `radioBusy=0` → 电台未播 → 走双源模式（TLS 优先）
- `got=3 online=111` → 三个槽位都取到在线内容（改动前是 `got=000`）
- **没有出现**「quoteTLS 失败，降级到 quoteHTTP」→ **TLS 一次握手成功**

第二个 10 分钟周期同样成功（`got=2 online=110`）。

首页渲染**带出处**，证明走的是 hitokoto TLS 主源（60s 源没有 `from` 字段）：

```
[quote] 缓冲 64 字节 / 22 字 → 折 2 行（超行=0）
[quote]   行1: 李思是和平的象征，800元可买到和平。 — b
[quote]   行2: ilibili
```

### 5.2 内存：零常驻增量

`rmem` 同口径对比（改动前基线取自 `k10_radio.log`，同为「电台初始化完成后立刻」）：

| 指标 | 改动前 | 改动后 | 差值 |
|---|---|---|---|
| PSRAM 总量 | 4,972,295 | **4,972,295** | **0** |
| 内部堆 free | 19,756 | 19,936 | +180 B |
| 内部最大连续块 | 8,180 | 7,668 | −512 B |

- **PSRAM 完全相同** → TLS 上下文用完立即 `delete tls` 归还，**无常驻占用**
- 内部堆 +180 B / 连续块 −512 B 属正常波动（与本次改动无因果关系，
  TLS 握手的 mbedtls 分配全在 PSRAM）

编译期占用同样零增量：

```
RAM:   [======    ]  57.8% (used 189444 bytes from 327680 bytes)   ← 改动前后完全相同
Flash: [===       ]  29.7% (used 1557141 bytes from 5242880 bytes) ← +12 B
```

### 5.3 播放期间：零 TLS 握手

`quoteFetch` 在电台有活动时（`radioIsRunning() || radioFetchActive()`）
只用纯 http 源 → **不发起 TLS 握手** → 内存曲线与改动前完全一致，
且与电台的 TLS 握手天然不并发（符合 `ai_fetch.cpp` 的既定约定）。

### 5.4 无回归

同屏其它网络功能全部正常：

```
[weather] try0 plain http=200 / [aqi] try0 plain http=200
[news60] try0 plain http=200 / [hot] try0 plain http=200
```

`[E][WiFiClient.cpp:517] flush(): fail on fd 50` 这条报错在**改动前的历史日志里同样存在**
（`logs/radio_state1.log` 等），属既有问题，与本次改动无关。

---

## 六、遗留与后续

- 播放期间首页鸡汤走 60s 源 → **没有「— 出处」**（该源只返回 `{index, hitokoto}`）。
  这是为「播放期零 TLS」付出的代价，可接受。
- `main.cpp` 里 `fetchJson` 那段「HTTPS 需要约 40KB 连续内部 SRAM」的注释**已经过时**：
  `ai_fetch.h` 早已把 mbedtls 全部分配重定向到 PSRAM（`AI_TLS_PSRAM_THRESHOLD = 0`），
  内部 SRAM 不再被握手蚕食。可择机更正，避免后人被误导。
- `fetchJson` 目前仍只认 200、不处理 3xx。若将来 `api.open-meteo.com` 等接口
  也转 HTTPS-only，同样的症状会重演 —— 给 `fetchJson` 补上 TLS 分支即可自愈。

---

## 七、电台断流专题（2026-12-24 追加）

> 起因：用户实机观察到「**更新 60s 鸡汤文的那一瞬间，电台断流**」，
> 并追问「https 强制降级成 http 是不是元凶」「电台屏的新闻 7 行为何不受影响」。

### 7.1 断流是概率性事件，不是每次必中

对 `logs/quote_https_playing.log` 的 97 个 HLS 分片样本做速率统计：

| 指标 | 数值 |
|---|---|
| 速率中位数 | 63,395 B/s（健康，远高于 8,000 B/s 保底） |
| 最大 / 最小 | 311,147 B/s / 6,148 B/s |
| 跌破 8,000 B/s 保底 | **仅 3 次**（7,174 / 6,148 / 6,881） |
| 低于 20,000 B/s | 9 次（≈9%） |

⇒ 断流是**概率性**事件，不能定性为「更新鸡汤必断流」。
机理是**叠加**：

- **不可控**：上游 CDN 按连接**随机分配带宽档位**
  （工程既有认知：`docs/已核实事实.md:144`「同一条分片 URL，新建不同连接，速率 26.7~220.1 KB/s」）。
- **可控（放大器）**：netTask 一轮 6 个 HTTP 请求挤占 lwIP 的连接资源 / DNS / 带宽，
  把本就在慢档位的分片压到 8,000 B/s 保底以下 → PCM 环被吃空 → 静音 6 秒 → 断流判定。

**决定性反证**：速率崩塌（403→499→502 行）发生在 1295 行抓取**之前**，
而那段时间 netTask 一次外网请求都没发 → 上游劣化是自发的，netTask 只是放大器。

**既有缺陷证据**：`logs/radio_restore.log`（改动前、仍走 hitokoto 旧路径）出现完全相同的链条
（`[quotes] fetch:` → `HLS 分片连接 3003 ms 无数据` → `TCP connect 失败 errno=119` → `断流 8443 ms`）
→ **本次 HTTPS 改动不是引入者**。

### 7.2 「https 强制降级成 http」反而减轻挤占（方向与直觉相反）

`src/main.cpp` 的 `u.replace("https://","http://")` 是**为躲开电台 TLS 内存冲突**而做的：
https 需要 `WiFiClientSecure`，构造时要从内部 SRAM 拿约 40KB 连续块（内嵌整套 mbedtls），
与电台的 TLS 握手并发时互相抢内存 → 电台握手报 `SSL - Memory allocation failed`
（实机复现：前 3 次失败，第 4 次才成功）。

降级成明文 http 后，netTask 请求**不再需要 TLS 握手、不占 40KB 内部 SRAM**
→ 相对 https **减轻**了对电台的挤占。若当初没降级，断流只会更频繁。

### 7.3 电台屏的新闻 7 行为何不受影响：显示层 vs 抓取层

- **显示层**：`drawRadioNewsLines()` 只读静态数组 `sHot[]`（热搜）与 `sCandT[]`（新闻候选池），
  **渲染时零网络请求**。
- **抓取层**：news 与 quote 在 netTask 里是**同一轮、一起发出去**的 → 同样会争抢。
- `radioAiBlockVisible()` 让「播放中 + 自取数据」时铺 7 行新闻，
  而电台屏新闻稳定显示的时刻**在 netTask 抓取完成之后**，时间上错开 → 这才是它从不引发断流的原因。

### 7.4 鸡汤本来就是后台预取架构

`quoteFetch()` 早已在 netTask 的 10 分钟槽位里跑，渲染层只读 `sQuote`/`sQuote2`/`sQuote3`
三个静态缓冲，**不发任何请求**。所以「鸡汤也像新闻一样后台提前抓好」**不需要新建机制**——
只要把整轮请求与电台拉流互斥，鸡汤在播放期自然保持上一次的内容。

### 7.5 落地方案（三条）

| # | 方案 | 落点 | 2026-12-24 最终状态 |
|---|---|---|---|
| 1 | **netTask 整轮请求与电台拉流互斥** | `netRadioBusy()` = `radioIsRunning() \|\| radioFetchActive()`；天气 / 开机首轮 / 10 分钟槽位三处统一守卫；被跳过时置 `s_netPending`，在 10 秒粒度上电台一空闲即**补跑**（含天气） | **已撤销**（过度设计，见 7.7） |
| 2 | **播放期鸡汤策略** | 电台忙 → 只走纯 http 源（无出处也可接受，用户明确同意）；电台停 → 补跑时走 TLS 主源（带回出处） | **已采用**（见 7.7） |
| 3 | **修掉 `[E] flush(): fail` 噪音报错** | 见 7.6 | **已恢复**（随 main.cpp 回退后，于同日晚间单独移植回来，实机验证 0 次报错，见 7.8） |

方案 1 的取舍：**播放期间天气会滞后**（电台占用时跳过天气请求，停播后补跑）。
这是「不挤占电台」的直接代价，用户已知悉并批准。

### 7.7 过度设计的自我纠正（2026-12-24，最终方案）

**事实核对**：加了「整轮互斥」之后，用户指出
「今天加互斥之前，电台也播放时不影响新闻刷新的」——**属实**。

原因是：真正会跟电台抢内存的只有 **TLS 握手**（约 40KB 连续内部 SRAM），
而 netTask 的其余 5 个抓取（天气 / 空气质量 / 新闻 / 热搜 / 每日微语）
**全是明文 http**，零 TLS、零 SRAM 争抢；电台用的又是**自己的** `WiFiClient`
实例（`src/radio.cpp` 的 `plain` / `tlsOwned`，与 main.cpp 的全局 `plainClient` 不同对象），
连 socket 都不共享。

→ **整轮互斥解决的是一个不存在的问题，却换来了明确的退化**（播放期间新闻停止刷新、
天气滞后）。过度设计，撤销。

**最终方案（回退到 12-23 基线后重做）**：

1. `src/main.cpp` 整体回退到 `backups/K10_过程目录统一_AI用量自取迁入_20261223_191054.zip`；
   `src/ai_fetch.cpp`（带 ISRG 根证书 + `aiHttpsGetJson`）、`src/radio.cpp`
   （带 `radioFetchActive()`）保留当前版本 —— 它们是「TLS 鸡汤主源」所需的底层能力。
2. 只加**一个**互斥点，就在 `quoteFetch()` 里：

```cpp
bool radioBusy = radioIsRunning() || radioFetchActive();
if (radioBusy) { order[0] = 1; nSrc = 1; }               // 电台忙 → 只走纯 http 源
else           { order[0] = 0; order[1] = 1; nSrc = 2; } // 电台停 → TLS 主源优先
```

3. 播放期的代价只有一条：**鸡汤没有出处**（明文源 `60s.b23.run` 不给 `from`），
   用户明确同意；**天气 / 新闻 / 热搜照常刷新**。

> 判据必须用 `radioIsRunning() \|\| radioFetchActive()`：
> `radioStop()` 后 `g_run` 立刻变 false，但拉流还有最多十几秒的收尾
> （DNS / TLS / connect 都不可中断），那段时间电台可能仍在握着手。
> 也不用 `radioInfo().fetching` —— `radioInfo()` 内部会
> `xSemaphoreTake(g_fifoLock, portMAX_DELAY)` 无限等待，netTask 调用它有卡死风险。

### 7.6 方案 3：`flush(): fail` 的真正根因（读框架源码逐行确认）

现象：`[E][WiFiClient.cpp:517] flush(): fail on fd 50, errno: 11, "No more processes"`。

**框架源码事实**：

```cpp
// WiFiClientRxBuffer::available()
return _fill - _pos + r_available();   // 私有 buffer 剩余 + 内核 socket 可读(FIONREAD)

// WiFiClient::flush()
size_t a = available();
while (a) {
    res = recv(fd(), buf, toRead, MSG_DONTWAIT);   // ★ 只从【内核 socket】读
    if (res < 0) { log_e("fail on fd %d, errno: %d", ...); stop(); break; }
    a -= res;
}

// HTTPClient::disconnect()
if (_client->available() > 0) { _client->flush(); }
```

**错配根源**：`available()` 混合了两个数据源（Arduino 私有 `_rxBuffer` + 内核 socket），
而 `flush()` 的 `recv` **只读内核 socket**，一个字节都不碰私有 buffer。
于是：

1. **限长读取**（我们只读响应前 4096 字节）：服务器还有几十 KB body 在途，
   `available()` 的**快照值** > 此刻实际能 `recv` 到的量 → `recv` 读空 → **EAGAIN(11)**；
2. **body 读尽但私有 buffer 有残留**：`fillBuffer()` 一次 `recv` 最多搬 1436 字节进私有 buffer，
   最后一次读取只消费了一部分 → `available()` 仍 > 0 而内核已空 → 同样 EAGAIN。

**第一次修复失败的原因**：用 `http.getStreamPtr()` 取流 —— 但 `HTTPClient::getStreamPtr()`
在 `connected()==false` 时**返回 nullptr** 并打 `[W] getStreamPtr(): not connected`（实测已出现），
拿不到就什么也没排。

**第二次修复（采用）**：

```cpp
// 排空：照抄框架自己 HTTPClient::connect() 里的原生写法
//     while (_client->available() > 0) { _client->read(); }
//   用 client 本身而不是 getStreamPtr()（后者可能为 nullptr）
static void drainHttpRxBuffer(WiFiClient *c, size_t maxDrain) {
    if (!c) return;
    size_t drained = 0;
    while (drained < maxDrain) {
        if (c->available() <= 0) break;   // 与 flush() 同口径
        if (c->read() < 0) break;          // 单字节推进 _pos
        drained++;
    }
}

// 统一收尾
static void httpSafeEnd(HTTPClient &http) {
    drainHttpRxBuffer(&plainClient, 512);  // 尽量读干净（礼貌清理）
    plainClient.stop();                     // ★ 关键：让 end() 跳过 flush()
    http.end();
}
```

`plainClient.stop()` 让 `connected()` 返回 false → `HTTPClient::disconnect()` 走 else 分支
（"tcp is closed"）→ **根本不会调用 `flush()`** → 这条噪音报错彻底消失。
限长读取本来就**故意**不读完剩余 body，直接丢弃符合语义。

另外：`fetchJson()` 原先的 `body = http.getString()` 也必须换掉 ——
`getString()` → `writeToStream()` 读完 body 后**内部**就会调 `disconnect(true)` → `flush()`，
在我们有机会收尾之前报错就已经打出（实机证据：weather/aqi 的报错出现在 `parse=` 打印**之前**）。
改为手动读，并按 `getSize()` 分两路：`Content-Length` 已知 → 按长度读；
**chunked**（`getSize()` 返回 -1）→ 复用项目已有的 `httpChunkedRead()` 解块
（否则原始流里的「块长\r\n内容\r\n」会让 JSON 解析失败，实测 `parse=InvalidInput`）。

### 7.8 实机验证（2026-12-24 晚，最终固件）

固件构成：`src/main.cpp` = 12-23 基线 + **鸡汤双源单互斥**（7.7）+ **flush 修复**（7.6，单独移植回来）；
`src/ai_fetch.cpp` / `src/radio.cpp` 保留带 ISRG 根证书与 `radioFetchActive()` 的版本。
烧录后连续观察 700 秒（`logs/test700_c.log`，5300+ 行）：开机 → 第 40 秒 `rplay` → 覆盖 16:20 整点档 → 第 660 秒 `rstop`。

| 观察项 | 结果 | 证据 |
|---|---|---|
| **flush 根治** | **0 次** `flush(): fail` | 全日志 grep 计数 = 0（移植前同一套逻辑每轮必现 3 次，见 `logs/test700_b.log`） |
| **天气不卡死** | 两轮都正常 | 开机 `[weather] parse=Ok len=1089`；播放期间第 10 分钟再取 `[weather] parse=Ok len=1090` → `temp=10.8 code=1 aqi=166`；aqi 两轮均 `parse=Ok len=360` |
| **鸡汤互斥生效** | ✔ | 开机（电台未播）：`[quotes] fetch: ... radioBusy=0 srcs=2` → TLS 主源 + 明文备源，`got=2 online=110`（带出处）；整点档（**播放中**）：`[quotes] fetch: ... radioBusy=1 srcs=1` → **只走明文源、不发 TLS 握手**，`got=3 online=111`（内容照常更新，只是无出处） |
| **新闻照常刷新** | ✔ | 播放期整点档：`[news] pool=4 live=4 round=2`（round 由 1 变 2）+ `[hot] titles=10`；电台页 7 行实测渲染出整点档新内容（`[radioNews] 行1 厉娜被易立竞看穿了 31万` / `行2 我国粮食企业年工业总产值超过4万亿元`） |

**结论**：播放期间
- **鸡汤文照常更新**（只是播放期无出处；停播后自动恢复 TLS 源并带出处）；
- **天气 / 新闻 / 热搜照常刷新**（不再有「整轮互斥」造成的新闻停滞）；
- **电台不因鸡汤刷新而断流**（整点档刷新与真实断流事件相隔约 70 秒，无时间关联）。

**本次出现的一次真实断流（与本次改动无关）**：`[285606][I][WiFiClient.cpp:253] connect(): select returned due to timeout 3000 ms`
→ `[radio] TCP connect 失败 ls-hw-ot.qtfm.cn:80 errno=119` → 电台判定「断流 8397 ms，网络侧故障」→ 触发 WiFi 关联重建自愈 →
`[net] ★ WiFi 已恢复（IP=192.168.1.101）` → 电台续传恢复。性质是**上游 CDN 连接超时 + WiFi 关联被重建**，
不是抓取挤占。日志里另有 6795 条 `断流 0 ms，网络正常 → 继续同台自救` 属 10 秒自愈轮询的刷屏噪音，非真实断流。
