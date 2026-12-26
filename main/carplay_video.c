/*
 * Task #3: H.264 decode -> RGB888 -> PPA (scale) -> MIPI-DSI frame buffer.
 *
 * The ESP32-P4 has a hardware H.264 *encoder* only; decoding is the tinyH264
 * based software decoder from esp_h264. This module plays an embedded
 * constrained-baseline clip in a loop and reports the decode frame rate.
 *
 * Colour path notes (measured on this board, see CARPLAY_DEBUG.md §10):
 *  - PPA SRM YUV420 -> RGB888 is not usable here: even after flushing the full
 *    I420 buffer (Y+U+V) to PSRAM the chroma comes out wrong (the PPA driver
 *    only writes back the Y plane, and the hardware chroma fetch does not
 *    match the packed I420 layout of the decoder). So I420 -> RGB888 is done
 *    on the CPU.
 *  - PPA SRM RGB888 -> RGB888 is pixel-exact (rgb_swap = 0 keeps R,G,B order)
 *    and is used for the scale to the full 480x854 panel.
 */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_check.h"
#include "esp_cache.h"
#include "esp_private/esp_cache_private.h"
#include "esp_heap_caps.h"
#include "driver/ppa.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_h264_dec.h"
#include "esp_h264_dec_sw.h"
#include "esp_h264_dec_param.h"
#include "esp32p4/rom/cache.h"
#include "soc/soc.h"
#include "board_display.h"
#include "board_touch.h"
#include "airplay_server.h"
#include "carplay_video.h"
#include "hr_client.h"
#include "ui_shell.h"
#include "cp_decoder.h"

#define TAG "video_test"

/* The ST7701 panel on this board (TK050F90H6, 480x854) scans the RGB888
 * frame buffer with R and B swapped relative to the PPA SRM's RGB888 output
 * (and to the CPU i420->RGB conversion used before the PPA path), so a pure
 * red picture came out blue and vice versa. Swap the U/V chroma planes fed
 * to the YUV->RGB matrix (V becomes the Cb input, U the Cr input): this is
 * exactly a R<->B swap with green and luma unchanged, and it costs nothing
 * (just two pointer assignments in video_show()). The other, equally cheap
 * fix is PPA_SRM_COLOR_MODE_RGB888 with .rgb_swap=true on the input, but
 * that would only work for the CPU-converted path and not for this one. */
/* Logical frame the UI draws in: 854x480 landscape when BOARD_DISPLAY_LANDSCAPE
 * is set (the ST7701 scans the 480x854 panel rotated via MADCTL), else the
 * native 480x854 portrait. The DSI frame buffers stay in the panel's native
 * portrait geometry (480x854); the video pipeline writes them with the
 * rotation applied in the PPA (see video_show()). */
#define LCD_H_RES (BOARD_DISPLAY_H_RES)
#define LCD_V_RES (BOARD_DISPLAY_V_RES)
/* Panel-native geometry for the DSI frame buffers. */
#define PANEL_W (BOARD_DISPLAY_NATIVE_H_RES)
#define PANEL_H (BOARD_DISPLAY_NATIVE_V_RES)
/* PPA SRM scaling precision is 1/16 */
#define PPA_SCALE_FRAC_MAX 16

/* main/assets/test_*.h264 embedded via EMBED_FILES */
#if CONFIG_CARPLAY_VIDEO_TEST_RES_360P
extern const uint8_t test_h264_start[] asm("_binary_test_640x360_h264_start");
extern const uint8_t test_h264_end[] asm("_binary_test_640x360_h264_end");
#define CLIP_NAME "640x360"
#else
extern const uint8_t test_h264_start[] asm("_binary_test_480x272_h264_start");
extern const uint8_t test_h264_end[] asm("_binary_test_480x272_h264_end");
#define CLIP_NAME "480x272"
#endif

static esp_lcd_panel_handle_t s_panel;
static ppa_client_handle_t s_ppa;
static uint8_t *s_fb[2];
static size_t s_fb_size;
static int s_fb_idx;
static int s_front_fb;            /* buffer most recently handed to draw_bitmap */
static SemaphoreHandle_t s_vsync_sem;
/* Serialises the two writers of the DPI frame buffers (video_show on the
 * render task and carplay_video_blit_rgb888 on the LVGL task) so a page
 * switch never lets PPA overwrite the buffer the DPI DMA is scanning. */
static SemaphoreHandle_t s_fb_mtx;

static int s_dec_w, s_dec_h;      /* decoded picture size */
static uint8_t *s_packed;         /* I420 -> PPA YUV420 packed (12bpp, PSRAM) */

/* Decode (core 1) and render (core 0) are pipelined through I420 slots:
 * the decoder task copies the picture into a free slot and hands it over, the
 * render task converts + scales + flips it and returns the slot. With 4 slots
 * and "display newest" dropping in the render task, decoding stays decoupled
 * from the slower RGB conversion so the H.264 reference chain never breaks. */
#define VIDEO_I420_SLOTS 4
static uint8_t *s_i420[VIDEO_I420_SLOTS];
static size_t s_i420_size;
static QueueHandle_t s_q_filled, s_q_free;

/* stage timing (us, accumulated between reports) */
static uint32_t s_t_dec, s_t_conv, s_t_ppa, s_t_flip, s_n_timed;

/* True while the shell has handed the panel to this pipeline. The decode side
 * keeps running either way (the stream must not stall), only the render side is
 * gated, and the switch back on asks the iPhone for a fresh IDR. */
static volatile bool s_display_on;
/* Timestamp of the last frame actually rendered (video_show). Used by the
 * overlay to detect "no video stream" (phone not connected) vs "streaming". */
static volatile int64_t s_last_video_frame_us;
/* Set when the overlay has shown the "no phone" / "phone gone" banner, so we
 * don't repaint it every 300 ms. Cleared when a real frame arrives. */
static volatile bool s_no_phone_shown;



/* VSYNC / refresh-complete tick from the DPI bridge ISR (~51 Hz). Used to pace
 * video presentations so PPA never writes into the buffer DMA is scanning. */
static bool IRAM_ATTR on_video_refresh_done(esp_lcd_panel_handle_t panel,
                                           esp_lcd_dpi_panel_event_data_t *edata,
                                           void *user_ctx)
{
    (void)panel; (void)edata; (void)user_ctx;
    BaseType_t woken = pdFALSE;
    if (s_vsync_sem) {
        xSemaphoreGiveFromISR(s_vsync_sem, &woken);
    }
    return woken == pdTRUE;
}

static esp_err_t video_pipeline_init(void)
{
    s_panel = board_display_get_panel();
    ESP_RETURN_ON_FALSE(s_panel, ESP_FAIL, TAG, "no panel");

    if (!s_vsync_sem) {
        s_vsync_sem = xSemaphoreCreateBinary();
        ESP_RETURN_ON_FALSE(s_vsync_sem, ESP_ERR_NO_MEM, TAG, "vsync sem create failed");
        const esp_lcd_dpi_panel_event_callbacks_t cbs = {
            .on_refresh_done = on_video_refresh_done,
        };
        ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_register_event_callbacks(s_panel, &cbs, NULL),
                            TAG, "register refresh cb failed");
    }
    if (!s_fb_mtx) {
        s_fb_mtx = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_fb_mtx, ESP_ERR_NO_MEM, TAG, "fb mutex create failed");
    }

    ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_get_frame_buffer(s_panel, 2, (void **)&s_fb[0], (void **)&s_fb[1]),
                        TAG, "get frame buffers failed");

    size_t align = 0;
    ESP_RETURN_ON_ERROR(esp_cache_get_alignment(MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA, &align), TAG, "align query");
    size_t raw = (size_t)PANEL_W * PANEL_H * 3;
    s_fb_size = (raw + align - 1) & ~(align - 1);
    ESP_LOGI(TAG, "fb0=%p fb1=%p size=%u (cache align %u)", s_fb[0], s_fb[1], (unsigned)s_fb_size, (unsigned)align);

    /* Clear both buffers once so the area PPA does not cover stays black */
    memset(s_fb[0], 0, raw);
    memset(s_fb[1], 0, raw);
    esp_cache_msync(s_fb[0], raw, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    esp_cache_msync(s_fb[1], raw, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);

    const ppa_client_config_t ppa_cfg = {
        .oper_type = PPA_OPERATION_SRM,
        .max_pending_trans_num = 1,
        .data_burst_length = PPA_DATA_BURST_LENGTH_128,
    };
    ESP_RETURN_ON_ERROR(ppa_register_client(&ppa_cfg, &s_ppa), TAG, "ppa register failed");
    return ESP_OK;
}

/* Where the decoded picture lands inside the logical 854x480 frame. The scale
 * is uniform (aspect-preserving, 1/16 PPA step) and LEFT-ALIGNED at x=0: a
 * 640x360 stream becomes 800x450 at logical (0,30), leaving a clean 54 px wide
 * black strip on the right (lx in [800,854), below the status bar) reserved for
 * future side widgets. Touch coordinates arrive in the logical frame while the
 * HID report must be in the picture's own space, so touch_hid_x/y() remove the
 * black strip first. */
static int s_img_x0, s_img_y0;
static int s_img_w = LCD_H_RES, s_img_h = LCD_V_RES;

/* PPA SRM scale factors have 1/16 precision. */
static float trunc16(float s)
{
    return (float)(int)(s * PPA_SCALE_FRAC_MAX) / PPA_SCALE_FRAC_MAX;
}

static float video_landscape_scale(void)
{
    float sx_max = trunc16((float)PANEL_H / s_dec_w);                          /* source width -> logical x */
    float sy_max = trunc16((float)(PANEL_W - CARPLAY_STATUS_BAR_H) / s_dec_h); /* source height -> logical y */
    return sx_max < sy_max ? sx_max : sy_max;
}

