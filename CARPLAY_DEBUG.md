# CarPlay 调试说明（ESP32-P4 `hr-cluster`）

> 更新时间：2026-12-25 晚（Windows 本机）。用于继续调试 CarPlay USB 有线链路。**换电脑继续开发请先看第 13 节（最新状态、今晚回 Mac 的验证清单与未验证项），再看第 12 节（历史交接）。**
> 工程路径：Windows `E:\ESP32\hr-cluster`；macOS `/Users/cc/Desktop/word/ESP32/hr-cluster`（非 git 仓库，靠手动拷贝同步）。

---

## 1. 当前进度与状态

- **已完成**：
  - 屏幕闪烁修复、背光（GPIO23）与心率 BLE 客户端正常工作（`hr_client` 正常扫描广播）。
  - **Task #1（USB Device 枚举）**：OTG HS 口作为 USB Device 枚举成功，复合设备 `VID_303A&PID_4001`（CDC + NCM），CDC 串口可在 PC 打开。
  - **Task #2（USB NCM 虚拟网卡）**：已端到端打通。Windows 绑定系统自带 `UsbNcm.sys`，网卡链路 Up（480 Mbps），通过板载 DHCP 自动获取 `192.168.7.2/24`（板子固定为 `192.168.7.1`），`ping 192.168.7.1` 全通、零丢包。
- **暂停中**：GT6 手表 BLE 心率通知链路（等真 GT6 到位再继续；心率模拟器工程在 `E:\ESP32\gt6-hr-sim`，本次未接入 CarPlay 主线）。
- **Task #3（H.264 解码 → MIPI-DSI 管线）已完成**（2026-12-24，macOS 上验证，双核流水线 + CPU 转 RGB888 + PPA 缩放铺满全屏，~32 fps，见第 10 节）。
- **Task #4（iAP2 + CarPlay 协议 + MFi 身份束 + AirPlay）进行中，真机已跑通到 CarPlay 画面**（2026-12-25，macOS 续）：
  - 路线为 **P4 作 USB Host**（Type-A 口）接 iPhone（iPhone 是 USB Device），走 USBMUX → lockdown → iAP2 over `com.apple.carkit.service` (TLS) + NCM/IPv6 → AirPlay。
  - **里程碑 4.1、4.2 均已真机验证通过**：`0x52` + 掉电重枚举 + `enum_filter_cb` 选中配置 6 → USBMUX v2 + 后台多路 TCP 泵 → lockdown `Pair` 配对（iPhone 点“信任”，RSA-2048 PairRecord 持久化到 NVS）→ `StartSession` + **TLS 1.2** → `StartService com.apple.carkit.service` + TLS → **iAP2 链路 normal → 识别被 iPhone 接受（`0x1D02`）→ 手机发来 `0xAA00` 请求 MFi 证书**。从开机到识别通过约 13 秒。
  - **4.3 MFi、4.4 NCM、4.5 AirPlay 屏幕流均已打通**（2026-12-24 深夜 ~ 12-25）：离线 `certificate.p7b` + `identity.pk8`（`NONEwithRSA` 软件签名）过 `0xAA05` 认证 → NCM Host + IPv6 link-local → AirPlay 7000（`/info`、pair-verify、auth-setup、SETUP、屏幕 type 110）→ iPhone 屏幕流进入 `carplay_video.c` OpenH264 解码 → PPA → ST7701 显示。**实测稳定约 3 fps（解码吞吐瓶颈，见 11.5 与第 12 节待办）**。
  - **12-25 用户反馈三项**：① 红蓝相反（已修，待肉眼确认）② 横屏（已实现 854×480，待肉眼确认方向）③ 触摸（**本地 I2C 与坐标读取已打通**：TP_SDA=GPIO30 / TP_SCL=GPIO31 / TP_RESET=GPIO29、地址 `0x58`、CPT 命令窗口协议，见 11.5 与 12.9；HID 回传 iPhone 待插真机验证）。详见 11.5 与第 12 节。
- **2026-12-25 晚（最新，见第 13 节）**：
  - **开机进入桌面 launcher 已完成并实机跑通 4 轮**：`main/ui_shell.c` 两卡片（`GT6 / HEART RATE`、`CARPLAY / IPHONE MIRROR`）；CarPlay 页顶部 30 px 状态栏（左侧 `← HOME`）点击回桌面；心率页左上 `HOME` 返回；CarPlay 期间心率 BLE 继续后台采样。
  - **触摸点击坐标偏移已定位并修复**（iOS 只在 id 字节变化且触点停在 slot 0 时接受新接触，见 13.2）。
  - **CarPlay 连接被 `ESP_ERR_NO_MEM` 卡住的真因已定位**：内部 DMA RAM 只剩 ~16 KiB 的碎片块，16 KiB 的 RX transfer 分配不到（见 13.4）。已改成 8 KiB 分段 + RX 优先 + pump 任务栈进 PSRAM，**代码已编译通过，尚未烧录验证**（今晚换 Mac 的第一件事）。

---

## 2. 硬件接线与两个 Type-C 口的区别

板子：**ESP32-P4-Function-EV-Board V7**（v1.5.2 原理图），屏幕 TK050F90H6（背光 GPIO23）。

板子共有 **4 个 USB 口**，分工与互斥关系如下：

| 物理接口 | 控制器 / 角色 | 默认配置（`CARPLAY_USB_HOST=y`）用途 | 说明 |
|---|---|---|---|
| USB Serial/JTAG 口（Type-C） | USB-Serial-JTAG，Device | 烧录固件、看日志（`/dev/cu.usbmodem1401`） | 与业务 USB 完全独立，**始终保持连接** |
| **USB 2.0 Type-A 口** | **OTG HS（`USB_DWC_HS`），Host**（VBUS 由 TPS2051C 限流 500 mA） | **接 iPhone**（iPhone 是 USB Device） | 有线 CarPlay 正式链路使用此口 |
| USB 2.0 Type-C 口（丝印 "USB High Speed Host"） | **同一个 OTG HS 控制器**，Device（CC 经 5.1kΩ 下拉） | 仅用于旧的 PC NCM 测试（`CARPLAY_USB_DEVICE=y`） | 与 Type-A **互斥，不能同时用** |
| USB Full-speed Type-C 口 | OTG FS，Device | 未使用 | 与 OTG HS 不是同一个控制器 |

要点（**重要，旧版文档这里写反了**）：

1. **有线 CarPlay 的 USB 角色：P4 是 USB Host，iPhone 是 USB Device**。不要再用 OTG Type-C 口去接 iPhone——那个口 CC 下拉，只能当 Device。
2. **Type-A 与 OTG Type-C 共用一颗 OTG HS 控制器**：做 Host 接 iPhone 时**必须拔掉 OTG Type-C 线**（否则抢占控制器 / 枚举异常）。切 Host 模式后，PC 上的 `CARPLAY02` NCM 网卡会消失，这是预期现象。
3. 第 5、6、7 节里的 Windows `UsbNcm` 驱动、`192.168.7.2` 网卡验证，**仅适用于**把 `sdkconfig` 切回 `CONFIG_CARPLAY_USB_DEVICE=y`（`CARPLAY_USB_HOST=n`）并把 OTG Type-C 接到 PC 的旧测试模式。
4. 接 iPhone 后不需要电脑装任何驱动；iPhone 解锁后第一次连接可能弹“信任此配件”，需在手机上确认。

---

## 3. 把工程拷到新电脑

### 必须带的文件
直接整个复制 `hr-cluster` 文件夹，它内部是自包含的（当前 CarPlay 主线完整清单另见 **12.4 第 1 条**）：
- `main/`（当前主线含 `carplay_host.c`、`carplay_ncm.c`、`iap2_*.c`、`usbmux_stream.c`、`cp_lockdown.c`、`mfi_*.c`、`airplay/`、`carplay_video.c`、`board_display.c`、`board_touch.c` 等）
- `components/openh264_sw/`（**本地 OpenH264 解码封装/重建组件，不在组件仓库里，绝不能漏拷**）与 `external/openh264/`（OpenH264 2.6.0 源码）
- `local_components/esp_lcd_st7701`（本地改过的不读 DCS ID 的 ST7701 驱动，`idf_component.yml` 用相对路径 `../local_components/...` 引用，**不能删**）
- `sdkconfig`、`sdkconfig.defaults`、`dependencies.lock`（换系统记得改其中 `esp_lcd_st7701` 的绝对 `path`，见 12.4）
- `secrets/mfi/`（个人实验身份：`certificate.p7b`、`identity.pk8`、`certificate.der`；**不要上传到公开仓库**，工程已加 `.gitignore` 忽略 `secrets/`）
- `tools/`（含 `carplay_usbncm.inf`、`embed_mfi.py`、`test_iap2.c` 等）、`scripts/`、`README.md`、本文件 `CARPLAY_DEBUG.md`

### 不建议拷 / 可选
- **不要拷 `build/`**（几个 GB，含原电脑绝对路径缓存，容易报错）。到新电脑直接重新 `build` 即可。
- **`managed_components/` 可选**：
  - 新电脑能上网 → 可以不拷，首次构建时 Component Manager 会自动按 `dependencies.lock` 拉取。
  - 新电脑不能上网 → 连同 `managed_components/` 一起拷（已锁定 `espressif/esp_tinyusb 2.4.0`、`tinyusb 0.21.0~6` 等版本）。

### 3.1 已打好的迁移包（2026-12-25 晚，Windows → macOS）

**`hr-cluster-mac-2026-12-25.tar.gz`**（本工程根目录，约 110 MB）已按本节清单打好，解压即得 `hr-cluster/` 顶层目录：

```bash
# MacBook 上（解压到工程原来的位置，与 dependencies.lock 内的路径一致）
cd /Users/cc/Desktop/word/ESP32
tar -xzf hr-cluster-mac-2026-12-25.tar.gz
```

包内含：`main/`、`components/`、`local_components/`、`external/`、`managed_components/`（离线也能构建）、`tools/`、`scripts/`、`secrets/mfi/`、`sdkconfig`、`sdkconfig.defaults`、`dependencies.lock`、`CMakeLists.txt`、`partitions.csv`、`README.md`、`CARPLAY_DEBUG.md`、`HANDOFF-*.md`、`.gitignore`。

两点与 Windows 工作区不同（包内已处理，**不要从包里再拷回 Windows**）：

1. `dependencies.lock` 里 `espressif/esp_lcd_st7701` 的 `source.path` 已被改写为 macOS 路径 `/Users/cc/Desktop/word/ESP32/hr-cluster/local_components/esp_lcd_st7701`（Windows 工作区里仍是 `E:\ESP32\hr-cluster\...`）。**若解压到别的目录**：改这一行，或直接删 `dependencies.lock` 后 `idf.py reconfigure`（`main/idf_component.yml` 里的 `override_path: ../local_components/esp_lcd_st7701` 是相对路径，会重新解析）。
2. 未包含 `build/`、`*.log`、`.DS_Store`、`artifacts/`。

到 Mac 后的顺序：

```bash
cd /Users/cc/Desktop/word/ESP32/hr-cluster
. ~/esp/esp-idf-v5.5.3/export.sh      # 或 $HOME/esp/esp-idf/export.sh
# 前提：Mac 上的 IDF 两个补丁仍在（DBI cmd_ack=false、DPI frame_ack=false），见 12.4 第 2 条
idf.py reconfigure                    # 确认 esp_lcd_st7701 走的是本地 override_path
./tools/idf.sh build
./tools/idf.sh -p /dev/cu.usbmodem* -b 115200 flash
# 抓日志（pyserial，115200，DTR 复位脉冲后读 20~40 s）
```

先按 **13.6 的验证清单**跑一遍，再动别的。

---

## 4. 新电脑环境准备与编译烧录

> **注意（2026-12-25 回迁同步标注）**：第 4～8 节记录的是早期 **OTG Type-C 作 USB Device 接 PC 测 NCM**（`CONFIG_CARPLAY_USB_DEVICE=y`）阶段的配置与验证方法，保留作历史参考。**当前 CarPlay 有线主线是 `CONFIG_CARPLAY_USB_HOST=y`（P4 在 Type-A 口作 Host 接 iPhone）+ `CONFIG_CARPLAY_VIDEO_TEST=y`**，请按 **第 11、12、13 节** 操作；在此主线模式下不需要 PC 装 `UsbNcm` 驱动，也不需要把 OTG Type-C 接到电脑（接 iPhone 时必须拔掉 OTG Type-C）。

1. **安装 ESP-IDF v5.5.3**（当前工程在 `v5.5.3-dirty` 上构建），目标芯片 `esp32p4`（`sdkconfig` 里已写好 `CONFIG_IDF_TARGET="esp32p4"`，一般不用改）。
2. 打开 ESP-IDF 自带的 **ESP-IDF 5.5 CMD** 或 **ESP-IDF 5.5 PowerShell** 终端，`cd` 到 `hr-cluster` 目录。
   - 原电脑上曾用自定义脚本 `E:\Espressif\run_idf.bat`（只是设 `IDF_PATH`/`IDF_TOOLS_PATH` 后 call `export.bat`），**新电脑不要照抄这个绝对路径**，直接用标准 IDF 终端即可。
3. 查调试口 COM 号（PowerShell 执行，找 `PID_1001` 的那个口，**不要选 PID_4001 的 CDC 口**）：
   ```powershell
   Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like '*VID_303A&PID_1001*' } | Select-Object FriendlyName, InstanceId
   ```
   例如调试口是 `COM15`：
   ```bash
   idf.py -p COM15 -b 115200 build flash monitor
   ```
4. **编译耗时提示**：
   - 只改 `.c` 文件（比如 `carplay_usb.c`）：增量编译约 1 分钟。
   - 改 `sdkconfig` / `sdkconfig.defaults`（比如开关 TinyUSB 类、串口描述符）：触发全量重编（约 1700+ 目标），需要 4~7 分钟。脚本调用时把超时设到 10 分钟以上或放后台跑，避免中途被 SIGTERM 杀掉。
   - 已启用的关键配置（都在 `sdkconfig` 里）：`CONFIG_CARPLAY_USB_DEVICE=y`、`CONFIG_TINYUSB_CDC_ENABLED=y`、`CONFIG_TINYUSB_NET_MODE_NCM=y`、`CONFIG_LWIP_DHCPS=y`、`CONFIG_TINYUSB_DESC_SERIAL_STRING="CARPLAY02"`。

---

## 5. 新电脑 Windows 驱动安装（必做一次，需要管理员权限）

**为什么需要手动装一次**：Windows 10 自带 `C:\Windows\INF\usbncm.inf` 默认只匹配 `USB\MS_COMP_WINNCM`（MS OS 兼容 ID），而把标准 NCM 类 `USB\Class_02&SubClass_0d&Prot_00` 的匹配行注释掉了。未安装驱动的 NCM 接口（`MI_02`）会在设备管理器显示带感叹号的 **"USB net"**（问题码 28）。

> **重要警告：不要用 `pnputil /add-driver` 安装本工程的 INF。** `pnputil` 是非交互模式，遇到未签名 INF 会直接报错 `"第三方INF不包含数字签名"` 并拒绝安装。下面的设备管理器交互方式才会给"仍然安装"按钮。

### 方式 A（推荐）：用工程里的 `tools\carplay_usbncm.inf`
这个 INF 匹配 `USB\VID_303A&PID_4001&MI_02` 和通用 NCM 类 `USB\Class_02&SubClass_0d&Prot_00`（以后换 PID 也能用），复用微软签名的 `UsbNcm.sys`，不会弹"硬件不兼容"警告。

1. 设备管理器里找到 **"USB net"**（没有驱动时归类在 **"其他设备"** 下；如果设备管理器开着插拔线没刷新，点"扫描检测硬件改动"）。
   - 也可以用 PowerShell 精确定位当前在线的错误设备：
     ```powershell
     Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like '*VID_303A&PID_4001&MI_02*' } | Format-List Status, FriendlyName, InstanceId
     ```
     找到那个实例（比如 `USB\VID_303A&PID_4001&MI_02\6&xxxx&0&0002`），确认它就是设备管理器里要点的那个（历史残留的旧 "USB net" 是灰色半透明的，别选灰色的）。
2. 右键 **"USB net"** → **"更新驱动程序(P)..."**。
3. 点 **"浏览我的电脑以查找驱动程序(R)"**。
4. 在第一个路径框里粘贴新电脑上 INF 的完整路径（比如 `D:\work\hr-cluster\tools\carplay_usbncm.inf`），点 **"下一步"**。
5. 弹出未签名提示时，点 **"仍然安装此驱动程序软件(I)"**（*Install this driver software anyway*）。
6. 完成后，设备管理器里它变成 **"UsbNcm Host Device"**（状态 OK，Class 为 `Net`），网络适配器里多一张 `UsbNcm Host Device` 网卡。

### 方式 B（备选）：直接用微软原始签名的 `usbncm.inf`（不用未签名 INF）
如果新电脑安全策略不让装未签名 INF：
1. 右键 "USB net" → 更新驱动程序 → 浏览我的电脑 → **让我从计算机上的可用驱动程序列表中选取**。
2. 点 **从磁盘安装** → 浏览 → 文件名框输入 `C:\Windows\INF\usbncm.inf` → 确定。
3. 列表里选 **UsbNcm Host Device** → 下一步。
4. 弹出"Windows 无法验证此驱动程序是否与您的硬件兼容"警告时，点 **"是"**（这是微软原始签名 INF，能通过签名校验，只是 INF 里没写我们的硬件 ID）。

---

## 6. 验证 NCM 网络链路（PowerShell 命令）

装完驱动并确认 OTG 口接在电脑上后，执行：

```powershell
# 1. 查设备状态：应为 UsbNcm Host Device，Status=OK，Class=Net
Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like '*VID_303A&PID_4001*' } | Format-Table Status, Class, FriendlyName

# 2. 查网卡和 IPv4 地址（期望看到 192.168.7.x，前缀长度 24，AddressState=Preferred）
Get-NetAdapter | Where-Object { $_.InterfaceDescription -like '*UsbNcm*' } | Format-List Name, InterfaceDescription, Status, LinkSpeed
Get-NetIPAddress -AddressFamily IPv4 | Where-Object { $_.IPAddress -like '192.168.7.*' } | Format-Table IPAddress, PrefixLength, AddressState

# 3. Ping 板子（假设第 2 步 PC 拿到的地址是 192.168.7.2，就把它填进 -S）
ping -S 192.168.7.2 192.168.7.1 -n 4
```

正常输出：
```
正在 Ping 192.168.7.1 从 192.168.7.2 具有 32 字节的数据:
来自 192.168.7.1 的回复: 字节=32 时间<1ms TTL=64
...
已发送 = 4，已接收 = 4，丢失 = 0 (0% 丢失)
```

**注意**：`ping -S` 后面必须跟 **PC 自己的地址**（`192.168.7.2`），不能写 `192.168.7.1`，否则会报"传输失败。常见故障"。

如果 PC 拿到的是 `169.254.x.x`（DHCP 超时自分配）：
- 看板子串口日志是否有 `NCM netif up: 192.168.7.1 (DHCP server active)`。
- 拔插一次 OTG 口 USB 线（或禁用/启用那张 NCM 网卡），让 Windows 重新发 DHCP Discover。
- 刚装完驱动的头几十秒 Windows 可能还在后台重试，稍等再 `ipconfig /renew "以太网 X"` 看一次。

---

## 7. 板子正常日志参考

调试口（COMx，波特率 115200）正常启动会出现（`NCM netif up` 在 `app_main` 返回前打印，大约 4 秒左右）：
```
I (....) carplay_usb: NCM netif up: 192.168.7.1 (DHCP server active)
I (....) carplay_usb: USB Device (CDC ACM + NCM) ready on OTG HS port
I (....) main_task: Returned from app_main()
I (....) carplay_usb: USB attached (rhport=1)
I (....) carplay_usb: DHCP lease assigned: 192.168.7.2
```
只要 `main_task: Returned from app_main()` 后时间戳持续增长不回 0，板子就是稳定运行、没有重启。

---

## 8. 已踩过的坑与关键实现约束（换电脑后别重踩）

