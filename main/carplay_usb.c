/* CarPlay Phase 2 - USB Device (gadget) bring-up.
 *
 * ESP32-P4 has a USB 2.0 OTG High-Speed controller with a dedicated UTMI PHY
 * on USB_DP/USB_DM, independent of the USB Serial/JTAG used for the console.
 * In wired CarPlay the iPhone is the USB Host and this device must enumerate
 * as a USB Device (iAP2 + NCM). This module brings up:
 *   - CDC ACM for enumeration bring-up / debug (COM port on the PC), and
 *   - CDC-NCM as a USB virtual Ethernet card bridged to an lwIP netif with a
 *     DHCP server, so the PC (and later the iPhone) can exchange IP traffic.
 */
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "tinyusb.h"
#include "tinyusb_cdc_acm.h"
#include "tinyusb_default_config.h"
#include "tinyusb_net.h"

#include "lwip/etharp.h"
#include "lwip/ip_addr.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"
#include "apps/dhcpserver/dhcpserver.h"

#include "carplay_usb.h"

static const char *TAG = "carplay_usb";

#if CONFIG_TINYUSB_NET_MODE_NCM
#define NCM_IP_ADDR   "192.168.7.1"
#define NCM_NET_MASK  "255.255.255.0"

static struct netif s_ncm_netif;
static dhcps_t *s_dhcps;
static esp_err_t s_ncm_add_result = ESP_FAIL;

static err_t ncm_netif_init(struct netif *netif);

static void on_ncm_lease(void *cb_arg, uint8_t client_ip[4], uint8_t client_mac[6])
{
    (void)cb_arg;
    (void)client_mac;
    ESP_LOGI(TAG, "DHCP lease assigned: %u.%u.%u.%u", client_ip[0], client_ip[1], client_ip[2], client_ip[3]);
}

/* Runs on the TCPIP task: create and bring up netif + DHCP server directly.
 * Note: TinyUSB's NCM class never calls tud_network_init_cb() (that callback is
 * only used by ECM/RNDIS), so we must not wait for on_init_callback here. */
static void ncm_netif_setup(void *ctx)
{
    (void)ctx;
    ip4_addr_t ip, mask, gw;
    ip4addr_aton(NCM_IP_ADDR, &ip);
    ip4addr_aton(NCM_NET_MASK, &mask);
    IP4_ADDR(&gw, 0, 0, 0, 0);

    struct netif *n = netif_add(&s_ncm_netif, &ip, &mask, &gw, &s_ncm_netif,
                                ncm_netif_init, tcpip_input);
    if (n != &s_ncm_netif) {
        s_ncm_add_result = ESP_FAIL;
        return;
    }
    netif_set_up(n);
    netif_set_link_up(n);
    netif_set_default(n);

    if (s_dhcps == NULL) {
        s_dhcps = dhcps_new();
    }
    /* dhcps->dhcps_cb is NULL by default and called unconditionally on ACK
     * send; register it before starting or every lease ACK jumps to NULL. */
    if (s_dhcps != NULL) {
        dhcps_set_new_lease_cb(s_dhcps, on_ncm_lease, NULL);
    }
    if (s_dhcps == NULL || dhcps_start(s_dhcps, n, ip) != ERR_OK) {
        s_ncm_add_result = ESP_FAIL;
        ESP_LOGE(TAG, "NCM DHCP server failed to start");
        return;
    }
    s_ncm_add_result = ESP_OK;
    ESP_LOGI(TAG, "NCM netif up: " NCM_IP_ADDR " (DHCP server active)");
}

