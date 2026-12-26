#pragma once
/**
 * Minimal AirPlay (wired CarPlay) RTSP/HTTP server over the NCM IPv6 link-local interface (milestone 4.5).
 *
 * Implements /info, /pair-setup (SRP-6a PIN 3939 + Ed25519), /pair-verify (X25519 + Ed25519),
 * /auth-setup (MFi P-256 AuthV3), SETUP/RECORD/TEARDOWN, and the encrypted H.264 screen data stream
 * (type 110, 128-byte header + ChaCha20-Poly1305 + AVCC -> Annex B).
 *
 * Identity and paired iPhone long-term public keys are persisted in NVS ("ap_airplay").
 */
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*airplay_video_cb_t)(const uint8_t *annexb, size_t len, void *ctx);

/** Load/generate the persistent Ed25519 identity and paired keys. Call before iAP2 0x4301. */
esp_err_t airplay_server_init(void);

/** 64 lowercase hex chars of our Ed25519 public key (for iAP2 0x4301 param 4). */
const char *airplay_server_public_key_hex(void);

/** Register the sink for decoded-order Annex B H.264 access units. */
void airplay_server_set_video_cb(airplay_video_cb_t cb, void *ctx);

/** Start listening on the IPv6 AirPlay port (usually 7000). */
esp_err_t airplay_server_start(uint16_t port);

/** Stop the listener and any active session. */
void airplay_server_stop(void);

/** True while the listener is running. */
bool airplay_server_is_running(void);

/**
 * Send a HID input report to the iPhone over the encrypted event channel
 * (POST /command, bplist {"type":"hidSendReport","uuid":...,"hidReport":<data>}).
 * uuid is the hex string from /info (e.g. "2a2a2a2a" for the touchscreen).
 * Returns true if the report was handed to the event socket; false when no
 * AirPlay session / event connection is up (the report is dropped).
 * Safe to call from any task.
 */
bool airplay_server_send_hid(const char *uuid, const uint8_t *report, size_t len);

/**
 * Touchscreen helper: 2 contact slots x 6 bytes [id, tip, x_lo, x_hi, y_lo, y_hi],
 * coordinates little-endian in the display's widthPixels x heightPixels space.
 * Points beyond `slots` are ignored; missing slots are reported as tip=0.
 * Sends a full report every call (down / move / up).
 *
 * `id` goes in byte 0 and must change for every new contact: the iPhone treats
 * a contact whose id it just saw released as the same contact continuing and
 * ignores it, which makes only the first tap of a session work. The contact
 * itself must stay in slot 0 - a contact in slot 1 with slot 0 empty is dropped
 * as an invalid second finger.
 */
bool airplay_server_send_touch(uint8_t id, const uint16_t *x, const uint16_t *y, int slots);

/**
 * Release report: no contact, keeping the contact's last position and id.
 *
 * A release must keep the last contact position. airplay_server_send_touch()
 * with slots=0 sends (0,0), which the iPhone reads as the finger jumping to the
 * top-left corner before lifting, so a tap turns into a long swipe across the
 * screen and the tap action never fires (CarPlay highlights the control on
 * touch-down and then does nothing).
 */
bool airplay_server_send_touch_up(uint8_t id, uint16_t x, uint16_t y);

/** Max contact slots accepted by airplay_server_send_touch(). */
#define AIRPLAY_TOUCH_SLOTS 2

#ifdef __cplusplus
}
#endif
