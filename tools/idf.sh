#!/bin/zsh
# macOS 下的 ESP-IDF 包装脚本（对应 Windows 的 run_idf.bat）
# 用法: ./tools/idf.sh build
#       ./tools/idf.sh -p /dev/cu.usbmodem1401 -b 460800 flash monitor
export IDF_PATH="${IDF_PATH:-$HOME/esp/esp-idf-v5.5.3}"
source "$IDF_PATH/export.sh" >/dev/null 2>&1
idf.py "$@"
