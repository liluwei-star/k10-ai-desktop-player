# 决策日志

## 决策 1：摄像头页挂在 B 键浮层，不新增独立页面

**日期**：2026-12-25　**决策人**：用户

### 背景

摄像头功能有四种候选落地形态：

- 独立第 5 页（`PAGE_CAM`），用按键切过去
- B 键浮层，作为第 5 屏加入现有 B 键循环

### 决策

**采用 B 键浮层**（用户明确建议：「新屏幕页先放到 B 键上」）。

新增 `OVERLAY_CAM`，加入现有 B 键循环（`src/main.cpp:6870` 的 `bOrder[]`）。

### 理由

1. **不污染页面体系**：现有 `enum Page` 只有 4 页（HOME/AI/STATUS/RADIO），
   加第 5 页会牵动按键导航、状态行参与判定（`rowParticipant()`）、首页返回逻辑等一整条链。
   浮层是「覆盖在当前页之上」，不动页面体系。

2. **天然规避切页语义**：独立页需要回答「从摄像头页怎么回电台页」「电台在播时进不进摄像头页」
   等一串导航问题。浮层不需要——它盖在 whatever 页之上，超时后自动消失回到原处。

3. **60 秒自动消失 = 天然的互斥窗口**：浮层有 `OVERLAY_DURATION_MS` 自动超时
   （`src/main.cpp:8166`）。摄像头打开期间不播电台，浮层超时关闭后自动恢复 →
   「摄像头与电台不同时运行」这条约束由现成机制承载，不需要额外的互斥状态机。

4. **与现有 4 屏浮层风格一致**：环境/引脚/网络/运行状态都是全屏信息页，
   摄像头页是第 5 个同类型的信息页，用户心智统一。

### 代价（明确接受）

- 浮层期间首行不参与状态行轮换（`rowParticipant()` 在 `overlay != OVERLAY_NONE` 时返回 false，
  `src/main.cpp:4115`）→ 摄像头页没有「页名 + LOGO / 鸡汤文」双模式。这符合预期（摄像头页自己占满屏）。
- 浮层超时时间是 `OVERLAY_DURATION_MS`，需确认是否够看完（见 backlog）。

### 与「电台不同时运行」的配合（关键细节）

进入摄像头浮层时若电台在播，必须停掉；浮层关闭后**恢复播放**。

- `radioToggle()` 是幂等开关（`src/main.cpp:6798` 注释确认）
- 因此需要记录「进浮层前是否在播」的状态，浮层关闭时按原状态恢复
- 不能用「浮层关闭就无条件 radioToggle()」——那会把用户本来就没在播的状态变成在播

---

## 决策 2：绕开 `register_camera()`，自建相机初始化

**日期**：2026-12-25

### 背景

`register_camera()`（`libmodules.a` 的 `who_camera.c.obj`）内部构造 `camera_config_t` 后调
`esp_camera_init()`，但把 config 写死了，不暴露 `fb_location` 等字段。

反汇编 `libesp32-camera.a` 的 `cam_dma_config` 确认（见 findings.md 证据 6）：

```
e0:  l32i a2, a2, 92      // 读 config->fb_location
e3:  bnei a2, 1, ec       // != CAMERA_FB_IN_DRAM(1) → 走 PSRAM 分支
ec:  movi a7, 0x404       // DRAM 分支 caps = MALLOC_CAP_DMA|MALLOC_CAP_INTERNAL
...
118: bbci a7, 10, 121     // 测 caps bit10 = MALLOC_CAP_SPIRAM
```

即 `fb_location` 确实控制帧缓冲分配位置，且存在 PSRAM 分支。

### 决策

**自己调 `esp_camera_init()`**，构造完整的 `camera_config_t`：
- 引脚照抄 `who_camera.h`（XCLK=7 / SIOD=47 / SIOC=48 / D0-D7 / VSYNC=4 / HREF=5 / PCLK=17）
- `fb_location = CAMERA_FB_IN_PSRAM`（帧缓冲放 PSRAM，保内部 SRAM）
- 帧格式 `PIXFORMAT_RGB565`、尺寸 `FRAMESIZE_QVGA`（先取标准尺寸验证，后续再考虑 240×240）

### 理由

1. **内部 SRAM 不够**：设备实测内部堆仅剩 19/96KB、最大连续块 45KB。
   QVGA RGB565 单帧 = 320×240×2 = 150KB，fb_count=2 → 300KB。走 DRAM 分支必然失败。
2. **任务要绑 core0**：库的 `cameDisPlayTask` 建在 core1/prio5（`unihiker_k10.cpp:417`），
   与电台音频链路（core1/prio 5,5,7）正面撞车。自建时绑 core0，与工程铁律一致。
3. **要拿到原始帧做差分**：库的显示任务拿到帧后直接 `esp_camera_fb_return()` 释放了，
   应用层拿不到帧，无法做帧差分/拍照。

### 代价

需要自己写帧获取循环、帧释放、以及 LVGL 显示路径（不能直接用 `_cam` 图对象，
除非自己管理它的生命周期）。这是本步的主要工作量。
