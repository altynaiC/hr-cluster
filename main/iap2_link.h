#pragma once
/**
 * iAP2 link layer (pure C, no ESP-IDF dependencies; runs in host unit tests).
 *
 * Wire format:
 *   Marker (link detection): FF 55 02 00 EE 10 (6 bytes)
 *   Frame: FF 5A | u16 length | u8 control | u8 seq | u8 ack | u8 sessionId | payload | u8 payloadChecksum
 *     - length counts the 9-byte header and (when payload present) 1 payload checksum byte
 *     - header checksum = value that makes the sum of the 9 header bytes == 0 (mod 256)
 *     - payload checksum = value that makes the sum of payload+checksum == 0 (mod 256)
 *   Control bits: 0x80 SYNCHRONIZE, 0x40 ACKNOWLEDGEMENT (data frames carry it too), 0x20 EXTENDED_ACK, 0x10 RESET
 *   Session ids: 10 = control (CSM), 11 = external accessory, 12 = file transfer
 *
 * SYN payload (19 bytes): version(1) | maxOutgoing | u16 maxLength | u16 retransTimeoutMs |
 *   u16 ackTimeoutMs | maxRetransmissions | maxAcknowledgements | session descriptors (id, kind, version)*3
 *   - wired CarKit zero-ack mode: retransTimeout=0, ackTimeout=0, maxRetrans=0, maxAcks=0 (nbt_carplay, iOS 27 tested)
 *
 * The caller owns threading: feed() any received bytes, tick() periodically (e.g. every 50-100 ms) to
 * retransmit SYN, and send_csm() to send a complete CSM frame (split to peer maxLength).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IAP2_LINK_MARKER_LEN      6
#define IAP2_LINK_HEADER_SIZE     9
#define IAP2_LINK_SESSION_CTRL    10
#define IAP2_LINK_SESSION_EA      11
#define IAP2_LINK_SESSION_FILE    12

#define IAP2_LINK_EVENT_READY     1   /* negotiation finished, link is NORMAL */
#define IAP2_LINK_EVENT_DEAD      2   /* link failed (RST from peer, write error, ...) */

typedef int (*iap2_link_write_fn)(void *user, const uint8_t *data, size_t len);

typedef struct {
    iap2_link_write_fn write;                                 /* return 0 on success */
    void (*on_control)(void *user, const uint8_t *data, size_t len);    /* session 10 payload fragment */
    void (*on_event)(void *user, int event);                            /* IAP2_LINK_EVENT_* */
    void *user;
} iap2_link_io_t;

typedef struct {
    bool zero_acks;                  /* true for wired CarKit: advertise retrans/ack timeouts 0 */
    uint8_t max_outgoing;            /* packets we may have in flight: 4 (nbt) / 30 (LIVI) */
    uint16_t max_length;             /* largest wire frame we can receive: 65535 */
    uint8_t control_session_version; /* 2 (nbt car-tested) or 1 */
} iap2_link_cfg_t;

typedef struct iap2_link iap2_link_t;

/** Allocates the link object and its receive/frame buffers (>=64 KiB each; on ESP32 with
 *  CONFIG_SPIRAM_USE_MALLOC + SPIRAM_MALLOC_ALWAYSINTERNAL=16384 these come from PSRAM). */
iap2_link_t *iap2_link_create(const iap2_link_io_t *io, const iap2_link_cfg_t *cfg);
void iap2_link_destroy(iap2_link_t *l);

/** Starts negotiation: writes the iAP2 marker, and (wired_initiator=true) sends SYN immediately.
 *  With wired_initiator=false (Bluetooth style) the marker is re-sent until the phone's marker arrives. */
int iap2_link_start(iap2_link_t *l, uint32_t now_ms, bool wired_initiator);

int iap2_link_feed(iap2_link_t *l, const uint8_t *data, size_t len, uint32_t now_ms);
void iap2_link_tick(iap2_link_t *l, uint32_t now_ms);

/** Sends a complete CSM frame (0x40 0x40 ...), split into session-10 packets of at most
 *  peer maxLength - 10 bytes. Returns 0 or -1 on failure. */
int iap2_link_send_csm(iap2_link_t *l, const uint8_t *csm_frame, size_t csm_len, uint32_t now_ms);

bool iap2_link_is_normal(const iap2_link_t *l);
bool iap2_link_is_failed(const iap2_link_t *l);
uint16_t iap2_link_peer_max_payload(const iap2_link_t *l);
void iap2_link_get_peer_sync(const iap2_link_t *l, uint16_t *max_length, uint8_t *max_outgoing, uint8_t *max_acks);

#ifdef __cplusplus
}
#endif
