# ESP32-S3 USB Cam + Serial Bridge

> **Designed for the Atomstack P1 laser.** The defaults (460800 baud, CH340 serial, 1280×720 camera) match it. Other GRBL-style lasers work too, but you need to **change the baud rate** to match your controller (many use 115200). Set it in `idf.py menuconfig` → *USB Cam + Serial Bridge → Serial → Baud rate*.

ESP-IDF firmware that turns an ESP32-S3 into a USB host for:

| USB device | Exposed on the network as |
|---|---|
| UVC webcam (MJPEG) | `http://<host>/stream` (MJPEG, multipart/x-mixed-replace), `/snapshot`, viewer page at `/` |
| USB serial device (CDC-ACM or CH340/CH341) | raw TCP socket (or telnet) on port `23` |

Both devices can be connected directly or through a USB hub (multi-level hubs work too). If they are plugged in or replugged in any order, the firmware detects and reconnects them automatically.

📖 **Step-by-step guide covering wiring, setup, flashing, client examples and troubleshooting: [docs/USAGE.md](docs/USAGE.md)**

## Build

Requires **ESP-IDF ≥ 5.4** (tested with 5.5). The managed components (`usb_host_uvc`, `usb_host_cdc_acm`, `usb_host_ch34x_vcp`, `mdns`) are downloaded automatically.

```bash
idf.py set-target esp32s3
idf.py menuconfig        # "USB Cam + Serial Bridge" -> Wi-Fi SSID/password etc.
idf.py build flash monitor
```

If no SSID is set, the board starts its own access point (`usbbridge` / `usbbridge`, http://192.168.4.1).

### Important `menuconfig` / `sdkconfig.defaults` points
- **PSRAM** is required. The defaults use **Octal PSRAM** (N8R8/N16R8 modules). For Quad-PSRAM modules (e.g. N8R2), change `CONFIG_SPIRAM_MODE_OCT` to `CONFIG_SPIRAM_MODE_QUAD`.
- Hub support: `CONFIG_USB_HOST_HUBS_SUPPORTED=y` (already set).
- After you change `sdkconfig.defaults`, delete `sdkconfig` so the new defaults take effect.

## Usage

```bash
# video
open http://usbbridge.local/            # viewer + status
ffplay http://usbbridge.local/stream
curl -o shot.jpg http://usbbridge.local/snapshot
curl http://usbbridge.local/status      # JSON

# serial
nc usbbridge.local 23
socat -d pty,link=/tmp/ttyLaser,raw,echo=0 tcp:usbbridge.local:23   # virtual local serial port
```
LightBurn / OctoPrint and similar tools can use the raw TCP port directly. To use a plain `telnet` client instead, enable *Telnet mode*. It filters out telnet protocol bytes.

## Settings (menuconfig → "USB Cam + Serial Bridge")
- Camera: preferred resolution/FPS (falls back to the closest MJPEG mode that the camera supports), max. JPEG size per buffer, HTTP port, max. HTTP clients
- Serial: TCP port, baud rate (sent as CDC line coding), DTR/RTS, telnet mode, optional VID/PID filter, max. TCP clients (the device output is sent to all clients)
- Status LED: on/off, data GPIO (48 on most DevKitC boards, 38 on DevKitC v1.1), brightness

## Firmware update (OTA)
After the first USB flash, upload new builds at `http://usbbridge.local/update` (user `admin`, password set in menuconfig, default `usbbridge`), or `curl -u admin:usbbridge --data-binary @build/usb_cam_serial_bridge.bin http://usbbridge.local/update`. A new image rolls back automatically if it fails to come up. Updates are refused while a serial client is connected. Details: [docs/USAGE.md](docs/USAGE.md#9a-firmware-updates-ota).

## Status LED
The color shows the USB devices: 🔴 none · 🔵 camera · 🟡 serial · 🟢 both. The pattern shows the network: steady = Wi-Fi connected, blinking = connecting, short dark blink every 2 s = own access point. A white flash means serial traffic. See [docs/USAGE.md](docs/USAGE.md#status-led).

## Hardware notes
- Use the S3's **native USB OTG port** (GPIO19/20). On DevKitC boards, this is the port labelled "USB". Not "UART".
- **VBUS 5 V is not supplied** by most S3 dev boards on the OTG port. Power the hub with its own supply, or feed 5 V to the VBUS of the USB-A/OTG adapter. Webcams draw 150–500 mA.
- The ESP32-S3 is **USB 1.1 Full-Speed (12 Mbit/s)**. The webcam must support Full-Speed isochronous streaming. Many cheap UVC cams do, usually at ≤ 640×480 MJPEG. Some HD webcams only enumerate at High-Speed and do not stream on Full-Speed. A USB 2.0 hub runs at Full-Speed then, so bandwidth is shared between camera and serial. The serial traffic is negligible.
- Supported serial devices: **CDC-ACM** (class 0x02, e.g. native USB on STM32/RP2040/ESP32-S2/S3, Arduino Leonardo, CH343/CH9102) and **WCH CH340/CH341** (VID 1A86, PID 7522/7523/5523). CP210x and FTDI would need `usb_host_cp210x_vcp` / `usb_host_ftdi_vcp`. `idf.py monitor` logs the VID:PID of every device it detects.
- The CH34x driver selects the chip by VID/PID, not by USB address. With two identical CH340s behind a hub, it uses the first one it finds.

## Architecture
```
usb_lib task ── USB host library (enumeration, hubs)
 ├─ UVC driver  ──frame_cb──> frame_pool (N ref-counted PSRAM buffers, newest frame wins)
 │                                └──> HTTP client tasks (one per connection) /stream /snapshot
 └─ CDC driver  ──rx_cb──> stream buffer ──> broadcast task ──> all TCP clients
                <──tx_blocking── TCP client tasks
```
Slow network clients skip frames and never block USB transfers.

## License
Copyright (C) 2026 Jan Böhmer

This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version. See [LICENSE](LICENSE).

The ESP-IDF framework and the Espressif managed components it downloads are licensed separately (Apache 2.0).
