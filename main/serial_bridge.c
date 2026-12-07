/*
 * USB serial device (CDC-ACM or CH340/CH341)  <->  TCP socket (raw or telnet) bridge.
 *
 * - A CDC-ACM or CH34x device is detected by its descriptors (works through hubs and
 *   ignores the webcam / hub), then opened (CDC-ACM by USB address, CH34x by VID/PID).
 * - Device output is broadcast to every connected TCP client.
 * - Input from any TCP client is written to the device.
 */
#include <string.h>
#include <errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include "usb/usb_host.h"
#include "usb/cdc_acm_host.h"
#include "usb/vcp_ch34x.h"
#include "bridge.h"

static const char *TAG = "serial";

#define CDC_DRIVER_TASK_PRIO  14
#define SERIAL_TASK_PRIO      9
#define RX_STREAM_BUF_SIZE    (16 * 1024)
#define USB_OUT_BUF_SIZE      512
#define USB_IN_BUF_SIZE       512
#define TCP_CHUNK             1024
#define MAX_CLIENTS           CONFIG_BRIDGE_SERIAL_MAX_CLIENTS

#define TELNET_IAC  255
#define TELNET_SB   250
#define TELNET_SE   240
#define TELNET_WILL 251
#define TELNET_DONT 254

enum {
    SER_KIND_ACM = 0,   /* class-compliant CDC-ACM */
    SER_KIND_CH34X,     /* WCH CH340 / CH341 (vendor specific) */
};

typedef struct {
    uint8_t dev_addr;
    uint8_t intf;
    uint8_t kind;   /* SER_KIND_* */
    uint16_t vid;
    uint16_t pid;
} serial_dev_t;

typedef struct {
    int fd;
    /* telnet parser state (client -> device) */
    uint8_t tstate;
    bool last_cr;
} tcp_client_t;

static QueueHandle_t s_dev_q;
static SemaphoreHandle_t s_gone_sem;
static SemaphoreHandle_t s_cdc_mtx;       /* guards s_cdc */
static SemaphoreHandle_t s_clients_mtx;   /* guards s_clients */
static StreamBufferHandle_t s_rx_sb;      /* device -> tcp */
static cdc_acm_dev_hdl_t s_cdc;
static tcp_client_t s_clients[MAX_CLIENTS];
static portMUX_TYPE s_stat_lock = portMUX_INITIALIZER_UNLOCKED;
static serial_status_t s_status;

/* ---------------- USB device detection ---------------- */

static bool is_ch34x(const usb_device_desc_t *dd)
{
    return dd->idVendor == NANJING_QINHENG_MICROE_VID &&
           (dd->idProduct == CH340_PID || dd->idProduct == CH340_PID_1 || dd->idProduct == CH341_PID);
}

/* Returns the interface number to open, or -1 if the device is not a serial
 * port we handle. *kind is set to the driver to use. */
static int find_serial_interface(const usb_device_desc_t *dd, const usb_config_desc_t *cd, uint8_t *kind)
{
    *kind = SER_KIND_ACM;
    if (CONFIG_BRIDGE_SERIAL_VID != 0 && dd->idVendor != CONFIG_BRIDGE_SERIAL_VID) {
        return -1;
    }
    if (CONFIG_BRIDGE_SERIAL_PID != 0 && dd->idProduct != CONFIG_BRIDGE_SERIAL_PID) {
        return -1;
    }
    if (dd->bDeviceClass == USB_CLASS_HUB) {
        return -1;
    }
    if (is_ch34x(dd)) {
        *kind = SER_KIND_CH34X;
        return 0;
    }
    int offset = 0;
    const usb_standard_desc_t *d = (const usb_standard_desc_t *)cd;
    while ((d = usb_parse_next_descriptor_of_type(d, cd->wTotalLength, USB_B_DESCRIPTOR_TYPE_INTERFACE, &offset)) != NULL) {
        const usb_intf_desc_t *intf = (const usb_intf_desc_t *)d;
        if (intf->bAlternateSetting == 0 &&
                intf->bInterfaceClass == USB_CLASS_COMM &&
                intf->bInterfaceSubClass == USB_CDC_SUBCLASS_ACM) {
            return intf->bInterfaceNumber;
        }
    }
    /* VID/PID explicitly configured but no standard CDC interface:
     * try interface 0 (vendor-specific CDC-like devices). */
    if (CONFIG_BRIDGE_SERIAL_VID != 0) {
        return 0;
    }
    return -1;
}