/* Must stay identical to the block offsets video_show() builds its PPA config
 * from: it works in native panel coordinates, this one in logical ones.
 * Logical (lx,ly) -> native (nx=ly, ny=853-lx), so a native video block of
 * ny in [ny0, ny0+out_h) maps to logical lx in [854-ny0-out_h, 854-ny0).
 * Setting ny0 = PANEL_H - out_h puts s_img_x0 at 0 (picture flush left). */
static void video_image_rect(void)
{
#if BOARD_DISPLAY_LANDSCAPE
    float s = video_landscape_scale();
    int out_w = ((int)(s * s_dec_h)) & ~1;   /* native x extent = logical height */
    int out_h = ((int)(s * s_dec_w)) & ~1;   /* native y extent = logical width */
    int nx0 = CARPLAY_STATUS_BAR_H & ~1;
    int ny0 = (PANEL_H - out_h) & ~1;
    s_img_x0 = PANEL_H - ny0 - out_h;
    s_img_w = out_h;
    s_img_y0 = nx0;
    s_img_h = out_w;
#else
    float sx = trunc16((float)LCD_H_RES / s_dec_w);
    float sy = trunc16((float)LCD_V_RES / s_dec_h);
    s_img_w = (int)(sx * s_dec_w);
    s_img_h = (int)(sy * s_dec_h);
    s_img_x0 = ((PANEL_W - s_img_w) / 2) & ~1;
    s_img_y0 = ((PANEL_H - s_img_h) / 2) & ~1;
#endif
}

