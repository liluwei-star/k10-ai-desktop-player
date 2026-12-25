# 任务清单

## 调研阶段（已完成）
- [x] 调研固件端 AI 数据结构 / 显示层 / Key 存储 / HTTPS 与内存约束
- [x] 调研 PC 端 AI 取数 API / payload / 频率 / Key 来源
- [x] 输出三套方案对比与推荐（见 `decisions.md`）
- [x] 断流治理后的风险复评（结论：方案 B 风险可控但需 4 条硬门槛）
- [x] 用户定稿方案 D（AI 屏按需自取三模型，Gemini 网页手填）
- [x] 核实互斥条件修正（电台任意页面后台播放 → 用 `radioIsRunning()` 判定）

## 返工（2026-12-22 18:30）
> 用户质疑「为何自取会和电台播放重建有关联」→ 核实后确认我改错了：
> 第一版不该改 radio.cpp/radio.h。已全部回退到 17:41 备份基线后重做。
> 详见 `decisions.md` 的「返工」章节。

- [x] `src/radio.cpp` / `include/radio/radio.h` 回退到基线（逐字节校验一致）
- [x] `src/main.cpp` / `src/config_store.cpp` / `include/config_store.h` 回退到基线
- [x] 删除第一版 `src/ai_fetch.cpp` / `include/ai_fetch.h`（含误伤判据 radioCurrentIsHttps）

## 实施阶段（返工后重做）

### 步骤 1：Gemini 手填 + NVS
- [x] `include/config_store.h`：`DeviceConfig` 加 `String gemQuota`
- [x] `src/config_store.cpp`：`configLoad` 读 / `configSave` 写（NVS 键 `gemQuota`）
- [x] `src/main.cpp` `pcConfigFormHtml`：加「Gemini 额度」输入框 + `%CFG_GMQUOTA%`
- [x] `src/main.cpp` `handlePcConfigSave` / `handlePcConfigGet`：读写 `gemQuota`
- [x] 编译通过，RAM +1048 B（红线 2KB 内）

### 步骤 2：设备端 HTTPS 自取任务
- [x] 新建 `src/ai_fetch.cpp` + `include/ai_fetch.h`（**不 include radio.h**）
- [x] 触发判据 6 条（删掉第一版误伤的「当前台非 HTTPS」）
- [x] WiFi 重建时刻记在 main.cpp 的 `s_lastWifiRebuildMs`（唯一触发点 httpSelfCheck 在此）
- [x] 内存守卫：内部 SRAM 最大连续块 ≥ 48KB
- [x] 独立小 task（6KB 栈 / core1 / prio 1），不进 loopTask；超时 5s
- [x] 编译通过

### 步骤 3：来源标记 + 保鲜期分离
- [x] `AiState` 加 `srcFromSelf`；`aiIsFresh()` 按来源选保鲜期（PC 3min / 自取 30min）
- [x] 自取结果回填时不覆盖比它更新的 PC 推送（PC 优先）
- [x] MiniMax：5h/周窗口百分比 + 重置倒计时
- [x] DeepSeek `today_cost`：NVS 存当日基线，复现 `pc/push_k10.py:733-756` 算法
- [x] Gemini 未设置 → AI 屏留白（空串，不画 "--"）

## 待办：烧录 + 实机验证
- [ ] **烧录**（设备当前正在播放电台 → 需用户确认时机）
- [ ] 功能验证：AI 屏 + 电台停止 → 日志见接口发起与解析成功
- [ ] 互斥验证：电台播放中在 AI 屏停留 ≥10 分钟 → **零次**自取发起
- [ ] PC 优先验证：PC 推送后自取结果被丢弃
- [ ] Gemini 手填验证：网页填额度 → 屏幕显示；清空 → 留白
- [ ] 回归 A/B：2h 基线 vs 2h 带功能，对比欠载/静音/I2S 超时/PCM 最低/堆余最低/SSL 失败数
- [ ] 完成后重新备份一稿 zip

## 纪律
- [ ] 不要在用户正在收听时下发会造成静音的故障注入（治断流工作区教训）
- [ ] 每步改动后先编译验证，再烧录，再实机验证


---

# 2026-12-23 实机攻坚（已全部完成）

- [x] **定位 MiniMax 失败真根因**：PC 端真实 Key 实测 → MiniMax 走 `Transfer-Encoding: chunked`；
      body 990 字节 < 1024 上限 → 根因是缺 chunked 解码（不是缓冲不足）
- [x] `HttpBodyStream`：剥响应头 + 解 chunked 的状态机（`S_CHUNK_SIZE/S_CHUNK_DATA/...`）
- [x] `httpsGetJson` 改为流式解析，ArduinoJson 直接从 TLS 流解析
- [x] 删除 `static char s_body[1024]` → 回收 1024 B `.bss`，同时消除 1024 B 截断上限
- [x] `AiPsramAllocator` 注入 ArduinoJson；修 `reallocate(ptr,0)` 二次释放隐患
- [x] `HttpBodyStream` 补 `deadlineMs_` + `AI_HTTP_TOTAL_TIMEOUT_MS=12000` 总闸门
- [x] `HttpBodyStream` 与 `WiFiClientSecure` 生命周期顺序修正（body 必须先析构）
- [x] netTask 栈 16384 → 14336（回落链 14336/12288/8192）→ 回收 2048 B 内部 SRAM
- [x] 新增 `/api/diag`：内存快照 / 栈水位 / AI 结果 / 未自取原因 / `?page=` / `?radio=`
- [x] `handleDiag` 改为无副作用判定（不调 `aiRadioIdleStable()` / `aiFetchHeapOk()`）
- [x] 拆出 `aiFetchRecordPreSnapshot()`，让快照只在自取前记录（不被开机初始化覆盖）
- [x] **修 `server.arg(...).c_str()` 悬垂指针**（`?page=`/`?radio=` 参数静默失效）
- [x] 编译：RAM 189,468 B (57.8%) / Flash 1,560,709 B (29.8%)
- [x] 烧录 + 实机验证：DeepSeek 4.24 CNY、MiniMax 67%（用户确认「两个用量都显示出来了」）
- [x] 稳定性：HTTP 探活 25/25 全通，uptime 单调递增，无自发重启
- [x] 订正 `src/radio.cpp:1475` 的「40KB 连续内部 SRAM」错误归因注释

## 遗留（未做，需用户决定优先级）
- [ ] `docs/内存与TLS占用分析_20261222.md` 第 4.3 节补充 chunked 解码与流式解析的新结论

## 2026-12-23 收尾（已完成）
- [x] radio 状态标志与实际流水脱节：新增 `g_fetchActive`「拉流在途」标志，
      `radio` 命令与「运行状态」浮层在停止瞬间改显示「停止中」（不再误报「已停止」）；
      控制流一行未动（零回归风险）
- [x] AI 用量屏：电台播放中 + 数据过期 → 提示语改为「网络电台正在播放中，用量数据暂停推送」
- [x] 重做备份 zip（`tools/make_backup.py`）：改为精确顶层清单口径（18 MB / 1601 文件），
      内置打包后 CRC 自检；新包与历史基线包逐项一致（缺失 0 / 新增 0）
