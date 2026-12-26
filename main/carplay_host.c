/* CarPlay wired USB Host bring-up (Task #4, milestone 4.1).
 *
 * The ESP32-P4 acts as the USB Host on its OTG HS controller, wired to the
 * board's USB 2.0 Type-A socket (the Type-C OTG socket shares the same
 * controller and must stay unplugged). The iPhone is the USB device.
 *
 * Flow (mirrors LIVI / Hplay / nbt_carplay, all tested on real iPhones):
 *   1. wait for an Apple device (VID 0x05ac), open it and read every
 *      configuration descriptor through the host library
 *   2. a "CarPlay" configuration is the highest one that contains both the
 *      Apple USB Multiplexor (ff/fe/02, bulk pair 0x04 OUT / 0x85 IN) and a
 *      CDC-NCM function (02/0d control + 0a data)
 *   3. if no such configuration exists yet, send vendor request 0x52
 *      (bmRequestType 0xc0 IN, wValue 0, wIndex 4, 1 byte); the iPhone
 *      re-enumerates with its CarPlay configurations added
 *   4. ESP-IDF can only choose the active configuration from the enumeration
 *      filter callback, which receives just the device descriptor. So the
 *      first time the CarPlay configuration is seen its value is cached per
 *      PID, then the root port is power-cycled (fallback: a second 0x52) so
 *      the device enumerates again and the filter picks that configuration.
 *      The host library then caches the right active configuration descriptor
 *      and the USBMUX interface can be claimed.
 *   5. claim USBMUX and start usbmux_stream (USBMUX v2 + background TCP pump)
 *   6. lockdown pairing (RSA-2048 PairRecord, "Trust" prompt, stored in NVS),
 *      StartSession + TLS 1.2, StartService com.apple.carkit.service (+ TLS)
 *   7. run the iAP2 control state machine (iap2_carplay) on the carkit stream.
 *
 * Later milestones: NCM Host + IPv6 (4.4), AirPlay on port 7000 (4.5).
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "usb/usb_host.h"

#include "carplay_host.h"
#include "usbmux_stream.h"
#include "cp_lockdown.h"
#include "iap2_carplay.h"
#include "mfi_local.h"
#include "carplay_ncm.h"
#include "airplay/airplay_server.h"
#include "carplay_video.h"

static const char *TAG = "carplay_host";

#if CONFIG_CARPLAY_VIDEO_TEST
static void video_cb_adapter(const uint8_t *annexb, size_t len, void *ctx)
{
    (void)ctx;
    carplay_video_feed(annexb, len);
}
#endif

#define APPLE_VID               0x05AC
#define CARPLAY_VENDOR_REQ      0x52
#define CARPLAY_VENDOR_INDEX    4
#define CARPLAY_VENDOR_LEN      1
#define CTRL_TIMEOUT_MS         1000

#define DESC_TYPE_INTERFACE     0x04
#define DESC_TYPE_ENDPOINT      0x05

#define USBMUX_CLASS            0xFF
#define USBMUX_SUBCLASS         0xFE
#define USBMUX_PROTOCOL         0x02
#define APPLE_ETH_CLASS         0xFF
#define APPLE_ETH_SUBCLASS      0xFD
#define APPLE_ETH_PROTOCOL      0x01
#define CDC_NCM_CTRL_CLASS      0x02
#define CDC_NCM_CTRL_SUBCLASS   0x0D
#define CDC_DATA_CLASS          0x0A

#define MUX_HEADER_BYTES        16
#define MUX_PROTO_VERSION       0
#define MUX_PROTO_SETUP         2
#define MUX_PROTO_TCP           6
#define MUX_VERSION             2
#define MUX_MAGIC               0xFEEDFACEu
#define MUX_BUF_BYTES           4096
#define MUX_MAX_STALE_FRAMES    32

#define LOCKDOWN_PORT           62078
#define TCP_FIN                 0x01
#define TCP_SYN                 0x02
#define TCP_RST                 0x04
#define TCP_ACK                 0x10

#define WAIT_FOREVER            0xFFFFFFFFu

typedef struct {
    bool found;
    uint8_t cfg_value;
    uint8_t mux_ifc;
    uint8_t mux_alt;
    uint8_t mux_out_ep;
    uint8_t mux_in_ep;
    uint16_t mux_out_mps;
    uint16_t mux_in_mps;
    uint8_t ncm_ctrl_ifc;
    uint8_t ncm_data_ifc;
    uint8_t ncm_data_alt;
    uint8_t ncm_in_ep;
    uint8_t ncm_out_ep;
    bool has_apple_eth;
} carplay_cfg_info_t;

typedef struct {
    uint8_t type;       /* 0 = new device, 1 = device gone */
    uint8_t address;
} host_evt_t;