/* Called from the CDC driver task for every newly enumerated USB device. */
static void new_dev_cb(usb_device_handle_t usb_dev)
{
    const usb_device_desc_t *dd;
    const usb_config_desc_t *cd;
    usb_device_info_t info;
    if (usb_host_get_device_descriptor(usb_dev, &dd) != ESP_OK ||
            usb_host_get_active_config_descriptor(usb_dev, &cd) != ESP_OK ||
            usb_host_device_info(usb_dev, &info) != ESP_OK) {
        return;
    }
    uint8_t kind;
    int intf = find_serial_interface(dd, cd, &kind);
    if (intf < 0) {
        return;
    }
    serial_dev_t dev = {
        .dev_addr = info.dev_addr,
        .intf = (uint8_t)intf,
        .vid = dd->idVendor,
        .pid = dd->idProduct,
        .kind = kind,
    };
    ESP_LOGI(TAG, "%s device %04X:%04X at addr %d, interface %d",
             kind == SER_KIND_CH34X ? "CH34x" : "CDC-ACM",
             dev.vid, dev.pid, dev.dev_addr, dev.intf);
    xQueueSend(s_dev_q, &dev, 0);
}

/* ---------------- device -> TCP ---------------- */

static bool cdc_rx_cb(const uint8_t *data, size_t len, void *arg)
{
    size_t sent = xStreamBufferSend(s_rx_sb, data, len, 0);
    if (sent < len) {
        portENTER_CRITICAL(&s_stat_lock);
        s_status.bytes_dropped += len - sent;
        portEXIT_CRITICAL(&s_stat_lock);
    }
    return true;
}

static void cdc_event_cb(const cdc_acm_host_dev_event_data_t *event, void *arg)
{
    switch (event->type) {
    case CDC_ACM_HOST_ERROR:
        ESP_LOGE(TAG, "CDC error %d", event->data.error);
        break;
    case CDC_ACM_HOST_DEVICE_DISCONNECTED:
        ESP_LOGW(TAG, "Serial device disconnected");
        xSemaphoreGive(s_gone_sem);
        break;
    default:
        break;
    }
}

static int send_all(int fd, const uint8_t *buf, size_t len)
{
    while (len) {
        int n = send(fd, buf, len, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        buf += n;
        len -= n;
    }
    return 0;
}

static void tcp_broadcast_task(void *arg)
{
    static uint8_t buf[TCP_CHUNK];
#if BRIDGE_TELNET
    static uint8_t esc[TCP_CHUNK * 2];
#endif
    while (true) {
        size_t n = xStreamBufferReceive(s_rx_sb, buf, sizeof(buf), portMAX_DELAY);
        if (n == 0) {
            continue;
        }
        const uint8_t *out = buf;
        size_t out_len = n;
#if BRIDGE_TELNET
        out_len = 0;
        for (size_t i = 0; i < n; i++) {
            esc[out_len++] = buf[i];
            if (buf[i] == TELNET_IAC) {
                esc[out_len++] = TELNET_IAC;
            }
        }
        out = esc;
#endif
        int delivered = 0;
        xSemaphoreTake(s_clients_mtx, portMAX_DELAY);
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (s_clients[i].fd < 0) {
                continue;
            }
            if (send_all(s_clients[i].fd, out, out_len) < 0) {
                ESP_LOGW(TAG, "client %d send failed (errno %d), dropping", i, errno);
                shutdown(s_clients[i].fd, SHUT_RDWR); /* rx task closes it */
            } else {
                delivered++;
            }
        }
        xSemaphoreGive(s_clients_mtx);
        if (delivered) {
            portENTER_CRITICAL(&s_stat_lock);
            s_status.bytes_to_tcp += n;
            portEXIT_CRITICAL(&s_stat_lock);
        }
    }
}

/* ---------------- TCP -> device ---------------- */

#if BRIDGE_TELNET
/* Strips telnet commands in-place, returns new length. */
static size_t telnet_filter(tcp_client_t *c, uint8_t *buf, size_t len)
{
    enum { T_DATA, T_IAC, T_OPT, T_SB, T_SB_IAC };
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t b = buf[i];
        switch (c->tstate) {
        case T_DATA:
            if (b == TELNET_IAC) {
                c->tstate = T_IAC;
            } else if (b == 0 && c->last_cr) {
                c->last_cr = false; /* telnet "CR NUL" -> CR */
            } else {
                buf[o++] = b;
                c->last_cr = (b == '\r');
            }
            break;
        case T_IAC:
            if (b == TELNET_IAC) {
                buf[o++] = TELNET_IAC;
                c->tstate = T_DATA;
            } else if (b >= TELNET_WILL && b <= TELNET_DONT) {
                c->tstate = T_OPT;
            } else if (b == TELNET_SB) {
                c->tstate = T_SB;
            } else {
                c->tstate = T_DATA; /* 2-byte command, ignore */
            }
            break;
        case T_OPT:
            c->tstate = T_DATA;
            break;
        case T_SB:
            if (b == TELNET_IAC) {
                c->tstate = T_SB_IAC;
            }
            break;
        case T_SB_IAC:
            c->tstate = (b == TELNET_SE) ? T_DATA : T_SB;
            break;
        }
    }
    return o;
}
#endif