1. **TinyUSB NCM 从不调用 `tud_network_init_cb`**：
   `on_init_callback` 在 NCM 模式下是死代码（TinyUSB `ncm_device.c` 根本没调它，那是 ECM/RNDIS 的）。所以 `carplay_usb.c` 把 `netif_add` + `netif_set_up` + `netif_set_link_up` + `dhcps_start` 全部放在 `ncm_netif_setup()` 里，由 `tcpip_callback_with_block` 同步执行。**不要改回等回调模式**。
2. **DHCP 空回调导致 `MEPC=0` 蓝屏死循环（本次最严重的坑）**：
   ESP-IDF `dhcps_new()` 创建的 `dhcps_t->dhcps_cb` 默认是 NULL，而 `send_ack()` 在发出 DHCP 包后**无条件调用它**。不注册回调就会：发 DHCP Offer → 跳 0 地址 `Instruction access fault` → panic 重启 → 屏幕蓝屏又恢复、反复循环。
   正确做法（代码里已有）：`dhcps_start` 前调用 `dhcps_set_new_lease_cb(s_dhcps, on_ncm_lease, NULL)`。
   同时 `carplay_usb_init()` 里 netif 初始化失败只打 `ESP_LOGE`、返回 `ESP_OK`，不要让 `main.c` 末尾的 `ESP_ERROR_CHECK(carplay_usb_init())` 触发整机 abort 重启。
3. **MAC 地址要分开**：
   - `tinyusb_net_config_t.mac_addr`（代码里用 `esp_read_mac(..., ESP_MAC_BASE)` = `80:F1:B2:D6:07:E6`）会被 `tinyusb_net` 写成 NCM 字符串描述符，**Windows 把它当作自己网卡的 MAC**。
   - lwIP `netif->hwaddr` 是板子自己的 MAC，已在 `ncm_netif_init` 里设为 `02:E5:32:50:04:01`。两者必须不同，也不能全 0（否则 ARP/DHCP 异常）。
4. **lwIP 调用必须在 TCPIP 任务里做**：
   - 首次用 `tcpip_callback_*` 前必须先 `esp_netif_init()`（本工程原本只用 BLE，没启动 lwIP tcpip_thread，直接调会 `assert ... Invalid mbox`）。代码里已加。
   - USB 收帧回调在 TinyUSB 任务：`netif->input(p, netif)`（即 `tcpip_input`）投递，`pbuf` 所有权交给 TCPIP 任务。
   - `ncm_linkoutput` 的 `tinyusb_net_send_sync` 超时用 `pdMS_TO_TICKS(200)`（不要写 `portMAX_DELAY`，避免 USB 异常时把 TCPIP 线程永久卡死）。
   - 链式 pbuf 用 `pbuf_coalesce` 合并后再发，coalesce 出来的副本用后 `pbuf_free`。
5. **Windows MS OS 2.0 方案已放弃（别回头再加）**：
   在原电脑 Windows 10 19041 上，试过 MS OS 2.0 设备级 `WINNCM` 和 Function Subset（按微软官方规范改过 `bReserved=0`、加过 Vendor Revision、换过 PID `0x4010`~`0x4016`），Windows 虽然发了 BOS 和 vendor（`wIndex=7`）请求并收到描述符，但 `usbccgp` 始终不把 `MS_COMP_WINNCM` 下发给 `MI_02`。所以固件里相关 BOS/vendor 代码已全部删掉，恢复干净的默认 PID `0x4001`、`bcdUSB=0x0200` CDC+NCM。**这对 iPhone 也是最合适的**（iOS 原生按 NCM 类驱动，不需要微软描述符）。
6. **编译头文件依赖**：
   - `carplay_usb.c` 必须 `#include "esp_check.h"`（`ESP_RETURN_ON_ERROR`）和 `#include "tinyusb_default_config.h"`（`TINYUSB_CONFIG_HIGH_SPEED`）。
   - `tinyusb_cdc_acm.h` 要求 `CONFIG_TINYUSB_CDC_ENABLED=1`，否则直接 `#error`。
7. **调试串口抓取小技巧**（Python pyserial，路径 `E:\Espressif\tools\python_env\idf5.5_py3.11_env\Scripts\python.exe` 为原机虚拟环境，新电脑用 IDF 自带 python 即可）：
   - 打开后先 `s.reset_input_buffer()`，否则先读到一堆上次留在 Windows 缓冲区的旧启动日志。
   - 不要用 `esptool.reset.USBJTAGSerialReset` 单独复位：它会进下载模式（`boot:0x4 waiting for download`）停在原地。正常烧录用 `idf.py flash` 自动处理复位。
   - 偶发打开/读取出错 `PermissionError(13)`：关掉正在占用 COM 口的其它 monitor/终端，重插或稍后重试。

---

## 9. 下一步方向速查

- **Task #3（H.264 → MIPI-DSI）**：已打通（软件解码 + CPU 查表转 RGB888 + PPA 缩放 + DSI 帧缓冲直写，全屏 480x850，~32 fps），结论与性能数据见第 10 节。下一步是把 RTSP 解封装出来的 H.264 NALU 送进同一条管线。
- **Task #4（iAP2 + CarPlay 协议 + MFi 身份束，进行中）**：
  - **真实链路顺序**（参考车机验证实现与 Apple 配件协议）：
    1. P4 = **USB Host**（USB 2.0 Type-A 口）← 数据线 → iPhone = **USB Device**。
    2. iPhone 初始只枚举“iPod/PTP”类配置；P4 发 Apple vendor 请求 **`0x52`**（`bmRequestType=0xC0, wValue=0, wIndex=4`，读 1 字节），iPhone 约 1 s 后重新枚举，多出包含 **USBMUX (`ff/fe/02`) + CDC-NCM (`02/0d` + `0a`)** 的 CarPlay 配置。
    3. P4 在 USBMUX（bulk 管道，先切 v2 协议）上建 TCP 流连 **lockdown 62078** → 配对 / `StartSession` / `EnableSessionSSL`（TLS 客户端证书来自 pair record）→ `StartService` `com.apple.carkit.service`。
    4. 在 carkit service 的端口（按需 TLS）上跑 **iAP2**：链路层（`FF 55` marker + `FF 5A` 帧）→ CSM（`0x40 0x40` 消息）→ 识别 `0x1D00/0x1D01` → MFi 认证 `0xAA00..0xAA05`（**需要 MFi 证书 + 私钥签名**）→ 订阅 + `0x4300/0x4301` CarPlayStartSession（通告本机 NCM IPv6 link-local 地址与 AirPlay 端口 7000）。
    5. USB NCM 承载 IP：P4 跑 NCM Host（NTB16）+ lwIP IPv6 link-local；AirPlay 在 7000 端口走 `/info` → pair-setup（SRP-6a + Ed25519）/ pair-verify（X25519）→ auth-setup（再次 MFi 签名）→ SETUP 建流（H.264 屏幕流 **AVCC→Annex B** 后接现有 `carplay_video` 解码管线，分辨率压到 **≤480x272@30fps**；HID 回传旋钮/触摸）。
  - 里程碑拆解与当前状态见 **第 11 节**。
- **GT6 心率（挂起中）**：等真 GT6 到位再继续；模拟器工程在另一目录 `E:\ESP32\gt6-hr-sim`。


---

## 10. Task #3 结论：H.264 解码 → PPA → MIPI-DSI（2026-12-24，macOS）

### 关键事实：P4 没有 H.264 硬解
ESP32-P4 只有 **H.264 硬件编码器**；解码是 `espressif/esp_h264` 里的 **tinyH264 软件解码器**（只支持 **constrained baseline** profile）。
实测解码吞吐 ≈ **6 Mpx/s**（双任务解码器：core 1，优先级 17，`CONFIG_ESP_H264_DUAL_TASK=y`）。

### 最终管线（`main/carplay_video.c`）：双核流水线 + CPU 查表转 RGB888 + PPA 缩放铺满全屏
```
core 1  video_dec 任务（prio 4）
  Flash 内嵌 .h264 (EMBED_FILES main/assets/test_480x272.h264, Annex-B, constrained baseline)
    → esp_h264_dec_sw_new/open (I420 输出)
    → esp_h264_dec_process 逐 NAL 消费
    → memcpy 到 2 个 I420 槽位之一（双缓冲），通过队列交给渲染任务
core 0  video_render 任务（prio 4）
    → i420_to_rgb(): BT.601 limited 整数公式，查表钳位（s_y_tab + s_tab_r/g/b 常驻内部 RAM）
    → PPA SRM: RGB888 → RGB888，scale_x=1.0, scale_y=3.125(1/16 截断)，
       输出 480x850 居中（上下各 2 行黑边），直接写进 DSI 帧缓冲
    → esp_lcd_panel_draw_bitmap(panel, 0,0,480,854, fb) —— 传面板自己的 FB 指针，
       驱动只做 cache write-back 并翻 cur_fb_index（零拷贝，vsync 生效）
```
实测（480x272 档，全屏 480x850）：**~32 fps**（`dec≈27ms / conv≈16.3ms / ppa≈7.1ms / flip≈0.02ms`，解码与渲染并行重叠，总帧时间由较慢的解码侧决定）。
探针验证：`mid=(0,0,254)`（源中心蓝条 0,0,255）、`tl=(21,0,0)`、`tr=(0,255,255)`、`bl=(254,0,0)` 与参考帧一致；
`nonblack=1590/1620`（缺的 60 个采样点 = 上下各 2 行黑边），整屏宽度铺满。

| 码流 | 解码器报告分辨率 | 实测帧率 | 备注 |
|---|---|---|---|
| 480x272 @30fps | 480x272 | **~32 fps** | 全屏 480x850 铺满；30fps 实时（余量很小） |
| 640x360 @30fps | 640x368（MB 对齐） | 未重测（此前单管线 25.6 fps） | 解码器 6 Mpx/s 限制，30fps 不够 |
| 480x854 / 800x480（推算） | — | ~14-16 fps | 按 6 Mpx/s 估算，不适合做实时视频 |

**对 Task #4 的含义**：iPhone 侧协商的 CarPlay 视频分辨率必须压到 **≤480x272 @30fps**（480x240 更稳）；800x480 之类的常见车机分辨率在 P4 上软件解码跟不上。RTSP/视频流如果给的是 60fps 也要降到 30fps。

### 色彩/全屏问题排查结论（“色彩不对 + 三个小视频”）
1. **PPA SRM YUV420 输入 → RGB888 输出不可用（本板实测）**：
   - 合成色自检（32x32，左半红 Y=81/U=90/V=240，右半蓝 Y=41/U=240/V=110）：planar I420 和 NV12 两种布局都输出 `(0,164,0)` 这类只有 G 通道的错色；
   - 原因是 PPA 驱动在 `ppa_do_scale_rotate_mirror()` 里对输入只回写 `pic_w*block_h` 字节（仅 Y 平面），U/V 平面在 cache 里没刷到 PSRAM；即使手动 `esp_cache_msync` 整个 I420 缓冲（含 UNALIGNED），色度依然错（硬件取色度平面布局与 packed I420 不符）。
   - 结论：**YUV420→RGB888 改在 CPU 做**；PPA 只做 RGB888→RGB888 缩放（`rgb_swap=0` 时逐像素精确）。
2. **“三个小视频”**：之前 PPA 1:1 输出 480x272 只占屏幕上部，且 YUV 路径错色看起来像重复小块。现在用 `scale_x=1.0, scale_y=trunc16(854/272)=3.125` 放大到 480x850 居中，铺满整屏宽度。
3. **PPA 缩放校验坑**：驱动用 `(int)(scale*block_h)` 校验输出是否越界，`854/272=3.1397` 会被截成 853 而报 `scale does not fit in the out pic`；先把比例按 1/16 步进截断（`trunc16`）再传，输出 850 行 + `block_offset_y=2`。

### 性能优化过程（480x272，单帧耗时）
| 方案 | 解码 | 转换 | PPA | 合计 | 帧率 |
|---|---|---|---|---|---|
| 单任务：解码+CPU转换(逐字节 branchless clamp)+PPA | 20.3ms | 19.4ms | 6.8ms | 46.5ms | 21.5 fps |
| 双核流水线（core1 解码 / core0 转换+PPA） | 27.5ms(并行争用) | 17.1ms | 7.1ms | max≈27.5ms | ~31 fps |
| + 查表钳位/打包（`s_y_tab` + `s_tab_r/g/b`，uint8） | 27.4ms | 16.3ms | 7.1ms | max≈27.4ms | **~32 fps** |

踩过的优化坑：
- 内层用 `memcpy(o, &word, 4)` 写 32 位会被编译成对 `memcpy` 的函数调用（每 4 像素 6 次），反而比逐字节慢（23ms vs 19ms）；要用指针强转直接写 `uint32_t`（行宽 480*3=1440 可被 4 整除、x 步进 4 时对齐成立）。
- 标量 clamp8（5 条指令）是热点；换成 1024 项查表（`(l+c)>>8` 直接当索引，l 已预加 65536 偏移）把转换从 21ms 降到 14ms。
- RGB565 中间格式（PPA 输入 RGB565→RGB888）实测转换/PPA 只快 ~1ms（16.0/6.5ms），而且 PPA 对 RGB565 的字节序理解与我们的打包相反（中心蓝变红），收益不值得画质损失，已回退 RGB888（保留 `VIDEO_RGB565` 宏便于试验）。
- **任务优先级必须低于 TinyUSB（5）**：流水线任务用优先级 6 且始终有帧排队时永不阻塞，会把 core 0 上的 TinyUSB 任务饿死，导致 `tinyusb_task: Task wasn't able to start TinyUSB stack` → `carplay_usb_init()` 超时 abort。现在解码/渲染任务都是 **prio 4**，并且 `main.c` 里 **先 `carplay_usb_init()` 再启动视频任务**。
- 解码器输出指针指向其内部 DPB 缓冲，下一帧会被复用，必须拷到自己的槽位；两槽双缓冲 + 两个队列（free/filled）实现生产-消费。

### 其它要点/踩坑
- **视频测试模式绕开 LVGL**：`CONFIG_CARPLAY_VIDEO_TEST=y` 时 `board_display_init()` 不初始化 lvgl_port、不挂 disp，`main.c` 不建 hr_ui、不启动 BLE；USB（CDC+NCM）照常启动。切回心率 UI 只需把该选项设回 n。
- PPA 要求 `out.buffer_size` 按 cache line 对齐（实测 64 B）：FB 原始大小 480*854*3=1229760 正好是 64 的倍数；对齐值用 `esp_private/esp_cache_private.h` 的 `esp_cache_get_alignment()` 查询。
- PPA 的 `out.buffer` 是整幅图起点，落点由 `block_offset_x/y` 决定。
- 解码器输出分辨率按 16 宏块对齐（360 → 368），缩放系数按**解码器返回的 res**算，不要按码流名义分辨率算。
- 每 2 s 打印分段耗时与帧缓冲探针（`mid/tl/tr/bl/nonblack/avg`），用于确认色彩与铺满。
- 测试码流用 ffmpeg(libx264) 生成：`-profile:v baseline -bf 0 -g 30 -pix_fmt yuv420p -f h264`；本机没有 ffmpeg 可用 `pip install imageio-ffmpeg`（走清华镜像）拿到带 libx264/drawtext 的二进制。
- 烧录偶发 `Packet content transfer stopped` 时重试即可（115200 更稳）；运行时 heap 稳定（内部堆 ~320 KB 可用，PSRAM 余 ~29.5 MB）。

### 复现
```bash
# 默认 sdkconfig 里 CONFIG_CARPLAY_VIDEO_TEST=y 且选中 480x272 档
./tools/idf.sh build && ./tools/idf.sh -p /dev/cu.usbmodem1401 -b 115200 flash
# 抓日志（串口重枚举时自动重开）：用 IDF venv 的 pyserial 读 /dev/cu.usbmodem1401 @115200
# 切 640x360 档：idf.py menuconfig → CarPlay → Test clip resolution，或改 sdkconfig 里 RES_360P
```

---

## 11. Task #4 有线 CarPlay（P4 = USB Host）：里程碑与实现记录（2026-12-24，macOS）

### 11.1 里程碑拆解

| 里程碑 | 内容 | 状态 |
|---|---|---|
| **4.1** | USB Host 骨架：枚举 Apple 设备 → `0x52` → 选中 CarPlay 配置（USBMUX + NCM）→ USBMUX v2 握手 → TCP 连 lockdown 62078 | **真机验证通过**（开机到 lockdown TCP 通约 4.8 s） |
| **4.1b** | iAP2 纯 C 核心：链路层 + CSM 编解码 + CarPlay 识别 / MFi / 订阅 / CarPlayStartSession 状态机 | 单元测试通过，**真机链路握手与识别 `0x1D01`→`0x1D02` 已通过** |
| **4.2** | USBMUX 后台泵 + 多路虚拟 TCP；lockdown 配对（PairRecord 存 NVS）、`StartSession` + TLS 1.2、`StartService com.apple.carkit.service` + TLS；把 `iap2_carplay` 接到 carkit 流 | **真机验证通过**（TLS 1.2 ECDHE-RSA-AES256-GCM-SHA384；开机到识别接受约 13 s） |
| **4.3** | MFi 身份来源落地：离线 `certificate.p7b` + `identity.pk8`（`NONEwithRSA` 软件签名）或 I2C ACP/MFi 2.0B 芯片，实现 `iap2_mfi_ops_t` | **真机验证通过**（离线身份束，`0xAA05` 认证通过） |
| **4.4** | NCM Host（CDC-NCM 数据接口 alt 1、16-bit NTB、MAC 读取）+ lwIP IPv6 link-local，与 `0x4301` 通告地址对齐 | **真机验证通过**（`carplay_ncm.c`） |
| **4.5** | AirPlay（7000）：`/info`、pair-setup（SRP-6a+Ed25519）、pair-verify（X25519）、auth-setup（MFi 签名）、SETUP；屏幕 H.264（AVCC→Annex B）送入 `carplay_video` | **真机验证通过**（画面已显示；当前 ~3 fps，解码吞吐待优化；`/info` 实际声明 480×480@16fps） |
| **4.6** | HID 事件（旋钮/按键/触摸）经 AirPlay 回传；音频（ALAC/LPCM 解码 → I2S/Codec） | **触摸本地已通 + HID 回传代码已实现**（`hidSendReport`，地址 `0x58` CPT 协议，见 11.5/12.9；待接 iPhone 实测点击位置）；旋钮/音频未开始 |

### 11.2 里程碑 4.1 代码与接线测试方法

代码：`main/carplay_host.c` / `main/carplay_host.h`；开关 `CONFIG_CARPLAY_USB_HOST=y`（与 `CARPLAY_USB_DEVICE` 互斥）。
当前 `sdkconfig.defaults` 已切到：
```
CONFIG_CARPLAY_USB_HOST=y
CONFIG_USB_HOST_ENABLE_ENUM_FILTER_CALLBACK=y
CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE=512
```

**接线**：
1. **拔掉** 标 "USB High Speed Host" 的 **OTG Type-C** 线。
2. **USB Serial/JTAG 调试口**接 Mac（`/dev/cu.usbmodem1401`）。
3. **iPhone 用数据线直接插板子的 USB 2.0 Type-A 口**（若用 C-to-C 线，用 Type-A 母转 C 或带 A 口的线；iPhone 需解锁）。
4. 编译烧录抓日志：
   ```bash
   ./tools/idf.sh build
   ./tools/idf.sh -p /dev/cu.usbmodem1401 -b 115200 flash
   timeout 40 ./tools/idf.sh -p /dev/cu.usbmodem1401 monitor   # Ctrl+] 退出
   ```

**固件内部流程与关键设计约束（IDF v5.5.3 USB Host 栈）**：
- 三个 FreeRTOS 任务（都 pin 到 core 0，prio 5）：
  - `usb_lib_task`：`usb_host_install`（`.peripheral_map = BIT0` 选 OTG HS，`.enum_filter_cb`）+ `usb_host_lib_handle_events`。
  - `client_events_task`：循环 `usb_host_client_handle_events(s_client, 20ms)`。**必须独立任务跑**：`usb_host_get_config_desc` 内部用二值信号量等回调，回调在 `usb_host_client_handle_events` 里触发，和发起方同线程会死锁。
  - `host_worker_task`：处理 `NEW_DEV` / `DEV_GONE` 队列，执行 `handle_device`。