/* Enumeration filter cache: (VID 0x05ac, PID) -> bConfigurationValue of the
 * CarPlay configuration, learned from a previous enumeration pass. */
static uint16_t s_pref_pid;
static uint8_t s_pref_cfg;

static QueueHandle_t s_evt_q;
static SemaphoreHandle_t s_installed;
static esp_err_t s_install_err = ESP_FAIL;
static usb_host_client_handle_t s_client;


/* ------------------------------------------------------------------------- */
/* Byte order helpers                                                        */


/* ------------------------------------------------------------------------- */
/* USB Host events                                                           */
/* ------------------------------------------------------------------------- */
static bool enum_filter_cb(const usb_device_desc_t *dev_desc, uint8_t *bConfigurationValue)
{
    if (dev_desc->idVendor == APPLE_VID && s_pref_cfg != 0 && dev_desc->idProduct == s_pref_pid &&
        s_pref_cfg <= dev_desc->bNumConfigurations) {
        ESP_LOGI(TAG, "enum filter: Apple %04x:%04x -> config %u (of %u)",
                 dev_desc->idVendor, dev_desc->idProduct, s_pref_cfg, dev_desc->bNumConfigurations);
        *bConfigurationValue = s_pref_cfg;
    } else if (dev_desc->idVendor == APPLE_VID) {
        ESP_LOGI(TAG, "enum filter: Apple %04x:%04x -> default config (bNumConfigurations=%u)",
                 dev_desc->idVendor, dev_desc->idProduct, dev_desc->bNumConfigurations);
    }
    return true;
}

static void client_event_cb(const usb_host_client_event_msg_t *event_msg, void *arg)
{
    (void)arg;
    host_evt_t evt = {0};
    if (event_msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        evt.type = 0;
        evt.address = event_msg->new_dev.address;
    } else if (event_msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        evt.type = 1;
    } else {
        return;
    }
    xQueueSend(s_evt_q, &evt, 0);
}

/* ------------------------------------------------------------------------- */
/* Descriptor parsing                                                        */
/* ------------------------------------------------------------------------- */
static void iface_finalize(carplay_cfg_info_t *info,
                           uint8_t num, uint8_t alt, uint8_t cls, uint8_t sub, uint8_t proto,
                           uint8_t ep_in, uint8_t ep_out, uint16_t in_mps, uint16_t out_mps)
{
    if (cls == USBMUX_CLASS && sub == USBMUX_SUBCLASS && proto == USBMUX_PROTOCOL && ep_in && ep_out) {
        info->mux_ifc = num;
        info->mux_alt = alt;
        info->mux_in_ep = ep_in;
        info->mux_out_ep = ep_out;
        info->mux_in_mps = in_mps;
        info->mux_out_mps = out_mps;
    } else if (cls == CDC_NCM_CTRL_CLASS && sub == CDC_NCM_CTRL_SUBCLASS) {
        if (info->ncm_ctrl_ifc == 0xFF) {
            info->ncm_ctrl_ifc = num;
        }
    } else if (cls == CDC_DATA_CLASS && ep_in && ep_out && info->ncm_ctrl_ifc != 0xFF &&
               num == (uint8_t)(info->ncm_ctrl_ifc + 1)) {
        info->ncm_data_ifc = num;
        info->ncm_data_alt = alt;
        info->ncm_in_ep = ep_in;
        info->ncm_out_ep = ep_out;
    } else if (cls == APPLE_ETH_CLASS && sub == APPLE_ETH_SUBCLASS && proto == APPLE_ETH_PROTOCOL) {
        info->has_apple_eth = true;
    }
}

