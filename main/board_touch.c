/*
 * Capacitive touch driver (I2C) for the 5" TK050F90H6 panel on this board.
 *
 * Wiring (schematic SCH_ESP32-P4_Function-EV-Board_V7 + factory firmware):
 *   TP_SDA   = GPIO30 (CNN_GPIO30)
 *   TP_SCL   = GPIO31 (CNN_GPIO31)
 *   TP_RESET = GPIO29 (CNN_GPIO29)
 *   TP_INT   = NOT routed to any ESP32-P4 GPIO -> polling only.
 *
 * Touch controller (ground truth from factory image
 *   3-TK050F90H6_LVGL+touch+camera+SD+mic+wifi_release.bin, app_touch_init):
 *   - 7-bit I2C address 0x58 (NOT the CST8xxT default 0x15; the zip's hyn/ folder
 *     is unused reference code from another panel).
 *   - I2C master speed 400 kHz.
 *   - 16-byte command protocol (not 1-byte register reads):
 *       TX {D0 07 00 00}  -> select touch report window (u32 LE 0x000007D0)
 *       RX 10 bytes       -> report
 *       TX {D0 00 02 AB}  -> release/ack the report (u32 LE 0xAB0200D0)
 *     Report layout (10 bytes):
 *       nx = b[4] | ((b[7] & 0x0F) << 8)   (0..479, panel native width)
 *       ny = b[5] | ((b[7] & 0xF0) << 4)   (0..853, panel native height)
 *       down = (b[8] & 0x20) != 0
 *   Reading random registers (e.g. 0xAA) returns ARM Thumb code from the
 *   controller's internal memory window - do not use 1-byte CST8xx reads here.
 *
 * CST8xxT (0x15/0x1A) and GT911 (0x5D/0x14) probes remain only as fallbacks if
 * 0x58 does not ACK. Never enter boot/ISP mode or flash touch firmware.
 */
#include "board_touch.h"

#include <stdio.h>
#include <string.h>
#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define TAG "touch"

#define TOUCH_I2C_SDA_GPIO  30   /* CNN_GPIO30 / TP_SDA */
#define TOUCH_I2C_SCL_GPIO  31   /* CNN_GPIO31 / TP_SCL */
#define TOUCH_RST_GPIO      29   /* CNN_GPIO29 / TP_RESET */
#define TOUCH_I2C_PORT      I2C_NUM_1
#define TOUCH_I2C_FREQ_HZ   400000

/* Factory "CPT" touch controller address & report window commands */
#define CPT_ADDR            0x58
#define CPT_REPORT_BYTES    10
static const uint8_t CPT_CMD_SELECT[4] = { 0xD0, 0x07, 0x00, 0x00 };
static const uint8_t CPT_CMD_ACK[4]    = { 0xD0, 0x00, 0x02, 0xAB };

/* Fallback chip addresses */
#define CST8XX_ADDR_MAIN    0x15
#define CST8XX_ADDR_ALT     0x1A
#define GT911_ADDR_HIGH     0x5D
#define GT911_ADDR_LOW      0x14
#define GT911_REG_STATUS    0x814E
#define GT911_REG_POINT1    0x814F
#define GT911_REG_COMMAND   0x8100

typedef enum {
    TOUCH_KIND_NONE = 0,
    TOUCH_KIND_CPT_0X58,    /* factory protocol on this panel */
    TOUCH_KIND_CST8XX,
    TOUCH_KIND_GT911,
} touch_kind_t;

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static touch_kind_t s_kind = TOUCH_KIND_NONE;
static uint8_t s_addr;
static bool s_ready;

/* Touch controller's native portrait coordinate range (raw nx, ny). */
static uint16_t s_native_w = 480, s_native_h = 854;
static uint16_t s_logical_w = 854, s_logical_h = 480;
static bool s_swap_xy = true, s_mirror_x, s_mirror_y;

static esp_err_t i2c_read_reg16(uint16_t reg, uint8_t *buf, size_t len)
{
    uint8_t addr[2] = { (uint8_t)(reg >> 8), (uint8_t)(reg & 0xff) };
    return i2c_master_transmit_receive(s_dev, addr, sizeof(addr), buf, len, 100);
}

