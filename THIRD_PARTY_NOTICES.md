# 第三方声明（Third-Party Notices）

本文件列出本仓库中随源码分发的第三方组件、来源与许可证；仓库使用说明见 `README.md` 的「开源致谢」表。

## 1. 内嵌或修改后随源码分发的部分

- **nbt_carplay — Valentin Radu (Copyright (C) 2026 Valentin Radu, GPL-3.0-only)**
  - 文件：`main/airplay/cp_crypto.c`, `main/airplay/cp_crypto.h`, `main/airplay/cp_bplist.c`, `main/airplay/cp_bplist.h`, `main/airplay/annexb.h`
  - 许可：GPL-3.0-only（原 SPDX 头保留，本仓库根目录 `LICENSE` 提供 GPL-3.0 全文）。

- **Monocypher — Loup Vaillant (Copyright (c) 2017-2020 Loup Vaillant)**
  - 文件：`main/airplay/monocypher.c`, `monocypher.h`, `monocypher-ed25519.c`, `monocypher-ed25519.h`
  - 许可：BSD-2-Clause OR CC0-1.0（原文保留在文件头部）。

- **esp_lcd_st7701 — Espressif Systems（esp-iot-solution，commit `5f3e921d52c8b454449503bf7750df6fb6aa1764`）**
  - 位置：`local_components/esp_lcd_st7701/`
  - 改动：去掉 DCS Read ID（`0x04`），以适配不响应读 ID 的 TK050F90H6 面板。
  - 许可：Apache-2.0（组件内保留 LICENSE）。

- **OpenH264 2.6.0 解码源码 — Cisco Systems, Inc.**
  - 位置：`external/openh264/`（commit `652bdb7719f30b52b08e506645a7322ff1b2cc6f` 对应的 112 个解码文件，`LICENSE` 已附）；`components/openh264_sw/LICENSE` 亦附同一 BSD-2-Clause 文本（副本见 `licenses/OpenH264-LICENSE`）。
  - 许可：BSD-2-Clause。

- **OpenH264 的 ESP32 CMake 适配 — 源自 Carplay-S3（commit `79a9f169f275b283f2909c5a326ed03c716c0d02`）与 Tab5 portable OpenH264 2.6.0 移植**
  - 位置：`components/openh264_sw/`
  - 许可：BSD-2-Clause（见该目录 README 与 LICENSE）。

- **Noto Sans SC — Google / Adobe (SIL Open Font License 1.1)**
  - 使用方式：`main/nav_cjk_28.c` 是用 `lv_font_conv` 从 Noto Sans SC Regular 生成的 28 px 2bpp 位图字体，用于显示 GB2312 一级汉字等。
  - 许可文本：`licenses/NotoSansSC-OFL.txt`。

## 2. 构建时通过 ESP-IDF 组件管理器下载（未纳入本仓库 git）

- `lvgl/lvgl`（9.2.0，MIT，内置 Montserrat 字体 OFL）
- `espressif/esp_lvgl_port`、`espressif/esp_lcd_st7701`（被本地 override 替代）、`espressif/esp_hosted`、`espressif/esp_wifi_remote`、`espressif/esp_h264`、`espressif/esp_tinyusb`（均为 Apache-2.0）
- `esp-idf`（Apache-2.0）；其中 `esp_rom` 提供 `miniz`（tinfl 解压）与 CRC32 ROM 函数。
