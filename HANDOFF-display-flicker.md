# 交接说明：ESP32-P4 仪表屏闪问题排查现状

生成时间：2026-12-24
用途：交给其它 AI 继续排查。**当前有一个已烧录到板子上的实验固件正等待人工观察结果**，见 §6。

---

## 1. 硬件与工程环境

| 项 | 值 |
|---|---|
| 开发板 | ESP32-P4-Function-EV-Board V7（RISC-V，400 MHz，16 MB flash，32 MB hex PSRAM @200 MHz） |
| 屏 | TK050F90H6，5 寸，ST7701 驱动，MIPI-DSI 2 lane，480×854 |
| 控制脚 | BL = GPIO26，RST = GPIO27（均与 vendor demo 一致） |
| 无线 | 板上 ESP32-C6 经 **ESP-Hosted（SDIO）** 提供 Wi-Fi/BLE 控制器，P4 侧跑 NimBLE host（VHCI） |
| 系统 | Windows 10 19041，Git Bash |
| ESP-IDF | v5.5.3（`E:\Espressif\frameworks\esp-idf-v5.5.3`），`IDF_TOOLS_PATH=E:\Espressif\tools` |
| 工程目录 | `E:\ESP32\hr-cluster`（**不是 git 仓库**） |
| 串口 | COM28（USB Serial/JTAG） |
| Vendor 资料 | `E:\ESP32\ESP32-P4开发板_整理资料`；能正常显示的参考工程：`.../ESP32_P4_ST7701_LVGL_TK050F90H6/ESP32_P4_ST7701/ESP32_P4_ST7701` |

### 构建 / 烧录 / 看日志的命令

```bash
# 构建（run_idf.bat 内部会 cd 到工程目录并 call export.bat）
cd /e/Espressif && cmd //c "run_idf.bat idf.py build"

# 烧录。注意：460800 会失败（Packet content transfer stopped），必须 115200；
# 且 115200 也偶发同样错误，重试一次即可。
cd /e/Espressif && cmd //c "run_idf.bat idf.py -p COM28 --baud 115200 flash"

# 抓串口（自写脚本，会打印 "=== port open ==="，并能在 APP 接管 USB-JTAG 导致
# 设备重枚举时自动重开端口；--reset 会硬复位开发板）
cd "C:\Users\164429\AppData\Local\Temp" && \
  E:/Espressif/tools/python_env/idf5.5_py3.11_env/Scripts/python.exe cap_log.py COM28 14 --reset
```

---

## 2. 产品目标（背景，非当前阻塞点）

- **Phase 1（正在做）**：只做心率仪表盘。连接华为 GT6 手表的 BLE Heart Rate Service（0x180D / 特征 0x2A37 / CCCD 0x2902），显示实时 BPM、心率区间、AVG/MAX/MIN、会话时长、HRV(RMSSD)、历史曲线。
- **Phase 2（已批准方向，推迟）**：走板子 USB 2.0 Type-A HS host 口做有线 CarPlay。**法律约束：Apple MFi 身份束是公开/实验性/无授权/可撤销的，仅限个人使用，不得再分发或商用。**
- 功能侧已经跑通：扫描、连接、订阅、数据解析的代码都编译通过并能进入 `STREAMING` 流程；GT6 尚未开广播做端到端验证。

---

## 3. 症状

**整屏周期性全黑/全亮交替闪动**，用户描述："闪是一下子有显示，一下子全黑，就是显示一下就黑，持续闪动"。

- 手机视频（720×1280，2.36 s，71 帧，约 30 fps）逐帧统计"亮度 >200 的像素数"：正常帧 0–20，出现画面的帧 300–800，出现在第 3,10,12,19,21,28,30,37,39,48,55,57,69 帧，**间隔约 9 帧（≈300 ms），占空比只有 15–20%**。这个 ~5 Hz 的节拍很可能是 30 fps 采样对真实刷新率混叠出来的，所以**真实闪动频率可能远高于 5 Hz**（用户后来形容为"快闪"）。
- 纯白填充时"白也不是很白，灰灰的在闪动"。
- 全帧平均亮度几乎不变（97.0–99.8），因为 UI 背景本身接近纯黑（`COL_BG = 0x0B1016`）。

---

## 4. 已经排除的因素（**有证据，不要重复测**）

