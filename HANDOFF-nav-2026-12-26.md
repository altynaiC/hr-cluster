# Nav / BikeHud 蓝牙交接（2026-12-26 更新）

> 给下一位 agent 快速接续。工程在 `/Users/cc/Desktop/word/ESP32/hr-cluster`（macOS，ESP-IDF 5.5.3，ESP32-P4 + 5 寸 ST7701 屏 TK050F90H6，854x480 landscape）。
> 硬件/CarPlay 历史见 `CARPLAY_DEBUG.md`、`HANDOFF-2026-12-25-1416.md`。

---

## 0. 一句话现状

- **目标**：Android 手机跑 BikeHud APK，通过 BLE 把导航数据（转向/距离/速度/时间/路名/地图）推到 ESP32 车机屏 NAV 页面，同时显示 GT6 心率。
- **已打通**：手机连接 → MTU 247 → 订阅 0xFFE2 → 收 0x01 导航包（~4 Hz）+ 0x05/0x02/0x06 地图帧 → 回 0x83 ack（含 roads/pois 数）。
- **已修**：
  1. discoverServices 为空（ATT 表空）→ 根因是 GATT 服务注册必须在 NimBLE host 启动前。
  2. **Store access fault 崩溃重启** → 根因是 `MAX_CONNECTIONS=1`，手机(peripheral) + 心率带(central) 同时连接时第二个 conn complete 触发 `ble_hs_conn_alloc()` 返回 NULL（`ble_gap.c:3221` 解引用）。已改 `MAX_CONNECTIONS=2` + `HOST_ALLOW_CONNECT_WITH_SCAN=y` + MSYS 缓冲加大，并去掉 hr_task 里「手机连着就不连心率带」的暂停。
  3. NAV 页面重做：全屏 2D 俯视矢量地图（解析手机 MapVec 数据）+ 左侧转向 HUD 卡片 + 92px 大顶栏（速度/剩余+ETA/时钟/心率，固定列 + 分隔线），中文用自生成 28px 字库 `nav_cjk_28.c`（Noto Sans SC，OFL，2bpp RLE 压缩，需 `CONFIG_LV_USE_FONT_COMPRESSED=y`）。
- **待验证**：手机实际推地图帧后 NAV 页地图显示效果（本轮抓的日志里用户还没开手机 App），以及长时间双连接稳定性。

---

## 1. 环境（macOS）

- 串口：`/dev/cu.usbmodem101` @460800（旧文档的 1201 已废弃）。烧录后端口会短暂 busy，等 2~3 s。
- Python env：
  ```bash
  export IDF_PYTHON_ENV_PATH="$HOME/.espressif/python_env/idf5.5_py3.13_env"
  export IDF_PATH="$HOME/esp/esp-idf-v5.5.3"
  source "$IDF_PATH/export.sh"
  ```
- 构建：`cd /Users/cc/Desktop/word/ESP32/hr-cluster && idf.py build`
- 烧录（stub 常失败，用 no-stub）：
  ```bash
  cd build && "$HOME/.espressif/python_env/idf5.5_py3.13_env/bin/python" -m esptool \
    --chip esp32p4 --port /dev/cu.usbmodem101 --baud 460800 \
    --no-stub --before default_reset --after hard_reset write_flash @flash_args
  ```
- 只读抓日志（不复位设备）：`python3 /tmp/cap_readonly.py /dev/cu.usbmodem101 <out.log> <秒数>`
  （`/tmp/cap_readonly.py` 是临时脚本，若丢失可用 `esp_idf_monitor` 替代，但 monitor 会复位设备）
- addr2line：
  ```bash
  RISCV="$HOME/.espressif/tools/riscv32-esp-elf/esp-14.2.0_20251107/riscv32-esp-elf/bin/riscv32-esp-elf-addr2line"
  "$RISCV" -e build/hr-cluster.elf -f -C 0x<addr>
  ```

---

## 2. BLE 对接状态