static esp_err_t i2c_write_reg16(uint16_t reg, const uint8_t *buf, size_t len)
{
    uint8_t tmp[2 + 8];
    if (len > sizeof(tmp) - 2) return ESP_ERR_INVALID_SIZE;
    tmp[0] = (uint8_t)(reg >> 8);
    tmp[1] = (uint8_t)(reg & 0xff);
    memcpy(tmp + 2, buf, len);
    return i2c_master_transmit(s_dev, tmp, len + 2, 100);
}

static void touch_hw_reset(void)
{
    /* NEVER pulse GPIO29: it is shared with the panel RESET (SCH P6 pin5).
     * Pulsing it knocks the touch controller out of CPT mode (0x58 reads
     * become all-zero) and can black out the panel. Leave the line released
     * (high); the chip comes up in CPT mode on power-up and the panel is
     * reset via its own GPIO27 line in board_display.c. */
    (void)TOUCH_RST_GPIO;
    return;
}

static i2c_master_dev_handle_t add_dev(uint8_t addr, uint32_t speed_hz)
{
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = speed_hz,
    };
    i2c_master_dev_handle_t dev = NULL;
    if (i2c_master_bus_add_device(s_bus, &cfg, &dev) != ESP_OK) return NULL;
    return dev;
}

static bool probe_fallbacks(void)
{
    /* CST8xxT (0x15 / 0x1A) */
    const uint8_t cst_addrs[] = { CST8XX_ADDR_MAIN, CST8XX_ADDR_ALT };
    for (int i = 0; i < 2; i++) {
        i2c_master_dev_handle_t dev = add_dev(cst_addrs[i], TOUCH_I2C_FREQ_HZ);
        if (!dev) continue;
        uint8_t info[4] = {0};
        uint8_t reg = 0xAA;
        if (i2c_master_transmit_receive(dev, &reg, 1, info, sizeof(info), 50) == ESP_OK) {
            s_dev = dev;
            s_addr = cst_addrs[i];
            s_kind = TOUCH_KIND_CST8XX;
            ESP_LOGI(TAG, "fallback CST8xx at 0x%02x (info %02x %02x %02x %02x)",
                     s_addr, info[0], info[1], info[2], info[3]);
            return true;
        }
        i2c_master_bus_rm_device(dev);
    }

    /* GT911 (0x5D / 0x14) */
    const uint8_t gt_addrs[] = { GT911_ADDR_HIGH, GT911_ADDR_LOW };
    for (int i = 0; i < 2; i++) {
        i2c_master_dev_handle_t dev = add_dev(gt_addrs[i], TOUCH_I2C_FREQ_HZ);
        if (!dev) continue;
        uint8_t id[4] = {0};
        uint8_t reg[2] = { 0x81, 0x40 };
        if (i2c_master_transmit_receive(dev, reg, 2, id, sizeof(id), 50) == ESP_OK &&
            id[0] == '9' && id[1] == '1' && id[2] == '1') {
            s_dev = dev;
            s_addr = gt_addrs[i];
            s_kind = TOUCH_KIND_GT911;
            ESP_LOGI(TAG, "fallback GT911 at 0x%02x", s_addr);
            return true;
        }
        i2c_master_bus_rm_device(dev);
    }
    return false;
}

