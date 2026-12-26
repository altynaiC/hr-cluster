#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "nav_client.h"
#include "nav_map.h"
#include "hr_client.h"
#include "nav_ui.h"

/* Logical landscape frame 854x480. Full-screen vector map (from the phone's
 * BikeHud map frames) with a turn-by-turn HUD card on the left, a top bar
 * (status / clock / heart rate) and a bottom bar (speed / remaining). */

#define SCREEN_W   854
#define SCREEN_H   480
#define MAP_MPP    1.0f          /* metres per pixel */
#define TOP_H      92            /* wide top status bar height */

#define COL_BG     0x0B1016
#define COL_PANEL  0x0D1219
#define COL_CARD   0x10161F
#define COL_EDGE   0x2A3646
#define COL_TEXT   0xE6EDF5
#define COL_DIM    0x8FA0B4
#define COL_ACCENT 0x4F9DFF
#define COL_HR     0xFF5A6E

#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
#define COL_BG_565 RGB565(0x0B, 0x10, 0x16)

static const char *TAG = "nav_ui";

static lv_obj_t *s_scr;
static lv_obj_t *s_canvas;
static lv_obj_t *s_arrow_lbl;
static lv_obj_t *s_road_lbl;
static lv_obj_t *s_dist_lbl;
static lv_obj_t *s_speed_lbl;
static lv_obj_t *s_time_lbl;
static lv_obj_t *s_hr_lbl;
/* Top-bar remaining distance / ETA: large numeric value + small unit label.
 * Keeping units in separate 16 px labels lets 3+ digit values (123.4 / 123)
 * fit inside the fixed column without overlapping the separators. */
static lv_obj_t *s_remain_num_lbl;
static lv_obj_t *s_remain_unit_lbl;
static lv_obj_t *s_eta_num_lbl;
static lv_obj_t *s_eta_unit_lbl;
static lv_obj_t *s_hint_lbl;

static uint16_t *s_buf;

/* Montserrat 28 with a custom 28 px CJK font (nav_cjk_28: Noto Sans SC (OFL)
 * GB2312 level-1 + punctuation + ASCII, 2bpp RLE) as glyph fallback, so
 * Chinese road names / hints render at the same visual size as the Latin
 * labels. s_road_lbl / s_hint_lbl use nav_cjk_28 directly. */
LV_FONT_DECLARE(nav_cjk_28)
LV_FONT_DECLARE(nav_heart_24)
static lv_font_t s_font28;

/* Map redraw bookkeeping. */
static bool s_map_drawn;
static bool s_bg_filled;
static uint32_t s_drawn_ver;
static bool s_drawn_night;
static double s_drawn_lat, s_drawn_lng;
static float s_drawn_bearing;
static int64_t s_last_draw_us;

static const char *turn_arrow(uint8_t icon)
{
    switch (icon) {
    case 0: return LV_SYMBOL_UP;
    case 1: return LV_SYMBOL_LEFT;
    case 2: return LV_SYMBOL_RIGHT;
    case 3: return LV_SYMBOL_LEFT " " LV_SYMBOL_UP;
    case 4: return LV_SYMBOL_RIGHT " " LV_SYMBOL_UP;
    case 5: return LV_SYMBOL_LOOP;
    case 6: return LV_SYMBOL_REFRESH;
    case 7: return LV_SYMBOL_HOME;
    case 8: return LV_SYMBOL_PLAY;
    default: return "--";
    }
}

static void set_text(lv_obj_t *lbl, const char *txt)
{
    const char *cur = lv_label_get_text(lbl);
    if (cur != NULL && strcmp(cur, txt) == 0) {
        return;
    }
    lv_label_set_text(lbl, txt);
}

static void fill_bg(void)
{
    if (s_buf == NULL) return;
    uint32_t total = (uint32_t)SCREEN_W * SCREEN_H;
    for (uint32_t i = 0; i < total; i++) {
        s_buf[i] = COL_BG_565;
    }
    s_bg_filled = true;
    s_map_drawn = false;
    lv_obj_invalidate(s_canvas);
}

