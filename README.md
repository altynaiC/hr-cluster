# HR Cluster — ESP32-P4 车载仪表盘（心率 / CarPlay / 自行车导航）

在 **ESP32-P4-Function-EV-Board V7 + 5 寸 ST7701 MIPI-DSI 屏（TK050F90H6，原生 480×854，横屏 854×480）** 上实现的多功能车机仪表盘，包含三块互相独立、可同屏协作的功能：

1. **心率监控（GT6）**：通过 BLE 连接华为 GT6 的「心率广播」，显示实时 BPM、心率区间、平均/最大/最小、RMSSD（手表提供时）与趋势曲线。
2. **有线 CarPlay**：P4 作 USB Host 接 iPhone，完成 USBMUX / lockdown / iAP2 / MFi 认证 → NCM IPv6 → AirPlay 屏幕流 → OpenH264 软解 → PPA 缩放 → ST7701 横屏显示，并把屏幕触摸回传为 CarPlay 触摸事件。
3. **NAV 自行车导航（BikeHud）**：ESP32 作 BLE Peripheral（广播名 `BikeHud`）与 Android 手机上的 **BikeHud** App 连接，接收导航状态与矢量地图帧并本地渲染全屏 2D 地图、转向提示、剩余距离/ETA、速度、时间和实时心率。**可与心率带同时在线（双 BLE 连接），也可与 CarPlay 同时运行。**

> 个人实验项目，非商业产品。与 Apple、华为、Garmin 等公司无隶属关系。

---

## 实机效果（手机拍摄，已裁剪/透视校正到屏幕画面）

| 桌面（GT6 / CARPLAY / NAV 三入口） | 心率仪表盘（GT6 BLE 实时心率） |
|---|---|
| ![桌面](docs/images/launcher.jpg) | ![心率仪表盘](docs/images/hr-dashboard.jpg) |

| CarPlay 横屏（顶部叠加显示当前心率 HR / MAX） | NAV 导航（BikeHud 地图 + 中文转向 + 顶栏心率/速度/剩余） |
|---|---|
| ![CarPlay](docs/images/carplay-home.jpg) | ![NAV 导航](docs/images/nav-map.jpg) |

> 上图均为实机运行照片：心率页显示手表实时上报 `75 BPM`、电量 `41%`、AVG/MAX/MIN `77/85/72`，64 px 大字数字配 `BPM ♥`，趋势曲线固定 `40–200 bpm` 标度；CarPlay 页为 iPhone 桌面镜像（左上角 HOME 为本地按钮，顶栏 `HR / MAX` 为本地心率叠加显示，CarPlay 内嵌心率显示功能同步保留）；NAV 页显示 BikeHud 推送的矢量地图、粉色路线/橙色路段、自车位置、`15 m` 距离、中文「左转」，顶栏依次为速度 `0 km/h`、剩余 `17.6 km`、预计 `70 min`、时间 `23:37`、红心心率 `♥ 68`。

---

## 功能特性

### 心率（`hr_client.c` / `hr_ui.c`）
- 扫描 0x180D Heart Rate Service，订阅 0x2A37；支持在 `menuconfig` 中指定目标广播名（如 `HUAWEI GT 6`），否则自动连信号最强的 0x180D 设备。
- 自动重连、掉线重扫；心率区间环 + 64 px 大字 BPM（配 `BPM ♥` 红心）+ 平均/最大/最小 + 固定 `40–200 bpm` 标度的趋势曲线（3×3 小圆点、细网格与刻度）。
- 支持 HRM 电池服务等附加特征发现（按设备实际支持情况）。

