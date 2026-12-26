/* CDC-NCM Host (NTB16) + lwIP IPv6 link-local bridge over ESP-IDF USB Host bulk transfers. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "usb/usb_host.h"

#include "lwip/err.h"
#include "lwip/ip6_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"
#include "netif/ethernet.h"
#include "lwip/ethip6.h"

#include "carplay_ncm.h"

static const char *TAG = "carplay_ncm";

#define NTH16_SIG        0x484d434eu    /* "NCMH" LE */
#define NDP16_SIG        0x304d434eu    /* "NCM0" LE */
#define NTH16_LEN        12u
#define NTB_TX_HEAD      28u            /* NTH16 (12) + NDP16 (16) */
#define NCM_FRAME_MAX    1600u
#define NCM_RX_CAP       (128 * 1024)
#define NCM_IN_CHUNK     16384u         /* multiple of bulk MPS 512 */
#define TX_POOL_SIZE     32

typedef struct {
    size_t len;
    uint8_t buf[NTB_TX_HEAD + NCM_FRAME_MAX + 4];
} tx_item_t;

typedef struct {
    usb_transfer_t *xfer;
    SemaphoreHandle_t done;
} ncm_xfer_t;

static carplay_ncm_cfg_t s_cfg;
static volatile bool s_running;
static bool s_interfaces_claimed;
static bool s_tcpip_inited;

static uint8_t s_mac[6];
static struct netif s_netif;
static char s_ipv6_str[64];
static uint32_t s_ntb_seq;

static ncm_xfer_t s_in_xfer;
static ncm_xfer_t s_out_xfer[2];
static int s_out_next;
static SemaphoreHandle_t s_out_mutex;

static uint8_t *s_rx_asm;
static size_t s_rx_asm_len;
static TaskHandle_t s_rx_task, s_tx_task;
static uint8_t s_status_ep;
static usb_transfer_t *s_status_xfer;
static SemaphoreHandle_t s_status_done;

static tx_item_t *s_tx_pool;
static QueueHandle_t s_free_q, s_tx_q;