### ESP32 当 Peripheral（BikeHud 码表角色）
- `main/nav_client.c/.h`：广播名 **BikeHud**；Service 0xFFE0；RX 0xFFE1（WRITE+WRITE_NO_RSP）；TX 0xFFE2（NOTIFY+READ）。
- **注册顺序（关键）**：`hr_client_start()` 里 `nimble_port_init()` → `ble_hs_cfg` → **`nav_client_register_gatt()`**（`ble_svc_gap_init()` + `ble_svc_gatt_init()` + `ble_gatts_count_cfg()` + `ble_gatts_add_svcs()`）→ `nimble_port_freertos_init()`。NimBLE 只在 host 启动的 `ble_gatts_start()` 建一次 ATT 表，之后加的服务永远不可见。
- `nav_client_host_synced()`（sync 回调）只设设备名 + 启动广播；未注册时兜底 rebuild。
- 通知（0x81 设置回执、0x83 地图 ack）走队列 + `nav_note_task` 调 `ble_gatts_notify_custom()`（不能在 `chr_access` 里直接 notify，会 panic）。
- `chr_access` 只做 `ble_hs_mbuf_to_flat` + `on_packet`，不逐包打日志（4 Hz 包会拖慢 host 任务）。
- **连接数**：`sdkconfig` `CONFIG_BT_NIMBLE_MAX_CONNECTIONS=2`、`CONFIG_NIMBLE_MAX_CONNECTIONS=2`、`CONFIG_BT_NIMBLE_HOST_ALLOW_CONNECT_WITH_SCAN=y`、`CONFIG_BT_NIMBLE_MSYS_1_BLOCK_COUNT=32`、`MSYS_2=32`、`ATT_PREFERRED_MTU=247`（两处）；`sdkconfig.defaults` 已同步（PERIPHERAL=y、MTU=247、MAX_CONNECTIONS=2、ALLOW_CONNECT_WITH_SCAN=y、MSYS_1=32）。
  - 注意：`ALLOW_CONNECT_WITH_SCAN` 不开时，手机连上后 NimBLE 会把正在进行的 HR 扫描静默丢弃（无 DISC_COMPLETE），hr_task 会白等 7 s。
- `hr_task` 不再因 `nav_client_phone_connected()` 暂停；手机与心率带可同时在线。

### 手机端（BikeHud APK，github.com/Rengar-Yang/bikehud）
- `BleLink.kt`：scan → connect → requestConnectionPriority(HIGH) → setPreferredPhy(2M) → 150 ms → requestMtu(247) → discoverServices → 找 0xFFE0/0xFFE1/0xFFE2/CCCD → 写 CCCD → markReady → `onReady()`：写 0x08 请求设置；tick 每 250 ms 写 0x01 导航包（no-response）；`maybeMap()` 在需要时发地图帧（0x05 header → 0x02 分片 → 0x06 commit → 等 0x83 最多 8 s，失败 4 s 后重试，status=6 BUSY 则 1.5 s）。
- 写入超时 2.5 s（`"蓝牙写入超时"`），异常只影响本次发送，不会主动断链。

---

## 3. 协议（小端）

- `0x01` 导航状态（77 B，带高程 81 B）：`[1..2]` speed×10、`[3..4]` bearing×10、`[5..8]` dist_turn(m)、`[9..12]` remain(m)、`[13..14]` eta(min)、`[15]` maneuver（1 直行 2 左 3 右 4 稍左 5 稍右 6 掉头 7 到达，0 无路线）、`[16..19]` lat×1e7、`[20..23]` lng×1e7、`[24]` speed_limit、`[25..55]` 道路名 UTF-8、`[57]` flags（bit0 night、bit1 offroute、bit3 route）、`[58..59]` light_dist、`[60]` lights_left、`[61..62]` cam_dist、`[63..64]` progress_pm、`[65..66]` clock_min、`[67]` next_maneuver、`[68]` dl_pct、`[69]` sign_maneuver、`[70..71]` sign_dist、`[72]` grade_pct、`[73]` ahead_kind、`[74..75]` ahead_dist、`[76]` ahead_rise、`[77..80]` ascent/descent。
- `0x05` 地图帧头（24 B）：`[1]=3` 版本、`[2..5]` lat、`[6..9]` lng、`[10..13]` raw_len、`[14..17]` z_len、`[18..21]` crc32(z)、`[22..23]` id。
- `0x02` 分片：`[1..3]` u24 offset、`[4..]` 数据。
- `0x06` commit：`[1..2]` id → 码表回 `0x83 [id_lo,id_hi,status,roads_lo,roads_hi,pois_lo,pois_hi]`，status：0 OK、1 CRC、2 INFLATE、3 PARSE、4 SIZE、5 GAP、6 BUSY。
- `0x07` 写设置、`0x08` 请求设置 → 码表回 `0x81 [count,k,v...]`（count=0 合法）；`0x82` 状态通知（未实现，手机据此判断固件 ≥2.5 支持地形，不发就不带 terrain 记录）；`0x09` 天气；`0x0A` Opus 语音（无喇叭忽略）。
- 解压后地图数据（`MapVec.kt` / BikeHud `nav_model.cc`）：
  - 坐标：相对帧中心的整数米（e 东、n 北），范围 ±1700 m（路线到 ±9000 m）。
  - 记录：`cls` 字节 + `n` + n 个 zigzag 增量 (de,dn)。
  - 分类：0 minor、1 street、2 major、3 route、4 cycle、5 rail、6 path、7 highway、10 building、11 park、12 water、13 block、15 stream、16 wood、17 grass、18 climb、19 descend、20 label、21 poi、22 building_h（cls,h,n,...）、23 terrain（固定 4+49*49*2=4806 字节，仅末尾）。
  - POI：type(1 灯 2 摄像头 3 限速 4 地铁 5 公交 6 市场 7 商店 8 厕所 9 加油 10 医院 11 单车 12 水 13 食物 14 景点 15 学校 16 停车)、e、n、value、flags、name。

