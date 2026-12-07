#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "mdns.h"
#include "bridge.h"

static const char *TAG = "wifi";
static esp_netif_t *s_netif;
static volatile bool s_connected;
static volatile bool s_ap_mode;

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_connected = false;
        const wifi_event_sta_disconnected_t *d = (const wifi_event_sta_disconnected_t *)data;
        const char *hint = "";
        switch (d->reason) {
        case WIFI_REASON_NO_AP_FOUND:
            hint = " (SSID not found - wrong name, or 5 GHz only? ESP32 is 2.4 GHz only)";
            break;
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
            hint = " (AP found but security mode not compatible)";
            break;
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_MIC_FAILURE:
            hint = " (authentication failed - wrong password?)";
            break;
        case WIFI_REASON_ASSOC_FAIL:
        case WIFI_REASON_CONNECTION_FAIL:
            hint = " (association failed)";
            break;
        default:
            break;
        }
        ESP_LOGW(TAG, "Disconnected, reason %d%s, RSSI %d - reconnecting...", d->reason, hint, d->rssi);
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = (const ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "Got IP " IPSTR, IP2STR(&e->ip_info.ip));
        s_connected = true;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "Station joined AP");
    }
}

static void start_mdns(void)
{
    if (mdns_init() != ESP_OK) {
        ESP_LOGW(TAG, "mDNS init failed");
        return;
    }
    mdns_hostname_set(CONFIG_BRIDGE_HOSTNAME);
    mdns_instance_name_set("USB Cam + Serial Bridge");
    mdns_service_add(NULL, "_http", "_tcp", CONFIG_BRIDGE_HTTP_PORT, NULL, 0);
    mdns_service_add(NULL, BRIDGE_TELNET ? "_telnet" : "_serial", "_tcp",
                     CONFIG_BRIDGE_SERIAL_TCP_PORT, NULL, 0);
}

esp_err_t wifi_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    const bool sta = strlen(CONFIG_BRIDGE_WIFI_SSID) > 0;
    s_netif = sta ? esp_netif_create_default_wifi_sta() : esp_netif_create_default_wifi_ap();
    esp_netif_set_hostname(s_netif, CONFIG_BRIDGE_HOSTNAME);

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL));

    wifi_config_t cfg = {0};
    if (sta) {
        strlcpy((char *)cfg.sta.ssid, CONFIG_BRIDGE_WIFI_SSID, sizeof(cfg.sta.ssid));
        strlcpy((char *)cfg.sta.password, CONFIG_BRIDGE_WIFI_PASSWORD, sizeof(cfg.sta.password));
        cfg.sta.threshold.authmode = strlen(CONFIG_BRIDGE_WIFI_PASSWORD) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        cfg.sta.pmf_cfg.capable = true;
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
        ESP_LOGI(TAG, "Connecting to \"%s\"", CONFIG_BRIDGE_WIFI_SSID);
    } else {
        strlcpy((char *)cfg.ap.ssid, CONFIG_BRIDGE_HOSTNAME, sizeof(cfg.ap.ssid));
        cfg.ap.ssid_len = strlen(CONFIG_BRIDGE_HOSTNAME);
        strlcpy((char *)cfg.ap.password, CONFIG_BRIDGE_AP_PASSWORD, sizeof(cfg.ap.password));
        cfg.ap.authmode = strlen(CONFIG_BRIDGE_AP_PASSWORD) >= 8 ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        cfg.ap.max_connection = 4;
        cfg.ap.channel = 6;
        s_ap_mode = true;
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &cfg));
        ESP_LOGW(TAG, "No SSID configured - started AP \"%s\" (http://192.168.4.1)", CONFIG_BRIDGE_HOSTNAME);
    }
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE); /* power save kills streaming throughput */
    start_mdns();
    return ESP_OK;
}

void wifi_get_ip_str(char *buf, size_t len)
{
    esp_netif_ip_info_t ip = {0};
    if (s_netif) {
        esp_netif_get_ip_info(s_netif, &ip);
    }
    snprintf(buf, len, IPSTR, IP2STR(&ip.ip));
}

bool wifi_is_connected(void)
{
    return s_connected;
}

bool wifi_is_ap_mode(void)
{
    return s_ap_mode;
}
