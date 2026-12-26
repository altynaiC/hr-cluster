#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "board_display.h"
#include "carplay_video.h"
#include "hr_ui.h"
#include "nav_ui.h"
#include "ui_shell.h"

static const char *TAG = "shell";

#define SCREEN_W BOARD_DISPLAY_H_RES
#define SCREEN_H BOARD_DISPLAY_V_RES

/* Launcher palette */
#define COL_BG     0x0E1216
#define COL_CARD   0x1C242E
#define COL_EDGE   0x3A4757
#define COL_TEXT   0xE8EEF5
#define COL_DIM    0x8FA0B4
#define COL_ACCENT 0x2E7DF7

typedef enum {
    APP_HR = 0,
    APP_CARPLAY,
    APP_NAV,
    APP_LAUNCHER,
} shell_app_t;

static lv_obj_t *s_scr_launcher;
static lv_obj_t *s_scr_hr;
static lv_obj_t *s_scr_carplay;
static lv_obj_t *s_scr_nav;
static bool s_carplay_visible;

/* App switch requested by a tap (that runs in the LVGL task) and applied by
 * ui_shell_service() from the touch task: switching repaints the panel through
 * the LVGL port lock, which must not be taken from inside the LVGL task. */
static volatile int s_pending_app = -1;

/* Last touch sample handed to LVGL by the polling task. */
static volatile int s_touch_x, s_touch_y;
static volatile bool s_touch_down;

static void card_clicked(lv_event_t *e);

static void indev_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->point.x = (lv_coord_t)s_touch_x;
    data->point.y = (lv_coord_t)s_touch_y;
    data->state = s_touch_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

/* Two full repaints, one per DSI frame buffer: the panel scans both in turn, so
 * a single refresh leaves the other buffer showing the previous owner's content
 * (the video, when coming back from CarPlay) and the screen would flicker
 * between the two. Must be called with the LVGL lock held. */
static void repaint_all(void)
{
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(NULL);
}

static void repaint_both(void)
{
    lvgl_port_lock(0);
    repaint_all();
    lvgl_port_unlock();
    vTaskDelay(pdMS_TO_TICKS(50));
    lvgl_port_lock(0);
    repaint_all();
    lvgl_port_unlock();
}

static void load_screen(lv_obj_t *scr)
{
    lvgl_port_lock(0);
    lv_screen_load(scr);
    lvgl_port_unlock();
    repaint_both();
}

static lv_obj_t *make_card(lv_obj_t *parent, shell_app_t app, int x, const char *title,
                           const char *sub)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_size(card, 250, 260);
    lv_obj_set_pos(card, x, 130);
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 2, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(COL_EDGE), 0);
    lv_obj_set_style_radius(card, 18, 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(card, card_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)app);

    lv_obj_t *t = lv_label_create(card);
    lv_label_set_text(t, title);
    lv_obj_set_style_text_color(t, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_font(t, &lv_font_montserrat_48, 0);
    lv_obj_align(t, LV_ALIGN_CENTER, 0, -22);

    lv_obj_t *s = lv_label_create(card);
    lv_label_set_text(s, sub);
    lv_obj_set_style_text_color(s, lv_color_hex(COL_DIM), 0);
    lv_obj_set_style_text_font(s, &lv_font_montserrat_14, 0);
    lv_obj_align(s, LV_ALIGN_CENTER, 0, 44);
    return card;
}