static bool parse_carplay_cfg(const usb_config_desc_t *desc, carplay_cfg_info_t *info)
{
    memset(info, 0, sizeof(*info));
    info->cfg_value = desc->bConfigurationValue;
    info->mux_ifc = 0xFF;
    info->ncm_ctrl_ifc = 0xFF;
    info->ncm_data_ifc = 0xFF;

    const uint8_t *p = (const uint8_t *)desc;
    const size_t total = desc->wTotalLength;
    size_t off = desc->bLength;

    bool in_iface = false;
    uint8_t ifc_num = 0, ifc_alt = 0, ifc_cls = 0, ifc_sub = 0, ifc_proto = 0;
    uint8_t ep_in = 0, ep_out = 0;
    uint16_t in_mps = 0, out_mps = 0;

    while (off + 2 <= total) {
        const uint8_t len = p[off];
        const uint8_t type = p[off + 1];
        if (len < 2 || off + len > total) {
            break;
        }
        if (type == DESC_TYPE_INTERFACE && len >= sizeof(usb_intf_desc_t)) {
            if (in_iface) {
                iface_finalize(info, ifc_num, ifc_alt, ifc_cls, ifc_sub, ifc_proto,
                               ep_in, ep_out, in_mps, out_mps);
            }
            const usb_intf_desc_t *itf = (const usb_intf_desc_t *)(p + off);
            in_iface = true;
            ifc_num = itf->bInterfaceNumber;
            ifc_alt = itf->bAlternateSetting;
            ifc_cls = itf->bInterfaceClass;
            ifc_sub = itf->bInterfaceSubClass;
            ifc_proto = itf->bInterfaceProtocol;
            ep_in = ep_out = 0;
            in_mps = out_mps = 0;
        } else if (type == DESC_TYPE_ENDPOINT && len >= sizeof(usb_ep_desc_t) && in_iface) {
            const usb_ep_desc_t *ep = (const usb_ep_desc_t *)(p + off);
            const bool is_bulk = (ep->bmAttributes & USB_BM_ATTRIBUTES_XFERTYPE_MASK) == USB_BM_ATTRIBUTES_XFER_BULK;
            const bool is_in = (ep->bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK) != 0;
            const uint16_t mps = ep->wMaxPacketSize & USB_W_MAX_PACKET_SIZE_MPS_MASK;
            if (is_bulk && is_in) {
                if (ep_in == 0 || ep->bEndpointAddress == 0x85) {
                    ep_in = ep->bEndpointAddress;
                    in_mps = mps;
                }
            } else if (is_bulk && !is_in) {
                if (ep_out == 0 || ep->bEndpointAddress == 0x04) {
                    ep_out = ep->bEndpointAddress;
                    out_mps = mps;
                }
            }
        }
        off += len;
    }
    if (in_iface) {
        iface_finalize(info, ifc_num, ifc_alt, ifc_cls, ifc_sub, ifc_proto,
                       ep_in, ep_out, in_mps, out_mps);
    }

    info->found = (info->mux_ifc != 0xFF && info->ncm_ctrl_ifc != 0xFF && info->ncm_data_ifc != 0xFF);
    return info->found;
}

/* Reads every configuration descriptor and keeps the highest one that has
 * USBMUX + NCM. Returns true and fills best if found. */
