#pragma once

#include "esp_err.h"
#include "esp_lcd_panel_ops.h"
#include "lvgl.h"

/* TK050F90H6 control lines on the ESP32-P4-Function-EV-Board V7.
 * Backlight EN/PWM is CNN_GPIO23 (GPIO23), NOT GPIO26 as some vendor demos use. */
#define BOARD_DISPLAY_BL_GPIO  23
#define BOARD_DISPLAY_RST_GPIO 27

/* Landscape support: the 480x854 panel scans in portrait; asking the ST7701
 * to rotate its scan direction (MADCTL MV|MX) makes the 854x480 logical frame
 * come out the right way up. The DSI/DPI timing itself stays in the panel's
 * native portrait geometry - only the panel's scan direction changes. */
#define BOARD_DISPLAY_LANDSCAPE 1
#define BOARD_DISPLAY_H_RES (BOARD_DISPLAY_LANDSCAPE ? 854 : 480)
#define BOARD_DISPLAY_V_RES (BOARD_DISPLAY_LANDSCAPE ? 480 : 854)
#define BOARD_DISPLAY_NATIVE_H_RES 480
#define BOARD_DISPLAY_NATIVE_V_RES 854

/**
 * Brings up MIPI-DSI + ST7701 (TK050F90H6, 480x854) and the touch controller.
 * LVGL is attached separately by board_display_ui_init(), so callers that need
 * large internal-RAM allocations (the H.264 decoder's 32 KiB task stack) can do
 * so before LVGL takes its share.
 */
esp_err_t board_display_init(void);

/** Starts the LVGL port and attaches it to the panel. */
esp_err_t board_display_ui_init(void);

lv_display_t *board_display_get(void);
esp_lcd_panel_handle_t board_display_get_panel(void);
