#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "lvgl.h"

/**
 * Builds the launcher (desktop) screen, the heart-rate screen's back button and
 * the pointer input device, then shows the launcher. Must be called with the
 * LVGL port lock held, after board_display_init() and after carplay_video_init
 * (the CarPlay status bar height comes from carplay_video.h).
 */
esp_err_t ui_shell_init(lv_display_t *disp);

/** Shows the desktop again (leaves CarPlay if it owns the panel). */
void ui_shell_show_launcher(void);

/** Opens CarPlay: paints the status bar and hands the panel to video pipeline. */
void ui_shell_open_carplay(void);

/** True while CarPlay owns the panel (the video pipeline is drawing). */
bool ui_shell_carplay_visible(void);

/**
 * Touch sample from the polling task, in the logical 854x480 frame. While
 * CarPlay is visible the samples go to the iPhone instead; this feeds LVGL.
 */
void ui_shell_touch_feed(uint16_t x, uint16_t y, bool down);

/**
 * Applies an app switch requested by a tap. Called from the touch polling task,
 * i.e. outside the LVGL task, because switching screens needs the port lock.
 */
void ui_shell_service(void);