static void tcp_client_task(void *arg)
{
    tcp_client_t *c = (tcp_client_t *)arg;
    const int fd = c->fd;
    uint8_t buf[512];

    while (true) {
        int n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            break;
        }
#if BRIDGE_TELNET
        n = (int)telnet_filter(c, buf, (size_t)n);
        if (n == 0) {
            continue;
        }
#endif
        xSemaphoreTake(s_cdc_mtx, portMAX_DELAY);
        esp_err_t err = s_cdc ? cdc_acm_host_data_tx_blocking(s_cdc, buf, n, 1000) : ESP_ERR_INVALID_STATE;
        xSemaphoreGive(s_cdc_mtx);
        if (err == ESP_OK) {
            portENTER_CRITICAL(&s_stat_lock);
            s_status.bytes_to_usb += n;
            portEXIT_CRITICAL(&s_stat_lock);
        } else {
            portENTER_CRITICAL(&s_stat_lock);
            s_status.bytes_dropped += n;
            portEXIT_CRITICAL(&s_stat_lock);
        }
    }

    xSemaphoreTake(s_clients_mtx, portMAX_DELAY);
    c->fd = -1;
    xSemaphoreGive(s_clients_mtx);
    close(fd);
    portENTER_CRITICAL(&s_stat_lock);
    s_status.tcp_clients--;
    portEXIT_CRITICAL(&s_stat_lock);
    ESP_LOGI(TAG, "TCP client disconnected");
    vTaskDelete(NULL);
}

static void tcp_server_task(void *arg)
{
    int lfd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(CONFIG_BRIDGE_SERIAL_TCP_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(lfd, 2) != 0) {
        ESP_LOGE(TAG, "TCP bind/listen failed: errno %d", errno);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "Serial TCP server on port %d (%s)", CONFIG_BRIDGE_SERIAL_TCP_PORT,
             BRIDGE_TELNET ? "telnet" : "raw");

    while (true) {
        struct sockaddr_in raddr;
        socklen_t rlen = sizeof(raddr);
        int fd = accept(lfd, (struct sockaddr *)&raddr, &rlen);
        if (fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
        int idle = 10, intvl = 5, cnt = 3;
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
        struct timeval snd_to = { .tv_sec = 5 };
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd_to, sizeof(snd_to));

        tcp_client_t *slot = NULL;
        xSemaphoreTake(s_clients_mtx, portMAX_DELAY);
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (s_clients[i].fd < 0) {
                slot = &s_clients[i];
                memset(slot, 0, sizeof(*slot));
                slot->fd = fd;
                break;
            }
        }
        xSemaphoreGive(s_clients_mtx);

        if (!slot) {
            static const char busy[] = "ERROR: too many clients\r\n";
            send(fd, busy, sizeof(busy) - 1, 0);
            close(fd);
            continue;
        }
        char ip[16];
        inet_ntoa_r(raddr.sin_addr, ip, sizeof(ip));
        ESP_LOGI(TAG, "TCP client %s connected", ip);
        portENTER_CRITICAL(&s_stat_lock);
        s_status.tcp_clients++;
        portEXIT_CRITICAL(&s_stat_lock);
        if (xTaskCreate(tcp_client_task, "ser_cli", 3072, slot, SERIAL_TASK_PRIO, NULL) != pdPASS) {
            xSemaphoreTake(s_clients_mtx, portMAX_DELAY);
            slot->fd = -1;
            xSemaphoreGive(s_clients_mtx);
            close(fd);
            portENTER_CRITICAL(&s_stat_lock);
            s_status.tcp_clients--;
            portEXIT_CRITICAL(&s_stat_lock);
        }
    }
}

/* ---------------- device lifecycle ---------------- */

