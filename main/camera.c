/*
 * UVC camera handling: waits for a UVC device (directly or behind a hub),
 * picks the MJPEG mode closest to the configured one, streams it and pushes
 * every frame into the frame pool. Reconnects automatically.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "usb/uvc_host.h"
#include "bridge.h"

static const char *TAG = "camera";

#define CAM_TASK_PRIO         10
#define UVC_DRIVER_TASK_PRIO  16
#define NOTIFY_DISCONNECTED   (1u << 0)
#define NO_FRAME_RESTART_MS   8000
#define MAX_MODE_ATTEMPTS     6

typedef struct {
    uint8_t dev_addr;
    uint8_t stream_index;
    size_t frame_info_num;
} cam_conn_t;

static QueueHandle_t s_conn_q;
static TaskHandle_t s_cam_task;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static camera_status_t s_status;
static volatile int64_t s_last_frame_us;

/* ---------------- callbacks (run in UVC driver task context) ---------------- */

static void uvc_driver_event_cb(const uvc_host_driver_event_data_t *event, void *user_ctx)
{
    if (event->type == UVC_HOST_DRIVER_EVENT_DEVICE_CONNECTED) {
        cam_conn_t c = {
            .dev_addr = event->device_connected.dev_addr,
            .stream_index = event->device_connected.uvc_stream_index,
            .frame_info_num = event->device_connected.frame_info_num,
        };
        ESP_LOGI(TAG, "UVC device at addr %d (stream %d, %u modes)",
                 c.dev_addr, c.stream_index, (unsigned)c.frame_info_num);
        xQueueSend(s_conn_q, &c, 0);
    }
}

static void stream_event_cb(const uvc_host_stream_event_data_t *event, void *user_ctx)
{
    switch (event->type) {
    case UVC_HOST_TRANSFER_ERROR:
        ESP_LOGE(TAG, "USB transfer error: %d", event->transfer_error.error);
        break;
    case UVC_HOST_DEVICE_DISCONNECTED:
        ESP_LOGW(TAG, "Camera disconnected");
        xTaskNotify(s_cam_task, NOTIFY_DISCONNECTED, eSetBits);
        break;
    case UVC_HOST_FRAME_BUFFER_OVERFLOW:
        ESP_LOGW(TAG, "Frame larger than buffer -> raise BRIDGE_CAM_FRAME_BUF_KB");
        portENTER_CRITICAL(&s_lock);
        s_status.frames_dropped++;
        portEXIT_CRITICAL(&s_lock);
        break;
    case UVC_HOST_FRAME_BUFFER_UNDERFLOW:
        portENTER_CRITICAL(&s_lock);
        s_status.frames_dropped++;
        portEXIT_CRITICAL(&s_lock);
        break;
    default:
        break;
    }
}

static bool frame_cb(const uvc_host_frame_t *frame, void *user_ctx)
{
    /* Basic sanity check: a JPEG starts with FF D8 */
    bool ok = frame->data_len > 4 && frame->data[0] == 0xFF && frame->data[1] == 0xD8;
    if (ok) {
        ok = frame_pool_publish(frame->data, frame->data_len);
    }
    s_last_frame_us = esp_timer_get_time();
    portENTER_CRITICAL(&s_lock);
    if (ok) {
        s_status.frames_total++;
    } else {
        s_status.frames_dropped++;
    }
    portEXIT_CRITICAL(&s_lock);
    return true; /* data was copied, give buffer back to the driver immediately */
}

/* ---------------- mode selection ---------------- */

static float interval_to_fps(uint32_t interval_100ns)
{
    return interval_100ns ? 10000000.0f / (float)interval_100ns : 0.0f;
}