| 假设 | 排除依据 |
|---|---|
| 供电不足 / USB 线 | 用户换了充电头，现象完全一致；且开发板自带 demo 用同一根线正常。 |
| PSRAM 带宽不足 / DSI underrun | `esp_lcd_panel_dpi.c:475` 无条件使能 underrun 中断，日志里**从未出现** `can't fetch data from external memory fast enough`。 |
| 固件崩溃 / 看门狗复位 | 串口 uptime 单调递增（488→502 s），heap 完全平坦，无 `Guru Meditation`/`abort`。 |
| LVGL 任务被饿死 | `hr_ui_refresh` 实测周期精确 199–232 ms。 |
| BLE / ESP-Hosted 的 SDIO 流量 | 关掉 BLE 的纯显示版本照样闪。 |
| 面板驱动版本漂移 | `E:\ESP32\hr-cluster\local_components\esp_lcd_st7701\esp_lcd_st7701_mipi.c` 与 vendor 那份 diff 只差一处：我删掉了 `esp_lcd_panel_io_rx_param(io, 0x04, ...)` 读 ID（TK050F90H6 不响应 DCS Read，会让 panel init 失败）。默认 init 序列、porch、`ST7701_PANEL_BUS_DSI_2CH_CONFIG()`（2 lane @ 500 Mbps）完全相同。 |
| LVGL 挂载策略 | 改成 vendor 的 `num_fbs=2 + avoid_tearing=1 + full_refresh=1 + buffer_size=H*V + double_buffer=false`（LVGL 直接画进两块 DPI 帧缓冲、vsync 翻转）后**仍然闪，而且更快**。 |
| LDO3 冲突 | 只有显示去拿 `DSI_PHY_LDO_CHAN(3)`。 |
| GPIO 冲突 | ESP-Hosted SDIO 用 14–19（CLK18/CMD19/RST54），与 26/27 不冲突。 |

**结论性判断：闪动发生在"扫描输出/DSI 链路"层面，与应用代码、LVGL 怎么画无关。** 依据是：一个不画任何 UI、不开 BLE、只把帧缓冲涂成静态颜色的固件依然闪。

---

## 5. 当前代码状态（含**临时脚手架**，收尾时要删）

### `main/board_display.c`
- `#define DIAG_NO_LVGL 1`（第 26 行）：**当前置 1**，`board_display_init()` 里 `lvgl_port_init()` 和整个 `lvgl_port_add_disp_dsi()` 块被 `#if !DIAG_NO_LVGL` 跳过 → 纯 esp_lcd 上电。
- `dpi_cfg`：`num_fbs = 2`，`in/out_color_format = LCD_COLOR_FMT_RGB888`，`dpi_clock_freq_mhz = 28`，porch = h(30/10/80) v(27/12/20)。
  - 注意：第 23 行注释写"~61 Hz"是错的，实际 htotal=600、vtotal=913 → **28e6/600/913 = 50.96 Hz**。
- LVGL 挂载参数（`DIAG_NO_LVGL=0` 时生效）已经是 vendor 那套：`buffer_size = LCD_H_RES*LCD_V_RES`、`double_buffer=false`、`full_refresh=1`、`avoid_tearing=1`、`buff_dma=0`、`buff_spiram=1`、`sw_rotate=0`。
- 文件末尾 `board_display_debug_fill_buffers(first, second)`：用 `esp_lcd_dpi_panel_get_frame_buffer(s_panel, 2, &fb0, &fb1)` 取两块 FB，分别 memset 再 `esp_cache_msync(DIR_C2M|UNALIGNED)`。

### `main/main.c`
- `#define DIAG_DISPLAY_ONLY 1`（不启动 `hr_client_start()`）
- `#define DIAG_FILL_FBS 1` → 不调用 `hr_ui_create()`，改为 `board_display_debug_fill_buffers(0xFF, 0x80)`
- `diag_probe` 任务：1 Hz 打印 uptime / heap / internal heap / BL、RST 电平。**注意 `bl=0 rst=0` 是假线索**：`GPIO_MODE_OUTPUT` 关掉了输入通路，读不到真实电平，别追。

### `main/hr_ui.c`
- `hr_ui_refresh()` 顶部有临时探针：每 25 tick 打印 tick/period/heap/reset，以及 `static bool s_static_test = false`（置 true 可让 UI 画完就不再更新）。

### `sdkconfig` 与 vendor 的差异（尚未验证是否有影响）
- `CONFIG_LV_COLOR_DEPTH=24`（**vendor 是 16**）→ 若走 RGB565，LVGL 侧 PSRAM 流量可减半。
- `CONFIG_FREERTOS_HZ=1000`（vendor 100）
- `CONFIG_LCD_DSI_ISR_HANDLER_IN_IRAM=y`、`CONFIG_LCD_DSI_OBJ_FORCE_INTERNAL=y`、`CONFIG_SPIRAM_MODE_HEX=y`、`CONFIG_SPIRAM_SPEED_200M=y`、`CONFIG_CACHE_L2_CACHE_128KB=y` — 这几项与 vendor 相同。
- 两边都没开 `CONFIG_LCD_DSI_ISR_CACHE_SAFE`。

---

## 6. 板上正在跑的实验 + 判定表

当前固件：**无 LVGL、无 BLE，两块 FB 分别涂 0xFF(白) 和 0x80(灰)**。故意用两个不同灰度，是为了区分"缓冲在轮替"和"扫描丢帧"。

