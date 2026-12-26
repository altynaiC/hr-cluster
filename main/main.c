#include "esp_err.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs_flash.h"

#include "board_display.h"
#include "esp_heap_caps.h"
#include "esp_lvgl_port.h"
#include "hr_client.h"
#include "nav_client.h"
#include "ui_shell.h"
#if CONFIG_CARPLAY_USB_DEVICE
#include "carplay_usb.h"
#endif
#if CONFIG_CARPLAY_USB_HOST
#include "carplay_host.h"
#endif
#include "carplay_video.h"

/* Internal RAM is the scarce resource here (USB host DMA transfer buffers and
 * LVGL draw buffers both need it), so print what each init step leaves behind. */
static void log_heap(const char *stage)
{
    ESP_LOGI("heap", "%-10s internal free=%6u largest=%6u | dma largest=%6u | psram free=%u",
             stage, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

void app_main(void)
{
    ESP_LOGW("boot", "reset reason=%d", esp_reset_reason());

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    ESP_ERROR_CHECK(board_display_init());
    log_heap("display");

#if CONFIG_CARPLAY_USB_DEVICE
    /* Bring up USB before the video tasks so enumeration never depends on how
     * busy the decode/render pipeline is. */
    ESP_ERROR_CHECK(carplay_usb_init());
#endif

#if CONFIG_CARPLAY_USB_HOST
    /* Task #4: P4 is the USB Host on the Type-A socket (iPhone = device). */
    ESP_ERROR_CHECK(carplay_host_init());
    log_heap("usb_host");
#endif

    /* CarPlay pipeline: started before LVGL so the decoder's 32 KiB task stack
     * still comes out of internal RAM. The render side stays parked until the
     * CarPlay tile is tapped (carplay_video_set_display()). */
    ESP_ERROR_CHECK(carplay_video_stream_start());
    ESP_ERROR_CHECK(carplay_touch_start());
    log_heap("video");

    /* Heart rate keeps sampling in the background while CarPlay runs. */
    ESP_ERROR_CHECK(hr_client_start());
    log_heap("hr");

    /* 导航 BLE 外设：注册服务后，由 BLE host sync 回调启动广播。
     * 安卓 App 自行完成 OSM 搜索和 OSRM 路线规划，不依赖第三方地图 App。 */
    ESP_ERROR_CHECK(nav_client_init());
    log_heap("nav");

    /* Desktop: LVGL owns the panel, the video pipeline only draws once the
     * CarPlay tile is tapped. */
    ESP_ERROR_CHECK(board_display_ui_init());
    lvgl_port_lock(0);
    err = ui_shell_init(board_display_get());
    lvgl_port_unlock();
    ESP_ERROR_CHECK(err);
    log_heap("launcher");
}