### CarPlay（`carplay_*.c` / `iap2_*.c` / `cp_lockdown.c` / `airplay/`）
- USB 2.0 Type-A Host 口接 iPhone（与 OTG Type-C 共用 OTG HS 控制器，使用时需拔掉 OTG 线）。
- vendor 请求 `0x52` → 学习并切换含 USBMUX + NCM 的 CarPlay 配置（掉电重枚举）→ USBMUX v2（16 路并发虚拟 TCP）→ lockdown 配对（NVS 保存 PairRecord）与 TLS 1.2 → `com.apple.carkit.service`。
- 纯 C iAP2：CSM 编解码、链路层（SYN/ACK、重传、分片）、MFi AuthV3（ECDSA P-256 软件签名，mbedTLS）→ NCM/IPv6 link-local → AirPlay 7000（pair-verify、auth-setup、SETUP、屏幕 type 110，ChaCha20-Poly1305，AVCC→Annex B）。
- 解码：Cisco **OpenH264 2.6.0** 纯 C++ 软解（iPhone 发 High Profile + CABAC，ESP32-P4 无 H.264 硬解），双核流水线 + 参考帧保护/丢帧掩盖；PPA 缩放旋转到 854×480 帧缓冲（MADCTL `0x60` 横屏）。`/info maxFPS=20`，20 帧有界队列（保留 12 帧、超龄 600 ms 丢弃），任何丢帧都会请求下一个 IDR 干净重置解码器以避免参考链断裂造成的花屏割裂；DPI 双缓冲加锁并等 vsync 切换，桌面页跳过视频解码（稳态解码约 28.7 ms/帧、队列接近 0）。
- 触摸：本地 CPT/CST8xx 触摸（I2C1，GPIO30/31/29，地址 `0x58`）→ AirPlay 加密事件通道 `hidSendReport` 回传 iPhone。自适应轮询（空闲 10 ms / 按下及抬手后 200 ms 内 5 ms，优先级 5 与解码器同级）、`TCP_NODELAY` + 事件通道互斥锁 + 预编码 HID bplist 模板，点击/滑动按 8 HID px 或 180 ms 长按消歧，短时漏报沿用上次坐标避免误判为滑动。
- 实机状态：投屏、触摸回传链路均已跑通；iPhone 推送 640×360 流时，2026-12-26 串口日志实测静态画面约 **20 fps**，连续动态交互约 **13~16 fps**（见「已知限制」）。

### NAV 导航（`nav_client.c` / `nav_map.c` / `nav_ui.c`）
- BLE Peripheral，NUS 风格服务：Service `0xFFE0`、RX `0xFFE1`（写）、TX `0xFFE2`（notify）。
- 支持包类型：
  - `0x01` 导航状态（速度、方位角、转弯距离、剩余距离、ETA、机动类型、经纬度、限速、UTF-8 路名、夜间标志、红绿灯/摄像头距离等）
  - `0x05` / `0x02` / `0x06` 地图帧（头 / 分片 / commit）→ CRC32 校验 + zlib 解压（ESP ROM `tinfl`）→ 解析矢量几何 → 回 `0x83` ack（含道路/POI 数）
  - `0x07` / `0x08` 设置读写（当前回 `0x81` count=0）、`0x09` 天气、`0x0A` 语音（忽略）
- 2D 俯视矢量地图软件光栅化（854×480 RGB565，PSRAM）：地块/绿地/林地/公园/水系/建筑 → 道路分层 casing/fill → 路线最后绘制（爬坡橙、下坡绿、普通路线粉）→ POI（信号灯、限速、彩色圆点）→ 车头朝上旋转的自车箭头；日/夜两套调色板。
- HUD 界面（全屏地图 + 大顶栏 + 左侧转向卡片）：
  - 顶栏（高 92 px）：速度（48 px）+ `km/h` ｜ 剩余距离（36 px 数字 + 16 px `km`）+ ETA（36 px 数字 + 16 px `min`）｜ 时钟（36 px）｜ `♥` 红心（24 px）+ 心率数字（48 px 红），固定列居中/右对齐 + 分隔线。
  - 左侧转向卡片：转向符号、距转弯点距离、中文路名（`lv_font_conv` 生成的 28 px 2bpp 中文字库，GB2312 一级 3755 字 + 标点 + ASCII）。
  - 非 NAV 页面时刷新定时器自动跳过，不占用 CarPlay / 心率页资源。