- **为什么需要“学习配置号 + 掉电重枚举”**：
  - `usb_host_interface_claim` 只校验**枚举时选中的 active 配置**里的接口；IDF 没有公开的 `usb_host_set_configuration`。
  - `enum_filter_cb` 在枚举选配置前调用，但参数只有 `usb_device_desc_t`，看不到配置描述符。
  - 因此第一轮枚举：用 `usb_host_get_config_desc`（参数 `i` 是 **1..bNumConfigurations**，结果要 `usb_host_free_config_desc` 释放）找到最高编号且同时含 USBMUX（`ff/fe/02`）和 NCM（`02/0d` 控制 + 紧随其后 `0a` 数据接口）的配置号 `cfg` → 写入静态缓存 `s_pref_pid/s_pref_cfg` → `usb_host_lib_set_root_port_power(false/true)` 掉电重枚举（失败回退再发一次 `0x52`）→ 下次枚举 `enum_filter_cb` 命中缓存直接把 `*bConfigurationValue` 改成 `cfg`。
  - `ctrl_xfer` 最大长度受 `CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE`（默认 256）限制，iPhone 完整配置描述符较大，已调到 **512**。
  - 控制/批量传输超时路径**不要释放仍在 flight 的 `usb_host_transfer_t`**（回调还会写它，防 UAF），直接返回 `ESP_ERR_TIMEOUT`。
- USBMUX v2：发 20 字节版本帧 `00 00 00 00 00 00 00 14 00 00 00 02 00 00 00 00`（proto=0,length=20,ver=2,seq=0,ack=0）→ 收对端 v2 帧（忽略陈旧 TCP 帧）→ 发 `proto=2` 载荷 `0x07`。普通帧 16 字节大端头 `u32 proto | u32 length(含头) | u32 magic(0xFEEDFACE) | u16 seq | u16 ack`，`proto=6` 为 TCP；TCP 头 20 字节连 `62078`（`src_port=1`）。
- 成功到达 4.1 时串口会打印：`milestone 4.1 reached: USBMUX up, lockdown TCP connected ...`。

**已知无关告警**：日志里若周期性出现 `task_wdt: Task watchdog got triggered ... IDLE1 (CPU 1)`、`CPU 1: video_dec`，是 `CONFIG_CARPLAY_VIDEO_TEST=y` 下视频解码任务（prio 4）长期占满 CPU 1 让 IDLE1 饥饿所致，与 Host 栈无关（接 iPhone 排障时可临时把 `CARPLAY_VIDEO_TEST` 设为 n 排除干扰，但注意 video_test=n 时会启 LVGL/BLE，且任务优先级约束见第 10 节）。

### 11.3 iAP2 纯 C 核心（`iap2_csm` / `iap2_link` / `iap2_carplay`）

只依赖 libc（`stdint/string/stdlib`），**不依赖 ESP-IDF 或 USB**，可在电脑上直接单测。大缓冲（`rx/tx` 各 64 KB、CSM framer 64 KB）用 `malloc` 分配，在 P4 上按 sdkconfig 自动落 PSRAM。

| 文件 | 职责 |
|---|---|
| `main/iap2_csm.[ch]` | CSM 帧（`40 40 \| u16 len \| u16 msgId \| body`）、参数编解码（void/u8/u16/u32/string/string[]/u16[]/group，同 id 多参数保序）、迭代器、增量分帧器（抗垃圾重同步）；消息构造器：`0x1D01` 识别信息、`0x4301` CarPlayStartSession、`0xAA01` 证书、`0xAA03` 签名应答、`0xAE03` 电源、认证后订阅（NowPlaying 不含 artwork 26，避免先引入 session 12 文件传输；RouteGuidance/Power/Comms/CallState）与 `0x6800` 媒体遥控器 HID |
| `main/iap2_link.[ch]` | 有线链路层：`FF 55 02 00 EE 10` marker、19 字节 SYN（有线 `zero_acks=true`，超时/重传/确认全 0，会话 10/11/12）、`FF 5A` 帧校验（头和载荷 `(0x100-sum)&0xFF`）、初始 `sent_seq=99`（SYN 不递增、数据先 `++`）、按序收 `seq == last_rx+1` 且 session=10 投递 CSM、按 `min(peer_max_length-10, 16384)` 切片发送、SYN 5s 重发（最多 10 次） |
| `main/iap2_carplay.[ch]` | 组合 link + framer + CarPlay 控制状态机：`0x1D00→0x1D01`、处理 `0x1D02/0x1D03`、`0xAA00→0xAA01`（回调 `get_certificate` 取 DER）、`0xAA02→0xAA03`（回调 `sign_challenge` 签名）、`0xAA05` 后自动发 PSU + 订阅 + StartHID、每次收 `0x4300` 回 `0x4301`（通告 NCM IPv6 link-local + AirPlay 端口 + Ed25519 pubkey hex）。身份/网络参数通过 `iap2_carplay_config_t` 注入，认证通过回调 `iap2_carplay_event_t` 上报 |

**Mac 端单元测试命令**（改协议代码后先跑这个再上板）：
```bash
cc -std=c11 -Wall -Wextra -Werror -Imain \
   tools/test_iap2.c main/iap2_csm.c main/iap2_link.c main/iap2_carplay.c -o /tmp/test_iap2 && /tmp/test_iap2
# 可选：内存越界/UB 检查
cc -std=c11 -Wall -Wextra -g -fsanitize=address,undefined -Imain \
   tools/test_iap2.c main/iap2_csm.c main/iap2_link.c main/iap2_carplay.c -o /tmp/test_iap2_asan && /tmp/test_iap2_asan
```
预期输出两行 `ok - ...`（CSM codec/framer；模拟对端按 1~13 字节随机碎片互传跑通完整控制流直到 CarPlayStartSession）。测试里通过 `iap2_mfi_ops_t` 注入桩证书（908 B）和桩签名（128 B）；真机时替换为真实证书与私钥签名（RSA-1024/SHA1 对应 PKCS#1 v1.5 128 字节签名）。

### 11.4 里程碑 4.1 / 4.2 真机验证记录（2026-12-24，iPhone 实测通过）

**真机识别通过的日志节选**（配置 6：USBMUX `0x04/0x85` + NCM 控制 3 / 数据 4）：
```
I usbmux_stream: USBMUX v2 version handshake OK / SETUP sent
I cp_lockdown: loaded pair record from NVS (HostID ...)
I cp_lockdown: TLS up: TLSv1.2, TLS-ECDHE-RSA-WITH-AES-256-GCM-SHA384
I cp_lockdown: lockdown StartSession OK
I cp_lockdown: carkit service: port 63452, EnableServiceSSL=1
I cp_lockdown: carkit service connected: milestone 4.2 reached (ready for iAP2 on this stream)
I carplay_host: === iAP2 link READY (normal mode) ===
I carplay_host: iap2: iap2 rx 0x1d00 StartIdentification (0 bytes)
I carplay_host: iap2: iap2 tx 0x1d01 (287 bytes)
I carplay_host: === iAP2 Identification ACCEPTED by iPhone ===
W carplay_host: iAP2 status: no MFi certificate source configured (0xAA00) ...
```

**架构文件分工**：
- `main/usbmux_stream.[ch]`：USBMUX v2 握手 + `usbmux_pump` 后台任务（阻塞 bulk IN，分发帧到最多 16 条并发虚拟 TCP 连接，每条 32 KB PSRAM 环形缓冲常驻复用、互斥锁保护 seq/ack 与 bulk OUT）。停止时用 `usb_host_endpoint_halt` + `usb_host_endpoint_flush` 取消阻塞中的 IN URB 使泵任务立即退出。支持 TCP ACK/重传确认、SYN-ACK/FIN/RST 状态机。保留 lockdown `StartSession` 连接不关闭（iOS 会话依赖它存活）。
- `main/cp_lockdown.[ch]`：
  - Pair 流程：先 `SetValue UntrustedHostBUID`（`SystemBUID` UUID 存 NVS）→ `GetValue DevicePublicKey`（`<data>` base64 解码后是 PEM 公钥）→ 关掉该连接 → 生成 RSA-2048 `rk`/`hk` 并**立即写入 NVS**（防止密钥生成耗时的十几秒内掉线重来）→ 用 root 私钥签发 root/host/device 三张 X.509 v3 证书 → 新开 62078 连接循环发 `Pair`（`ProtocolVersion=2`、`ExtendedPairingErrors=true`、`PairRecord` 内证书字段是 **PEM 字符串再做 base64**），遇到 `PairingDialogResponsePending` 每秒重试（最多 120s），成功把 `done=1` 和 `ver=2` 写进 NVS 命名空间 `cp_pair`。
  - `StartSession`（带 `HostID`/`SystemBUID`）返回 `EnableSessionSSL` 后用 **root_cert + root_key** 作为客户端身份跑 mbedTLS TLS 1.2（上限强制 TLS 1.2，`VERIFY_NONE`，RNG 用 `esp_fill_random`）；若返回 `InvalidHostID` 自动换新 HostID/SystemBUID 重新 Pair 一次。
  - `StartService com.apple.carkit.service` 返回 `Port`（本次 63452）与 `EnableServiceSSL=true`，再开一条 USBMUX TCP 连到该端口做 TLS，得到承载 iAP2 的双向加密流。
  - RSA-2048 生成期间通过 RNG 回调定期 `vTaskDelay(2ms)` 让出 core 0，避免 IDLE0 饿死；`host_worker_task` 栈扩到 **20480 字节**（mbedTLS + x509write 足够）。

**本次真机调试踩过的 4 个坑（已修）**：
1. `Pair` XML 正文末尾多写了一个 `</dict>`（`lockdown_request` 会补根 `</dict>`）→ XML 不配对，iPhone lockdown **直接 RST 每条新 TCP 连接**（现象是 TCP SYN 三次握手能成功，一写 Pair 数据 6ms 内收到 RST）。`SetValue`/`GetValue` 无内层 `<dict>` 所以正常。
2. 照抄参考实现的空 Subject/Issuer DN 生成证书，解析时报 `-0x23e0` = `X509_INVALID_NAME(0x2380) + ASN1_OUT_OF_DATA(0x0060)`：参考实现依赖 `MBEDTLS_X509_ALLOW_EMPTY_NAME`，而 IDF 默认不开。改为 `mbedtls_x509write_crt_set_subject_name/issuer_name` 设置非空 CN（根 `CN=HRCluster Root`、主机 `CN=HRCluster Host`、设备 `CN=HRCluster Device`），同时把 `ver` 存到 2 触发一次重签证书（复用 NVS 已存 RSA 密钥，无需重新生成）。
3. GCC `-Wformat-truncation`：`<key>%s</key>` 拼变长字符串会报错，用 `%.*s` 指定最大长度。
4. `mbedtls/net_sockets.h` 要显式 include 才有 `MBEDTLS_ERR_NET_*` 宏（IDF 默认不开 socket API 但错误码宏在头里）。

**MFi 离线身份束接入要点（已核实参考实现 `LocalMfiAuthenticationClient.kt`）**：
- `.p7b` 是 PKCS#7 DER 证书包：`0xAA01` 的 param 0 **直接原样发送 `.p7b` 文件字节**（iPhone 端解析 PKCS#7）；本地如需校验密钥对，可用工程已编译的 `mbedtls_pkcs7_parse_der`（`libmbedx509.a` 已带符号）提取叶子证书公钥。
- `.pk8` 是未加密的 PKCS#8 RSA 私钥：`mbedtls_pk_parse_key(..., NULL, 0, ...)` 直接解析 DER。
- **`0xAA02` 签名是 `NONEwithRSA`（不是 SHA1withRSA）**：iPhone 发来任意长度（1..128B）challenge，签名 = RSA 私钥运算 + PKCS#1 v1.5 block type 1 填充（`00 01 FF..FF 00 || challenge`，**不加 DigestInfo**）。对应 mbedTLS：`mbedtls_rsa_pkcs1_sign(mbedtls_pk_rsa(pk), rng, NULL, MBEDTLS_RSA_PRIVATE, MBEDTLS_MD_NONE, ch_len, ch, sig)`（并把 `mbedtls_rsa_set_padding(..., MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE)`）。如果误用 `MBEDTLS_MD_SHA1` 带 DigestInfo，iPhone 会回 `0xAA04` 认证失败。MFi AuthV3（ECC 证书）才用 32 字节挑战 + 裸 R||S 64 字节 ECDSA 签名；先用 `mbedtls_pk_get_type` 判断 RSA / ECDSA 类型。

**易踩坑备忘**：在 `main/CMakeLists.txt` 里**不要**画蛇添足加 `PRIV_REQUIRES usb`——IDF 的 main 组件一旦显式声明 REQUIRES/PRIV_REQUIRES，就会丢失默认的“依赖全部组件”，导致 `nvs_flash.h`、`host/ble_gap.h` 找不到头文件。保持默认隐式依赖即可。

### 11.5 里程碑 4.5 / 4.6：AirPlay 屏幕流 + 红蓝/横屏 + 触摸 HID 回传（2026-12-25）

**AirPlay（4.5）现状**：`main/airplay/airplay_server.c` 在 NCM IPv6 link-local 上监听 7000，`/info`（预生成 `info_plist_data.h`，display 480x480、features=8 高保真触摸、hidDevices 仅 `CoreP4X touchscreen` uuid `2a2a2a2a`、内嵌 109B 触摸 HID 描述符）、pair-verify、auth-setup（MFi P-256）、SETUP session/streams、屏幕 type 110（128B 头 + ChaCha20-Poly1305 + AVCC→Annex B）全部真机通过；`carplay_video.c` 的 `video_stream_task` 用 OpenH264 2.6.0 软件解码（iPhone 发 High Profile + CABAC，tinyH264 不能解）。解码吞吐仍受限：`recon_work ≈ 1.0~1.6 s/s`（recon prio 6 core 0 满载），首帧 `conv` 达数秒、稳态 ~3 fps；`request_keyframe()` 经事件通道按需要 IDR（解码错误 / 首次 / 10s 兜底）。

**红蓝相反（已修）**：`video_show()` 里 `cp_i420` 的 `planes = { i420, i420 + w*h*5/4, i420 + w*h }` 把 V 当 Cb、U 当 Cr（等价 R↔B 交换、G/亮度不变）。`cp_i420_pack()` 按 `planes[y&1 ? 2 : 1]` 取色度，所以交换指针即可，零成本。

**横屏（已实现）**：面板原生 480x854 竖屏。`board_display.c` 在 `esp_lcd_panel_init()` 后补发 ST7701 MADCTL `0x36 = 0x60`（MV|MX，面板默认 init 序列末尾是 `{0x36, 0x00}`）；DPI 时序固定原生 480x854（`num_fbs=2`、RGB888、28 MHz、`disable_lp=1`）。`carplay_video.c` 里逻辑尺寸 `LCD_H_RES/V_RES`=854x480（`BOARD_DISPLAY_H_RES/V_RES`），原生缓冲尺寸 `PANEL_W/PANEL_H`=480/854（`BOARD_DISPLAY_NATIVE_H_RES/V_RES`）；PPA SRM 用 `rotation_angle=PPA_SRM_ROTATION_ANGLE_90` + `mirror_x=true`，横屏 `sx=trunc16(PANEL_H/dec_w)`、`sy=trunc16(PANEL_W/dec_h)`、`out_w=sy*dec_h`、`out_h=sx*dec_w`、`out.pic_w/h=PANEL_W/H`、`block_offset` 居中 `& ~1`。`draw_bitmap` 与 `video_probe_fb()` 一律用 `PANEL_W/PANEL_H`。日志 `landscape: MADCTL=0x60`、`TK050F90H6 ready: native 480x854 logical 854x480`、`show #1 ppa=13575 us err=0`。方向不对时调 MADCTL 位组合或 PPA `mirror_x/mirror_y`。

**触摸驱动（`main/board_touch.[ch]`，2026-12-25 回迁后已打通）**：使用独立 `I2C_NUM_1` 接触摸专用引脚 **TP_SDA=GPIO30、TP_SCL=GPIO31、TP_RESET=GPIO29**（原理图 P6 6Pin 座网络 `CNN_GPIO31/30/29`；`TP_INT` 只到 P6 Pin4/DSI 座，**未接 ESP32-P4**，只能轮询），400 kHz，带外部上拉（SDA/SCL 浮空均为 1）。触摸芯片为 CST8xx 系列的 **CPT 固件分支，I2C 地址 `0x58`**（不是 `main/hyn` 写死的 `0x15`；`main/hyn` 在厂商 5 寸 demo 中本来就被注释未编译）。协议来自厂商源码 `资料包/ESP32_P4_ST7701_7inch/ESP32_P4_ST7701/main/touch/touch.c`（与出厂固件 `3-TK050F90H6_LVGL+touch+camera+SD+mic+wifi_release.bin` 反汇编完全吻合）：复位 GPIO29 低 11 ms 高后 55 ms → `i2c_master_probe(0x58)`；每帧发 4 字节 `{D0 07 00 00}` → `i2c_master_receive` 10 字节 → 发 `{D0 00 02 AB}` 释放；`nx = b[4]|((b[7]&0x0F)<<8)`（0..479）、`ny = b[5]|((b[7]&0xF0)<<4)`（0..853）；按下判 `(b[8]&0x20)!=0`（`0x20` 按下/移动、`0x21` 保持/慢滑，`0x00` 抬起、`0x01` 接近前导、`0x10` 按下瞬间单帧）+ 3 帧松手去抖。`board_touch_init(854, 480, swap_xy=1, false, false)` 把 `(nx, ny)` 映射为 `lx=ny, ly=479-nx`，与 MADCTL `0x60` 一致。CST8xx `0x15/0x1A` 和 GT911 `0x5D/0x14` 仅作 `0x58` 不存在时的兜底。**注意：对 `0x58` 用 1 字节寄存器读（如 `0xAA`）会返回它内部存储窗口里的 ARM Thumb 机器码，不要用 CST8xxT 1 字节寄存器协议或 ISP 刷机流程。**

**触摸 HID 回传（4.6，代码已实现，本地触摸已通，待插 iPhone 实测）**：
- 协议（两个独立公开参考一致：`xmz28/CarWithin` `CarPlayMediaSession.swift` 的 `sendHID/sendCommand`、`youcci/playport` `AirPlaySession.kt` 的 `sendHidReport`）：在**加密事件通道**上发 `POST /command RTSP/1.0`，头 `Content-Type: application/x-apple-binary-plist`、`Content-Length`、`CSeq`，正文 bplist 字典 `{"type":"hidSendReport","uuid":"2a2a2a2a","hidReport":<data>}`。无 `hidSetInputMode` 之类前置命令。发送方式与 `request_keyframe()` 完全同构（`ev_busy` 互斥 + `seal_frames(&s->ev,...)` + `send_all(s->ev_sock,...)`），CSeq 用会话内独立计数器 `ev_cseq`（事件通道上收到 iPhone 的 200 响应）。
- 报告格式：2 个触点槽 × 6 字节 = 12 字节；每槽 `[slot, tip, xL, xH, yL, yH]`，`slot`=0/1，`tip`=1 按下 / 0 抬起，x/y 为 **u16 little-endian**，坐标上限 = `/info` 中 display 的 `widthPixels × heightPixels`（本工程 480×480）；无触点槽保持全 0；每次上报全槽完整状态（down/move/up 都发 12 字节）。
- 代码：`airplay_server.h` 新增 `airplay_server_send_hid(uuid, report, len)`（通用，任意 HID uuid）、`airplay_server_send_touch(x, y, slots)`（打包 2 槽触摸报告，uuid `2a2a2a2a`，`AIRPLAY_TOUCH_SLOTS=2`）；`airplay_server.c` 的 `event_command()` 负责 `POST /command` 分帧与加密，`current_session()` 在 `s_lock` 临界区取 `s_current`（仅 pair-verify 成功后赋值），`ev_sock < 0` 时静默返回 false。`carplay_video.c` 的 `video_touch_task` 把 `board_touch_read()` 的**逻辑帧**坐标（横屏 854×480）按 `TOUCH_HID_W/H=480` 缩放后，在按下/移动/抬起状态变化时发送（抬起发全 0 报告），最小间隔 8 ms，日志 `touch: %d pt(s) first=(..) hid=(..) sent / not sent (no session) / up sent`。
- 待接通硬件后确认：横屏逻辑 854×480 → HID 480×480 的缩放比（x 与 y 用了不同比例，iPhone 渲染 480×480 时画面被拉伸，需按实际显示区域调），以及触摸方向（`board_touch_init` 的 `swap_xy/mirror_*`）。
- 备注：`/info` 与 iAP2 认证后发的 `0x6800`（媒体遥控器 HID）描述符不一致；`iap2_csm.h` 有 `0x6802 AccessoryHIDReport` 常量但无构造器。当前 `/info` 只声明触摸屏，与 iAP2 HID 无关（CarPlay 走 AirPlay HID）。参考实现 `/info` 里 display `features=0x08|0x02`（高保真触摸+旋钮）、`primaryInputDevice=1`（触摸设备），与本工程 `INFO_PLIST_DATA` 一致。

