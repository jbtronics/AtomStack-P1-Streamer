/*
 * ESP32-S3 USB host bridge:
 *   - UVC webcam (MJPEG)   -> HTTP multipart stream  (http://<host>/stream)
 *   - USB CDC-ACM serial   -> raw TCP / telnet       (<host>:23)
 * Both devices may sit behind a USB hub.
 */
#include "esp_log.h"
#include "nvs_flash.h"
#include "bridge.h"

static const char *TAG = "main";

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    status_led_start(); /* white = booting */
    ota_start();
    ESP_ERROR_CHECK(frame_pool_init(CONFIG_BRIDGE_HTTP_MAX_CLIENTS + 2,
                                    (size_t)CONFIG_BRIDGE_CAM_FRAME_BUF_KB * 1024));
    ESP_ERROR_CHECK(wifi_start());

    /* Class drivers register their USB host clients right after the host
     * library is installed, before the library event task starts, so no
     * NEW_DEV event (e.g. devices present at boot) can be missed. */
    ESP_ERROR_CHECK(usb_host_mgr_start());

    ESP_ERROR_CHECK(http_server_start());
    ESP_LOGI(TAG, "Running. Stream: http://%s.local:%d/stream  Serial: %s.local:%d",
             CONFIG_BRIDGE_HOSTNAME, CONFIG_BRIDGE_HTTP_PORT,
             CONFIG_BRIDGE_HOSTNAME, CONFIG_BRIDGE_SERIAL_TCP_PORT);
}
