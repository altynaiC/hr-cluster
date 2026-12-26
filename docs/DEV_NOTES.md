> 本文为历史开发记录（原 `README.md`），部分描述（如“Phase 2 预留 CarPlay”“bin 1.22 MB”）已过时；最新功能与说明见根目录 [`README.md`](../README.md)。

# ESP32-P4 心率仪表 (Phase 1)

目标：在 ESP32-P4-Function-EV-Board V7 + 5 寸 TK050F90H6（480×854 MIPI-DSI）上，
连接华为 GT6 的「心率广播」，用 LVGL 显示实时心率、区间、平均/最大/最小、时长与趋势。

CarPlay 互联留到 Phase 2（走板上 USB 2.0 Type-A 高速 Host 口）。

## 工程来源

以厂商 5 寸例程 `ESP32_P4_ST7701_LVGL_TK050F90H6` 为底架，保留了它的
DSI/LVGL 初始化时序（GPIO27 RST / GPIO23 背光 / LDO3 2.5V / 28MHz 像素时钟），
删除了厂商示例里未启用的 `main/hyn` 参考驱动（`main/board_touch.c` 按面板实际 CPT/CST8xx 触摸协议编写，地址 `0x58`，见下节“触摸”）；BLE 与 UI 是新写的。

| 文件 | 作用 |
|------|------|
| `main/board_display.c` | MIPI-DSI + ST7701 + LVGL 挂载 |
| `main/hr_client.c` | NimBLE 中枢，扫描 Heart Rate Service(0x180D) 并订阅 0x2A37 |
| `main/hr_ui.c` | 仪表盘界面（环形区间 + 大字 BPM + 统计块 + 趋势曲线） |
| `main/Kconfig` | 目标设备名、最大心率、区间阈值、曲线长度 |

## 必要的外部补丁（已应用，换机器需重做）

1. `$IDF_PATH/components/esp_lcd/dsi/esp_lcd_panel_io_dbi.c`
   `mipi_dsi_host_ll_enable_cmd_ack(hal->host, ...)` 改为 `false`。
   该屏不回 DSI BTA ack，否则初始化卡在命令 FIFO（黑屏/看门狗）。
2. `$IDF_PATH/components/esp_lcd/dsi/esp_lcd_panel_dpi.c`
   `mipi_dsi_host_ll_dpi_enable_frame_ack(hal->host, ...)` 改为 `false`。
   同一原因：视频模式下每帧结束都会等面板 BTA ack，该屏不回 ack 会导致视频流发完首帧就停住、屏幕全黑（DSI 硬件彩条 `set_pattern` 能显示但帧缓冲画面出不来）。2026-12-25 实测定位。
3. `local_components/esp_lcd_st7701/esp_lcd_st7701_mipi.c`
   去掉 `esp_lcd_panel_io_rx_param(io, 0x04, ...)` 读屏 ID。
   该屏不响应 DCS Read ID，返回错误会让 `esp_lcd_panel_init()` 直接失败。
   这个驱动副本用 `main/idf_component.yml` 里的 `override_path` 接管，
   不会被组件管理器重新下载覆盖。

## 环境

### macOS（另一台开发机，2026-12-24~25 在此开发）

```
ESP-IDF  ~/esp/esp-idf-v5.5.3   （官方 zip 解压，非 git 仓库）
tools    ~/.espressif           （riscv32-esp-elf 14.2 / cmake 3.30.2 / ninja 1.12.1 / python3.13 venv）
串口     /dev/cu.usbmodem1401   （USB Serial/JTAG，VID 0x303A / PID 0x1001）
```

已应用的 IDF 补丁与 Windows 相同：`components/esp_lcd/dsi/esp_lcd_panel_io_dbi.c` 中
`mipi_dsi_host_ll_enable_cmd_ack(hal->host, false)` 和 `components/esp_lcd/dsi/esp_lcd_panel_dpi.c` 中
`mipi_dsi_host_ll_dpi_enable_frame_ack(hal->host, false)`（重装 IDF 后要重做）。
`local_components/esp_lcd_st7701` 的补丁在工程里，无需处理。
在 Mac 上开发期间，`dependencies.lock` 中本地组件路径改成了 Mac 绝对路径（2026-12-25 拷回 Windows 后已改回 Windows 路径，见下节）。

```bash
./tools/idf.sh build
./tools/idf.sh -p /dev/cu.usbmodem1401 -b 460800 flash
./tools/idf.sh -p /dev/cu.usbmodem1401 monitor      # 退出 Ctrl+]
```

