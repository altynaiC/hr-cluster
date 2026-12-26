#include <math.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "esp_check.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "os/os_mbuf.h"
#include "services/gap/ble_svc_gap.h"

#include "esp_hosted.h"
#include "esp_hosted_misc.h"
#include "hr_client.h"
#include "nav_client.h"

#define TAG               "hr_client"
#define HR_SVC_UUID16     0x180D
#define HRM_CHAR_UUID16   0x2A37
#define CCCD_UUID16       0x2902

#define SCAN_WINDOW_MS     4000
#define CONNECT_TIMEOUT_MS 4000
#define GATT_STEP_TIMEOUT  pdMS_TO_TICKS(6000)
#define MAX_CANDIDATES     6
#define RR_HISTORY         20
#define NOTIFY_MAX         32

#define HR_FLAG_HR_16BIT    0x01
#define HR_FLAG_CONTACT     0x02
#define HR_FLAG_CONTACT_DET 0x04
#define HR_FLAG_ENERGY      0x08
#define HR_FLAG_RR          0x10

static const ble_uuid16_t s_hrm_chr = BLE_UUID16_INIT(HRM_CHAR_UUID16);
static const ble_uuid16_t s_cccd = BLE_UUID16_INIT(CCCD_UUID16);

typedef struct {
    ble_addr_t addr;
    int8_t rssi;
    bool has_hr_service;
    char name[32];
} candidate_t;

static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_sem_sync;
static SemaphoreHandle_t s_sem_scan_done;
static SemaphoreHandle_t s_sem_conn;
static SemaphoreHandle_t s_sem_discovered;

/* Read-only capability probe (GATT service / characteristic enumeration +
 * battery level) so we can tell what data beyond heart rate the sensor has. */
#define MAX_SVCS_ENUM 24
typedef struct {
    uint16_t u16;
    uint16_t start;
    uint16_t end;
    char ustr[48];
} svc_info_t;
static svc_info_t s_svcs[MAX_SVCS_ENUM];
static int s_svc_cnt;
static const svc_info_t *s_chr_ctx;
static uint16_t s_batt_chr_handle;
static uint16_t s_name_chr_handle;
static uint16_t s_loc_chr_handle;
static uint8_t s_batt_pct = 0xFF;
static volatile bool s_disc_active;
static portMUX_TYPE s_skip_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_skip_addr[6];
static int64_t s_skip_until_us;
static uint8_t s_loc = 0xFF;
static char s_dev_name[32];
static TimerHandle_t s_batt_timer;
static SemaphoreHandle_t s_sem_subscribed;
static SemaphoreHandle_t s_sem_disconnected;
static hr_snapshot_t s_snap;

static candidate_t s_cands[MAX_CANDIDATES];
static int s_cand_cnt;

static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static volatile bool s_link_up;
static uint16_t s_hrm_val_handle;
static uint16_t s_hrm_cccd_handle;
static volatile int s_gatt_status;
static ble_addr_t s_peer;
static int64_t s_conn_start_us;
static uint8_t s_own_addr_type;

/* guarded by s_lock */
static uint16_t s_rr[RR_HISTORY];
static int s_rr_cnt;
static uint32_t s_stat_sum;
static uint32_t s_stat_cnt;

static void drain(SemaphoreHandle_t sem)
{
    while (xSemaphoreTake(sem, 0) == pdTRUE) {
    }
}

static void set_state(hr_state_t state)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_snap.state = state;
    xSemaphoreGive(s_lock);
}

static bool name_matches(const char *name)
{
    const char *want = CONFIG_HR_TARGET_NAME;
    if (want[0] == '\0') {
        return true;
    }
    size_t wl = strlen(want);
    for (const char *p = name; *p; p++) {
        if (strncasecmp(p, want, wl) == 0) {
            return true;
        }
    }
    return false;
}

static bool uuid_is_128bit_hr(const ble_uuid128_t *u)
{
    /* 0000180d-0000-1000-8000-00805f9b34fb, least significant byte first */
    static const uint8_t want[16] = {
        0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
        0x00, 0x10, 0x00, 0x00, 0x0d, 0x18, 0x00, 0x00,
    };
    return memcmp(u->value, want, sizeof(want)) == 0;
}

