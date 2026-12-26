#include "nav_client.h"
#include "nav_map.h"
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "nimble/nimble_port.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "nav_client";

/* Nordic UART Service (NUS) UUIDs — matches BikeHud APK expectation.
 * Service: 0xFFE0, RX (phone->ESP32): 0xFFE1, TX (ESP32->phone): 0xFFE2 */
#define NUS_SVC_UUID16     0xFFE0
#define NUS_RX_CHR_UUID16  0xFFE1   /* phone writes here */
#define NUS_TX_CHR_UUID16  0xFFE2   /* ESP32 notifies here */

/* BikeHud protocol (android Proto.kt / firmware nav_model.cc, little endian):
 *   0x01 nav state, 77 bytes (81 with elevation profile):
 *        [1..2]  speed * 10 (km/h)     [3..4]  bearing * 10
 *        [5..8]  dist to next turn (m) [9..12] remaining (m)
 *        [13..14] eta (min)            [15]    maneuver
 *        [16..19] lat * 1e7            [20..23] lng * 1e7
 *        [24]    speed limit           [25..55] next road name (UTF-8, NUL)
 *        [57]    flags                 [65..66] clock (minutes since midnight)
 *        [67]    next maneuver         [72]    grade %
 *   0x05 map frame meta (id at [22..23]), 0x02 map chunk, 0x06 map commit
 *        (id at [1..2]) -> board answers 0x83 [id_lo, id_hi, status, ...]
 *   0x07 settings write, 0x08 ask settings -> board answers 0x81 [count, k,v...]
 *   0x09 weather, 0x0A Opus speech packet (ignored: this board has no map
 *        renderer and no speaker). */
#define NAV_PKT_STATE      0x01
#define NAV_PKT_CHUNK      0x02
#define NAV_PKT_META       0x05
#define NAV_PKT_COMMIT     0x06
#define NAV_PKT_SETTINGS   0x07
#define NAV_PKT_ASK        0x08
#define NAV_PKT_WX         0x09
#define NAV_PKT_SPEECH     0x0A
#define NAV_PKT_SET_REPLY  0x81
#define NAV_PKT_FRAME_ACK  0x83
#define NAV_FRAME_OK       0

static const ble_uuid16_t s_svc_uuid   = BLE_UUID16_INIT(NUS_SVC_UUID16);
static const ble_uuid16_t s_rx_uuid    = BLE_UUID16_INIT(NUS_RX_CHR_UUID16);
static const ble_uuid16_t s_tx_uuid    = BLE_UUID16_INIT(NUS_TX_CHR_UUID16);

/* Latest snapshot, updated from the GATT write callback. */
static nav_snapshot_t s_snap;
static portMUX_TYPE s_snap_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_phone_connected;
static bool s_initialized;
static bool s_gatt_registered;
static bool s_adv_active;

/* GATT characteristic access. */
static uint16_t s_rx_val_handle;
static uint16_t s_tx_val_handle;
static bool s_subscribed;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;

/* Diagnostics only. */
static uint32_t s_rx_pkts;

/* Outgoing notifications (0x81 settings reply, 0x83 frame ack) go through a
 * tiny task: ble_gatts_notify_custom() takes the NimBLE host lock, which is
 * not safe to do from inside the ATT access callback (chr_access) where the
 * write arrives. */
#define NAV_NOTE_MAX   12
typedef struct {
    uint16_t len;
    uint8_t data[NAV_NOTE_MAX];
} nav_note_t;
static QueueHandle_t s_q_note;

static int gap_event_cb(struct ble_gap_event *event, void *arg);

static void nav_note_task(void *arg)
{
    (void)arg;
    nav_note_t n;
    while (1) {
        if (xQueueReceive(s_q_note, &n, portMAX_DELAY) != pdTRUE) continue;
        uint16_t conn = s_conn_handle;
        if (!s_phone_connected || conn == BLE_HS_CONN_HANDLE_NONE) continue;
        struct os_mbuf *om = ble_hs_mbuf_from_flat(n.data, n.len);
        if (!om) continue;
        int rc = ble_gatts_notify_custom(conn, s_tx_val_handle, om);
        if (rc != 0) ESP_LOGD(TAG, "notify 0x%02X rc=%d", n.data[0], rc);
    }
}

static void nav_note_send(const uint8_t *data, size_t len)
{
    if (!s_q_note || len == 0 || len > NAV_NOTE_MAX) return;
    nav_note_t n;
    n.len = (uint16_t)len;
    memcpy(n.data, data, len);
    if (xQueueSend(s_q_note, &n, 0) != pdTRUE) {
        ESP_LOGD(TAG, "note queue full, dropped 0x%02X", data[0]);
    }
}