实测 macOS 上 460800 也会偶发 `Packet content transfer stopped`，与 Windows 一样用 115200 并重试一次即可。
串口名用 `/dev/cu.usbmodem*`（不是 `/dev/tty.*`，后者会被阻塞等待载波）。

### Windows（当前开发机，2026-12-25 回迁已验证 reconfigure）

```
ESP-IDF  E:\Espressif\frameworks\esp-idf-v5.5.3
tools    E:\Espressif\tools
python   E:\Espressif\python-v3.11.9（IDF 自带 venv: idf5.5_py3.11_env）
调试串口 COM28（USB Serial/JTAG，VID 0x303A / PID 0x1001，被其它程序占用时先用 idf.py -p COM28 试）
```

Git Bash 里 `export.bat` 会因 `MSYSTEM` 拒绝执行，用包装脚本 `E:\Espressif\run_idf.bat`：

```bash
cmd //c "E:\Espressif\run_idf.bat idf.py build"
cmd //c "E:\Espressif\run_idf.bat idf.py -p COM28 -b 115200 flash"
```

`run_idf.bat` 内已写死 `cd /d E:\ESP32\hr-cluster` 并设好 `IDF_PATH` / `IDF_TOOLS_PATH`，本工程可直接使用；换工程需改其中的 `cd /d`。

**Windows ↔ macOS 互拷注意 `dependencies.lock`**：其中 `espressif/esp_lcd_st7701` 记录的是绝对路径（当前为 `E:\ESP32\hr-cluster\local_components\esp_lcd_st7701`）。换系统或换目录后，把它改成本机路径（或用正斜杠），或删掉 `dependencies.lock` 后跑 `idf.py reconfigure`（后者会重新解析依赖版本，需联网确认）。另外 IDF 补丁 `esp_lcd_panel_io_dbi.c` 的 `mipi_dsi_host_ll_enable_cmd_ack(hal->host, false)` 在本机 IDF 中**已存在**（2026-12-25 核实第 39 行）。

## 编译烧录

```bash
idf.py set-target esp32p4     # 工程已带 sdkconfig（esp32p4），通常无需重跑；仅换芯片目标时需要
idf.py build flash monitor
```

`idf.py build` 已验证通过：`build/hr-cluster.bin` ≈ 1.22 MB（app 分区 3 MB，余 60%）。
主机只用中枢/观察角色，不调 `ble_svc_gap_device_name_set`（GAP Service 未编入）。

日志从 USB-C 口的 USB-Serial-JTAG 输出（`CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG`），
烧录前确认设备管理器里出现了 `USB 串行 JTAG` COM 口（不是 com0com 的虚拟 COM1/COM2）。

实测 460800 波特率会中断在 `Packet content transfer stopped (received 2 bytes)`，
`idf.py -p COM28 --baud 115200 flash` 一次通过；换口/换线后若再遇到，先降波特率。
用脚本读串口抓日志时注意：app 接管 USB-JTAG 时端口会重新枚举（约 1 s），
需要按异常重开端口，或干脆不复位直接读运行日志。

## 上电日志核对（已通过）

```
esp_psram: Found 32MB PSRAM device / Speed: 200MHz
LVGL: Starting LVGL task
st7701_mipi: The 36h/3Ah command has been used ...      ← 厂商驱动固定提示，init_cmds=NULL
hr_ui: dashboard built
transport: Identified slave [esp32c6]
vhci_drv: Host BT Support: Enabled / BT Transport Type: VHCI
hr_client: BLE host ready
hr_client: advertiser "..." rssi=-xx                     ← 每 4 s 一轮扫描
```

`E (2008) lcd_panel: esp_lcd_panel_swap_xy(50): swap_xy is not supported by this panel`
来自 esp_lvgl_port 在 rotation=0 时无条件调 `swap_xy/mirror`，ST7701 不支持，返回值被忽略，
不影响显示，无需处理。

若一轮扫描后打印 `no heart-rate broadcaster in range`，说明附近没有广播 0x180D 的设备
（手表的心率广播未开或未佩戴），不是链路问题。


## 蓝牙链路

BLE 控制器在板载 ESP32-C6 上，NimBLE 主机跑在 P4，HCI 走 VHCI 复用 SDIO：

```
P4 NimBLE ── VHCI ── ESP-Hosted ── SDIO(CMD19/CLK18/D0-D3=14..17, RST=54) ── C6 controller
```

初始化顺序不能变：`esp_hosted_connect_to_slave()` →
`esp_hosted_bt_controller_init()` → `esp_hosted_bt_controller_enable()` → `nimble_port_init()`。

