idf_component_register(SRCS "main.c"
                            "board_display.c"
                            "board_touch.c"
                            "hr_client.c"
                            "hr_ui.c"
                            "nav_client.c"
                            "nav_map.c"
                            "nav_cjk_28.c"
                            "nav_heart_24.c"
                            "hr_bpm_64.c"
                            "nav_ui.c"
                            "ui_shell.c"
                            "carplay_usb.c"
                            "carplay_host.c"
                            "carplay_video.c"
                            "iap2_csm.c"
                            "iap2_link.c"
                            "iap2_carplay.c"
                            "usbmux_stream.c"
                            "cp_lockdown.c"
                            "mfi_local.c"
                            "mfi_bundle.c"
                            "carplay_ncm.c"
                            "airplay/airplay_server.c"
                            "airplay/cp_bplist.c"
                            "airplay/cp_crypto.c"
                            "airplay/monocypher.c"
                            "airplay/monocypher-ed25519.c"
                            "airplay/cp_decoder.cpp"
                            "airplay/pixel_convert.c"
                            "airplay/pixel_pie.S"
                       INCLUDE_DIRS "." "airplay"
                       PRIV_REQUIRES
                           openh264_sw
                           bt
                           driver
                           esp_driver_ppa
                           esp_driver_i2c
                           esp_driver_usb_serial_jtag
                           esp_lcd
                           esp_lcd_st7701
                           esp_lvgl_port
                           lvgl__lvgl
                           esp_h264
                           esp_timer
                           esp_psram
                           esp_netif
                           lwip
                           mbedtls
                           nvs_flash
                           usb
                           esp_hosted
                           esp_wifi_remote
                       EMBED_FILES "assets/test_480x272.h264" "assets/test_640x360.h264")

# pixel_convert.c: PIE (vector) accelerated YUV420 pack, matching cp4x.
set_source_files_properties(airplay/pixel_convert.c PROPERTIES COMPILE_OPTIONS "-O2")

# MFi identity bundle is generated locally (secrets/mfi/ is not published).
if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/mfi_bundle.c")
    message(FATAL_ERROR
        "main/mfi_bundle.c is missing. Place your MFi identity files "
        "(identity.pk8, certificate.p7b, certificate.der) into secrets/mfi/ and run "
        "`python3 tools/embed_mfi.py` to generate it. See README.md section 'MFi 身份'.")
endif()
