/*
 * Small pool of reference-counted JPEG buffers in PSRAM.
 * The camera publishes the newest frame; any number of HTTP clients read it
 * at their own pace. Slow clients simply skip frames, they never stall USB.
 */
#include <string.h>
#include <pthread.h>
#include <sys/time.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "bridge.h"

static const char *TAG = "frame_pool";

static frame_buf_t *s_bufs;
static int s_num;
static frame_buf_t *s_latest;
static uint32_t s_seq;
static pthread_mutex_t s_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cond = PTHREAD_COND_INITIALIZER;

esp_err_t frame_pool_init(int num_buffers, size_t buf_size)
{
    s_bufs = calloc(num_buffers, sizeof(frame_buf_t));
    if (!s_bufs) {
        return ESP_ERR_NO_MEM;
    }
    for (int i = 0; i < num_buffers; i++) {
        s_bufs[i].data = heap_caps_malloc(buf_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_bufs[i].data) {
            ESP_LOGE(TAG, "No PSRAM for frame buffer %d (%u bytes)", i, (unsigned)buf_size);
            return ESP_ERR_NO_MEM;
        }
        s_bufs[i].cap = buf_size;
    }
    s_num = num_buffers;
    ESP_LOGI(TAG, "%d frame buffers x %u KiB in PSRAM", num_buffers, (unsigned)(buf_size / 1024));
    return ESP_OK;
}

bool frame_pool_publish(const uint8_t *data, size_t len)
{
    frame_buf_t *fb = NULL;

    pthread_mutex_lock(&s_mtx);
    for (int i = 0; i < s_num; i++) {
        if (s_bufs[i].refs == 0 && &s_bufs[i] != s_latest) {
            fb = &s_bufs[i];
            fb->refs = 1; /* reserve while we copy */
            break;
        }
    }
    pthread_mutex_unlock(&s_mtx);

    if (!fb) {
        return false; /* all buffers busy with readers */
    }
    if (len > fb->cap) {
        pthread_mutex_lock(&s_mtx);
        fb->refs = 0;
        pthread_mutex_unlock(&s_mtx);
        ESP_LOGW(TAG, "Frame too large (%u > %u), raise BRIDGE_CAM_FRAME_BUF_KB",
                 (unsigned)len, (unsigned)fb->cap);
        return false;
    }

    memcpy(fb->data, data, len);
    fb->len = len;

    pthread_mutex_lock(&s_mtx);
    fb->refs = 0;
    fb->seq = ++s_seq;
    s_latest = fb;
    pthread_cond_broadcast(&s_cond);
    pthread_mutex_unlock(&s_mtx);
    return true;
}

frame_buf_t *frame_pool_acquire(uint32_t last_seq, int timeout_ms)
{
    struct timeval now;
    gettimeofday(&now, NULL);
    struct timespec deadline = {
        .tv_sec = now.tv_sec + timeout_ms / 1000,
        .tv_nsec = now.tv_usec * 1000L + (long)(timeout_ms % 1000) * 1000000L,
    };
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }

    frame_buf_t *fb = NULL;
    pthread_mutex_lock(&s_mtx);
    while (!s_latest || s_latest->seq == last_seq) {
        if (pthread_cond_timedwait(&s_cond, &s_mtx, &deadline) != 0) {
            break;
        }
    }
    if (s_latest && s_latest->seq != last_seq) {
        fb = s_latest;
        fb->refs++;
    }
    pthread_mutex_unlock(&s_mtx);
    return fb;
}

void frame_pool_release(frame_buf_t *fb)
{
    if (!fb) {
        return;
    }
    pthread_mutex_lock(&s_mtx);
    fb->refs--;
    pthread_mutex_unlock(&s_mtx);
}