static void nav_send_settings_reply(void)
{
    /* No board-side settings to report: count = 0 is a valid empty list. */
    const uint8_t out[2] = { NAV_PKT_SET_REPLY, 0x00 };
    nav_note_send(out, sizeof(out));
}

void nav_client_send_frame_ack(uint16_t id, uint8_t status, uint16_t roads, uint16_t pois)
{
    uint8_t out[8];
    out[0] = NAV_PKT_FRAME_ACK;
    out[1] = (uint8_t)(id & 0xff);
    out[2] = (uint8_t)(id >> 8);
    out[3] = status;
    out[4] = (uint8_t)(roads & 0xff);
    out[5] = (uint8_t)(roads >> 8);
    out[6] = (uint8_t)(pois & 0xff);
    out[7] = (uint8_t)(pois >> 8);
    nav_note_send(out, sizeof(out));
}

static void start_advertising(void)
{
    if (!s_initialized || s_adv_active || !ble_hs_synced()) return;

    struct ble_hs_adv_fields adv = {0};
    adv.flags = BLE_HS_ADV_F_DISC_GEN;
    adv.name = (uint8_t *)"BikeHud";
    adv.name_len = strlen((char *)adv.name);
    adv.name_is_complete = 1;
    const ble_uuid16_t svc16 = BLE_UUID16_INIT(NUS_SVC_UUID16);
    adv.uuids16 = (void *)&svc16;
    adv.num_uuids16 = 1;
    adv.uuids16_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&adv);
    if (rc != 0) {
        ESP_LOGW(TAG, "adv_set_fields rc=%d", rc);
        return;
    }

    struct ble_gap_adv_params ap = {0};
    ap.conn_mode = BLE_GAP_CONN_MODE_UND;
    ap.disc_mode = BLE_GAP_DISC_MODE_GEN;
    rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, BLE_HS_FOREVER,
                           &ap, gap_event_cb, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "adv_start rc=%d", rc);
        return;
    }
    s_adv_active = true;
    ESP_LOGI(TAG, "advertising as BikeHud (NUS 0xFFE0)");
}

/* --- BikeHud packet parsing ------------------------------------------ */

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* BikeHud maneuver -> our turn_icon (nav_client.h):
 *   1 straight, 2 left, 3 right, 4 slight left, 5 slight right, 6 u-turn,
 *   7 arrive; 0 = no active route. */
static uint8_t turn_icon_from_maneuver(uint8_t m)
{
    switch (m) {
    case 1: return 0;    /* straight */
    case 2: return 1;    /* left */
    case 3: return 2;    /* right */
    case 4: return 3;    /* slight left */
    case 5: return 4;    /* slight right */
    case 6: return 5;    /* u-turn */
    case 7: return 7;    /* arrive */
    default: return 0xFF; /* 0 = no route */
    }
}

static void on_nav_state(const uint8_t *d, size_t len)
{
    if (len < 57) return;

    nav_snapshot_t n;
    memset(&n, 0, sizeof(n));
    n.valid = true;
    n.speed_kmh = (uint16_t)(rd16(d + 1) / 10u);
    uint32_t dist = rd32(d + 5);
    n.next_dist_m = dist > 65535u ? 65535u : (uint16_t)dist;
    n.turn_icon = turn_icon_from_maneuver(d[15]);

    /* Road name: UTF-8, NUL terminated inside d[25..55]; keep it on a UTF-8
     * boundary when truncating to road_name[24]. */
    char raw[32];
    memcpy(raw, d + 25, 31);
    raw[31] = '\0';
    size_t rl = strlen(raw);
    if (rl > sizeof(n.road_name) - 1) {
        rl = sizeof(n.road_name) - 1;
        while (rl > 0 && ((uint8_t)raw[rl] & 0xC0) == 0x80) rl--;
    }
    memcpy(n.road_name, raw, rl);
    n.road_name[rl] = '\0';

    /* Clock: minutes since midnight, 0xFFFF when the phone does not know. */
    if (len >= 67) {
        uint16_t cm = rd16(d + 65);
        if (cm < 24u * 60u) {
            n.hour = (uint8_t)(cm / 60u);
            n.minute = (uint8_t)(cm % 60u);
        }
    }

    /* Extended fields used by the map view. */
    n.bearing_d10 = rd16(d + 3);
    n.lat_e7 = (int32_t)rd32(d + 16);
    n.lng_e7 = (int32_t)rd32(d + 20);
    n.remain_m = rd32(d + 9);
    n.eta_min = rd16(d + 13);
    if (len >= 68) {
        n.speed_limit = d[24];
        n.flags = d[57];
        n.progress_pm = rd16(d + 63);
        n.next_turn_icon = turn_icon_from_maneuver(d[67]);
    } else {
        n.next_turn_icon = 0xFF;
        n.progress_pm = 0xFFFF;
    }

    taskENTER_CRITICAL(&s_snap_mux);
    s_snap = n;
    taskEXIT_CRITICAL(&s_snap_mux);

    /* Log only the first packet after connect and every 200th after that:
     * the phone streams this at ~4 Hz and chr_access runs in the NimBLE host
     * task, so per-packet serial logging would stall the host. */
    if (s_rx_pkts == 1 || (s_rx_pkts % 200u) == 0) {
        ESP_LOGI(TAG, "nav #%u speed=%u km/h dist=%u m mnv=%u icon=0x%02X road=%s %02u:%02u",
                 (unsigned)s_rx_pkts, (unsigned)n.speed_kmh, (unsigned)n.next_dist_m,
                 (unsigned)d[15], (unsigned)n.turn_icon, n.road_name,
                 (unsigned)n.hour, (unsigned)n.minute);
    }
}