static bool find_carplay_config(usb_host_client_handle_t client, usb_device_handle_t dev,
                                uint8_t num_cfgs, carplay_cfg_info_t *best)
{
    memset(best, 0, sizeof(*best));
    best->mux_ifc = 0xFF;
    best->ncm_ctrl_ifc = 0xFF;
    best->ncm_data_ifc = 0xFF;
    bool found = false;

    for (uint8_t i = 1; i <= num_cfgs; i++) {
        const usb_config_desc_t *desc = NULL;
        if (usb_host_get_config_desc(client, dev, i, &desc) != ESP_OK || desc == NULL) {
            ESP_LOGW(TAG, "  cfg index %u: descriptor read failed", i);
            continue;
        }
        carplay_cfg_info_t info;
        parse_carplay_cfg(desc, &info);
        ESP_LOGI(TAG, "  cfg %u (value %u): total=%u ifaces=%u mux=%s(ifc %u) ncm=%s(ctrl %u data %u) apple_eth=%d",
                 i, desc->bConfigurationValue, desc->wTotalLength, desc->bNumInterfaces,
                 info.mux_ifc != 0xFF ? "yes" : "no", info.mux_ifc,
                 info.found ? "yes" : "no", info.ncm_ctrl_ifc, info.ncm_data_ifc, info.has_apple_eth);
        if (info.found) {
            *best = info;
            found = true;
        }
        usb_host_free_config_desc(desc);
    }
    return found;
}

/* ------------------------------------------------------------------------- */
/* Control / bulk transfer helpers                                           */
/* ------------------------------------------------------------------------- */
static void xfer_done_cb(usb_transfer_t *transfer)
{
    SemaphoreHandle_t done = (SemaphoreHandle_t)transfer->context;
    xSemaphoreGive(done);
}

static esp_err_t ctrl_xfer(usb_host_client_handle_t client, usb_device_handle_t dev,
                           uint8_t bm_request_type, uint8_t b_request, uint16_t w_value, uint16_t w_index,
                           void *data, uint16_t w_length, int *actual_out)
{
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    if (done == NULL) {
        return ESP_ERR_NO_MEM;
    }
    usb_transfer_t *xfer = NULL;
    esp_err_t err = usb_host_transfer_alloc(sizeof(usb_setup_packet_t) + w_length, 0, &xfer);
    if (err != ESP_OK) {
        vSemaphoreDelete(done);
        return err;
    }

    usb_setup_packet_t *setup = (usb_setup_packet_t *)xfer->data_buffer;
    memset(setup, 0, sizeof(*setup));
    setup->bmRequestType = bm_request_type;
    setup->bRequest = b_request;
    setup->wValue = w_value;
    setup->wIndex = w_index;
    setup->wLength = w_length;
    if (data != NULL && w_length > 0) {
        memcpy(xfer->data_buffer + sizeof(usb_setup_packet_t), data, w_length);
    }
    xfer->device_handle = dev;
    xfer->bEndpointAddress = 0;
    xfer->num_bytes = sizeof(usb_setup_packet_t) + w_length;
    xfer->callback = xfer_done_cb;
    xfer->context = done;

    err = usb_host_transfer_submit_control(client, xfer);
    if (err == ESP_OK) {
        if (xSemaphoreTake(done, pdMS_TO_TICKS(CTRL_TIMEOUT_MS)) != pdTRUE) {
            ESP_LOGW(TAG, "control req 0x%02x timed out (transfer left in flight)", b_request);
            return ESP_ERR_TIMEOUT;
        }
        if (xfer->status != USB_TRANSFER_STATUS_COMPLETED) {
            ESP_LOGW(TAG, "control req 0x%02x failed, status=%d", b_request, (int)xfer->status);
            err = ESP_FAIL;
        } else {
            if (actual_out != NULL) {
                *actual_out = xfer->actual_num_bytes - (int)sizeof(usb_setup_packet_t);
            }
            if (data != NULL && w_length > 0) {
                memcpy(data, xfer->data_buffer + sizeof(usb_setup_packet_t), w_length);
            }
        }
    } else {
        ESP_LOGW(TAG, "control req 0x%02x submit failed: %s", b_request, esp_err_to_name(err));
    }

    usb_host_transfer_free(xfer);
    vSemaphoreDelete(done);
    return err;
}


/* ------------------------------------------------------------------------- */
/* Per-device flow                                                           */
/* ------------------------------------------------------------------------- */

/* Local MAC and derived IPv6 link-local address for the NCM link (brought up in 4.4).
 * EUI-64 of 02:E0:4C:12:34:56 flips the U/L bit -> 00:E0:4C:FF:FE:12:34:56. */
#define CP_NCM_MAC_STR      "02:E0:4C:12:34:56"
#define CP_NCM_LINKLOCAL    "fe80::e0:4cff:fe12:3456"
#define CP_AIRPLAY_PORT     7000

