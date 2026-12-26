# 行空版K10 AI桌面播放器

> **公开发布仓库**：https://github.com/liluwei-star/k10-ai-desktop-player
> **最新版本下载**：https://github.com/liluwei-star/k10-ai-desktop-player/releases/tag/v1.5.2
> 工程历史名称：行空版 K10 屏幕显示开发

基于 **DFRobot UNIHIKER K10（ESP32-S3 / 8MB PSRAM / 16MB Flash）** 的桌面信息屏固件与 PC 端配套工具。
设备自己连上 WiFi 就能显示时间、天气、空气质量、农历、热搜/新闻、在线鸡汤、AI 用量与网络电台；
PC 端 exe 可选推送 Hermes / WorkBuddy 数据与歌词滚动。

- 固件版本：`1.5.2`（`include/config.h`）
- 设备名：`k10-screen`，配网热点 `k10-screen`，mDNS `k10.local`，UDP 发现端口 `8267`（HTTP 80）
- 最新完整备份：`backups/K10_发布含宣传视频与真机实拍_20261226_113855.zip`（1667 文件 / 47.23 MB，CRC 校验 OK）
- 公开发布状态：**已发布** v1.5.2（仓库 `k10-ai-desktop-player`，public，187 文件；Release 附整包 / 仅应用固件与刷机交付包）

---

## 〇、项目宣传视频与真实截图

### 宣传视频（68 秒全功能总览）

[![行空版K10 AI桌面播放器 · 宣传视频](docs/media/promo_cover.jpg)](docs/media/k10-ai-desktop-player-promo-68s-720p.mp4)

