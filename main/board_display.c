#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include "esp_cache.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_commands.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_st7701.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "driver/gpio.h"
#include "board_display.h"
#include "board_touch.h"
#include "carplay_video.h"

#define LCD_H_RES              (BOARD_DISPLAY_NATIVE_H_RES)
#define LCD_V_RES              (BOARD_DISPLAY_NATIVE_V_RES)
/* Logical (what the UI / video pipeline draws in) vs the panel's native
 * portrait scan geometry used for the DSI timing and the frame buffers. */
#define LOGICAL_H_RES          (BOARD_DISPLAY_H_RES)
#define LOGICAL_V_RES          (BOARD_DISPLAY_V_RES)
#define LCD_GPIO_RST           BOARD_DISPLAY_RST_GPIO
#define LCD_GPIO_BL            BOARD_DISPLAY_BL_GPIO
#define DSI_PHY_LDO_CHAN       (3)
#define DSI_PHY_LDO_VOLTAGE_MV (2500)
/* ~51 Hz refresh at 28 MHz pixel clock for this panel's porch timing */
#define DPI_PIXEL_CLK_MHZ      (28)

static const char *TAG = "display";

static esp_lcd_dsi_bus_handle_t s_dsi_bus;
static esp_lcd_panel_io_handle_t s_dbi_io;
static esp_lcd_panel_handle_t s_panel;
static esp_ldo_channel_handle_t s_ldo;
static lv_display_t *s_disp;

esp_err_t board_display_init(void)
{
    gpio_config_t bl_cfg = {
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = 1ULL << LCD_GPIO_BL,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&bl_cfg), TAG, "backlight gpio failed");
    /* Backlight EN/PWM on this board is GPIO23 (CNN_GPIO23); drive it DC high
     * for steady full brightness (SY7200AABC constant-current boost). */
    gpio_set_level(LCD_GPIO_BL, 1);

    const esp_ldo_channel_config_t ldo_cfg = {
        .chan_id = DSI_PHY_LDO_CHAN,
        .voltage_mv = DSI_PHY_LDO_VOLTAGE_MV,
    };
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&ldo_cfg, &s_ldo), TAG, "DSI PHY LDO failed");

    /* NOTE: GPIO29 is shared by the panel RESET and the touch RESET (SCH P6
     * pin5). Pulsing it resets the touch controller out of its CPT protocol
     * mode (subsequent 0x58 reads return all-zero), so we must NOT pulse
     * GPIO29 here. The panel uses its own GPIO27 reset line instead. */
    esp_lcd_dsi_bus_config_t bus_cfg = ST7701_PANEL_BUS_DSI_2CH_CONFIG();
    esp_lcd_dbi_io_config_t dbi_cfg = ST7701_PANEL_IO_DBI_CONFIG();
    ESP_RETURN_ON_ERROR(esp_lcd_new_dsi_bus(&bus_cfg, &s_dsi_bus), TAG, "DSI bus failed");
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_dbi(s_dsi_bus, &dbi_cfg, &s_dbi_io), TAG, "DBI IO failed");

    const esp_lcd_dpi_panel_config_t dpi_cfg = {
        .virtual_channel = 0,
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
        .dpi_clock_freq_mhz = DPI_PIXEL_CLK_MHZ,
        .in_color_format = LCD_COLOR_FMT_RGB888,
        .out_color_format = LCD_COLOR_FMT_RGB888,
        .num_fbs = 2,
        /* The DSI timing is always the panel's native portrait geometry:
         * ST7701's DPI video mode scans 480 source columns x 854 gate rows
         * regardless of MADCTL, so h_size/v_size must stay 480x854 (one
         * frame buffer row = 480 pixels). Landscape is produced by rotating
         * the 854x480 logical picture 90 degrees into this 480x854 buffer,
         * both in the video PPA path and in LVGL (sw_rotate), with the panel
         * mounted landscape. MADCTL=0x60 / 854x480 timing made the DSI scan
         * repeat rows (854/480 = 1.78x) and produced diagonal bands / snow. */
        .video_timing = {
            .h_size = LCD_H_RES,
            .v_size = LCD_V_RES,
            .hsync_back_porch = 30,
            .hsync_pulse_width = 10,
            .hsync_front_porch = 80,
            .vsync_back_porch = 27,
            .vsync_pulse_width = 12,
            .vsync_front_porch = 20,
        },
        /* Keep DSI data lanes in HS throughout blanking instead of ~24k LP->HS
         * wakeups/s, reducing DSI bridge timing pressure. */
        .flags = {
            .disable_lp = 1,
        },
    };
    const st7701_vendor_config_t vendor_cfg = {
        .mipi_config = {
            .dsi_bus = s_dsi_bus,
            .dpi_config = &dpi_cfg,
        },
        /* NULL keeps the panel's own 480x854 init sequence from esp_lcd_st7701 */
        .init_cmds = NULL,
        .init_cmds_size = 0,
        .flags.use_mipi_interface = 1,
    };
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = LCD_GPIO_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 24,
        .vendor_config = &vendor_cfg,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7701(s_dbi_io, &panel_cfg, &s_panel), TAG, "ST7701 failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel), TAG, "panel reset failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "panel init failed");
