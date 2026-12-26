#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "hr_client.h"
#include "hr_ui.h"

/* 64 px Montserrat SemiBold digits (OFL) for the primary BPM readout, and the
 * 24 px Noto Sans SC heart glyph shared with the NAV top bar. */
LV_FONT_DECLARE(hr_bpm_64)
LV_FONT_DECLARE(nav_heart_24)

/* Logical landscape frame is 854x480. ui_shell puts a 104x40 HOME button at
 * (8,8), so the header status pill starts at x=124. */
#define SCREEN_W      854
#define SCREEN_H      480
#define COL_BG        0x0B1016
#define COL_PANEL     0x161E28
#define COL_EDGE      0x273445
#define COL_DIM       0x5B6B7C
#define COL_TEXT      0xE6EDF5
#define COL_IDLE      0x39485A
#define COL_ZONE1     0x4F8DF7
#define COL_ZONE2     0x2FBF71
#define COL_ZONE3     0xE3B417
#define COL_ZONE4     0xF07C2A
#define COL_ZONE5     0xE5484D
#define COL_CARD_RECONN 0x263548

static const char *TAG = "hr_ui";
static const char *s_zone_name[6] = { "-", "WARM UP", "FAT BURN", "CARDIO", "PEAK", "MAX" };
static const uint32_t s_zone_color[6] = { COL_IDLE, COL_ZONE1, COL_ZONE2, COL_ZONE3, COL_ZONE4,
                                          COL_ZONE5
};

static void hr_ui_refresh(lv_timer_t *timer);
static void reconnect_clicked_cb(lv_event_t *e);
static void chart_event_cb(lv_event_t *e);

static lv_obj_t *s_status_pill;
static lv_obj_t *s_status_lbl;
static lv_obj_t *s_dev_lbl;
static lv_obj_t *s_arc;
static lv_obj_t *s_bpm_lbl;
static lv_obj_t *s_zone_lbl;
static lv_obj_t *s_avg_lbl;
static lv_obj_t *s_max_lbl;
static lv_obj_t *s_min_lbl;
static lv_obj_t *s_time_lbl;
static lv_obj_t *s_hrv_lbl;
static lv_obj_t *s_batt_lbl;
static lv_obj_t *s_pos_lbl;
static lv_obj_t *s_chart_lbl;
static lv_obj_t *s_reconn_btn;
static lv_obj_t *s_reconn_lbl;
static uint32_t s_reconn_req_ms;
static bool s_chart_pressed;
static uint32_t s_chart_sel_id;
static lv_obj_t *s_chart;
static lv_chart_series_t *s_series;
static hr_state_t s_shown_state = HR_STATE_STARTING;
static int s_shown_zone;

static lv_obj_t *make_panel(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, w, h);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_style_bg_color(o, lv_color_hex(COL_PANEL), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_color(o, lv_color_hex(COL_EDGE), 0);
    lv_obj_set_style_radius(o, 14, 0);
    return o;
}

/* Caption centred horizontally inside a tile at the given y offset. */
static lv_obj_t *make_caption(lv_obj_t *parent, const char *text, int y_ofs)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(COL_DIM), 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, y_ofs);
    return l;
}

static lv_obj_t *make_tile(lv_obj_t *parent, const char *title, int x, int y, int w, int h)
{
    lv_obj_t *tile = make_panel(parent, x, y, w, h);
    make_caption(tile, title, 10);
    return tile;
}

