#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t x;
    uint16_t y;
    uint8_t id;
    uint8_t strength;
} board_touch_point_t;

/**
 * Bring up the touch controller on the panel I2C bus (GT911 or CST8xx, probed
 * at runtime). logical_w/h is the frame the UI draws in (480x854 portrait or
 * 854x480 landscape); the optional swap/mirror flags map the controller's
 * native coordinates onto that frame. Returns ESP_ERR_NOT_FOUND (touch simply
 * disabled) when no controller answers.
 */
esp_err_t board_touch_init(uint16_t logical_w, uint16_t logical_h,
                           bool swap_xy, bool mirror_x, bool mirror_y);

/** True once a controller has been detected and configured. */
bool board_touch_available(void);

/** Reads currently-down points (up to max_points). Returns true if any. */
bool board_touch_read(board_touch_point_t *out, int max_points);

#ifdef __cplusplus
}
#endif
