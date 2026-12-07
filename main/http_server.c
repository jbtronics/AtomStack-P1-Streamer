/*
 * Minimal threaded HTTP server (one task per connection), so that long
 * running MJPEG streams never block other requests.
 *
 *   GET /          small viewer page
 *   GET /stream    multipart/x-mixed-replace MJPEG stream
 *   GET /snapshot  single JPEG
 *   GET /status    JSON status
 */
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "bridge.h"

static const char *TAG = "http";

#define HTTP_TASK_PRIO   5
#define BOUNDARY         "frame-boundary-7b3f"
#define MAX_CLIENTS      CONFIG_BRIDGE_HTTP_MAX_CLIENTS

static volatile int s_active;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static const char INDEX_HTML[] =
    "<!DOCTYPE html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>" CONFIG_BRIDGE_HOSTNAME "</title><style>"
    "body{margin:0;background:#111;color:#ddd;font:14px system-ui,sans-serif;text-align:center}"
    "img{max-width:100%%;height:auto;background:#000;margin-top:8px}"
    "pre{display:inline-block;text-align:left;background:#1b1b1b;padding:8px 12px;border-radius:6px}"
    "a{color:#8cf}</style></head><body>"
    "<img id='v' src='/stream' alt='no camera'>"
    "<div><a href='/snapshot'>snapshot</a> &middot; <a href='/stream'>raw stream</a> &middot; "
    "serial: <code>" CONFIG_BRIDGE_HOSTNAME ".local:%d</code></div>"
    "<pre id='s'></pre><script>"
    "async function u(){try{const r=await fetch('/status');document.getElementById('s').textContent="
    "JSON.stringify(await r.json(),null,1)}catch(e){}}setInterval(u,2000);u();"
    "document.getElementById('v').onerror=function(){setTimeout(()=>{this.src='/stream?'+Date.now()},2000)};"
    "</script></body></html>";

static int send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = buf;
    while (len) {
        int n = send(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        p += n;
        len -= n;
    }
    return 0;
}

static int send_str(int fd, const char *s)
{
    return send_all(fd, s, strlen(s));
}

static void send_simple(int fd, const char *status, const char *ctype, const char *body, size_t len)
{
    char hdr[256];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %u\r\n"
                     "Cache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
                     status, ctype, (unsigned)len);
    if (send_all(fd, hdr, n) == 0 && len) {
        send_all(fd, body, len);
    }
}

/* Returns true if the peer has closed the connection. */
static bool peer_closed(int fd)
{
    uint8_t b;
    int n = recv(fd, &b, 1, MSG_DONTWAIT | MSG_PEEK);
    return n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK);
}