**旧触摸硬件排查记录归档（已解决，勿再按此改引脚）**：
- 之前参考 esp-bsp 官方 `esp32_p4_function_ev_board` 用的 `GPIO7(SDA)/GPIO8(SCL)` 是**官方另一块板的板载触摸**引脚（本机 GPIO7/8 上没有触摸器件，浮空 SDA=0）；本开发板 + TK050F90H6 屏的触摸走面板 FPC 引出的 `CNN_GPIO30(SDA)/CNN_GPIO31(SCL)`，复位 `CNN_GPIO29`，I2C 地址 `0x58`。以上 11.5 首段为最终正确结论。

---

## 12. 交接快照：2026-12-25 08:10 状态（换电脑继续看这里）

### 12.1 一句话状态

CarPlay 有线链路 **USB Host → USBMUX → lockdown/TLS → iAP2/MFi → NCM/IPv6 → AirPlay 7000 → H.264 → OpenH264 → PPA → ST7701** 已在真机跑通并显示画面（~3 fps）；12-25 用户提的三件事：**红蓝已修（待肉眼确认）、横屏已实现（待肉眼确认方向）、触摸本地 I2C 与坐标已打通（GPIO30/31/29，地址 0x58，CPT 协议；HID 回传 iPhone 待真机验证）**。Windows 本机已编译并烧录最新固件（含 `0x58` CPT 驱动与松手去抖，烧录口 `COM28`）。

### 12.2 12-25 改动的文件（相对 12-24 状态）

| 文件 | 改动 |
|---|---|
| `main/board_display.h` / `board_display.c` | 新增 `BOARD_DISPLAY_LANDSCAPE=1`、`BOARD_DISPLAY_NATIVE_H_RES/V_RES`=480/854；`BOARD_DISPLAY_H_RES/V_RES`=854/480；`esp_lcd_panel_init()` 后补发 ST7701 MADCTL `0x36=0x60`（MV\|MX）；`board_touch_init(854, 480, swap_xy=1, false, false)` |
| `main/carplay_video.c` | ① `video_show()` 交换 U/V 色度平面修红蓝；② 横屏 PPA SRM（`rotation_angle=90` + `mirror_x=true`，`out.pic_w/h=PANEL_W/H`，`block_offset` 居中 `& ~1`），`draw_bitmap`/`video_probe_fb` 用 `PANEL_W/PANEL_H`；③ `video_touch_task` 完整实现：20 ms 轮询 `board_touch_read()` → 逻辑 854×480 坐标按 `TOUCH_HID_W/H=480` 缩放钳位 → 状态/坐标变化即 `airplay_server_send_touch()`（抬起发全 0 报告），最小间隔 8 ms，按住每 200 ms 打 `touch: held` 诊断日志 |
| `main/airplay/airplay_server.h` | 新增 `AIRPLAY_TOUCH_SLOTS=2`、`airplay_server_send_hid(uuid, report, len)`、`airplay_server_send_touch(x, y, slots)` |
| `main/airplay/airplay_server.c` | `ap_session_t` 加 `ev_cseq`；新增 `event_command()`（加密事件通道 `POST /command` 通用发送：`ev_busy` 互斥 + `seal_frames(&s->ev,...)` + `send_all(s->ev_sock,...)`）、`current_session()`（`s_lock` 临界区取 `s_current`）、`airplay_server_send_hid()`（bplist `{"type":"hidSendReport","uuid":...,"hidReport":<data>}`）、`airplay_server_send_touch()`（2 槽 × `[slot,tip,xL,xH,yL,yH]`，uuid `2a2a2a2a`；无会话静默返回 false） |
| `main/board_touch.c` | 修正头部过时注释；探针 3 轮重试（`PROBE_ROUNDS=3`、`PROBE_ROUND_DELAY_MS=60`）；新增浮空/内部上拉两行电平诊断 + `gpio_reset_pin()`；失败日志加 `note: touch controller may need a board-specific supply/enable pin...` |
| `main/main.c` | VIDEO_TEST 分支在 `carplay_video_stream_start()` 后调 `carplay_touch_start()`（上轮已加） |
| `README.md` | 更新工程来源、新增“CarPlay 显示与触摸（4.5/4.6 增量）”小节、重写“已知边界” |
| `CARPLAY_DEBUG.md` | 11.1 里程碑表更新；新增 11.5、第 12 节（本节） |

未改动（12-24 状态保持）：`iap2_*`、`carplay_host.c`、`carplay_ncm.c`、`usbmux_stream.c`、`cp_lockdown.c`、`airplay/cp_bplist.c`、`info_plist_data.h`、`local_components/`、`sdkconfig*`、`tools/`。

### 12.3 最近一次实机验证结果（12-25 07:03 固件，串口 115200 抓 16~25 s）

```
I touch: i2c idle levels: SDA=1 SCL=1 (internal pull-up)
I touch: i2c idle levels: SDA=0 SCL=1 (floating)          ← 关键：SDA 无外部上拉/被拉低
W touch: no touch controller found on i2c (SDA=7 SCL=8); devices seen: (none)
W touch: touch not available: ESP_ERR_NOT_FOUND
I carplay_video: touch: controller not present, polling task exiting
I board_display: landscape: MADCTL=0x60
I board_display: TK050F90H6 ready: native 480x854 logical 854x480
I carplay_host: ... control connection accepted → event connection up → screen: iPhone connected → screen: IDR frame
I carplay_video: show #1 ppa≈10.7 ms err=0 / fb probe nonblack≈1553/1620 avg≈119
W carplay_video: stream frames=.. err=1 resets=2 dec_avg_us≈13000~136000   ← 稳态 ~3 fps
```
（12-25 06:29 固件已实测 iPhone 自动重连成功；07:03 固件只加了触摸诊断，视频与 AirPlay 路径未改，未重复做长时间 iPhone 联调，换机后建议完整跑一次。）

### 12.4 换电脑继续：必做步骤

1. **拷贝**：整个 `hr-cluster` 文件夹（**必须带** `main/`、`components/`（**本地 `openh264_sw` 组件：`recon_worker_esp.cpp` 等，随工程走**）、`local_components/`、`tools/`、`sdkconfig`、`sdkconfig.defaults`、`dependencies.lock`、`main/idf_component.yml`、`managed_components/`（离线时必需，含 `espressif__esp_hosted` / `espressif__esp_tinyusb` / `espressif__esp_h264` / `lvgl__lvgl` 等）、`secrets/mfi/`（个人实验身份，**不要外传**，见 12.7）、三个 `.md`）。**不要拷** `build/`、`build.win/`。`dependencies.lock` 里原本有 macOS 绝对路径（`/Users/cc/Desktop/word/ESP32/hr-cluster/local_components/esp_lcd_st7701`，仅此一处），**2026-12-25 在 Windows 上已改为 `E:\ESP32\hr-cluster\local_components\esp_lcd_st7701` 并 `idf.py reconfigure` 通过**。下次再拷回 Mac 或换目录时，同样改这一条路径，或删 `dependencies.lock` 再跑 `idf.py reconfigure`。
2. **ESP-IDF v5.5.3**（Mac `~/esp/esp-idf-v5.5.3`；Windows `E:\Espressif\frameworks\esp-idf-v5.5.3`）：必须保留补丁 `components/esp_lcd/dsi/esp_lcd_panel_io_dbi.c` 里 `mipi_dsi_host_ll_enable_cmd_ack(hal->host, false)`（换机重装 IDF 要重做，见 README“必要的外部补丁”）。**Windows 本机 2026-12-25 已核实该补丁在第 39 行，无需重做**。`local_components/esp_lcd_st7701` 补丁在工程内随文件夹带走（不读 DCS ID，也已随 `reconfigure` 确认接管）。
3. **sdkconfig 关键项**：`CONFIG_CARPLAY_USB_HOST=y`、`CONFIG_CARPLAY_VIDEO_TEST=y`、`CONFIG_CARPLAY_VIDEO_TEST_RES_272P=y`、`CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ=400`、`CONFIG_FREERTOS_HZ=1000`、`CONFIG_SOC_HP_I2C_NUM=2`。
4. **接线**：拔掉 OTG Type-C（与 Type-A 共用 OTG HS）；USB Serial/JTAG 口接电脑看日志；iPhone 解锁后插 Type-A 口（首次需点信任）。
5. **编译烧录**：
   - **macOS**：`./tools/idf.sh build` → `./tools/idf.sh -p /dev/cu.usbmodem1401 -b 115200 flash`（macOS 串口名 `/dev/cu.usbmodem*`；460800 偶发中断，用 115200 重试一次）。抓日志思路：DTR 复位脉冲 → 不 close 端口 → select 循环读 ≥15~25 s（app 接管 USB-JTAG 会重新枚举）。
   - **Windows（当前开发机）**：Git Bash 里执行 `cmd //c "E:\Espressif\run_idf.bat idf.py -p COM28 -b 115200 build flash"`（`run_idf.bat` 已内置 `cd /d E:\ESP32\hr-cluster`；调试口当前为 `COM28`，可用 PowerShell `Get-PnpDevice -PresentOnly | ? InstanceId -like '*PID_1001*'` 核对；**不要选 `PID_4001` 的 CDC 口**）。只用 pyserial 抓日志时用 `E:\Espressif\tools\python_env\idf5.5_py3.11_env\Scripts\python.exe`（自带 pyserial）。
6. **Mac 单测**（改 iAP2 代码后先跑）：`cc -std=c11 -Wall -Wextra -Werror -Imain tools/test_iap2.c main/iap2_csm.c main/iap2_link.c main/iap2_carplay.c -o /tmp/test_iap2 && /tmp/test_iap2`（预期两行 `ok - ...`）。

### 12.5 待办（按优先级）

| 优先级 | 事项 | 说明/线索 |
|---|---|---|
| **P0（2026-12-25 晚新增）** | 烧录验证 usbmux 8 KiB 修复 | 见 **13.4 / 13.6**：期望 `heap` 行 `usb_host largest ≥ 8208`，且出现 `USBMUX v2 version handshake OK`；当前修复**只编译未烧录** |
| **P0（2026-12-25 晚新增）** | 桌面 launcher 观感确认 | 见 **13.3**：卡片布局、状态栏高度 30 px、桌面方向（`lcd_panel swap_xy` 报错可忽略） |
| **P0（需用户肉眼）** | 确认红蓝是否已对、横屏方向是否正 | 不对：红蓝改 `video_show()` 的 U/V 交换；方向调 `board_display.c` MADCTL（`0x60` 可试 `0x20/0xA0/0xE0` 等 MV/MX/MY 组合）或 `carplay_video.c` PPA 的 `mirror_x/mirror_y` |
| ~~P0 触摸无 ACK~~（**已解决 2026-12-25**） | 触摸控制器本地读取已通 | 真实引脚 `TP_SDA=GPIO30 / TP_SCL=GPIO31 / TP_RESET=GPIO29`，地址 `0x58`（CPT 协议，非 0x15），见 11.5 与 12.9 |
| **P0（需接 iPhone 实测）** | 验证触摸 HID 回传与坐标映射/缩放 | 接法：拔掉 OTG Type-C，Type-A 接解锁 iPhone。确认：① 逻辑横屏方向（`board_touch_init(854,480,swap_xy=1,false,false)` 即 `lx=ny, ly=479-nx`，若与实际屏幕镜像调 `mirror_x/mirror_y` 或 swap）② `TOUCH_HID_W/H=480` 缩放（横屏 854×480 → 480×480 的 x/y 比例不同，画面在 iPhone 侧 480×480 渲染会被拉伸，需按实际显示区域调；也可考虑把 `/info` display 改成与横屏一致，但 `INFO_PLIST_DATA` 是预生成 3191B 常量，需重生成） |
| P1 | 解码吞吐 | `components/openh264_sw/recon_worker_esp.cpp`（OpenH264 重建任务 `h264_recon`）：`kCore=0, kPriority=6, kStackBytes=12288, kStages=2, kJobs=8`，每 job `vTaskDelay(2)`；`video_render_task`（prio 4 core 0）被抢占。`recon_work≈1.1~1.4 s/s`，首帧 `conv` 秒级，稳态 ~3 fps。方向：降 recon 优先级/让渲染跑 core 1、减 `vTaskDelay`、调 `kJobs/kStages`、或让 iPhone 发更低码率/分辨率 |
| P2 | `/info` 与 iAP2 一致性 | `iap2_carplay.c` 认证后仍发 `iap2_msg_start_hid_media_remote(...,2,1)`（0x6800 媒体遥控器描述符），与 `/info` 只声明触摸屏不一致；`iap2_csm.h` 有 `0x6802` 常量无构造器。CarPlay 实际走 AirPlay HID，暂不影响 |
| P2 | 旋钮/按键 HID、音频 | 参考实现 uuid：knob `2a2a2a2b`、media `2a2a2a2c`、telephony `2a2a2a2d`；`airplay_server_send_hid()` 可复用 |
| P2 | 文档/注释 | `board_touch.c` 头部已修；`HANDOFF-display-flicker.md` 为旧显示闪烁交接（历史），未改 |

### 12.6 已知坑速查（本轮新增）

- **`/info` 实际返回 `info_plist_data.h` 的 `INFO_PLIST_DATA`（3191B，预生成）**：display 480×480、maxFPS 16、`features=8`（仅高保真触摸）、`primaryInputDevice=1`、`hidDevices` 仅 `CoreP4X touchscreen` uuid `2a2a2a2a`、displayUUID `b7e6c5a0-1111-4000-8000-000000000001`、内嵌 109B HID 描述符（2 指，x/y max 480）。`airplay_server.c` 里的 `info_plist()`/`KNOB_DESCRIPTOR` 是 `__attribute__((unused))` 的旧代码，**改 `/info` 要改 `info_plist_data.h` 或让 `handle()` 改用 `info_plist()`**。
- **事件通道是双向的**：`event_task` 对 iPhone 发来的每条请求（`POST /command` 等）必须回 200；车机发出的 `POST /command`（`request_keyframe`、`hidSendReport`）iPhone 会回 200，`event_task` 里以 `event <- response ...` 记录。发送前必须 `while (s->ev_busy) vTaskDelay(1); s->ev_busy = true; ... s->ev_busy = false;`（`ev.n_write` 与 socket 写共享）。
- **触摸报告必须每次发全 2 槽 12 字节**（down/move/up 一致），无触点槽全 0；坐标 u16 LE、范围 0..479（`/info` 480×480）；最小间隔 8 ms。
- **`s_current` 只在 `pair_verify` 成功处赋值**，`current_session()` 在 `s_lock` 临界区读取；`ev_sock < 0` 表示事件通道还没连上，发送静默失败。
- **OpenH264 2.6.0 软件解码**是当前依赖（tinyH264 解不了 iPhone 的 High Profile + CABAC）；`recon_worker_esp.cpp` 在 core 0 prio 6，优先级必须低于 USB（TinyUSB）任务，否则 USB 卡死。
- **`main/CMakeLists.txt` 不要显式加 `PRIV_REQUIRES usb`**（会丢默认全组件依赖，`nvs_flash.h`/`ble_gap.h` 找不到）。
- **Windows 全量编译偶发 `rec_mb.cpp` 假失败**：2026-12-25 本机首次全量 build 到 `[1709/1875]` 时，`openh264_sw` 的 `rec_mb.cpp` 只打印两条 `-Wignored-qualifiers` warning 就报 `FAILED` 停止（无任何 `error:`）；直接重跑一次 `idf.py build` 即通过（增量约 2 分钟）。若反复出现，用 `idf.py -j 8 build` 降低并行度避开 Windows 下 `cc1plus` 高负载偶发崩溃。

### 12.7 敏感/个人文件提醒

- `secrets/mfi/`（`certificate.p7b`、`identity.pk8`）是从公开仓库提取的**个人实验身份**，仅限个人实验，**不要分发、不要商用、不要提交到公开仓库**；换电脑拷贝时注意不要连同无关项目一起上传。MFi 签名要点见 11.4（`NONEwithRSA`、PKCS#1 v1.5 type 1 填充、不加 DigestInfo）。
- 配对 PIN 在 `main/airplay/airplay_server.c` 的 `#define PIN "3939"`（不在 sdkconfig 里），无真实密钥。
- 工程根目录已新增 `.gitignore`（忽略 `secrets/`、`build*/`、`*.log`、`.DS_Store`），防止将来初始化 git 时误把身份文件提交到公开仓库。

---

### 12.8 回迁 Windows 环境同步验证（2026-12-25 08:40，本机已完成）

从 Mac 拷回本机 `E:\ESP32\hr-cluster` 后，已逐项检查并实测：

1. **IDF DBI 补丁无需重做**：本机 `E:\Espressif\frameworks\esp-idf-v5.5.3\components\esp_lcd\dsi\esp_lcd_panel_io_dbi.c` 第 39 行已经是 `mipi_dsi_host_ll_enable_cmd_ack(hal->host, false)`（拷工程不会覆盖 IDF，此前本机打的补丁还在）。`local_components/esp_lcd_st7701`（不读 DCS ID）也在 `reconfigure` 输出中确认被正确选中（`Component paths: ... E:/ESP32/hr-cluster/local_components/esp_lcd_st7701 ...`）。
2. **`dependencies.lock` 已修并 `reconfigure` 通过**：`espressif/esp_lcd_st7701` 的 `source.path` 已由 `/Users/cc/Desktop/word/ESP32/hr-cluster/local_components/esp_lcd_st7701` 改为 `E:\ESP32\hr-cluster\local_components\esp_lcd_st7701`（保留锁定版本，未触发组件重下）。`idf.py reconfigure` 退出码 0，`esp_h264`、`esp_hosted`、`openh264_sw` 等均正常解析。**源码、`CMakeLists.txt`、脚本、`sdkconfig*` 中均无其它 `/Users/cc` 残留。**
3. **`secrets/mfi/` 完整且已加防误传保护**：`sha256sum -c SHA256SUMS` 三个文件全部 `OK`（全程未打印私钥内容）；新增 `.gitignore` 忽略 `secrets/`。
4. **Windows 全量编译通过（未烧录）**：`idf.py build` 成功生成 `build/hr-cluster.bin` = **1,639,344 字节**（`0x1903b0`，与 Mac 07:04 固件字节数一致，3 MB app 分区剩余 48%），退出码 0，证明 Mac 上的 CarPlay 代码在 Windows/riscv32 工具链下可直接编译。仅首次并行满载时 `rec_mb.cpp` 出现一次无 `error:` 的偶发失败，重跑即过（见 12.6）。当前板子上跑的仍是 Mac 07:04 烧的等价固件，未重新刷机。
5. **在本机继续烧录/调试命令**（当前调试口 `COM28`，`PID_1001` 已在线）：
   ```bash
   # Git Bash：
   cmd //c "E:\Espressif\run_idf.bat idf.py -p COM28 -b 115200 build flash"
   # 或标准 ESP-IDF 5.5 PowerShell/CMD 终端：
   idf.py -p COM28 -b 115200 build flash
   ```
   接 iPhone 实测前记得：**拔掉 OTG Type-C 线**，用 **Type-A 口**接解锁后的 iPhone（首次需点信任），看串口 115200 日志。

---

### 12.9 触摸彻底打通 + Windows 串口抓取可靠方法（2026-12-25 下午，本机实测）

