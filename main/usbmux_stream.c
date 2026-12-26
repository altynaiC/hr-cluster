/* USBMUX v2 multiplexor + background receive pump + concurrent virtual TCP connections.
 *
 * Frame header (16 bytes, big-endian): proto | length(incl. header) | 0xfeedface | seq | ack.
 * proto 0 = version, 2 = setup, 6 = TCP. TCP header is 20 bytes (data offset 0x50, checksum
 * left 0 over USBMUX, matching car-tested implementations).
 *
 * Locking model:
 * - s_mux_lock: protects USBMUX framing state (s_mux_seq, s_mux_ack, s_rx_asm, TX frame buffer)
 *   and serializes bulk-OUT transfers. Held by pump when dispatching frames (ACK writes inside
 *   dispatch do not re-take s_mux_lock: tx_locked is used).
 * - s_lock: protects the s_conns table and connection fields.
 * Lock order: s_mux_lock -> s_lock (never the reverse).
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "usb/usb_host.h"

#include "usbmux_stream.h"

static const char *TAG = "usbmux_stream";

#define MUX_HEADER_BYTES     16
#define MUX_PROTO_VERSION    0
#define MUX_PROTO_SETUP      2
#define MUX_PROTO_TCP        6
#define MUX_VERSION          2
#define MUX_MAGIC            0xFEEDFACEu

#define TCP_FIN              0x01
#define TCP_SYN              0x02
#define TCP_RST              0x04
#define TCP_ACK              0x10

/* Bulk IN chunks and TX frames are 8 KiB (multiple of HS bulk MPS 512): the
 * internal DMA RAM that usb_host_transfer_alloc() needs is tightly budgeted
 * once BLE/LVGL/USBMUX are up; RX is allocated first, then the two TX slots,
 * and CONFIG_USB_HOST_DWC_DMA_CAP_MEMORY_IN_PSRAM moves the USB-DWC EP
 * descriptor lists to PSRAM so claiming the NCM bulk EPs succeeds. */
#define IN_CHUNK_BYTES       8192u      /* multiple of HS bulk MPS (512) */
#define RX_ASM_BYTES         (128 * 1024)
#define TX_FRAME_CAP         (8192 + MUX_HEADER_BYTES)
#define NUM_CONNS            16
#define CONN_RING_BYTES      (32 * 1024)
#define TCP_MAX_SEG          8000u

typedef struct {
    usb_transfer_t *xfer;
    SemaphoreHandle_t done;
} bulk_slot_t;

struct usbmux_conn {
    bool used;
    bool connected;
    int closed;             /* 0 = open, 1 = peer FIN, 2 = RST/error/stop */
    uint16_t sport, dport;
    uint32_t tseq, tack;
    uint8_t *buf;           /* allocated lazily in PSRAM, never freed (slot reuse) */
    size_t head, tail, count;
    SemaphoreHandle_t sem;  /* signalled on new data / connect / close */
};

static usb_device_handle_t s_dev;
static uint8_t s_out_ep, s_in_ep;

static bulk_slot_t s_tx_slot[2];
static int s_tx_next;
static bulk_slot_t s_rx_slot;

static uint8_t *s_rx_asm;
static size_t s_rx_asm_len;
static uint8_t *s_tx_buf;

static uint16_t s_mux_seq, s_mux_ack;
static uint16_t s_next_sport = 16;

static struct usbmux_conn s_conns[NUM_CONNS];
static int s_rr;

static SemaphoreHandle_t s_mux_lock;
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_pump_task;
static volatile bool s_running;
static volatile bool s_stop_req;
static volatile bool s_up;

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static uint16_t get16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static uint32_t get32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

static void xfer_done_cb(usb_transfer_t *xfer)
{
    SemaphoreHandle_t sem = (SemaphoreHandle_t)xfer->context;
    xSemaphoreGive(sem);
}

