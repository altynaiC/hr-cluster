#pragma once
/**
 * USBMUX v2 multiplexor over the iPhone's bulk endpoints with a background
 * receive pump and multiple concurrent virtual TCP connections (milestone 4.2+).
 *
 * The pump task owns all bulk-IN reads and dispatches incoming TCP segments to
 * per-connection ring buffers (allocated once in PSRAM and reused by slot).
 * Callers read/write from their own tasks without blocking USB RX.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "usb/usb_host.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct usbmux_conn usbmux_conn_t;

/**
 * Perform USBMUX v2 version + SETUP handshake on an already-claimed USBMUX
 * interface, then start the background bulk-IN pump task.
 */
esp_err_t usbmux_stream_start(usb_host_client_handle_t client, usb_device_handle_t dev,
                              uint8_t out_ep, uint8_t in_ep);

/**
 * Allocate the USB DMA transfer buffers up front. They come from internal RAM
 * and are only used once the iPhone's iAP2 interface is up, so allocating them
 * at USB host init (before BLE and LVGL take their share) keeps the connect
 * path from failing with ESP_ERR_NO_MEM. Repeated calls are cheap.
 */
bool usbmux_stream_reserve(void);

/** Stop the pump task and mark all connections closed. Safe to call on idle state. */
void usbmux_stream_stop(void);

bool usbmux_stream_is_up(void);

/** Open a virtual TCP connection to dst_port on the iPhone. NULL on timeout/failure. */
usbmux_conn_t *usbmux_tcp_open(uint16_t dst_port, uint32_t timeout_ms);

/** Read up to len bytes. Returns >0 bytes read, 0 on timeout, -1 on closed/error. */
int usbmux_tcp_read(usbmux_conn_t *c, uint8_t *buf, size_t len, uint32_t timeout_ms);

/** Write all bytes (chunked into <=16000 byte TCP segments). 0 on success, -1 on failure. */
int usbmux_tcp_write(usbmux_conn_t *c, const uint8_t *buf, size_t len);

/** Send FIN (best effort) and release the slot for future connections. */
void usbmux_tcp_close(usbmux_conn_t *c);

#ifdef __cplusplus
}
#endif
