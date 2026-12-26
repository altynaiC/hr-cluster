#pragma once

#include "esp_err.h"

/**
 * Task #3 pipeline check: decode the embedded H.264 clip with the esp_h264
 * software decoder, convert I420 -> RGB888 through PPA and flip the MIPI-DSI
 * frame buffers directly (no LVGL). Only built when CONFIG_CARPLAY_VIDEO_TEST=y.
 */
esp_err_t carplay_video_test_start(void);

/** AirPlay screen stream mode: decode Annex B H.264 fed by carplay_video_feed()
 *  through the same I420 -> RGB888 -> PPA -> DSI pipeline (no LVGL). */
esp_err_t carplay_video_stream_start(void);

/** Height of the status bar the shell draws along the top of the panel. The
 *  picture is scaled into the area below it, so the video never covers it. */
#define CARPLAY_STATUS_BAR_H 30

/**
 * Hands the panel to the video pipeline (true) or takes it back (false).
 *
 * The shell owns the panel while the desktop is showing: the video render task
 * keeps draining frames but does not touch the frame buffers, and a full IDR is
 * requested so the picture is correct again after the switch.
 */
void carplay_video_set_display(bool on);

/** True while the CarPlay video owns the DPI frame buffers (desktop must not
 *  blit into them). */
bool carplay_video_display_on(void);

/** Rotate a logical RGB888 frame (854x480 landscape, 3 bytes/pixel) 90 degrees
 *  into the native 480x854 DPI frame buffer using the exact same PPA transform
 *  as the video path, then flip. Used by the LVGL desktop flush so the desktop
 *  and the video always share one orientation and one frame-buffer layout. */
esp_err_t carplay_video_blit_rgb888(const uint8_t *rgb, int w, int h);

void carplay_video_feed(const uint8_t *annexb, size_t len);
/** True while the decoder is waiting for an IDR (after a decode error or a
 *  fresh start). The AirPlay control task polls this so it asks the iPhone for
 *  a keyframe only when one is actually needed, instead of every 2 s. */
bool carplay_video_needs_keyframe(void);

/** Start the panel touch polling task (logs coordinates; groundwork for the
 *  HID touchscreen report path). Safe to call when no touch controller is
 *  present: the task just exits. */
esp_err_t carplay_touch_start(void);
