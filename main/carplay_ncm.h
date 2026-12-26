#pragma once
/**
 * CDC-NCM Host (NTB16) + raw lwIP netif with IPv6 link-local for wired CarPlay (milestone 4.4).
 *
 * Claims the NCM control interface and data interface alt 1 on the iPhone, sets 16-bit NTB
 * format (required so iOS sends "NCMH" blocks instead of "ncmx"), brings up a lwIP Ethernet
 * netif with its derived IPv6 link-local address, and bridges bulk USB <-> lwIP pbufs.
 */
#include <stdint.h>

#include "usb/usb_host.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    usb_host_client_handle_t client;
    usb_device_handle_t dev;
    uint8_t ncm_ctrl_ifc;
    uint8_t ncm_data_ifc;
    uint8_t ncm_in_ep;
    uint8_t ncm_out_ep;
} carplay_ncm_cfg_t;

/** Claim interfaces, configure NTB16, start RX/TX tasks and lwIP netif. 0 on success. */
int carplay_ncm_start(const carplay_ncm_cfg_t *cfg);

/** Stop tasks, remove netif and release claimed NCM interfaces. */
void carplay_ncm_stop(void);

/** Lowercase IPv6 link-local string (valid while started, NULL before). */
const char *carplay_ncm_ipv6(void);

/** 6-byte host MAC from the iMACAddress functional descriptor. */
const uint8_t *carplay_ncm_mac(void);

#ifdef __cplusplus
}
#endif