### 双 BLE 连接与协议栈配置要点
- NimBLE `MAX_CONNECTIONS=2`（手机 Peripheral + 手表 Central 同时在线）。若为 1，第二个连接建立时 `ble_hs_conn_alloc()` 返回 NULL 会导致 `ble_gap_rx_conn_complete` Store access fault 重启。
- 开启 `CONFIG_BT_NIMBLE_HOST_ALLOW_CONNECT_WITH_SCAN=y`，否则手机连上时 NimBLE 会静默终止正在进行的 HR 扫描。
- `CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU=247`、MSYS 块数 32，降低 0x01/0x02 地图数据写入拥塞。
- **GATT 注册必须在 NimBLE host 启动之前**：`nav_client_register_gatt()` 在 `nimble_port_init()` 之后、`nimble_port_freertos_init()` 之前调用（NimBLE 只在 `ble_gatts_start()` 建一次 ATT 表）。

---

## 硬件连接

| 项目 | 配置 |
|------|------|
| 主控板 | ESP32-P4-Function-EV-Board V7（ESP32-P4，32 MB PSRAM） |
| 屏幕 | TK050F90H6，ST7701，MIPI-DSI（2 lane，LDO3 2.5V，背光 GPIO23，RST GPIO27） |
| 触摸 | CPT 固件分支（CST8xx 系列），I2C1：SDA=GPIO30、SCL=GPIO31、RST=GPIO29，地址 `0x58`（INT 未接到 P4，纯轮询） |
| BLE/Wi-Fi | 板载 ESP32-C6 协处理器，经 SDIO 由 `esp_hosted` + `esp_wifi_remote` 提供，HCI 走 VHCI |
| CarPlay | 板载 USB 2.0 Type-A Host 口（**插 iPhone 时拔掉 OTG Type-C**） |
| 调试串口 | USB-C USB-Serial-JTAG（macOS `/dev/cu.usbmodem*`，Windows `COM*`） |

屏幕 DSI 的 BTA ack 需要打补丁（见下节），否则初始化卡在命令 FIFO 或首帧后黑屏。另有一条无害日志 `esp_lcd_panel_swap_xy(50): swap_xy is not supported by this panel`，来自 `esp_lvgl_port` 在 rotation=0 时尝试旋转，ST7701 不支持，忽略即可（横屏由 MADCTL 完成）。

---

## 目录结构

```
main/                     应用源码
  main.c                  启动与模式分支（心率 / CarPlay 测试片 / 正常运行）
  board_display.c         MIPI-DSI + ST7701 + LVGL 挂载（MADCTL 横屏、LVGL 栈 12K）
  board_touch.c           CPT 触摸 I2C 轮询驱动与坐标映射
  hr_client.c/.h          NimBLE Central：扫描/连接/订阅心率（0x180D/0x2A37）
  hr_ui.c                 心率仪表盘 LVGL 界面
  nav_client.c/.h         NimBLE Peripheral：BikeHud GATT 服务与导航协议
  nav_map.c/.h            地图帧重组/CRC/解压/解析 + 2D 矢量光栅化
  nav_ui.c                NAV 全屏地图 HUD 界面
  nav_cjk_28.c            28 px 2bpp 中文字库（由 Noto Sans SC 生成，OFL）
  nav_heart_24.c          24 px 2bpp 红心 ♥ 字形（Noto Sans SC，OFL）
  hr_bpm_64.c             64 px 4bpp 大字心率数字字库（Montserrat SemiBold，OFL）
  ui_shell.c              启动器与 HOME 切换（心率 / CarPlay / NAV 三页）
  carplay_host.c          CarPlay USB Host 枚举、0x52 配置切换、会话编排
  usbmux_stream.c         USBMUX v2 复用与虚拟 TCP
  cp_lockdown.c           lockdown 配对、PairRecord NVS、TLS
  iap2_csm.c / iap2_link.c / iap2_carplay.c   纯 C iAP2 协议栈
  mfi_local.c             软件 MFi AuthV3（ECDSA P-256，mbedTLS）
  carplay_ncm.c           USB NCM 网络接口
  airplay/                AirPlay 服务端（bplist、SRP/ChaCha20 加密、解码接口）
  carplay_video.c         OpenH264 解码调度 + PPA 缩放 + DSI 直写
  idf_component.yml       组件依赖声明
components/openh264_sw/   本地 OpenH264 解码封装组件（随工程，不在组件仓库）
external/openh264/        OpenH264 2.6.0 固定版本解码源码（Cisco BSD-2-Clause）
local_components/esp_lcd_st7701/  ST7701 驱动本地补丁副本（override_path 接管）
scripts/fetch_openh264.py 拉取并校验 OpenH264 112 个源文件（按 git blob SHA）
tools/                    embed_mfi.py（生成 MFi 数据）、test_iap2.c（Mac 单元测试）等
licenses/                 第三方许可证文本（Noto Sans SC OFL、OpenH264 BSD-2）
CARPLAY_DEBUG.md          CarPlay 全程调试记录与排错结论（非常详细）
docs/DEV_NOTES.md         早期开发记录（历史 README）
HANDOFF-*.md              阶段性交接快照
```

