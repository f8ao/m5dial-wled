# M5 Dial WLED Controller

A physical rotary controller for [WLED](https://kno.wled.ge/) built on the M5 Stack Dial.
Use the dial to control brightness, colors, effects, presets, wled devices and speed
on your WLED lighting — no phone required.

## Screenshots

| Main Screen | Color Picker | Effects List |
|---|---|---|
| ![Main Screen](images/Main%20Screen.jpeg) | ![Color Select](images/Color%20Select%20Screen.jpeg) | ![Effects Select](images/Effects%20Select%20Screen.jpeg) |

The main screen has six icons in three rows: white, color, presets, effects,
Wi-Fi and speed. Tap the running-man icon to switch the dial and arc between
brightness to effect speed; tap it again to return to brightness. The speed 
percentage appears at the bottom, and each dial step changes it by 5 percentage
points, clamped to 5–100%. Some effects do not use speed. Press the dial for 
power. The color screen fills the round display with an HSV wheel. The effects
and presets screens use a scrollable list — rotate the dial to scroll, press
to apply.

## Features

- Rotary encoder controls brightness or effect speed
- Round touchscreen UI with Main, Color, Effects, Presets, and Devices screens
- Effects and presets fetched live from your WLED device
- Discover and select WLED devices on the connected network
- Wi-Fi status checked every five seconds, with a **“WiFi Reconnecting…”** indicator
- One beep when Wi-Fi disconnects or a scan finds no WLED devices
- Returns to the controls if the selected WLED device reconnects within 10 seconds of Wi-Fi recovery
- WebSocket connection for low-latency, real-time control
- Power toggle button
- White-only mode (sets W channel, resets effect to Solid)

## Hardware Required

- [M5 Stack Dial](https://amzn.to/4lnZryg) (ESP32-S3, 1.28" round display) *(affiliate link)*
- WLED device on the same WiFi network — for WLED-compatible LED controllers, [QuinLED](https://quinled.info/) makes excellent open-source hardware designed specifically for WLED

## Setup

### 1. Install PlatformIO

Install [PlatformIO](https://platformio.org/) via VS Code extension or CLI.

### 2. Clone the repo

```bash
git clone https://github.com/jmaffie/m5dial-wled.git
cd m5dial-wled
```

### 3. Configure credentials

Create `src/secrets.h` with your Wi-Fi credentials:

```cpp
#define WIFI_SSID     "your_wifi_ssid"
#define WIFI_PASSWORD "your_wifi_password"
```

At boot, the dial tries to connect to the saved device. If its WLED WebSocket
connects, the controls open automatically after a two-second delay (and after
any ongoing scan finishes). If there is no saved device, or the saved device
doesn't connect within 10 seconds after initialization, the dial searches for
`_wled._tcp` services over mDNS, then verifies each candidate with `GET /win`.
Only successful responses with a `<vs>` root and numeric `<ac>` and `<fx>`
fields are listed. The mDNS query waits up to 10 seconds; resolving incomplete
service details can add up to 2 seconds per query, and
each HTTP check has a five-second timeout.
The initial Wi-Fi connection wait is up to 3 seconds. When the Wi-Fi status
shows **“WiFi Reconnecting…”** or **“Wi-Fi error”**, the dial requests a
reconnect immediately, then every 3 seconds while disconnected. When Wi-Fi
returns, it scans for WLED devices automatically while also trying the saved
device on Wi-Fi recovery, the device screen briefly shows a dim **“WiFi Connected”**
message for one second.
Turn the dial to choose a device, then press it or tap **Connect**. The controls
open after the connection is saved. Tap **Scan** to search again without
connecting, or **Back** to return to the controls. If a scan is in progress,
Back returns after discovery finishes. The Wi-Fi icon on the main
screen also opens the device list and starts a scan if there are no cached
results. The selected device's hostname, IP address, and port are saved after
a successful connection.
If its IP address changes, go to the scan WLED Devices screen and scan, then
select it again. Discovery requires mDNS multicast on the local network and shows
up to 100 devices. The device screen shows each discovered service name, falling
back to hostname or IP address.
After a scan, the connected device is highlighted when it appears in the list.

### 4. Flash to M5 Dial

Connect the M5 Dial via USB, then:

```bash
pio run --target upload
```

The device should appear as `/dev/ttyACM0` (Linux) or a COM port (Windows).

### 5. Monitor serial output (optional)

```bash
screen /dev/ttyACM0 115200
```

## Project Structure

```
src/
  main.cpp        — Hardware IO loop (encoder, button, touch)
  ui.cpp/h        — LVGL display and screen navigation
  wled.cpp/h      — WebSocket connection and WLED API
  lv_conf.h       — LVGL configuration
  secrets.h       — WiFi credentials (gitignored)
```

## Dependencies

Managed automatically by PlatformIO:

- [M5Dial](https://github.com/m5stack/M5Dial)
- [LVGL 8.x](https://lvgl.io/)
- [links2004/WebSockets](https://github.com/Links2004/arduinoWebSockets)