| 观察结果 | 含义 | 下一步 |
|---|---|---|
| 稳定不闪（纯白或纯灰） | 扫描输出本身是好的 | 回去查 LVGL 挂载/渲染路径（`on_color_trans_done` 与 `trans_sem` 的时序） |
| 白 ↔ 灰 交替 | DMA 正常轮询两块缓冲，但每帧都在换缓冲，说明 `cur_fb_index` 被改动 | 查 `esp_lcd_dpi_panel_t.cur_fb_index` 的翻转来源（`esp_lcd_panel_dpi.c:519`） |
| 白 ↔ 黑 交替 | **扫描输出在丢帧**，DSI 链路层面问题 | 走 §7 的主嫌疑（disable_lp / lane 速率 / 像素时钟） |

---

## 7. 当前主嫌疑（已量化，尚未验证）

出处：[esp_lcd_panel_dpi.c:303-321](file:///E:/Espressif/frameworks/esp-idf-v5.5.3/components/esp_lcd/dsi/esp_lcd_panel_dpi.c#L303)

```c
if (panel_config->flags.disable_lp) {          // 默认 0 → 走 else
    mipi_dsi_host_ll_dpi_enable_lp_horizontal_timing(hal->host, false, false);
    mipi_dsi_host_ll_dpi_enable_lp_vertical_timing(hal->host, false, false, false, false);
    mipi_dsi_host_ll_dpi_enable_lp_command(hal->host, false);
} else {
    mipi_dsi_host_ll_dpi_enable_lp_horizontal_timing(hal->host, true, true);   // 允许每行消隐期进 LP
    mipi_dsi_host_ll_dpi_enable_lp_vertical_timing(hal->host, true, true, true, true);
    mipi_dsi_host_ll_dpi_enable_lp_command(hal->host, true);
}
```

算术：
- 像素流需求 = 28 MHz × 24 bpp = **672 Mbps**
- 通道容量 = 2 lane × `lane_bit_rate_mbps = 500` = **1000 Mbps**（D-PHY HS 数据段无 8b/10b 开销，只有 packet ECC）
- 有效期占比 = (480/600) × (854/913) = **0.748** → 若消隐期 lane 掉 LP，则行有效期内要压完 672 Mbps，瞬时需求 = 672/0.748 = **898 Mbps，占容量 90%，余量仅 10%**
- 每帧 480 行 × 51 Hz = **每秒 24480 次 LP→HS 唤醒**；一次唤醒晚点就丢行首，而 `esp_lcd_panel_dpi.c:336` 设了 `underrun_discard_count = h_size`，**一次丢整行**。

这个模型同时解释了"静态涂白也闪"和"没有任何 underrun 日志"（不是内存取不到数，而是链路时序错过）。

### 待试的单变量修改（按优先级，一次只改一个）
1. `dpi_cfg.flags.disable_lp = 1` — 让数据 lane 全程保持 HS，不做消隐期 LP 切换。**最可能、代价最小、不改 PHY 协商。**
2. `bus_cfg.lane_bit_rate_mbps = 1000`（覆盖 `ST7701_PANEL_BUS_DSI_2CH_CONFIG()` 里的 500）— 直接扩带宽。
3. `DPI_PIXEL_CLK_MHZ` 28 → 20（约 36 Hz）— 降需求。
4. 改 `CONFIG_LV_COLOR_DEPTH=16` 并把 panel 侧 `bits_per_pixel`/`out_color_format` 一起改成 RGB565 — 帧缓冲和扫描带宽都减半（需全量重编，注意颜色转换）。

---

## 8. 修好之后必须做的收尾

1. 删除所有临时脚手架：`DIAG_NO_LVGL`、`DIAG_DISPLAY_ONLY`、`DIAG_FILL_FBS`、`diag_probe` 任务、`board_display_debug_fill_buffers()` 及其在 `board_display.h` 的声明、`hr_ui.c` 里的 `s_static_test` 和 tick/heap 打印；`esp_reset_reason()` 那条 boot 日志自行决定是否保留。
2. 把 `DIAG_*` 三个宏恢复成 0、`DIAG_NO_LVGL` 恢复成 0，确认 UI + BLE 全开时屏幕稳定。
3. 让用户在 GT6 上开启"心率广播"，验证连接/订阅/数据；必要时在 `menuconfig` 里把 `CONFIG_HR_TARGET_NAME` 固定成手表的广播名。
4. 更新 `E:\ESP32\hr-cluster\README.md`（已记录构建状态、COM 口识别、115200 波特率绕法、`swap_xy is not supported` 是无害报错等）。
5. 顺手改正 `board_display.c:23` 的 "~61 Hz" 注释为 ~51 Hz。

## 9. 其它已知的良性现象（别再追）
- `swap_xy is not supported on this panel` 报错来自 `esp_lvgl_port_disp.c:635`，在 rotation 全 0 时也会调用，无害。
- `esp_lcd_dpi_panel_enable_dma2d()` 只存在于 IDF 6，vendor demo 里那行是无效/未编译的（该 demo 在 IDF 5.5 下并不能原样编译），所以"vendor demo 一定能直接对照"这个前提本身要打个折扣——用户说的"自带 demo 正常"可能指出厂预烧的测试程序。