static void on_packet(const uint8_t *buf, size_t len)
{
    s_rx_pkts++;
    switch (buf[0]) {
    case NAV_PKT_STATE:
        on_nav_state(buf, len);
        break;
    case NAV_PKT_META:
    case NAV_PKT_CHUNK:
    case NAV_PKT_COMMIT:
        /* Map frame: nav_map assembles the zlib stream, decodes it and sends
         * the 0x83 ack (status + road/poi counts) itself. */
        nav_map_on_packet(buf, len);
        break;
    case NAV_PKT_SETTINGS:
        /* Phone pushed display settings; this board has none to store. */
        break;
    case NAV_PKT_ASK:
        nav_send_settings_reply();
        break;
    case NAV_PKT_WX:
    case NAV_PKT_SPEECH:
        /* Weather / Opus voice packet: not used by this board. */
        break;
    default:
        ESP_LOGD(TAG, "unknown packet cmd=0x%02X len=%u", buf[0], (unsigned)len);
        break;
    }
}

/* --- Characteristic access callbacks -------------------------------- */

static int chr_access(uint16_t conn_handle, uint16_t attr_idx,
                      struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle; (void)attr_idx; (void)arg;
    switch (ctxt->op) {
    case BLE_GATT_ACCESS_OP_WRITE_CHR: {
        uint8_t buf[256];
        int len = OS_MBUF_PKTLEN(ctxt->om);
        if (len <= 0 || len > (int)sizeof(buf)) {
            ESP_LOGW(TAG, "write bad len=%d", len);
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
        int rc = ble_hs_mbuf_to_flat(ctxt->om, buf, len, NULL);
        if (rc != 0) return BLE_ATT_ERR_UNLIKELY;

        on_packet(buf, (size_t)len);
        return 0;
    }
    case BLE_GATT_ACCESS_OP_READ_CHR: {
        /* Return a static 4-byte value so phone's READ on 0xFFE2 doesn't fail. */
        static const uint8_t rd[4] = { 0, 0, 0, 0 };
        int rc = os_mbuf_append(ctxt->om, rd, sizeof(rd));
        return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    default:
        return BLE_ATT_ERR_REQ_NOT_SUPPORTED;
    }
}

static const struct ble_gatt_chr_def s_chars[] = {
    {
        /* RX: phone writes navigation payload here. */
        .uuid = &s_rx_uuid.u,
        .access_cb = chr_access,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
        .val_handle = &s_rx_val_handle,
    },
    {
        /* TX: ESP32 -> phone notify (BikeHud subscribes via CCCD). */
        .uuid = &s_tx_uuid.u,
        .access_cb = chr_access,
        .flags = BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_READ,
        .val_handle = &s_tx_val_handle,
    },
    { 0 }
};

static const struct ble_gatt_svc_def s_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_svc_uuid.u,
        .characteristics = s_chars,
    },
    { 0 }
};

/* --- GAP callbacks --------------------------------------------------- */

