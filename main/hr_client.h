#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum {
    HR_STATE_STARTING = 0,
    HR_STATE_SCANNING,
    HR_STATE_CONNECTING,
    HR_STATE_SUBSCRIBING,
    HR_STATE_STREAMING,
    HR_STATE_RETRY,
} hr_state_t;

typedef struct {
    hr_state_t state;
    uint16_t bpm;              /* 0 = no sample yet */
    bool contact_supported;
    bool contact_detected;
    char name[32];
    int rssi;
    uint32_t connected_s;      /* seconds of the current session */
    uint16_t avg_bpm;
    uint16_t min_bpm;
    uint16_t max_bpm;
    uint32_t samples;
    uint16_t rmssd_ms;         /* 0 when the sensor sends no RR intervals */
    uint16_t history[CONFIG_HR_STATS_HISTORY];
    uint16_t history_len;
    uint16_t history_head;     /* index of the oldest entry */
    uint8_t battery_pct;       /* sensor battery 0..100 %, 0xFF = unknown (0x180F/0x2A19) */
    uint8_t sensor_loc;        /* 0x2A38 sensor location (1=chest 2=wrist 6=foot ...), 0xFF = unknown */
} hr_snapshot_t;

/** Starts the NimBLE host on the P4 and the scan/connect loop. */
esp_err_t hr_client_start(void);

/** Copies the latest state; safe to call from the LVGL task. */
esp_err_t hr_client_snapshot(hr_snapshot_t *out);

/**
 * Asks the HR task to drop the current link / scan and reconnect now.
 * If switch_device is true, the current peer's address is avoided for 30 s so
 * a nearby alternative HR broadcaster is picked (falls back to the previous
 * device automatically when no other candidate appears). Safe to call from
 * an LVGL event callback (non-blocking).
 */
void hr_client_request_reconnect(bool switch_device);