esp_err_t board_touch_init(uint16_t logical_w, uint16_t logical_h,
                           bool swap_xy, bool mirror_x, bool mirror_y)
{
    s_logical_w = logical_w ? logical_w : 854;
    s_logical_h = logical_h ? logical_h : 480;
    s_swap_xy = swap_xy;
    s_mirror_x = mirror_x;
    s_mirror_y = mirror_y;

    touch_hw_reset();

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = TOUCH_I2C_PORT,
        .sda_io_num = TOUCH_I2C_SDA_GPIO,
        .scl_io_num = TOUCH_I2C_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags = { .enable_internal_pullup = true },
    };
    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_bus);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "i2c bus init failed: %s (touch disabled)", esp_err_to_name(err));
        return err;
    }

    /* Factory order: reset (done above), then probe address 0x58 (timeout 1000 ms). */
    err = i2c_master_probe(s_bus, CPT_ADDR, 1000);
    if (err == ESP_OK) {
        s_dev = add_dev(CPT_ADDR, TOUCH_I2C_FREQ_HZ);
        if (s_dev) {
            s_addr = CPT_ADDR;
            s_kind = TOUCH_KIND_CPT_0X58;
            s_ready = true;
            ESP_LOGI(TAG, "touch chip detected at addr 0x%02X (CPT factory protocol, %d Hz)",
                     s_addr, TOUCH_I2C_FREQ_HZ);
            ESP_LOGI(TAG, "touch ready: native %ux%u -> logical %ux%u swap=%d mir=(%d,%d)",
                     s_native_w, s_native_h, s_logical_w, s_logical_h,
                     (int)s_swap_xy, (int)s_mirror_x, (int)s_mirror_y);
            return ESP_OK;
        }
    }

    if (probe_fallbacks()) {
        s_ready = true;
        return ESP_OK;
    }

    ESP_LOGW(TAG, "no touch controller found on TP I2C (SDA=%d SCL=%d RST=%d)",
             TOUCH_I2C_SDA_GPIO, TOUCH_I2C_SCL_GPIO, TOUCH_RST_GPIO);
    return ESP_ERR_NOT_FOUND;
}

bool board_touch_available(void)
{
    return s_ready;
}

/* Map a native portrait touch coordinate (nx:0..479, ny:0..853) into the
 * logical (landscape 854x480) frame drawn by the video pipeline. */
static void map_point(uint16_t nx, uint16_t ny, uint16_t *lx, uint16_t *ly)
{
    uint32_t x = nx, y = ny;
    if (s_swap_xy) {
        x = ny;
        y = (s_native_w - 1 - nx);
    }
    if (s_mirror_x) x = (s_logical_w - 1 - x);
    if (s_mirror_y) y = (s_logical_h - 1 - y);
    if (x >= s_logical_w) x = s_logical_w - 1;
    if (y >= s_logical_h) y = s_logical_h - 1;
    *lx = (uint16_t)x;
    *ly = (uint16_t)y;
}

/* (EMA filter removed: its ~3-sample time constant added ~48 ms of lag on
 * fast swipes, which was the "不跟手" complaint. Raw CPT coordinates are
 * sent straight through; the touch task's deadzone handles the +/-2 px noise.) */
static bool read_cpt(board_touch_point_t *out)
{
    uint8_t b[CPT_REPORT_BYTES] = {0};
    esp_err_t err = i2c_master_transmit(s_dev, CPT_CMD_SELECT, sizeof(CPT_CMD_SELECT), 50);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "CPT select tx err=%d", err);
        return false;
    }
    err = i2c_master_receive(s_dev, b, sizeof(b), 50);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "CPT recv err=%d", err);
        return false;
    }
    /* Always release the report window, matching factory touch_poll(). */
    esp_err_t ack_err = i2c_master_transmit(s_dev, CPT_CMD_ACK, sizeof(CPT_CMD_ACK), 50);

    /* b8 bit5 (0x20) means down/move; 0x21 is held/slow-slide, 0x10 is a
     * single-frame touch-on, 0x00 is release, 0x01 is proximity. Only testing
     * for 0x20 exactly misclassified 0x21 as release. */
    bool down = (b[8] & 0x20) != 0;
    uint16_t nx = (uint16_t)(b[4] | ((b[7] & 0x0f) << 8));
    uint16_t ny = (uint16_t)(b[5] | ((b[7] & 0xf0) << 4));

    static bool last_down = false;
    static uint16_t last_nx = 0xFFFF, last_ny = 0xFFFF;
    static uint32_t bad_jump = 0;
    static int64_t last_hb_us = 0;
    static int64_t last_valid_down_us = 0;
    int64_t now_us = esp_timer_get_time();
    /* 1 Hz heartbeat: proves the polling task is alive and shows the raw CPT
     * report even when no touch is detected, to separate a stuck task from a
     * controller that stopped reporting contacts. */
    if (now_us - last_hb_us > 1000000) {
        last_hb_us = now_us;
        ESP_LOGI(TAG, "CPT hb b8=0x%02x raw=(%u,%u) ack=%d bad_jump=%u intfree=%u",
                 b[8], nx, ny, (int)ack_err, (unsigned)bad_jump,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    }

    if (down && nx < s_native_w && ny < s_native_h) {
        /* The CPT controller occasionally emits a corrupt sample with a zero
         * coordinate (nx=0 or ny=0) or a huge jump while the finger is held.
         * Sending that straight to the iPhone makes a tap look like a 200-400 px
         * swipe. Reject impossible single-frame jumps (>120 native px, ~1.7 m/s
         * at 5 ms polling) and zero-edge glitches, holding the last valid point
         * so the contact neither jumps nor breaks. */
        bool bad = false;
        /* Keep jump protection alive across brief (<80 ms) dropped reports:
         * resetting last_down on one b8=0x00 gap let the next corrupt sample
         * arrive as a "new contact" with a 200-400 px bogus coordinate. */
        bool guard = last_down && (now_us - last_valid_down_us < 80000);
        if (guard) {
            int dx = (int)nx - (int)last_nx;
            int dy = (int)ny - (int)last_ny;
            if (dx < 0) dx = -dx;
            if (dy < 0) dy = -dy;
            if (dx > 120 || dy > 120) bad = true;
            if ((nx == 0 || ny == 0) && (last_nx > 40 || last_ny > 40)) bad = true;
        }
        if (bad) {
            bad_jump++;
            nx = last_nx;
            ny = last_ny;
        } else {
            last_nx = nx;
            last_ny = ny;
            last_valid_down_us = now_us;
        }
        out[0].id = 0;
        out[0].strength = 1;
        map_point(nx, ny, &out[0].x, &out[0].y);
        last_down = true;
        return true;
    }

    if (now_us - last_valid_down_us > 80000) {
        last_down = false;
        last_nx = last_ny = 0xFFFF;
    }
    return false;
}