---

## 编译与烧录

### 环境
- **ESP-IDF v5.5.3**，目标 `esp32p4`。
- 组件通过 `idf_component.yml` 在 `idf.py reconfigure` 时自动下载（`managed_components/` 未纳入 git）。
- `external/openh264/` 已随仓库提供（Cisco commit `652bdb7719f30b52b08e506645a7322ff1b2cc6f`）；若删除，可运行 `python3 scripts/fetch_openh264.py` 重新下载并按 SHA 校验。

### 1. 必需的 ESP-IDF 源码补丁（换机器 / 重装 IDF 后要重做）
1. `$IDF_PATH/components/esp_lcd/dsi/esp_lcd_panel_io_dbi.c`：
   将 `mipi_dsi_host_ll_enable_cmd_ack(hal->host, ...)` 改为 `false`（该屏不回 DSI BTA ack）。
2. `$IDF_PATH/components/esp_lcd/dsi/esp_lcd_panel_dpi.c`：
   将 `mipi_dsi_host_ll_dpi_enable_frame_ack(hal->host, ...)` 改为 `false`（视频模式首帧后不等 ack）。

`local_components/esp_lcd_st7701` 已去掉 DCS Read ID，并通过 `idf_component.yml` 的 `override_path` 生效，不依赖 IDF 目录修改。

### 2. MFi 身份（必需，仓库不分发）
`main/mfi_bundle.c` 内嵌 MFi `identity.pk8` 私钥与 `certificate.p7b`/`certificate.der` 证书，出于安全考虑**不提交到 Git**（`.gitignore` 已排除 `main/mfi_bundle.c` 与 `secrets/`）。

把你的 MFi 身份文件放入：

```
secrets/mfi/identity.pk8
secrets/mfi/certificate.p7b
secrets/mfi/certificate.der
```

然后生成：

```bash
python3 tools/embed_mfi.py
```

未生成时 CMake 会直接报错并给出提示。MFi 身份仅用于个人实验，请勿商用或公开分发他人证书。

### 3. 构建、烧录、日志
macOS / Linux（zsh/bash）：

```bash
source "$IDF_PATH/export.sh"
idf.py set-target esp32p4   # 首次或换目标时
idf.py build

# 烧录（460800 偶发串口噪声中断，重试或降到 115200）
idf.py -p /dev/cu.usbmodem101 -b 115200 flash

# 或绕过 stub 直接写（工程当前默认走 ota_0 分区，也可直接 idf.py flash）
cd build && python -m esptool --chip esp32p4 --port /dev/cu.usbmodem101 --baud 460800 \
  --no-stub --before default_reset --after hard_reset write_flash @flash_args

idf.py -p /dev/cu.usbmodem101 monitor   # 退出 Ctrl+]
```

分区表（`partitions.csv`）：`factory` 4 MB、`ota_0` / `ota_1` 各 3 MB。当前固件约 **2.75 MB**（含 28px 中文字库与地图/解码管线），3 MB OTA 分区剩余约 12%，新增资源时请留意。

单元测试（不需要开发板，macOS 可直接编译）：