/* Caller holds s_lock when writing stats, and the values are only read under it. */
static void add_rr(uint16_t rr)
{
    if (s_rr_cnt == RR_HISTORY) {
        memmove(&s_rr[0], &s_rr[1], (RR_HISTORY - 1) * sizeof(s_rr[0]));
        s_rr_cnt--;
    }
    s_rr[s_rr_cnt++] = rr;
    if (s_rr_cnt < 2) {
        return;
    }
    uint32_t sum_sq = 0;
    for (int i = 1; i < s_rr_cnt; i++) {
        int32_t d = (int32_t)s_rr[i] - (int32_t)s_rr[i - 1];
        sum_sq += (uint32_t)(d * d);
    }
    s_snap.rmssd_ms = (uint16_t)(sqrtf((float)sum_sq / (float)(s_rr_cnt - 1)) + 0.5f);
}

static void reset_stats(void)
{
    s_snap.bpm = 0;
    s_snap.avg_bpm = 0;
    s_snap.min_bpm = 0;
    s_snap.max_bpm = 0;
    s_snap.samples = 0;
    s_snap.rmssd_ms = 0;
    s_snap.history_len = 0;
    s_snap.history_head = 0;
    s_stat_sum = 0;
    s_stat_cnt = 0;
    s_rr_cnt = 0;
}

static void candidate_add(const ble_addr_t *addr, int8_t rssi, bool hrs, const char *name)
{
    for (int i = 0; i < s_cand_cnt; i++) {
        if (ble_addr_cmp(&s_cands[i].addr, addr) == 0) {
            s_cands[i].rssi = rssi;
            s_cands[i].has_hr_service |= hrs;
            if (name[0] && !s_cands[i].name[0]) {
                strlcpy(s_cands[i].name, name, sizeof(s_cands[i].name));
            }
            return;
        }
    }
    if (s_cand_cnt >= MAX_CANDIDATES) {
        return;
    }
    s_cands[s_cand_cnt].addr = *addr;
    s_cands[s_cand_cnt].rssi = rssi;
    s_cands[s_cand_cnt].has_hr_service = hrs;
    strlcpy(s_cands[s_cand_cnt].name, name, sizeof(s_cands[s_cand_cnt].name));
    s_cand_cnt++;
}

static void on_disc(struct ble_gap_disc_desc *disc)
{
    struct ble_hs_adv_fields fields;
    if (ble_hs_adv_parse_fields(&fields, disc->data, disc->length_data) != 0) {
        return;
    }

    bool hrs = false;
    for (int i = 0; i < fields.num_uuids16; i++) {
        if (ble_uuid_u16(&fields.uuids16[i].u) == HR_SVC_UUID16) {
            hrs = true;
        }
    }
    for (int i = 0; i < fields.num_uuids128 && !hrs; i++) {
        hrs = uuid_is_128bit_hr(&fields.uuids128[i]);
    }

    char name[32] = {0};
    if (fields.name && fields.name_len) {
        size_t n = fields.name_len < sizeof(name) - 1 ? fields.name_len : sizeof(name) - 1;
        memcpy(name, fields.name, n);
    }

    if (!hrs && !name[0]) {
        return;
    }
    ESP_LOGI(TAG, "advertiser \"%s\" rssi=%d%s", name[0] ? name : "(unnamed)", disc->rssi,
             hrs ? " [0x180D]" : "");
    if (hrs) {
        /* List every 16-bit service UUID this HR broadcaster advertises, so we
         * can tell whether cadence (CSC 0x1816 / RSC 0x1814) or anything else
         * is advertised alongside heart rate. Rate-limited per address. */
        static uint8_t s_last_adv_addr[6];
        static int64_t s_last_adv_log_us;
        int64_t now_us = esp_timer_get_time();
        bool same_addr = memcmp(s_last_adv_addr, disc->addr.val, 6) == 0;
        if (!same_addr || now_us - s_last_adv_log_us > 15000000) {
            memcpy(s_last_adv_addr, disc->addr.val, 6);
            s_last_adv_log_us = now_us;
            char ubuf[160];
            int pos = snprintf(ubuf, sizeof(ubuf), "adv uuids16:");
            for (int i = 0; i < fields.num_uuids16 && pos < (int)sizeof(ubuf) - 8; i++) {
                pos += snprintf(ubuf + pos, sizeof(ubuf) - pos, " 0x%04X",
                                ble_uuid_u16(&fields.uuids16[i].u));
            }
            ESP_LOGI(TAG, "HR adv name=\"%s\" uuids16_cnt=%d%s ap=%u |%s| (cadence CSC=0x1816 RSC=0x1814)",
                     name[0] ? name : "(unnamed)", fields.num_uuids16,
                     fields.uuids16_is_complete ? " (complete)" : " (incomplete)",
                     fields.appearance, ubuf);
        }
    }
    candidate_add(&disc->addr, disc->rssi, hrs, name);
}

