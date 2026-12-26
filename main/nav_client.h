#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

/* 安卓 App 自主完成 OSM 搜索和 OSRM 路线规划，再通过 BLE 发送导航状态。 */
typedef struct {
    bool     valid;           /* false = 尚未收到手机数据 */
    uint8_t  turn_icon;       /* 0=直行，1=左，2=右，3=左偏，4=右偏，
                               * 5=掉头，6=环岛，7=到达，8=出发，0xFF=无路线 */
    uint16_t next_dist_m;      /* metres to the next turn */
    char     road_name[24];   /* next road name (UTF-8, trimmed) */
    uint16_t speed_kmh;      /* current vehicle speed from GPS */
    uint8_t  hour, minute;   /* current time (from phone or local RTC) */

    /* Extended fields (BikeHud 0x01 packet, v2+). */
    int32_t  lat_e7, lng_e7;  /* current position * 1e7 */
    uint16_t bearing_d10;     /* travel direction * 10, degrees clockwise from north */
    uint32_t remain_m;        /* metres remaining on the route */
    uint16_t eta_min;         /* minutes to destination */
    uint8_t  speed_limit;     /* km/h, 0 = unknown */
    uint8_t  flags;           /* bit0 night, bit1 off-route, bit3 route active */
    uint8_t  next_turn_icon;  /* icon of the turn after the current one, 0xFF = none */
    uint16_t progress_pm;     /* route progress, per mille, 0xFFFF = unknown */
} nav_snapshot_t;

/* Initialise the BLE peripheral GATT service for navigation data.
 * Must be called after nimble_port_init() / hr_client_init(). */
esp_err_t nav_client_init(void);

/* Register the GATT database entries (GAP + GATT + NUS 0xFFE0 service).
 * MUST be called after nimble_port_init() and BEFORE the NimBLE host task
 * starts (nimble_port_freertos_init): NimBLE builds the ATT attribute table
 * once in ble_gatts_start(), which runs at host startup. Services added later
 * (e.g. from the sync callback) are only appended to a pending list and are
 * never visible to a peer — discoverServices() then returns an empty database. */
void nav_client_register_gatt(void);

/* BLE host 与控制器同步完成后调用，此时才允许启动广播。 */
void nav_client_host_synced(void);

/* Snapshot the latest navigation data (thread-safe). */
esp_err_t nav_client_snapshot(nav_snapshot_t *out);

/* Returns true when a phone is connected to the nav GATT service. */
bool nav_client_phone_connected(void);

/* Send the 0x83 map-frame ack (id, status, road/poi counts) to the phone.
 * Called by nav_map after a frame has been decoded (or rejected). */
void nav_client_send_frame_ack(uint16_t id, uint8_t status, uint16_t roads, uint16_t pois);