static void put16le(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32le(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint16_t get16le(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t get32le(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static void xfer_done_cb(usb_transfer_t *xfer)
{
    xSemaphoreGive((SemaphoreHandle_t)xfer->context);
}

static esp_err_t ctrl_xfer(uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue, uint16_t wIndex,
                           void *data, uint16_t wLength)
{
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    usb_transfer_t *xfer = NULL;
    if (!done || usb_host_transfer_alloc(wLength + sizeof(usb_setup_packet_t), 0, &xfer) != ESP_OK) {
        if (done) vSemaphoreDelete(done);
        return ESP_ERR_NO_MEM;
    }
    usb_setup_packet_t *sp = (usb_setup_packet_t *)xfer->data_buffer;
    sp->bmRequestType = bmRequestType;
    sp->bRequest = bRequest;
    sp->wValue = wValue;
    sp->wIndex = wIndex;
    sp->wLength = wLength;
    if (data && !(bmRequestType & 0x80) && wLength > 0) {
        memcpy(xfer->data_buffer + sizeof(usb_setup_packet_t), data, wLength);
    }
    xfer->device_handle = s_cfg.dev;
    xfer->bEndpointAddress = 0;
    xfer->num_bytes = wLength + sizeof(usb_setup_packet_t);
    xfer->callback = xfer_done_cb;
    xfer->context = done;

    esp_err_t err = usb_host_transfer_submit_control(s_cfg.client, xfer);
    if (err == ESP_OK) {
        if (xSemaphoreTake(done, pdMS_TO_TICKS(2000)) != pdTRUE) {
            ESP_LOGW(TAG, "ctrl 0x%02x timeout (left in flight)", bRequest);
            return ESP_ERR_TIMEOUT;
        }
        if (xfer->status != USB_TRANSFER_STATUS_COMPLETED) {
            ESP_LOGW(TAG, "ctrl 0x%02x status=%d", bRequest, (int)xfer->status);
            err = ESP_FAIL;
        } else if (data && (bmRequestType & 0x80) && wLength > 0) {
            size_t got = (size_t)(xfer->actual_num_bytes - (int)sizeof(usb_setup_packet_t));
            if (got > wLength) got = wLength;
            memcpy(data, xfer->data_buffer + sizeof(usb_setup_packet_t), got);
        }
    }
    usb_host_transfer_free(xfer);
    vSemaphoreDelete(done);
    return err;
}

/* Read a string descriptor (index) and parse 12 hex chars as MAC. */
static bool read_imac_string(uint8_t str_idx, uint8_t mac[6])
{
    uint8_t raw[64];
    memset(raw, 0, sizeof(raw));
    if (ctrl_xfer(0x80, 0x06, (uint16_t)(0x0300 | str_idx), 0x0409, raw, sizeof(raw)) != ESP_OK) return false;
    if (raw[1] != 0x03 || raw[0] < 2 + 24) return false;    /* expect at least 12 UTF-16 chars */
    char hex[13] = {0};
    for (int i = 0; i < 12; i++) {
        hex[i] = (char)raw[2 + i * 2];
    }
    for (int i = 0; i < 6; i++) {
        unsigned v = 0;
        if (sscanf(hex + i * 2, "%2x", &v) != 1) return false;
        mac[i] = (uint8_t)v;
    }
    ESP_LOGI(TAG, "iMACAddress from device: %s", hex);
    return true;
}

/* Locate the iMACAddress index from the Ethernet Networking Functional Descriptor (0x24, subtype 0x0F)
 * belonging to ncm_ctrl_ifc in the active configuration. */
static uint8_t find_imac_index(void)
{
    const usb_config_desc_t *cfg = NULL;
    if (usb_host_get_active_config_descriptor(s_cfg.dev, &cfg) != ESP_OK || !cfg) return 0;
    const uint8_t *p = (const uint8_t *)cfg;
    size_t total = cfg->wTotalLength;
    size_t off = cfg->bLength;
    bool in_ctrl = false;
    while (off + 3 <= total) {
        uint8_t len = p[off];
        uint8_t type = p[off + 1];
        if (len < 2 || off + len > total) break;
        if (type == 0x04 && len >= 9) {
            uint8_t num = p[off + 2], alt = p[off + 3];
            in_ctrl = (num == s_cfg.ncm_ctrl_ifc && alt == 0);
        } else if (in_ctrl && type == 0x24 && len >= 4 && p[off + 2] == 0x0F) {
            return p[off + 3];
        }
        off += len;
    }
    return 0;
}

/* ---------------- lwIP netif ---------------- */

static err_t netif_link_output(struct netif *netif, struct pbuf *p)
{
    (void)netif;
    if (!s_running || p->tot_len > NCM_FRAME_MAX) return ERR_BUF;
    void *item_ptr = NULL;
    if (xQueueReceive(s_free_q, &item_ptr, 0) != pdTRUE) {
        static uint32_t s_dropped;
        if (++s_dropped <= 5 || (s_dropped % 100) == 0) {
            ESP_LOGW(TAG, "NCM TX pool full (%u frames dropped so far)", (unsigned)s_dropped);
        }
        return ERR_MEM;
    }
    tx_item_t *it = (tx_item_t *)item_ptr;
    size_t n = p->tot_len;
    static uint32_t s_out_dbg;
    ++s_out_dbg;
    uint8_t *b = it->buf;
    pbuf_copy_partial(p, b, (u16_t)(n < 54 ? n : 54), 0);
    if (s_out_dbg <= 25 && n >= 54) {
        unsigned etype = ((unsigned)b[12] << 8) | b[13];
        if (etype == 0x86dd) {
            int ctype = (b[20] == 58) ? b[54] : -1;
            ESP_LOGI(TAG, "OUT #%u IPv6 nh=%u icmp=%d len=%u dst=...%02x%02x:%02x%02x:%02x%02x:%02x%02x",
                     (unsigned)s_out_dbg, b[20], ctype, (unsigned)n,
                     b[38], b[39], b[40], b[41], b[42], b[43], b[44], b[45]);
        }
    }
    pbuf_copy_partial(p, b + NTB_TX_HEAD, (u16_t)n, 0);
    put32le(b + 0, NTH16_SIG);
    put16le(b + 4, 12);
    put16le(b + 6, (uint16_t)(s_ntb_seq++ & 0xFFFF));
    put16le(b + 8, (uint16_t)(NTB_TX_HEAD + n));
    put16le(b + 10, 12);        /* wNdpIndex */
    put32le(b + 12, NDP16_SIG);
    put16le(b + 16, 16);        /* wLength: header 8 + 2 datagram entries (8) */
    put16le(b + 18, 0);         /* wNextNdpIndex */
    put16le(b + 20, NTB_TX_HEAD);
    put16le(b + 22, (uint16_t)n);
    put16le(b + 24, 0);
    put16le(b + 26, 0);         /* terminator (0,0) */
    size_t total = NTB_TX_HEAD + n;
    if (total % 512 == 0) b[total++] = 0;   /* avoid short-packet ambiguity on USB */

    it->len = total;
    if (xQueueSend(s_tx_q, &item_ptr, 0) != pdTRUE) {
        xQueueSend(s_free_q, &item_ptr, 0);
        return ERR_MEM;
    }
    return ERR_OK;
}

static err_t netif_init_cb(struct netif *netif)
{
    netif->name[0] = 'n';
    netif->name[1] = 'c';
    netif->hwaddr_len = 6;
    memcpy(netif->hwaddr, s_mac, 6);
    netif->mtu = 1500;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHERNET | NETIF_FLAG_MLD6 | NETIF_FLAG_LINK_UP;
    netif->output_ip6 = ethip6_output;
    netif->linkoutput = netif_link_output;
    return ERR_OK;
}

static void do_netif_add(void *arg)
{
    SemaphoreHandle_t sem = (SemaphoreHandle_t)arg;
    netif_add_noaddr(&s_netif, NULL, netif_init_cb, tcpip_input);
    netif_set_default(&s_netif);
    netif_set_up(&s_netif);
    netif_set_link_up(&s_netif);
    netif_create_ip6_linklocal_address(&s_netif, 1);
    netif_ip6_addr_set_state(&s_netif, 0, IP6_ADDR_PREFERRED);
    xSemaphoreGive(sem);
}

static void do_netif_remove(void *arg)
{
    (void)arg;
    netif_remove(&s_netif);
}

static void frame_to_lwip(const uint8_t *f, size_t n)
{
    if (n < 14 || n > NCM_FRAME_MAX) return;
    static uint32_t s_in_count;
    uint32_t cnt = ++s_in_count;
    if (cnt <= 40 || (cnt % 200) == 0) {
        unsigned etype = ((unsigned)f[12] << 8) | f[13];
        if (etype == 0x86dd && n >= 54) {
            unsigned nh = f[20];
            size_t l4 = 54;
            if (nh == 0 || nh == 43 || nh == 60) { nh = f[54]; l4 = 62; }
            int ctype = (nh == 58 && l4 < n) ? f[l4] : -1;
            unsigned sport = 0, dport = 0;
            if ((nh == 6 || nh == 17) && l4 + 4 <= n) {
                sport = ((unsigned)f[l4] << 8) | f[l4 + 1];
                dport = ((unsigned)f[l4 + 2] << 8) | f[l4 + 3];
            }
            ESP_LOGI(TAG, "IN #%u IPv6 nh=%u icmp=%d len=%u sport=%u dport=%u dst=...%02x%02x:%02x%02x:%02x%02x:%02x%02x",
                     (unsigned)cnt, nh, ctype, (unsigned)n, sport, dport,
                     f[38], f[39], f[40], f[41], f[42], f[43], f[44], f[45]);
        } else {
            ESP_LOGI(TAG, "IN #%u type=0x%04x len=%u", (unsigned)cnt, etype, (unsigned)n);
        }
    }
    struct pbuf *pb = pbuf_alloc(PBUF_RAW, (u16_t)n, PBUF_POOL);
    if (!pb) return;
    pbuf_take(pb, f, (u16_t)n);
    /* s_netif.input was set to tcpip_input by netif_add_noaddr: safe from any task */
    if (s_netif.input(pb, &s_netif) != ERR_OK) {
        pbuf_free(pb);
    }
}

static void block_in(const uint8_t *b, size_t n)
{
    size_t ndp = get16le(b + 10), hops = 0;
    while (ndp && hops++ < 16) {
        if (ndp + 12 > n || (get32le(b + ndp) & 0x00FFFFFFu) != (NDP16_SIG & 0x00FFFFFFu)) return;
        unsigned len = get16le(b + ndp + 4);
        size_t next = get16le(b + ndp + 6);
        for (size_t e = ndp + 8; e + 4 <= ndp + len && e + 4 <= n; e += 4) {
            unsigned at = get16le(b + e), dl = get16le(b + e + 2);
            if (!at || !dl) break;
            if ((size_t)(at + dl) <= n) frame_to_lwip(b + at, dl);
        }
        ndp = next;
    }
}

static bool s_expect_pad;

static void ncm_stream_in(const uint8_t *data, size_t n)
{
    while (n > 0) {
        /* A block of exact MPS multiple may be followed by a single 0x00 pad byte. */
        if (s_expect_pad && s_rx_asm_len == 0) {
            s_expect_pad = false;
            if (*data == 0x00) { data++; n--; continue; }
        }
        if (s_rx_asm_len + n > NCM_RX_CAP) {
            ESP_LOGE(TAG, "NCM RX asm overflow, reset");
            s_rx_asm_len = 0;
            s_expect_pad = false;
        }
        memcpy(s_rx_asm + s_rx_asm_len, data, n);
        s_rx_asm_len += n;
        data += n;
        n = 0;

        for (;;) {
            if (s_rx_asm_len < 12) return;
            if (get32le(s_rx_asm) != NTH16_SIG) {
                ESP_LOGW(TAG, "NCM stream resync (sig=%02x%02x%02x%02x)",
                         s_rx_asm[0], s_rx_asm[1], s_rx_asm[2], s_rx_asm[3]);
                size_t i = 1;
                while (i + 4 <= s_rx_asm_len && get32le(s_rx_asm + i) != NTH16_SIG) i++;
                if (i + 4 > s_rx_asm_len) i = s_rx_asm_len - 3;
                memmove(s_rx_asm, s_rx_asm + i, s_rx_asm_len - i);
                s_rx_asm_len -= i;
                return;
            }
            unsigned len = get16le(s_rx_asm + 8);
            if (len < 28 || len > NCM_RX_CAP) {
                ESP_LOGW(TAG, "bad NTB16 block length %u", len);
                s_rx_asm_len = 0;
                return;
            }
            if (s_rx_asm_len < len) return;
            block_in(s_rx_asm, len);
            memmove(s_rx_asm, s_rx_asm + len, s_rx_asm_len - len);
            s_rx_asm_len -= len;
            s_expect_pad = (len % 512 == 0);
            if (s_expect_pad && s_rx_asm_len > 0) {
                s_expect_pad = false;
                if (s_rx_asm[0] == 0x00) {
                    memmove(s_rx_asm, s_rx_asm + 1, s_rx_asm_len - 1);
                    s_rx_asm_len -= 1;
                }
            }
        }
    }
}

/* Find bulk IN/OUT endpoints of (ncm_data_ifc, alt 1) and interrupt IN endpoint of ctrl alt 0. */
static void inspect_ncm_endpoints(void)
{
    const usb_config_desc_t *cfg = NULL;
    if (usb_host_get_active_config_descriptor(s_cfg.dev, &cfg) != ESP_OK || !cfg) return;
    const uint8_t *p = (const uint8_t *)cfg;
    size_t total = cfg->wTotalLength, off = cfg->bLength;
    int cur_ifc = -1, cur_alt = -1;
    while (off + 3 <= total) {
        uint8_t len = p[off], type = p[off + 1];
        if (len < 2 || off + len > total) break;
        if (type == 0x04 && len >= 9) {
            cur_ifc = p[off + 2]; cur_alt = p[off + 3];
            ESP_LOGI(TAG, "ifc %d alt %d cls=%02x sub=%02x proto=%02x eps=%u",
                     cur_ifc, cur_alt, p[off + 5], p[off + 6], p[off + 7], p[off + 4]);
        } else if (type == 0x05 && len >= 7) {
            uint8_t ea = p[off + 2], attr = p[off + 3] & 3;
            uint16_t mps = (uint16_t)(p[off + 4] | (p[off + 5] << 8));
            if (cur_ifc == s_cfg.ncm_data_ifc || cur_ifc == s_cfg.ncm_ctrl_ifc) {
                ESP_LOGI(TAG, "   ep 0x%02x attr=%u mps=%u (ifc %d alt %d)", ea, attr, mps, cur_ifc, cur_alt);
            }
            if (cur_ifc == s_cfg.ncm_data_ifc && cur_alt == 1 && attr == 2) {
                if (ea & 0x80) s_cfg.ncm_in_ep = ea; else s_cfg.ncm_out_ep = ea;
            }
            if (cur_ifc == s_cfg.ncm_ctrl_ifc && cur_alt == 0 && attr == 3 && (ea & 0x80)) {
                s_status_ep = ea;
            }
        }
        off += len;
    }
}

static void ncm_int_task(void *arg)
{
    (void)arg;
    s_status_xfer->device_handle = s_cfg.dev;
    s_status_xfer->bEndpointAddress = s_status_ep;
    s_status_xfer->num_bytes = 64;
    while (s_running) {
        xSemaphoreTake(s_status_done, 0);
        s_status_xfer->num_bytes = 64;
        if (usb_host_transfer_submit(s_status_xfer) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        if (xSemaphoreTake(s_status_done, pdMS_TO_TICKS(1500)) != pdTRUE) continue;
        if (!s_running) break;
        if (s_status_xfer->status == USB_TRANSFER_STATUS_COMPLETED && s_status_xfer->actual_num_bytes > 0) {
            uint8_t *d = s_status_xfer->data_buffer;
            int n = s_status_xfer->actual_num_bytes < 8 ? s_status_xfer->actual_num_bytes : 8;
            ESP_LOGI(TAG, "NCM notification (%dB): %02x %02x %02x %02x %02x %02x %02x %02x",
                     s_status_xfer->actual_num_bytes, d[0], d[1], d[2], d[3],
                     n > 4 ? d[4] : 0, n > 5 ? d[5] : 0, n > 6 ? d[6] : 0, n > 7 ? d[7] : 0);
        }
    }
    vTaskDelete(NULL);
}

/* ---------------- USB RX / TX tasks ---------------- */

static void ncm_rx_task(void *arg)
{
    (void)arg;
    s_in_xfer.xfer->device_handle = s_cfg.dev;
    s_in_xfer.xfer->bEndpointAddress = s_cfg.ncm_in_ep;
    s_in_xfer.xfer->num_bytes = NCM_IN_CHUNK;
    while (s_running) {
        xSemaphoreTake(s_in_xfer.done, 0);
        s_in_xfer.xfer->num_bytes = NCM_IN_CHUNK;
        if (usb_host_transfer_submit(s_in_xfer.xfer) != ESP_OK) break;
        xSemaphoreTake(s_in_xfer.done, portMAX_DELAY);
        if (!s_running) break;
        if (s_in_xfer.xfer->status != USB_TRANSFER_STATUS_COMPLETED) {
            ESP_LOGW(TAG, "NCM bulk IN status=%d (end)", (int)s_in_xfer.xfer->status);
            break;
        }
        size_t got = (size_t)s_in_xfer.xfer->actual_num_bytes;
        if (got > 0) ncm_stream_in(s_in_xfer.xfer->data_buffer, got);
    }
    ESP_LOGI(TAG, "NCM RX task exiting");
    s_rx_task = NULL;
    vTaskDelete(NULL);
}

static bool bulk_out(const uint8_t *buf, size_t len)
{
    xSemaphoreTake(s_out_mutex, portMAX_DELAY);
    ncm_xfer_t *s = &s_out_xfer[s_out_next];
    s_out_next = (s_out_next + 1) & 1;
    memcpy(s->xfer->data_buffer, buf, len);
    s->xfer->device_handle = s_cfg.dev;
    s->xfer->bEndpointAddress = s_cfg.ncm_out_ep;
    s->xfer->num_bytes = (int)len;
    xSemaphoreTake(s->done, 0);
    esp_err_t err = usb_host_transfer_submit(s->xfer);
    bool ok = false;
    int actual = 0, st = -1;
    if (err == ESP_OK && xSemaphoreTake(s->done, pdMS_TO_TICKS(2000)) == pdTRUE) {
        st = (int)s->xfer->status;
        actual = s->xfer->actual_num_bytes;
        ok = (s->xfer->status == USB_TRANSFER_STATUS_COMPLETED && (size_t)actual == len);
    }
    if (!ok) {
        static uint32_t s_out_errs;
        if (++s_out_errs <= 8 || (s_out_errs % 50) == 0) {
            ESP_LOGW(TAG, "NCM bulk OUT fail: submit=%s st=%d actual=%d len=%u on ep 0x%02x",
                     esp_err_to_name(err), st, actual, (unsigned)len, s_cfg.ncm_out_ep);
        }
    }
    xSemaphoreGive(s_out_mutex);
    return ok;
}

static void ncm_tx_task(void *arg)
{
    (void)arg;
    void *item_ptr = NULL;
    uint32_t sent = 0;
    while (s_running) {
        if (xQueueReceive(s_tx_q, &item_ptr, pdMS_TO_TICKS(200)) == pdTRUE) {
            tx_item_t *it = (tx_item_t *)item_ptr;
            if (bulk_out(it->buf, it->len)) {
                if (++sent == 1 || (sent % 500) == 0) {
                    ESP_LOGI(TAG, "NCM TX frames sent: %u (last block %uB)", (unsigned)sent, (unsigned)it->len);
                }
            }
            xQueueSend(s_free_q, &item_ptr, 0);
        }
    }
    ESP_LOGI(TAG, "NCM TX task exiting");
    s_tx_task = NULL;
    vTaskDelete(NULL);
}

int carplay_ncm_start(const carplay_ncm_cfg_t *cfg)
{
    if (!cfg || s_running) return -1;
    s_cfg = *cfg;
    s_running = false;
    s_interfaces_claimed = false;
    s_rx_asm_len = 0;
    s_expect_pad = false;
    s_ipv6_str[0] = 0;

    s_status_ep = 0;
    inspect_ncm_endpoints();
    ESP_LOGI(TAG, "using NCM bulk ep in=0x%02x out=0x%02x status=0x%02x",
             s_cfg.ncm_in_ep, s_cfg.ncm_out_ep, s_status_ep);

    /* 1. Read MAC from iMACAddress string descriptor (fallback: locally administered MAC). */
    uint8_t idx = find_imac_index();
    bool have_mac = idx ? read_imac_string(idx, s_mac) : false;
    if (!have_mac) {
        s_mac[0] = 0x02; s_mac[1] = 0xE0; s_mac[2] = 0x4C;
        s_mac[3] = 0x12; s_mac[4] = 0x34; s_mac[5] = 0x56;
        ESP_LOGW(TAG, "iMACAddress unavailable, using fallback MAC %02x:%02x:%02x:%02x:%02x:%02x",
                 s_mac[0], s_mac[1], s_mac[2], s_mac[3], s_mac[4], s_mac[5]);
    }

    /* 2. Claim NCM control interface (alt 0). */
    esp_err_t err = usb_host_interface_claim(s_cfg.client, s_cfg.dev, s_cfg.ncm_ctrl_ifc, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "claim NCM ctrl interface %u failed: %s", s_cfg.ncm_ctrl_ifc, esp_err_to_name(err));
        return -1;
    }

    /* 3. NCM parameters + force NTB16 format + set NTB input size (before alt 1, like Linux cdc_ncm). */
    uint8_t p[28] = {0}, v[4] = {0};
    uint32_t in_max = 16384;
    if (ctrl_xfer(0xA1, 0x80, 0, s_cfg.ncm_ctrl_ifc, p, sizeof(p)) == ESP_OK) {
        uint16_t formats = get16le(p + 2);
        in_max = get32le(p + 4);
        ESP_LOGI(TAG, "NCM NTB params: formats=0x%04x in_max=%uB", formats, (unsigned)in_max);
        if (formats & 0x2) {
            err = ctrl_xfer(0x21, 0x84, 0, s_cfg.ncm_ctrl_ifc, NULL, 0);   /* SET_NTB_FORMAT = 16-bit */
            ESP_LOGI(TAG, "NCM SET_NTB_FORMAT(16-bit): %s", esp_err_to_name(err));
        }
    } else {
        ESP_LOGW(TAG, "GET_NTB_PARAMETERS failed; trying SET_NTB_FORMAT anyway");
        ctrl_xfer(0x21, 0x84, 0, s_cfg.ncm_ctrl_ifc, NULL, 0);
    }
    uint32_t size_set = (in_max > 0 && in_max < 16384) ? in_max : 16384;
    put32le(v, size_set);
    err = ctrl_xfer(0x21, 0x86, 0, s_cfg.ncm_ctrl_ifc, v, 4);
    ESP_LOGI(TAG, "NCM SET_NTB_INPUT_SIZE(%u): %s", (unsigned)size_set, esp_err_to_name(err));

    /* 4. Claim data interface at alt 1, then select alt 1 on device.
     * Note: iPhone NCM expects SET_INTERFACE with bmRequestType=0x01 (class/interface),
     * not 0x00 (standard) which it STALLs immediately (verified on device + p4x reference). */
    err = usb_host_interface_claim(s_cfg.client, s_cfg.dev, s_cfg.ncm_data_ifc, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "claim NCM data interface %u alt 1 failed: %s", s_cfg.ncm_data_ifc, esp_err_to_name(err));
        usb_host_interface_release(s_cfg.client, s_cfg.dev, s_cfg.ncm_ctrl_ifc);
        return -1;
    }
    s_interfaces_claimed = true;
    err = ctrl_xfer(0x01, 0x0B, 1, s_cfg.ncm_data_ifc, NULL, 0);   /* SET_INTERFACE alt=1 */
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SET_INTERFACE(data %u, alt 1) failed: %s", s_cfg.ncm_data_ifc, esp_err_to_name(err));
        usb_host_interface_release(s_cfg.client, s_cfg.dev, s_cfg.ncm_data_ifc);
        usb_host_interface_release(s_cfg.client, s_cfg.dev, s_cfg.ncm_ctrl_ifc);
        s_interfaces_claimed = false;
        return -1;
    }
    err = ctrl_xfer(0x21, 0x43, 0x000F, s_cfg.ncm_ctrl_ifc, NULL, 0);  /* SET_ETHERNET_PACKET_FILTER */
    ESP_LOGI(TAG, "SET_ETHERNET_PACKET_FILTER(0x000F): %s", esp_err_to_name(err));

    /* 5. Allocations. */
    if (!s_rx_asm) s_rx_asm = heap_caps_malloc(NCM_RX_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_tx_pool) s_tx_pool = heap_caps_malloc(sizeof(tx_item_t) * TX_POOL_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_free_q) {
        s_free_q = xQueueCreate(TX_POOL_SIZE, sizeof(void *));
        s_tx_q = xQueueCreate(TX_POOL_SIZE, sizeof(void *));
    }
    if (!s_out_mutex) s_out_mutex = xSemaphoreCreateMutex();
    if (!s_rx_asm || !s_tx_pool || !s_free_q || !s_tx_q || !s_out_mutex) return -1;
    xQueueReset(s_free_q);
    xQueueReset(s_tx_q);
    for (int i = 0; i < TX_POOL_SIZE; i++) {
        void *ptr = &s_tx_pool[i];
        xQueueSend(s_free_q, &ptr, 0);
    }

    if (!s_in_xfer.xfer) {
        usb_host_transfer_alloc(NCM_IN_CHUNK, 0, &s_in_xfer.xfer);
        s_in_xfer.done = xSemaphoreCreateBinary();
        s_in_xfer.xfer->callback = xfer_done_cb;
        s_in_xfer.xfer->context = s_in_xfer.done;
    }
    for (int i = 0; i < 2; i++) {
        if (!s_out_xfer[i].xfer) {
            usb_host_transfer_alloc(NTB_TX_HEAD + NCM_FRAME_MAX + 4, 0, &s_out_xfer[i].xfer);
            s_out_xfer[i].done = xSemaphoreCreateBinary();
            s_out_xfer[i].xfer->callback = xfer_done_cb;
            s_out_xfer[i].xfer->context = s_out_xfer[i].done;
        }
    }

    /* 6. lwIP tcpip thread + netif (executed on tcpip thread via tcpip_callback). */
    if (!s_tcpip_inited) {
        tcpip_init(NULL, NULL);
        s_tcpip_inited = true;
    }
    SemaphoreHandle_t sem = xSemaphoreCreateBinary();
    memset(&s_netif, 0, sizeof(s_netif));
    tcpip_callback(do_netif_add, (void *)sem);
    xSemaphoreTake(sem, pdMS_TO_TICKS(2000));
    vSemaphoreDelete(sem);
    snprintf(s_ipv6_str, sizeof(s_ipv6_str), "%s", ip6addr_ntoa(netif_ip6_addr(&s_netif, 0)));
    for (char *c = s_ipv6_str; *c; c++) if (*c >= 'A' && *c <= 'F') *c += 32;

    s_running = true;
    xTaskCreatePinnedToCore(ncm_rx_task, "ncm_rx", 6144, NULL, 5, &s_rx_task, 0);
    xTaskCreatePinnedToCore(ncm_tx_task, "ncm_tx", 6144, NULL, 5, &s_tx_task, 0);
    if (s_status_ep) {
        if (!s_status_xfer) {
            usb_host_transfer_alloc(64, 0, &s_status_xfer);
            s_status_done = xSemaphoreCreateBinary();
            s_status_xfer->callback = xfer_done_cb;
            s_status_xfer->context = s_status_done;
        }
        xTaskCreatePinnedToCore(ncm_int_task, "ncm_int", 4096, NULL, 5, NULL, 0);
    }

    ESP_LOGI(TAG, "NCM up: MAC %02x:%02x:%02x:%02x:%02x:%02x IPv6 %s (bulk 0x%02x/0x%02x)",
             s_mac[0], s_mac[1], s_mac[2], s_mac[3], s_mac[4], s_mac[5], s_ipv6_str,
             s_cfg.ncm_in_ep, s_cfg.ncm_out_ep);
    return 0;
}

void carplay_ncm_stop(void)
{
    if (!s_running && !s_interfaces_claimed) return;
    s_running = false;
    if (s_rx_task || s_tx_task) {
        usb_host_endpoint_halt(s_cfg.dev, s_cfg.ncm_in_ep);
        usb_host_endpoint_flush(s_cfg.dev, s_cfg.ncm_in_ep);
        for (int i = 0; i < 50 && (s_rx_task || s_tx_task); i++) vTaskDelay(pdMS_TO_TICKS(10));
        usb_host_endpoint_clear(s_cfg.dev, s_cfg.ncm_in_ep);
    }
    if (s_tcpip_inited) {
        SemaphoreHandle_t sem = xSemaphoreCreateBinary();
        tcpip_callback(do_netif_remove, (void *)sem);
        xSemaphoreTake(sem, pdMS_TO_TICKS(1000));
        vSemaphoreDelete(sem);
    }
    if (s_interfaces_claimed) {
        usb_host_interface_release(s_cfg.client, s_cfg.dev, s_cfg.ncm_data_ifc);
        usb_host_interface_release(s_cfg.client, s_cfg.dev, s_cfg.ncm_ctrl_ifc);
        s_interfaces_claimed = false;
    }
    s_ipv6_str[0] = 0;
}

const char *carplay_ncm_ipv6(void)
{
    return s_ipv6_str[0] ? s_ipv6_str : NULL;
}

const uint8_t *carplay_ncm_mac(void)
{
    return s_mac;
}