static void video_geometry(int w, int h)
{
    s_dec_w = w;
    s_dec_h = h;
    video_image_rect();
    s_packed = heap_caps_aligned_calloc(64, 1, (size_t)w * h * 3 / 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    s_i420_size = (size_t)w * h * 3 / 2;
    for (int i = 0; i < VIDEO_I420_SLOTS; i++) {
        s_i420[i] = heap_caps_aligned_calloc(64, 1, s_i420_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    }
    ESP_LOGI(TAG, "stream %dx%d -> logical %dx%d (panel %dx%d) picture %dx%d at (%d,%d), packed=%p i420=%p..%p",
             w, h, LCD_H_RES, LCD_V_RES, PANEL_W, PANEL_H, s_img_w, s_img_h, s_img_x0, s_img_y0,
             s_packed, s_i420[0], s_i420[VIDEO_I420_SLOTS - 1]);
}

/* Status-bar overlay on the native 480x854 DPI buffer: the top 30 logical px
 * (y in [0,30)) live in native x [0,30), where the PPA never writes. Draws
 * current and session-max heart rate so it is visible on the CarPlay page.
 * Logical (lx,ly) -> native (nx=ly, ny=853-lx); bytes are B,G,R (same layout
 * LVGL's RGB888 color_map uses when it feeds this PPA buffer). */
typedef struct { char c; uint8_t rows[7]; } glyph5_t;

/* The dark slate the LVGL shell uses for its own bars; the side strip and the
 * status-bar overlay share it so the CarPlay page and the desktop feel like
 * one screen. */
#define SIDE_BG_R 0x1B
#define SIDE_BG_G 0x24
#define SIDE_BG_B 0x30

static const glyph5_t s_glyph5[] = {
    {'0', {14, 17, 19, 21, 25, 17, 14}}, {'1', {4, 12, 4, 4, 4, 4, 14}},
    {'2', {14, 17, 1, 6, 8, 16, 31}},     {'3', {31, 2, 4, 2, 1, 17, 14}},
    {'4', {2, 6, 10, 18, 31, 2, 2}},      {'5', {31, 16, 30, 1, 1, 17, 14}},
    {'6', {6, 8, 16, 30, 17, 17, 14}},    {'7', {31, 1, 2, 4, 8, 8, 8}},
    {'8', {14, 17, 17, 14, 17, 17, 14}},  {'9', {14, 17, 17, 15, 1, 2, 12}},
    {'H', {17, 17, 17, 31, 17, 17, 17}},  {'R', {30, 17, 17, 30, 20, 18, 17}},
    {'M', {17, 27, 21, 21, 17, 17, 17}},  {'A', {14, 17, 17, 31, 17, 17, 17}},
    {'X', {17, 17, 10, 4, 10, 17, 17}},   {'-', {0, 0, 0, 31, 0, 0, 0}},
    {' ', {0, 0, 0, 0, 0, 0, 0}},
    /* Added for "NO PHONE / CONNECT" banner and side-strip widgets. */
    {'N', {17, 25, 21, 19, 17, 17, 17}},  {'O', {14, 17, 17, 17, 17, 17, 14}},
    {'P', {30, 17, 17, 30, 16, 16, 16}},  {'E', {31, 16, 16, 30, 16, 16, 31}},
    {'C', {14, 17, 16, 16, 16, 17, 14}},  {'T', {31, 4, 4, 4, 4, 4, 4}},
    {'B', {30, 17, 17, 30, 17, 17, 30}},  {'S', {15, 16, 16, 14, 1, 1, 30}},
    {'L', {16, 16, 16, 16, 16, 16, 31}},  {'I', {14, 4, 4, 4, 4, 4, 14}},
};

static void overlay_px(uint8_t *fb, int lx, int ly, uint8_t r, uint8_t g, uint8_t b)
{
    int nx = ly, ny = (PANEL_H - 1) - lx;
    /* Guard only the panel bounds now: the old `nx < CARPLAY_STATUS_BAR_H`
     * limit was meant for the top status bar (logical y in [0,30)) but it
     * also silently swallowed every side-strip widget drawn at ly>=30. */
    if (nx < 0 || nx >= PANEL_W || ny < 0 || ny >= PANEL_H) return;
    uint8_t *p = fb + ((size_t)ny * PANEL_W + (size_t)nx) * 3u;
    p[0] = b; p[1] = g; p[2] = r;
}

static void overlay_text(uint8_t *fb, int lx, int ly, const char *s, uint8_t r, uint8_t g, uint8_t b)
{
    for (const char *c = s; *c; c++) {
        const uint8_t *rows = NULL;
        for (size_t i = 0; i < sizeof(s_glyph5) / sizeof(s_glyph5[0]); i++) {
            if (s_glyph5[i].c == *c) { rows = s_glyph5[i].rows; break; }
        }
        if (rows) {
            for (int yy = 0; yy < 7; yy++) {
                for (int xx = 0; xx < 5; xx++) {
                    if (rows[yy] & (1u << (4 - xx))) {
                        for (int sy = 0; sy < 2; sy++)
                            for (int sx = 0; sx < 2; sx++)
                                overlay_px(fb, lx + xx * 2 + sx, ly + yy * 2 + sy, r, g, b);
                    }
                }
            }
        }
        lx += 12;   /* 10 px glyph + 2 px spacing at 2x scale */
    }
}

static void overlay_clear(uint8_t *fb, int lx0, int lx1)
{
    /* Fill logical bar area [lx0,lx1] x [0,30) with the LVGL bar colour. */
    for (int lx = lx0; lx <= lx1; lx++) {
        for (int ly = 0; ly < CARPLAY_STATUS_BAR_H; ly++) {
            overlay_px(fb, lx, ly, SIDE_BG_R, SIDE_BG_G, SIDE_BG_B);
        }
    }
}

/* Overlay content version: each DPI frame buffer remembers which HR/content
 * version it has painted, so a buffer is only repainted when the data actually
 * changes (or after carplay_overlay_reset), not on every flip. */
static uint32_t s_hr_ov_ver[2];
static uint32_t s_hr_ov_version = 1;
static bool s_sidebars_black[2];
static uint16_t s_hr_ov_bpm = 0xFFFF, s_hr_ov_max = 0xFFFF;
static bool s_hr_ov_live = true;
static int64_t s_hr_ov_read_us;
static hr_snapshot_t s_hr_ov_snap;

/* Force re-draw of overlay/sidebars on next frame (called when entering CarPlay
 * after the LVGL shell has just repainted both DPI frame buffers). */
static void carplay_overlay_reset(void)
{
    s_hr_ov_ver[0] = s_hr_ov_ver[1] = 0;
    s_sidebars_black[0] = s_sidebars_black[1] = false;
}

/* Paint the pillarbox area (everything outside the logical picture rect)
 * with the same dark slate as the status bar, instead of bare black. The
 * native video block covers nx in [nx0, nx0+out_w) and ny in [ny0, ny0+out_h);
 * its outside is the pillarbox left/right of the picture (logical x outside
 * [s_img_x0, s_img_x0+s_img_w)). We keep nx in [0,30) untouched because that
 * is the top status bar strip the overlay already paints. */
static void paint_sidebars_slate(uint8_t *dst)
{
#if BOARD_DISPLAY_LANDSCAPE
    int ny0 = (PANEL_H - s_img_x0 - s_img_w) & ~1;
    int end_y = ny0 + s_img_w;
    size_t x_off = (size_t)CARPLAY_STATUS_BAR_H * 3u;
    size_t x_len = (size_t)(PANEL_W - CARPLAY_STATUS_BAR_H) * 3u;
    for (int ny = 0; ny < PANEL_H; ny++) {
        if (ny >= ny0 && ny < end_y) {
            continue;   /* picture row */
        }
        uint8_t *p = dst + (size_t)ny * PANEL_W * 3u + x_off;
        for (size_t i = 0; i < x_len; i += 3) {
            p[i + 0] = SIDE_BG_B;   /* bytes are B,G,R in this framebuffer */
            p[i + 1] = SIDE_BG_G;
            p[i + 2] = SIDE_BG_R;
        }
    }
#else
    (void)dst;
#endif
}

/* Zone-tinted current value (same thresholds as hr_ui zone_of), amber MAX. */
static void hr_zone_color(unsigned bpm, uint8_t *r, uint8_t *g, uint8_t *b)
{
    unsigned pct = (unsigned)bpm * 100u / (unsigned)CONFIG_HR_MAX_BPM;
    if (pct >= 90)      { *r = 0xE5; *g = 0x48; *b = 0x4D; }
    else if (pct >= 80) { *r = 0xF0; *g = 0x7C; *b = 0x2A; }
    else if (pct >= 70) { *r = 0xE3; *g = 0xB4; *b = 0x17; }
    else if (pct >= 60) { *r = 0x4F; *g = 0x8D; *b = 0xF7; }
    else                { *r = 0x2F; *g = 0xBF; *b = 0x71; }
}

/* Big rate number for the side strip: 3 digits (each 10 wide at 2x => 30 px)
 * centred inside the 54 px strip, drawn in zone-tinted colour. */
static void overlay_hr_big(uint8_t *fb, unsigned bpm, uint8_t r, uint8_t g, uint8_t b)
{
    /* Big-number slot: ly 110..125, lx 800..852. Clear to slate first so a
     * changed value (e.g. 91 -> 84) does not leave stale pixels. */
    for (int lx = 800; lx < 852; lx++) {
        for (int ly = 110; ly < 126; ly++) {
            overlay_px(fb, lx, ly, SIDE_BG_R, SIDE_BG_G, SIDE_BG_B);
        }
    }
    char s[8];
    snprintf(s, sizeof(s), "%u", bpm);
    int len = (int)strlen(s);
    if (len > 3) len = 3;
    int lx0 = 800 + (54 - len * 10) / 2;   /* centre the digit run in the strip */
    int ly = 110;                          /* big-number block: 110..123 logical y */
    for (int i = 0; i < len; i++) {
        for (size_t gi = 0; gi < sizeof(s_glyph5) / sizeof(s_glyph5[0]); gi++) {
            if (s_glyph5[gi].c == s[i]) {
                for (int yy = 0; yy < 7; yy++) {
                    for (int xx = 0; xx < 5; xx++) {
                        if (s_glyph5[gi].rows[yy] & (1u << (4 - xx))) {
                            for (int sy = 0; sy < 2; sy++)
                                for (int sx = 0; sx < 2; sx++)
                                    overlay_px(fb, lx0 + i * 10 + xx * 2 + sx,
                                              ly + yy * 2 + sy, r, g, b);
                        }
                    }
                }
                break;
            }
        }
    }
}

/* Clear a logical side-strip row (ly..ly+14, lx 800..852) to slate before
 * drawing new text, so a changed value (e.g. "B47" -> "B63", "T530" ->
 * "T612") does not leave stale pixels from the old string. */
static void side_row_clear(uint8_t *fb, int ly)
{
    for (int lx = 800; lx < 852; lx++) {
        for (int y = ly; y < ly + 14; y++) {
            overlay_px(fb, lx, y, SIDE_BG_R, SIDE_BG_G, SIDE_BG_B);
        }
    }
}

/* Centre a string of `n` glyphs (12 px each) inside the 54 px strip. */
static int side_centred_lx(int n)
{
    return 800 + (54 - n * 12) / 2;
}

static void carplay_overlay_hr(uint8_t *fb)
{
#if BOARD_DISPLAY_LANDSCAPE
    int64_t now = esp_timer_get_time();
    if (now - s_hr_ov_read_us > 300000) {
        s_hr_ov_read_us = now;
        hr_client_snapshot(&s_hr_ov_snap);
    }
    bool live = (s_hr_ov_snap.state == HR_STATE_STREAMING && s_hr_ov_snap.bpm > 0);
    uint8_t zone_r, zone_g, zone_b;
    if (live) hr_zone_color(s_hr_ov_snap.bpm, &zone_r, &zone_g, &zone_b);
    else      { zone_r = 0x5B; zone_g = 0x6B; zone_b = 0x7C; }

    bool content_new = live != s_hr_ov_live ||
                       (live && s_hr_ov_snap.bpm != s_hr_ov_bpm) ||
                       (s_hr_ov_snap.max_bpm != s_hr_ov_max);
    if (content_new) s_hr_ov_version++;
    bool text_due = s_hr_ov_ver[s_fb_idx] != s_hr_ov_version;
    bool bars_due = !s_sidebars_black[s_fb_idx];

    /* --- "No phone" banner ----------------------------------------------
     * CarPlay pauses H.264 frames when the picture is static (static map,
     * idle music screen) - sometimes for 15-25 s. 10 s was still too short
     * and fired the banner on a healthy connection. 30 s covers the longest
     * plausible static-frame pause; a real USB unplug still surfaces within
     * 30 s. */
    int64_t since_frame = now - s_last_video_frame_us;
    bool no_phone = s_display_on && (s_last_video_frame_us == 0 || since_frame > 30000000);
    /* Only draw the banner once per "no phone" episode: the render task
     * gates on !s_no_phone_shown, so we just need to transition here. */
    bool banner_due = no_phone && !s_no_phone_shown;

    if (!fb || (!text_due && !bars_due && !banner_due)) return;
    s_hr_ov_bpm = live ? s_hr_ov_snap.bpm : 0;
    s_hr_ov_max = s_hr_ov_snap.max_bpm;
    s_hr_ov_live = live;
    /* Only compose into the back buffer (caller holds s_fb_mtx and has already
     * called fb_begin_frame()). Painting both buffers wrote into the one DPI
     * DMA was scanning and doubled the ~1.2 MB cache write-back on HR updates. */
    const int bi = s_fb_idx;
    uint8_t *dst = fb;
    {
        if (bars_due) {
            /* Pillarbox (logical x outside the 800 px picture) gets the dark
             * slate instead of bare black, including the right-hand 54 px
             * strip. paint_sidebars_slate() skips the picture rows and the
             * top 30 px status-bar strip. */
            paint_sidebars_slate(dst);
            s_sidebars_black[bi] = true;
        }
        overlay_clear(dst, 540, 758);
        char lbuf[10], mbuf[12];
        if (live) snprintf(lbuf, sizeof(lbuf), "HR %u", (unsigned)s_hr_ov_snap.bpm);
        else snprintf(lbuf, sizeof(lbuf), "HR --");
        if (s_hr_ov_snap.max_bpm > 0) snprintf(mbuf, sizeof(mbuf), "MAX %u", (unsigned)s_hr_ov_snap.max_bpm);
        else snprintf(mbuf, sizeof(mbuf), "MAX --");
        overlay_text(dst, 548, 8, lbuf, zone_r, zone_g, zone_b);
        overlay_text(dst, 656, 8, mbuf, 0xE3, 0xB4, 0x17);

        /* --- Side-strip widgets (logical lx in [800,854), ly in [30,480)) -
         * The strip is 54 px wide x 450 px tall - a vertical column. Spread
         * the 5 widgets evenly down it (~90 px pitch), each centred:
         *   ly  50..63    "HR"    caption (zone-tinted)
         *   ly 110..123   big rate number (3 digits, 2x, centred)
         *   ly 190..203   "BPM"   unit caption
         *   ly 260..273   "B47"   battery pill
         *   ly 330..343   "T530"  session timer                              */
        overlay_text(dst, side_centred_lx(2), 50, "HR", zone_r, zone_g, zone_b);
        overlay_hr_big(dst, live ? s_hr_ov_snap.bpm : 0, zone_r, zone_g, zone_b);
        overlay_text(dst, side_centred_lx(3), 190, "BPM", 0x9E, 0xB7, 0xC4);
        /* Battery pill: "B47" (snapshot.battery_pct; 0xFF = unknown). */
        char bbuf[8];
        if (s_hr_ov_snap.battery_pct != 0xFF) snprintf(bbuf, sizeof(bbuf), "B%u", (unsigned)s_hr_ov_snap.battery_pct);
        else snprintf(bbuf, sizeof(bbuf), "B--");
        side_row_clear(dst, 260);
        overlay_text(dst, side_centred_lx(3), 260, bbuf, 0x9E, 0xB7, 0xC4);
        /* Session duration pill: "T530" (connected_s, no colon - 4 glyphs). */
        char tbuf[16];
        unsigned secs = live ? s_hr_ov_snap.connected_s : 0;
        snprintf(tbuf, sizeof(tbuf), "T%u%02u", secs / 60u, secs % 60u);
        side_row_clear(dst, 330);
        overlay_text(dst, side_centred_lx(4), 330, tbuf, 0x9E, 0xB7, 0xC4);

        /* --- No-phone banner over the picture (logical 0..800 x 30..480) -- */
        if (banner_due) {
            /* Paint the banner slab area first (logical lx in [180,620),
             * ly in [210,270)) so stale framebuffer data does not show
             * through behind the text. */
            for (int lx = 180; lx < 620; lx++) {
                for (int ly = 210; ly < 270; ly++) {
                    overlay_px(dst, lx, ly, 0x1B, 0x24, 0x30);
                }
            }
            /* "NO PHONE" centered: 8 glyphs * 12 = 96 px, lx = (800-96)/2 = 352 */
            overlay_text(dst, 352, 220, "NO PHONE", 0xE5, 0x48, 0x4D);
            /* "CONNECT" sub-caption below, centered: 7 glyphs * 12 = 84 px */
            overlay_text(dst, 358, 244, "CONNECT", 0x9E, 0xB7, 0xC4);
            s_no_phone_shown = true;
        }

        /* Push CPU-written overlay/bar bytes to PSRAM before PPA/DMA uses them. */
        esp_cache_msync(dst, (size_t)PANEL_W * PANEL_H * 3u,
                        ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    }
    s_hr_ov_ver[bi] = s_hr_ov_version;
#else
    (void)fb;
#endif
}

/* Wait for the DPI refresh-done pulse so the previously flipped buffer is no
 * longer being scanned, then pick the other buffer as the composition target.
 * Caller must hold s_fb_mtx. */
static void fb_begin_frame(void)
{
    if (s_vsync_sem) {
        xSemaphoreTake(s_vsync_sem, pdMS_TO_TICKS(30));
    }
    s_fb_idx = 1 - s_front_fb;
}

static esp_err_t video_show_locked(const uint8_t *i420)
{
    /* Pace to one presentation per panel refresh (~51 Hz) and always compose
     * into the back buffer (the one NOT selected for the current/next scan), so
     * PPA never overwrites a framebuffer while the DPI DMA is reading it. */
    fb_begin_frame();
    /* A real frame made it this far: mark the stream alive and clear the
     * "no phone" banner flag so the overlay repaints clean slate. */
    s_last_video_frame_us = esp_timer_get_time();
    s_no_phone_shown = false;
    int64_t t0 = esp_timer_get_time();
    /* Pack the compact I420 into the 12bpp interleaved layout the PPA's YUV420
     * input expects (odd rows U Y Y, even rows V Y Y), then let the PPA do the
     * BT.601 YUV->RGB conversion and the scale in one hardware pass. The old
     * scalar i420_to_rgb() cost ~40ms/frame on core 0 and starved IDLE0; the
     * PIE-accelerated pack plus PPA is a small fraction of that.
     *
     * R/B order: the panel scans R and B swapped relative to the PPA output,
     * so feed the chroma planes swapped too (U<->V): a YUV picture with U and V
     * exchanged is the same picture with R and B exchanged (Y and G unchanged).
     * cp_i420_pack puts planes[1] on odd rows (Cb) and planes[2] on even rows
     * (Cr), so passing planes[2] as the "Cb" and planes[1] as the "Cr" gives
     * the hardware the swapped chroma it needs. */
    cp_i420 f = {
        .planes = { i420, i420 + (size_t)s_dec_w * s_dec_h,
                    i420 + (size_t)s_dec_w * s_dec_h * 5 / 4 },
        .stride = { s_dec_w, s_dec_w / 2, s_dec_w / 2 },
        .width = (unsigned)s_dec_w,
        .height = (unsigned)s_dec_h,
    };
    if (!cp_i420_pack(&f, s_packed, (size_t)s_dec_w * s_dec_h * 3 / 2, 0)) {
        return ESP_FAIL;
    }
    int64_t t1 = esp_timer_get_time();

    /* Uniform scale pre-truncated to the PPA's 1/16 step. Landscape writes into
     * the native 480x854 DPI buffer rotated 90 degrees; offsets are derived from
     * s_img_* so touch mapping and the rendered picture share one geometry. */
#if BOARD_DISPLAY_LANDSCAPE
    float sx = video_landscape_scale();             /* source width -> logical x */
    float sy = sx;                                  /* source height -> logical y */
    int nx0 = s_img_y0;
    int ny0 = PANEL_H - s_img_x0 - s_img_w;
#else
    float sx = trunc16((float)LCD_H_RES / s_dec_w);
    float sy = trunc16((float)LCD_V_RES / s_dec_h);
    int nx0 = (PANEL_W - (int)(sx * s_dec_w)) & ~1;
    int ny0 = ((PANEL_H - (int)(sy * s_dec_h)) / 2) & ~1;
#endif

    ppa_srm_oper_config_t srm = {
        .in = {
            .buffer = s_packed,
            .pic_w = s_dec_w,
            .pic_h = s_dec_h,
            .block_w = s_dec_w,
            .block_h = s_dec_h,
            .block_offset_x = 0,
            .block_offset_y = 0,
            .srm_cm = PPA_SRM_COLOR_MODE_YUV420,
            .yuv_range = PPA_COLOR_RANGE_LIMIT,
            .yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601,
        },
        .out = {
            .buffer = s_fb[s_fb_idx],
            .buffer_size = s_fb_size,
            .pic_w = PANEL_W,
            .pic_h = PANEL_H,
            /* Picture starts right after the status bar strip. Logical y maps
             * to native x (see the touch marker inverse), so the bar occupies
             * native x [0, CARPLAY_STATUS_BAR_H) and the picture the rest. */
            .block_offset_x = nx0,
            .block_offset_y = ny0,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB888,
        },
#if BOARD_DISPLAY_LANDSCAPE
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_90,
        .mirror_x = false,
#else
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
#endif
        .scale_x = sx,
        .scale_y = sy,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    static uint32_t dbg_frame = 0;
    bool dbg = dbg_frame++ < 3;
    if (dbg) ESP_LOGI(TAG, "show #%u conv=%lld us, calling ppa", (unsigned)dbg_frame,
                      (long long)(t1 - t0));
    esp_err_t err = ppa_do_scale_rotate_mirror(s_ppa, &srm);
    int64_t t2 = esp_timer_get_time();
    if (dbg) ESP_LOGI(TAG, "show #%u ppa=%lld us err=%d", (unsigned)dbg_frame,
                      (long long)(t2 - t1), (int)err);
    ESP_RETURN_ON_ERROR(err, TAG, "ppa srm failed");
    carplay_overlay_hr(s_fb[s_fb_idx]);
    /* The buffer already lives inside the DPI panel FB range, so draw_bitmap
     * only does a cache write-back and flips cur_fb_index at the next vsync. */
    err = esp_lcd_panel_draw_bitmap(s_panel, 0, 0, PANEL_W, PANEL_H, s_fb[s_fb_idx]);
    int64_t t3 = esp_timer_get_time();
    if (dbg) ESP_LOGI(TAG, "show #%u flip=%lld us err=%d", (unsigned)dbg_frame,
                      (long long)(t3 - t2), (int)err);
    ESP_RETURN_ON_ERROR(err, TAG, "flip failed");
    s_front_fb = s_fb_idx;
    s_t_conv += (uint32_t)(t1 - t0);
    s_t_ppa += (uint32_t)(t2 - t1);
    s_t_flip += (uint32_t)(t3 - t2);
    s_n_timed++;
    return ESP_OK;
}

static esp_err_t video_show(const uint8_t *i420)
{
    if (s_fb_mtx) xSemaphoreTake(s_fb_mtx, portMAX_DELAY);
    esp_err_t err = video_show_locked(i420);
    if (s_fb_mtx) xSemaphoreGive(s_fb_mtx);
    return err;
}

/* Runs on core 0: I420 slot -> RGB -> PPA scale -> DSI flip.
 * Drop queued older frames so we always render the newest picture and return
 * every stale slot to the decoder immediately; this keeps the decoder from
 * stalling on the slower CPU colour conversion. */
static void video_render_task(void *arg)
{
    (void)arg;
    uintptr_t slot = 0;
    while (1) {
        /* Wait up to 30 s for a frame. CarPlay pauses H.264 on static
         * screens for up to 25 s, so 10 s still fired the no-phone banner
         * on a healthy connection. 30 s covers the longest plausible
         * static-frame pause; a real USB unplug surfaces within 30 s. */
        if (xQueueReceive(s_q_filled, &slot, pdMS_TO_TICKS(30000)) != pdTRUE) {
            if (s_display_on && !s_no_phone_shown) {
                /* No video frame for 30 s. Paint only the banner area (not the
                 * whole panel) into the current back buffer, then flip. We do
                 * NOT repaint on every timeout - just once, marked by
                 * s_no_phone_shown - so when the phone reconnects, the next
                 * real video frame cleanly replaces the banner without
                 * fighting us. */
                if (s_fb_mtx) xSemaphoreTake(s_fb_mtx, portMAX_DELAY);
                fb_begin_frame();
                carplay_overlay_hr(s_fb[s_fb_idx]);
                esp_cache_msync(s_fb[s_fb_idx], (size_t)PANEL_W * PANEL_H * 3u,
                                ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
                esp_lcd_panel_draw_bitmap(s_panel, 0, 0, PANEL_W, PANEL_H, s_fb[s_fb_idx]);
                s_front_fb = s_fb_idx;
                if (s_fb_mtx) xSemaphoreGive(s_fb_mtx);
            }
            continue;
        }
        uintptr_t stale;
        while (xQueueReceive(s_q_filled, &stale, 0) == pdTRUE) {
            xQueueSend(s_q_free, &stale, 0);
        }
        esp_err_t err = ESP_OK;
        if (!s_display_on) {
            /* The desktop owns the panel: keep draining so the stream never
             * backs up, but do not touch the frame buffers. A fresh IDR is
             * requested when the panel comes back. */
            xQueueSend(s_q_free, &slot, portMAX_DELAY);
            continue;
        }
        err = video_show(s_i420[slot]);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "show failed: %s", esp_err_to_name(err));
        }
        xQueueSend(s_q_free, &slot, portMAX_DELAY);
    }
}

/* Periodic sanity read-back of the frame buffer PPA just wrote. The buffer is
 * always the panel's native portrait geometry (PANEL_W x PANEL_H), even when
 * the panel is being scanned in landscape via MADCTL. */
static void video_probe_fb(void)
{
    const uint8_t *fb = s_fb[s_front_fb];
    const uint8_t *mid = fb + ((size_t)(PANEL_H / 2) * PANEL_W + PANEL_W / 2) * 3;
    uint32_t sum = 0, nz = 0, n = 0;
    for (int y = 0; y < PANEL_H; y += 16) {
        const uint8_t *row = fb + (size_t)y * PANEL_W * 3;
        for (int x = 0; x < PANEL_W; x += 16) {
            uint32_t v = row[x * 3] + row[x * 3 + 1] + row[x * 3 + 2];
            sum += v;
            n++;
            if (v) {
                nz++;
            }
        }
    }
    /* corner samples in native coordinates (portrait buffer) */
    const uint8_t *tl = fb + ((size_t)92 * PANEL_W + 16) * 3;
    const uint8_t *tr = fb + ((size_t)92 * PANEL_W + 464) * 3;
    const uint8_t *bl = fb + ((size_t)777 * PANEL_W + 16) * 3;
    ESP_LOGI(TAG, "fb probe: mid=(%u,%u,%u) tl=(%u,%u,%u) tr=(%u,%u,%u) bl=(%u,%u,%u) nonblack=%u/%u avg=%u",
             mid[0], mid[1], mid[2], tl[0], tl[1], tl[2], tr[0], tr[1], tr[2], bl[0], bl[1], bl[2],
             (unsigned)nz, (unsigned)n, (unsigned)(sum / n));
}

static void video_task(void *arg)
{
    const uint32_t total = (uint32_t)(test_h264_end - test_h264_start);
    ESP_LOGI(TAG, "clip %s, %u bytes", CLIP_NAME, (unsigned)total);

    esp_h264_dec_cfg_sw_t cfg = {.pic_type = ESP_H264_RAW_FMT_I420};
    esp_h264_dec_handle_t dec = NULL;
    if (esp_h264_dec_sw_new(&cfg, &dec) != ESP_H264_ERR_OK) {
        ESP_LOGE(TAG, "decoder alloc failed");
        vTaskDelete(NULL);
        return;
    }
    esp_h264_dec_open(dec);
    esp_h264_dec_param_sw_handle_t param = NULL;
    esp_h264_dec_sw_get_param_hd(dec, &param);

    bool geo_ready = false;
    uint32_t frames = 0, errors = 0;
    int64_t t_start = esp_timer_get_time();
    int64_t t_report = t_start;

    while (1) {
        esp_h264_dec_in_frame_t in = {
            .raw_data.buffer = (uint8_t *)test_h264_start,
            .raw_data.len = total,
        };
        while (in.raw_data.len > 0) {
            esp_h264_dec_out_frame_t out = {0};
            int64_t td0 = esp_timer_get_time();
            esp_h264_err_t ret = esp_h264_dec_process(dec, &in, &out);
            int64_t td1 = esp_timer_get_time();
            if (ret != ESP_H264_ERR_OK) {
                if (errors++ < 5) {
                    ESP_LOGW(TAG, "decode err %d at offset %u", ret, (unsigned)(total - in.raw_data.len));
                }
                break;
            }
            if (in.consume == 0) {
                break;
            }
            in.raw_data.buffer += in.consume;
            in.raw_data.len -= in.consume;

            if (out.out_size == 0) {
                continue; /* SPS/PPS/SEI: no picture yet */
            }
            if (!geo_ready) {
                esp_h264_resolution_t res = {0};
                if (param && esp_h264_dec_get_resolution(param, &res) == ESP_H264_ERR_OK && res.width && res.height) {
                    video_geometry(res.width, res.height);
                } else {
                    video_geometry(480, 272);
                }
                geo_ready = true;
            }
            uintptr_t slot = 0;
            xQueueReceive(s_q_free, &slot, portMAX_DELAY);
            memcpy(s_i420[slot], out.outbuf, s_i420_size);
            xQueueSend(s_q_filled, &slot, portMAX_DELAY);
            s_t_dec += (uint32_t)(td1 - td0);
            frames++;

            int64_t now = esp_timer_get_time();
            if (now - t_report >= 2000000) {
                float fps = (float)frames * 1000000.0f / (float)(now - t_start);
                uint32_t n = s_n_timed ? s_n_timed : 1;
                ESP_LOGI(TAG, "frames=%u fps=%.1f err=%u heap_int=%u psram_free=%u | us/frame dec=%u conv=%u ppa=%u flip=%u",
                         (unsigned)frames, fps, (unsigned)errors,
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                         (unsigned)(s_t_dec / n), (unsigned)(s_t_conv / n),
                         (unsigned)(s_t_ppa / n), (unsigned)(s_t_flip / n));
                video_probe_fb();
                t_report = now;
                s_t_dec = s_t_conv = s_t_ppa = s_t_flip = s_n_timed = 0;
            }
        }
    }
}

/* Frames, macroblock arrays and code are all read in long runs from PSRAM, so the
 * L2 cache fetches the next line on a miss. 7% off each decoded frame (measured on
 * cp4x). The same on the L1 data cache made it slower. */
static void enable_cache_preload(void)
{
    const struct l1_dcache_l2_autoload_config config = {
        .gid = 0,
        .order = CACHE_AUTOLOAD_POSITIVE,
        .trigger = CACHE_AUTOLOAD_MISS_TRIGGER,
        .ena0 = 1, .ena1 = 0, .ena2 = 0, .ena3 = 0,
        .addr0 = SOC_EXTRAM_LOW,
        .size0 = SOC_EXTRAM_HIGH - SOC_EXTRAM_LOW,
        .addr1 = 0, .size1 = 0, .addr2 = 0, .size2 = 0, .addr3 = 0, .size3 = 0,
    };
    Cache_Config_L2_Cache_Autoload(&config);
    Cache_Enable_L2_Cache_Autoload();
}

static esp_err_t video_common_start(TaskFunction_t dec_task)
{
    ESP_RETURN_ON_ERROR(video_pipeline_init(), TAG, "pipeline init failed");
    enable_cache_preload();
    s_q_filled = xQueueCreate(VIDEO_I420_SLOTS, sizeof(uintptr_t));
    s_q_free = xQueueCreate(VIDEO_I420_SLOTS, sizeof(uintptr_t));
    ESP_RETURN_ON_FALSE(s_q_filled && s_q_free, ESP_ERR_NO_MEM, TAG, "queue create failed");
    for (uintptr_t i = 0; i < VIDEO_I420_SLOTS; i++) {
        xQueueSend(s_q_free, &i, 0);
    }
    /* Decoder priority 5 on core 1 (matches P4X-TINY h264_live): above LVGL
     * (prio 4) and touch_poll (prio 2), which otherwise steal core-1 slices
     * mid-GOP. TinyUSB/USB host tasks live on core 0 so priority 5 here does
     * not starve them. touch_poll shares prio 5 on core 1 so it never steals
     * CPU from CABAC parsing during screen changes.
     * OpenH264 High Profile + CABAC decode uses a deep call stack; 8 KiB
     * overflowed the stack guard on the first frame (MCAUSE 0x1b). */
    /* The decoder's 32 KiB stack lives in PSRAM. It has to: the USB host needs
     * its 16 KiB DMA transfer buffers from internal RAM when the iPhone
     * connects, and taking the stack internally first made usbmux_stream_start
     * fail with ESP_ERR_NO_MEM once BLE and the desktop were also up. */
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(dec_task, "video_dec", 32768, NULL, 5, NULL, 1,
                                                   MALLOC_CAP_SPIRAM);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "dec task create failed");
    /* Render stays on core 0. Running it beside the parser on core 1 was tried
     * and is worse: the parser and reconstruction pipeline is so tight that a
     * 2 ms conv + 8 ms PPA in front of it pushed cp_decoder_decode() to >1 s
     * per packet, the 16-deep stream queue overflowed, and the dropped packets
     * turned into H.264 errors (err=3, resets=4). On core 0 the prio-4 render
     * task fills the gaps the prio-6 reconstruction task leaves. */
    ok = xTaskCreatePinnedToCore(video_render_task, "video_render", 8192, NULL, 4, NULL, 0);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "render task create failed");
    return ESP_OK;
}

esp_err_t carplay_video_test_start(void)
{
    return video_common_start(video_task);
}

/* ---------------- AirPlay screen stream mode ---------------- */

/* Bounded low-latency queue: /info advertises 20 fps, steady CABAC decode is
 * ~28.7 ms/frame with headroom, so decode in order and let the render stage
 * display the newest I420 slot. Dropping individual P-frames mid-GOP broke the
 * H.264 reference chain (dsRefLost / "referencing pictures lost"), producing
 * split / torn pictures whenever the screen changed. Keep enough depth to
 * absorb short bursts, and if a drop is unavoidable, resync cleanly at the
 * next IDR instead of feeding P-frames with a missing reference. */
#define STREAM_Q_DEPTH 20
#define STREAM_KEEP_QUEUED 12
#define STREAM_MAX_AGE_US  600000
static QueueHandle_t s_q_stream;
static uint32_t s_feed_ok, s_feed_drop, s_evict;   /* diagnostics */
static uint32_t s_drop_idr;               /* packets dropped while waiting for an IDR */
static volatile bool s_need_idr;          /* decoder is waiting for an IDR */
static volatile bool s_force_resync;      /* input overflow: resync on next IDR */

bool carplay_video_needs_keyframe(void)
{
    return s_need_idr;
}

typedef struct {
    uint8_t *data;
    size_t len;
    int64_t feed_us;      /* enqueue timestamp for queue-latency measurement */
} stream_pkt_t;

void carplay_video_feed(const uint8_t *annexb, size_t len)
{
    if (!s_q_stream || !annexb || !len) return;
    uint8_t *buf = (uint8_t *)heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) return;
    memcpy(buf, annexb, len);
    stream_pkt_t pkt = { .data = buf, .len = len, .feed_us = esp_timer_get_time() };
    if (xQueueSend(s_q_stream, &pkt, 0) != pdTRUE) {
        /* Queue full: evict the OLDEST queued AU (never a fresh input frame)
         * so the decoder stays on live frames. A dropped AU breaks the
         * reference chain, so request a clean IDR resync instead of letting
         * OpenH264 decode P-frames against a lost reference (torn picture). */
        stream_pkt_t stale;
        if (xQueueReceive(s_q_stream, &stale, 0) == pdTRUE) {
            free(stale.data);
            s_evict++;
            s_need_idr = true;
            if (xQueueSend(s_q_stream, &pkt, 0) == pdTRUE) {
                s_feed_ok++;
                return;
            }
        }
        s_feed_drop++;
        free(pkt.data);
    } else {
        s_feed_ok++;
    }
}