#if BOARD_DISPLAY_LANDSCAPE
    /* Keep MADCTL=0x00 (the ST7701 init default): in DPI video mode MV=1 does
     * not turn the physical 480x854 scan into 854x480, it only garbles the
     * address mapping (see CARPLAY_DEBUG.md §12.11). Landscape is achieved by
     * rotating the 854x480 logical frame 90 degrees into the native 480x854
     * frame buffer (PPA in carplay_video.c, sw_rotate in LVGL) with the panel
     * mounted landscape. */
    ESP_LOGI(TAG, "landscape: MADCTL=0x00 (native 480x854 scan, rotation in PPA/LVGL)");
#endif
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(s_panel, true), TAG, "display on failed");

    /* Touch: probe the panel I2C bus and map the controller's native portrait
     * coordinates onto the logical frame the UI draws in. A missing controller
     * is not fatal (touch simply stays disabled).
     *
     * Both mirrors are on: calibrated by tapping the four corners of the
     * physically landscape panel. Raw controller points (nx,ny) were
     * top-left (28,847), top-right (18,29), bottom-left (424,811) and
     * bottom-right (431,55); with only the swap they mapped to
     * (847,451), (29,461), (811,55), (55,48), i.e. both axes reversed
     * (180 degrees off). mirror_x turns x = ny into 853-ny and mirror_y
     * turns y = 479-nx into nx, giving logical = (854-1-ny, nx) and the
     * four taps land at (6,28), (824,18), (42,424), (798,431). */
    esp_err_t terr = board_touch_init(BOARD_DISPLAY_H_RES, BOARD_DISPLAY_V_RES,
                                      BOARD_DISPLAY_LANDSCAPE, true, true);
    if (terr != ESP_OK) {
        ESP_LOGW(TAG, "touch not available: %s", esp_err_to_name(terr));
    }

    ESP_LOGI(TAG, "TK050F90H6 ready: native %dx%d logical %dx%d", LCD_H_RES, LCD_V_RES, LOGICAL_H_RES, LOGICAL_V_RES);
    return ESP_OK;
}

/* LVGL renders the desktop into its own logical 854x480 RGB888 draw buffer
 * (NOT the panel's 480x854 DPI frame buffers). On flush, rotate that frame 90
 * degrees into a DPI frame buffer with the exact same PPA transform as the
 * CarPlay video, so both share one orientation and the row pitch always matches
 * the DSI scan. Handing the 480x854 DPI buffers straight to an 854x480 LVGL
 * display (avoid_tearing=1) made LVGL write 854-pixel rows into a 480-pixel-row
 * buffer and corrupted the picture into diagonal bands / snow. */
static void desktop_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *color_map)
{
    (void)area;
    if (lv_disp_flush_is_last(disp) && !carplay_video_display_on()) {
        if (carplay_video_blit_rgb888(color_map, LOGICAL_H_RES, LOGICAL_V_RES) != ESP_OK) {
            ESP_LOGW(TAG, "desktop blit failed");
        }
    }
    lv_disp_flush_ready(disp);
}

esp_err_t board_display_ui_init(void)
{
    ESP_RETURN_ON_ERROR(lvgl_port_init(&(const lvgl_port_cfg_t) {
        .task_priority = 4,
        /* NAV screen rasterises the vector map from its refresh timer, which
         * runs on this task; give it headroom over the default 8 KB. */
        .task_stack = 12288,
        .task_affinity = -1,
        .task_max_sleep_ms = 500,
        .timer_period_ms = 5,
    }), TAG, "lvgl port init failed");

    lvgl_port_lock(0);
    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = NULL,
        .panel_handle = s_panel,
        .buffer_size = LOGICAL_H_RES * LOGICAL_V_RES,
        .double_buffer = false,
        .hres = LOGICAL_H_RES,
        .vres = LOGICAL_V_RES,
        .monochrome = false,
        .color_format = LV_COLOR_FORMAT_RGB888,
        .rotation = {
            .swap_xy = 0,
            .mirror_x = 0,
            .mirror_y = 0,
        },
        .flags = {
            .buff_dma = 0,
            .buff_spiram = 1,
            .sw_rotate = 0,
            .swap_bytes = 0,
            .full_refresh = 1,
            .direct_mode = 0,
        },
    };
    /* avoid_tearing=0: let LVGL allocate its own 854x480 draw buffer instead of
     * taking over the panel's 480x854 DPI frame buffers. */
    s_disp = lvgl_port_add_disp_dsi(&disp_cfg, &(const lvgl_port_display_dsi_cfg_t) {
        .flags.avoid_tearing = 0,
    });
    if (s_disp) {
        lv_display_set_flush_cb(s_disp, desktop_flush_cb);
        /* The port's DPI trans-done callback is only meaningful with
         * avoid_tearing=1; our flush is synchronous via PPA, so clear it. */
        esp_lcd_dpi_panel_event_callbacks_t cbs = {0};
        esp_lcd_dpi_panel_register_event_callbacks(s_panel, &cbs, NULL);
    }
    lvgl_port_unlock();
    ESP_RETURN_ON_FALSE(s_disp, ESP_FAIL, TAG, "no LVGL display");
    return ESP_OK;
}

lv_display_t *board_display_get(void)
{
    return s_disp;
}

esp_lcd_panel_handle_t board_display_get_panel(void)
{
    return s_panel;
}
