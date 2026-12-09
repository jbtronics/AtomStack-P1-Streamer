# User Guide

This guide takes you from a bare ESP32-S3 board to a running webcam stream and a serial port you can reach over the network.

> **Designed for the Atomstack P1 laser.** The defaults (460800 baud, CH340 serial, 1280×720 camera) match it. Other GRBL-style lasers work too, but you need to **change the baud rate** to match your controller (many use 115200). Set it in `idf.py menuconfig` → *USB Cam + Serial Bridge → Serial → Baud rate*.

- [1. What you need](#1-what-you-need)
- [2. Wiring](#2-wiring)
- [3. Install ESP-IDF](#3-install-esp-idf)
- [4. Configure the firmware](#4-configure-the-firmware)
- [5. Build and flash](#5-build-and-flash)
- [6. First start](#6-first-start)
  - [Status LED](#status-led)
- [7. Using the camera stream](#7-using-the-camera-stream)
- [8. Using the serial port](#8-using-the-serial-port)
- [9. Status endpoint reference](#9-status-endpoint-reference)
- [10. Troubleshooting](#10-troubleshooting)
- [11. Security](#11-security)

---

## 1. What you need

| Item | Notes |
|---|---|
| ESP32-S3 board **with PSRAM** | e.g. ESP32-S3-DevKitC-1 N16R8 / N8R8. Boards without PSRAM are not supported. |
| UVC webcam that delivers **MJPEG** | Must work at USB Full-Speed (12 Mbit/s). Cheap 480p/720p webcams usually do. See [Camera compatibility](#camera-compatibility). |
| USB serial device | Class-compliant CDC-ACM (STM32, RP2040, ESP32-S2/S3 native USB, CH343, CH9102, …) or WCH **CH340/CH341**. |
| USB hub (optional) | Needed only if you connect both devices at the same time. A **self-powered** hub (with its own power supply) is strongly recommended. |
| USB OTG adapter / cable | USB-C or Micro-USB (board side) to USB-A female (device side). |
| 5 V power supply | For the hub, or to feed VBUS. See below. |

## 2. Wiring

```
                 ┌──────────────────────────┐
  PC / 5 V  ───▶ │ "UART" / "COM" port      │   power + flashing + log output
                 │                          │
                 │       ESP32-S3           │
                 │                          │
                 │ "USB" port (GPIO19/20) ──┼──▶ OTG adapter ──▶ USB hub ──┬──▶ webcam
                 └──────────────────────────┘                     ▲      └──▶ serial device
                                                                  │
                                                           5 V hub power supply
```

- The ESP32-S3 acts as USB **host** only on its **native USB port** (GPIO19 = D−, GPIO20 = D+). On the DevKitC this port is labelled **"USB"**. The other port, labelled **"UART"**, is a USB-to-UART bridge for flashing and logs.
- **Most dev boards do not output 5 V on the native USB port.** Your devices need power from somewhere:
  - **Recommended:** use a self-powered hub. The hub powers the camera and the serial device.
  - **Without a hub:** feed 5 V into the VBUS line of the OTG adapter. Some boards have a solder jumper (often labelled `USB-OTG` or `IN-OUT`) that connects the 5 V pin to the USB port's VBUS. Check your board's schematic.
- Webcams draw 150–500 mA. Don't power them from the ESP's 3.3 V regulator.
- The board can stay connected to your PC through the "UART" port for logging while it runs.

## 3. Install ESP-IDF

You need ESP-IDF **5.4 or newer** (tested with v5.5.6).

### Linux / WSL2 (Ubuntu)

```bash
sudo apt update
sudo apt install -y git wget flex bison gperf python3 python3-pip python3-venv \
    cmake ninja-build ccache libffi-dev libssl-dev dfu-util libusb-1.0-0

mkdir -p ~/esp && cd ~/esp
git clone -b v5.5.6 --recursive --shallow-submodules https://github.com/espressif/esp-idf.git
cd esp-idf
./install.sh esp32s3
```

`install.sh` needs `python3-venv`. Without it, the install fails while creating the Python environment.

Load the environment in every new terminal:

```bash
. ~/esp/esp-idf/export.sh
```

To make this quicker, add an alias:

```bash
echo "alias get_idf='. ~/esp/esp-idf/export.sh'" >> ~/.bashrc
```

### Windows / macOS
Follow Espressif's guide: <https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/get-started/>

## 4. Configure the firmware

```bash
cd atomstackP1_streamer
idf.py set-target esp32s3      # only once, creates sdkconfig from sdkconfig.defaults
idf.py menuconfig
```

Open **"USB Cam + Serial Bridge"**. Move with the arrow keys, select with Enter, and save with `S`.

### Wi-Fi

| Option | Default | Description |
|---|---|---|
| Wi-Fi SSID | *(empty)* | Network to join. **If empty, the board opens its own access point.** |
| Wi-Fi password | *(empty)* | Empty = open network. |
| Hostname | `usbbridge` | DHCP hostname and mDNS name (`usbbridge.local`). Also the SSID in access point mode. |
| Fallback AP password | `usbbridge` | Password of that access point. Less than 8 characters = open AP. |

### Camera

| Option | Default | Description |
|---|---|---|
| Preferred width / height | 1280 × 720 | Uses this mode if the camera supports it. Otherwise it uses the largest smaller MJPEG mode, then larger ones. |
| Preferred FPS | 15 | Uses the closest rate the camera supports. `0` = camera default. |
| Max. JPEG frame size (KiB) | 256 | Size of each frame buffer in PSRAM. Raise it if the log says *"Frame too large"*. |
| HTTP port | 80 | |
| Max. simultaneous HTTP clients | 4 | Streams, snapshots and status requests all count. More clients use more PSRAM (one frame buffer each). |

### Serial

| Option | Default | Description |
|---|---|---|
| TCP port | 23 | |
| Max. simultaneous TCP clients | 2 | Every client receives all device output. Input from any client is sent to the device. |
| Baud rate | 460800 | Matches the Atomstack P1. **For other lasers, set your controller's baud rate** (often 115200; when the laser is connected directly to a PC, LightBurn shows the rate that works). Irrelevant for native-USB CDC devices. |
| Assert DTR / RTS | on / on | Many CDC devices only send data while DTR is set. On boards with auto-reset (Arduino-style), raising DTR **resets the board once** when the port is opened. |
| Telnet mode | off | **Off:** raw byte stream (for tools and scripts). **On:** removes telnet control sequences, for a plain `telnet` client. |
| Restrict to VID / PID | 0 / 0 | `0` = accept any supported serial device. Set these if several serial devices are connected. |

### Status LED

| Option | Default | Description |
|---|---|---|
| Show status on an addressable RGB LED | on | Uses the onboard WS2812 LED. See [Status LED](#status-led) for what the colors mean. |
| LED data GPIO | 48 | ESP32-S3-DevKitC-1 **v1.0 and most clones: 48**. DevKitC-1 **v1.1: 38**. For other boards, check the schematic. |
| Brightness | 24 | 1–255. These LEDs are very bright at full power. |

### Hardware settings in `sdkconfig.defaults`

- **PSRAM type:** the default is octal PSRAM (`N8R8`, `N16R8`). For quad PSRAM modules (`N8R2`, `N4R2`), replace `CONFIG_SPIRAM_MODE_OCT=y` with `CONFIG_SPIRAM_MODE_QUAD=y`.
- **Flash size:** the default is 4 MB. Larger flash works without changes.
- After you edit `sdkconfig.defaults`, **delete `sdkconfig`** (and run `idf.py set-target esp32s3` again) so the new defaults are applied.

## 5. Build and flash

Connect the board through its **"UART"/"COM"** port, then:

```bash
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor     # Linux: /dev/ttyUSB0 or /dev/ttyACM0
```

Exit the monitor with `Ctrl+]`. If flashing doesn't start, hold **BOOT**, tap **RESET**, release **BOOT** and try again.

### Flashing from WSL2

WSL can't see USB devices until you attach them with [usbipd-win](https://github.com/dorssel/usbipd-win). Run in an **administrator PowerShell**:

```powershell
winget install usbipd          # once
usbipd list                    # find the board's BUSID, e.g. 2-3
usbipd bind --busid 2-3        # once per device
usbipd attach --wsl --busid 2-3   # after every replug
```

Alternatively, build in WSL and flash from Windows:

```powershell
pip install esptool
cd \\wsl$\Ubuntu\home\<user>\atomstackP1_streamer\build
esptool --chip esp32s3 -p COM5 write_flash "@flash_args"
```

## 6. First start

In `idf.py monitor`, a normal start looks like this (abbreviated):

```
I led: Status LED on GPIO48
I frame_pool: 6 frame buffers x 256 KiB in PSRAM
I wifi: Connecting to "MyNetwork"
I usb_host: USB host running (hub support enabled)
I http: HTTP server on port 80
I serial: Serial TCP server on port 23 (raw)
I main: Running. Stream: http://usbbridge.local:80/stream  Serial: usbbridge.local:23
I wifi: Got IP 192.168.1.42
```

When you plug in the devices:

```
I camera: UVC device at addr 2 (stream 0, 7 modes)
I camera:   MJPEG 1280x720 (default 30.0 fps)
I camera:   MJPEG 640x480 (default 30.0 fps)
I camera: Trying MJPEG 1280x720 @ 15.0 fps
I camera: Streaming 1280x720
I serial: CH34x device 1A86:7523 at addr 3, interface 0
I serial: Serial device ready (460800 baud)
```

You can plug and unplug devices at any time and in any order. The firmware picks them up again automatically.

**Finding the board on the network:**
- `http://usbbridge.local/`. mDNS works out of the box on macOS, Linux (Avahi) and Windows 10+.
- If mDNS doesn't resolve, use the IP from the `Got IP` log line or from your router's DHCP list.
- In access point mode (no SSID configured), join the Wi-Fi `usbbridge` with password `usbbridge` and open `http://192.168.4.1/`.

### Status LED

The onboard RGB LED shows the state at a glance. The **color** shows which USB devices are connected. The **pattern** shows the network state.

| Color | USB devices |
|---|---|
| 🔴 red | none |
| 🔵 blue | camera only |
| 🟡 yellow | serial device only |
| 🟢 green | camera **and** serial device |

| Pattern | Network |
|---|---|
| steady | connected to Wi-Fi |
| blinking once per second | connecting to Wi-Fi (not connected) |
| steady with a brief dark blink every 2 s | running its own access point (no Wi-Fi configured) |

| Other | Meaning |
|---|---|
| white | booting |
| short white flash | serial data passing through the bridge (either direction) |

Examples:
- **Steady green:** everything is working.
- **Blinking red:** no Wi-Fi yet and no USB devices detected.
- **Steady blue:** online and the camera works, but no serial device was detected.

## 7. Using the camera stream

### HTTP endpoints

| URL | Returns |
|---|---|
| `http://usbbridge.local/` | Viewer page: live image, links, status that refreshes every 2 s |
| `http://usbbridge.local/stream` (alias `/mjpeg`) | Continuous MJPEG stream (`multipart/x-mixed-replace`) |
| `http://usbbridge.local/snapshot` (aliases `/snapshot.jpg`, `/capture`) | The newest single JPEG |
| `http://usbbridge.local/status` | JSON status, see [section 9](#9-status-endpoint-reference) |

Every stream viewer gets frames at its own pace. A slow viewer skips frames and doesn't slow down other viewers.

### Examples

```bash
# watch
ffplay -fflags nobuffer http://usbbridge.local/stream
vlc http://usbbridge.local/stream

# record to a file (re-encodes to H.264)
ffmpeg -i http://usbbridge.local/stream -c:v libx264 -preset veryfast out.mp4

# save the MJPEG data unchanged (no re-encoding)
ffmpeg -i http://usbbridge.local/stream -c copy out.mkv

# one picture
curl -o shot.jpg http://usbbridge.local/snapshot

# time-lapse: one picture every 10 s
while true; do curl -s -o "tl_$(date +%s).jpg" http://usbbridge.local/snapshot; sleep 10; done
```

### Using it in other software

- **Browser / HTML:** `<img src="http://usbbridge.local/stream">`
- **OctoPrint / Mainsail / Fluidd:** stream URL `http://usbbridge.local/stream`, snapshot URL `http://usbbridge.local/snapshot`
- **Home Assistant:** use the *MJPEG IP Camera* integration with the same two URLs
- **LightBurn:** its camera feature needs a local USB camera. A network MJPEG stream needs a third-party virtual-webcam tool on the PC.

### Camera compatibility

- The ESP32-S3 supports only **USB Full-Speed** (12 Mbit/s, ~1 MB/s for video). In practice this means **640×480 MJPEG at 15–30 fps**. Higher resolutions work only if the camera offers them at Full-Speed.
- Some webcams (often 1080p/4K models) only stream at High-Speed. They are detected, but every mode fails with `failed: ...`.
- Cameras that only offer YUY2/H.264 (no MJPEG) are not supported. The log then says `Camera offers no MJPEG mode`.
- `idf.py monitor` lists every MJPEG mode the camera offers when it is plugged in.

## 8. Using the serial port

The serial device is available as a TCP socket on port 23. Bytes are passed through unchanged in both directions. No local echo or line-ending conversion is added, except in telnet mode.

### Quick test

```bash
nc usbbridge.local 23              # Linux / macOS / WSL
```
For GRBL controllers, type `$I` and press Enter: you should get the firmware version. `?` returns the status report.

On Windows, use **PuTTY**: connection type **Raw**, host `usbbridge.local`, port `23`. (For connection type *Telnet*, enable telnet mode in the firmware.)

### Virtual serial port on Linux / macOS

Programs that expect a serial device file can use a virtual port created with `socat`:

```bash
socat -d -d pty,link=$HOME/ttyNET0,raw,echo=0 tcp:usbbridge.local:23
# the program then opens ~/ttyNET0. The baud rate set in the program is ignored.
```

### Python (pyserial)

```python
import serial
port = serial.serial_for_url("socket://usbbridge.local:23", timeout=1)
port.write(b"$I\n")
print(port.read(200).decode(errors="replace"))
```

### LightBurn (GRBL laser)

1. **Devices → Create Manually → GRBL**
2. Connection type **Ethernet/TCP**, address `usbbridge.local` (or the IP), port `23`
3. Set the baud rate in **menuconfig** (default `460800`; classic GRBL boards often use `115200`). It must match the controller, and the PC can't change it over TCP.

### Things to know

- **The baud rate is fixed at build time.** TCP clients can't change the baud rate or DTR/RTS. There is no RFC2217 support.
- **Several clients at once:** all clients see the device output. If two programs send at the same time, their bytes may arrive interleaved.
- **Device output is only buffered while a client is connected.** Output that arrives with no client connected is discarded. A newly connected client only sees new output.
- **Opening the device may reset it.** With DTR enabled, Arduino-style boards reset once when the ESP opens the port (i.e. when the device is plugged in), not on every TCP connection.

## 9. Status endpoint reference

`GET /status` returns, for example:

```json
{
  "ip": "192.168.1.42",
  "version": "a1b2c3d",
  "uptime_s": 3605,
  "http_clients": 2,
  "camera": {
    "connected": true, "streaming": true,
    "width": 1280, "height": 720,
    "fps_requested": 15.0, "fps": 14.9,
    "frames": 53210, "dropped": 3
  },
  "serial": {
    "connected": true, "vid": "1A86", "pid": "7523", "usb_addr": 3,
    "tcp_port": 23, "tcp_clients": 1, "baud": 460800,
    "bytes_to_tcp": 18234, "bytes_to_usb": 912, "bytes_dropped": 0
  }
}
```

| Field | Meaning |
|---|---|
| `http_clients` | Open HTTP connections, including this request |
| `camera.fps` | Frames per second actually received from the camera (averaged over the last second) |
| `camera.frames` / `dropped` | Frames received since boot / frames discarded (incomplete, too large, or all buffers busy) |
| `serial.usb_addr` | USB address the device got during enumeration |
| `serial.bytes_to_tcp` | Bytes from the device that were delivered to at least one client |
| `serial.bytes_to_usb` | Bytes from TCP clients that were written to the device |
| `serial.bytes_dropped` | Device→TCP: receive buffer overflow (16 KiB). TCP→device: no device connected or write timeout |

## 9a. Firmware updates (OTA)

After the first USB flash you can update over Wi-Fi:

1. Build as usual (`idf.py build`).
2. Open `http://usbbridge.local/update`, log in (user `admin`, password from *Firmware update (OTA) → Update password*, default `usbbridge`), pick `build/usb_cam_serial_bridge.bin` and press *Upload*.
3. The board reboots after about a second and the page reloads.

Or from the command line:

```bash
curl -u admin:usbbridge --data-binary @build/usb_cam_serial_bridge.bin http://usbbridge.local/update
```

Things to know:
- **The first OTA-capable firmware must be flashed over USB**, because it changes the partition table (two 1.7 MB app slots instead of one). Run `idf.py erase-flash flash` or a normal `flash` once.
- **Updates are refused while a serial client (e.g. LightBurn) is connected**, so a running job is never interrupted. Disconnect first, or append `?force=1` to the URL.
- **Automatic rollback:** a new image is confirmed after Wi-Fi is up and it has run 10 s. If it crashes or never gets online, the next reset boots the previous firmware.
- Your settings live in the firmware image itself, so an OTA image built with a different `sdkconfig` changes them.
- Set an empty password to disable the login check. Don't do that on a network you don't trust, because anyone could then replace the firmware.

## 10. Troubleshooting

| Symptom | Cause / fix |
|---|---|
| Nothing happens when devices are plugged in | No 5 V on the OTG port. Use a self-powered hub or feed VBUS ([Wiring](#2-wiring)). Check that the device is on the **"USB"** port, not the "UART" port. |
| Works without hub, not with hub | Make sure the build has hub support: the log should say `USB host running (hub support enabled)`. If not, delete `sdkconfig` and rebuild. Try another hub; some cheap hubs misbehave. |
| LED stays dark | Wrong LED GPIO. Try **38** instead of 48 (menuconfig → *Status LED*). The log shows `LED init on GPIO.. failed` if the LED driver couldn't start. |
| LED blinks and log shows `Disconnected, reason 201` | The board can't find the Wi-Fi network. Check the exact spelling (it's case-sensitive). The network must be **2.4 GHz**; the ESP32 can't use 5 GHz. Hidden networks aren't supported. |
| `Disconnected, reason 15 / 204 / 202` | Authentication failed. The Wi-Fi password is probably wrong. |
| `No PSRAM for frame buffer` or boot loop at start | Wrong PSRAM mode (octal vs quad) or board without PSRAM. See [section 4](#hardware-settings-in-sdkconfigdefaults). |
| `Camera offers no MJPEG mode` | The camera only sends uncompressed or H.264 video. Use another camera. |
| Every `Trying MJPEG ...` ends in `failed` | The camera can't stream at USB Full-Speed, or needs more bandwidth than is available. Lower the resolution/FPS, or try another camera. |
| `Frame too large` / `Frame larger than buffer` | Raise **Max. JPEG frame size** in menuconfig. |
| Low / stuttering frame rate | Weak Wi-Fi signal: check the RSSI (signal strength) and move the board closer. Lower the resolution. Fewer simultaneous viewers. |
| `No frames for 8000 ms, restarting stream` repeatedly | The camera stalls, often because of insufficient power. Use a self-powered hub. |
| Serial device not detected | Check the VID:PID in the log. Only CDC-ACM and CH340/CH341 are supported. CP210x/FTDI chips aren't. Check that the VID/PID filter in menuconfig is `0` or matches. |
| Serial connected but no data | Wrong baud rate (CH340 devices). Some devices need DTR enabled. |
| Garbled characters in `telnet` | Enable *Telnet mode*, or use `nc` / PuTTY *Raw*. |
| `ERROR: too many clients` on the TCP port | Raise **Max. simultaneous TCP clients**, or close old connections. |
| `usbbridge.local` does not resolve | Use the IP address. On Linux, install `avahi-daemon` / `libnss-mdns`. |

Watching the log (`idf.py -p <port> monitor`) is the fastest way to diagnose a problem. Every connect, disconnect and error is logged.

## 11. Security

Only the firmware update page is password protected (HTTP Basic, sent unencrypted). Everything else has **no authentication and no encryption**. Anyone on the same network can watch the camera and send commands to the serial device. For a laser or another machine, that means they could start a job. Use it only on a trusted network. Don't expose ports 80 or 23 to the internet. For remote access, use a VPN (e.g. WireGuard or Tailscale on your router).