static bool alloc_slots(void)
{
    if (!s_mux_lock) s_mux_lock = xSemaphoreCreateMutex();
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_mux_lock || !s_lock) return false;
    /* RX first: internal DMA RAM only has a handful of ~16 KiB blocks left by
     * the time this runs (measured: 16400, 16400, 15360), so the 16384-byte RX
     * transfer must not be the allocation that ends up without a fitting hole. */
    if (!s_rx_slot.xfer) {
        if (usb_host_transfer_alloc(IN_CHUNK_BYTES, 0, &s_rx_slot.xfer) != ESP_OK) {
            ESP_LOGE(TAG, "rx xfer alloc failed (internal largest=%u)",
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
            return false;
        }
    }
    if (!s_rx_slot.done) s_rx_slot.done = xSemaphoreCreateBinary();
    s_rx_slot.xfer->callback = xfer_done_cb;
    s_rx_slot.xfer->context = s_rx_slot.done;
    for (int i = 0; i < 2; i++) {
        if (!s_tx_slot[i].xfer) {
            if (usb_host_transfer_alloc(TX_FRAME_CAP, 0, &s_tx_slot[i].xfer) != ESP_OK) {
                ESP_LOGE(TAG, "tx xfer %d alloc failed (internal largest=%u)",
                         i, (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
                return false;
            }
        }
        if (!s_tx_slot[i].done) s_tx_slot[i].done = xSemaphoreCreateBinary();
        s_tx_slot[i].xfer->callback = xfer_done_cb;
        s_tx_slot[i].xfer->context = s_tx_slot[i].done;
    }
    for (int i = 0; i < NUM_CONNS; i++) {
        if (!s_conns[i].sem) s_conns[i].sem = xSemaphoreCreateCounting(64, 0);
        if (!s_conns[i].sem) {
            ESP_LOGE(TAG, "conn sem %d alloc failed (internal largest=%u)", i,
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
            return false;
        }
    }
    return true;
}

/* Caller must hold s_mux_lock. */
static bool submit_out_locked(const uint8_t *data, size_t len)
{
    bulk_slot_t *s = &s_tx_slot[s_tx_next];
    s_tx_next = (s_tx_next + 1) & 1;
    memcpy(s->xfer->data_buffer, data, len);
    s->xfer->device_handle = s_dev;
    s->xfer->bEndpointAddress = s_out_ep;
    s->xfer->num_bytes = (int)len;
    xSemaphoreTake(s->done, 0);
    if (usb_host_transfer_submit(s->xfer) != ESP_OK) return false;
    if (xSemaphoreTake(s->done, pdMS_TO_TICKS(2000)) != pdTRUE) {
        ESP_LOGE(TAG, "bulk OUT timed out");
        return false;
    }
    if (s->xfer->status != USB_TRANSFER_STATUS_COMPLETED || (size_t)s->xfer->actual_num_bytes != len) {
        ESP_LOGE(TAG, "bulk OUT failed status=%d bytes=%d", (int)s->xfer->status, s->xfer->actual_num_bytes);
        return false;
    }
    return true;
}

/* Caller must hold s_mux_lock. */
static bool tx_frame_locked(uint32_t proto, const uint8_t *payload, size_t len)
{
    if (len + MUX_HEADER_BYTES > TX_FRAME_CAP || !s_up) return false;
    put32(s_tx_buf + 0, proto);
    put32(s_tx_buf + 4, (uint32_t)(MUX_HEADER_BYTES + len));
    put32(s_tx_buf + 8, MUX_MAGIC);
    put16(s_tx_buf + 12, s_mux_seq);
    put16(s_tx_buf + 14, s_mux_ack);
    if (len > 0 && payload) memcpy(s_tx_buf + MUX_HEADER_BYTES, payload, len);
    if (!submit_out_locked(s_tx_buf, MUX_HEADER_BYTES + len)) return false;
    s_mux_seq++;
    return true;
}

/* Caller must hold s_mux_lock (and s_lock if mutating shared conn fields). */
static bool tcp_send_seg_locked(struct usbmux_conn *c, uint8_t flags, const uint8_t *payload, size_t n)
{
    uint8_t *stage = s_tx_buf + TX_FRAME_CAP;    /* staging area, disjoint from frame buffer */
    if (n > TCP_MAX_SEG) return false;
    put16(stage + 0, c->sport);
    put16(stage + 2, c->dport);
    put32(stage + 4, c->tseq);
    put32(stage + 8, c->tack);
    stage[12] = 0x50;
    stage[13] = flags;
    put16(stage + 14, 512);
    put16(stage + 16, 0);       /* checksum 0 over USBMUX */
    put16(stage + 18, 0);
    if (n > 0 && payload) memcpy(stage + 20, payload, n);
    bool ok = tx_frame_locked(MUX_PROTO_TCP, stage, 20 + n);
    if (ok) c->tseq += (uint32_t)n;
    return ok;
}

/* ---- Synchronous handshake helpers (before pump task starts) ---- */

static int handshake_wait_version(uint32_t timeout_ms)
{
    uint32_t start = xTaskGetTickCount();
    while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(timeout_ms)) {
        while (s_rx_asm_len >= 16) {
            uint32_t total = get32(s_rx_asm + 4);
            if (total < 16 || total > RX_ASM_BYTES) {
                ESP_LOGE(TAG, "bad mux length %u in handshake", (unsigned)total);
                return -1;
            }
            if (s_rx_asm_len < total) break;
            uint32_t proto = get32(s_rx_asm);
            uint32_t w8 = get32(s_rx_asm + 8);
            bool is_ver2 = (proto == MUX_PROTO_VERSION && total == 20 && w8 == MUX_VERSION);
            if (total >= 16) s_mux_ack = get16(s_rx_asm + 12);
            memmove(s_rx_asm, s_rx_asm + total, s_rx_asm_len - total);
            s_rx_asm_len -= total;
            if (is_ver2) return 0;
            if (proto != MUX_PROTO_TCP) {
                ESP_LOGE(TAG, "unexpected handshake proto=%u total=%u", (unsigned)proto, (unsigned)total);
                return -1;
            }
            /* Stale TCP frame from a previous host run: ignore. */
        }
        s_rx_slot.xfer->device_handle = s_dev;
        s_rx_slot.xfer->bEndpointAddress = s_in_ep;
        s_rx_slot.xfer->num_bytes = IN_CHUNK_BYTES;
        xSemaphoreTake(s_rx_slot.done, 0);
        if (usb_host_transfer_submit(s_rx_slot.xfer) != ESP_OK) return -1;
        if (xSemaphoreTake(s_rx_slot.done, pdMS_TO_TICKS(1000)) != pdTRUE) {
            /* Keep the URB outstanding: never overwrite in-flight transfer. */
            ESP_LOGW(TAG, "handshake bulk IN timeout");
            return -1;
        }
        if (s_rx_slot.xfer->status != USB_TRANSFER_STATUS_COMPLETED) return -1;
        size_t got = (size_t)s_rx_slot.xfer->actual_num_bytes;
        if (got > 0) {
            if (s_rx_asm_len + got > RX_ASM_BYTES) return -1;
            memcpy(s_rx_asm + s_rx_asm_len, s_rx_slot.xfer->data_buffer, got);
            s_rx_asm_len += got;
        }
    }
    return -1;
}

static void notify_all_closed(int code)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < NUM_CONNS; i++) {
        if (s_conns[i].used) {
            s_conns[i].closed = code;
            xSemaphoreGive(s_conns[i].sem);
        }
    }
    xSemaphoreGive(s_lock);
}

