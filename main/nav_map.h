#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Vector map received from the BikeHud phone app over BLE (0x05 header,
 * 0x02 chunks, 0x06 commit). Frames are zlib-compressed records in metres
 * relative to the frame centre; nav_map parses them in a worker task and
 * rasterises a 2D heading-up view into an RGB565 framebuffer. */

typedef struct {
    bool valid;          /* a decoded map frame is available */
    double lat, lng;     /* centre of the current map frame */
    uint32_t version;    /* bumps whenever a new frame is committed */
    int nroad, npoi, npt, nlabel;
} nav_map_info_t;

typedef struct {
    int width, height;       /* framebuffer size */
    int cx, cy;              /* where the viewer sits on screen */
    double viewer_lat;       /* current position (from the 0x01 nav state) */
    double viewer_lng;
    float bearing_deg;       /* travel direction, clockwise from north */
    float mpp;               /* metres per pixel */
    bool night;              /* night palette */
} nav_map_view_t;

/* Allocate buffers (PSRAM) and start the decode worker. Safe to call twice. */
void nav_map_init(void);

/* Feed raw 0x05 / 0x02 / 0x06 packets (called from nav_client's write path).
 * Sends the 0x83 frame ack through nav_client_send_frame_ack(). */
void nav_map_on_packet(const uint8_t *data, size_t len);

/* Snapshot of the currently decoded frame (thread-safe). */
void nav_map_info(nav_map_info_t *out);

/* Rasterise the current map into fb (RGB565, view->width x view->height).
 * Returns false when no map has been decoded yet. */
bool nav_map_render(uint16_t *fb, const nav_map_view_t *view);

#ifdef __cplusplus
}
#endif