/* Copy OpenH264's strided I420 planes into a compact I420 buffer. */
static void copy_i420_compact(const cp_i420 *f, uint8_t *dst)
{
    int w = (int)f->width, h = (int)f->height;
    int cw = w >> 1, ch = h >> 1;
    for (int y = 0; y < h; y++)
        memcpy(dst + (size_t)y * w, f->planes[0] + (size_t)y * f->stride[0], w);
    uint8_t *u = dst + (size_t)w * h;
    uint8_t *v = u + (size_t)(w * h) / 4;
    for (int y = 0; y < ch; y++) {
        memcpy(u + (size_t)y * cw, f->planes[1] + (size_t)y * f->stride[1], cw);
        memcpy(v + (size_t)y * cw, f->planes[2] + (size_t)y * f->stride[2], cw);
    }
}

/* Sink for the AirPlay screen stream: runs on the OpenH264 reconstruction task
 * (core 0), after the frame has been parsed and reconstructed. The decode task
 * (core 1) returns from cp_decoder_decode() as soon as the frame is queued, so
 * parsing and reconstruction overlap and the H.264 reference chain stays intact
 * (see the tab5_recon_worker_esp.h notes). Without a sink cp_decoder_decode()
 * drains the reconstruction queue after every frame, serialising the two cores
 * and breaking the asynchronous reference state. */