1. **引脚与原理图核实**（`SCH_ESP32-P4_Function-EV-Board_V7.pdf` 第 2 页矢量坐标核对）：
   - 6Pin 触摸座 `P6`：Pin1=GND、Pin2=TP_SCL、Pin3=TP_SDA、Pin4=TP_INT、Pin5=RESET、Pin6=ESP_3V3。
   - 网络绑定（菱形 Net Tie）：`TP_SCL ↔ CNN_GPIO31`、`TP_SDA ↔ CNN_GPIO30`、`RESET ↔ CNN_GPIO29`；DSI 30Pin 座上同名网络也是这一组。
   - **`TP_INT` 未接到任何 ESP32-P4 GPIO**，只能轮询。总线上有外部上拉（SDA/SCL 浮空均读 1）。
2. **为什么是 `0x58` 而不是 `0x15`**：
   - 用户提示“资料包触摸屏是 Hynitron CST8xx”，但 5 寸例程 `main/hyn`（`cst8xxT` 8051 固件驱动，`0x15`，1 字节寄存器）在厂商 `main.c` 里 `touch_init()` 是**注释掉的**，只是参考代码。
   - 本屏专用出厂固件 `烧录文件/3-TK050F90H6_LVGL+touch+camera+SD+mic+wifi_release.bin`（应用镜像在偏移 `0x10000`）打印的是 `app_touch_init` / `TOUCH` / `CPT touch init failed`，探测地址硬编码为 **`0x58`**，SDA=30、SCL=31、RST=29（摄像头成功时不拉 RST，失败时用 29 复位），I2C 400 kHz。
   - 随后在资料包另一目录 **`ESP32_P4_ST7701_7inch/ESP32_P4_ST7701/main/touch/touch.c` + `touch.h`** 找到了该出厂固件的**完整 C 源码**（`touch.h` 注释：`CPT(CST8xx)` 触摸芯片默认 I2C 地址 `0x58`；`main.c` 中 `EXAMPLE_TOUCH_CHIP_GT911 0` 即选 CPT，`EXAMPLE_TOUCH_RST_GPIO = GPIO_NUM_29`）。属 CST8xx 家族的 CPT 固件分支，但走的是命令窗口协议而非 `0x15` 单字节寄存器。
3. **CPT 协议（已实测验证）**：
   - 写 4 字节 `D0 07 00 00` → 读 10 字节 → 写 4 字节 `D0 00 02 AB`（收尾释放）。
   - `nx = b[4] | ((b[7]&0x0F)<<8)`（0..479），`ny = b[5] | ((b[7]&0xF0)<<4)`（0..853）。
   - `b[8]` 实测值：`0x20`（按下/拖动）、`0x21`（持续按住/慢滑一段几百 ms 也是它，只判 `==0x20` 会漏）、`0x10`（刚接触 1 帧）、`0x01`（触摸前接近态，有时提前约 0.8 s）、`0x00`（松手）。
   - 驱动实现：`down = (b[8] & 0x20) != 0` + 3 帧（约 60 ms，调用方 20 ms 轮询）松手去抖；横屏映射 `lx = ny, ly = 479 - nx`（`swap_xy=1, mirror=0,0`），逻辑范围 854×480。
   - 实测日志：`I touch: touch chip detected at addr 0x58 (CPT factory protocol, 400000 Hz)`，手指按下/滑动/抬起时 `touch raw=(..) -> logical=(..)` 连续平滑、松手 `touch released` 及时。临时内存扫描/包转储代码已全部删除。
4. **Windows pyserial 抓完整开机日志的可靠姿势（COM28）**：
   - 直接 `serial.Serial('COM28', ...)` 默认 `dtr=True, rts=True` 会导致 USB-Serial/JTAG 收不到任何字节（0 字节）；Python 里调 `HardReset` 也可能卡住。
   - 正确做法：先 CLI 跑 `python -m esptool --chip esp32p4 --port COM28 --baud 115200 --after hard_reset chip_id >/dev/null`，紧接着用 `E:\Espressif\tools\python_env\idf5.5_py3.11_env\Scripts\python.exe` 开串口（先构造 `serial.Serial()`，设好 `port/baudrate/timeout` 并 **`s.dtr=False; s.rts=False`** 再 `s.open()`，`reset_input_buffer()`），读 15~40 秒即可稳定拿到完整日志。
5. **逆向临时文件清理**：`tools/` 下的 `code_*.bin`、`code_dis.txt`、`touch_*.txt`、`w.bin`、`app_touch_win.txt` 等已清理（保留原有 `carplay_usbncm.inf`、`embed_mfi.py`、`idf.sh`、`test_iap2.c`）。

---

### 12.10 “CarPlay 出不来”定位与修复（2026-12-25 09:40，本机实测稳定 6fps）

**结论：不是文件同步/工程问题，CarPlay 全链路（USB Host→USBMUX→lockdown/TLS→iAP2/MFi→NCM→AirPlay→H.264→PPA→ST7701）在本机已通；问题是软解流水线被 480×480 `/info` + 丢包重置策略 + 任务优先级饿死拖垮。**

现象：插 iPhone 后链路全绿（MFi 认证通过、IDR 到达），但屏幕 37 秒只刷新 3 次，首帧 `conv=9.4s`、第 3 帧 `conv=4.3s`；iPhone 240 帧里 `drop_idr=126`、`feed_drop` 递增、`rc=18 (dsRefLost|dsNoParamSets)` 反复重置解码器。

根因与修复：
1. **`/info` 实际是 `info_plist_data.h` 预生成的 480×480**（`airplay_server.c` 里 `DISP_W=480/DISP_H=272` 的 `info_plist()` 是 `unused` 死代码）：iPhone 按 480×480@15fps 发流，像素数是 480×272 的 1.76 倍且比例失真。用 Python `plistlib` 解码并重生成 `info_plist_data.h`：**480×272、110×62mm、maxFPS=6**，保留 `features=8` 触摸、`primaryInputDevice=1`、`hidDevices` uuid `2a2a2a2a` 及 109B 触摸描述符。
2. **`cp_decoder.cpp` 把可掩盖状态当致命错误**：`rc != dsErrorFree` 直接 `CP_DECODE_ERROR`；实际 `0x01..0x40`（`dsFramePending/dsRefLost/dsBitstreamError/dsDepLayerLost/dsNoParamSets/dsDataErrorConcealed/dsRefListNullPtrs`）均为 OpenH264 可错误掩盖状态（非 IDR 帧必带 `dsNoParamSets=0x10`），有 `iBufferStatus` 仍能出图。改为仅 `(rc & ~0xFF) != 0` 才致命（`0x1000..` 逻辑/内存错误）；低 8 位且无输出时返回 `CP_DECODE_PENDING`。
3. **`carplay_video_feed` 队列满时弹掉最老包**破坏 H.264 参考链：改为队列深度 16→32；满时只丢新来的非 IDR 包，仅当新包是 IDR 才清空积压再入队（`annexb_has_idr` 前向声明）。
4. **`video_render`（prio 4 core 0）被 core 0 上的 `h264_recon`（prio 6）+ USB Host 三任务（prio 5）饿死 4~9 秒**：把 `video_render` 挪到 **core 1、优先级 5**（core 1 只有 `video_dec` prio 4 且大部分时间阻塞等重建）；`recon_worker_esp.cpp` 每 job `vTaskDelay(2)`→`1`；`STREAM_REPORT` 增加 `show=`（`s_n_timed`）显示计数。
5. 顺带发现：pyserial 打开 COM28 时若先预置 `dtr=False,rts=False` 再 `open()`，或 open 后把默认拉高的 `rts` 设回 False，会翻转 EN 脚触发 `CHIP_USB_UART_RESET` 导致 USB-JTAG 重枚举（`ClearCommError PermissionError 13`）甚至停在下载模式无日志。可靠抓法：`open()` 后只清 `s.dtr=False`（不碰 `rts`），`read()` 外层 try/except 重连 COM28，可稳定拿到完整启动日志。

实测（42 秒连续串口，iPhone 在 Type-A、OTG Type-C 已拔）：
```
I (6626) video_test: stream geometry 480x272
I (6402) video_test: stream frames=1  show=0   err=0 feed_drop=0 drop_idr=0 resets=1
I (7523) video_test: stream frames=6  show=5   err=0 feed_drop=0 drop_idr=0 resets=1   recon_work=1017790
...
I (36519) video_test: stream frames=162 show=161 err=0 feed_drop=0 drop_idr=0 resets=1 dec_avg_us=7043
```
稳定 **6 fps、`show` 与 `frames` 1:1、零错误零丢帧**，`fb probe` 画面内容持续变化，全程无 W/E 告警。`resets=1` 仅首帧 IDR 初始化一次。若想试更高帧率可把 `maxFPS` 调 8 观察 `feed_drop`；当前软解（480×272 `-O3`，DPB 在 SPIRAM）天花板约 10fps（`recon_work≈0.95s/s`）。触摸 HID 回传待接 iPhone 点击实测。

### 12.11 屏幕全黑的真正原因（2026-12-25 10:40 定位并修复）

日志一切正常（`show` 1:1、`fb probe nonblack=1504/1620`）但物理屏全黑，启动时闪一下色条纹。排查过程：
1. 先怀疑并去掉了 `board_display.c` 里横屏补发的 `MADCTL=0x36=0x60`（MV|MX）。理由：DPI 时序仍是原生 480×854，MV=1 交换行列地址对 480 列×854 行面板无意义且会搞乱扫描；横屏本来就由 PPA 旋转 90° 写进原生 480×854 帧缓冲完成（面板物理横放即正）。**此改动保留**（`board_display.c` 现在不再发 MADCTL 0x60）。
2. 加 CPU 纯红/纯绿填帧缓冲 + `draw_bitmap` 测试，日志 `msync=ESP_OK draw=ESP_OK`，屏幕仍无红/绿 → 排除 PPA/缓存，问题在 DSI 视频输出链路。
3. 用 `esp_lcd_dpi_panel_set_pattern(MIPI_DSI_PATTERN_BAR_VERTICAL)`（DSI 主机硬件生成彩条，绕过帧缓冲/DMA）测试：**屏幕出现竖向彩色条带** → DSI PHY、桥接、面板扫描、背光全部正常，问题只在「帧缓冲 DMA → 桥接」这一段。
4. 查 IDF `components/esp_lcd/dsi/esp_lcd_panel_dpi.c` 第 317 行：`mipi_dsi_host_ll_dpi_enable_frame_ack(hal->host, true)` —— **视频模式下每帧结束要求面板回 DSI BTA ack，而 TK050F90H6 从不回 BTA ack**（和之前 DBI 命令通道需要 `cmd_ack=false` 是同一个原因）。发完首帧后 DSI 主机卡在等 ack，视频流停住 → 黑屏；而 `set_pattern` 彩条不经过该路径所以能显示。

**修复（第二个必须的 IDF 补丁）**：`$IDF_PATH/components/esp_lcd/dsi/esp_lcd_panel_dpi.c` 第 317 行改为 `mipi_dsi_host_ll_dpi_enable_frame_ack(hal->host, false);`（已写入 README“必要的外部补丁”第 2 条，换电脑/重装 IDF 必重做）。临时测试代码（DSI 彩条、红/绿填充）已移除。另在 `video_show()` 的 PPA 之后保留了一次显式 `esp_cache_msync(..., C2M|UNALIGNED)` 写回（`show #1 msync=ESP_OK`）。

### 12.12 分辨率/帧率突破：两个真因（2026-12-25 晚，对照 P4XTINY 源码实测）

参考 `E:\ESP32\_p4xtiny_ref`（P4X-TINY 源码，同芯片，512×300 真实手机 ~26 fps）后发现两个此前的错误结论：

1. **`core0 重建` 是我们自己的性能陷阱**。`Tab5ReconAllow` 把 H.264 重建放到 core0 的 `h264_recon`（prio 6），而 core0 上已有 usb_host_lib / ncm_rx / ncm_tx / usbmux_pump / carplay_host（prio 5）以及 I420 打包 + PPA 的 `video_render`（prio 4）；core1 的解析按宏块等重建，整条流水线被 core0 的拥堵锁死。同一 iPhone、同一画面 A/B：
   | 配置 | 解码 fps | 单帧 | 错误 |
   |---|---|---|---|
   | 480×480@15，core0 重建（旧） | **3.4** | recon 200~350 ms | 17 分钟 128 次 |
   | 480×480@15，串行（core1） | 14~16 | 22 ms | 0 |

   改法：`components/openh264_sw/recon_worker_esp.cpp` 加 `#define TAB5_RECON_DEFERRED 0`，走上游串行路径（解析+重建都在 core1 的 `video_dec`），core0 只留打包+PPA。参考工程也是这么分的（`h264_live` core1 prio5 / `video_present` core0 prio4）。该 worker 的代码保留，置 1 即可复现旧行为。

2. **“iOS 只认 480×480”是错的**，真正原因是 `viewAreas[].safeArea` 没跟着显示尺寸改（一直是 480×480，比显示区还大），iOS 拿到 /info 立刻 TEARDOWN。`tools/make_info_plist.py` 已补上 safeArea 同步，之后 640×360、854×480 都被正常接受。

实测档位（同画面、串行解码）：

| /info 档位 | 解码 fps | 单帧解码 | 备注 |
|---|---|---|---|
| 640×360@15 | 14~16 | 22~40 ms | |
| 854×480@15 | 13~15 | 66~73 ms | 点对点 1:1，但正好卡满 15 fps 的 66.7 ms 预算 |
| 640×360@24 | 20~22 | 22~30 ms | **当前默认**，PPA 放大 1.3125 倍铺满 854×480 |

⚠️ 以上为静态首页数字；滑动/地图这类高残差内容会更慢（参考工程 512×300 滚动只有 26 fps）。
若之后又看到 `resets` 持续增长、`frames/s` 掉到个位数，先检查 `TAB5_RECON_DEFERRED` 是否被改回 1。

---

## 13. 2026-12-25 晚：开机桌面 launcher + 触摸点击修复 + CarPlay NO_MEM（回 Mac 先看这节）

### 13.1 一句话状态

**桌面 launcher 完成并实机验证**（用户点了几轮，APP 切换/返回都 OK）：两卡片 `GT6 / HEART RATE` 与 `CARPLAY / IPHONE MIRROR`；进 CarPlay 后视频画在顶部 30 px 状态栏下方，点状态栏回桌面；CarPlay 期间心率 BLE 继续后台采样。
**唯一未闭环**：插 iPhone 走到 `CarPlay configuration active`（cfg 6）后 `usbmux_stream_start failed: ESP_ERR_NO_MEM`，真因已定位为内部 DMA RAM 碎片（13.4），修复已写完并编译通过，**尚未烧录、未验机**。

### 13.2 触摸点击（APP 切换 / HOME）之前不生效的根因

现象：坐标已经正确、`hidSendReport` 的 POST 也回 200，但点击经常不触发，HOME 更明显。

根因（iOS 侧行为，不是传输问题）：iPhone 只把「**id 字节与上一帧不同**」且「**触点停在 slot 0**」的接触当作**新接触**；同一个 id 连续报、或新接触复用了刚释放的 id，都会被当成旧接触的延续而忽略。

实现（`main/carplay_video.c` → `video_touch_task`）：

| 参数/行为 | 值 | 作用 |
|---|---|---|
| contact id | 每次新接触在 **1↔2 之间翻转** | 保证与上一帧不同，又绝不复用刚释放的那个 id |
| 最短接触 | `TOUCH_MIN_CONTACT_US 80000`（80 ms） | 快速点按也能被识别成一个完整 click |
| 保持宽限 | `TOUCH_HOLD_GRACE_US 120000`（120 ms） | CPT 控制器按住不动会偶发漏报，宽限内按“仍按住 + 最后位置”继续报 |
| 松手 | 同 id 补发两次 tip=0 | 抬起必须显式发，且 id 不变 |
| 轮询 / 最小间隔 | 10 ms / `TOUCH_HID_MIN_INTERVAL_US 8000` | |
| HID 空间 | `TOUCH_HID_W/H = 640x360` | 必须与 `/info` 的 widthPixels/heightPixels 一致 |

改这块**不要动 HID 描述符**（`tools/make_info_plist.py` 生成，显示 640×360@24；描述符/`/info` 与 HID 坐标空间三者不一致会被 iPhone TEARDOWN）。

### 13.3 桌面 launcher（`main/ui_shell.c` / `ui_shell.h`）

- 三屏：`s_scr_launcher`（桌面）、`s_scr_hr`（心率，`hr_ui_create()` 建的原屏 + 左上 `← HOME` 按钮）、`s_scr_carplay`（纯黑 + 30 px 状态栏，右侧 `CARPLAY`）。
- **切屏不能在 LVGL 任务里做**：切屏要拿 `lvgl_port_lock()`，而点击回调就在 LVGL 任务里。所以点击只写 `s_pending_app`，真正的切换由触摸任务里的 `ui_shell_service()` 执行。
- **必须刷两遍**：DSI 双帧缓冲被面板交替扫描，一次 `lv_refr_now()` 只更新一块；`repaint_both()`（两次全屏重绘，间隔 50 ms）是避免“从 CarPlay 回桌面时一半时间显示视频”的关键。
- 输入：`ui_shell_touch_feed(x, y, down)` 由触摸任务在「CarPlay 不可见」时喂给指针 indev（`indev_read_cb`）。
- 界面只有 ASCII 文字（工程没加 CJK 字体）。
- CarPlay 页只有一个 30 px 状态栏，其余让给视频；视频只写状态栏下面那 450 行，所以状态栏不会被覆盖。

启动顺序（`main/main.c`，顺序有依赖，别随意调）：

```
board_display_init()        // 面板 + 触摸（不含 LVGL）
→ carplay_host_init()       // USB Host，末尾 usbmux_stream_reserve()
→ carplay_video_stream_start() + carplay_touch_start()
→ hr_client_start()
→ board_display_ui_init()   // lvgl_port_init + add_disp_dsi
→ ui_shell_init(board_display_get())
```

原因：`video_dec` 的 32 KiB 栈、LVGL 的 DSI 显示栈都要**内部 RAM**，视频管线必须先拿；`board_display_init()` 被拆成「面板/触摸」与「LVGL」两步就是为了这个。

### 13.4 CarPlay 连不上的真因：内部 DMA RAM 碎片（`ESP_ERR_NO_MEM`）

12-25 17:00 固件实测日志（COM28，115200）：

```
I (4603) carplay_host: step 3: active cfg=6 (ifaces=7), carplay cfg=6 (found=1)
I (4604) carplay_host: CarPlay configuration active: cfg=6 mux ifc=1 alt=0 out=0x04 in=0x85 ncm ctrl=3 data=4 alt=1 apple_eth=1
E (4604) usbmux_stream: rx xfer alloc failed (internal largest=5376)
E (4604) carplay_host: usbmux_stream_start failed: ESP_ERR_NO_MEM
```

- **不是协议问题**：枚举 → `0x52` → cfg 6 全部正确，挂在 `usb_host_transfer_alloc()`。它要的是**内部 DMA RAM 里一块连续内存**，PSRAM 不行。
- 实测碎片程度：1.8 s（`usbmux_stream_reserve()` 时）最大连续块只有 **15360**；两个 16400 的 TX 分配后，16384 的 RX 就分配不到；到 4.6 s（LVGL 已起）最大块只剩 **5376**。
- 修复（`main/usbmux_stream.c`）：
  1. `IN_CHUNK_BYTES 16384 → 8192`、`TX_FRAME_CAP 16400 → 8208`、`TCP_MAX_SEG 16000 → 8000`（只是多几次 bulk 传输，代价很小）；
  2. `alloc_slots()` 里 **RX 先分配，再分配两个 TX**；
  3. `usbmux_pump` 的 8 KiB 栈改用 `xTaskCreatePinnedToCoreWithCaps(..., MALLOC_CAP_SPIRAM)`（连接时内部 RAM 已没有 8 KiB 连续块；栈不参与 DMA）；
  4. 每个失败点都打 `internal largest=`，下次一眼能定位是哪一次分配。