/* Dispatch one complete USBMUX frame at s_rx_asm. Caller holds s_mux_lock. */
static void dispatch_frame_locked(void)
{
    uint32_t total = get32(s_rx_asm + 4);
    uint32_t proto = get32(s_rx_asm);
    const uint8_t *t = s_rx_asm + MUX_HEADER_BYTES;
    size_t plen = total - MUX_HEADER_BYTES;
    s_mux_ack = get16(s_rx_asm + 12);

    if (proto != MUX_PROTO_TCP || plen < 20) return;
    uint32_t hl = ((uint32_t)(t[12] >> 4)) * 4u;
    uint8_t flags = t[13];
    uint16_t dport = get16(t + 2);
    uint32_t seq = get32(t + 4);
    if (hl < 20 || MUX_HEADER_BYTES + hl > total) return;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    struct usbmux_conn *c = NULL;
    for (int i = 0; i < NUM_CONNS; i++) {
        if (s_conns[i].used && s_conns[i].sport == dport) { c = &s_conns[i]; break; }
    }
    if (!c) {
        xSemaphoreGive(s_lock);
        return;
    }

    if (flags & TCP_RST) {
        ESP_LOGW(TAG, "tcp %u->%u reset by iPhone", c->sport, c->dport);
        c->closed = 2;
        xSemaphoreGive(c->sem);
        xSemaphoreGive(s_lock);
        return;
    }
    if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
        if (!c->connected && !c->closed) {
            c->tseq += 1;
            c->tack = seq + 1;
            c->connected = true;
            tcp_send_seg_locked(c, TCP_ACK, NULL, 0);
            xSemaphoreGive(c->sem);
        }
        xSemaphoreGive(s_lock);
        return;
    }

    size_t n = plen - hl;
    const uint8_t *data = t + hl;
    if (n > 0 && !c->closed) {
        if (seq == c->tack && n <= CONN_RING_BYTES - c->count) {
            for (size_t k = 0; k < n; k++) {
                c->buf[c->head] = data[k];
                c->head = (c->head + 1) % CONN_RING_BYTES;
            }
            c->count += n;
            c->tack += (uint32_t)n;
        } else if (seq == c->tack) {
            ESP_LOGW(TAG, "tcp %u rx ring full, dup-ACK instead of acking %u bytes", c->dport, (unsigned)n);
        }
        tcp_send_seg_locked(c, TCP_ACK, NULL, 0);
        xSemaphoreGive(c->sem);
    }
    if (flags & TCP_FIN) {
        c->tack += 1;
        tcp_send_seg_locked(c, TCP_ACK, NULL, 0);
        c->closed = 1;
        xSemaphoreGive(c->sem);
        ESP_LOGI(TAG, "tcp local %u (remote %u) closed by peer (FIN)", c->sport, c->dport);
    }
    xSemaphoreGive(s_lock);
}