static void stream_sink(const cp_i420 *f, void *ctx)
{
    (void)ctx;
    if (!s_dec_w) {
        video_geometry(f->width, f->height);
        ESP_LOGI(TAG, "stream geometry %ux%u", f->width, f->height);
    }
    if ((int)f->width != s_dec_w || (int)f->height != s_dec_h) return;
    uintptr_t slot = 0;
    if (xQueueReceive(s_q_free, &slot, 0) == pdTRUE) {
        copy_i420_compact(f, s_i420[slot]);
        xQueueSend(s_q_filled, &slot, 0);
    }
}

/* True if the Annex B access unit contains an IDR slice (NAL type 5). */
static bool annexb_has_idr(const uint8_t *p, size_t size)
{
    for (size_t i = 0; i + 3 < size; i++) {
        if (p[i] || p[i + 1]) continue;
        size_t n = p[i + 2] == 1 ? 3 : (i + 4 < size && p[i + 2] == 0 && p[i + 3] == 1 ? 4 : 0);
        if (n && (p[i + n] & 0x1f) == 5) return true;
    }
    return false;
}

/* Runs on core 1: consume Annex B packets from the AirPlay screen stream.
 * iPhone sends High Profile + CABAC (profile_idc=100), which tinyH264 cannot
 * decode; OpenH264 2.6.0 portable handles it. */