/* Choose the supported frame rate closest to the configured one. */
static float pick_fps(const uvc_host_frame_info_t *fi)
{
    const float want = (float)CONFIG_BRIDGE_CAM_FPS;
    const float def = interval_to_fps(fi->default_interval);
    if (want <= 0) {
        return def;
    }
    if (fi->interval_type == 0) { /* continuous range */
        float fmax = interval_to_fps(fi->interval_min);
        float fmin = interval_to_fps(fi->interval_max);
        if (want > fmax) {
            return fmax;
        }
        if (want < fmin) {
            return fmin;
        }
        return want;
    }
    float best = def;
    float best_diff = fabsf(def - want);
    int n = fi->interval_type < CONFIG_UVC_INTERVAL_ARRAY_SIZE ? fi->interval_type : CONFIG_UVC_INTERVAL_ARRAY_SIZE;
    for (int i = 0; i < n; i++) {
        float f = interval_to_fps(fi->interval[i]);
        if (f > 0 && fabsf(f - want) < best_diff) {
            best = f;
            best_diff = fabsf(f - want);
        }
    }
    return best;
}

/* Lower score = better. Preferred resolution first, then the largest mode
 * below it, then larger modes (smallest first). */
static int64_t mode_score(const uvc_host_frame_info_t *fi)
{
    const int64_t want = (int64_t)CONFIG_BRIDGE_CAM_WIDTH * CONFIG_BRIDGE_CAM_HEIGHT;
    const int64_t area = (int64_t)fi->h_res * fi->v_res;
    if (fi->h_res == CONFIG_BRIDGE_CAM_WIDTH && fi->v_res == CONFIG_BRIDGE_CAM_HEIGHT) {
        return 0;
    }
    if (area <= want) {
        return 1 + (want - area);
    }
    return 1 + want + area;
}

static int cmp_mode(const void *a, const void *b)
{
    int64_t sa = mode_score((const uvc_host_frame_info_t *)a);
    int64_t sb = mode_score((const uvc_host_frame_info_t *)b);
    return (sa > sb) - (sa < sb);
}

static uvc_host_stream_hdl_t open_best_mode(const cam_conn_t *c)
{
    size_t n = c->frame_info_num ? c->frame_info_num : 1;
    uvc_host_frame_info_t *list = calloc(n, sizeof(*list));
    if (!list) {
        return NULL;
    }
    if (uvc_host_get_frame_list(c->dev_addr, c->stream_index, (uvc_host_frame_info_t (*)[])list, &n) != ESP_OK) {
        ESP_LOGE(TAG, "Could not read frame list");
        free(list);
        return NULL;
    }

    /* keep MJPEG modes only */
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        if (list[i].format == UVC_VS_FORMAT_MJPEG) {
            ESP_LOGI(TAG, "  MJPEG %ux%u (default %.1f fps)", list[i].h_res, list[i].v_res,
                     interval_to_fps(list[i].default_interval));
            list[m++] = list[i];
        }
    }
    if (m == 0) {
        ESP_LOGE(TAG, "Camera offers no MJPEG mode - not supported");
        free(list);
        return NULL;
    }
    qsort(list, m, sizeof(*list), cmp_mode);

    uvc_host_stream_hdl_t hdl = NULL;
    for (size_t i = 0; i < m && i < MAX_MODE_ATTEMPTS && !hdl; i++) {
        float fps = pick_fps(&list[i]);
        uvc_host_stream_config_t cfg = {
            .event_cb = stream_event_cb,
            .frame_cb = frame_cb,
            .user_ctx = NULL,
            .usb = {
                .dev_addr = c->dev_addr,
                .vid = UVC_HOST_ANY_VID,
                .pid = UVC_HOST_ANY_PID,
                .uvc_stream_index = c->stream_index,
            },
            .vs_format = {
                .h_res = list[i].h_res,
                .v_res = list[i].v_res,
                .fps = fps,
                .format = UVC_VS_FORMAT_MJPEG,
            },
            .advanced = {
                .number_of_frame_buffers = 3,
                .frame_size = (size_t)CONFIG_BRIDGE_CAM_FRAME_BUF_KB * 1024,
                .frame_heap_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                .number_of_urbs = 4,
                .urb_size = 10 * 1024,
            },
        };
        ESP_LOGI(TAG, "Trying MJPEG %ux%u @ %.1f fps", cfg.vs_format.h_res, cfg.vs_format.v_res, fps);
        esp_err_t err = uvc_host_stream_open(&cfg, pdMS_TO_TICKS(5000), &hdl);
        if (err != ESP_OK && fps != 0) {
            cfg.vs_format.fps = 0; /* let the camera pick its default rate */
            err = uvc_host_stream_open(&cfg, pdMS_TO_TICKS(5000), &hdl);
        }
        if (err == ESP_OK) {
            portENTER_CRITICAL(&s_lock);
            s_status.width = cfg.vs_format.h_res;
            s_status.height = cfg.vs_format.v_res;
            s_status.fps_requested = cfg.vs_format.fps;
            portEXIT_CRITICAL(&s_lock);
        } else {
            ESP_LOGW(TAG, "  failed: %s", esp_err_to_name(err));
            hdl = NULL;
        }
    }
    free(list);
    return hdl;
}