---

## 4. 本轮新增/修改文件

| 文件 | 说明 |
|---|---|
| `main/nav_map.c/.h` | 地图帧拼装（0x05/0x02/0x06 + CRC32 + `tinfl` 解压）、`parse_geom` 解析、后台 `nav_map` 任务、2D 俯视软件渲染（面积/道路/路线/POI/自车箭头，日/夜两套调色板），PSRAM 缓冲 z=160K/raw=200K/geom=109K×2 |
| `main/nav_ui.c` | 重写：854×480 全屏 `lv_canvas`（PSRAM RGB565 800 KB）画地图；左 HUD 卡片（箭头/距离/路名，路名用 Montserrat28 + SimSun16 CJK fallback 显示中文）；顶栏（状态、时间、HR）；底栏（速度、剩余距离、ETA）；200 ms 刷新，地图最多 4 Hz 重绘；无地图时显示提示 |
| `main/nav_client.c/.h` | `nav_snapshot_t` 扩展（lat/lng、bearing、remain、eta、speed_limit、flags、next_turn_icon、progress_pm）；0x05/0x02/0x06 交给 `nav_map_on_packet`；新增 `nav_client_send_frame_ack(id,status,roads,pois)`；`nav_client_init()` 调 `nav_map_init()` |
| `main/hr_client.c` | 去掉手机连接时的 HR 暂停；`nav_client_register_gatt()` 在 host 启动前调用 |
| `sdkconfig` / `sdkconfig.defaults` | MAX_CONNECTIONS=2、HOST_ALLOW_CONNECT_WITH_SCAN=y、MSYS 32/32、`CONFIG_LV_FONT_SIMSUN_16_CJK=y` |
| `main/CMakeLists.txt` | 加入 `nav_map.c` |

---

## 5. 验证日志

- `/tmp/nav_boot2.log`：GATT 注册 + 广播启动。
- `/tmp/nav_phone1.log` / `/tmp/nav_phone2.log` / `/tmp/nav_phone3.log`：手机连接、MTU 247、subscribe、0x01 解析、0x83 ack；`nav_phone3.log` 里出现两次 `Guru Meditation Error: Core 0 panic'ed (Store access fault)`，地址 `0x48121e7a` → `ble_gap_rx_conn_complete`（`ble_gap.c:3221`，`conn = ble_hs_conn_alloc(...)` 返回 NULL 后解引用）。
- `/tmp/nav_phone4.log`、`/tmp/nav_map1.log`：双连接修复固件，GT6 正常订阅并上报 bpm（71/72），无崩溃。
- 待补：手机连接 + 地图帧解析日志（`nav_map: map #... roads=... pts=... pois=... parse=...ms`）。

---

## 6. 下一步

1. 手机打开 BikeHud → 连上 → 开始导航/模拟导航，确认：
   - 日志 `nav_map: map #... roads=... pts=...`，无 `inflate failed` / `parse failed` / `frame crc mismatch`；
   - 手机不再每 4 s 重发地图（0x83 已回 OK）；
   - NAV 页面显示地图、路线、转向卡片、心率、速度、时间，中文路名正常；
   - 双连接（手机 + GT6）长时间不崩、不断。
2. 若地图显示问题：
   - 比例尺：`nav_ui.c` `MAP_MPP`（当前 1.0 m/px，可视 ~854 m）；可加触摸缩放/地图拖动。
   - 地图标签（label）目前未画到 canvas（无位图 CJK 字体）；如需可把 `vec_label_t` 用 LVGL label 叠加，或换更大的 CJK 字体（注意 OTA 分区 3 MB，当前 bin 2.38 MB）。
   - 如需地形/2.5D/坡度渲染：参考 BikeHud `firmware/main/render.cc`（2865 行，依赖 6~8 MB 的 font_puhui，不适合直接搬）。
3. 可选：实现 `0x82` 状态通知（固件版本 ≥2.5 后手机会带 terrain 记录，parse 已能跳过 4806 字节）；`0x07` 设置存储；天气/语音不实现。

---

## 7. 错误与教训

