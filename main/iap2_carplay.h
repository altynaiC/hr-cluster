#pragma once
/**
 * Wired CarPlay iAP2 control session (skeleton, pure C):
 *   link (iAP2) -> CSM (0x40 0x40) -> Identification (1D00/1D01/1D02) ->
 *   MFi authentication (AA00..AA05, signer pluggable) -> PowerSourceUpdate +
 *   subscriptions + StartHID -> CarPlayAvailability (4300) -> CarPlayStartSession (4301)
 *
 * Transport-agnostic: takes a byte-stream write callback (later the TLS carkit
 * stream; in tests a loopback pipe) and the caller feeds received bytes to
 * iap2_carplay_feed() and calls iap2_carplay_tick() periodically.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "iap2_csm.h"
#include "iap2_link.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /** Accessory MFi certificate (DER). Return 0 and set ptr/len, or -1. */
    int (*get_certificate)(void *user, const uint8_t **cert_ptr, size_t *cert_len);
    /** Sign the MFi challenge; return signature length (0 or less = error). */
    int (*sign_challenge)(void *user, const uint8_t *challenge, size_t challenge_len,
                          uint8_t *sig_out, size_t sig_cap);
    void *user;
} iap2_mfi_ops_t;

typedef struct {
    const char *name;
    const char *model_identifier;
    const char *manufacturer;
    const char *serial_number;
    const char *firmware_version;
    const char *hardware_version;
    const char *ea_protocol;
    uint8_t ncm_interface;              /* NCM control interface number in CarPlay config */
    const char *ipv6_address;           /* our IPv6 address on the NCM link, e.g. fe80::1 */
    uint16_t airplay_port;              /* AirPlay port, normally 7000 */
    const char *device_identifier;      /* e.g. our NCM MAC string (optional, may be NULL) */
    const char *public_key_hex;         /* Ed25519 public key (hex) for AirPlay pair-verify */
    const char *source_version;         /* e.g. "1.0" or AirPlay sourceVersion */
    uint16_t available_current_ma;      /* PowerSourceUpdate current, e.g. 1000 */
} iap2_carplay_config_t;

typedef enum {
    IAP2_CARPLAY_EVT_LOG = 1,           /* detail = short text */
    IAP2_CARPLAY_EVT_LINK_READY,
    IAP2_CARPLAY_EVT_IDENT_ACCEPTED,
    IAP2_CARPLAY_EVT_IDENT_REJECTED,    /* detail = rejected param list text */
    IAP2_CARPLAY_EVT_AUTHENTICATED,
    IAP2_CARPLAY_EVT_CARPLAY_START_SENT,
    IAP2_CARPLAY_EVT_FAILED,            /* detail = reason */
} iap2_carplay_event_t;

typedef void (*iap2_carplay_event_cb)(void *user, iap2_carplay_event_t event, const char *detail);

typedef struct iap2_carplay iap2_carplay_t;

iap2_carplay_t *iap2_carplay_create(const iap2_carplay_config_t *cfg, const iap2_mfi_ops_t *mfi,
                                    iap2_link_write_fn write_fn, void *write_user,
                                    iap2_carplay_event_cb event_cb, void *event_user);
void iap2_carplay_destroy(iap2_carplay_t *s);

/** Begin link negotiation over the byte stream (wired: sends marker + SYN). */
int iap2_carplay_start(iap2_carplay_t *s, uint32_t now_ms);
/** Feed bytes received from the carkit byte stream. */
void iap2_carplay_feed(iap2_carplay_t *s, const uint8_t *data, size_t len, uint32_t now_ms);
void iap2_carplay_tick(iap2_carplay_t *s, uint32_t now_ms);

bool iap2_carplay_is_running(const iap2_carplay_t *s);   /* authenticated */
bool iap2_carplay_has_start_session(const iap2_carplay_t *s);
int iap2_carplay_last_csm_message_id(const iap2_carplay_t *s);  /* last RX message id, -1 if none */

#ifdef __cplusplus
}
#endif
