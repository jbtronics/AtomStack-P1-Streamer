/*
 * Minimal threaded HTTP server (one task per connection), so that long
 * running MJPEG streams never block other requests.
 *
 *   GET /          small viewer page
 *   GET /stream    multipart/x-mixed-replace MJPEG stream
 *   GET /snapshot  single JPEG
 *   GET /status    JSON status
 *   GET/POST /update  firmware upload (OTA), HTTP Basic auth
 */
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "mbedtls/base64.h"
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
    "<div><a href='/snapshot'>snapshot</a> &middot; <a href='/stream'>raw stream</a> &middot; <a href='/update'>firmware update</a> &middot; "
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
    char body[720];
    int n = snprintf(body, sizeof(body),
                     "{\"ip\":\"%s\",\"version\":\"%s\",\"uptime_s\":%lld,\"http_clients\":%d,"
                     "\"camera\":{\"connected\":%s,\"streaming\":%s,\"width\":%u,\"height\":%u,"
                     "\"fps_requested\":%.1f,\"fps\":%.1f,\"frames\":%lu,\"dropped\":%lu},"
                     "\"serial\":{\"connected\":%s,\"vid\":\"%04X\",\"pid\":\"%04X\",\"usb_addr\":%u,"
                     "\"tcp_port\":%d,\"tcp_clients\":%d,\"baud\":%d,"
                     "\"bytes_to_tcp\":%lu,\"bytes_to_usb\":%lu,\"bytes_dropped\":%lu}}",
                     ip, esp_app_get_description()->version, esp_timer_get_time() / 1000000LL, s_active,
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

typedef struct {
    char buf[1536];
    size_t got;
    int body_off;   /* offset of first body byte in buf, -1 if head incomplete */
    bool post;
    char path[96];
} req_t;

static bool read_request(int fd, req_t *r)
{
    r->got = 0;
    r->body_off = -1;
    while (r->got < sizeof(r->buf) - 1) {
        int n = recv(fd, r->buf + r->got, sizeof(r->buf) - 1 - r->got, 0);
        if (n <= 0) {
            return false;
        }
        r->got += n;
        r->buf[r->got] = 0;
        char *e = strstr(r->buf, "\r\n\r\n");
        if (e) {
            r->body_off = (e - r->buf) + 4;
            break;
        }
        if (strstr(r->buf, "\n\n")) {
            break;
        }
    }
    r->post = strncmp(r->buf, "POST ", 5) == 0;
    if (!r->post && strncmp(r->buf, "GET ", 4) != 0 && strncmp(r->buf, "HEAD ", 5) != 0) {
        return false;
    }
    const char *p = strchr(r->buf, ' ') + 1;
    size_t k = strcspn(p, " ?\r\n");
    if (k >= sizeof(r->path)) {
        return false;
    }
    memcpy(r->path, p, k);
    r->path[k] = 0;
    return true;
}

/* Returns the value of a request header (pointer into buf) or NULL. */
static const char *header_value(const req_t *r, const char *name)
{
    char key[40];
    snprintf(key, sizeof(key), "\r\n%s:", name);
    const char *h = strcasestr(r->buf, key);
    if (!h) {
        return NULL;
    }
    h += strlen(key);
    while (*h == ' ') {
        h++;
    }
    return h;
}

static bool authorized(const req_t *r)
{
    const char *pw = CONFIG_BRIDGE_OTA_PASSWORD;
    if (pw[0] == 0) {
        return true;
    }
    char cred[96], enc[160];
    size_t olen = 0;
    snprintf(cred, sizeof(cred), "admin:%s", pw);
    if (mbedtls_base64_encode((unsigned char *)enc, sizeof(enc) - 1, &olen,
                              (const unsigned char *)cred, strlen(cred)) != 0) {
        return false;
    }
    enc[olen] = 0;
    const char *h = header_value(r, "Authorization");
    if (!h || strncasecmp(h, "Basic ", 6) != 0) {
        return false;
    }
    h += 6;
    size_t hl = strcspn(h, "\r\n ");
    unsigned diff = (hl != olen);
    for (size_t i = 0; i < olen; i++) {
        diff |= (unsigned char)enc[i] ^ (unsigned char)(i < hl ? h[i] : 0);
    }
    return diff == 0;
}

static void send_unauthorized(int fd)
{
    static const char msg[] = "authentication required\n";
    char hdr[256];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 401 Unauthorized\r\nWWW-Authenticate: Basic realm=\"usbbridge\"\r\n"
                     "Content-Type: text/plain\r\nContent-Length: %u\r\nConnection: close\r\n\r\n",
                     (unsigned)(sizeof(msg) - 1));
    if (send_all(fd, hdr, n) == 0) {
        send_all(fd, msg, sizeof(msg) - 1);
    }
}