static void pump_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "USBMUX pump task running (in_ep=0x%02x, out_ep=0x%02x)", s_in_ep, s_out_ep);
    while (!s_stop_req) {
        s_rx_slot.xfer->device_handle = s_dev;
        s_rx_slot.xfer->bEndpointAddress = s_in_ep;
        s_rx_slot.xfer->num_bytes = IN_CHUNK_BYTES;
        xSemaphoreTake(s_rx_slot.done, 0);
        if (usb_host_transfer_submit(s_rx_slot.xfer) != ESP_OK) {
            ESP_LOGE(TAG, "bulk IN submit failed");
            break;
        }
        /* Blocks until data, unplug, or usbmux_stream_stop() halts/flushes endpoint. */
        xSemaphoreTake(s_rx_slot.done, portMAX_DELAY);
        if (s_stop_req) break;
        if (s_rx_slot.xfer->status != USB_TRANSFER_STATUS_COMPLETED) {
            ESP_LOGW(TAG, "bulk IN ended status=%d (disconnect or cancel)", (int)s_rx_slot.xfer->status);
            break;
        }
        size_t got = (size_t)s_rx_slot.xfer->actual_num_bytes;
        if (got == 0) continue;
        xSemaphoreTake(s_mux_lock, portMAX_DELAY);
        if (s_rx_asm_len + got > RX_ASM_BYTES) {
            ESP_LOGE(TAG, "usbmux rx asm overflow, dropping buffer");
            s_rx_asm_len = 0;
        }
        memcpy(s_rx_asm + s_rx_asm_len, s_rx_slot.xfer->data_buffer, got);
        s_rx_asm_len += got;
        while (s_rx_asm_len >= 16) {
            uint32_t total = get32(s_rx_asm + 4);
            if (total < 16 || total > RX_ASM_BYTES) {
                ESP_LOGE(TAG, "bad mux frame length %u, resync", (unsigned)total);
                memmove(s_rx_asm, s_rx_asm + 1, --s_rx_asm_len);
                continue;
            }
            if (s_rx_asm_len < total) break;
            dispatch_frame_locked();
            memmove(s_rx_asm, s_rx_asm + total, s_rx_asm_len - total);
            s_rx_asm_len -= total;
        }
        xSemaphoreGive(s_mux_lock);
    }
    s_up = false;
    notify_all_closed(2);
    ESP_LOGI(TAG, "USBMUX pump task exiting");
    s_pump_task = NULL;
    vTaskDelete(NULL);
}

bool usbmux_stream_reserve(void)
{
    return alloc_slots();
}