static void on_notify(const uint8_t *data, uint16_t len)
{
    if (len < 2) {
        return;
    }
    const uint8_t flags = data[0];
    uint16_t bpm;
    int idx;

    if (flags & HR_FLAG_HR_16BIT) {
        if (len < 3) {
            return;
        }
        bpm = data[1] | (data[2] << 8);
        idx = 3;
    } else {
        bpm = data[1];
        idx = 2;
    }

    uint16_t rr[2];
    int rr_cnt = 0;
    if (flags & HR_FLAG_ENERGY) {
        idx += 2;
    }
    if (flags & HR_FLAG_RR) {
        while (rr_cnt < 2 && len >= idx + 2) {
            rr[rr_cnt++] = data[idx] | (data[idx + 1] << 8);
            idx += 2;
        }
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_snap.bpm = bpm;
    s_snap.contact_supported = (flags & HR_FLAG_CONTACT) != 0;
    s_snap.contact_detected = (flags & HR_FLAG_CONTACT_DET) != 0;

    if (bpm >= 30 && bpm <= 250) {
        for (int i = 0; i < rr_cnt; i++) {
            add_rr(rr[i]);
        }
        if (s_stat_cnt == 0 || bpm < s_snap.min_bpm) {
            s_snap.min_bpm = bpm;
        }
        if (bpm > s_snap.max_bpm) {
            s_snap.max_bpm = bpm;
        }
        s_stat_sum += bpm;
        s_stat_cnt++;
        s_snap.samples = s_stat_cnt;
        s_snap.avg_bpm = (uint16_t)((s_stat_sum + s_stat_cnt / 2) / s_stat_cnt);

        s_snap.history[s_snap.history_head] = bpm;
        s_snap.history_head = (s_snap.history_head + 1) % CONFIG_HR_STATS_HISTORY;
        if (s_snap.history_len < CONFIG_HR_STATS_HISTORY) {
            s_snap.history_len++;
        }
    }
    xSemaphoreGive(s_lock);

    /* Low-rate link health / decode probe (first 3 packets, then every 10th) */
    if (s_stat_cnt <= 3 || s_stat_cnt % 10 == 0) {
        ESP_LOGI(TAG, "notify bpm=%u flags=0x%02x rr=%d rmssd=%u samples=%u",
                 (unsigned)bpm, (unsigned)flags, rr_cnt,
                 (unsigned)s_snap.rmssd_ms, (unsigned)s_stat_cnt);
    }
}

static int disc_svc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_svc *svc, void *arg)
{
    (void)conn_handle;
    (void)arg;
    if (error->status == 0) {
        if (svc != NULL && s_svc_cnt < MAX_SVCS_ENUM) {
            svc_info_t *info = &s_svcs[s_svc_cnt];
            info->u16 = ble_uuid_u16(&svc->uuid.u);
            info->start = svc->start_handle;
            info->end = svc->end_handle;
            ble_uuid_to_str(&svc->uuid.u, info->ustr);
            s_svc_cnt++;
        }
        return 0;
    }
    xSemaphoreGive(s_sem_discovered);
    return 0;
}

static int disc_chr_all_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                           const struct ble_gatt_chr *chr, void *arg)
{
    (void)conn_handle;
    (void)arg;
    if (error->status == 0) {
        if (chr != NULL && s_chr_ctx != NULL) {
            char cstr[48];
            ble_uuid_to_str(&chr->uuid.u, cstr);
            uint8_t p = chr->properties;
            char pbuf[48] = {0};
            if (p & BLE_GATT_CHR_PROP_READ) strcat(pbuf, "R");
            if (p & BLE_GATT_CHR_PROP_WRITE) strcat(pbuf, "W");
            if (p & BLE_GATT_CHR_PROP_WRITE_NO_RSP) strcat(pbuf, "w");
            if (p & BLE_GATT_CHR_PROP_NOTIFY) strcat(pbuf, "N");
            if (p & BLE_GATT_CHR_PROP_INDICATE) strcat(pbuf, "I");
            ESP_LOGD(TAG, "  chr %s [%s] h=%u", cstr, pbuf, chr->val_handle);
            if (ble_uuid_u16(&chr->uuid.u) == 0x2A19 &&
                (chr->properties & BLE_GATT_CHR_PROP_READ)) {
                s_batt_chr_handle = chr->val_handle;
            }
            if (ble_uuid_u16(&chr->uuid.u) == 0x2A00 &&
                (chr->properties & BLE_GATT_CHR_PROP_READ)) {
                s_name_chr_handle = chr->val_handle;
            }
            if (ble_uuid_u16(&chr->uuid.u) == 0x2A38 &&
                (chr->properties & BLE_GATT_CHR_PROP_READ)) {
                s_loc_chr_handle = chr->val_handle;
            }
        }
        return 0;
    }
    xSemaphoreGive(s_sem_discovered);
    return 0;
}