static void video_stream_task(void *arg)
{
    (void)arg;
    cp_decoder *dec = cp_decoder_create(1280, 720);
    if (!dec) {
        ESP_LOGE(TAG, "OpenH264 decoder create failed");
        vTaskDelete(NULL);
        return;
    }
    cp_decoder_set_sink(dec, stream_sink, NULL);
    ESP_LOGI(TAG, "OpenH264 decoder ready");
    uint32_t frames = 0, errors = 0, resets = 0, pts = 0, dec_us_acc = 0, dec_pkts = 0, pendings = 0;
    uint32_t trimmed = 0, max_q = 0;
    uint32_t rf_prev = 0;   /* frames at the previous report, for the per-frame cost */
    int64_t t_report = esp_timer_get_time();
    /* After a decode error the decoder's reference state is broken and, worse,
     * a failed queued reconstruction latches tab5_recon_failed() so every later
     * call returns CP_DECODE_ERROR without decoding anything. cp4x rebuilds the
     * decoder and drops everything until the next IDR; do the same here. */
    bool need_idr = true;   /* the first packet must be an IDR */
    s_need_idr = true;
    int per_frame_log = 24;  /* diagnostics: log the first frames after reset */
    /* Periodic report; runs on every path (dropped / pending / decoded) so a
     * stream stuck in need_idr or PENDING still shows up in the log. */
#define STREAM_REPORT() do { \
        int64_t _now = esp_timer_get_time(); \
        if (_now - t_report >= 1000000) { \
            unsigned pd=0,du=0,pu=0,pc=0,dc=0,rw=0; \
            cp_decoder_get_timing(&pd,&du,&pu,&pc,&dc,&rw); \
            ESP_LOGI(TAG, "stream frames=%u err=%u pend=%u resets=%u trim=%u evict=%u dec_avg_us=%u feed_ok=%u feed_drop=%u q=%u max_q=%u heap_int=%u psram_free=%u", \
                     (unsigned)frames, (unsigned)errors, (unsigned)pendings, (unsigned)resets, \
                     (unsigned)trimmed, (unsigned)s_evict, \
                     dec_pkts ? (unsigned)(dec_us_acc / dec_pkts) : 0u, \
                     (unsigned)s_feed_ok, (unsigned)s_feed_drop, \
                     (unsigned)uxQueueMessagesWaiting(s_q_stream), (unsigned)max_q, \
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), \
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM)); \
            max_q = (unsigned)uxQueueMessagesWaiting(s_q_stream); \
            ESP_LOGI(TAG, "  timing pkt=%u param_drain=%u decode=%u post=%u pchg=%u drop_idr=%u recon_wait=%u", \
                     (unsigned)dec_pkts, pd, du, pu, pc, (unsigned)s_drop_idr, rw); \
            unsigned d2=0, fl=0; cp_decoder_get_tail_timing(&d2,&fl); \
            unsigned rwork=0, rstage=0; cp_decoder_get_recon_timing(&rwork,&rstage); \
            const unsigned df = frames - rf_prev; rf_prev = frames; \
            const unsigned mb = (unsigned)((s_dec_w / 16) * (s_dec_h / 16)); \
            ESP_LOGI(TAG, "  tail decode2=%u flush=%u recon_work=%u stage_wait=%u", d2, fl, rwork, rstage); \
            ESP_LOGI(TAG, "  cost %ux%u mb=%u frames/s=%u recon=%u us/frame=%u us/MB=%u", \
                     s_dec_w, s_dec_h, mb, df, rwork, df ? rwork / df : 0u, \
                     (df && mb) ? rwork / df / mb : 0u); \
            ESP_LOGI(TAG, "  render avg conv=%u ppa=%u flip=%u us shown=%u", \
                     s_n_timed ? s_t_conv / s_n_timed : 0u, \
                     s_n_timed ? s_t_ppa / s_n_timed : 0u, \
                     s_n_timed ? s_t_flip / s_n_timed : 0u, \
                     (unsigned)s_n_timed); \
            s_t_conv = s_t_ppa = s_t_flip = s_n_timed = 0; \
            video_probe_fb(); \
            dec_us_acc = 0; dec_pkts = 0; t_report = _now; \
        } \
    } while (0)

    while (1) {
        stream_pkt_t pkt;
        if (xQueueReceive(s_q_stream, &pkt, portMAX_DELAY) != pdTRUE) continue;
        /* s_need_idr is also set by carplay_video_set_display(true) when the
         * user comes back from the launcher. Sync it into the local state so
         * the next IDR actually resets the decoder and clears the flag;
         * otherwise session_task() keeps asking for an IDR every 350 ms
         * forever, flooding the decoder with expensive IDRs and dropping
         * fps from ~20 to ~13. */
        if (s_need_idr) need_idr = true;
        /* Desktop / NAV owns the panel: no point spending ~30-80 ms of CPU
         * decoding H.264 frames that video_render_task will immediately drop.
         * carplay_video_set_display(true) sets s_need_idr, so re-entering
         * CarPlay cleanly resyncs at the next IDR. */
        if (!s_display_on) {
            free(pkt.data);
            STREAM_REPORT();
            continue;
        }
        size_t pkt_len = pkt.len;
        bool is_idr = annexb_has_idr(pkt.data, pkt_len);
        unsigned q_now = (unsigned)uxQueueMessagesWaiting(s_q_stream);
        if (q_now > max_q) max_q = q_now;
        int64_t q_age_us = esp_timer_get_time() - pkt.feed_us;
        /* Only trim under real backlog. Every dropped AU creates a frame_num
         * gap; continuing to decode P-frames after a gap made OpenH264 lose
         * reference pictures and splice old blocks into the new frame ("花屏 /
         * 割裂" on screen changes). Once any AU is dropped, wait for the next
         * IDR and reset the decoder cleanly instead. */
        if (!is_idr && (q_now >= STREAM_KEEP_QUEUED + 1 || q_age_us > STREAM_MAX_AGE_US)) {
            unsigned to_drop = q_now > STREAM_KEEP_QUEUED ? q_now - STREAM_KEEP_QUEUED : 0;
            if (q_age_us > STREAM_MAX_AGE_US) to_drop++;
            while (to_drop--) {
                stream_pkt_t peek;
                if (xQueuePeek(s_q_stream, &peek, 0) != pdTRUE) break;
                /* Keep an IDR if it is the oldest queued frame: it is a clean
                 * refresh point for the decoder. */
                if (annexb_has_idr(peek.data, peek.len)) break;
                stream_pkt_t stale;
                if (xQueueReceive(s_q_stream, &stale, 0) != pdTRUE) break;
                free(stale.data);
                trimmed++;
                need_idr = true;
                s_need_idr = true;
            }
            if (q_age_us > STREAM_MAX_AGE_US * 2) {
                /* This AU itself is >800 ms old: skip it and wait for an IDR. */
                free(pkt.data);
                pkt.data = NULL;
                pkt_len = 0;
                trimmed++;
                need_idr = true;
                s_need_idr = true;
                STREAM_REPORT();
                continue;
            }
        }
        if (s_force_resync) {
            if (!is_idr) {
                need_idr = true;
                s_need_idr = true;
            }
            s_force_resync = false;
        }
        if (need_idr && !is_idr) {
            free(pkt.data);
            s_drop_idr++;
            STREAM_REPORT();
            continue;
        }
        if (need_idr && is_idr) {
            need_idr = false;
            s_need_idr = false;
            if (!cp_decoder_reset(dec)) {
                ESP_LOGE(TAG, "cp_decoder_reset failed");
            }
            cp_decoder_set_sink(dec, stream_sink, NULL);
            resets++;
            ESP_LOGI(TAG, "decoder reset, resuming at IDR");
        }
        uint8_t head[5] = {0};
        for (size_t i = 0; i < sizeof(head) && i < pkt_len; i++) head[i] = pkt.data[i];
        cp_i420 frame = {0};
        int64_t t_dec0 = esp_timer_get_time();
        cp_decode_result r = cp_decoder_decode(dec, pkt.data, pkt.len, pts++, &frame);
        int64_t dt = esp_timer_get_time() - t_dec0;
        dec_us_acc += (uint32_t)dt;
        dec_pkts++;
        if (per_frame_log > 0) {
            per_frame_log--;
            ESP_LOGI(TAG, "  frame %u len=%u idr=%d r=%d us=%d",
                     (unsigned)frames, (unsigned)pkt_len, (int)is_idr, (int)r, (int)dt);
        }
        free(pkt.data);
        if (r == CP_DECODE_ERROR) {
            errors++;
            if (errors < 5)
                ESP_LOGW(TAG, "stream decode err len=%u head=%02x %02x %02x %02x %02x",
                         (unsigned)pkt_len, head[0], head[1], head[2], head[3], head[4]);
            need_idr = true;
            s_need_idr = true;
        } else if (r == CP_DECODE_FRAME) {
            /* The sink (on the reconstruction task) copies the picture into an
             * I420 slot and hands it to the render task; the decode task does not
             * wait for it. */
            frames++;
        } else {
            pendings++;   /* PENDING: need more data */
        }
        STREAM_REPORT();
    }