```bash
cc -std=c11 -Wall -Wextra -Werror -Imain \
   tools/test_iap2.c main/iap2_csm.c main/iap2_link.c main/iap2_carplay.c -o /tmp/test_iap2 && /tmp/test_iap2
```

---

## 使用方法

### 心率
1. 手表：设置 → 心率广播（部分版本在「运动健康 → 设备 → 心率广播」），保持开启并佩戴。
2. 启动后自动扫描带 `0x180D` 的广播；多设备环境可在 `menuconfig → Heart-rate cluster → Preferred advertiser name` 填名字子串固定连接。
3. 桌面点 **HR** 卡片进入心率页，左上角 **HOME** 返回。

### CarPlay
1. 用 USB 线把 iPhone 接到板子 **USB 2.0 Type-A Host 口**，拔掉 OTG Type-C。
2. 手机弹「信任」时点允许（配对信息保存在 NVS，之后自动重连）。
3. 首次或回桌面后进入 CarPlay 页会重排画面；横屏 854×480，触摸回传给手机。

### NAV（BikeHud）
1. 手机安装并打开 **BikeHud**（Android），与设备蓝牙配对（广播名 `BikeHud`），在 App 内连接车机/码表。
2. 进入 NAV 页：未连接显示「等待手机连接」，已连接未收到地图显示「已连接 等待地图数据」。
3. 手机开始导航后自动接收 0x01 状态与 0x05/0x02/0x06 地图帧；左卡显示中文路名与转向，顶栏显示速度、剩余距离/ETA、时钟和实时心率（需心率带同时在线）。

---

## 已知限制
- CarPlay 帧率主要受软解吞吐限制：640×360 输入，串口 `video_test` 实测稳态平均解码约 **28.7 ms/帧（约 20 fps，输入队列 q≈0）**；连续动态交互时 IDR 更频繁，解码上升到约 60~88 ms/帧、画面约 **13~16 fps**（早期版本约 3 fps，后经流水线、错误掩盖、低延迟有界队列与关键帧同步优化提升）。为保证触摸跟手，超过 160 ms 的旧帧会被主动丢弃，偶发参考帧丢失由 OpenH264 错误掩盖处理。后续可进一步优化解码并行度与色彩转换以接近 25~30 fps。
- GT6 的 RMSSD 仅在手环随 0x2A37 上报 RR 间期时有值；RSSI 只在广播时刻采样。
- NAV 地图标签（路名 POI 文字）暂未绘制到地图上；比例尺固定 `1 m/px`，触摸缩放/拖动尚未实现；`0x82` 状态通知、`0x07` 设置持久化未实现。
- 中文字库为 GB2312 一级 3755 字，个别生僻地名用字可能显示为方框；补充字符后重新运行 `lv_font_conv` 即可。

---

## 开源致谢 / 引用的开源项目（Credits & Thanks）

本项目站在很多优秀开源项目的肩膀上，在此特别感谢以下作者与团队：