static void nav_ui_refresh(lv_timer_t *timer)
{
    (void)timer;
    /* Only do work while the NAV screen is on display: rasterising the map is
     * the expensive part and must not run behind the launcher / CarPlay / HR
     * pages. The next tick after switching to NAV repaints everything. */
    if (lv_screen_active() != s_scr) {
        return;
    }
    nav_snapshot_t n;
    nav_client_snapshot(&n);
    hr_snapshot_t hr;
    hr_client_snapshot(&hr);

    bool linked = nav_client_phone_connected();
    bool live = linked && n.valid;
    bool has_route = live && n.turn_icon != 0xFF;

    nav_map_info_t mi;
    nav_map_info(&mi);
    bool have_map = linked && mi.valid;

    if (!have_map) {
        set_text(s_hint_lbl, linked ? "已连接 等待地图数据" : "等待手机连接");
        lv_obj_remove_flag(s_hint_lbl, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_hint_lbl, LV_OBJ_FLAG_HIDDEN);
    }

    set_text(s_arrow_lbl, has_route ? turn_arrow(n.turn_icon) : "--");
    set_text(s_road_lbl,
             has_route ? (n.road_name[0] ? n.road_name : "沿路线行驶")
                       : (live ? "无导航路线" : "-"));

    char dbuf[24];
    if (!has_route) {
        snprintf(dbuf, sizeof(dbuf), "--");
    } else if (n.next_dist_m >= 1000) {
        snprintf(dbuf, sizeof(dbuf), "%u.%u km", (unsigned)(n.next_dist_m / 1000),
                 (unsigned)((n.next_dist_m % 1000) / 100));
    } else {
        snprintf(dbuf, sizeof(dbuf), "%u m", (unsigned)n.next_dist_m);
    }
    set_text(s_dist_lbl, dbuf);

    char sbuf[16];
    if (live) {
        snprintf(sbuf, sizeof(sbuf), "%u", (unsigned)n.speed_kmh);
    } else {
        snprintf(sbuf, sizeof(sbuf), "--");
    }
    set_text(s_speed_lbl, sbuf);

    char rbuf[24], runit[8], ebuf[16];
    if (has_route) {
        if (n.remain_m >= 100000) {
            snprintf(rbuf, sizeof(rbuf), "%u", (unsigned)(n.remain_m / 1000));
            snprintf(runit, sizeof(runit), "km");
        } else if (n.remain_m >= 1000) {
            snprintf(rbuf, sizeof(rbuf), "%u.%u", (unsigned)(n.remain_m / 1000),
                     (unsigned)((n.remain_m % 1000) / 100));
            snprintf(runit, sizeof(runit), "km");
        } else {
            snprintf(rbuf, sizeof(rbuf), "%u", (unsigned)n.remain_m);
            snprintf(runit, sizeof(runit), "m");
        }
        snprintf(ebuf, sizeof(ebuf), "%u", (unsigned)n.eta_min);
    } else {
        rbuf[0] = '\0'; runit[0] = '\0'; ebuf[0] = '\0';
    }
    set_text(s_remain_num_lbl, rbuf);
    set_text(s_remain_unit_lbl, runit);
    set_text(s_eta_num_lbl, ebuf);
    set_text(s_eta_unit_lbl, has_route ? "min" : "");

    char tbuf[12];
    if (live) {
        snprintf(tbuf, sizeof(tbuf), "%02u:%02u", (unsigned)n.hour, (unsigned)n.minute);
    } else {
        snprintf(tbuf, sizeof(tbuf), "--:--");
    }
    set_text(s_time_lbl, tbuf);

    char hbuf[16];
    if (hr.state == HR_STATE_STREAMING && hr.bpm > 0) {
        snprintf(hbuf, sizeof(hbuf), "%u", (unsigned)hr.bpm);
    } else {
        snprintf(hbuf, sizeof(hbuf), "--");
    }
    set_text(s_hr_lbl, hbuf);

    /* --- map --- */
    if (!have_map) {
        if (s_map_drawn || !s_bg_filled) {
            fill_bg();
        }
        return;
    }

    double vlat, vlng;
    float bearing;
    if (live && n.lat_e7 != 0 && n.lng_e7 != 0) {
        vlat = (double)n.lat_e7 / 1e7;
        vlng = (double)n.lng_e7 / 1e7;
        bearing = (float)n.bearing_d10 / 10.0f;
    } else {
        vlat = mi.lat;
        vlng = mi.lng;
        bearing = 0.0f;
    }
    bool night = live && (n.flags & 0x01) != 0;

    int64_t now = esp_timer_get_time();
    bool need = !s_map_drawn || mi.version != s_drawn_ver || night != s_drawn_night;
    if (!need) {
        float db = fabsf(bearing - s_drawn_bearing);
        if (db > 180.0f) db = 360.0f - db;
        double dlat = (vlat - s_drawn_lat) * 110540.0;
        double dlng = (vlng - s_drawn_lng) * 111320.0 * cos(vlat * M_PI / 180.0);
        double moved = sqrt(dlat * dlat + dlng * dlng);
        need = db > 1.5f || moved > 2.0;
    }
    /* Cap redraws at 4 Hz so the LVGL task stays responsive. */
    if (need && (now - s_last_draw_us) >= 250000) {
        nav_map_view_t v = {
            .width = SCREEN_W,
            .height = SCREEN_H,
            .cx = SCREEN_W / 2,
            .cy = SCREEN_H / 2,
            .viewer_lat = vlat,
            .viewer_lng = vlng,
            .bearing_deg = bearing,
            .mpp = MAP_MPP,
            .night = night,
        };
        if (nav_map_render(s_buf, &v)) {
            lv_obj_invalidate(s_canvas);
            s_map_drawn = true;
            s_bg_filled = true;
            s_drawn_ver = mi.version;
            s_drawn_night = night;
            s_drawn_lat = vlat;
            s_drawn_lng = vlng;
            s_drawn_bearing = bearing;
            s_last_draw_us = now;
        }
    }
}