static int gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        s_adv_active = false;
        if (event->connect.status == 0) {
            s_phone_connected = true;
            s_conn_handle = event->connect.conn_handle;
            s_rx_pkts = 0;
            ESP_LOGI(TAG, "phone connected (handle=%d)", event->connect.conn_handle);
            /* Cancel any ongoing central scan so the ATT server can respond
             * to the phone's GATT discovery without blocking. */
            ble_gap_disc_cancel();
        } else {
            s_phone_connected = false;
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            ESP_LOGW(TAG, "connect failed status=%d", event->connect.status);
            start_advertising();
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        s_phone_connected = false;
        s_adv_active = false;
        s_subscribed = false;
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        ESP_LOGI(TAG, "phone disconnected reason=%d", event->disconnect.reason);
        start_advertising();
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        s_subscribed = event->subscribe.cur_notify != 0;
        ESP_LOGI(TAG, "subscribe: attr_handle=%d notify=%d indicate=%d",
                 event->subscribe.attr_handle,
                 event->subscribe.cur_notify,
                 event->subscribe.cur_indicate);
        /* BikeHud expects the 0x81 settings list right after subscription. */
        if (s_subscribed && event->subscribe.attr_handle == s_tx_val_handle) {
            nav_send_settings_reply();
        }
        break;
    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "MTU exchanged: conn_handle=%d mtu=%d",
                 event->mtu.conn_handle, event->mtu.value);
        break;
    case BLE_GAP_EVENT_DATA_LEN_CHG:
        ESP_LOGI(TAG, "data len change: max_rx=%d max_tx=%d",
                 event->data_len_chg.max_rx_octets, event->data_len_chg.max_tx_octets);
        break;
    case BLE_GAP_EVENT_CONN_UPDATE:
        ESP_LOGI(TAG, "conn update: status=%d", event->conn_update.status);
        break;
    default:
        break;
    }
    return 0;
}

/* --- Public API ------------------------------------------------------ */

esp_err_t nav_client_init(void)
{
    /* GATT service registration is deferred until nav_client_register_gatt()
     * (called by hr_client_start() right before the NimBLE host task starts):
     * NimBLE builds the ATT attribute table only once, in ble_gatts_start()
     * during host startup. Services added later (e.g. from the sync callback)
     * never become visible to a peer. */
    nav_map_init();
    s_initialized = true;
    ESP_LOGI(TAG, "nav init deferred until host start");
    return ESP_OK;
}

void nav_client_register_gatt(void)
{
    if (s_gatt_registered) return;

    if (!s_q_note) {
        s_q_note = xQueueCreate(8, sizeof(nav_note_t));
        if (s_q_note) {
            xTaskCreate(nav_note_task, "nav_note", 2560, NULL, 4, NULL);
        }
    }

    /* Generic Access (0x1800) + Generic Attribute (0x1801). Android's service
     * discovery expects them (the GAP service carries the device name 0x2A00);
     * NimBLE does NOT register them automatically. */
    ble_svc_gap_init();
    ble_svc_gatt_init();

    int rc = ble_gatts_count_cfg(s_svcs);
    if (rc != 0) {
        ESP_LOGE(TAG, "gatts_count_cfg rc=%d", rc);
        return;
    }
    rc = ble_gatts_add_svcs(s_svcs);
    if (rc != 0) {
        ESP_LOGE(TAG, "gatts_add_svcs rc=%d", rc);
        return;
    }
    s_gatt_registered = true;
    ESP_LOGI(TAG, "nav GATT registered (GAP+GATT+NUS 0xFFE0) before host start");
}

void nav_client_host_synced(void)
{
    /* Registration must already have happened before the host task started
     * (see nav_client_register_gatt()); if not, the ATT table was built empty
     * and a peer's discoverServices() would find nothing. */
    if (!s_gatt_registered) {
        ESP_LOGW(TAG, "nav GATT not registered before host start - rebuilding db");
        nav_client_register_gatt();
        int rc = ble_gatts_start();
        ESP_LOGW(TAG, "ble_gatts_start (rebuild) rc=%d", rc);
    }
    ble_svc_gap_device_name_set("BikeHud");
    ESP_LOGI(TAG, "nav GATT service ready");
    start_advertising();
}

esp_err_t nav_client_snapshot(nav_snapshot_t *out)
{
    if (!out) return ESP_ERR_INVALID_ARG;
    taskENTER_CRITICAL(&s_snap_mux);
    *out = s_snap;
    taskEXIT_CRITICAL(&s_snap_mux);
    return ESP_OK;
}

bool nav_client_phone_connected(void)
{
    return s_phone_connected;
}
