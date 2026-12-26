#pragma once
/**
 * iAP2 Control Session Message (CSM) wire codec and CarPlay message builders.
 *
 * Pure C, no ESP-IDF dependencies: runs on the host for unit tests.
 *
 * CSM frame:   0x40 0x40 | u16 length (incl. 6-byte header) | u16 messageId | body
 * Parameter:   u16 length (incl. 4-byte header) | u16 parameterId | payload
 * All integers big-endian. Types: void (0 bytes), u8, u16, u32, bool (u8),
 * string (NUL-terminated), string[] (several NUL-terminated strings in one
 * parameter), u16[] (big-endian array without count prefix), group (nested
 * parameters sharing the same format).
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IAP2_CSM_START          0x4040
#define IAP2_CSM_HEADER_SIZE    6
#define IAP2_CSM_MAX_FRAME      65535
#define IAP2_CSM_MAX_BODY       (IAP2_CSM_MAX_FRAME - IAP2_CSM_HEADER_SIZE)
#define IAP2_CSM_MAX_PARAM      65535

/* ---- Message IDs used by wired CarPlay ---- */
#define IAP2_MSG_START_IDENTIFICATION         0x1D00
#define IAP2_MSG_IDENTIFICATION_INFORMATION   0x1D01
#define IAP2_MSG_IDENTIFICATION_ACCEPTED      0x1D02
#define IAP2_MSG_IDENTIFICATION_REJECTED      0x1D03

#define IAP2_MSG_REQUEST_AUTHENTICATION_CERTIFICATE   0xAA00
#define IAP2_MSG_AUTHENTICATION_CERTIFICATE           0xAA01
#define IAP2_MSG_REQUEST_AUTHENTICATION_CHALLENGE     0xAA02
#define IAP2_MSG_AUTHENTICATION_RESPONSE              0xAA03
#define IAP2_MSG_AUTHENTICATION_FAILED                0xAA04
#define IAP2_MSG_AUTHENTICATION_SUCCEEDED             0xAA05

#define IAP2_MSG_CARPLAY_AVAILABILITY         0x4300
#define IAP2_MSG_CARPLAY_START_SESSION        0x4301

#define IAP2_MSG_START_NOW_PLAYING_UPDATES    0x5000
#define IAP2_MSG_NOW_PLAYING_UPDATE          0x5001
#define IAP2_MSG_START_ROUTE_GUIDANCE        0x5200
#define IAP2_MSG_ROUTE_GUIDANCE_UPDATE       0x5201
#define IAP2_MSG_START_COMMUNICATIONS        0x4157
#define IAP2_MSG_START_CALL_STATE            0x4154
#define IAP2_MSG_START_POWER_UPDATES         0xAE00
#define IAP2_MSG_POWER_SOURCE_UPDATE         0xAE03
#define IAP2_MSG_START_HID                   0x6800
#define IAP2_MSG_ACCESSORY_HID_REPORT        0x6802
#define IAP2_MSG_DEVICE_HID_REPORT           0x6801
#define IAP2_MSG_START_EA_PROTOCOL_SESSION   0xEA00

/* ---- Parameter builder ---- */
typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
    bool overflow;
} iap2_params_t;

void iap2_params_init(iap2_params_t *p, uint8_t *buf, size_t cap);
bool iap2_param_raw(iap2_params_t *p, uint16_t id, const void *data, size_t data_len);
bool iap2_param_void(iap2_params_t *p, uint16_t id);
bool iap2_param_u8(iap2_params_t *p, uint16_t id, uint8_t v);
bool iap2_param_bool(iap2_params_t *p, uint16_t id, bool v);
bool iap2_param_u16(iap2_params_t *p, uint16_t id, uint16_t v);
bool iap2_param_u32(iap2_params_t *p, uint16_t id, uint32_t v);
bool iap2_param_string(iap2_params_t *p, uint16_t id, const char *s);
bool iap2_param_string_array(iap2_params_t *p, uint16_t id, const char *const *items, size_t count);
bool iap2_param_u16_array(iap2_params_t *p, uint16_t id, const uint16_t *vals, size_t count);

/* ---- Frame encoder ---- */
size_t iap2_csm_encode(uint8_t *out, size_t cap, uint16_t message_id, const uint8_t *body, size_t body_len);

/* ---- Parameter reader ---- */
typedef struct {
    const uint8_t *p;
    size_t left;
} iap2_param_iter_t;

void iap2_param_iter_init(iap2_param_iter_t *it, const uint8_t *body, size_t body_len);
bool iap2_param_next(iap2_param_iter_t *it, uint16_t *id, const uint8_t **val, size_t *val_len);
const uint8_t *iap2_param_find(const uint8_t *body, size_t body_len, uint16_t id, size_t *val_len);
bool iap2_val_u16(const uint8_t *val, size_t len, uint16_t *out);
bool iap2_val_u32(const uint8_t *val, size_t len, uint32_t *out);

/* ---- Stream framer (reassembles CSM frames from arbitrary byte chunks) ---- */
typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t head;
    size_t tail;
} iap2_csm_framer_t;

typedef bool (*iap2_csm_frame_cb)(void *user, uint16_t message_id, const uint8_t *body, size_t body_len);

void iap2_csm_framer_init(iap2_csm_framer_t *f, uint8_t *buf, size_t cap);
bool iap2_csm_framer_push(iap2_csm_framer_t *f, const uint8_t *data, size_t len);  /* false on overflow (resets) */
void iap2_csm_framer_drain(iap2_csm_framer_t *f, iap2_csm_frame_cb cb, void *user);

/* ---- CarPlay / control message builders ---- */
typedef struct {
    const char *name;
    const char *model_identifier;
    const char *manufacturer;
    const char *serial_number;
    const char *firmware_version;
    const char *hardware_version;
    const char *language;                /* e.g. "en" */
    const char *ea_protocol;             /* e.g. "com.hrcluster.carplay" */
    uint8_t ncm_interface;               /* NCM control interface number in the CarPlay config */
} iap2_ident_cfg_t;

/* 0x1D01 IdentificationInformation (wired transport, media playback HID remote). */
size_t iap2_msg_identification_information(uint8_t *out, size_t cap, const iap2_ident_cfg_t *cfg);

/* 0x4301 CarPlayStartSession (wired group 0 = IPv6 address list). */
size_t iap2_msg_carplay_start_session_wired(uint8_t *out, size_t cap, const char *ipv6_address,
                                            uint16_t airplay_port, const char *device_identifier,
                                            const char *public_key_hex, const char *source_version);

/* 0xAA01 AuthenticationCertificate: param 0 = raw certificate bytes. */
size_t iap2_msg_authentication_certificate(uint8_t *out, size_t cap, const uint8_t *cert, size_t cert_len);
/* 0xAA03 AuthenticationResponse: param 0 = signature. */
size_t iap2_msg_authentication_response(uint8_t *out, size_t cap, const uint8_t *sig, size_t sig_len);
/* 0xAE03 PowerSourceUpdate: param 0 = available current (mA), param 1 = charging. */
size_t iap2_msg_power_source_update(uint8_t *out, size_t cap, uint16_t available_ma);
/* 0x5000 StartNowPlayingUpdates (title/album/artist/playback/duration; no artwork). */
size_t iap2_msg_start_now_playing(uint8_t *out, size_t cap);
/* 0x6800 StartHID for the media playback remote. */
size_t iap2_msg_start_hid_media_remote(uint8_t *out, size_t cap, uint16_t vendor_id, uint16_t product_id);

#ifdef __cplusplus
}
#endif