static lv_obj_t *make_panel(lv_obj_t *parent, int x, int y, int w, int h, int radius, int border)
{
    lv_obj_t *p = lv_obj_create(parent);
    lv_obj_set_pos(p, x, y);
    lv_obj_set_size(p, w, h);
    lv_obj_set_style_bg_color(p, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(p, 225, 0);
    lv_obj_set_style_radius(p, radius, 0);
    lv_obj_set_style_border_width(p, border, 0);
    lv_obj_set_style_border_color(p, lv_color_hex(COL_EDGE), 0);
    lv_obj_set_style_pad_all(p, 0, 0);
    lv_obj_remove_flag(p, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(p, LV_OBJ_FLAG_CLICKABLE);
    return p;
}

static void make_sep(lv_obj_t *parent, int x)
{
    lv_obj_t *s = lv_obj_create(parent);
    lv_obj_set_pos(s, x, 24);
    lv_obj_set_size(s, 2, 44);
    lv_obj_set_style_bg_color(s, lv_color_hex(COL_EDGE), 0);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s, 0, 0);
    lv_obj_set_style_radius(s, 1, 0);
    lv_obj_set_style_pad_all(s, 0, 0);
    lv_obj_remove_flag(s, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s, LV_OBJ_FLAG_CLICKABLE);
}

/* One top-bar metric = large 36 px number + small 16 px unit, bottom-aligned
 * so the unit sits on the number's baseline instead of inflating the width. */
static lv_obj_t *make_metric(lv_obj_t *parent, uint32_t num_color,
                             lv_obj_t **num_out, lv_obj_t **unit_out)
{
    lv_obj_t *grp = lv_obj_create(parent);
    lv_obj_set_style_bg_opa(grp, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(grp, 0, 0);
    lv_obj_set_style_pad_all(grp, 0, 0);
    lv_obj_remove_flag(grp, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(grp, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(grp, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(grp, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(grp, 3, 0);

    *num_out = lv_label_create(grp);
    lv_label_set_text(*num_out, "");
    lv_obj_set_style_text_color(*num_out, lv_color_hex(num_color), 0);
    lv_obj_set_style_text_font(*num_out, &lv_font_montserrat_36, 0);

    *unit_out = lv_label_create(grp);
    lv_label_set_text(*unit_out, "");
    lv_obj_set_style_text_color(*unit_out, lv_color_hex(COL_DIM), 0);
    lv_obj_set_style_text_font(*unit_out, &lv_font_montserrat_16, 0);
    return grp;
}

esp_err_t nav_ui_create(lv_display_t *disp)
{
    (void)disp;

    s_font28 = lv_font_montserrat_28;
    s_font28.fallback = &nav_cjk_28;

    s_buf = heap_caps_malloc((size_t)SCREEN_W * SCREEN_H * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(s_buf != NULL, ESP_ERR_NO_MEM, TAG, "no map framebuffer");

    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);

    /* Map canvas fills the screen; overlay panels are added on top. */
    s_canvas = lv_canvas_create(s_scr);
    lv_canvas_set_buffer(s_canvas, s_buf, SCREEN_W, SCREEN_H, LV_COLOR_FORMAT_RGB565);
    lv_obj_set_pos(s_canvas, 0, 0);
    lv_obj_remove_flag(s_canvas, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(s_canvas, LV_OBJ_FLAG_CLICKABLE);
    fill_bg();

    /* Wide top bar (behind ui_shell's HOME button, 116x52 at 10,20):
     * speed | remaining distance + ETA | clock | heart rate, all large
     * enough to read while riding. */
    lv_obj_t *top = make_panel(s_scr, 0, 0, SCREEN_W, TOP_H, 0, 0);
    lv_obj_set_style_bg_color(top, lv_color_hex(COL_PANEL), 0);
    lv_obj_set_style_bg_opa(top, 240, 0);

    /* Column geometry (measured with Montserrat 36/48 advances):
     *   speed 136..276 | sep 286 | remain 294..582 | sep 590 |
     *   clock 604..700 | sep 712 | HR ..846
     * Every column is a fixed box with centred content, so the separators
     * never drift when the text width changes. */
    s_speed_lbl = lv_label_create(top);
    lv_label_set_text(s_speed_lbl, "--");
    lv_obj_set_style_text_color(s_speed_lbl, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_font(s_speed_lbl, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_align(s_speed_lbl, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_width(s_speed_lbl, 92);
    lv_obj_align(s_speed_lbl, LV_ALIGN_LEFT_MID, 136, 0);

    lv_obj_t *unit = lv_label_create(top);
    lv_label_set_text(unit, "km/h");
    lv_obj_set_style_text_color(unit, lv_color_hex(COL_DIM), 0);
    lv_obj_set_style_text_font(unit, &lv_font_montserrat_16, 0);
    lv_obj_align(unit, LV_ALIGN_LEFT_MID, 232, 16);

    make_sep(top, 286);

    lv_obj_t *rem = lv_obj_create(top);
    lv_obj_set_pos(rem, 294, 0);
    lv_obj_set_size(rem, 288, TOP_H);
    lv_obj_set_style_bg_opa(rem, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(rem, 0, 0);
    lv_obj_set_style_pad_all(rem, 0, 0);
    lv_obj_remove_flag(rem, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(rem, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(rem, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(rem, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(rem, 14, 0);

    make_metric(rem, COL_TEXT, &s_remain_num_lbl, &s_remain_unit_lbl);
    make_metric(rem, COL_DIM,  &s_eta_num_lbl,    &s_eta_unit_lbl);

    make_sep(top, 590);

    s_time_lbl = lv_label_create(top);
    lv_label_set_text(s_time_lbl, "--:--");
    lv_obj_set_style_text_color(s_time_lbl, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_font(s_time_lbl, &lv_font_montserrat_36, 0);
    lv_obj_set_style_text_align(s_time_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_time_lbl, 96);
    lv_obj_align(s_time_lbl, LV_ALIGN_LEFT_MID, 604, 0);

    make_sep(top, 712);

    /* Red heart glyph from the 24 px nav_heart_24 font (same text-rendering
     * path as every other label, so no image decoder dependency) + the largest
     * available 48 px BPM digits, centred together in the right-hand column. */
    lv_obj_t *hr_grp = lv_obj_create(top);
    lv_obj_set_pos(hr_grp, 714, 0);
    lv_obj_set_size(hr_grp, 132, TOP_H);
    lv_obj_set_style_bg_opa(hr_grp, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(hr_grp, 0, 0);
    lv_obj_set_style_pad_all(hr_grp, 0, 0);
    lv_obj_remove_flag(hr_grp, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(hr_grp, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(hr_grp, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(hr_grp, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(hr_grp, 4, 0);

    lv_obj_t *heart = lv_label_create(hr_grp);
    lv_label_set_text(heart, "♥");
    lv_obj_set_style_text_color(heart, lv_color_hex(COL_HR), 0);
    lv_obj_set_style_text_font(heart, &nav_heart_24, 0);

    s_hr_lbl = lv_label_create(hr_grp);
    lv_label_set_text(s_hr_lbl, "--");
    lv_obj_set_style_text_color(s_hr_lbl, lv_color_hex(COL_HR), 0);
    lv_obj_set_style_text_font(s_hr_lbl, &lv_font_montserrat_48, 0);

    /* Turn HUD card (left, below the top bar). */
    lv_obj_t *card = make_panel(s_scr, 16, TOP_H + 12, 224, 252, 22, 2);

    s_arrow_lbl = lv_label_create(card);
    lv_label_set_text(s_arrow_lbl, "--");
    lv_obj_set_style_text_color(s_arrow_lbl, lv_color_hex(COL_ACCENT), 0);
    lv_obj_set_style_text_font(s_arrow_lbl, &lv_font_montserrat_48, 0);
    lv_obj_align(s_arrow_lbl, LV_ALIGN_TOP_MID, 0, 10);

    s_dist_lbl = lv_label_create(card);
    lv_label_set_text(s_dist_lbl, "--");
    lv_obj_set_style_text_color(s_dist_lbl, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_font(s_dist_lbl, &lv_font_montserrat_48, 0);
    lv_obj_align(s_dist_lbl, LV_ALIGN_TOP_MID, 0, 80);

    s_road_lbl = lv_label_create(card);
    lv_label_set_text(s_road_lbl, "-");
    lv_obj_set_style_text_color(s_road_lbl, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_font(s_road_lbl, &nav_cjk_28, 0);
    lv_obj_set_style_text_align(s_road_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_road_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_road_lbl, 200);
    lv_obj_align(s_road_lbl, LV_ALIGN_TOP_MID, 0, 156);

    /* Big centre hint while no map is available (centred in the map area
     * below the top bar). */
    s_hint_lbl = lv_label_create(s_scr);
    lv_label_set_text(s_hint_lbl, "等待手机连接");
    lv_obj_set_style_text_color(s_hint_lbl, lv_color_hex(COL_DIM), 0);
    lv_obj_set_style_text_font(s_hint_lbl, &nav_cjk_28, 0);
    lv_obj_align(s_hint_lbl, LV_ALIGN_CENTER, 0, TOP_H / 2);

    lv_timer_t *t = lv_timer_create(nav_ui_refresh, 200, NULL);
    (void)t;
    ESP_LOGI(TAG, "nav screen built (%dx%d, map canvas %u KB)", SCREEN_W, SCREEN_H,
             (unsigned)((size_t)SCREEN_W * SCREEN_H * 2 / 1024));
    return ESP_OK;
}

/* Called by ui_shell when the nav screen is shown. */
lv_obj_t *nav_ui_screen(void)
{
    return s_scr;
}