static int iap2_link_write(void *user, const uint8_t *data, size_t len)
{
    (void)user;
    return cp_carkit_write(data, len);
}

static void iap2_event_cb(void *user, iap2_carplay_event_t ev, const char *detail)
{
    (void)user;
    switch (ev) {
    case IAP2_CARPLAY_EVT_LOG:
        if (detail) ESP_LOGI(TAG, "iap2: %s", detail);
        break;
    case IAP2_CARPLAY_EVT_LINK_READY:
        ESP_LOGI(TAG, "=== iAP2 link READY (normal mode) ===");
        break;
    case IAP2_CARPLAY_EVT_IDENT_ACCEPTED:
        ESP_LOGI(TAG, "=== iAP2 Identification ACCEPTED by iPhone ===");
        break;
    case IAP2_CARPLAY_EVT_IDENT_REJECTED:
        ESP_LOGW(TAG, "iAP2 Identification REJECTED (params: %s)", detail ? detail : "?");
        break;
    case IAP2_CARPLAY_EVT_AUTHENTICATED:
        ESP_LOGI(TAG, "=== iAP2 MFi authentication SUCCEEDED ===");
        break;
    case IAP2_CARPLAY_EVT_CARPLAY_START_SENT:
        ESP_LOGI(TAG, "=== iAP2 CarPlayStartSession (0x4301) sent ===");
        break;
    case IAP2_CARPLAY_EVT_FAILED:
        ESP_LOGW(TAG, "iAP2 status: %s (no MFi certificate configured yet: expected at 0xAA00)",
                 detail ? detail : "?");
        break;
    }
}