| 项目 / 作者 | 用途与贡献 | 许可证 |
|-------------|-----------|--------|
| **Espressif ESP-IDF** 及组件生态（`esp_lvgl_port`、`esp_lcd_st7701`（esp-iot-solution）、`esp_hosted`、`esp_wifi_remote`、`esp_h264`、`esp_tinyusb`） | RTOS/驱动/网络栈、LVGL 移植、显示驱动、C6 协处理器与 H.264 软件组件 | Apache-2.0 |
| **LVGL**（lvgl/lvgl，v9.2.0） | 全部 UI 渲染框架、内置字体、canvas 与标签组件 | MIT |
| **Cisco OpenH264**（2.6.0，commit `652bdb77…`） | CarPlay 视频流 H.264 软件解码核心 | BSD-2-Clause |
| **OpenH264 的 ESP32/Tab5 移植与 Carplay-S3**（`components/openh264_sw` 的 CMake 适配来自 Carplay-S3 commit `79a9f169…`，并吸收 Tab5 portable OpenH264 2.6.0 移植经验） | 让 OpenH264 纯 C++ 在无 SIMD 汇编的 ESP32-P4 上稳定运行、PSRAM/线程封装、LTR 与 flush 参考帧修复 | BSD-2-Clause |
| **nbt_carplay — Valentin Radu**（`main/airplay/` 中的 `cp_crypto.c/.h`、`cp_bplist.c/.h`、`annexb.h` 直接沿用其代码与 SPDX 头） | AirPlay 所需的 SRP 认证/加密原语、Apple 二进制 plist（bplist00）编解码、AVCC→Annex B 转换 | **GPL-3.0-only**（按其原许可保留） |
| **xcertplay** 与 **nbt_carplay** 项目作者（协议细节参考） | CarPlay USB/iAP2/MFi/AirPlay 交互流程与加密握手的实现参考 | 遵循各自项目许可 |
| **carplay_esp32_p4x — zhuzhe1983**（https://github.com/zhuzhe1983/carplay_esp32_p4x） | 同为 ESP32-P4 CarPlay 的参考工程：AirPlay 协议细节、NCM 与触摸/显示调试经验参考 | 遵循其仓库许可 |
| **BikeHud — Rengar-Yang**（https://github.com/Rengar-Yang/bikehud） | NAV 功能完全基于它的手机端 APK：BLE 服务/特征（0xFFE0/0xFFE1/0xFFE2）与 0x01/0x05/0x02/0x06/0x83 协议、MapVec 矢量地图编码格式、POI 与道路分类定义 | 遵循其仓库许可（本项目 `nav_map.c`/`nav_client.c` 为按其格式重写的 ESP 端解析与渲染实现） |
| **Monocypher — Loup Vaillant**（`main/airplay/monocypher*.c/.h`） | Ed25519 / X25519 等现代密码原语实现（内嵌其原始版权头） | BSD-2-Clause OR CC0-1.0 |
| **Montserrat** 与 **Noto Sans SC**（Google/Adobe Source Han 系）字体 | UI 英文字体（LVGL 内置）与 28 px 中文字库（`nav_cjk_28.c` 由 Noto Sans SC 经 `lv_font_conv` 生成，OFL 文本见 `licenses/`） | SIL Open Font License 1.1 |
| **屏幕/开发板厂商例程**（`ESP32_P4_ST7701_LVGL_TK050F90H6` 及 7 寸 ST7701 触摸例程、出厂屏固件） | DSI 初始化时序参数（RST/背光/LDO/像素时钟）、CPT 触摸寄存器序列参考 | 厂商提供，仅作硬件时序参考 |

> 对以上所有作者表示衷心感谢！特别感谢 **nbt_carplay（Valentin Radu）** 与 **BikeHud（Rengar-Yang）**：没有它们公开的 AirPlay 加密/bplist 实现与导航协议/地图格式，本项目的 CarPlay 和 NAV 部分很难在这么短时间内走通。

---

## 许可证

- 由于 `main/airplay/` 中包含源自 **nbt_carplay** 的 `GPL-3.0-only` 文件，本仓库整体以 **GNU General Public License v3.0** 发布（全文见 `LICENSE`）；其中明确标注 `GPL-3.0-only` 的文件保持其原许可标识，第三方文件遵循各自原许可证（详见上表与 `licenses/`）。
- `main/` 中不含第三方版权头的业务代码（心率、NAV 解析渲染、UI 等）可自由用于个人学习与非商业改装，保留出处即可。
- `secrets/` 与 `main/mfi_bundle.c`（MFi 证书/私钥）**不随本仓库分发**；`scripts/fetch_openh264.py` 下载的 OpenH264 源码遵循 Cisco BSD-2-Clause（`licenses/OpenH264-LICENSE`）。

## 详细文档
- `CARPLAY_DEBUG.md`：CarPlay 从 USB 枚举到 AirPlay 视频/触摸的完整调试记录、补丁说明、12 节交接快照。
- `HANDOFF-nav-2026-12-26.md`：NAV / BikeHud BLE 协议、连接稳定性根因与修复记录。
- `docs/DEV_NOTES.md`：早期心率阶段 README（含板子初始化时序、补丁背景）。
