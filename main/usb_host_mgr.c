#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_intr_alloc.h"
#include "usb/usb_host.h"
#include "bridge.h"

static const char *TAG = "usb_host";

#define USB_LIB_TASK_PRIO 15

static void usb_lib_task(void *arg)
{
    while (true) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
        if (flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE) {
            ESP_LOGI(TAG, "All USB devices freed");
        }
    }
}

esp_err_t usb_host_mgr_start(void)
{
    const usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LOWMED,
    };
    esp_err_t err = usb_host_install(&host_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_install failed: %s", esp_err_to_name(err));
        return err;
    }

    /* Register class drivers (USB host clients) before enumeration runs. */
    err = camera_start();
    if (err != ESP_OK) {
        return err;
    }
    err = serial_bridge_start();
    if (err != ESP_OK) {
        return err;
    }

    if (xTaskCreatePinnedToCore(usb_lib_task, "usb_lib", 4096, NULL, USB_LIB_TASK_PRIO, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "USB host running (hub support %s)",
#ifdef CONFIG_USB_HOST_HUBS_SUPPORTED
             "enabled"
#else
             "DISABLED"
#endif
            );
    return ESP_OK;
}