static const char UPDATE_HTML[] =
    "<!DOCTYPE html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'><title>Firmware update</title>"
    "<style>body{background:#111;color:#ddd;font:15px system-ui,sans-serif;max-width:480px;margin:2em auto;padding:0 1em}"
    "progress{width:100%%}button{padding:6px 14px}a{color:#8cf}</style></head><body>"
    "<h2>Firmware update</h2><p>Running version: <b>%s</b> (partition %s)</p>"
    "<p>Select the <code>usb_cam_serial_bridge.bin</code> built by <code>idf.py build</code>.</p>"
    "<input type='file' id='f' accept='.bin'> <button id='b'>Upload</button>"
    "<p><progress id='p' value='0' max='100'></progress></p><p id='m'></p>"
    "<p><a href='/'>back</a></p><script>"
    "const m=document.getElementById('m');"
    "document.getElementById('b').onclick=()=>{const f=document.getElementById('f').files[0];"
    "if(!f){m.textContent='choose a file first';return}"
    "const x=new XMLHttpRequest();x.open('POST','/update');"
    "x.upload.onprogress=e=>{if(e.lengthComputable)document.getElementById('p').value=e.loaded*100/e.total};"
    "x.onload=()=>{m.textContent=x.responseText;if(x.status==200)setTimeout(()=>location.href='/',12000)};"
    "x.onerror=()=>{m.textContent='upload failed (connection lost)'};"
    "m.textContent='uploading...';x.send(f)}"
    "</script></body></html>";

static void handle_update_page(int fd)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    char *page = malloc(sizeof(UPDATE_HTML) + 64);
    if (!page) {
        return;
    }
    int n = snprintf(page, sizeof(UPDATE_HTML) + 64, UPDATE_HTML,
                     esp_app_get_description()->version, run ? run->label : "?");
    send_simple(fd, "200 OK", "text/html; charset=utf-8", page, n);
    free(page);
}

static void handle_update_post(int fd, const req_t *r)
{
    static const char busy[] = "A serial client is connected (job running?). Disconnect it first, "
                               "or add ?force=1 to override.\n";
    const char *cl = header_value(r, "Content-Length");
    if (!cl || r->body_off < 0) {
        static const char msg[] = "Content-Length required\n";
        send_simple(fd, "411 Length Required", "text/plain", msg, sizeof(msg) - 1);
        return;
    }
    size_t len = strtoul(cl, NULL, 10);

    serial_status_t ss;
    serial_get_status(&ss);
    if (ss.tcp_clients > 0 && !strstr(r->buf, "force=1")) {
        send_simple(fd, "409 Conflict", "text/plain", busy, sizeof(busy) - 1);
        return;
    }
    size_t pre = r->got - r->body_off;
    const char *err = "";
    esp_err_t e = ota_receive(fd, len, (const uint8_t *)r->buf + r->body_off, pre, &err);
    if (e != ESP_OK) {
        char msg[128];
        int n = snprintf(msg, sizeof(msg), "Update failed: %s\n", err);
        send_simple(fd, "400 Bad Request", "text/plain", msg, n);
        return;
    }
    static const char ok[] = "Update successful. Rebooting - this page reloads in a few seconds.\n";
    send_simple(fd, "200 OK", "text/plain", ok, sizeof(ok) - 1);
    ota_restart_soon();
}

static void client_task(void *arg)
{
    int fd = (int)(intptr_t)arg;
    req_t *r = malloc(sizeof(*r));
    const char *path = (r && read_request(fd, r)) ? r->path : NULL;

    if (!path) {
        static const char msg[] = "bad request\n";
        send_simple(fd, "400 Bad Request", "text/plain", msg, sizeof(msg) - 1);
    } else if (strcmp(path, "/update") == 0) {
        if (!authorized(r)) {
            send_unauthorized(fd);
        } else if (r->post) {
            handle_update_post(fd, r);
        } else {
            handle_update_page(fd);
        }
    } else if (r->post) {
        static const char msg[] = "method not allowed\n";
        send_simple(fd, "405 Method Not Allowed", "text/plain", msg, sizeof(msg) - 1);
    } else if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        handle_index(fd);
    } else if (strcmp(path, "/stream") == 0 || strcmp(path, "/mjpeg") == 0) {
        free(r);
        r = NULL;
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

    free(r);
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
        if (xTaskCreate(client_task, "http_cli", 5120, (void *)(intptr_t)fd, HTTP_TASK_PRIO, NULL) != pdPASS) {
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
