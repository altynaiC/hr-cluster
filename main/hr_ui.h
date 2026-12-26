#pragma once

#include "esp_err.h"
#include "lvgl.h"

/** Builds the 854x480 landscape heart-rate dashboard on the given display. */
esp_err_t hr_ui_create(lv_display_t *disp);