static void handle_stream(int fd)
{
    if (send_str(fd, "HTTP/1.1 200 OK\r\n"
                 "Content-Type: multipart/x-mixed-replace; boundary=" BOUNDARY "\r\n"
                 "Cache-Control: no-store, no-cache, must-revalidate\r\n"
                 "Pragma: no-cache\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n") < 0) {
        return;
    }
    uint32_t seq = 0;
    while (true) {
        frame_buf_t *fb = frame_pool_acquire(seq, 2000);
        if (!fb) {
            if (peer_closed(fd)) {
                break;
            }
            continue; /* camera absent/stalled: keep connection, wait */
        }
        seq = fb->seq;
        char hdr[128];
        int n = snprintf(hdr, sizeof(hdr),
                         "--" BOUNDARY "\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                         (unsigned)fb->len);
        int r = send_all(fd, hdr, n);
        if (r == 0) {
            r = send_all(fd, fb->data, fb->len);
        }
        frame_pool_release(fb);
        if (r == 0) {
            r = send_str(fd, "\r\n");
        }
        if (r < 0) {
            break;
        }
    }
}

static void handle_snapshot(int fd)
{
    frame_buf_t *fb = frame_pool_acquire(0, 3000);
    if (!fb) {
        static const char msg[] = "no camera frame available\n";
        send_simple(fd, "503 Service Unavailable", "text/plain", msg, sizeof(msg) - 1);
        return;
    }
    send_simple(fd, "200 OK", "image/jpeg", (const char *)fb->data, fb->len);
    frame_pool_release(fb);
}

static void handle_status(int fd)
{
    camera_status_t c;
    serial_status_t s;
    camera_get_status(&c);
    serial_get_status(&s);
    char ip[16];
    wifi_get_ip_str(ip, sizeof(ip));
    char body[640];
    int n = snprintf(body, sizeof(body),
                     "{\"ip\":\"%s\",\"uptime_s\":%lld,\"http_clients\":%d,"
                     "\"camera\":{\"connected\":%s,\"streaming\":%s,\"width\":%u,\"height\":%u,"
                     "\"fps_requested\":%.1f,\"fps\":%.1f,\"frames\":%lu,\"dropped\":%lu},"
                     "\"serial\":{\"connected\":%s,\"vid\":\"%04X\",\"pid\":\"%04X\",\"usb_addr\":%u,"
                     "\"tcp_port\":%d,\"tcp_clients\":%d,\"baud\":%d,"
                     "\"bytes_to_tcp\":%lu,\"bytes_to_usb\":%lu,\"bytes_dropped\":%lu}}",
                     ip, esp_timer_get_time() / 1000000LL, s_active,
                     c.connected ? "true" : "false", c.streaming ? "true" : "false",
                     c.width, c.height, c.fps_requested, c.fps_measured,
                     (unsigned long)c.frames_total, (unsigned long)c.frames_dropped,
                     s.connected ? "true" : "false", s.vid, s.pid, s.dev_addr,
                     CONFIG_BRIDGE_SERIAL_TCP_PORT, s.tcp_clients, CONFIG_BRIDGE_SERIAL_BAUD,
                     (unsigned long)s.bytes_to_tcp, (unsigned long)s.bytes_to_usb,
                     (unsigned long)s.bytes_dropped);
    send_simple(fd, "200 OK", "application/json", body, n);
}

static void handle_index(int fd)
{
    char *page = malloc(sizeof(INDEX_HTML) + 16);
    if (!page) {
        return;
    }
    int n = snprintf(page, sizeof(INDEX_HTML) + 16, INDEX_HTML, CONFIG_BRIDGE_SERIAL_TCP_PORT);
    send_simple(fd, "200 OK", "text/html; charset=utf-8", page, n);
    free(page);
}

/* Reads the request head; returns the path (in buf) or NULL. */
static char *read_request_path(int fd, char *buf, size_t len)
{
    size_t got = 0;
    while (got < len - 1) {
        int n = recv(fd, buf + got, len - 1 - got, 0);
        if (n <= 0) {
            return NULL;
        }
        got += n;
        buf[got] = 0;
        if (strstr(buf, "\r\n\r\n") || strstr(buf, "\n\n")) {
            break;
        }
    }
    if (strncmp(buf, "GET ", 4) != 0 && strncmp(buf, "HEAD ", 5) != 0) {
        return NULL;
    }
    char *path = strchr(buf, ' ') + 1;
    char *end = strpbrk(path, " ?\r\n");
    if (end) {
        *end = 0;
    }
    return path;
}

static void client_task(void *arg)
{
    int fd = (int)(intptr_t)arg;
    char req[768];
    char *path = read_request_path(fd, req, sizeof(req));

    if (!path) {
        static const char msg[] = "bad request\n";
        send_simple(fd, "400 Bad Request", "text/plain", msg, sizeof(msg) - 1);
    } else if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        handle_index(fd);
    } else if (strcmp(path, "/stream") == 0 || strcmp(path, "/mjpeg") == 0) {
        /* no receive timeout needed any more; long send timeout drops dead clients */
        handle_stream(fd);
    } else if (strcmp(path, "/snapshot") == 0 || strcmp(path, "/capture") == 0 ||
               strcmp(path, "/snapshot.jpg") == 0) {
        handle_snapshot(fd);
    } else if (strcmp(path, "/status") == 0) {
        handle_status(fd);
    } else {
        static const char msg[] = "not found\n";
        send_simple(fd, "404 Not Found", "text/plain", msg, sizeof(msg) - 1);
    }

    shutdown(fd, SHUT_WR);
    close(fd);
    portENTER_CRITICAL(&s_lock);
    s_active--;
    portEXIT_CRITICAL(&s_lock);
    vTaskDelete(NULL);
}

static void server_task(void *arg)
{
    int lfd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(CONFIG_BRIDGE_HTTP_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(lfd, 4) != 0) {
        ESP_LOGE(TAG, "bind/listen failed: errno %d", errno);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "HTTP server on port %d", CONFIG_BRIDGE_HTTP_PORT);

    while (true) {
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        struct timeval rcv_to = { .tv_sec = 5 };
        struct timeval snd_to = { .tv_sec = 10 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcv_to, sizeof(rcv_to));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd_to, sizeof(snd_to));
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        bool ok = false;
        portENTER_CRITICAL(&s_lock);
        if (s_active < MAX_CLIENTS) {
            s_active++;
            ok = true;
        }
        portEXIT_CRITICAL(&s_lock);

        if (!ok) {
            static const char msg[] = "too many clients\n";
            send_simple(fd, "503 Service Unavailable", "text/plain", msg, sizeof(msg) - 1);
            close(fd);
            continue;
        }
        if (xTaskCreate(client_task, "http_cli", 4096, (void *)(intptr_t)fd, HTTP_TASK_PRIO, NULL) != pdPASS) {
            close(fd);
            portENTER_CRITICAL(&s_lock);
            s_active--;
            portEXIT_CRITICAL(&s_lock);
        }
    }
}

esp_err_t http_server_start(void)
{
    return xTaskCreate(server_task, "http_srv", 3072, NULL, HTTP_TASK_PRIO, NULL) == pdPASS
           ? ESP_OK : ESP_ERR_NO_MEM;
}
