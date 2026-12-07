/*
 * Status LED (WS2812 / addressable RGB, e.g. the one on ESP32-S3 DevKitC).
 *
 *   Color   = USB devices        Pattern = network
 *   red     = none               steady          = Wi-Fi connected
 *   blue    = camera only        slow blink      = connecting to Wi-Fi
 *   yellow  = serial only        steady + short off-blink every 2 s = own AP mode
 *   green   = camera + serial
 *
 *   short white flash = serial data passing through the bridge
 *   white at boot     = starting up
 */
#include "sdkconfig.h"
#include "bridge.h"

#ifdef CONFIG_BRIDGE_LED_ENABLE

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "led_strip.h"

static const char *TAG = "led";

#define TICK_MS        20
#define FLASH_MS       40

static led_strip_handle_t s_strip;

static void set_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    const uint32_t k = CONFIG_BRIDGE_LED_BRIGHTNESS;
    led_strip_set_pixel(s_strip, 0, r * k / 255, g * k / 255, b * k / 255);
    led_strip_refresh(s_strip);
}

static void led_task(void *arg)
{
    uint32_t t_ms = 0;
    uint32_t last_bytes = 0;
    int flash_left = 0;
    uint32_t last_rgb = 0xFFFFFFFF;

    while (true) {
        camera_status_t cam;
        serial_status_t ser;
        camera_get_status(&cam);
        serial_get_status(&ser);

        /* base color: which USB devices are present */
        uint8_t r, g, b;
        if (cam.connected && ser.connected) {
            r = 0;   g = 255; b = 0;     /* green */
        } else if (cam.connected) {
            r = 0;   g = 0;   b = 255;   /* blue */
        } else if (ser.connected) {
            r = 255; g = 160; b = 0;     /* yellow */
        } else {
            r = 255; g = 0;   b = 0;     /* red */
        }

        /* pattern: network state */
        bool on = true;
        if (wifi_is_ap_mode()) {
            on = (t_ms % 2000) >= 150;            /* brief off-blink every 2 s */
        } else if (!wifi_is_connected()) {
            on = (t_ms % 1000) < 500;             /* 1 Hz blink */
        }

        /* serial activity: short white flash */
        uint32_t bytes = ser.bytes_to_tcp + ser.bytes_to_usb;
        if (bytes != last_bytes) {
            last_bytes = bytes;
            if (flash_left == 0) {
                flash_left = FLASH_MS / TICK_MS;
            }
        }
        if (flash_left > 0) {
            flash_left--;
            r = g = b = 255;
            on = true;
        }

        uint32_t rgb = on ? ((uint32_t)r << 16 | (uint32_t)g << 8 | b) : 0;
        if (rgb != last_rgb) {           /* only talk to the LED on change */
            last_rgb = rgb;
            set_rgb(rgb >> 16, (rgb >> 8) & 0xFF, rgb & 0xFF);
        }

        vTaskDelay(pdMS_TO_TICKS(TICK_MS));
        t_ms += TICK_MS;
    }
}

esp_err_t status_led_start(void)
{
    const led_strip_config_t strip_cfg = {
        .strip_gpio_num = CONFIG_BRIDGE_LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
        .flags.invert_out = false,
    };
    const led_strip_rmt_config_t rmt_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
        .flags.with_dma = false,
    };
    esp_err_t err = led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_strip);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "LED init on GPIO%d failed: %s", CONFIG_BRIDGE_LED_GPIO, esp_err_to_name(err));
        return ESP_OK; /* LED is optional, never block the bridge */
    }
    set_rgb(255, 255, 255); /* white while booting */
    ESP_LOGI(TAG, "Status LED on GPIO%d", CONFIG_BRIDGE_LED_GPIO);
    xTaskCreate(led_task, "led", 3072, NULL, 2, NULL);
    return ESP_OK;
}

#else

esp_err_t status_led_start(void)
{
    return ESP_OK;
}

#endif