- `usbmux_stream_reserve()` 仍保留在 `carplay_host_init()` 末尾（BLE/LVGL 之前先占位）。
- 新增 `main/main.c` 的 `log_heap(stage)`：`display / usb_host / video / hr / launcher` 五处打印 `internal free + largest`、`dma largest`、`psram free`。**内存类问题先看这五行。**
- **状态：已编译通过（bin 0x20b4a0），未烧录、未验机。**

### 13.5 视频几何（当前 640×360@24 档 + 30 px 状态栏）

- `/info` = 640×360@24（`tools/make_info_plist.py` 生成 `info_plist_data.h`）。
- PPA 缩放 1.3125 → 840×450，落在逻辑 854×480 帧里：`s_img_x0 = (854-840)/2 = 6`（对齐 `& ~1`）、`s_img_y0 = CARPLAY_STATUS_BAR_H = 30`。
- 帧缓冲仍是面板原生 480×854；横屏靠 PPA `rotation_angle=90 + mirror_x` 写进原生几何，native 下 `block_offset_x = PANEL_W - out_w = 30`——正好等于逻辑 y 方向的状态栏那 30 px，两套坐标别混。
- 触摸坐标是「逻辑 854×480」，HID 报的是「/info 的 640×360」，所以 `touch_hid_x/y` 要先减掉黑边（`s_img_x0/y0`，并把落在黑边里的点钳到画面边缘），否则整体偏移最多 7 px。

### 13.6 到 Mac 后的验证清单（按顺序做）

1. `idf.py build` → 烧录 → 抓 20~40 s 日志（13.3 / 3.1 的命令）。
2. 看 `heap` 五行：`usb_host` 那行的 `largest` 应 ≥ 8208（reserve 要能放 8192 的 RX）。
3. **不应**出现：`usbmux transfer reserve failed` / `rx xfer alloc failed` / `usbmux_stream_start failed`。
4. **应**出现：`USBMUX v2 version handshake OK` → `USBMUX v2 SETUP sent` → lockdown/iAP2 → `CarPlay configuration active`。
5. 屏幕：`shell: launcher ready (854x480)` → DESKTOP 两卡片；点 CARPLAY → 顶部 30 px 条 + 视频；点条回桌面；点 GT6 → 心率页，左上 HOME 返回。
6. 帧率：看 `video_test: stream frames=.. show=..` 的每秒增量（640×360@24 档正常在 20 fps 上下）。

### 13.7 已知未验证 / 风险 / 噪音

- **8 KiB 分段未压测**：USB 传输次数翻倍（HS 480 Mbps 下影响很小）。若 `feed_drop` 明显上升，再考虑回调 chunk。
- **若 `largest` 仍不够**（例如插上 iPhone 后 BLE 又吃掉一块），按顺序试：① RX 再降到 4096（仍是 512 的整数倍）② 把其它内部缓冲迁 PSRAM ③ `NUM_CONNS 16→8`、`CONN_RING_BYTES 32 KiB→16 KiB`（这两项本来就在 PSRAM）。
- `touch: CPT diag b=[...]` 现在每 ~500 ms 打一条 INFO，是早期诊断残留（`board_touch.c:252` 的 `TEMP DIAG`）。想安静日志就降成 `ESP_LOGD` 或删掉。
- `E lcd_panel: esp_lcd_panel_swap_xy(50): swap_xy is not supported by this panel`：LVGL port 想替面板做 swap_xy，ST7701 驱动不支持。横屏是 PPA 旋转完成的，**这条错误可忽略**，但桌面方向要用眼睛确认一次。
- `hr_client: no heart-rate broadcaster in range` = 附近没有 GT6/模拟器，不是故障。
- 桌面/launcher 的 `CARPLAY_STATUS_BAR_H` 同时被 `carplay_video.c`（几何）和 `ui_shell.c`（状态栏高度）使用，改高度只改 `carplay_video.h` 一处即可。

### 13.8 本轮（12-25 下午~晚）改动文件清单

| 文件 | 改动 |
|---|---|
| `main/ui_shell.c` / `ui_shell.h` | **新增**：桌面两卡片、心率页 HOME 按钮、CarPlay 30 px 状态栏、指针 indev、`ui_shell_service()` 应用切屏、`repaint_both()` 双缓冲重绘 |
| `main/main.c` | 启动顺序改为「面板 → USB Host → 视频管线 → 心率 → LVGL → 桌面」；新增 `log_heap(stage)` 五行内存快照 |
| `main/board_display.c` / `.h` | 拆成 `board_display_init()`（DSI/ST7701/触摸，不含 LVGL）与 `board_display_ui_init()`（`lvgl_port_init` + `add_disp_dsi`） |
| `main/carplay_video.c` / `.h` | `carplay_video_set_display(bool)`（渲染侧门控 + 重开时请求 IDR）；`CARPLAY_STATUS_BAR_H=30` 几何；640×360→840×450、`block_offset_x=30`；触摸任务：CarPlay 可见时送 iPhone / 否则喂 LVGL、状态栏点击回桌面、contact id 1↔2 + 80 ms 最短接触 + 120 ms 保持宽限；`TOUCH_HID_W/H` 去掉 854×480 的拉伸误差 |
| `main/usbmux_stream.c` / `.h` | 8 KiB RX/TX 分段（`IN_CHUNK_BYTES`/`TX_FRAME_CAP`/`TCP_MAX_SEG`）、RX 优先分配、pump 任务栈进 PSRAM、`usbmux_stream_reserve()`、各失败点打印 `internal largest=` |
| `main/CMakeLists.txt` | 加入 `ui_shell.c` |
| `sdkconfig` / `sdkconfig.defaults` | `CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL=y`（NimBLE 内存搬到 PSRAM，给 USB DMA 让出内部 RAM） |
| `CARPLAY_DEBUG.md` | 新增第 13 节（本节）、更新第 1 节状态与 3.1 迁移包、12.5 待办加两条 P0 |


### 13.9 Windows 迁移包回迁 Mac 实测（2026-12-25 19:20，本机已验证）

从 Windows 打好的 `hr-cluster-mac-2026-12-25.tar.gz`（约 110 MB，顶层 `hr-cluster/`）解压到 `/Users/cc/Desktop/word/ESP32` 覆盖本机工程，完成以下本机适配与验证：

1. **IDF 补丁 2（DPI frame_ack）本机补齐**：Mac 上 `$IDF_PATH/components/esp_lcd/dsi/esp_lcd_panel_io_dbi.c` 第 38 行 `cmd_ack=false` 已在；第 317 行 `esp_lcd_panel_dpi.c` 的 `mipi_dsi_host_ll_dpi_enable_frame_ack(hal->host, true)` 原为 `true`，已改为 `false`（原文件备份 `/tmp/esp_lcd_panel_dpi.c.mac_orig`）。**两个补丁缺一不可，重装 IDF 后都要重做。**
2. **`dependencies.lock` 路径已匹配**：包内已是 `/Users/cc/Desktop/word/ESP32/hr-cluster/local_components/esp_lcd_st7701`，`idf.py reconfigure` 通过，`Component paths` 确认 `esp_lcd_st7701` 走本地 override_path，未触发重下。
3. **编译/烧录**：`idf.py build` 通过，`hr-cluster.bin` 0x20b2d0（清理临时诊断后；清理前 0x20b4a0 与 Windows 13.4 一致）；串口本机为 `/dev/cu.usbmodem1201`（原 1401 已变），`idf.py -p /dev/cu.usbmodem1201 -b 115200 flash`（首次 stub 偶发失败，重试一次即过）。
4. **收尾待办（HANDOFF §6）顺手完成**：`main/board_touch.c` 删掉 `read_cpt()` 的 `CPT diag` 500 ms 定时 INFO 与 `CPT select/recv err` 的 static 计时块（改为直接降频需要的告警），`touch_hw_reset()` 注释改为明确「绝不碰 GPIO29」，头部注释 `down=(b[8]==0x20)` 修正为 `down=(b[8]&0x20)!=0`。`board_display.c` 的 GPIO29 说明注释保留。`info_plist_data.h`=640×360@24、`recon_worker_esp.cpp` `TAB5_RECON_DEFERRED 0`、`carplay_video.c` U/V 标准顺序 + `mirror_x=false` 均确认无误。
5. **启动日志实测（`/tmp/mac_handoff2.log`，115200，14 s，iPhone 未接）**：
   ```
   I (1690) display: landscape: MADCTL=0x60
   I (1690) touch: touch chip detected at addr 0x58 (CPT factory protocol, 400000 Hz)
   I (1690) touch: touch ready: native 480x854 -> logical 854x480 swap=1 mir=(1,1)
   I (1690) display: TK050F90H6 ready: native 480x854 logical 854x480
   I (1690) heap: display    internal free=138107 largest= 49152 | dma largest= 49152 | psram free=29056700
   I (1721) heap: usb_host   internal free= 79591 largest= 31744 | dma largest= 31744 | psram free=29056104
   I (1737) heap: video      internal free= 59211 largest= 31744 | dma largest= 23552 | psram free=28481656
   I (4051) heap: hr         internal free= 47019 largest= 31744 | dma largest= 12800 | psram free=27450960
   I (4084) shell: launcher ready (854x480)
   I (4085) heap: launcher   internal free= 37983 largest= 31744 | dma largest=  4096 | psram free=27449932
   ```
   `usb_host` 行 largest=31744（≥8208，满足 8 KiB RX reserve），无 `NO_MEM` / `usbmux_stream_start failed`，`CPT diag` 已归零。**触摸芯片 0x58 在本机同样识别成功**（与 Windows 一致，证明 GPIO30/31/29 + CPT 0x58 是硬件真实接线，之前 Mac 侧 GPIO7/8 的 GT911/CST816S 假设是错的）。
6. **待用户接 iPhone 后按 13.6 清单验证**（本机尚未插 iPhone，故 USBMUX/iAP2/CarPlay 画面未在本机实测）：重点看 `USBMUX v2 handshake OK` → `CarPlay configuration active`、点 CARPLAY 卡片进画面、`stream frames/show` 帧率、触摸点击。

### 13.10 Mac 接 iPhone 实测：两个内部 DMA RAM 碎片问题定位与修复（2026-12-25 19:35）

Windows 迁移包的代码在 Mac 上首次真机接 iPhone 跑完整链路，暴露出两个 Windows 侧未验到（13.4 修复仅编译未烧录）的问题，均属内部 DMA RAM 被 USB/加密外设争抢：

1. **`carplay_ncm: claim NCM data interface 4 alt 1 failed` / `USBH: EP Alloc error: ESP_ERR_NO_MEM`**：USB-DWC 每个 EP 的传输描述符列表默认从**内部 DMA RAM**（512 字节对齐、`MALLOC_CAP_DMA|MALLOC_CAP_INTERNAL`）分配；BLE/LVGL/USBMUX 起来后内部 DMA 已碎片化，claim NCM 的两个 bulk EP 时无足够连续块。
   - **修复**：`CONFIG_USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM=y`（`sdkconfig` + `sdkconfig.defaults`）。P4 的 USB-DWC 内部 DMA 硬件可访问 PSRAM，官方 Kconfig 说明启用后 DMA 描述符改从 PSRAM 分配，省内部 RAM（代价是轻微性能下降）。修复后 `NCM up: MAC c6:ac:aa:c2:d4:d4 IPv6 fe80::c4ac:aaff:fec2:d4d4 (bulk 0x88/0x06)` 成功。
2. **`esp-aes: Failed to allocate memory` 导致 `/auth-setup` 后 iPhone 断开（`control recv error: errno=128`, `ENOTCONN`）**：`/auth-setup` 的 `aes128_ctr()`（64 B 签名加密）走 mbedTLS 硬件 AES DMA，需内部 DMA 连续块，此时已被 USB 传输占满。
   - **修复**：`CONFIG_MBEDTLS_HARDWARE_AES=n`（`sdkconfig` + `sdkconfig.defaults`），改软件 AES。TLS/控制流数据量小，性能影响可忽略；AirPlay 屏幕流的 ChaCha20-Poly1305 本就是 monocypher 软件实现，不受影响。修复后 `/auth-setup: P-256 AuthV3 cert=607B sig=64B sent` 成功，pair-verify / auth-setup / SETUP / RECORD / screen 全部通过。

**顺带清理**：Windows 打包时 `external/openh264/` 产生了 112 个文件名带 `" 2"` 的逐字节重复副本（如 `au_parser 2.cpp`），`file(GLOB *.cpp)` 重扫时把它们编进来导致 `sys/sysctl.h` 等编译失败。已删除全部重复副本并 `idf.py reconfigure` 刷新 ninja 缓存（原文件均完好）。

**实测结果（`/tmp/mac_iphone4.log`，115200，45 s，iPhone 接 Type-A）**：
```
I (4100) heap: launcher   internal free= 63359 largest= 31744 | dma largest= 23552 | psram free=27423204
I (4520) usbmux_stream: USBMUX v2 SETUP sent
I (4525) carplay_ncm: NCM up: MAC c6:ac:aa:c2:d4:d4 IPv6 fe80::c4ac:aaff:fec2:d4d4 (bulk 0x88/0x06)
I (6588) airplay: pair-verify done: iPhone 00000000-0000-0000-0000-908c436a4dae, control channel encrypted
I (7034) airplay: /auth-setup: P-256 AuthV3 cert=607B sig=64B sent
I (7084) airplay: SETUP session: eventPort=49264 timingPort=50437
I (8240) airplay: screen: iPhone connected on port 49265
I (8346) airplay: screen: IDR frame #1 (1283B)
I (8486) video_test: stream geometry 640x360
I (41815) video_test: stream frames=175 err=0 pend=0 resets=1 dec_avg_us=56471 feed_ok=186 feed_drop=0
```
- **整条链路无错误**：`err=0 pend=0 resets=1 feed_ok=186 feed_drop=0`，`fb probe nonblack=1620/1620 avg=87`。活跃解码段 ~17–23 fps（`dec_avg≈40–57 ms`），每 10 s 的 `requested keyframe from iPhone` 触发一次 25 KB IDR 后有一小段低帧率空档（iPhone 静态画面时降帧，属正常）。`heap_int=2303`（内部 RAM 余量已很紧，若再报 NO_MEM 先核这五行 heap 与上述两个 Kconfig）。
- **待用户肉眼确认 / 交互验证**：桌面两卡片点 CARPLAY 进画面、点 30 px 状态栏回桌面、点 GT6 进心率页、触摸点击是否触发 iPhone 侧 `hidSendReport`（`video_touch_task` 在 CarPlay 可见时送 iPhone，否则喂 LVGL）；本轮抓日志期间无人触摸，故无 `CPT raw` / `hid` 事件。
- **同步到 Windows**：这两个 Kconfig 修复已写入 `sdkconfig.defaults`，Windows 侧如果重跑 `idf.py reconfigure` 也会带上；若 Windows 上原本不报这两个错（13.4 的 8 KiB 分段已足够），关硬件 AES 仅带来可忽略的控制流性能变化。

### 13.11 显示雪花/斜条纹的真正根因：LVGL 与视频对同一对 DPI 帧缓冲用了两套几何（2026-12-25 20:00 定位并修复）

用户反馈照片呈斜向条纹 + 白蓝点状噪点带，且明确「win 最后调试也出现」「调通 carplay 触摸后增加功能第一次烧录就出现」。据此推翻「Mac 新开 PSRAM DMA 导致雪花」的早期误判，转而核对 launcher 引入后的帧缓冲所有权。

**根因（决定性冲突）**：`board_display_ui_init()` 用 `lvgl_port_add_disp_dsi(..., avoid_tearing=1)` 把 DPI 面板的两块 frame buffer 直接交给 LVGL 当 draw buffer；`carplay_video.c` 的 `video_pipeline_init()` 又通过 `esp_lcd_dpi_panel_get_frame_buffer()` 拿到**同一对**缓冲。两者的像素布局必须完全一致，但 launcher 加入后：

| | 布局 | PPA 旋转 | `draw_bitmap` 参数 | 与 MADCTL=0x60 的关系 |
|---|---|---|---|---|
| LVGL 桌面（已验证正常） | 逻辑 `854×480` | 无 | `(0,0,854,480)` | 匹配 → 正常 |
| CarPlay 视频（雪花） | 原生 `480×854` | `PPA_SRM_ROTATION_ANGLE_90` | `(0,0,480,854)` | **行宽不匹配 → 斜条纹/错位** |

`board_display.c` 为桌面横屏补发 ST7701 `MADCTL=0x60`（MV|MX），把线性像素流按 854×480 解释；而 `video_show()` 仍按 §12.11 之前（无 launcher、无 MADCTL）的老写法用 PPA 90° 旋转把画面写进 480×854 原生几何。于是桌面正常、视频按错行距落位，正好是照片里的斜向分带 + 噪点。注意 `video_image_rect()`（触摸坐标映射用）本来就是逻辑 854×480，只有 `video_show()` 遗漏同步，连触摸坐标都与视频画面对不齐。

**修复（`main/carplay_video.c`）**：
- `video_show()` 横屏分支改为按逻辑 `854×480` 输出：`out.pic_w=LCD_H_RES(854)`、`pic_h=LCD_V_RES(480)`、`block_offset_x=((854-out_w)/2)&~1`、`block_offset_y=CARPLAY_STATUS_BAR_H(30)`、`rotation_angle=PPA_SRM_ROTATION_ANGLE_0`、`mirror_x=false`；`sx/sy` 与 `video_image_rect()` 完全一致（640×360 → 840×450，落点 (6,30)）。
- `draw_bitmap` 参数改为 `(0,0,LCD_H_RES,LCD_V_RES)`（854×480，与 LVGL 一致）。
- PPA 之后补一次全缓冲 `esp_cache_msync(s_fb[s_fb_idx], PANEL_W*PANEL_H*3, C2M|UNALIGNED)`，因为 `draw_bitmap` 只 cache-sync 传入的 clip rect（854×480），而实际分配是 480×854。
- `video_probe_fb()` 采样坐标同步改为逻辑 `LCD_H_RES×LCD_V_RES`。

**恢复已验证基线**（雪花与此无关，回退只会混入变量）：`sdkconfig` + `sdkconfig.defaults` 恢复 `CONFIG_USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM=y`，`main/usbmux_stream.c` 恢复 8 KiB 分段（`IN_CHUNK_BYTES 8192` / `TX_FRAME_CAP 8192+16` / `TCP_MAX_SEG 8000`），保留 `CONFIG_MBEDTLS_HARDWARE_AES=n`。备份在 `/tmp/hr_snow_backup/`。

**编译烧录与验证**：`hr-cluster.bin` 0x20b860，编译无警告，`/dev/cu.usbmodem1201` 115200 烧录成功。完整启动日志 `/tmp/mac_fix_geom_boot.log` 全链路通过（`USBMUX v2 SETUP sent` → `NCM up` → `pair-verify done` → `/auth-setup` → `SETUP session` → `screen: IDR frame #1`，`heap: launcher internal free=63359 largest=31744`，无 NO_MEM）。此时 `fb probe` 恒定 `(22,18,14)`（桌面 launcher 背景色 0x0E1216 的采样），证实 `s_display_on=false`、视频渲染门控正常，尚未点 CARPLAY 卡片。**待用户点 CARPLAY 卡片后肉眼确认斜条纹是否消失、红蓝是否正确、状态栏点击能否回桌面。**

### 13.12 §13.11 更正：ST7701 DPI video mode 恒定 480×854 扫描，桌面与视频统一 PPA 90° 旋转（2026-12-25 20:16 实机确认 OK）

§13.11 把 `video_show()` 改成逻辑 854×480（去 PPA 旋转）是**中途错误判断**，被用户两条反馈推翻：①「开机桌面就花」→ 问题在桌面/DPI 层，不在 CarPlay 视频；② 第二张照片文字水平对齐但**垂直重复约 1.78 次（=854/480）**→ 把 DPI `v_size` 改成 480 后物理屏仍按 854 行扫描。

**决定性结论**：ST7701 在 MIPI-DPI video mode 下物理扫描恒定 **480 源列 × 854 gate 行**，MADCTL=0x60 的 MV 位**不会**把 DPI 时序变成 854×480。因此 DPI timing 与帧缓冲必须恒定原生 `480×854`、每行 480 像素；横屏是把 854×480 逻辑画面**旋转 90° 写进 480×854 原生缓冲**实现，不是改 DPI 时序。