bool board_touch_read(board_touch_point_t *out, int max_points)
{
    if (!s_ready || !out || max_points <= 0) return false;
    /* Zero every slot up front: callers iterate over strength/id of the whole
     * array, and single-touch paths only populate out[0]. Leaving out[1..] as
     * stack garbage produced phantom extra fingers with random coordinates. */
    if (max_points > 16) max_points = 16;
    memset(out, 0, (size_t)max_points * sizeof(*out));

    if (s_kind == TOUCH_KIND_CPT_0X58) {
        return read_cpt(out);
    }

    if (s_kind == TOUCH_KIND_GT911) {
        uint8_t status = 0;
        if (i2c_read_reg16(GT911_REG_STATUS, &status, 1) != ESP_OK) return false;
        if (!(status & 0x80)) return false;
        int n = status & 0x0f;
        if (n > max_points) n = max_points;
        if (n > 4) n = 4;
        uint8_t buf[8];
        int got = 0;
        for (int i = 0; i < n; i++) {
            if (i2c_read_reg16(GT911_REG_POINT1 + i * 8, buf, sizeof(buf)) != ESP_OK) break;
            uint16_t nx = (uint16_t)(buf[1] | (buf[2] << 8));
            uint16_t ny = (uint16_t)(buf[3] | (buf[4] << 8));
            map_point(nx, ny, &out[got].x, &out[got].y);
            out[got].id = buf[0];
            out[got].strength = buf[5] ? buf[5] : 1;
            got++;
        }
        uint8_t cmd = 0;
        i2c_write_reg16(GT911_REG_COMMAND, &cmd, 1);
        return got > 0;
    }

    /* CST8xxT fallback: 1-byte register 0x00, 15-byte report */
    uint8_t buf[15] = {0};
    uint8_t reg = 0x00;
    if (i2c_master_transmit_receive(s_dev, &reg, 1, buf, sizeof(buf), 50) != ESP_OK) return false;
    int n = buf[2] & 0x0f;
    if (n <= 0) return false;
    if (n > 2) n = 2;
    if (n > max_points) n = max_points;
    for (int i = 0; i < n; i++) {
        const int base = 3 + i * 6;
        uint16_t nx = (uint16_t)(((buf[base] & 0x0f) << 8) | buf[base + 1]);
        uint16_t ny = (uint16_t)(((buf[base + 2] & 0x0f) << 8) | buf[base + 3]);
        map_point(nx, ny, &out[i].x, &out[i].y);
        out[i].id = (uint8_t)((buf[base + 2] >> 4) & 0x0f);
        out[i].strength = 1;
    }
    return true;
}