static lv_obj_t *make_bar(lv_obj_t *parent)
{
    lv_obj_t *bar = lv_obj_create(parent);
    lv_obj_set_size(bar, SCREEN_W, CARPLAY_STATUS_BAR_H);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x1B2430), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_radius(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *home = lv_label_create(bar);
    lv_label_set_text(home, LV_SYMBOL_LEFT "  HOME");
    lv_obj_set_style_text_color(home, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_font(home, &lv_font_montserrat_14, 0);
    lv_obj_align(home, LV_ALIGN_LEFT_MID, 10, 0);

    lv_obj_t *title = lv_label_create(bar);
    lv_label_set_text(title, "CARPLAY");
    lv_obj_set_style_text_color(title, lv_color_hex(COL_DIM), 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_14, 0);
    lv_obj_align(title, LV_ALIGN_RIGHT_MID, -12, 0);
    return bar;
}

static void build_launcher(void)
{
    s_scr_launcher = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr_launcher, lv_color_hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(s_scr_launcher, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_scr_launcher, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *crest = lv_obj_create(s_scr_launcher);
    lv_obj_set_size(crest, 8, 44);
    lv_obj_set_pos(crest, 40, 40);
    lv_obj_set_style_bg_color(crest, lv_color_hex(COL_ACCENT), 0);
    lv_obj_set_style_bg_opa(crest, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(crest, 0, 0);
    lv_obj_set_style_radius(crest, 4, 0);

    lv_obj_t *title = lv_label_create(s_scr_launcher);
    lv_label_set_text(title, "DESKTOP");
    lv_obj_set_style_text_color(title, lv_color_hex(COL_TEXT), 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_28, 0);
    lv_obj_set_pos(title, 62, 44);

    make_card(s_scr_launcher, APP_HR, 44, "GT6", "HEART RATE");
    make_card(s_scr_launcher, APP_CARPLAY, 302, "CARPLAY", "IPHONE MIRROR");
    make_card(s_scr_launcher, APP_NAV, 560, "NAV", "ANDROID HUD");
}

static void build_carplay_screen(void)
{
    s_scr_carplay = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr_carplay, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_scr_carplay, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_scr_carplay, LV_OBJ_FLAG_SCROLLABLE);
    make_bar(s_scr_carplay);
}

esp_err_t ui_shell_init(lv_display_t *disp)
{
    if (!disp) return ESP_ERR_INVALID_ARG;

    /* The heart-rate dashboard builds and loads its own screen. */
    ESP_RETURN_ON_ERROR(hr_ui_create(disp), TAG, "hr_ui_create failed");
    s_scr_hr = lv_screen_active();

    lv_obj_t *back = lv_button_create(s_scr_hr);
    lv_obj_set_size(back, 104, 40);
    lv_obj_align(back, LV_ALIGN_TOP_LEFT, 8, 8);
    lv_obj_set_style_bg_color(back, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(back, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(back, card_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)APP_LAUNCHER);
    lv_obj_t *bl = lv_label_create(back);
    lv_label_set_text(bl, LV_SYMBOL_LEFT " HOME");
    lv_obj_set_style_text_font(bl, &lv_font_montserrat_14, 0);
    lv_obj_center(bl);

    build_launcher();
    build_carplay_screen();
    /* Build the navigation screen (its own refresh timer). */
    ESP_RETURN_ON_ERROR(nav_ui_create(disp), TAG, "nav_ui_create failed");
    s_scr_nav = nav_ui_screen();

    lv_obj_t *nav_back = lv_button_create(s_scr_nav);
    lv_obj_set_size(nav_back, 116, 52);
    lv_obj_align(nav_back, LV_ALIGN_TOP_LEFT, 10, 20);
    lv_obj_set_style_bg_color(nav_back, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(nav_back, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(nav_back, card_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)APP_LAUNCHER);
    lv_obj_t *nav_bl = lv_label_create(nav_back);
    lv_label_set_text(nav_bl, LV_SYMBOL_LEFT " HOME");
    lv_obj_set_style_text_font(nav_bl, &lv_font_montserrat_16, 0);
    lv_obj_center(nav_bl);

    lv_indev_t *indev = lv_indev_create();
    ESP_RETURN_ON_FALSE(indev, ESP_ERR_NO_MEM, TAG, "no indev");
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, indev_read_cb);
    lv_indev_set_display(indev, disp);

    lv_screen_load(s_scr_launcher);
    ESP_LOGI(TAG, "launcher ready (%dx%d)", SCREEN_W, SCREEN_H);
    return ESP_OK;
}

void ui_shell_open_carplay(void)
{
    if (s_carplay_visible) return;
    /* Paint the status bar into both frame buffers first: the video pipeline
     * only writes the area below it, so the bar then stays put. */
    load_screen(s_scr_carplay);
    s_carplay_visible = true;
    carplay_video_set_display(true);
    ESP_LOGI(TAG, "CarPlay opened");
}

void ui_shell_show_launcher(void)
{
    if (s_carplay_visible) {
        carplay_video_set_display(false);
        s_carplay_visible = false;
    }
    s_touch_down = false;
    load_screen(s_scr_launcher);
    ESP_LOGI(TAG, "launcher shown");
}

bool ui_shell_carplay_visible(void)
{
    return s_carplay_visible;
}

void ui_shell_touch_feed(uint16_t x, uint16_t y, bool down)
{
    s_touch_x = x;
    s_touch_y = y;
    s_touch_down = down;
}

void ui_shell_service(void)
{
    int app = s_pending_app;
    if (app < 0) return;
    s_pending_app = -1;
    if (app == APP_CARPLAY) {
        ui_shell_open_carplay();
    } else if (app == APP_HR) {
        load_screen(s_scr_hr);
    } else if (app == APP_NAV) {
        load_screen(s_scr_nav);
    } else {
        ui_shell_show_launcher();
    }
}

static void card_clicked(lv_event_t *e)
{
    s_pending_app = (int)(intptr_t)lv_event_get_user_data(e);
}