厂商 C6 固件 `烧录文件/2-c6-wifi_release.bin` 已确认带 BLE 控制器：实机打印
`transport: Identified slave [esp32c6]` + `HCI over SDIO` + `Host BT Support: Enabled`，
不需要重编从机固件。万一换固件后串口打印 `bt controller init failed`，再自己编译：

```bash
cd managed_components/espressif__esp_hosted/slave
idf.py set-target esp32c6 && idf.py build
# 板上给 C6 下载：P4 先烧 1-p4-shao-lu-mo-shi_release.bin 充当串口桥（TX=IO52, RX=IO51）
```

## 对接华为 GT6

手表：设置 → 心率广播（部分版本在「运动健康 → 设备 → 心率广播」），保持开启并佩戴。

启动后串口会列出所有带名字或带 0x180D 的广播设备：

```
I (1234) hr_client: advertiser "HUAWEI GT 6" rssi=-58 [0x180D]
```

默认连接信号最强且广播 0x180D 的设备。若车上同时有多台手机/手表在广播心率，
把上面看到的名字填进 `idf.py menuconfig → Heart-rate cluster → Preferred advertiser name`
（子串、忽略大小写）即可固定只连手表。

## CarPlay 视频管线测试模式（Task #3）

`sdkconfig` 里 `CONFIG_CARPLAY_VIDEO_TEST=y` 时，固件跳过 LVGL / 心率 UI / BLE，
改为循环播放内嵌的 constrained-baseline H.264 测试片（`main/assets/test_480x272.h264`）：
双核流水线：core 1 `esp_h264` 软件解码 → I420 双缓冲交接 → core 0 CPU 查表转 RGB888 → PPA RGB888 缩放铺满 480x854 → 直写 MIPI-DSI 帧缓冲。（USB 角色取决于 `CARPLAY_USB_HOST` / `CARPLAY_USB_DEVICE`，见下一节。）

- 480x272 档：~32 fps，全屏 480x850 铺满（色彩与源帧一致）；640x360 档需 `menuconfig → CarPlay → Test clip resolution` 切换（解码器 ~6 Mpx/s，30fps 偏紧）
- 注意：PPA 的 YUV420→RGB888 在本板实测不可用（色度错），色彩转换在 CPU 做，详见 `CARPLAY_DEBUG.md` 第 10 节
- P4 没有 H.264 硬解，只有软件解码（tinyH264），吞吐约 6 Mpx/s —— CarPlay 分辨率要 ≤480x272@30
- 切回心率仪表盘（LVGL + BLE）：把 `CONFIG_CARPLAY_VIDEO_TEST` 设回 n（同时 `CONFIG_CARPLAY_USB_HOST` 设 n 可关掉 CarPlay Host），重新 build 即可（见 `main/main.c` 分支）
- 详细结论、实现要点与踩坑见 `CARPLAY_DEBUG.md` 第 10 节

## CarPlay Task #4：USB Host + iAP2 骨架（进行中）

- 当前 `sdkconfig.defaults` 默认 `CONFIG_CARPLAY_USB_HOST=y`：P4 在 **USB 2.0 Type-A 口作 USB Host 接 iPhone**，**必须拔掉 OTG Type-C 线**（两者共用 OTG HS 控制器）。
- `main/carplay_host.c`（里程碑 4.1，**iPhone 实测通过**）：枚举 Apple 设备 → vendor 请求 `0x52` → 学习并切换含 USBMUX + NCM 的 CarPlay 配置（`enum_filter_cb` + 掉电重枚举）→ USBMUX v2。
- 里程碑 4.2（**iPhone 实测通过**）：`main/usbmux_stream.c`（后台收包泵 + 16 路并发虚拟 TCP）与 `main/cp_lockdown.c`（NVS 持久化 RSA-2048 PairRecord、iPhone“信任”配对、`StartSession` + TLS 1.2、`com.apple.carkit.service` + TLS）。
- iAP2 纯 C 核心（**已挂到 carkit TLS 流上，真机识别 `0x1D01`→`0x1D02`、MFi 认证、NCM/IPv6、AirPlay 屏幕流均已通过**，见下节与 `CARPLAY_DEBUG.md` 11.5 / 第 12 节）：
  - `main/iap2_csm.c`：CSM 编解码 / 分帧 / CarPlay 消息构造器
  - `main/iap2_link.c`：iAP2 链路层（marker、SYN/ACK、重发、按序分片）
  - `main/iap2_carplay.c`：识别、MFi（可插拔 `iap2_mfi_ops_t` 证书/签名回调）、认证后订阅、CarPlayStartSession 状态机