#undef STREAM_REPORT
}

esp_err_t carplay_video_stream_start(void)
{
    s_q_stream = xQueueCreate(STREAM_Q_DEPTH, sizeof(stream_pkt_t));
    ESP_RETURN_ON_FALSE(s_q_stream, ESP_ERR_NO_MEM, TAG, "stream queue create failed");
    return video_common_start(video_stream_task);
}

void carplay_video_set_display(bool on)
{
    if (on) {
        /* Frames decoded while the desktop was up were never rendered, and the
         * reference chain may have drifted; start again from a keyframe. */
        s_need_idr = true;
        carplay_overlay_reset();
        s_display_on = true;
        /* Reset the stream-alive clock so the "no phone" banner fires after
         * 3 s even if a stale timestamp was left over from a previous run. */
        s_last_video_frame_us = 0;
        s_no_phone_shown = false;
    } else {
        s_display_on = false;
    }
    ESP_LOGI(TAG, "display %s", on ? "on (waiting for IDR)" : "off (desktop)");
}

bool carplay_video_display_on(void)
{
    return s_display_on;
}

/* Desktop path: paint a logical 854x480 RGB888 frame into the same native
 * 480x854 DPI frame buffers the video uses, with the IDENTICAL PPA 90-degree
 * rotation (rotation_angle=90, mirror_x=false). The ST7701 DPI video mode
 * always scans 480x854 regardless of MADCTL, so both the desktop and the video
 * must rotate their logical landscape frame into that geometry; letting LVGL
 * write 854-pixel rows straight into a 480-pixel-row buffer was the cause of
 * the diagonal-band / snow corruption. */
esp_err_t carplay_video_blit_rgb888(const uint8_t *rgb, int w, int h)
{
    if (!s_ppa || !rgb || w != LCD_H_RES || h != LCD_V_RES) {
        return ESP_ERR_INVALID_STATE;
    }
    /* LVGL just rendered into a PSRAM draw buffer; write it back before the
     * PPA hardware reads it. */
    size_t rgb_bytes = (size_t)w * h * 3;
    esp_cache_msync((void *)rgb, rgb_bytes, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);

    if (s_fb_mtx) xSemaphoreTake(s_fb_mtx, portMAX_DELAY);
    /* Just like video_show(), wait for refresh-done and compose into the back
     * buffer. Without this, a desktop<->CarPlay switch could let the PPA write
     * into the buffer DPI DMA is scanning, showing a split / torn frame. */
    fb_begin_frame();

    ppa_srm_oper_config_t srm = {
        .in = {
            .buffer = (void *)rgb,
            .pic_w = (uint32_t)w,
            .pic_h = (uint32_t)h,
            .block_w = (uint32_t)w,
            .block_h = (uint32_t)h,
            .block_offset_x = 0,
            .block_offset_y = 0,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB888,
        },
        .out = {
            .buffer = s_fb[s_fb_idx],
            .buffer_size = s_fb_size,
            .pic_w = PANEL_W,
            .pic_h = PANEL_H,
            .block_offset_x = 0,
            .block_offset_y = 0,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB888,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_90,
        .mirror_x = false,
        .scale_x = 1.0f,
        .scale_y = 1.0f,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    esp_err_t err = ppa_do_scale_rotate_mirror(s_ppa, &srm);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "desktop blit ppa failed: %s", esp_err_to_name(err));
    } else {
        err = esp_lcd_panel_draw_bitmap(s_panel, 0, 0, PANEL_W, PANEL_H, s_fb[s_fb_idx]);
        s_front_fb = s_fb_idx;
    }
    if (s_fb_mtx) xSemaphoreGive(s_fb_mtx);
    return err;
}

/* Touch polling task: reads the panel touch controller and reports the
 * points to the iPhone as a touchscreen HID device (AirPlay hidSendReport,
 * uuid "2a2a2a2a", see airplay_server_send_touch()). The controller gives
 * coordinates in the logical frame the video pipeline draws in (854x480
 * landscape, or 480x854 portrait without BOARD_DISPLAY_LANDSCAPE); the
 * report is scaled to the display size the iPhone renders for (the /info
 * widthPixels x heightPixels). A full report is sent on every state change
 * (down / move / up), with the release report carrying tip=0 for both slots.
 * A minimum interval only gates redundant reports: a real move is sent at
 * once so a CarPlay swipe tracks the finger without an artificial queue
 * delay. */
#define TOUCH_MIN_CONTACT_US    30000   /* min down->up interval (30 ms) */
#define TOUCH_HOLD_GRACE_US     25000   /* bridge 1-2 dropped CPT samples on hold */
#define TOUCH_MOVE_DEADZONE     2       /* HID px (of 640x360) jitter deadzone */
#define TOUCH_DRAG_SLOP         8       /* HID px before a tap can become a drag */
#define TOUCH_DRAG_SLOP_US      180000  /* long press (>180ms) enables drag tracking */
#define TOUCH_MOVE_INTERVAL_US  8000    /* cap drag reports to <=125 Hz; down/up immediate */
#define TOUCH_POLL_MS           5       /* full rate while a finger is active */
#define TOUCH_POLL_MS_IDLE      10      /* half the I2C CPU load when nobody is touching */
#define TOUCH_FAST_TAIL_US      200000  /* stay at 5 ms for 200 ms after release */
/* /info display space: must match tools/make_info_plist.py --w/--h. */
#define TOUCH_HID_W             640
#define TOUCH_HID_H             360

static inline uint16_t touch_hid_x(uint16_t lx)
{
    int rel = (int)lx - s_img_x0;
    if (rel < 0) rel = 0;
    if (rel >= s_img_w) rel = s_img_w - 1;
    uint32_t v = (uint32_t)rel * TOUCH_HID_W / (uint32_t)(s_img_w > 0 ? s_img_w : 1);
    return (uint16_t)(v < TOUCH_HID_W ? v : TOUCH_HID_W - 1);
}
static inline uint16_t touch_hid_y(uint16_t ly)
{
    int rel = (int)ly - s_img_y0;
    if (rel < 0) rel = 0;
    if (rel >= s_img_h) rel = s_img_h - 1;
    uint32_t v = (uint32_t)rel * TOUCH_HID_H / (uint32_t)(s_img_h > 0 ? s_img_h : 1);
    return (uint16_t)(v < TOUCH_HID_H ? v : TOUCH_HID_H - 1);
}