typedef struct {
    uint8_t *u8_dst;
    char *str_dst;
    size_t str_cap;
} read_dst_t;

static int generic_read_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                           struct ble_gatt_attr *attr, void *arg)
{
    (void)conn_handle;
    read_dst_t *d = arg;
    if (error->status == 0 && attr != NULL && attr->om != NULL) {
        if (d != NULL && d->u8_dst != NULL) {
            uint8_t b = 0;
            if (ble_hs_mbuf_to_flat(attr->om, &b, 1, NULL) == 0) *d->u8_dst = b;
        }
        if (d != NULL && d->str_dst != NULL) {
            uint16_t len = OS_MBUF_PKTLEN(attr->om);
            if (len >= d->str_cap) len = (uint16_t)(d->str_cap - 1);
            if (len > 0) {
                ble_hs_mbuf_to_flat(attr->om, d->str_dst, len, NULL);
            }
            d->str_dst[len] = '\0';
        }
    }
    if (error->status != 0 && error->status != BLE_HS_EDONE) {
        ESP_LOGW(TAG, "attr read err status=%d", error->status);
    }
    xSemaphoreGive(s_sem_discovered);
    return 0;
}

static bool read_attr_sync(uint16_t handle, read_dst_t *dst, uint32_t timeout_ms)
{
    if (!s_link_up) {
        return false;
    }
    drain(s_sem_discovered);
    if (ble_gattc_read(s_conn_handle, handle, generic_read_cb, dst) != 0) {
        return false;
    }
    if (xSemaphoreTake(s_sem_discovered, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        return false;
    }
    return s_link_up;
}

static void batt_timer_cb(TimerHandle_t t)
{
    (void)t;
    /* Called on the FreeRTOS timer daemon task; read battery if still connected. */
    if (s_batt_chr_handle == 0 || s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    read_dst_t d = { .u8_dst = &s_batt_pct };
    if (read_attr_sync(s_batt_chr_handle, &d, 1500)) {
        ESP_LOGI(TAG, "battery refresh: %u %%", (unsigned)s_batt_pct);
    }
}

static void enum_services_and_battery(void)
{
    s_svc_cnt = 0;
    s_batt_chr_handle = 0;
    s_name_chr_handle = 0;
    s_loc_chr_handle = 0;
    s_batt_pct = 0xFF;
    s_loc = 0xFF;
    s_dev_name[0] = '\0';
    drain(s_sem_discovered);
    if (ble_gattc_disc_all_svcs(s_conn_handle, disc_svc_cb, NULL) != 0) {
        return;
    }
    if (xSemaphoreTake(s_sem_discovered, GATT_STEP_TIMEOUT) != pdTRUE || !s_link_up) {
        return;
    }
    for (int i = 0; i < s_svc_cnt; i++) {
        if (!s_link_up) {
            s_chr_ctx = NULL;
            return;
        }
        ESP_LOGI(TAG, "gatt svc %s (0x%04x) h=[%u..%u]", s_svcs[i].ustr, s_svcs[i].u16,
                 s_svcs[i].start, s_svcs[i].end);
        s_chr_ctx = &s_svcs[i];
        drain(s_sem_discovered);
        if (ble_gattc_disc_all_chrs(s_conn_handle, s_svcs[i].start, s_svcs[i].end,
                                    disc_chr_all_cb, NULL) != 0) {
            continue;
        }
        xSemaphoreTake(s_sem_discovered, GATT_STEP_TIMEOUT);
    }
    s_chr_ctx = NULL;
    if (!s_link_up) {
        return;
    }

    if (s_name_chr_handle != 0) {
        read_dst_t dn = { .str_dst = s_dev_name, .str_cap = sizeof(s_dev_name) };
        if (read_attr_sync(s_name_chr_handle, &dn, GATT_STEP_TIMEOUT)) {
            ESP_LOGI(TAG, "GAP device name: \"%s\"", s_dev_name);
        }
    }
    if (s_loc_chr_handle != 0) {
        read_dst_t dl = { .u8_dst = &s_loc };
        if (read_attr_sync(s_loc_chr_handle, &dl, GATT_STEP_TIMEOUT)) {
            static const char *loc_name[] = { "Other", "Chest", "Wrist", "Finger", "Hand",
                                              "Ear Lobe", "Foot" };
            uint8_t l = s_loc;
            ESP_LOGI(TAG, "sensor location: %u (%s)", (unsigned)l,
                     l < 7 ? loc_name[l] : "vendor-specific");
        }
    }
    if (s_batt_chr_handle != 0) {
        read_dst_t db = { .u8_dst = &s_batt_pct };
        if (read_attr_sync(s_batt_chr_handle, &db, GATT_STEP_TIMEOUT) && s_batt_pct <= 100) {
            ESP_LOGI(TAG, "battery level: %u %%", (unsigned)s_batt_pct);
        }
        /* Refresh battery every 60 s while connected (CCCD notification not
         * enabled to keep the attribute handle table simple). */
        if (s_batt_timer == NULL) {
            s_batt_timer = xTimerCreate("hr_batt", pdMS_TO_TICKS(60000), pdTRUE, NULL, batt_timer_cb);
        }
        if (s_batt_timer != NULL) {
            xTimerStart(s_batt_timer, pdMS_TO_TICKS(100));
        }
    }

}

static void stop_extra_attr_timer(void)
{
    if (s_batt_timer != NULL) {
        xTimerStop(s_batt_timer, pdMS_TO_TICKS(200));
    }
    s_batt_pct = 0xFF;
    s_loc = 0xFF;
    s_dev_name[0] = '\0';
}

static int disc_chr_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_chr *chr, void *arg)
{
    if (error->status == 0) {
        if (chr != NULL && s_hrm_val_handle == 0) {
            s_hrm_val_handle = chr->val_handle;
        }
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        s_gatt_status = error->status;
    }
    xSemaphoreGive(s_sem_discovered);
    return 0;
}

static int disc_dsc_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                       uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    if (error->status == 0) {
        /* Only the descriptor that belongs to this characteristic is of interest. */
        if (s_hrm_cccd_handle == 0 && dsc != NULL &&
            dsc->handle > chr_val_handle && dsc->handle <= chr_val_handle + 4 &&
            ble_uuid_cmp(&dsc->uuid.u, &s_cccd.u) == 0) {
            s_hrm_cccd_handle = dsc->handle;
        }
        return 0;
    }
    if (error->status != BLE_HS_EDONE) {
        s_gatt_status = error->status;
    }
    xSemaphoreGive(s_sem_subscribed);
    return 0;
}