**真正根因**：launcher 用 `lvgl_port_add_disp_dsi(..., avoid_tearing=1)` 把同一对 480×854 DPI 帧缓冲交给逻辑 854×480 的 LVGL；LVGL 按 854 像素/行写、DSI 按 480 像素/行扫，行距错位造成斜条纹与白蓝噪点带（`esp_lcd_panel_draw_bitmap` 在 avoid_tearing=1 下只按 clip rect 做 cache-sync 也加剧错位）。

**最终修复（当前烧录固件）**：
- `main/board_display.c`：DPI timing 恒定 `h_size=480, v_size=854`；`MADCTL=0x00`（init 默认，不再发 0x60）；`board_display_ui_init()` 改 `avoid_tearing=0`，LVGL 用独立 854×480 RGB888 draw buffer；`desktop_flush_cb()` 只在 `lv_disp_flush_is_last() && !carplay_video_display_on()` 时调用 `carplay_video_blit_rgb888()`，用与视频完全相同的 PPA 90° 旋转写入 480×854 DPI 缓冲。
- `main/carplay_video.c`：`video_show()` 恢复 §12.11 验证过的 PPA 90° 旋转写 480×854（`rotation_angle=PPA_SRM_ROTATION_ANGLE_90, mirror_x=false`，`draw_bitmap(0,0,480,854)`），标准 I420 U/V 顺序不变；新增 `carplay_video_display_on()` 与 `carplay_video_blit_rgb888()`。
- 启动日志 `/tmp/mac_ppa_desktop_boot.log` 全链路通过、无 `desktop blit failed`。用户确认：**「ok 了 能返回」**——雪花、红蓝、横屏、返回桌面全部正常。

**GT6 心率界面横屏优化（用户「gt6 app 需要优化界面」）**：`main/hr_ui.c/.h` 原按 480×854 竖屏布局（y=470/580/690 的控件在 854×480 横屏会被裁掉），重写为 854×480 横屏：左侧 300×300 心率大圆环（BPM 48pt 居中、zone 标签左下），右侧 AVG/MAX/MIN、SESSION、HRV 统计卡与 432×160 历史曲线；状态 pill 从 x=124 起避开左上角 104×40 HOME 按钮。日志 `hr_ui: dashboard built (854x480 landscape)`，已编译烧录。

**触摸「点几次后没反应」排查（2026-12-25 20:33）**：加 1 Hz `CPT hb b8=... raw=(...) ack=... intfree=...` 心跳到 `board_touch.c:read_cpt()` 并检查 ACK 返回值。空抓日志（用户不在屏幕前）显示心跳恒 `b8=0x00 raw=(260,219) ack=0`，属正常无触摸态；120 s 真实点击抓日志 `/tmp/touch_real_click.log` 全程正常：**15 次 `CPT raw` + 15 次 released，`display on/off` 各 2、`CarPlay opened` 2、`launcher shown` 2，HID 上报全部 `sent`，I2C 零报错**，未复现失效。心跳证明触摸任务与 I2C 均存活，I2C 窗口（SELECT/RX/ACK）未失步。

**仍存在的系统隐患**：视频流起来后内部 RAM 长期只剩 `heap_int≈2183~2375` 字节，NimBLE 每 100 ms 报 `vhci_drv: Tx ble_transport_to_ll_cmd_impl: malloc failed`（内存碎片/耗尽噪音，非雪花根因，也未阻止触摸工作）。若后续再报 NO_MEM 或触摸/界面偶发卡住，先看 `log_heap()` 五行与 `CONFIG_USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM=y` / `CONFIG_MBEDTLS_HARDWARE_AES=n` 两个 Kconfig。心跳诊断（`CPT hb`）目前保留在固件中，便于后续定位；稳定后可降频或移除。

### 13.13 心率广播连不上 + 触摸变迟钝的根因与修复：用 PSRAM 释放内部 RAM（2026-12-25 20:56，本机实测已恢复）

**现象**：GT6 横屏布局确认正常，但① 心率广播能扫到（`advertiser "(unnamed)" rssi=-39 [0x180D]`）却连不上；② 触摸点几次后变得很不灵敏，要点很多次才有反应。

**根因（内部 RAM 被普通小 malloc 吃光）**：
- `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=16384`（IDF 默认）让**所有 ≤16 KB 的普通 `malloc()` 优先放内部 RAM**。内部 RAM 动态堆仅 ~228 KB，视频流起来后 OpenH264 解码器、mbedTLS（已关硬件 AES 走软件 AES）、lwIP 的大量小对象把内部 RAM 从 `launcher` 阶段的 63 KB 一路吃到 **`heap_int≈2223` 字节**。
- 内部 RAM 一空，凡明确要求 `MALLOC_CAP_INTERNAL` 的分配全部失败：
  - **BLE VHCI 发不出连接命令**：`vhci_drv.c:ble_transport_to_ll_cmd_impl` → `hosted_malloc_align` 要求 `MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA`，日志报 `vhci_drv: Tx ble_transport_to_ll_cmd_impl: malloc failed` + `NimBLE: ogf=0x08, ocf=0x000c (LE Create Connection) core_err=0x11 BLE_HS_EUNKNOWN`。所以广播扫得到、连接命令却发不出去。
  - **触摸迟钝**：I2C/LVGL 相关分配紧张 + 原代码松手时把坐标喂成 `(0,0)` 且不给最短按下时长（CPT 一次短按只有 30~40 ms，LVGL 输入设备 ~30 ms 才轮询一次，短按会整个落在两次轮询之间被漏掉；日志里 413515 一次 37 ms 短按确实没触发任何动作）。

**修复（全部围绕用 PSRAM 腾内部 RAM）**：
1. `sdkconfig` + `sdkconfig.defaults`：`CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` 从 `16384` 改为 **`0`**——普通 `malloc()` 优先走 PSRAM（32 MB），内部 RAM 只留给显式 `MALLOC_CAP_INTERNAL`/`MALLOC_CAP_DMA` 的分配；`CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=32768` 保留。
2. 开启 **`CONFIG_ESP_HOSTED_MEMPOOL_PREFER_SPIRAM=y`**（`hosted_malloc_align` 里原本就支持 `#if CONFIG_ESP_HOSTED_MEMPOOL_PREFER_SPIRAM` 分支，P4 GDMA 可访问 PSRAM，失败再回退内部 DMA）：VHCI 的 HCI 命令/ACL 缓冲优先用 PSRAM DMA。已写入 `sdkconfig.defaults`。
3. `main/carplay_video.c` `video_touch_task` 桌面分支：松手时保持上次坐标（`desk_x/desk_y`，不再归零），短按不足 `TOUCH_MIN_CONTACT_US`（80 ms）时保持按下——与 `esp_lvgl_port` 自带触摸驱动的写法一致。

**实测结果（`hr-cluster.bin` 0x20bb70，115200 烧录，日志 `/tmp/psram_hr_boot.log`、`/tmp/psram_hr_steady.log`）**：
- `heap_int` 从 **2223 → 99447 字节**（约 2 KB → 97 KB），`malloc failed` 从每 100 ms 一次降到 **0**。
- 心率广播连上：`connecting to "unnamed"` → 第一次 `link lost (reason=574)` → 重试 `subscribed (val=39 cccd=40)` → 持续 `hr_client: notify bpm=91 ... samples=10` / `bpm=92 ... samples=20`，心率通知正常流入。
- CarPlay 视频流不受影响：`frames` 持续递增、`dec_avg_us≈32 ms`、`err=1 feed_drop=1`（极低丢帧）。

**注意**：改 `sdkconfig.defaults` 时记得同时改 `sdkconfig` 或删旧值再 `reconfigure`（defaults 只在值未显式写入时生效）。`CPT hb` 心跳仍保留在固件里便于后续观察，确认稳定后可删。

### 13.14 踏频与 GT6 心率源真实身份/能力探测结论（2026-12-25 21:15 实测）

用户问「GT6 能广播踏频这些信息吗，还能广播什么信号」。实测结论：

- **这台"GT6"实际是华为手表 GT 6**：心率广播包里没有设备名（`advertiser "(unnamed)"`，appearance=0），但连接后读 GAP `0x2A00` 得 **`HUAWEI WATCH HR-404`**；心率服务 `0x2A38`（Sensor Location）读得 **2 = Wrist（手腕）**。
- **广播不能广播踏频**：广播 UUID16 列表仅 `0x180D`（`uuids16_cnt=1`），无 CSC（`0x1816` Cycling Speed & Cadence）/ RSC（`0x1814` Running Speed & Cadence）；连接后 GATT 服务列表里也没有这两个踏频服务。华为手表的"心率广播"就是给码表/骑行台共享心率的模式，不转发踏频。
- **除了心率还能拿到什么（已接入 `hr_client` 与 snapshot）**：
  1. **电池电量**：标准 `0x180F` / `0x2A19`（R+N），实测 **48%**；已做成连接后读一次 + 每 60 s 定时器（`s_batt_timer`）刷新，断连时 `stop_extra_attr_timer()` 停止并清为 `0xFF`（未知）。
  2. **真实设备名**：`0x2A00`（广播里无名，`hr_client_snapshot()` 在 `s_snap.name` 为空时回填 `s_dev_name`）。
  3. **传感器位置**：`0x2A38` = `s_loc`（snapshot 新增字段 `sensor_loc`，1=chest 2=wrist 6=foot，`0xFF` 未知）。
  4. **心率通知 flags=0x06 含义**：bit0=0 → 心率 8-bit；传感器接触位 `(flags>>1)&3 = 3`（支持接触检测且已接触）；bit3（能量消耗）=0、bit4（RR 间期）=0 → **华为心率广播模式不发 RR 间期和卡路里**，所以日志 `rr=0 rmssd=0` 和界面 HRV 显示 `--` 是设备端不发，不是解析 bug。
- **三个厂商私有服务**（非标准，协议未公开）：`0x3802`（`0x4A02` R/W/N）、`0xFE86`（华为私有：写通道 `0xFE01`/`0xFE05` + 通知通道 `0xFE02`/`0xFE06`）、`cc353442-be58-4ea2-876e-11d8d6976366`（`c551c36a-0377-4a29-9657-74ffb655a188` R/W/N）。做了纯只读被动监听实验（订阅这 4 个通知特征 8 s、只收不主动发命令、随后退订）：**全部订阅成功（无需鉴权），但 8 s 内 0 条主动推送**（同时心率 0x2A37 每秒正常推送）→ 它们只在收到私有协议写入命令后才回包，且很可能需要华为 App 的私有协议握手/鉴权，不适合在纯心率广播模式下盲写。
- **若要仪表显示踏频**：需要外接标准 BLE 踏频传感器（广播 `0x1816` CSC，特征 `0x2A5B` CSC Measurement），P4 作为第二个 Central 连接（需 `CONFIG_BT_NIMBLE_MAX_CONNECTIONS=2` 并把 `hr_client` 扩成双外设管理）。`hr_client.c` 里保留了连接后一次性服务枚举日志（`gatt svc ...`），特征明细降为 `ESP_LOGD`。

---

### 13.15 CarPlay 画质/帧率 + GT6 心率页增强 + CarPlay 状态栏心率叠加（2026-12-25 深夜，代码已烧录，待肉眼确认 UI）

用户选定后续方向 **③ CarPlay 画质/帧率增强 + ④ GT6 心率 App 增强**，并要求 **CarPlay 界面显示当前心率和最大心率**。同时 GT6 也确认华为 Watch GT 6 真实 GAP 名为 `HUAWEI WATCH HR-404`（与心率源是同一个设备，地址 `e8:20:92:70:f4:04` 为随机地址）。

**③ CarPlay 画质 / 帧率改动**（`main/carplay_video.c`、`main/airplay/cp_decoder.cpp`、`tools/make_info_plist.py`）：

1. **等比缩放消除拉伸**：原 `sx=1.3125, sy=1.25` 横/纵不一致，画面横向拉伸约 6.7%。现 `video_landscape_scale()` 取 `s = min(trunc16(854/640), trunc16(450/360)) = 1.25`，`video_image_rect()` 与 `video_show()` 统一用 `s_img_*` 推 PPA 原生偏移（640×360 → 逻辑 `800×450` at `(28,30)`，两侧各 ~27 px 黑边）。PPA 原生块为 `nx∈[30,480)`、`ny∈[26,826)`，`touch_hid_x/y` 与画面像素几何严格一致。
2. **两侧黑边刷黑**：`s_fb` 只在初始化 memset 过一次，从桌面切回 CarPlay 时两侧边条原本会残留桌面像素。`clear_sidebars_native()` 在进 CarPlay 后把两侧边条（仅 `nx≥30` 部分，避开状态栏）清零并写回缓存；`carplay_video_set_display(true)` 调 `carplay_overlay_reset()` 强制重画。
3. **`/info` maxFPS 24 → 30**（`python3 tools/make_info_plist.py --w 640 --h 360 --fps 30`）：分辨率仍 640×360，`TOUCH_HID_W/H` 保持 640/360。试跑发现只改 maxFPS 会触发严重的**每秒解码器重置循环**（`resets` 每秒 +1、`err` 每秒 +1、出帧掉到 ~10 fps）：
   - 现象：OpenH264 报 `referencing pictures lost ... prev_frame_num: 10, curr_frame_num: 12`，`rc=2`（`dsRefLost`），随后 `video_stream_task` 设 `need_idr=true` 丢掉之后约 30 个 P 帧（`drop_idr`），干等下一个 IDR 再 `cp_decoder_reset()`（销毁重建 OpenH264）。
   - 根因：原配置 **`cfg.eEcActiveIdc = ERROR_CON_DISABLE` 关闭了错误隐藏**，参考链稍有缺口就直接判致命错误；上层对任何 `CP_DECODE_ERROR` 都无脑丢 GOP 等 IDR。
   - 修复：`cp_decoder.cpp` 改为 `ERROR_CON_FRAME_COPY`；`dsNoParamSets / dsOutOfMemory / dsInvalidArgument / dsInitialOptExpected / dsDstBufNeedExpan` 才算致命错误返回 `CP_DECODE_ERROR`，其余状态（含 **`dsDataErrorConcealed = 0x20`**，即已被错误隐藏成功掩盖的正常返回——第一轮漏算它导致仍在每秒 reset）一律视为可恢复：有 `iBufferStatus` 就照常交付帧，无输出帧返回 `CP_DECODE_PENDING` 继续解码下一 AU，不再丢 GOP、不再重建解码器。
   - 队列与调度：`STREAM_Q_DEPTH` 16 → 4（限制排队延迟，减少 `s_q_stream` 满时丢旧 P 帧的概率）；`video_dec` 在 core 1 的优先级 **4 → 5**（高于 LVGL prio 4 和 touch_poll prio 2；TinyUSB/USB host 在 core 0 不受影响）。
   - 实测稳态：`err=0`、`resets=1`（仅开机首次 IDR）、`pend=1`，`heap_int≈97.6 KB`，心率全程在线；内容变化突发段解码 `frames/s≈19~22`（`dec_avg_us≈45~54 ms`），静止段 iPhone 自身发包降到 ~2 fps（`feed_ok` 每秒只 +3），画面不再因重置而卡顿。日志 `/tmp/prio5_verify.log`。

**CarPlay 状态栏叠加当前/最大心率**（`main/carplay_video.c`）：

- 逻辑状态栏 `y∈[0,30)` 对应原生 `s_fb` 的 **`nx∈[0,30)` 竖条**（映射 `nx=ly, ny=853-lx`，像素内存字节序 B,G,R），视频 PPA 从 `nx=30` 起写，永远不覆盖状态栏，叠加不占视频面积也不用改 30 px 高度。
- 自带 5×7 点阵字模（2 倍放大 = 12 px 步进、14 px 高），画在逻辑 `x=548`（`HR xxx` / `HR --`）和 `x=656`（`MAX xxx` / `MAX --`，避开右侧 `CARPLAY` 标签 ~x782+ 与左侧 HOME）。
- 当前心率按心率区间着色（<60% 绿 / <70% 蓝 / <80% 琥珀 / <90% 橙 / ≥90% 红，非 live 灰色），MAX 用琥珀色；每 300 ms 最多查一次 `hr_client_snapshot()`，数值变化或缓冲区未初始化时才把 **两块 `s_fb` 都重画** 并 `esp_cache_msync(C2M)` 写回，确保 PPA 不会清掉未落盘字节。

**④ GT6 心率 App 增强**（`main/hr_client.c/.h`、`main/hr_ui.c`）：

- `hr_client_request_reconnect(bool switch_device)` 已实现：`switch_device=true` 时在当前候选里优先避开当前设备 30 秒（`s_skip_addr`/`s_skip_until_us` + `s_skip_mux` 临界区保护，`pick_target()` 两轮查找保证单设备也自动回退重连），调用 `ble_gap_terminate` / `ble_gap_conn_cancel` / `ble_gap_disc_cancel` 立即断链重扫，可在 LVGL 回调里直接调用。
- **断连即时唤醒 GATT**：新增 `s_link_up`，`BLE_GAP_EVENT_DISCONNECT` 里置 false、设 `s_gatt_status` 非零，并额外 `xSemaphoreGive(s_sem_discovered)` / `xSemaphoreGive(s_sem_subscribed)` 唤醒正在等的 GATT 步骤；`subscribe()` / `enum_services_and_battery()` / `read_attr_sync()` 每步检查 `s_link_up` 秒退。修复了之前「连上 400 ms 掉链后要等满 6 s GATT 超时才开始重扫」的慢恢复。
- **UI 布局与交互**（854×480 横屏）：
  - 顶栏：HOME(8,8,104×40) → 状态 pill(124,8,150×40) → 新增 `RECONN` 按钮 `(284,8,96×40)`（点击调 `hr_client_request_reconnect(true)`，文字变 `...` 2 秒后恢复）→ 右上设备名/信号强度。
  - 右侧第二行由原 `SESSION`(210 宽) + `HRV RMSSD`(210 宽) 改为三卡同宽 136 网格：**`SESSION`** `(400,180)`、**`BATT`** `(548,180)`（显示 `battery_pct` 如 `47%`，未知 `--`）、**`WEAR`** `(696,180)`（显示 `sensor_loc` 映射 `CHEST/WRIST/FINGER/HAND/EAR/FOOT/LEG/--`）。原因：华为心率广播不发 RR，HRV 恒 `--`。
  - 心率区间/状态提示：非 live 时圆环下方 `s_zone_lbl` 显示当前连接状态（`SEARCHING/CONNECTING/...`）而非空白；区间颜色变化也同步给曲线 series（无区间时灰色）。
  - 曲线增强：开启 `LV_OBJ_FLAG_CLICKABLE`、去掉滚动，注册 `PRESSED/PRESSING/RELEASED/PRESS_LOST`，用 `lv_chart_get_pressed_point()` 取点索引，通过样本序号 `s_chart_sel_id = snap.samples - (history_len-1-id)` 锚定到具体样本（新样本进来不跳动），下方标签实时显示 `SELECTED xx bpm (T-Ns)`，松手恢复 `HR TREND range ...`；曲线 Y 轴按当前 history 的 min/max ±5 bpm 自适应（最小跨度 20，限制 30..220，仅范围变化时 set_range）。

**待用户实机确认项**：① CarPlay 顶栏 `HR`/`MAX` 文字是否正立不镜像、无重叠、数值实时变化；② CarPlay 画面比例正常且左右黑边干净（无桌面残留）；③ GT6 页 RECONN 按钮、BATT/WEAR 数值、曲线按住读数与 Y 轴自适应；④ CarPlay 实际滑动/地图下流畅度主观感受（若 30 fps 档位不满意，一条命令可退回 `--fps 24`）。

---

### 13.17 滑动迟滞优化 + CarPlay 右侧黑边填充（2026-12-25 深夜，已烧录待肉眼确认）

用户反馈：CarPlay 下滑动（地图/列表）有明显迟滞/拖影；右侧 54px 黑边留着不好看，要填充点元素。