- GATT 服务必须在 NimBLE host 任务启动前注册（`ble_gatts_start()` 只建一次 ATT 表）。
- 不要在 `chr_access` 里直接调 `ble_gatts_notify_custom` / `ble_gattc_notify_custom`（ATT 锁内嵌套 panic）；用队列 + 任务。
- **`MAX_CONNECTIONS=1` 时第二个连接完成会让 NimBLE 空指针崩溃**（`ble_gap.c:3221`）；P4+C6 双角色必须 ≥2。
- 不开 `HOST_ALLOW_CONNECT_WITH_SCAN` 时，连接建立后正在进行的扫描被静默终止（无 DISC_COMPLETE）。
- NimBLE 只能有一个 sync_cb（hr_client 的 on_sync 里调 `nav_client_host_synced()`）。
- `sdkconfig` 有多处镜像配置（`CONFIG_BT_NIMBLE_*` 与 `CONFIG_NIMBLE_*`、MSYS1_BLOCK_COUNT），改完跑 `idf.py reconfigure` 让镜像同步。
- 手机端 `write` 超时 2.5 s 只抛异常不主动断链；reason=531 是手机侧主动断（可能是用户/App 操作，或连接被抢占）。

---

## 8. 用户偏好

- 保守批量改动，真机验证 + 截图后再动核心系统
- 成功时输出原始验证命令输出
- 未经同意不改已确认的设计
- CarPlay 面板不改动（除已约定的）

---

## 9. CarPlay 触摸/低延迟与关键帧同步优化（2026-12-26 晚，已烧录验证）

### 触摸链路（5 个根因）
1. **幻影第二指**：`board_touch_read()` 入口 `memset(out,0,max_points*sizeof)`；`video_touch_task` 只读 `pts[1]` 并每次清零；空闲 HID slot 用不同 contact id。
2. **TCP/加密竞态/逐包编码**：event socket 与控制 socket 开 `TCP_NODELAY` + `SO_SNDTIMEO=20ms`；`ev_busy` 改 `s_ev_mtx` 互斥锁 + 静态 `s_ev_plain/s_ev_sealed`；预编码 `hidSendReport` bplist 模板，每次只改 12 字节 report；release 只发一次。
3. **漏发 release + 低优先级轮询**：切页/顶栏/离开 CarPlay 前强制 `touch_up`；`touch_poll` prio 8、core 1、5 ms `vTaskDelayUntil`；去掉逐包 UART 日志，只输出手势结束统计 `touch: gesture ...`。
4. **点击被识别为滑动（回归 bug）**：保持宽限/最短按住期间无原始报点时，`raw_lx/raw_ly=0` 仍被拿去算 HID 坐标，发出 `(0,0)` 假移动。修复：`cur_x = raw_down ? touch_hid_x(raw_lx) : last_x`（y 同理），位移与拖动手势只在 `raw_down` 时判定；`TOUCH_DRAG_SLOP=8` HID px、`TOUCH_DRAG_SLOP_US=180000`。`/tmp/touch_final.log`：点击 `max_disp=0 drag=0 mv=0`，滑动 `max_disp=12~17 drag=1 mv=17~34`，`bad_jump=0`。
5. **CPT 异常跳变保护**：`board_touch.c` 拦截 80 ms 内 >120 native px 跳变或零坐标毛刺（保留上次有效点），心跳带 `bad_jump` 计数。诊断用的原始帧环形缓冲已移除。

### 视频队列与关键帧
- `/info maxFPS: 30 → 20`（`tools/make_info_plist.py --w 640 --h 360 --fps 20`）；`STREAM_Q_DEPTH 32 → 8`，队头丢旧 AU（peek 保护 IDR）+ 超龄 160 ms 帧跳过；OpenH264 `ERROR_CON_FRAME_COPY` 掩盖偶发参考丢失。
- `session_task` 100 ms 轮询 `carplay_video_needs_keyframe()`，350 ms 节流，60 s fallback。
- **关键帧同步修复**：`carplay_video_set_display(true)` 设 `s_need_idr=true`，但 `video_stream_task` 的局部 `need_idr` 未同步 → 从桌面返回后每 400 ms 无限请求 IDR，解码从 28.7 ms/帧恶化到 60~88 ms/帧。修复：`video_stream_task` 每包开头 `if (s_need_idr) need_idr = true;`，保证下一个 IDR 重置解码器并清标志。
- 实测：稳态约 20 fps（dec_avg≈28.7 ms、q≈0、0 重置）；连续动态交互约 13~16 fps（dec_avg 60~88 ms）。README 已同步此描述。
- 当前未提交/未推送改动：`main/airplay/airplay_server.c`、`main/airplay/info_plist_data.h`、`main/board_touch.c`、`main/carplay_video.c`、`README.md`。