static int write_cb(uint16_t conn_handle, const struct ble_gatt_error *error,
                    struct ble_gatt_attr *attr, void *arg)
{
    if (error->status != 0 && error->status != BLE_HS_EDONE) {
        s_gatt_status = error->status;
    }
    xSemaphoreGive(s_sem_subscribed);
    return 0;
}

static int gap_event_cb(struct ble_gap_event *ev, void *arg)
{
    switch (ev->type) {
    case BLE_GAP_EVENT_DISC:
        on_disc(&ev->disc);
        return 0;
    case BLE_GAP_EVENT_DISC_COMPLETE:
        xSemaphoreGive(s_sem_scan_done);
        return 0;
    case BLE_GAP_EVENT_CONNECT:
        s_conn_handle = ev->connect.conn_handle;
        s_link_up = (ev->connect.status == 0);
        s_gatt_status = ev->connect.status;
        if (ev->connect.status == 0) {
            s_conn_start_us = esp_timer_get_time();
        }
        xSemaphoreGive(s_sem_conn);
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGW(TAG, "link lost (reason=%d)", ev->disconnect.reason);
        s_link_up = false;
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_gatt_status = BLE_HS_EUNKNOWN;   /* nonzero so pending subscribe() checks fail */
        /* Wake GATT steps blocked on subscribe/enum so they abort immediately
         * instead of sitting out the 6 s GATT_STEP_TIMEOUT. */
        xSemaphoreGive(s_sem_discovered);
        xSemaphoreGive(s_sem_subscribed);
        xSemaphoreGive(s_sem_disconnected);
        return 0;
    case BLE_GAP_EVENT_NOTIFY_RX: {
        if (ev->notify_rx.om == NULL) {
            return 0;
        }
        if (ev->notify_rx.attr_handle != s_hrm_val_handle) {
            return 0;
        }
        uint8_t buf[NOTIFY_MAX];
        uint16_t len = OS_MBUF_PKTLEN(ev->notify_rx.om);
        if (len > sizeof(buf)) {
            len = sizeof(buf);
        }
        if (os_mbuf_copydata(ev->notify_rx.om, 0, len, buf) == 0) {
            on_notify(buf, len);
        }
        return 0;
    }
    default:
        return 0;
    }
}