static void run_iap2_session(const carplay_cfg_info_t *info)
{
    ESP_LOGI(TAG, "run_iap2_session: starting (pubkey=%s)", airplay_server_public_key_hex() ? "real" : "none");
    char mac_str[24] = CP_NCM_MAC_STR;
    const uint8_t *ncm_mac = carplay_ncm_mac();
    if (ncm_mac) {
        snprintf(mac_str, sizeof(mac_str), "%02x:%02x:%02x:%02x:%02x:%02x",
                 ncm_mac[0], ncm_mac[1], ncm_mac[2], ncm_mac[3], ncm_mac[4], ncm_mac[5]);
    }
    const char *ncm_ip6 = carplay_ncm_ipv6();
    const char *pubkey_hex = airplay_server_public_key_hex();
    iap2_carplay_config_t cfg = {
        .name = "HR CarPlay",
        .model_identifier = "HR-CarPlay-1",
        .manufacturer = "HRCluster",
        .serial_number = "HR0001",
        .firmware_version = "0.1",
        .hardware_version = "1.0",
        .ea_protocol = "com.hrcluster.carplay",
        .ncm_interface = info->ncm_ctrl_ifc,
        .ipv6_address = ncm_ip6 ? ncm_ip6 : CP_NCM_LINKLOCAL,
        .airplay_port = CP_AIRPLAY_PORT,
        .device_identifier = mac_str,
        .public_key_hex = pubkey_hex ? pubkey_hex : "",
        .source_version = "1.0",
        .available_current_ma = 1000,
    };
    iap2_mfi_ops_t mfi = {0};
    if (mfi_local_init() == 0) {
        mfi_local_ops(&mfi);
    } else {
        ESP_LOGW(TAG, "mfi_local_init failed: continuing without MFi identity (stops at 0xAA00)");
    }
    iap2_carplay_t *cp = iap2_carplay_create(&cfg, &mfi, iap2_link_write, NULL, iap2_event_cb, NULL);
    if (!cp) {
        ESP_LOGE(TAG, "iap2_carplay_create failed");
        return;
    }
    uint32_t now = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
    iap2_carplay_start(cp, now);

    uint8_t buf[8192];
    while (usbmux_stream_is_up()) {
        int n = cp_carkit_read_some(buf, sizeof(buf), 200);
        now = (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
        if (n < 0) {
            ESP_LOGW(TAG, "carkit stream closed by peer or USB disconnected");
            break;
        }
        if (n > 0) {
            iap2_carplay_feed(cp, buf, (size_t)n, now);
        }
        iap2_carplay_tick(cp, now);
    }
    iap2_carplay_destroy(cp);
}

static void run_carplay(usb_device_handle_t dev, const usb_config_desc_t *act, const carplay_cfg_info_t *info)
{
    ESP_LOGI(TAG, "CarPlay configuration active: cfg=%u mux ifc=%u alt=%u out=0x%02x in=0x%02x "
             "ncm ctrl=%u data=%u alt=%u apple_eth=%d",
             act->bConfigurationValue, info->mux_ifc, info->mux_alt, info->mux_out_ep, info->mux_in_ep,
             info->ncm_ctrl_ifc, info->ncm_data_ifc, info->ncm_data_alt, info->has_apple_eth);

    esp_err_t err = usb_host_interface_claim(s_client, dev, info->mux_ifc, info->mux_alt);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "claim USBMUX interface %u failed: %s", info->mux_ifc, esp_err_to_name(err));
        return;
    }
    err = usbmux_stream_start(s_client, dev, info->mux_out_ep, info->mux_in_ep);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usbmux_stream_start failed: %s", esp_err_to_name(err));
        usb_host_interface_release(s_client, dev, info->mux_ifc);
        return;
    }
    ESP_LOGI(TAG, "milestone 4.1 OK: USBMUX up (persistent transport); starting NCM + lockdown...");

    carplay_ncm_cfg_t ncm_cfg = {
        .client = s_client,
        .dev = dev,
        .ncm_ctrl_ifc = info->ncm_ctrl_ifc,
        .ncm_data_ifc = info->ncm_data_ifc,
        .ncm_in_ep = info->ncm_in_ep,
        .ncm_out_ep = info->ncm_out_ep,
    };
    bool ncm_ok = (carplay_ncm_start(&ncm_cfg) == 0);
    if (ncm_ok) {
#if CONFIG_CARPLAY_VIDEO_TEST
        airplay_server_set_video_cb(video_cb_adapter, NULL);
#endif
        if (airplay_server_init() != ESP_OK || airplay_server_start(CP_AIRPLAY_PORT) != ESP_OK) {
            ESP_LOGE(TAG, "AirPlay server failed to start");
        }
    }

    uint16_t carkit_port = 0;
    bool carkit_ssl = false;
    if (cp_lockdown_bring_up(&carkit_port, &carkit_ssl) == 0) {
        run_iap2_session(info);
    }

    cp_lockdown_shutdown();
    usbmux_stream_stop();
    airplay_server_stop();
    if (ncm_ok) carplay_ncm_stop();
    usb_host_interface_release(s_client, dev, info->mux_ifc);
}

static void send_carplay_request(usb_device_handle_t dev)
{
    uint8_t resp = 0;
    int actual = 0;
    esp_err_t err = ctrl_xfer(s_client, dev, 0xC0, CARPLAY_VENDOR_REQ, 0, CARPLAY_VENDOR_INDEX,
                              &resp, CARPLAY_VENDOR_LEN, &actual);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "vendor request 0x52 OK (returned 1 byte: 0x%02x)", resp);
    } else {
        ESP_LOGW(TAG, "vendor request 0x52 failed: %s", esp_err_to_name(err));
    }
}

static void power_cycle_root_port(void)
{
    esp_err_t err = usb_host_lib_set_root_port_power(false);
    ESP_LOGI(TAG, "root port power off: %s", esp_err_to_name(err));
    vTaskDelay(pdMS_TO_TICKS(300));
    err = usb_host_lib_set_root_port_power(true);
    ESP_LOGI(TAG, "root port power on: %s", esp_err_to_name(err));
}

