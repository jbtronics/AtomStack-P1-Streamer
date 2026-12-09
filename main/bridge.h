#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "sdkconfig.h"

/* bool Kconfig options are undefined when "n": normalize to 0/1 */
#ifdef CONFIG_BRIDGE_SERIAL_TELNET
#define BRIDGE_TELNET 1
#else
#define BRIDGE_TELNET 0
#endif
#ifdef CONFIG_BRIDGE_SERIAL_DTR
#define BRIDGE_DTR true
#else
#define BRIDGE_DTR false
#endif
#ifdef CONFIG_BRIDGE_SERIAL_RTS
#define BRIDGE_RTS true
#else
#define BRIDGE_RTS false
#endif

/* ---------- wifi.c ---------- */
esp_err_t wifi_start(void);
void wifi_get_ip_str(char *buf, size_t len);
bool wifi_is_connected(void);   /* station mode: has an IP */
bool wifi_is_ap_mode(void);     /* no SSID configured, running own AP */

/* ---------- status_led.c ---------- */
esp_err_t status_led_start(void);

/* ---------- usb_host_mgr.c ---------- */
esp_err_t usb_host_mgr_start(void);

/* ---------- frame_pool.c : latest-JPEG broadcast buffer ---------- */
typedef struct frame_buf {
    uint8_t *data;
    size_t len;
    size_t cap;
    uint32_t seq;
    int refs;
} frame_buf_t;

esp_err_t frame_pool_init(int num_buffers, size_t buf_size);
/* Copies a frame into a free buffer and publishes it. Never blocks for long. */
bool frame_pool_publish(const uint8_t *data, size_t len);
/* Waits until a frame newer than last_seq exists. Returns NULL on timeout.
 * Caller must frame_pool_release() the result. */
frame_buf_t *frame_pool_acquire(uint32_t last_seq, int timeout_ms);
void frame_pool_release(frame_buf_t *fb);

/* ---------- camera.c ---------- */
typedef struct {
    bool connected;
    bool streaming;
    unsigned width;
    unsigned height;
    float fps_requested;
    float fps_measured;
    uint32_t frames_total;
    uint32_t frames_dropped;
} camera_status_t;

esp_err_t camera_start(void);
void camera_get_status(camera_status_t *st);

/* ---------- http_server.c ---------- */
esp_err_t http_server_start(void);

/* ---------- serial_bridge.c ---------- */
typedef struct {
    bool connected;
    uint16_t vid;
    uint16_t pid;
    uint8_t dev_addr;
    int tcp_clients;
    uint32_t bytes_to_tcp;
    uint32_t bytes_to_usb;
    uint32_t bytes_dropped;
} serial_status_t;

esp_err_t serial_bridge_start(void);
void serial_get_status(serial_status_t *st);

/* ---------- ota.c ---------- */
void ota_start(void);
esp_err_t ota_receive(int fd, size_t len, const uint8_t *pre, size_t pre_len, const char **msg);
void ota_restart_soon(void);