esp_err_t usbmux_stream_start(usb_host_client_handle_t client, usb_device_handle_t dev,
                              uint8_t out_ep, uint8_t in_ep)
{
    (void)client;
    if (s_running) return ESP_ERR_INVALID_STATE;
    s_dev = dev;
    s_out_ep = out_ep;
    s_in_ep = in_ep;
    if (!alloc_slots()) return ESP_ERR_NO_MEM;
    if (!s_rx_asm) s_rx_asm = heap_caps_malloc(RX_ASM_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_tx_buf) s_tx_buf = heap_caps_malloc(TX_FRAME_CAP + 16384, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_rx_asm || !s_tx_buf) {
        ESP_LOGE(TAG, "psram buffers failed (rx_asm=%p tx_buf=%p, psram largest=%u)", s_rx_asm, s_tx_buf,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        return ESP_ERR_NO_MEM;
    }

    s_rx_asm_len = 0;
    s_mux_seq = 0;
    s_mux_ack = 0;
    s_stop_req = false;
    s_running = true;

    /* 1. Version 2 message (raw 20-byte header). */
    uint8_t ver[20] = {0};
    put32(ver + 0, MUX_PROTO_VERSION);
    put32(ver + 4, 20);
    put32(ver + 8, MUX_VERSION);
    xSemaphoreTake(s_mux_lock, portMAX_DELAY);
    bool ok = submit_out_locked(ver, 20);
    xSemaphoreGive(s_mux_lock);
    if (!ok) { s_running = false; return ESP_FAIL; }

    /* 2. Version reply (ignore stale TCP frames). */
    if (handshake_wait_version(5000) != 0) {
        s_running = false;
        return ESP_ERR_TIMEOUT;
    }
    ESP_LOGI(TAG, "USBMUX v2 version handshake OK");

    /* 3. SETUP frame. */
    s_up = true;
    const uint8_t setup = 0x07;
    xSemaphoreTake(s_mux_lock, portMAX_DELAY);
    ok = tx_frame_locked(MUX_PROTO_SETUP, &setup, 1);
    xSemaphoreGive(s_mux_lock);
    if (!ok) {
        s_up = false;
        s_running = false;
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "USBMUX v2 SETUP sent");

    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < NUM_CONNS; i++) {
        s_conns[i].used = false;
        s_conns[i].closed = 0;
        s_conns[i].connected = false;
        s_conns[i].head = s_conns[i].tail = s_conns[i].count = 0;
        xSemaphoreTake(s_conns[i].sem, 0);
    }
    s_next_sport = 16;
    s_rr = 0;
    xSemaphoreGive(s_lock);

    /* Stack in PSRAM: by the time the iPhone's iAP2 interface comes up the
     * desktop and BLE are already running and internal RAM no longer has a
     * contiguous 8 KiB block, which made this fail with ESP_ERR_NO_MEM right
     * after the CarPlay configuration was selected. Nothing in the pump task
     * is touched by DMA (the transfer buffers are separate, internal). */
    if (xTaskCreatePinnedToCoreWithCaps(pump_task, "usbmux_pump", 8192, NULL, 5, &s_pump_task, 0,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "pump task create failed (internal largest=%u)",
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        s_up = false;
        s_running = false;
        return ESP_ERR_NO_MEM;
    }
    s_up = true;
    return ESP_OK;
}

void usbmux_stream_stop(void)
{
    if (!s_running) return;
    s_stop_req = true;
    s_up = false;
    if (s_pump_task && s_dev) {
        /* Cancel the blocked bulk-IN transfer so pump_task wakes immediately. */
        usb_host_endpoint_halt(s_dev, s_in_ep);
        usb_host_endpoint_flush(s_dev, s_in_ep);
        for (int i = 0; i < 100 && s_pump_task != NULL; i++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (s_pump_task != NULL) {
            ESP_LOGW(TAG, "pump task did not exit within 1s");
        }
        usb_host_endpoint_clear(s_dev, s_in_ep);
    }
    notify_all_closed(2);
    s_stop_req = false;
    s_running = false;
}

bool usbmux_stream_is_up(void)
{
    return s_up && !s_stop_req;
}

usbmux_conn_t *usbmux_tcp_open(uint16_t dst_port, uint32_t timeout_ms)
{
    if (!s_up) return NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    struct usbmux_conn *c = NULL;
    for (int k = 0; k < NUM_CONNS; k++) {
        int i = (s_rr + k) % NUM_CONNS;
        if (!s_conns[i].used) {
            c = &s_conns[i];
            s_rr = (i + 1) % NUM_CONNS;
            break;
        }
    }
    if (!c) {
        xSemaphoreGive(s_lock);
        ESP_LOGE(TAG, "no free TCP connection slots");
        return NULL;
    }
    uint8_t *saved_buf = c->buf;
    SemaphoreHandle_t saved_sem = c->sem;
    /* Reset scalar fields only, keeping allocated ring buffer and semaphore. */
    c->used = true;
    c->connected = false;
    c->closed = 0;
    c->tseq = 0;
    c->tack = 0;
    c->head = c->tail = c->count = 0;
    c->buf = saved_buf;
    c->sem = saved_sem;
    while (xSemaphoreTake(c->sem, 0) == pdTRUE) { /* drain stale signals */ }

    if (!c->buf) {
        c->buf = heap_caps_malloc(CONN_RING_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!c->buf) {
            c->used = false;
            xSemaphoreGive(s_lock);
            return NULL;
        }
    }
    c->sport = s_next_sport++;
    if (c->sport == 0) c->sport = s_next_sport++;
    c->dport = dst_port;

    xSemaphoreTake(s_mux_lock, portMAX_DELAY);
    bool ok = tcp_send_seg_locked(c, TCP_SYN, NULL, 0);
    xSemaphoreGive(s_mux_lock);
    xSemaphoreGive(s_lock);

    if (!ok) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        c->used = false;
        xSemaphoreGive(s_lock);
        return NULL;
    }

    const TickType_t start = xTaskGetTickCount();
    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool conn = c->connected;
        int closed = c->closed;
        bool still_used = c->used;
        xSemaphoreGive(s_lock);
        if (conn && !closed) return c;
        if (closed || !still_used) break;
        TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= pdMS_TO_TICKS(timeout_ms)) break;
        TickType_t rem = pdMS_TO_TICKS(timeout_ms) - elapsed;
        xSemaphoreTake(c->sem, rem > pdMS_TO_TICKS(200) ? pdMS_TO_TICKS(200) : rem);
    }

    ESP_LOGW(TAG, "TCP connect to iPhone port %u failed (timeout or refused)", dst_port);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    c->closed = 2;
    c->used = false;
    xSemaphoreGive(s_lock);
    return NULL;
}