static bool pick_target(void)
{
    int best = -1;
    int64_t now_us = esp_timer_get_time();
    uint8_t skip_addr[6];
    int64_t skip_until_us;
    taskENTER_CRITICAL(&s_skip_mux);
    memcpy(skip_addr, s_skip_addr, 6);
    skip_until_us = s_skip_until_us;
    taskEXIT_CRITICAL(&s_skip_mux);
    /* Two passes: first avoid the skipped peer (if switch_device was asked),
     * then fall back to ignoring the skip so a single sensor still reconnects. */
    for (int pass = 0; pass < 2 && best < 0; pass++) {
        for (int i = 0; i < s_cand_cnt; i++) {
            if (!s_cands[i].has_hr_service || !name_matches(s_cands[i].name)) {
                continue;
            }
            if (pass == 0 && skip_until_us > now_us &&
                memcmp(s_cands[i].addr.val, skip_addr, 6) == 0) {
                continue;
            }
            if (best < 0 || s_cands[i].rssi > s_cands[best].rssi) {
                best = i;
            }
        }
    }
    if (best < 0) {
        return false;
    }

    s_peer = s_cands[best].addr;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_snap.name, s_cands[best].name, sizeof(s_snap.name));
    s_snap.rssi = s_cands[best].rssi;
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "connecting to \"%s\" %02x:%02x:%02x:%02x:%02x:%02x",
             s_cands[best].name[0] ? s_cands[best].name : "unnamed", s_peer.val[5],
             s_peer.val[4], s_peer.val[3], s_peer.val[2], s_peer.val[1], s_peer.val[0]);
    return true;
}

static bool subscribe(void)
{
    s_gatt_status = 0;
    s_hrm_val_handle = 0;
    s_hrm_cccd_handle = 0;
    drain(s_sem_discovered);
    drain(s_sem_subscribed);

    /* Searching the whole attribute range by UUID avoids assuming a service layout. */
    if (ble_gattc_disc_chrs_by_uuid(s_conn_handle, 0x0001, 0xffff, &s_hrm_chr.u, disc_chr_cb,
                                    NULL) != 0) {
        return false;
    }
    if (xSemaphoreTake(s_sem_discovered, GATT_STEP_TIMEOUT) != pdTRUE || !s_link_up) {
        return false;
    }
    if (s_hrm_val_handle == 0 || s_gatt_status != 0) {
        ESP_LOGW(TAG, "no heart-rate characteristic (status=%d)", s_gatt_status);
        return false;
    }

    if (ble_gattc_disc_all_dscs(s_conn_handle, s_hrm_val_handle,
                                s_hrm_val_handle + 4, disc_dsc_cb, NULL) != 0) {
        return false;
    }
    if (xSemaphoreTake(s_sem_subscribed, GATT_STEP_TIMEOUT) != pdTRUE || !s_link_up) {
        return false;
    }
    if (s_hrm_cccd_handle == 0) {
        ESP_LOGW(TAG, "heart-rate characteristic has no CCCD");
        return false;
    }

    const uint8_t notify_on[2] = { 0x01, 0x00 };
    s_gatt_status = 0;
    drain(s_sem_subscribed);
    if (ble_gattc_write_flat(s_conn_handle, s_hrm_cccd_handle, notify_on, sizeof(notify_on),
                             write_cb, NULL) != 0) {
        return false;
    }
    if (xSemaphoreTake(s_sem_subscribed, GATT_STEP_TIMEOUT) != pdTRUE || !s_link_up) {
        return false;
    }
    if (s_gatt_status != 0) {
        ESP_LOGW(TAG, "CCCD write failed (status=%d)", s_gatt_status);
        return false;
    }

    ESP_LOGI(TAG, "subscribed (val=%u cccd=%u)", s_hrm_val_handle, s_hrm_cccd_handle);

    /* Enumerate every GATT service / characteristic the sensor exposes, to find
     * out whether it also offers cadence (CSC 0x1816 / RSC 0x1814) or other
     * profiles beyond heart rate, and read the standard battery level. */
    enum_services_and_battery();
    return s_link_up;
}

static void session_reset_if_new_peer(void)
{
    static ble_addr_t last;
    static bool have_last;

    if (have_last && ble_addr_cmp(&last, &s_peer) == 0) {
        return;
    }
    last = s_peer;
    have_last = true;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    reset_stats();
    xSemaphoreGive(s_lock);
}

