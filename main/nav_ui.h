#pragma once

#include "esp_err.h"
#include "lvgl.h"

/* Build the navigation dashboard screen and return it. ui_shell owns the
 * screen lifecycle; the refresh timer is started here. */
esp_err_t nav_ui_create(lv_display_t *disp);

/* Return the navigation screen object (for ui_shell to load). */
lv_obj_t *nav_ui_screen(void);