int usbmux_tcp_read(usbmux_conn_t *c, uint8_t *buf, size_t len, uint32_t timeout_ms)
{
    if (!c || !buf || len == 0) return -1;
    const TickType_t start = xTaskGetTickCount();
    for (;;) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (c->count > 0) {
            size_t n = c->count < len ? c->count : len;
            for (size_t i = 0; i < n; i++) {
                buf[i] = c->buf[c->tail];
                c->tail = (c->tail + 1) % CONN_RING_BYTES;
            }
            c->count -= n;
            xSemaphoreGive(s_lock);
            return (int)n;
        }
        bool closed = (c->closed != 0 || !c->used || !s_up);
        xSemaphoreGive(s_lock);
        if (closed) return -1;

        TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= pdMS_TO_TICKS(timeout_ms)) return 0;
        TickType_t rem = pdMS_TO_TICKS(timeout_ms) - elapsed;
        if (rem > pdMS_TO_TICKS(200)) rem = pdMS_TO_TICKS(200);
        xSemaphoreTake(c->sem, rem);
    }
}

int usbmux_tcp_write(usbmux_conn_t *c, const uint8_t *buf, size_t len)
{
    if (!c || (!buf && len > 0)) return -1;
    xSemaphoreTake(s_mux_lock, portMAX_DELAY);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int rc = 0;
    while (len > 0) {
        if (c->closed || !c->connected || !s_up) { rc = -1; break; }
        size_t k = len > TCP_MAX_SEG ? TCP_MAX_SEG : len;
        if (!tcp_send_seg_locked(c, TCP_ACK, buf, k)) { rc = -1; break; }
        buf += k;
        len -= k;
    }
    xSemaphoreGive(s_lock);
    xSemaphoreGive(s_mux_lock);
    return rc;
}

void usbmux_tcp_close(usbmux_conn_t *c)
{
    if (!c) return;
    xSemaphoreTake(s_mux_lock, portMAX_DELAY);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (c->used && c->connected && !c->closed && s_up) {
        tcp_send_seg_locked(c, TCP_FIN | TCP_ACK, NULL, 0);
    }
    if (c->used) {
        c->closed = 1;
        c->connected = false;
        c->used = false;        /* free slot; struct memory is static so stale pointers never dangle */
        xSemaphoreGive(c->sem);
    }
    xSemaphoreGive(s_lock);
    xSemaphoreGive(s_mux_lock);
}