static lv_obj_t *make_tile_value(lv_obj_t *tile)
{
    lv_obj_t *v = lv_label_create(tile);
    lv_label_set_text(v, "--");
    lv_obj_set_style_text_font(v, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(v, lv_color_hex(COL_TEXT), 0);
    lv_obj_align(v, LV_ALIGN_BOTTOM_MID, 0, -12);
    return v;
}

static int zone_of(uint16_t bpm)
{
    if (bpm == 0) {
        return 0;
    }
    unsigned pct = (unsigned)bpm * 100u / (unsigned)CONFIG_HR_MAX_BPM;
    if (pct < 60) {
        return 1;
    }
    if (pct < 70) {
        return 2;
    }
    if (pct < 80) {
        return 3;
    }
    if (pct < (unsigned)CONFIG_HR_ZONE5_LOW_PCT) {
        return 4;
    }
    return 5;
}

static const char *state_text(hr_state_t st)
{
    switch (st) {
    case HR_STATE_STARTING:    return "STARTING";
    case HR_STATE_SCANNING:    return "SEARCHING";
    case HR_STATE_CONNECTING:  return "CONNECTING";
    case HR_STATE_SUBSCRIBING: return "SUBSCRIBING";
    case HR_STATE_STREAMING:   return "LINKED";
    default:                   return "RETRY";
    }
}

esp_err_t hr_ui_create(lv_display_t *disp)
{
    ESP_RETURN_ON_FALSE(disp != NULL, ESP_ERR_INVALID_ARG, TAG, "no display");

    lv_obj_t *scr = lv_obj_create(NULL);
    lv_screen_load(scr);
    lv_obj_remove_style_all(scr);
    lv_obj_set_style_bg_color(scr, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* Header: HOME button (ui_shell) is at (8,8) 104x40, so status starts at x=124. */
    s_status_pill = make_panel(scr, 124, 8, 150, 40);
    s_status_lbl = lv_label_create(s_status_pill);
    lv_label_set_text(s_status_lbl, "SEARCHING");
    lv_obj_set_style_text_font(s_status_lbl, &lv_font_montserrat_14, 0);
    lv_obj_center(s_status_lbl);

    /* Reconnect / switch-device button between status pill and device label. */
    s_reconn_btn = lv_button_create(scr);
    lv_obj_set_size(s_reconn_btn, 96, 40);
    lv_obj_set_pos(s_reconn_btn, 284, 8);
    lv_obj_set_style_bg_color(s_reconn_btn, lv_color_hex(COL_CARD_RECONN), 0);
    lv_obj_set_style_bg_opa(s_reconn_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_reconn_btn, 10, 0);
    lv_obj_add_event_cb(s_reconn_btn, reconnect_clicked_cb, LV_EVENT_CLICKED, NULL);
    s_reconn_lbl = lv_label_create(s_reconn_btn);
    lv_label_set_text(s_reconn_lbl, "RECONN");
    lv_obj_set_style_text_font(s_reconn_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_reconn_lbl, lv_color_hex(COL_TEXT), 0);
    lv_obj_center(s_reconn_lbl);

    s_dev_lbl = lv_label_create(scr);
    lv_label_set_text(s_dev_lbl, "");
    lv_obj_set_style_text_font(s_dev_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_dev_lbl, lv_color_hex(COL_DIM), 0);
    lv_obj_align(s_dev_lbl, LV_ALIGN_TOP_RIGHT, -18, 20);

    /* Left half: big circular BPM gauge, centred at (210, 245). */
    s_arc = lv_arc_create(scr);
    lv_obj_set_size(s_arc, 300, 300);
    lv_obj_set_pos(s_arc, 60, 95);
    lv_arc_set_range(s_arc, 40, 200);
    lv_arc_set_value(s_arc, 0);
    lv_obj_remove_style(s_arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(s_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_arc, 16, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_arc, lv_color_hex(COL_PANEL), LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_arc, 16, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_arc, lv_color_hex(COL_IDLE), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_arc, LV_OPA_TRANSP, LV_PART_INDICATOR);

    s_bpm_lbl = lv_label_create(s_arc);
    lv_label_set_text(s_bpm_lbl, "--");
    lv_obj_set_style_text_font(s_bpm_lbl, &hr_bpm_64, 0);
    lv_obj_set_style_text_color(s_bpm_lbl, lv_color_hex(COL_TEXT), 0);
    lv_obj_align(s_bpm_lbl, LV_ALIGN_CENTER, 0, -24);

    /* "BPM" + a red heart beside it, centred under the big number. */
    lv_obj_t *unit_grp = lv_obj_create(s_arc);
    lv_obj_remove_style_all(unit_grp);
    lv_obj_set_size(unit_grp, 140, 32);
    lv_obj_align(unit_grp, LV_ALIGN_CENTER, 0, 48);
    lv_obj_remove_flag(unit_grp, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(unit_grp, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_flex_flow(unit_grp, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(unit_grp, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(unit_grp, 6, 0);

    lv_obj_t *unit = lv_label_create(unit_grp);
    lv_label_set_text(unit, "BPM");
    lv_obj_set_style_text_font(unit, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(unit, lv_color_hex(COL_DIM), 0);

    lv_obj_t *heart = lv_label_create(unit_grp);
    lv_label_set_text(heart, "♥");
    lv_obj_set_style_text_font(heart, &nav_heart_24, 0);
    lv_obj_set_style_text_color(heart, lv_color_hex(COL_ZONE5), 0);

    s_zone_lbl = lv_label_create(scr);
    lv_label_set_text(s_zone_lbl, "");
    lv_obj_set_style_text_font(s_zone_lbl, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(s_zone_lbl, lv_color_hex(COL_DIM), 0);
    lv_obj_align(s_zone_lbl, LV_ALIGN_TOP_MID, -217, 408);

    /* Right half: stat tiles + history chart (x = 400..836). */
    lv_obj_t *avg_tile = make_tile(scr, "AVG", 400, 70, 136, 96);
    s_avg_lbl = make_tile_value(avg_tile);
    lv_obj_t *max_tile = make_tile(scr, "MAX", 548, 70, 136, 96);
    s_max_lbl = make_tile_value(max_tile);
    lv_obj_t *min_tile = make_tile(scr, "MIN", 696, 70, 136, 96);
    s_min_lbl = make_tile_value(min_tile);

    /* Row 2: SESSION / BATT / WEAR (same 136 px grid as AVG/MAX/MIN). The GT6
     * never sends RR intervals so its HRV tile was permanently "--"; battery
     * (0x180F) and sensor location (0x2A38) are actually supported. */
    lv_obj_t *time_tile = make_tile(scr, "SESSION", 400, 180, 136, 96);
    s_time_lbl = make_tile_value(time_tile);
    lv_obj_t *batt_tile = make_tile(scr, "BATT", 548, 180, 136, 96);
    s_batt_lbl = make_tile_value(batt_tile);
    lv_obj_t *wear_tile = make_tile(scr, "WEAR", 696, 180, 136, 96);
    s_pos_lbl = make_tile_value(wear_tile);
    s_hrv_lbl = s_batt_lbl;   /* legacy pointer no longer used for RMSSD */

    /* HR trend: fixed 40..200 bpm scale with subtle grid and small round dots. */
    lv_obj_t *chart_panel = make_panel(scr, 400, 290, 436, 160);
    lv_obj_remove_flag(chart_panel, LV_OBJ_FLAG_SCROLLABLE);

    static const int s_ticks[5] = { 200, 160, 120, 80, 40 };
    for (int i = 0; i < 5; i++) {
        lv_obj_t *tick = lv_label_create(chart_panel);
        lv_label_set_text_fmt(tick, "%d", s_ticks[i]);
        lv_obj_set_style_text_font(tick, &lv_font_montserrat_14, 0);
        lv_obj_set_style_text_color(tick, lv_color_hex(COL_DIM), 0);
        lv_obj_set_style_bg_color(tick, lv_color_hex(COL_PANEL), 0);
        lv_obj_set_style_bg_opa(tick, LV_OPA_COVER, 0);
        lv_obj_set_pos(tick, 8, 8 + i * 36 - 9);
    }

    s_chart = lv_chart_create(chart_panel);
    lv_obj_set_size(s_chart, 436, 160);
    lv_obj_set_pos(s_chart, 0, 0);
    lv_chart_set_type(s_chart, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(s_chart, CONFIG_HR_STATS_HISTORY);
    lv_chart_set_range(s_chart, LV_CHART_AXIS_PRIMARY_Y, 40, 200);
    lv_chart_set_div_line_count(s_chart, 5, 0);
    lv_obj_set_style_pad_left(s_chart, 40, 0);
    lv_obj_set_style_pad_right(s_chart, 10, 0);
    lv_obj_set_style_pad_top(s_chart, 8, 0);
    lv_obj_set_style_pad_bottom(s_chart, 8, 0);
    lv_obj_set_style_line_width(s_chart, 1, LV_PART_MAIN);
    lv_obj_set_style_line_color(s_chart, lv_color_hex(COL_EDGE), LV_PART_MAIN);
    lv_obj_set_style_line_opa(s_chart, LV_OPA_40, LV_PART_MAIN);
    lv_obj_set_style_line_width(s_chart, 2, LV_PART_ITEMS);
    lv_obj_set_style_line_rounded(s_chart, true, LV_PART_ITEMS);
    lv_obj_set_style_width(s_chart, 3, LV_PART_INDICATOR);
    lv_obj_set_style_height(s_chart, 3, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_chart, 2, LV_PART_INDICATOR);
    lv_obj_set_style_border_width(s_chart, 0, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_chart, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_chart, 0, 0);
    lv_obj_add_flag(s_chart, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(s_chart, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_chart, chart_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_chart, chart_event_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_chart, chart_event_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_chart, chart_event_cb, LV_EVENT_PRESS_LOST, NULL);
    s_series = lv_chart_add_series(s_chart, lv_color_hex(COL_ZONE3), LV_CHART_AXIS_PRIMARY_Y);

    for (int i = 0; i < CONFIG_HR_STATS_HISTORY; i++) {
        lv_chart_set_value_by_id(s_chart, s_series, i, LV_CHART_POINT_NONE);
    }

    s_chart_lbl = lv_label_create(scr);
    lv_label_set_text(s_chart_lbl, "HR TREND  40-200 bpm  (press chart to inspect)");
    lv_obj_set_style_text_font(s_chart_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_chart_lbl, lv_color_hex(COL_DIM), 0);
    lv_obj_set_pos(s_chart_lbl, 400, 454);

    lv_timer_create(hr_ui_refresh, 200, NULL);
    ESP_LOGI(TAG, "dashboard built (%dx%d landscape)", SCREEN_W, SCREEN_H);
    return ESP_OK;
}

static void reconnect_clicked_cb(lv_event_t *e)
{
    (void)e;
    hr_client_request_reconnect(true);
    s_reconn_req_ms = lv_tick_get();
    lv_label_set_text(s_reconn_lbl, "...");
}

static void chart_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_chart_pressed = false;
        return;
    }
    uint32_t id = lv_chart_get_pressed_point(s_chart);
    if (id == LV_CHART_POINT_NONE) {
        return;
    }
    hr_snapshot_t snap;
    if (hr_client_snapshot(&snap) != ESP_OK || snap.history_len == 0) {
        return;
    }
    if (id >= snap.history_len) {
        id = snap.history_len - 1;
    }
    /* Anchor selection to a sample serial so new samples sliding in do not make
     * the readout jump to a different heartbeat while the finger stays down. */
    s_chart_sel_id = snap.samples - (uint32_t)(snap.history_len - 1 - id);
    s_chart_pressed = true;
}

static const char *loc_text(uint8_t loc)
{
    switch (loc) {
    case 1:  return "CHEST";
    case 2:  return "WRIST";
    case 3:  return "FINGER";
    case 4:  return "HAND";
    case 5:  return "EAR";
    case 6:  return "FOOT";
    case 7:  return "LEG";
    default: return "--";
    }
}

static void hr_ui_refresh(lv_timer_t *timer)
{
    (void)timer;
    hr_snapshot_t snap;

    if (hr_client_snapshot(&snap) != ESP_OK) {
        return;
    }

    if (s_reconn_req_ms && (uint32_t)(lv_tick_get() - s_reconn_req_ms) > 2000) {
        s_reconn_req_ms = 0;
        lv_label_set_text(s_reconn_lbl, "RECONN");
    }

    if (snap.state != s_shown_state) {
        s_shown_state = snap.state;
        lv_label_set_text(s_status_lbl, state_text(snap.state));
        uint32_t c = snap.state == HR_STATE_STREAMING ? COL_ZONE2 :
                     (snap.state == HR_STATE_RETRY ? COL_ZONE5 : COL_ZONE1);
        lv_obj_set_style_bg_color(s_status_pill, lv_color_hex(COL_PANEL), 0);
        lv_obj_set_style_text_color(s_status_lbl, lv_color_hex(c), 0);
    }

    char buf[48];
    if (snap.name[0]) {
        snprintf(buf, sizeof(buf), "%s  %d dBm", snap.name, snap.rssi);
    } else {
        snprintf(buf, sizeof(buf), "%d dBm", snap.rssi);
    }
    lv_label_set_text(s_dev_lbl, snap.rssi ? buf : "");

    bool live = (snap.state == HR_STATE_STREAMING && snap.bpm > 0);
    if (live) {
        lv_label_set_text_fmt(s_bpm_lbl, "%u", (unsigned)snap.bpm);
    } else {
        lv_label_set_text(s_bpm_lbl, "--");
    }
    lv_arc_set_value(s_arc, live ? snap.bpm : 0);

    int zone = live ? zone_of(snap.bpm) : 0;
    if (zone != s_shown_zone) {
        s_shown_zone = zone;
        lv_obj_set_style_arc_color(s_arc, lv_color_hex(s_zone_color[zone]), LV_PART_INDICATOR);
        lv_obj_set_style_text_color(s_bpm_lbl,
                                    lv_color_hex(zone ? s_zone_color[zone] : COL_TEXT), 0);
        lv_chart_set_series_color(s_chart, s_series,
                                  lv_color_hex(zone ? s_zone_color[zone] : COL_IDLE));
    }
    if (zone) {
        lv_label_set_text_fmt(s_zone_lbl, "ZONE %d  %s", zone, s_zone_name[zone]);
    } else {
        lv_label_set_text_fmt(s_zone_lbl, "%s", state_text(snap.state));
    }

    if (snap.samples) {
        lv_label_set_text_fmt(s_avg_lbl, "%u", (unsigned)snap.avg_bpm);
        lv_label_set_text_fmt(s_max_lbl, "%u", (unsigned)snap.max_bpm);
        lv_label_set_text_fmt(s_min_lbl, "%u", (unsigned)snap.min_bpm);
    } else {
        lv_label_set_text(s_avg_lbl, "--");
        lv_label_set_text(s_max_lbl, "--");
        lv_label_set_text(s_min_lbl, "--");
    }

    uint32_t t = snap.connected_s;
    if (t >= 3600) {
        lv_label_set_text_fmt(s_time_lbl, "%u:%02u:%02u", (unsigned)(t / 3600),
                              (unsigned)((t / 60) % 60), (unsigned)(t % 60));
    } else {
        lv_label_set_text_fmt(s_time_lbl, "%02u:%02u", (unsigned)(t / 60), (unsigned)(t % 60));
    }

    if (snap.battery_pct != 0xFF && snap.battery_pct <= 100) {
        lv_label_set_text_fmt(s_batt_lbl, "%u%%", (unsigned)snap.battery_pct);
    } else {
        lv_label_set_text(s_batt_lbl, "--");
    }
    lv_label_set_text(s_pos_lbl, loc_text(snap.sensor_loc));

    /* history_head points at the oldest sample once the ring is full.
     * Y axis stays fixed at 40..200 bpm so the trend is directly comparable. */
    int start = snap.history_len == CONFIG_HR_STATS_HISTORY ? snap.history_head : 0;
    for (int i = 0; i < CONFIG_HR_STATS_HISTORY; i++) {
        int32_t v = LV_CHART_POINT_NONE;
        if (i < snap.history_len) {
            v = snap.history[(start + i) % CONFIG_HR_STATS_HISTORY];
        }
        lv_chart_set_value_by_id(s_chart, s_series, i, v);
    }

    if (s_chart_pressed && snap.history_len > 0) {
        int32_t age = (s_chart_sel_id <= snap.samples) ? (int32_t)(snap.samples - s_chart_sel_id) : -1;
        if (age < 0 || age >= snap.history_len) {
            age = 0;
        }
        int pos = snap.history_len - 1 - (int)age;
        uint16_t bpm = snap.history[(start + pos) % CONFIG_HR_STATS_HISTORY];
        lv_label_set_text_fmt(s_chart_lbl, "SELECTED  %u bpm   (T-%us)", (unsigned)bpm,
                              (unsigned)age);
        lv_obj_set_style_text_color(s_chart_lbl, lv_color_hex(COL_ZONE3), 0);
    } else {
        lv_label_set_text(s_chart_lbl, "HR TREND  40-200 bpm  (press chart to inspect)");
        lv_obj_set_style_text_color(s_chart_lbl, lv_color_hex(COL_DIM), 0);
    }
}