static void video_touch_task(void *arg)
{
    (void)arg;
    if (!board_touch_available()) {
        ESP_LOGI(TAG, "touch: controller not present, polling task exiting");
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "touch: low-latency polling started (%d/%dms, prio 5, picture %dx%d at (%d,%d) -> hid %dx%d)",
             TOUCH_POLL_MS, TOUCH_POLL_MS_IDLE,
             s_img_w, s_img_h, s_img_x0, s_img_y0, TOUCH_HID_W, TOUCH_HID_H);

    board_touch_point_t pts[1];
    uint16_t last_x = 0, last_y = 0;   /* last position sent to iPhone */
    uint16_t down_x = 0, down_y = 0;   /* touch-down position (tap anchor) */
    uint16_t max_disp = 0;             /* max displacement from down in this gesture */
    bool drag_mode = false;            /* false until touch slop is exceeded */
    bool last_sent_down = false;       /* is a contact currently reported down to iPhone? */
    uint8_t touch_id = 0;
    int64_t last_send_us = 0, last_raw_us = 0, contact_start_us = 0;
    bool prev_down_flag = false;       /* raw edge flag for status bar / desktop */

    /* Gesture + timing telemetry (no per-sample UART spam on the hot path). */
    uint32_t n_sample = 0, n_mv = 0, n_grace = 0;
    uint32_t send_us_sum = 0, send_us_max = 0, i2c_us_max = 0, loop_gap_max = 0;
    int64_t prev_loop_us = esp_timer_get_time();
    int64_t last_active_us = 0;        /* last time a contact was seen */
    TickType_t last_wake = xTaskGetTickCount();

    for (;;) {
        /* CPT has no INT line, so this task must poll I2C continuously. At
         * priority 8 on core 1 a 5 ms poll (~1.2 ms I2C) stole ~24% of the
         * H.264 decoder's CPU even when idle. Drop to 10 ms when no finger is
         * active, and go back to 5 ms while touching (+200 ms tail). */
        bool fast_poll = (esp_timer_get_time() - last_active_us) < TOUCH_FAST_TAIL_US;
        vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(fast_poll ? TOUCH_POLL_MS : TOUCH_POLL_MS_IDLE));
        const int64_t now_us = esp_timer_get_time();
        const uint32_t gap = (uint32_t)(now_us - prev_loop_us);
        if (gap > loop_gap_max) loop_gap_max = gap;
        prev_loop_us = now_us;

        memset(pts, 0, sizeof(pts));
        const int64_t ti0 = esp_timer_get_time();
        bool raw_down = board_touch_read(pts, 1);   /* single-finger report; pts[1..] never exist */
        uint32_t i2c_us = (uint32_t)(esp_timer_get_time() - ti0);
        if (i2c_us > i2c_us_max) i2c_us_max = i2c_us;
        uint16_t raw_lx = raw_down ? pts[0].x : 0;
        uint16_t raw_ly = raw_down ? pts[0].y : 0;
        bool raw_strength = raw_down && pts[0].strength;
        if (!raw_strength) raw_down = false;
        if (raw_down || last_sent_down) last_active_us = now_us;

        /* Screens other than CarPlay: make sure iPhone never keeps an
         * unreleased contact, then feed LVGL. */
        if (!ui_shell_carplay_visible()) {
            if (last_sent_down) {
                airplay_server_send_touch_up(touch_id, last_x, last_y);
                last_sent_down = false;
                drag_mode = false;
            }
            static uint16_t desk_x = 0, desk_y = 0;
            static int64_t desk_contact_us = 0;
            bool desk_down = raw_down;
            if (raw_down) {
                if (!prev_down_flag) desk_contact_us = now_us;
                desk_x = raw_lx;
                desk_y = raw_ly;
            } else if (prev_down_flag && (now_us - desk_contact_us) < TOUCH_MIN_CONTACT_US) {
                desk_down = true;
            }
            ui_shell_touch_feed(desk_x, desk_y, desk_down);
            ui_shell_service();
            prev_down_flag = desk_down;
            continue;
        }

        /* Top status bar: way back to launcher. Release any CarPlay contact
         * FIRST (the old code continued without sending release -> stuck
         * phantom finger on iPhone for the rest of the session). */
        if (raw_down && raw_ly < CARPLAY_STATUS_BAR_H) {
            if (last_sent_down) {
                airplay_server_send_touch_up(touch_id, last_x, last_y);
                last_sent_down = false;
                drag_mode = false;
            }
            if (!prev_down_flag) ui_shell_show_launcher();
            prev_down_flag = true;
            continue;
        }

        /* When the controller has no fresh report (hold grace / min contact),
         * keep the last sent position. Computing HID coords from raw_lx=0
         * produced a bogus (0,0) jump on every tap -> iPhone saw a swipe. */
        const uint16_t cur_x = raw_down ? touch_hid_x(raw_lx) : last_x;
        const uint16_t cur_y = raw_down ? touch_hid_y(raw_ly) : last_y;
        if (last_sent_down && raw_down && !drag_mode) {
            unsigned ddx = cur_x > down_x ? (unsigned)(cur_x - down_x) : (unsigned)(down_x - cur_x);
            unsigned ddy = cur_y > down_y ? (unsigned)(cur_y - down_y) : (unsigned)(down_y - cur_y);
            unsigned disp = ddx > ddy ? ddx : ddy;
            if (disp > max_disp) max_disp = (uint16_t)disp;
        }
        int eff_n = 0;
        if (raw_down) {
            eff_n = 1;
            last_raw_us = now_us;
        } else if (last_sent_down &&
                   ((now_us - last_raw_us) < TOUCH_HOLD_GRACE_US ||
                    (now_us - contact_start_us) < TOUCH_MIN_CONTACT_US)) {
            eff_n = 1;
            n_grace++;
        }

        if (eff_n > 0) n_sample++;

        if (!last_sent_down && eff_n == 1) {
            /* Touch-down: never throttled. */
            touch_id = (touch_id == 1) ? 2 : 1;
            contact_start_us = now_us;
            down_x = cur_x; down_y = cur_y;
            max_disp = 0;
            drag_mode = false;
            uint16_t tx[2] = { cur_x, 0 }, ty[2] = { cur_y, 0 };
            int64_t ts0 = esp_timer_get_time();
            bool ok = airplay_server_send_touch(touch_id, tx, ty, 1);
            uint32_t dus = (uint32_t)(esp_timer_get_time() - ts0);
            send_us_sum += dus;
            if (dus > send_us_max) send_us_max = dus;
            last_send_us = now_us;
            if (ok) {
                last_x = cur_x; last_y = cur_y;
                last_sent_down = true;
            }
        } else if (last_sent_down && eff_n == 0) {
            /* Release: TCP is reliable, send ONCE (was twice + 5 ms sleep). */
            int64_t ts0 = esp_timer_get_time();
            airplay_server_send_touch_up(touch_id, last_x, last_y);
            uint32_t dus = (uint32_t)(esp_timer_get_time() - ts0);
            send_us_sum += dus;
            if (dus > send_us_max) send_us_max = dus;
            last_send_us = now_us;
            last_sent_down = false;

            /* One compact summary line AFTER release is on the wire. */
            ESP_LOGI(TAG, "touch: gesture dur=%lldms start=(%u,%u) max_disp=%u drag=%d mv=%u grace=%u i2c_max=%uus send_avg=%uus send_max=%uus loop_gap_max=%uus",
                     (long long)((now_us - contact_start_us) / 1000),
                     (unsigned)down_x, (unsigned)down_y, (unsigned)max_disp, (int)drag_mode,
                     (unsigned)n_mv, (unsigned)n_grace, (unsigned)i2c_us_max,
                     n_sample ? (unsigned)(send_us_sum / (n_mv + 2)) : 0u,
                     (unsigned)send_us_max, (unsigned)loop_gap_max);
            n_sample = n_mv = n_grace = 0;
            send_us_sum = send_us_max = i2c_us_max = 0;
            loop_gap_max = 0;
            max_disp = 0;
            drag_mode = false;
        } else if (last_sent_down && eff_n == 1) {
            if (!drag_mode && raw_down) {
                unsigned ddx = cur_x > down_x ? (unsigned)(cur_x - down_x) : (unsigned)(down_x - cur_x);
                unsigned ddy = cur_y > down_y ? (unsigned)(cur_y - down_y) : (unsigned)(down_y - cur_y);
                unsigned disp = ddx > ddy ? ddx : ddy;
                if (disp > max_disp) max_disp = (uint16_t)disp;
                /* Touch slop: a tap's first-sample jitter (<8 HID px within
                 * 180 ms) is NOT sent as a move, so release happens at the
                 * down coordinate and iPhone can never mistake it for a swipe.
                 * A real drag only waits ~8 px (~10 logical px) to start, then
                 * tracks at full 125 Hz / 2 px deadzone. */
                if (disp >= TOUCH_DRAG_SLOP || (now_us - contact_start_us) >= TOUCH_DRAG_SLOP_US) {
                    drag_mode = true;
                } else {
                    prev_down_flag = raw_down;
                    continue;
                }
            }
            int dx = (int)cur_x - (int)last_x;
            int dy = (int)cur_y - (int)last_y;
            if (dx < 0) dx = -dx;
            if (dy < 0) dy = -dy;
            if ((dx >= TOUCH_MOVE_DEADZONE || dy >= TOUCH_MOVE_DEADZONE) &&
                (now_us - last_send_us) >= TOUCH_MOVE_INTERVAL_US) {
                /* Position-based coalescing: compare against last SENT point,
                 * so if finger stops the final step still goes out on time. */
                uint16_t tx[2] = { cur_x, 0 }, ty[2] = { cur_y, 0 };
                int64_t ts0 = esp_timer_get_time();
                bool ok = airplay_server_send_touch(touch_id, tx, ty, 1);
                uint32_t dus = (uint32_t)(esp_timer_get_time() - ts0);
                send_us_sum += dus;
                if (dus > send_us_max) send_us_max = dus;
                last_send_us = now_us;
                if (ok) {
                    last_x = cur_x; last_y = cur_y;
                    n_mv++;
                }
            }
        }
        prev_down_flag = raw_down;
    }
}

esp_err_t carplay_touch_start(void)
{
    /* Priority 8 (above LVGL 4 and OpenH264 parser 5 on core 1): touch sampling
     * must not be starved mid-drag by decode slices. Each poll is ~1 ms of I2C
     * every 5 ms (~20% worst case), stack stays 4 KB internal RAM. */
    /* Same priority as video_dec (5) on core 1: an 8 preempted CABAC decoding
     * for ~1.5 ms every 5 ms (~30% of core 1) right when the screen is changing
     * and frame rate matters most. At equal priority the 5 ms period still
     * wakes touch promptly while decode gets the remaining CPU. */
    BaseType_t ok = xTaskCreatePinnedToCore(video_touch_task, "touch_poll", 4096, NULL, 5, NULL, 1);
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