static bool wait_new_dev(uint32_t timeout_ms, uint8_t *addr)
{
    const TickType_t start = xTaskGetTickCount();
    for (;;) {
        TickType_t wait = portMAX_DELAY;
        if (timeout_ms != WAIT_FOREVER) {
            const TickType_t elapsed = xTaskGetTickCount() - start;
            const TickType_t limit = pdMS_TO_TICKS(timeout_ms);
            if (elapsed >= limit) {
                return false;
            }
            wait = limit - elapsed;
        }
        host_evt_t evt;
        if (xQueueReceive(s_evt_q, &evt, wait) != pdTRUE) {
            return false;
        }
        if (evt.type == 0) {
            *addr = evt.address;
            return true;
        }
        ESP_LOGI(TAG, "device-gone event while waiting for a new device");
    }
}

static void handle_device(uint8_t addr)
{
    usb_device_handle_t dev = NULL;
    esp_err_t err = usb_host_device_open(s_client, addr, &dev);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "open device addr %u failed: %s", addr, esp_err_to_name(err));
        return;
    }

    const usb_device_desc_t *dd = NULL;
    if (usb_host_get_device_descriptor(dev, &dd) != ESP_OK || dd == NULL) {
        usb_host_device_close(s_client, dev);
        return;
    }
    ESP_LOGI(TAG, "device addr=%u: VID:PID %04x:%04x bcdUSB=%04x bNumConfigurations=%u",
             addr, dd->idVendor, dd->idProduct, dd->bcdUSB, dd->bNumConfigurations);
    if (dd->idVendor != APPLE_VID) {
        ESP_LOGI(TAG, "not an Apple device; ignoring (connect the iPhone to the USB 2.0 Type-A port)");
        usb_host_device_close(s_client, dev);
        return;
    }
    uint16_t pid = dd->idProduct;
    uint8_t num_cfgs = dd->bNumConfigurations;

    for (int step = 0; step < 6; step++) {
        /* The descriptor may change after a re-enumeration (0x52 adds configurations). */
        if (usb_host_get_device_descriptor(dev, &dd) == ESP_OK && dd != NULL) {
            pid = dd->idProduct;
            num_cfgs = dd->bNumConfigurations;
        }

        carplay_cfg_info_t info;
        const bool found = find_carplay_config(s_client, dev, num_cfgs, &info);
        const usb_config_desc_t *act = NULL;
        uint8_t act_cfg = 0;
        uint8_t act_ifaces = 0;
        if (usb_host_get_active_config_descriptor(dev, &act) == ESP_OK && act != NULL) {
            act_cfg = act->bConfigurationValue;
            act_ifaces = act->bNumInterfaces;
        }
        ESP_LOGI(TAG, "step %d: active cfg=%u (ifaces=%u), carplay cfg=%u (found=%d)",
                 step, act_cfg, act_ifaces, info.cfg_value, found);

        if (found && act_cfg == info.cfg_value) {
            run_carplay(dev, act, &info);
            usb_host_device_close(s_client, dev);
            return;
        }

        if (found) {
            /* CarPlay configuration exists but is not active: cache it for the
             * enumeration filter and make the iPhone enumerate again. */
            s_pref_pid = pid;
            s_pref_cfg = info.cfg_value;
            ESP_LOGI(TAG, "CarPlay config is %u, active is %u: re-enumerating with config %u",
                     info.cfg_value, act_cfg, info.cfg_value);
            usb_host_device_close(s_client, dev);
            dev = NULL;
            power_cycle_root_port();
            uint8_t new_addr = 0;
            if (!wait_new_dev(4000, &new_addr)) {
                ESP_LOGW(TAG, "no re-enumeration after root-port power cycle; trying a second vendor 0x52");
                if (usb_host_device_open(s_client, addr, &dev) != ESP_OK) {
                    ESP_LOGE(TAG, "reopen device addr %u failed", addr);
                    return;
                }
                send_carplay_request(dev);
                usb_host_device_close(s_client, dev);
                dev = NULL;
                if (!wait_new_dev(10000, &new_addr)) {
                    ESP_LOGE(TAG, "iPhone did not re-enumerate after the second 0x52");
                    return;
                }
            }
            ESP_LOGI(TAG, "iPhone re-enumerated at addr %u", new_addr);
            addr = new_addr;
            if (usb_host_device_open(s_client, addr, &dev) != ESP_OK) {
                ESP_LOGE(TAG, "open re-enumerated device addr %u failed", addr);
                return;
            }
            continue;
        }

        /* No configuration with USBMUX + NCM yet: ask the iPhone to switch to CarPlay. */
        send_carplay_request(dev);
        usb_host_device_close(s_client, dev);
        dev = NULL;
        uint8_t new_addr = 0;
        if (!wait_new_dev(10000, &new_addr)) {
            ESP_LOGE(TAG, "iPhone did not re-enumerate after vendor 0x52");
            return;
        }
        ESP_LOGI(TAG, "iPhone re-enumerated at addr %u after 0x52", new_addr);
        addr = new_addr;
        if (usb_host_device_open(s_client, addr, &dev) != ESP_OK) {
            ESP_LOGE(TAG, "open device addr %u after 0x52 failed", addr);
            return;
        }
    }

    ESP_LOGW(TAG, "giving up after 6 configuration steps");
    if (dev != NULL) {
        usb_host_device_close(s_client, dev);
    }
}

