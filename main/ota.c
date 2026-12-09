/*
 * Over-the-air firmware update.
 *
 * The HTTP server hands the socket over after parsing the request head; the
 * firmware image is streamed straight into the inactive OTA partition.
 * With app rollback enabled, a new image must prove itself (Wi-Fi up, still
 * running after a few seconds) or the bootloader reverts to the old one.
 */
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_app_format.h"
#include "esp_system.h"
#include "lwip/sockets.h"
#include "bridge.h"

static const char *TAG = "ota";

#define CHUNK 4096

esp_err_t ota_receive(int fd, size_t len, const uint8_t *pre, size_t pre_len, const char **msg)
{
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        *msg = "no OTA partition (flash the OTA partition table first)";
        return ESP_ERR_NOT_FOUND;
    }
    if (len == 0 || len > part->size) {
        *msg = "image size invalid or larger than the OTA partition";
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t *buf = malloc(CHUNK);
    if (!buf) {
        *msg = "out of memory";
        return ESP_ERR_NO_MEM;
    }

    esp_ota_handle_t h;
    esp_err_t err = esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &h);
    if (err != ESP_OK) {
        free(buf);
        *msg = "esp_ota_begin failed";
        return err;
    }
    ESP_LOGI(TAG, "Receiving %u bytes into '%s' @0x%x", (unsigned)len, part->label, (unsigned)part->address);

    size_t got = 0, next_log = len / 10;
    if (pre_len > len) {
        pre_len = len;
    }
    if (pre_len) {
        err = esp_ota_write(h, pre, pre_len);
        got = pre_len;
    }
    while (err == ESP_OK && got < len) {
        size_t want = len - got < CHUNK ? len - got : CHUNK;
        int n = recv(fd, buf, want, 0);
        if (n <= 0) {
            ESP_LOGE(TAG, "Connection lost after %u of %u bytes (errno %d)", (unsigned)got, (unsigned)len, errno);
            esp_ota_abort(h);
            free(buf);
            *msg = "upload interrupted";
            return ESP_FAIL;
        }
        err = esp_ota_write(h, buf, n);
        got += n;
        if (got >= next_log) {
            ESP_LOGI(TAG, "%u%%", (unsigned)(got * 100 / len));
            next_log += len / 10;
        }
    }
    free(buf);
    if (err != ESP_OK) {
        esp_ota_abort(h);
        *msg = "flash write failed (not a valid firmware image?)";
        return err;
    }
    err = esp_ota_end(h);
    if (err != ESP_OK) {
        *msg = err == ESP_ERR_OTA_VALIDATE_FAILED ? "image validation failed (wrong chip or corrupt file)"
                                                   : "esp_ota_end failed";
        return err;
    }
    err = esp_ota_set_boot_partition(part);
    if (err != ESP_OK) {
        *msg = "could not select the new partition";
        return err;
    }
    ESP_LOGI(TAG, "Update written, rebooting is up to the caller");
    return ESP_OK;
}

static void restart_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

void ota_restart_soon(void)
{
    xTaskCreate(restart_task, "ota_rst", 2048, NULL, 5, NULL);
}

/* Confirm a freshly updated image once it has been running properly. */
static void validate_task(void *arg)
{
    for (int i = 0; i < 60 && !(wifi_is_connected() || wifi_is_ap_mode()); i++) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    vTaskDelay(pdMS_TO_TICKS(10000));
    if (wifi_is_connected() || wifi_is_ap_mode()) {
        esp_err_t e = esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "New firmware confirmed (%s)", esp_err_to_name(e));
    } else {
        ESP_LOGW(TAG, "Wi-Fi never came up; leaving image unconfirmed - next reset rolls back");
    }
    vTaskDelete(NULL);
}

void ota_start(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    if (run && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGW(TAG, "Running a new, unconfirmed image - will confirm when healthy");
        xTaskCreate(validate_task, "ota_val", 3072, NULL, 3, NULL);
    }
    ESP_LOGI(TAG, "Running from '%s', version %s", run ? run->label : "?", esp_app_get_description()->version);
}