/* Called from tud_network_recv_cb() on the TinyUSB task: raw Ethernet frame in. */
static esp_err_t on_ncm_recv(void *buffer, uint16_t len, void *ctx)
{
    struct netif *netif = (struct netif *)ctx;
    struct pbuf *p = pbuf_alloc(PBUF_RAW, len, PBUF_RAM);
    if (p == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (pbuf_take(p, buffer, len) != ERR_OK) {
        pbuf_free(p);
        return ESP_FAIL;
    }
    /* netif->input is tcpip_input; it takes ownership of p on ERR_OK. */
    if (netif->input(p, netif) != ERR_OK) {
        pbuf_free(p);
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* Called by lwIP on the TCPIP task: raw Ethernet frame out. */
static err_t ncm_linkoutput(struct netif *netif, struct pbuf *p)
{
    (void)netif;
    struct pbuf *contig = p;
    if (p->next != NULL) {
        contig = pbuf_coalesce(p, PBUF_RAM);
        if (contig == NULL) {
            return ERR_MEM;
        }
    }
    esp_err_t err = tinyusb_net_send_sync(contig->payload, contig->len, NULL, pdMS_TO_TICKS(200));
    if (contig != p) {
        pbuf_free(contig);
    }
    return (err == ESP_OK) ? ERR_OK : ERR_IF;
}

static err_t ncm_netif_init(struct netif *netif)
{
    netif->name[0] = 'u';
    netif->name[1] = 's';
    netif->linkoutput = ncm_linkoutput;
    netif->output = etharp_output;
    netif->mtu = 1500;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_IGMP;
    /* Locally administered device MAC, distinct from the host adapter MAC
     * (Windows reads the adapter MAC from tinyusb_net's iMACAddress string). */
    static const uint8_t dev_mac[6] = {0x02, 0xE5, 0x32, 0x50, 0x04, 0x01};
    netif->hwaddr_len = sizeof(dev_mac);
    memcpy(netif->hwaddr, dev_mac, sizeof(dev_mac));
    return ERR_OK;
}

#endif /* CONFIG_TINYUSB_NET_MODE_NCM */

static void on_usb_event(tinyusb_event_t *event, void *arg)
{
    (void)arg;
    switch (event->id) {
    case TINYUSB_EVENT_ATTACHED:
        ESP_LOGI(TAG, "USB attached (rhport=%u)", (unsigned)event->rhport);
        break;
    case TINYUSB_EVENT_DETACHED:
        ESP_LOGI(TAG, "USB detached (rhport=%u)", (unsigned)event->rhport);
        break;
    default:
        break;
    }
}

esp_err_t carplay_usb_init(void)
{
    /* P4 HS port needs the GPIO ISR service installed before TinyUSB starts. */
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "gpio_install_isr_service failed: %s", esp_err_to_name(err));
        return err;
    }

    tinyusb_config_t tusb_cfg = TINYUSB_CONFIG_HIGH_SPEED(on_usb_event, NULL);
    ESP_RETURN_ON_ERROR(tinyusb_driver_install(&tusb_cfg), TAG, "tinyusb_driver_install failed");

#if CONFIG_TINYUSB_CDC_ENABLED
    const tinyusb_config_cdcacm_t acm_cfg = {
        .cdc_port = TINYUSB_CDC_ACM_0,
    };
    ESP_RETURN_ON_ERROR(tinyusb_cdcacm_init(&acm_cfg), TAG, "tinyusb_cdcacm_init failed");
#endif

#if CONFIG_TINYUSB_NET_MODE_NCM
    /* Start the lwIP tcpip_thread before any tcpip_callback_* call. */
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init failed");

    tinyusb_net_config_t net_cfg = {
        .on_init_callback = NULL, /* not called by TinyUSB NCM driver */
        .on_recv_callback = on_ncm_recv,
        .user_context = &s_ncm_netif,
    };
    ESP_RETURN_ON_ERROR(esp_read_mac(net_cfg.mac_addr, ESP_MAC_BASE), TAG, "esp_read_mac failed");
    ESP_RETURN_ON_ERROR(tinyusb_net_init(&net_cfg), TAG, "tinyusb_net_init failed");

    tcpip_callback_with_block(ncm_netif_setup, NULL, 1);
    if (s_ncm_add_result != ESP_OK) {
        ESP_LOGE(TAG, "NCM netif/DHCP setup failed (continuing without reboot)");
    }
    ESP_LOGI(TAG, "USB Device (CDC ACM + NCM) ready on OTG HS port");
#else
    ESP_LOGI(TAG, "USB Device (CDC ACM) ready on OTG HS port");
#endif
    return ESP_OK;
}