/* ------------------------------------------------------------------------- */
/* Tasks                                                                     */
/* ------------------------------------------------------------------------- */
static void usb_lib_task(void *arg)
{
    (void)arg;
    usb_host_config_t host_cfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
        .enum_filter_cb = enum_filter_cb,
        .peripheral_map = BIT0,     /* peripheral 0 = OTG HS (Type-A host socket) */
    };
    s_install_err = usb_host_install(&host_cfg);
    if (s_install_err == ESP_OK) {
        ESP_LOGI(TAG, "USB Host installed on OTG HS (peripheral_map=0x%x)", host_cfg.peripheral_map);
    } else {
        ESP_LOGE(TAG, "usb_host_install failed: %s", esp_err_to_name(s_install_err));
    }
    xSemaphoreGive(s_installed);
    if (s_install_err != ESP_OK) {
        vTaskDelete(NULL);
        return;
    }
    for (;;) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(pdMS_TO_TICKS(10), &flags);
    }
}

static void client_events_task(void *arg)
{
    (void)arg;
    for (;;) {
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(20));
    }
}

static void host_worker_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "waiting for an Apple device on the USB 2.0 Type-A port "
             "(keep the OTG Type-C socket unplugged)");
    for (;;) {
        uint8_t addr = 0;
        if (!wait_new_dev(WAIT_FOREVER, &addr)) {
            continue;
        }
        ESP_LOGI(TAG, "new device at address %u", addr);
        handle_device(addr);
        ESP_LOGI(TAG, "waiting for the next device");
    }
}

esp_err_t carplay_host_init(void)
{
    s_evt_q = xQueueCreate(8, sizeof(host_evt_t));
    s_installed = xSemaphoreCreateBinary();
    if (s_evt_q == NULL || s_installed == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreatePinnedToCore(usb_lib_task, "usb_host_lib", 4096, NULL, 5, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    if (xSemaphoreTake(s_installed, pdMS_TO_TICKS(3000)) != pdTRUE) {
        ESP_LOGE(TAG, "USB Host install timed out");
        return ESP_ERR_TIMEOUT;
    }
    if (s_install_err != ESP_OK) {
        return s_install_err;
    }

    usb_host_client_config_t client_cfg = {
        .is_synchronous = false,
        .max_num_event_msg = 8,
        .async = {
            .client_event_callback = client_event_cb,
            .callback_arg = NULL,
        },
    };
    esp_err_t err = usb_host_client_register(&client_cfg, &s_client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_client_register failed: %s", esp_err_to_name(err));
        return err;
    }
    if (xTaskCreatePinnedToCore(client_events_task, "usb_client_evt", 4096, NULL, 5, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(host_worker_task, "carplay_host", 20480, NULL, 5, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    /* Reserve the USB DMA transfer buffers now, while internal RAM is still
     * free. They are only filled in when the iPhone's iAP2 interface shows up,
     * but BLE and the LVGL desktop start in between and would leave nothing
     * for them (usbmux_stream_start then fails with ESP_ERR_NO_MEM). */
    if (!usbmux_stream_reserve()) {
        ESP_LOGW(TAG, "usbmux transfer reserve failed (will retry on connect)");
    }
    return ESP_OK;
}