> 视频文件：[`docs/media/k10-ai-desktop-player-promo-68s-720p.mp4`](docs/media/k10-ai-desktop-player-promo-68s-720p.mp4)
> （1280×720 / 68.5 秒 / H.264 / 3.4 MB）。点击封面可下载或直接播放。
> 1080p 原版（24 MB）见
> [Release 附件](https://github.com/liluwei-star/k10-ai-desktop-player/releases/tag/v1.5.2)。
> 章节：桌面信息流 → 网络电台 → AI 用量 → 配网与主题。

### 真机实拍（8 屏）

| 首页 · 成都天气 | 网络电台 · 播放中 |
|---|---|
| ![首页](docs/media/screenshots/01_首页_成都天气.jpg) | ![网络电台](docs/media/screenshots/02_网络电台_播放中.jpg) |

| 网络电台 · 歌词推送 | AI 用量 |
|---|---|
| ![歌词推送](docs/media/screenshots/03_网络电台_歌词推送.jpg) | ![AI用量](docs/media/screenshots/04_AI用量屏.jpg) |

| 智能体用量（Hermes / WorkBuddy） | 环境说明 |
|---|---|
| ![智能体用量](docs/media/screenshots/05_智能体用量_HermesWorkBuddy.jpg) | ![环境说明](docs/media/screenshots/06_环境说明页.jpg) |

| 网络信息 | 运行状态 |
|---|---|
| ![网络信息](docs/media/screenshots/07_网络信息页.jpg) | ![运行状态](docs/media/screenshots/08_运行状态页.jpg) |

> 以上均为真机拍摄（2026-12-26，fw 1.5.2）。原图与视频在 [`docs/media/`](docs/media/)。

---

## 一、新会话 / 新接手的人先读这几份

| 顺序 | 文档 | 用途 |
|---|---|---|
| 1 | [`docs/交接摘要_20261222.md`](docs/交接摘要_20261222.md) | ★ **当前交接入口**：开头是工程参数与纪律，**末尾「2026-12-23 ~ 12-25 最新交接」是当前固件基线** |
| 2 | [`刷机说明.md`](刷机说明.md) | ★ **配套固件刷机教程**：准备、查 COM 口、整包/仅应用两条命令、下载模式、常见报错、校验值 |
| 3 | [`功能说明及使用说明.md`](功能说明及使用说明.md) | ★ **面向最终用户的完整功能 + 使用说明**（按键/页面以源码核对为准，含 PC 端工具与串口救砖） |
| 2 | [`docs/给别人使用指南.md`](docs/给别人使用指南.md) | 面向最终用户的使用说明，**第十四节为 12-25 最新交付说明**（覆盖前面的旧数字） |
| 4 | [`行空版K10屏幕显示开发详细过程记录.md`](行空版K10屏幕显示开发详细过程记录.md) | 从零到一的完整开发过程（3014 行，二十二个阶段、踩坑全集与决策原因），第二十章为 12-22～12-25、第二十一章为脱敏与公开发布、第二十二章为宣传视频与真机实拍 |
| 5 | [`docs/文档索引.md`](docs/文档索引.md) | 按「谁来读 / 什么时候看」分类的全部文档入口 |
| 6 | [`docs/工作区/说明.md`](docs/工作区/说明.md) | 过程文档区（需求 / 决策 / 验证 / 日志 / 教训 / 专题） |

> 新会话第一句建议说：**「先读 `docs/交接摘要_20261222.md` 末尾的『最新交接』，按里面的结论和待办继续」**。
> 历史摘要：`docs/工作区/历史交接摘要_20261213（归档）.md`、`docs/交接摘要_20261217.md`。

---

## 二、★ 单独刷机固件（工程根目录，拿来就能刷）

| 固件文件 | 大小 | 刷入偏移 | 适用场景 |
|---|---|---|---|
| [`K10_firmware_1.5.2_20261225.bin`](K10_firmware_1.5.2_20261225.bin) | 1,640,240 B | `0x0` | **整包**：含 bootloader + 分区表 + boot_app0 + 应用，全新设备 / 换芯片 / 救砖一条命令刷全片 |
| [`K10_app_1.5.2_20261225.bin`](K10_app_1.5.2_20261225.bin) | 1,574,704 B | `0x10000` | **仅应用**：升级固件，**保留 NVS 配置**（WiFi、API Key、主题、台单不丢） |

**发给别人时直接发这一个包即可**：[`K10_刷机交付包_1.5.2_20261225.zip`](K10_刷机交付包_1.5.2_20261225.zip)（含上面两个 bin + [`刷机说明.md`](刷机说明.md)，2,085,778 B）。
GitHub Release 上同名附件为 ASCII 名 `K10_flash_package_1.5.2_20261225.zip`，内容与 SHA256 完全一致。

两条命令任选（COM13 换成实际串口；K10 通过 DTR/RTS 自动进入下载模式，一般无需按 BOOT）。
**完整手把手教程（驱动、查 COM 口、进下载模式、常见报错）见 [`刷机说明.md`](刷机说明.md)：**

```bash
# 整包刷机（0x0 起，一条命令，适合全新设备 / 救砖）
C:/Python/Python311/python.exe C:/Users/<username>/.platformio/packages/tool-esptoolpy/esptool.py \
  --chip esp32s3 --port COM13 --baud 460800 write_flash 0x0 K10_firmware_1.5.2_20261225.bin

# 仅刷应用（0x10000 起，保留已配好的 WiFi / Key / 主题 / 台单）
C:/Python/Python311/python.exe C:/Users/<username>/.platformio/packages/tool-esptoolpy/esptool.py \
  --chip esp32s3 --port COM13 --baud 460800 write_flash 0x10000 K10_app_1.5.2_20261225.bin
```

> 也可直接用 PlatformIO 编译烧录：`/c/Python/Python311/Scripts/pio run -t upload`（等价仅刷应用）。
> 整包由 `esptool.py merge_bin` 生成：`bootloader@0x0` + `partitions@0x8000` + `boot_app0@0xd000` + `firmware.bin@0x10000`；
> 两个 `boot_app0.bin` 来源 md5 一致（`e6327541…`），分区表见 `partitions.csv`。
> SHA256：整包 `e23aeaf4cf853a49ea4a184e37220c5287ec26f94ceb98fa5fa85fc9eb603fdb`；
> 仅应用 `6911bdac1abf5be6e7cab924815257a1e31ec1b0f2bb7c8711fe6c20ca03c028`；
> 交付包 `2a49077bd82a6d563abccec461730e90561c40095f18e67aa91bbcc74b74e1f0`。
> 这两个 bin 是 12-25 最终固件（AP 配网跳过电台初始化），与当前源码逐字节对应。

---

## 三、当前状态（2026-12-25 实测）

| 项 | 值 |
|---|---|
| 固件基线 | `backups/K10_电台页首行本地兜底_20261225_174010.zip` + **仅一处改动：AP 配网模式跳过电台初始化** |
| 编译占用 | RAM **57.8%**（189,524 / 327,680 B）、Flash **30.0%**（1,574,145 / 5,242,880 B） |
| 电台 | **135 个内置台**（可网页增/删/排序/恢复，NVS 持久化）；HLS / MP3 / AAC 直播流 |
| 主题 | **31 款**，可勾选「开机自动换一款主题」 |
| 网络 | STA `192.168.1.101` / `k10.local`；AP `192.168.4.1` / 热点 `k10-screen` |
| 摄像头 | **不含摄像头功能**（与电台播放二选一，见第六节） |
| 最终备份 | `backups/K10_AP模式关闭电台_20261225_202631.zip`（纯固件）<br>`backups/K10_AP模式关闭电台_文档补全_20261225_203015.zip`（含补全文档） |

实测验收：

- **AP 配网模式**：`[ap] 配网模式：跳过电台初始化`，内部 SRAM 87,680 B / 最大连续块 77,812 B，`http://192.168.4.1/api/health` → 200，用户确认「AP模式正常」。
- **STA 正常启动**：`radioInit()` 完整执行，内存[初始化后] 81,980 B / 最大块 69,620 B，135 台，IP `192.168.1.101`。
- **电台播放**：`rplay` 后 HLS 分片下载 ~190 KB/s、解码与 I2S 实写 48000 Hz，**欠载 0 / 静音块 0 / 失配 0**；栈余量 fetch=7000 / dec=30872 / out=14504。

---

## 四、功能总览

### 设备端（不需要 PC 就能用）

- **时间 / 日期 / 农历 / 节气 / 天气 / 空气质量 / 紫外线**：开机自动获取，联网后周期刷新。
- **首页鸡汤**：双源 + 双协议。电台未播时走 HTTPS 主源 `v1.hitokoto.cn`（带出处，ISRG Root X1 根证书）；电台播放中走纯 HTTP 备源 `60s.b23.run`（零 TLS 握手，无出处）；两源都失败时保留上一次内容，不打回固定三句本地词库。
- **新闻 / 热搜**：按播放状态分档调度（播放中 30 分钟 / 未播放 10 分钟），首页与电台页分别排版。
- **网络电台**：B 键单击播放/停止，A 键单击返回首页但后台不中断；长按切台，三击置顶/后移；支持音量调节、网页自定义台、断流自愈与 DNS 探测。
- **AI 三屏**：Hermes / WorkBuddy / Token 用量，支持 PC 推送或设备端自取（DeepSeek / MiniMax / Gemini Key 存设备 NVS）。
- **B 键第 4 屏「运行状态」**：结论 → 定位 → 建议，全中文状态码 + 8 条事件环形缓冲，不开电脑即可判断故障；环境屏显示内存 / PSRAM / 大块 / 峰值。

### PC 端（可选）

| exe | 作用 |
|---|---|
| `K10PushQuoteAI.exe` | 自动发现设备 + 自动同步 Key/IP，每 60 秒推一轮 AI 数据 |
| `K10Lyrics.exe` | ffmpeg 拉电台流 → 网易云 shazam_v2 识曲 → LRCLIB 取歌词 → `POST /api/lyrics` 滚动显示；双击即前台、关闭即停（独立哨兵 `K10LyricsGuard.exe` 收尾） |

---

## 五、目录结构

```
.
├── README.md                               # 本文件：入口与当前状态
├── 功能说明及使用说明.md                    # ★ 面向最终用户的完整功能/使用说明
├── 刷机说明.md                             # ★ 手把手刷机教程（与下面两个 bin 配套）
├── 行空版K10屏幕显示开发详细过程记录.md      # ★ 完整开发过程（二十阶段 / 踩坑手册）
├── K10_firmware_1.5.2_20261225.bin         # ★ 整包刷机固件（0x0）
├── K10_app_1.5.2_20261225.bin              # ★ 仅应用刷机固件（0x10000，保留配置）
├── K10_刷机交付包_1.5.2_20261225.zip       # ★ 发给别人：两个 bin + 刷机说明
├── platformio.ini                          # PlatformIO 配置（build_dir = .pio/bt2）
├── partitions.csv
├── include/                                # 配置头、主题(31款)、字库、农历、AI、radio/
├── src/
│   ├── main.cpp                            # 主逻辑：UI/按键/HTTP服务/配网/网络任务
│   ├── radio.cpp                           # 电台：三任务、拉流、解码、I2S、自愈
│   ├── ai_fetch.cpp / config_store.cpp     # TLS(PSRAM) 与 NVS 配置
│   ├── aac_adapter.c / hls_client.c        # AAC 适配与 HLS 客户端
│   └── libhelix_aac/ libhelix_utils/ hlxclib/ utils/
├── pc/                                     # PC 端推送脚本与 exe 打包产物
├── tools/                                  # 预览、字库、串口、备份、lwIP 重编脚本
├── assets/                                 # 图片素材
├── docs/                                   # 用户指南、交接、规格、验证、专题工作区
│   ├── 给别人使用指南.md 交接摘要_20261222.md 文档索引.md
│   ├── 屏幕布局规格.md / .json             # 由 tools/extract_ui_layout.py 自动生成，勿手改
│   ├── media/                              # ★ 宣传视频 + 8 张真机实拍（README 顶部引用）
│   │   ├── k10-ai-desktop-player-promo-68s-720p.mp4
│   │   ├── promo_cover.jpg                 # 视频封面
│   │   └── screenshots/                    # 8 张真机屏摄（按页面顺序编号）
│   └── 工作区/                             # 需求/决策/调研/验证/日志/任务·教训 + 三个专题
├── backups/                                # 历次完整备份 zip 与回退前单文件备份
├── logs/                                   # 新实机串口日志放这里（不进备份包）
├── _diag_archive/根目录历史日志_20261225/   # 12-25 归档的 186 个历史日志/调试样本（不进备份包）
└── tasks/todo.md                           # 最初需求任务清单
```

> **根目录纪律**：根目录只保留上面列出的交付物与工程配置，不再往根目录写 `build_*.log` /
> `upload_*.log` / `logs_*.log` 等临时日志。新日志一律写进 `logs/`（编译/烧录日志可写
> `logs/build_*.log`、`logs/upload_*.log`），历史归档统一放 `_diag_archive/`。

---

## 六、构建、烧录、备份

```bash
# 编译（必须用 C:\Python\Python311\python.exe 配套环境，build_dir 固定 .pio/bt2）
/c/Python/Python311/Scripts/pio run
/c/Python/Python311/Scripts/pio run -t upload            # 烧录到 COM13

# 完整备份（精确顶层清单口径，排除 .pio / backups / logs / *.exe / ffmpeg 大包）
/c/Python/Python311/python.exe tools/make_backup.py K10_包名前缀

# 打包 PC 端 exe
/c/Python/Python311/python.exe tools/build_push_exe.py
/c/Python/Python311/python.exe tools/build_lyrics_exe.py

# 复位抓串口日志（不复位监听用 tools/serial_watch*.py）
/c/Python/Python311/python.exe tools/watch_boot.py 45 > logs/boot.log
```

**环境注意**

- `build_dir` 必须是 `.pio/bt2`；改回 `.pio/bt` 会触发 PlatformIO 批量删除保护导致编译卡死。
- 串口 115200。**打开串口监视器会触发设备复位**，验证优先用 HTTP 接口或不复位监听脚本。
- 打包 exe 必须用 `C:\Python\Python311\python.exe`（带 numpy/scipy），WorkBuddy 自带 Python 3.13 没有 numpy。
- SDK `liblwip.a` 是本工程自编版本（`TCP_WND` / `TCP_SND_BUF = 32768`，RTO=1000ms），
  脚本在 `tools/lwip_rebuild/build_patched_lwip2.sh`，原库备份 `liblwip.a.orig` / `liblwip.a.bak`。
  **不要凭推断改它**：12-25 曾试降到 16384，实测内部 SRAM 7104→7108（仅 +4 B），已回滚。

---

## 七、内存架构与「AP / 电台二选一」

这是本项目最重要的硬约束，决定了功能边界：

- ESP32-S3 内部 SRAM 仅 **320 KB**，PSRAM 8 MB；SDK 未开 `CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY`，
  **FreeRTOS 任务栈不能放 PSRAM**，全部从内部 SRAM 分配。
- 电台三任务栈 57 KB（fetch 16384 / decode 32768 / write 16384）+ `netTask` 14336
  + `cam` 8192 + `apchk` 4096 + WiFi/lwIP 内部缓冲，运行时内部 SRAM 只剩 ~7 KB、连续块 ~6 KB
  → WebServer 的接收缓冲、JSON/String 分配失败，网页 GET/POST 间歇失败、HTTPS 抓取失败。
- 相机帧缓冲虽已在 PSRAM（`CAMERA_FB_IN_PSRAM`），但 DVP DMA 行缓冲需要内部 DRAM；
  实测即便电台未播放，初始化后 8 秒内内存也从 83,732 掉到 7,108。
- **结论：摄像头与网络电台播放只能二选一**。已放弃相机，全部相关代码回退到 174010 基线
  （回退前文件留存 `backups/pre_revert_cam_20261225/`）。
- **最终解法**：AP 配网模式跳过 `radioInit()`（`src/main.cpp`，提前读 NVS `cfgPre.apMode`），
  STA 正常启动路径一字未动。配网时内部 SRAM 87 KB、网页一次成功；联网后电台照常播放。

TLS 内存策略：`ai_fetch.h` 的 `aiFetchPrepareTls()` 把 mbedtls 全部分配重定向到 PSRAM；
`quoteFetch()` 用 `radioIsRunning() || radioFetchActive()` 做电台守卫，避免播放期 TLS 握手并发。

---

## 八、HTTP 接口与串口命令

### 设备端 HTTP（端口 80）

| 方法 | 路径 | 用途 |
|---|---|---|
| GET | `/` | 说明页（`k10.local`） |
| GET | `/setup` | 配网页（WiFi / Key / IP / 主题 / 电台管理） |
| GET | `/api/health` | 存活探测（fw / ip / mac / ssid / ap） |
| GET | `/api/current` | 当前台（**82 B**，轮询切台用这个，勿用 13.9 KB 的 list） |
| GET | `/api/radio/list` | 台单列表 |
| POST | `/api/radio/add` `/delete` `/move` `/restore` | 台单自管理 |
| POST | `/api/config` `/api/wifi` | 保存设备配置 / WiFi |
| GET/POST | `/api/pcconfig` | PC 端配置同步 |
| POST | `/api/ai` `/api/status` `/api/quote` `/api/hermes` `/api/workbuddy` | PC 推送数据 |
| GET/POST | `/api/lyrics` | 歌词状态与推送 |

### 串口命令（115200）

| 命令 | 作用 |
|---|---|
| `wifi <SSID> <密码>` / `wifi clear` | 设 WiFi，顺手清「开机进 AP」标志 |
| `wifisave` | 重启生效 |
| `ap` | 置 AP 标志并重启进配网模式 |
| `status` | 查 ssid / IP / 模式 |
| `rmem` | 查内部 SRAM / 最大连续块 / PSRAM |
| `radio` / `rplay` / `rstop` / `rnext` / `rsel N` | 电台状态与播放控制 |
| `rlay` / `rurl <url>` / `rt` | 电台排版、自定义 URL、传输层诊断 |

---

## 九、常见问题速查

| 现象 | 处理 |
|---|---|
| 配网页打不开 / 提交不了 | 长按 A+B 进 AP；当前版本 AP 已跳过电台初始化，实测一次成功；若仍失败用串口 `ap` 重启 |
| 网页能开但 PC 连不上设备 | 先确认 PC 与 K10 在同一 WiFi；`k10.local` 优先于记 IP；`arp -a` 查二层可达性 |
| 首页鸡汤显示固定三句 | 服务端 hitokoto 转 HTTPS-only，当前已修；播放期走纯 HTTP 备源**没有出处**属正常 |
| 歌词关了还在滚 | 用 `K10Lyrics.exe` 最新版（独立哨兵 `K10LyricsGuard.exe`），勿用旧版 |
| 想恢复出厂配网 | 串口 `ap`，或长按 A+B |
| 屏幕文字排不开 / 缺字 | 提示行 12px 字库由 `tools/gen_hintfont.py` 的 `CHARS` 控制，缺字是静默失败；改布局先跑 `tools/preview_*.py` |

---

## 十、开发纪律（重要）

1. 改程序 → 编译 → 烧录 → 验证，直接做，不长篇空谈。
2. **不在设备端增加静态数组和 PSRAM 缓冲**，内部 SRAM 已到边界；大数据放 PC 端或 PSRAM。
3. 改 `src/main.cpp` 后确认花括号配平；`build_dir` 保持 `.pio/bt2`。
4. 不整体覆盖 ZIP 回退，先精确比对源码差异，只恢复关键源码。
5. **不再尝试摄像头功能**；AP 配网与电台播放按模式二选一。
6. 没有运行时内存拆分证据，不改 SDK `liblwip.a` 常量（32768 窗口是抗 66% 丢包实测所得，RTO=1000ms）。
7. 定位 httpd「不应答」时，自检**必须在独立任务里跑**：HTTPClient 同步阻塞，放在 `loopTask` 会自己等 `handleClient()`，必然假阴性 `-11`。
8. 一次定稿后：`tools/make_backup.py` + 更新三份主文档（使用指南 / 交接摘要 / 详细过程记录）+ 验证记录。
9. **根目录保持干净**：临时日志只写 `logs/`，不往根目录散落 `*.log` / `*.txt` / 调试样本。

---

## 十一、版本时间线（近期）

| 日期 | 里程碑 |
|---|---|
| 12-17~18 | 台单自管理（135 台 + NVS 四 key）、网页失联自愈重写与故障注入验证、B 键第 4 屏运行状态、环境屏内存改版、docs 中文命名与索引 |
| 12-22 | PC 端歌词推送 exe「双击即前台 / 关闭即停」+ 独立哨兵进程名；docs 乱码文件名修复 |
| 12-23 | AI 用量设备端自取专题；过程工作区统一迁入 `docs/工作区/` |
| 12-24 | 首页鸡汤 HTTPS 双源 + ISRG 根 + 电台守卫；`flush(): fail` 根治；撤销整轮互斥；新闻分档调度；主题 31 款 + 开机自动换；AI 屏环形用量布局；电台页首行本地兜底 |
| 12-25 | 相机/内存治理尝试 → 证伪二选一并回退至 `K10_电台页首行本地兜底_20261225_174010.zip`；TCP 窗口减半试验回滚；**AP 模式跳过电台初始化**定稿；三份主文档补全 + 完整备份 |