/* ---------------- main camera task ---------------- */

static void camera_task(void *arg)
{
    while (true) {
        cam_conn_t c;
        xQueueReceive(s_conn_q, &c, portMAX_DELAY);
        xTaskNotifyStateClear(NULL);
        ulTaskNotifyValueClear(NULL, UINT32_MAX);

        uvc_host_stream_hdl_t hdl = open_best_mode(&c);
        if (!hdl) {
            continue;
        }
        portENTER_CRITICAL(&s_lock);
        s_status.connected = true;
        portEXIT_CRITICAL(&s_lock);

        if (uvc_host_stream_start(hdl) != ESP_OK) {
            ESP_LOGE(TAG, "stream start failed");
            uvc_host_stream_close(hdl);
            portENTER_CRITICAL(&s_lock);
            s_status.connected = false;
            portEXIT_CRITICAL(&s_lock);
            continue;
        }
        s_last_frame_us = esp_timer_get_time();
        portENTER_CRITICAL(&s_lock);
        s_status.streaming = true;
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGI(TAG, "Streaming %ux%u", s_status.width, s_status.height);

        uint32_t last_count = s_status.frames_total;
        int64_t last_t = esp_timer_get_time();
        while (true) {
            uint32_t bits = 0;
            if (xTaskNotifyWait(0, UINT32_MAX, &bits, pdMS_TO_TICKS(1000)) == pdTRUE &&
                    (bits & NOTIFY_DISCONNECTED)) {
                break;
            }
            /* fps statistics */
            int64_t now = esp_timer_get_time();
            portENTER_CRITICAL(&s_lock);
            uint32_t cnt = s_status.frames_total;
            s_status.fps_measured = (cnt - last_count) * 1e6f / (float)(now - last_t);
            portEXIT_CRITICAL(&s_lock);
            last_count = cnt;
            last_t = now;

            /* watchdog: restart the stream if frames stop arriving */
            if (now - s_last_frame_us > NO_FRAME_RESTART_MS * 1000LL) {
                ESP_LOGW(TAG, "No frames for %d ms, restarting stream", NO_FRAME_RESTART_MS);
                uvc_host_stream_stop(hdl);
                vTaskDelay(pdMS_TO_TICKS(200));
                uvc_host_stream_start(hdl);
                s_last_frame_us = esp_timer_get_time();
            }
        }

        uvc_host_stream_close(hdl);
        portENTER_CRITICAL(&s_lock);
        s_status.connected = false;
        s_status.streaming = false;
        s_status.fps_measured = 0;
        portEXIT_CRITICAL(&s_lock);
        ESP_LOGI(TAG, "Stream closed, waiting for camera");
    }
}

esp_err_t camera_start(void)
{
    s_conn_q = xQueueCreate(4, sizeof(cam_conn_t));
    if (!s_conn_q) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(camera_task, "camera", 6144, NULL, CAM_TASK_PRIO, &s_cam_task, 1) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    const uvc_host_driver_config_t drv_cfg = {
        .driver_task_stack_size = 6 * 1024,
        .driver_task_priority = UVC_DRIVER_TASK_PRIO,
        .xCoreID = 0,
        .create_background_task = true,
        .event_cb = uvc_driver_event_cb,
        .user_ctx = NULL,
    };
    esp_err_t err = uvc_host_install(&drv_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uvc_host_install: %s", esp_err_to_name(err));
    }
    return err;
}

void camera_get_status(camera_status_t *st)
{
    portENTER_CRITICAL(&s_lock);
    *st = s_status;
    portEXIT_CRITICAL(&s_lock);
}