static void hr_task(void *arg)
{
    xSemaphoreTake(s_sem_sync, portMAX_DELAY);
    if (ble_hs_util_ensure_addr(0) != 0) {
        ESP_LOGE(TAG, "no usable BLE identity address");
        vTaskDelete(NULL);
        return;
    }
    ble_hs_id_infer_auto(0, &s_own_addr_type);

    while (1) {
        /* The phone (peripheral role) and the heart-rate strap (central role)
         * may be connected at the same time: MAX_CONNECTIONS=2 and
         * HOST_ALLOW_CONNECT_WITH_SCAN=y. Keep scanning/connecting as usual so
         * the NAV page can show heart rate even while BikeHud is linked. */
        set_state(HR_STATE_SCANNING);
        s_cand_cnt = 0;
        drain(s_sem_scan_done);

        const struct ble_gap_disc_params disc_params = {
            .itvl = 96,               /* 60 ms, in 0.625 ms units */
            .window = 48,             /* 30 ms */
            .passive = 1,
            .filter_duplicates = 0,   /* ADV and SCAN_RSP carry different parts of the name/UUID */
        };
        int64_t t_scan0 = esp_timer_get_time();
        int disc_rc = ble_gap_disc(s_own_addr_type, SCAN_WINDOW_MS, &disc_params, gap_event_cb, NULL);
        if (disc_rc != 0) {
            s_disc_active = false;
            ESP_LOGW(TAG, "ble_gap_disc failed rc=%d (blocked %lld ms), retry in 2s",
                     disc_rc, (long long)((esp_timer_get_time() - t_scan0) / 1000));
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }
        s_disc_active = true;
        bool scan_sem_ok = xSemaphoreTake(s_sem_scan_done, pdMS_TO_TICKS(SCAN_WINDOW_MS + 3000)) == pdTRUE;
        s_disc_active = false;
        int64_t t_canc0 = esp_timer_get_time();
        ble_gap_disc_cancel();
        int64_t t_scandone = esp_timer_get_time();
        if (!scan_sem_ok || t_scandone - t_scan0 > (SCAN_WINDOW_MS + 1500) * 1000LL) {
            ESP_LOGW(TAG, "scan phase slow/timeout: sem=%d total=%lld ms cancel=%lld ms",
                     (int)scan_sem_ok, (long long)((t_scandone - t_scan0) / 1000),
                     (long long)((t_scandone - t_canc0) / 1000));
        }

        if (!pick_target()) {
            ESP_LOGI(TAG, "no heart-rate broadcaster in range");
            continue;
        }

        set_state(HR_STATE_CONNECTING);
        const struct ble_gap_conn_params conn_params = {
            /* HCI_LE_Create_Connection requires scan_itvl/scan_window in 0x0004..0x4000;
             * leaving them 0 makes the controller reject with 0x12 Invalid HCI Command
             * Parameters. NimBLE's own default is 0x0010 (10 ms). */
            .scan_itvl = 0x0010,           /* 10 ms, in 0.625 ms units */
            .scan_window = 0x0010,         /* 10 ms */
            .itvl_min = 0x0f,              /* 18.75 ms */
            .itvl_max = 0x28,              /* 50 ms */
            .latency = 0,
            .supervision_timeout = 1000,   /* 10 s */
        };
        drain(s_sem_conn);
        s_gatt_status = -1;
        int64_t t_conn0 = esp_timer_get_time();
        int conn_rc = ble_gap_connect(s_own_addr_type, &s_peer, CONNECT_TIMEOUT_MS, &conn_params,
                                      gap_event_cb, NULL);
        if (conn_rc != 0) {
            ESP_LOGW(TAG, "ble_gap_connect failed rc=%d (blocked %lld ms)",
                     conn_rc, (long long)((esp_timer_get_time() - t_conn0) / 1000));
            continue;
        }
        if (xSemaphoreTake(s_sem_conn, pdMS_TO_TICKS(CONNECT_TIMEOUT_MS + 1000)) != pdTRUE ||
            s_gatt_status != 0) {
            ESP_LOGW(TAG, "connect establish failed status=%d after %lld ms",
                     s_gatt_status, (long long)((esp_timer_get_time() - t_conn0) / 1000));
            ble_gap_conn_cancel();
            continue;
        }
        drain(s_sem_disconnected);

        session_reset_if_new_peer();

        set_state(HR_STATE_SUBSCRIBING);
        int64_t t_sub0 = esp_timer_get_time();
        if (!subscribe()) {
            int64_t sub_ms = (esp_timer_get_time() - t_sub0) / 1000;
            int term_rc = ble_gap_terminate(s_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            int64_t t_w0 = esp_timer_get_time();
            xSemaphoreTake(s_sem_disconnected, pdMS_TO_TICKS(5000));
            int64_t w_ms = (esp_timer_get_time() - t_w0) / 1000;
            if (sub_ms > 500 || w_ms > 100) {
                ESP_LOGW(TAG, "subscribe abort took %lld ms, term rc=%d, disc wait %lld ms",
                         (long long)sub_ms, term_rc, (long long)w_ms);
            }
            continue;
        }

        set_state(HR_STATE_STREAMING);
        xSemaphoreTake(s_sem_disconnected, portMAX_DELAY);
        stop_extra_attr_timer();
        set_state(HR_STATE_RETRY);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void on_sync(void)
{
    ESP_LOGI(TAG, "BLE host ready");
    nav_client_host_synced();
    xSemaphoreGive(s_sem_sync);
}

static void on_reset(int reason)
{
    ESP_LOGE(TAG, "nimble reset (reason=%d)", reason);
}

static void host_task(void *param)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t hr_client_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_sem_sync = xSemaphoreCreateBinary();
    s_sem_scan_done = xSemaphoreCreateBinary();
    s_sem_conn = xSemaphoreCreateBinary();
    s_sem_discovered = xSemaphoreCreateBinary();
    s_sem_subscribed = xSemaphoreCreateBinary();
    s_sem_disconnected = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_lock && s_sem_sync && s_sem_scan_done && s_sem_conn &&
                            s_sem_discovered && s_sem_subscribed && s_sem_disconnected,
                        ESP_ERR_NO_MEM, TAG, "no memory for sync objects");

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_snap.state = HR_STATE_STARTING;
    xSemaphoreGive(s_lock);

    /* The controller lives in the ESP32-C6 and must be up before the host stack. */
    ESP_RETURN_ON_ERROR(esp_hosted_connect_to_slave(), TAG, "co-processor link failed");
    ESP_RETURN_ON_ERROR(esp_hosted_bt_controller_init(), TAG, "bt controller init failed");
    ESP_RETURN_ON_ERROR(esp_hosted_bt_controller_enable(), TAG, "bt controller enable failed");

    ESP_RETURN_ON_ERROR(nimble_port_init(), TAG, "nimble init failed");
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;

    /* NimBLE builds the ATT attribute table once, in ble_gatts_start() during
     * host startup. Every GATT service (GAP, GATT, our NUS 0xFFE0) must be
     * added BEFORE the host task starts, otherwise the phone's
     * discoverServices() sees an empty database and drops the link. */
    nav_client_register_gatt();

    nimble_port_freertos_init(host_task);
    xTaskCreate(hr_task, "hr_task", 4096, NULL, 5, NULL);
    return ESP_OK;
}

void hr_client_request_reconnect(bool switch_device)
{
    if (s_lock == NULL) {
        return;
    }
    int64_t now_us = esp_timer_get_time();
    taskENTER_CRITICAL(&s_skip_mux);
    memcpy(s_skip_addr, s_peer.val, sizeof(s_skip_addr));
    s_skip_until_us = switch_device ? (now_us + 30000000LL) : 0;
    taskEXIT_CRITICAL(&s_skip_mux);

    ESP_LOGI(TAG, "manual reconnect requested (switch_device=%d, disc=%d, conn=%u)",
             (int)switch_device, (int)s_disc_active, (unsigned)s_conn_handle);

    /* NimBLE GAP calls take the host stack lock internally and return after
     * enqueueing the HCI command; they do not block waiting for the peer. */
    uint16_t conn = s_conn_handle;
    if (conn != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    } else {
        ble_gap_conn_cancel();
    }
    if (s_disc_active) {
        ble_gap_disc_cancel();
    }
}

esp_err_t hr_client_snapshot(hr_snapshot_t *out)
{
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "null snapshot");
    if (s_lock == NULL) {
        memset(out, 0, sizeof(*out));
        out->state = HR_STATE_STARTING;
        out->battery_pct = 0xFF;
        out->sensor_loc = 0xFF;
        return ESP_OK;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_snap;
    out->battery_pct = s_batt_pct;
    out->sensor_loc = s_loc;
    if (out->name[0] == '\0' && s_dev_name[0] != '\0') {
        strlcpy(out->name, s_dev_name, sizeof(out->name));
    }
    if (s_snap.state == HR_STATE_STREAMING && s_conn_start_us) {
        out->connected_s = (uint32_t)((esp_timer_get_time() - s_conn_start_us) / 1000000);
    }
    xSemaphoreGive(s_lock);
    return ESP_OK;
}