- Mac 上跑协议单元测试（无需板子）：
  ```bash
  cc -std=c11 -Wall -Wextra -Werror -Imain \
     tools/test_iap2.c main/iap2_csm.c main/iap2_link.c main/iap2_carplay.c -o /tmp/test_iap2 && /tmp/test_iap2
  ```
- 接线、预期日志与里程碑 4.1–4.6 详见 `CARPLAY_DEBUG.md` 第 2、9、11、12 节。MFi 身份已用 `secrets/mfi/`（`certificate.p7b` + `identity.pk8`，仅个人实验用，不分发不商用）。

## CarPlay 显示与触摸（4.5 / 4.6 增量，2026-12-25）

- **红蓝相反已修**：`carplay_video.c` `video_show()` 交换 U/V 色度平面（等价 R↔B，零成本）。
- **横屏**：`board_display.h` 的 `BOARD_DISPLAY_LANDSCAPE=1`（默认）时，ST7701 补发 MADCTL `0x60`（MV|MX），逻辑帧 854×480；DPI 时序与帧缓冲保持面板原生 480×854，旋转/缩放由 PPA SRM 完成（`rotation_angle=90` + `mirror_x=true`）。设 0 回到原生竖屏 480×854。
- **触摸（本地已跑通，2026-12-25）**：`main/board_touch.[ch]` 独立使用 `I2C_NUM_1` 跑在触摸专用引脚 **TP_SDA=GPIO30、TP_SCL=GPIO31、TP_RESET=GPIO29**（400 kHz；`TP_INT` 在原理图上未接到 ESP32-P4，纯轮询，不占用 ES8311 的 GPIO7/8）。触摸芯片属于 CST8xx 系列的 **CPT 固件分支，地址 `0x58`**（不是 `main/hyn` 的 `0x15`），协议与厂商 `ESP32_P4_ST7701_7inch/.../main/touch/touch.c` 及本屏出厂固件 `3-TK050F90H6_..._release.bin` 一致：发 `{D0 07 00 00}` → 收 10 字节 → 发 `{D0 00 02 AB}`；`nx = b[4]|((b[7]&0x0F)<<8)`（0..479）、`ny = b[5]|((b[7]&0xF0)<<4)`（0..853），按下判 `(b[8]&0x20)!=0`（含 `0x20`/`0x21`），加 3 帧松手去抖，再按 MADCTL `0x60` 映射到横屏 854×480。实测日志 `touch chip detected at addr 0x58`、按下/拖动/松手坐标连续正常。
- **触摸 HID 回传**：`airplay_server_send_hid()` / `airplay_server_send_touch()` 在加密事件通道发 `POST /command {"type":"hidSendReport","uuid":"2a2a2a2a","hidReport":<12B>}`（2 槽 × `[slot,tip,xL,xH,yL,yH]`，u16 LE，坐标按 `/info` 的 480×480）。`video_touch_task` 已在按下/移动/抬起时调用（最小间隔 8 ms，按住每 200 ms 打 `touch: held` 诊断）；**触摸控制器本地已通，HID 回传 iPhone 的实机点击效果待插 iPhone 验证**（若方向/缩放不对，调 `board_touch_init` 的 `swap_xy/mirror` 或 `TOUCH_HID_W/H`）。
- **当前实测**：iPhone 自动重连、屏幕流正常；显示 ~3 fps（解码吞吐瓶颈 `recon_work≈1.1~1.4 s/s`，待优化）。
- **换电脑继续开发**：先看 `CARPLAY_DEBUG.md` 第 12 节“交接快照”（必带文件、IDF 补丁、待办优先级、已知坑）。
- 细节、实测日志与参考实现出处见 `CARPLAY_DEBUG.md` 11.5 / 第 12 节。

## 已知边界

- 字体最大 Montserrat 48，BPM 数字偏小；要更大字号需自行生成点阵字体。
- 屏幕原生竖屏 480×854；CarPlay 视频管线已按横屏 854×480 运行（见上节），LVGL 心率 UI 的横屏仍走原生竖屏布局。
- 触摸控制器本地读取已通（GPIO30/31/29，地址 `0x58`，CPT 协议）；AirPlay HID 回传给 iPhone 的实际点击位置/缩放（854×480 → 480×480）待接 iPhone 验证。
- RMSSD 只在手表随 0x2A37 附带 RR 间区时才有值，否则显示 `--`。
- RSSI 取广播时刻的采样值，连接后不再刷新。