static void serial_dev_task(void *arg)
{
    while (true) {
        serial_dev_t dev;
        xQueueReceive(s_dev_q, &dev, portMAX_DELAY);
        xSemaphoreTake(s_gone_sem, 0); /* clear stale disconnect */

        const cdc_acm_host_open_config_t cfg = {
            .vid = dev.vid,
            .pid = dev.pid,
            .interface_idx = dev.intf,
            .dev_addr = dev.dev_addr,
            .connection_timeout_ms = 3000,
            .out_buffer_size = USB_OUT_BUF_SIZE,
            .in_buffer_size = USB_IN_BUF_SIZE,
            .event_cb = cdc_event_cb,
            .data_cb = cdc_rx_cb,
            .user_arg = NULL,
        };
        cdc_acm_dev_hdl_t hdl = NULL;
        esp_err_t err;
        if (dev.kind == SER_KIND_CH34X) {
            /* The CH34x driver selects by VID/PID (no USB address), so with
             * several identical CH34x chips the first one found is used. */
            const cdc_acm_host_device_config_t dcfg = {
                .connection_timeout_ms = cfg.connection_timeout_ms,
                .out_buffer_size = cfg.out_buffer_size,
                .in_buffer_size = cfg.in_buffer_size,
                .event_cb = cfg.event_cb,
                .data_cb = cfg.data_cb,
                .user_arg = cfg.user_arg,
            };
            err = ch34x_vcp_open(dev.pid, dev.intf, &dcfg, &hdl);
        } else {
            err = cdc_acm_host_open(&cfg, &hdl);
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Open failed: %s", esp_err_to_name(err));
            continue;
        }

        cdc_acm_line_coding_t lc = {
            .dwDTERate = CONFIG_BRIDGE_SERIAL_BAUD,
            .bCharFormat = 0, /* 1 stop bit */
            .bParityType = 0, /* none */
            .bDataBits = 8,
        };
        err = cdc_acm_host_line_coding_set(hdl, &lc);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Line coding not accepted (%s) - continuing", esp_err_to_name(err));
        }
        err = cdc_acm_host_set_control_line_state(hdl, BRIDGE_DTR, BRIDGE_RTS);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Set DTR/RTS failed (%s) - continuing", esp_err_to_name(err));
        }

        xSemaphoreTake(s_cdc_mtx, portMAX_DELAY);
        s_cdc = hdl;
        xSemaphoreGive(s_cdc_mtx);
        portENTER_CRITICAL(&s_stat_lock);
        s_status.connected = true;
        s_status.vid = dev.vid;
        s_status.pid = dev.pid;
        s_status.dev_addr = dev.dev_addr;
        portEXIT_CRITICAL(&s_stat_lock);
        ESP_LOGI(TAG, "Serial device ready (%d baud)", CONFIG_BRIDGE_SERIAL_BAUD);

        xSemaphoreTake(s_gone_sem, portMAX_DELAY);

        xSemaphoreTake(s_cdc_mtx, portMAX_DELAY);
        s_cdc = NULL;
        xSemaphoreGive(s_cdc_mtx);
        cdc_acm_host_close(hdl);
        portENTER_CRITICAL(&s_stat_lock);
        s_status.connected = false;
        portEXIT_CRITICAL(&s_stat_lock);
    }
}

esp_err_t serial_bridge_start(void)
{
    s_dev_q = xQueueCreate(4, sizeof(serial_dev_t));
    s_gone_sem = xSemaphoreCreateBinary();
    s_cdc_mtx = xSemaphoreCreateMutex();
    s_clients_mtx = xSemaphoreCreateMutex();
    s_rx_sb = xStreamBufferCreate(RX_STREAM_BUF_SIZE, 1);
    if (!s_dev_q || !s_gone_sem || !s_cdc_mtx || !s_clients_mtx || !s_rx_sb) {
        return ESP_ERR_NO_MEM;
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        s_clients[i].fd = -1;
    }

    const cdc_acm_host_driver_config_t drv_cfg = {
        .driver_task_stack_size = 4096,
        .driver_task_priority = CDC_DRIVER_TASK_PRIO,
        .xCoreID = 0,
        .new_dev_cb = new_dev_cb,
    };
    esp_err_t err = cdc_acm_host_install(&drv_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cdc_acm_host_install: %s", esp_err_to_name(err));
        return err;
    }

    if (xTaskCreate(serial_dev_task, "ser_dev", 4096, NULL, SERIAL_TASK_PRIO, NULL) != pdPASS ||
            xTaskCreate(tcp_broadcast_task, "ser_tx", 4096, NULL, SERIAL_TASK_PRIO, NULL) != pdPASS ||
            xTaskCreate(tcp_server_task, "ser_srv", 3072, NULL, SERIAL_TASK_PRIO - 1, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void serial_get_status(serial_status_t *st)
{
    portENTER_CRITICAL(&s_stat_lock);
    *st = s_status;
    portEXIT_CRITICAL(&s_stat_lock);
}