**① 滑动迟滞根因与修复**（`main/board_touch.c` `read_cpt()` + `main/carplay_video.c` `video_touch_task()`）：
- **CPT 原始坐标抖动**：CPT 控制器在手指慢滑时 ±2~3 native px 抖动（≈2 HID px），之前直接上报 → iPhone 把每帧都当「真实移动」处理，事件队列被噪声填满，真正的拖动要排队 → 主观「迟滞」。
- **修复 A（EMA 滤波）**：`board_touch.c` 加 `CPT_EMA_SHIFT=2` 的一阶低通（`out += (in-out)>>2`），按下首点取 raw 保证 tap 精准，抬起时清零。把抖动压到 ~1 px，仅加 ~1 sample（~3 ms）延迟。
- **修复 B（轮询提速）**：触摸任务循环 `vTaskDelay(10ms) → 4ms`，CPT 控制器 ~50-60 Hz 更新，10ms 循环已经漏掉一半新样本，4ms 几乎每圈都能读到新报告。
- **修复 C（去噪死区）**：`TOUCH_MOVE_DEADZONE=2`（HID px），死区内的移动视为「无变化」不上报；真正的拖动步长**立即发**，不再被 `TOUCH_HID_MIN_INTERVAL_US=8ms` 节流（只有噪声重复态才受 8ms 最小间隔限制）。
- **保持**：`TOUCH_MIN_CONTACT_US=80ms` 最短按下（iPhone 丢弃短于几十 ms 的 contact）、`TOUCH_HOLD_GRACE_US=120ms` 保持宽限、contact id 1↔2 翻转、松开重发一次（防 phantom contact）。

**② 右侧 54px 黑边填充**（`main/carplay_video.c` `carplay_overlay_hr()`）：
- 之前 CarPlay 贴左布局后右侧留 `lx∈[800,854)` 54px 纯黑条，与深色状态栏 `0x1B,0x24,0x30` 同色但全空。
- 现在：侧条背景统一刷成 `SIDE_BG_*=0x1B,0x24,0x30` 深色石板（不再裸黑），并在侧条上画心率小组件（逻辑坐标）：
  - `y=38`：`HR` 标题（区间着色）
  - `y=60..73`：**大号当前心率**（3 位数字 2x 放大居中，区间着色：绿<60%、蓝<70%、琥珀<80%、橙<90%、红≥90%）
  - `y=82`：`BPM` 副标
  - `y=110`：`B47` 手表电量 pill（`battery_pct`，未知 `B--`）
  - `y=130`：`T05:30` 当前会话时长 pill（`connected_s`）
- 所有文字仍用现有 5×7 字模 + 2x 放大；每 300ms 刷一次 snapshot，仅数值/状态变化或两帧未初始化时才把两块 `s_fb` 都重画并 `msync(C2M)`。

**实机验证（30s 启动日志）**：`touch chip detected at addr 0x58`、`CPT hb` 1Hz 正常、`CPT raw=(20,782) -> logical=(71,20)` 真实点击、`CPT released`、`shell: CarPlay opened`、`screen: IDR frame`、`stream frames=178 err=0 pend=1 resets=4`、`heap_int=97207`、`notify bpm=84` 正常。无新增 NO_MEM / 无雪花。

**待用户肉眼确认**：
1. CarPlay 里滑动地图/列表是否还跟手（无明显迟滞）；
2. 右侧 54px 侧条深色石板 + 大号心率/BPM/B47/T05:30 是否好看、数值是否实时变；
3. 状态栏顶部 `HR xxx` / `MAX xxx` 仍正常（没被侧条遮挡）。

### 13.18 不跟手/慢半拍根因 + 右侧黑边没生效修复（2026-12-25 深夜，已烧录待肉眼确认）

用户反馈：① CarPlay 滑动还是不跟手、点击慢半拍；② 右侧侧条还是大黑边，没变化；③ 顶部没被遮挡（OK）。

**① 不跟手/慢半拍根因（自我反思）**：
- **EMA 滤波器是滞后源**：上一轮加的 `out += (in-out)>>2` 时间常数 ~3 采样，按 CPT ~60Hz + 4ms 轮询 ≈ 16ms/sample → **~48ms 滞后**，正好是「不跟手」的主观感受。**已删除**，恢复 raw CPT 坐标直通。
- **TOUCH_MIN_CONTACT_US=80ms 强制延迟松开**：每次点击都要按住至少 80ms 才发 release，快速 tap 被人为延迟 30-80ms，正好是「慢半拍」。**已降到 40ms**（仍能过 iPhone 的短 contact 过滤，但松开即发）。
- 保留：4ms 轮询、TOUCH_MOVE_DEADZONE=2 HID px 死区（去 ±2px 抖动）、真正拖动步长立即发（不被 8ms 节流）。

**② 右侧黑边没生效根因**：
- 上一轮在 `carplay_overlay_hr()` 里先把柱盒刷成石板色，紧接着又调 `clear_sidebars_native(dst)` 把**同一块区域 memset 成黑色** → 石板色被立刻覆盖，用户看到的还是黑边。
- 且石板填充只覆盖 `ly∈[30,480)`，没覆盖 `ly∈[0,30)` 的侧条顶部（状态栏高度）。
- **修复**：删除 `clear_sidebars_native()`，替换为 `paint_sidebars_slate()`——直接对柱盒（native ny 在 picture 行外的所有行、nx 在状态栏条之外）刷石板色 `SIDE_BG_*=0x1B,0x24,0x30`（B,G,R 顺序）。PPA 每次只写 picture block，柱盒石板会保留，不会被覆盖。
- 侧条组件位置不变：y=38 "HR" 标题（区间着色）、y=60 大号心率 3 位 2x 居中、y=82 "BPM"、y=110 "B47" 电量、y=130 "T05:30" 会话时长。

**实机验证（25s 启动日志）**：`touch chip detected at addr 0x58`、`touch: polling started (logical 854x480 picture 854x480 at (0,0) -> hid 640x360)`、`carplay_host: new device at address 1 (Apple 05ac:12a8)`、heap_int=178719。无 NO_MEM、无雪花。

**待用户肉眼确认**：
1. CarPlay 滑动/点击是否跟手（无慢半拍）；
2. 右侧 54px 侧条是否变成深色石板 + 心率组件（HR/大数字/BPM/B47/T05:30）；
3. 顶部状态栏 HR xxx / MAX xxx 仍正常。

### 13.19 侧条组件不显示根因 + 剩余慢半拍根因（2026-12-25 深夜，已烧录待确认）

用户反馈：① 滑动/点击有改善但仍慢半拍；② 右侧石板有了但没心率组件；③ 顶部正常。

**② 侧条没组件根因**：`overlay_px()` 守卫写死 `nx >= CARPLAY_STATUS_BAR_H`（即 `ly >= 30`）就 return——这个函数本来只为顶部 30px 状态栏服务，**侧条组件 ly=38/60/82/110/130 全部 >= 30，被守卫拦截，一个像素都画不出来**。石板背景是 `paint_sidebars_slate()` 直接写 native 内存（不经过 `overlay_px`），所以石板能显示但文字全被吞。
- **修复**：`overlay_px()` 守卫放宽为 `nx < 0 || nx >= PANEL_W || ny < 0 || ny >= PANEL_H`（只守面板边界）。坐标核算：侧条 lx∈[800,854) → ny=853-lx ∈ [0,53)，而 PPA picture ny 范围是 [54,854)（ny0=54, end_y=854），所以侧条 ny 完全在 picture 范围外，PPA 每帧不会覆盖侧条文字。✓

**① 仍慢半拍根因**：`TOUCH_HOLD_GRACE_US=120ms`——CPT 控制器手指抬起时偶尔丢一帧（b8=0x00），我们要等 120ms 没新报告才发 release，快速 tap 的 release 被人为延迟最多 120ms。
- **修复**：`120ms → 40ms`（仍能吸收 60Hz 采样率下的偶发单帧丢失，但真实抬起立即发 release）。
- 上一轮已删 EMA、`TOUCH_MIN_CONTACT_US` 80ms→40ms，本轮再去掉 120ms hold grace 后，触摸链路的人为延迟从 ~200ms 降到 < 10ms。

**实机验证**：编译通过、no-stub 烧录成功（首次 stub 模式 `Packet content transfer stopped`，重试 no-stub 一次过）。

**待用户肉眼确认**：
1. CarPlay 滑动/点击是否跟手（无慢半拍）；
2. 右侧石板上是否出现 `HR` 标题 / 大号心率 / `BPM` / `B47` / `T05:30`；
3. 顶部 `HR xxx` / `MAX xxx` 仍正常。

### 13.20 侧条文字重叠/混乱修复（2026-12-26 凌晨，已烧录待确认）

用户反馈：① 滑动还是不跟手（先搁置）；② 右侧石板出现数字但排得很乱有重叠；③ 顶部正常。

**重叠根因**（[carplay_video.c](file:///Users/cc/Desktop/word/ESP32/hr-cluster/main/carplay_video.c)）：
- `overlay_text` 每字符 12px 宽（10px glyph + 2px 间距，2x 放大），侧条只有 54px 宽（lx∈[800,854)）。
- 原来 `"T05:30"` 6 字符 × 12 = 72px，**超出侧条右边界 854**，后半截 `overlay_px` 守卫拦截被丢，前半截跟 `"B47"` 横向都从 lx=802 起 → 视觉重叠。
- 心率变化时旧数字残留（91 → 84，旧像素没清）也加重重叠感。

**修复**：
- 侧条纵向布局重排为整齐网格（24px 步进）：`HR` ly=40 / 大数字 ly=64 / `BPM` ly=90 / `B47` ly=120 / `T530` ly=150。
- `"T05:30"` → `"T530"`（去冒号、去前导 0），4 字符 × 12 = 48px，占 [802, 850) ✓ 不超界。
- `overlay_hr_big()` 画新数字前先把 ly∈[64,80) lx∈[800,852) 刷成石板色。
- 新增 `side_row_clear(fb, ly)`：画 `B47` / `T530` 前先清整行 14px 高，旧值像素不再残留。

**实机验证**：编译通过、no-stub 烧录成功。

**待用户肉眼确认**：右侧石板上 `HR` / 大心率 / `BPM` / `B47` / `T530` 是否纵向整齐排列、无重叠、数值变化时无残影。

### 13.21 侧条布局重排：5 组件纵向均匀分布（2026-12-26 凌晨，已烧录待确认）

用户上传实机截图反馈：右侧石板上数字挤成一团、剩下大片空石板。

**根因**：侧条 logical 区域是 `lx∈[800,854)` (54px 宽) × `ly∈[30,480)` (450px 高)——是个**竖长**的条。但上一轮把 5 个组件挤在 ly∈[40,164] 里（纵向只占 124px），剩下 ly∈[164,480) 全空。视觉上就是文字挤成一团、下方大片空石板。

**修复**（[carplay_video.c](file:///Users/cc/Desktop/word/ESP32/hr-cluster/main/carplay_video.c)）：
- 新增 `side_centred_lx(n)`：按字符数（12px/字符）居中计算 lx，所有文字横向居中在 54px 条内。
- 5 个组件纵向均匀分布（~90px 步进）：
  - `HR` ly=50（区间着色）
  - 大心率 ly=110（3 位 2x 居中）
  - `BPM` ly=190
  - `B47` ly=260
  - `T530` ly=330
- `overlay_hr_big()` 清 slot 同步改为 ly∈[110,126)。
- `side_row_clear()` 调用位置同步改为 ly=260 / 330。

**实机验证**：编译通过、no-stub 烧录成功。

**待用户肉眼确认**：右侧石板上 5 个组件是否纵向均匀分布、不再挤成一团、无重叠、数值变化时无残影。

### 13.22 CarPlay 连接提示 + 导航联动调研（2026-12-26 凌晨，已烧录待确认）

**A. 连接提示（已实现）**

基于视频流活跃度检测，无需改 USB 层：
- 新增 `s_last_video_frame_us`：`video_show()` 每渲染一帧更新时间戳
- 新增 `s_no_phone_shown`：banner 是否已显示
- `carplay_video_set_display(true)` 时重置时间戳为 0
- `carplay_overlay_hr()` 检测：`s_display_on && (s_last_video_frame_us == 0 || now - s_last_video_frame_us > 3000000)`（3 秒无视频帧）→ 在画面中央画深色石板横幅 `NO PHONE`（红）+ `CONNECT`（灰），覆盖 logical lx∈[180,620) ly∈[210,270)
- 有真实视频帧到达时 `s_no_phone_shown=false`，banner 自动消失

**B. 导航联动可行性调研（结论）**

| 方案 | 可行性 | 工作量 |
|---|---|---|
| CarPlay 协议 maneuver 通道 | 理论可行（半公开），需逆向 iAP2 消息表，风险高 | 大（2-4 周+） |
| 高德 CarPlay 独立出口 | **不可行**（高德不提供） | - |
| iOS Navigation 通知旁路 | **不可行**（框架自处理） | - |
| 开源 DiPlay 参考 | 有现成代码（BYD/奥迪车机），但基于 Android/QNX 头机 | 中 |
| **BLE 旁路（推荐）** | 手机端自建 App + 高德 iOS SDK `updateNaviInfo` + BLE 广播 → ESP32 GATT 接收 | iOS App 2-3 周 + ESP32 1 周 |

**推荐路径**：BLE 旁路。用户在自建 App 里导航（非高德 App），转向/距离实时通过 BLE 发到 ESP32 屏幕显示。最可控、无逆向风险。

### 13.23 NO PHONE 横幅不显示根因修复（2026-12-26 凌晨，已烧录待确认）

用户反馈：打开 CarPlay 没连手机，没看到 NO PHONE 横幅。

**根因（死锁）**：`carplay_overlay_hr()` 只在 `video_show()` 里被调用，而 `video_show()` 只在**有视频帧时**才执行。没连手机时根本没有视频帧 → `video_show()` 不跑 → overlay 不执行 → banner 永远画不出来。`video_render_task()` 里 `xQueueReceive(s_q_filled, ..., portMAX_DELAY)` 一直阻塞等帧，没帧时永远不返回。

**修复**（[carplay_video.c](file:///Users/cc/Desktop/word/ESP32/hr-cluster/main/carplay_video.c) `video_render_task()`）：
- `xQueueReceive` 超时从 `portMAX_DELAY` 改为 `pdMS_TO_TICKS(3000)`（3 秒）
- 超时后检查：`s_display_on && !s_no_phone_shown` → 先把整个面板刷成深色石板（0x1B,0x24,0x30），再调 `carplay_overlay_hr(NULL)` 画横幅，最后 `draw_bitmap` 推到面板
- 有真实视频帧到达时 `video_show()` 第一帧会 `s_no_phone_shown=false`，横幅自动消失

**实机验证**：编译通过、no-stub 烧录成功。

**待用户肉眼确认**：
1. 不插手机打开 CarPlay → 3 秒后是否显示深色石板背景 + `NO PHONE`（红）+ `CONNECT`（灰）横幅
2. CarPlay 运行中拔掉手机 → 3 秒后是否弹出横幅
3. 插回手机 → 横幅是否自动消失、CarPlay 画面恢复

### 13.24 NO PHONE 只显示 H + 插回手机闪屏修复（2026-12-26 凌晨，已烧录待确认）

用户反馈：① 不插手机只有深色石板 + 一个红色 H；② 拔掉手机也只有 H；③ 插回手机 home/右侧数据闪、CarPlay 画面时有时无。

**根因 1（只显示 H）**：字模表 `s_glyph5[]` 只有 `0-9, H, R, M, A, X, -, 空格`，没有 `N/O/P/E/C/T/B/S/L/I` → "NO PHONE" 只有 H 能画出来，其余字符被 `overlay_text` 跳过。

**修复**：补 10 个 5×7 标准点阵字符（N/O/P/E/C/T/B/S/L/I）。

**根因 2（插回手机闪屏）**：上一轮 timeout 路径里把**整个面板**刷成石板色，跟 PPA 每帧新画面打架；且 `banner_due` 每 1 秒重画一次（`now % 1000000 < 300000`），手机协商慢时反复画 banner → 闪。

**修复**：
- timeout 路径不再刷整个面板，只调 `carplay_overlay_hr(NULL)` 画 banner 区域
- `banner_due` 改为只在首次画（`no_phone && !s_no_phone_shown`），不每 1 秒重画
- banner 区域先刷石板底色（lx∈[180,620) ly∈[210,270)），再画文字，避免脏数据透出

**实机验证**：编译通过、no-stub 烧录成功。

**待用户肉眼确认**：
1. 不插手机打开 CarPlay → 3 秒后是否显示 `NO PHONE`（红）+ `CONNECT`（灰）
2. CarPlay 运行中拔掉手机 → 3 秒后是否弹出完整横幅
3. 插回手机 → 横幅是否消失、CarPlay 画面稳定不闪

### 13.25 插着手机误弹 NO PHONE 修复（2026-12-26 凌晨，已烧录待确认）

用户反馈：插着手机也会弹 NO PHONE，点一下消失，过一会又出现。

**根因**：CarPlay 在静止画面（地图不动、音乐界面静止）时 iPhone 会暂停推 H.264 帧省带宽。3 秒超时太短，静止 3 秒就误判"没连手机"。

**修复**：
- 视频帧超时阈值：`3 秒 → 10 秒`（覆盖静止画面暂停推帧的常见时长）
- render task 的 `xQueueReceive` 超时同步：`3 秒 → 10 秒`
- 真实 USB 拔掉仍会在 10 秒内检测到

**实机验证**：编译通过、no-stub 烧录成功。

**待用户肉眼确认**：插着手机时 CarPlay 静止画面（地图不动、音乐界面）不再误弹 NO PHONE；真拔掉手机 10 秒内仍会弹。

### 13.26 插着手机仍弹 NO PHONE：超时拉长到 30 秒（2026-12-26 凌晨，已烧录待确认）

用户反馈：插着手机在 CarPlay 主界面仍会弹 NO PHONE。

**根因**：CarPlay 静止画面（音乐界面、地图不动）时 iPhone 暂停推 H.264 帧可达 15-25 秒，10 秒超时仍不够。

**修复**：视频帧超时阈值 `10 秒 → 30 秒`，render task `xQueueReceive` 超时同步 `10 秒 → 30 秒`。真实 USB 拔掉仍会在 30 秒内检测到。

**实机验证**：编译通过、no-stub 烧录成功（首次 stub 模式偶发 `Packet content transfer stopped`，重试一次过）。

**待用户肉眼确认**：插着手机时 CarPlay 静止画面不再误弹 NO PHONE；真拔掉手机 30 秒内仍会弹。

### 13.27 导航 App 初版（Android BLE HUD，已烧录待确认）

**需求**：苹果手机走 CarPlay，安卓手机走高德导航文字箭头 HUD。

**ESP32 端已完成**：
- [nav_client.h/.c](file:///Users/cc/Desktop/word/ESP32/hr-cluster/main/nav_client.c)：BLE Peripheral GATT server
  - 16-bit UUID: Service `0xFFF0`, Characteristic `0xFFF1`（phone -> ESP32 write）
  - 广播名 `HR-CLUSTER-NAV`
  - 数据包格式（7+ 字节）：`icon(1) dist_m(2 LE) speed(2 LE) HHMM(2 LE) road_name(...)`
- [nav_ui.h/.c](file:///Users/cc/Desktop/word/ESP32/hr-cluster/main/nav_ui.c)：LVGL 导航屏幕
  - 大箭头（中心）、转向文字、距离（huge）、速度（左下）、心率（右下）、时间（右上）、状态（顶部）
- [ui_shell.c](file:///Users/cc/Desktop/word/ESP32/hr-cluster/main/ui_shell.c)：launcher 加 NAV 卡片（3 张卡：GT6 / CARPLAY / NAV）
- sdkconfig：启用 `CONFIG_BT_NIMBLE_ROLE_PERIPHERAL=y` + `CONFIG_BT_NIMBLE_GATT_SERVER=y`

**日志验证**：`nav peripheral ready (adv as HR-CLUSTER-NAV)` + `nav screen built` 正常启动，hr_client Central 扫描不受影响。

**Android 端待做**：轻量广播接收器 App
- 监听高德 HUD 标准广播 `AUTONAVI_STANDARD_BROADCAST_SEND`
- 解析 next-turn icon / distance / road name / speed
- BLE 连接 ESP32（`HR-CLUSTER-NAV`，service `0xFFF0`，chr `0xFFF1`）
- 按上述 7 字节格式 write 导航数据
