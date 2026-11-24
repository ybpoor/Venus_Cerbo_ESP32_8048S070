# Venus Monitor — ESP32-8048S070C / Victron Cerbo GX

Local touchscreen energy monitor firmware for the **Sunton ESP32-8048S070C** (7-inch 800×480 RGB capacitive display) that connects to a **Victron Cerbo GX / Venus OS** device over local LAN MQTT.

Built with PlatformIO, Arduino-ESP32, `Arduino_GFX`, LVGL 8, and `PubSubClient`.

> **Read-only by design:** This firmware only subscribes to Venus `N/` notifications and publishes `R/<portal-id>/keepalive` keepalive requests. It never publishes `W/` write/control commands to your Victron system.

---

## Screenshots

Add photos of your display into `docs/images/` (for example `overview.jpg`, `battery.jpg`, `solar.jpg`, `settings.jpg`, `web-ui.png`) and uncomment the gallery below:

<!--
| Overview | Battery Monitor |
| :---: | :---: |
| ![Overview](docs/images/overview.jpg) | ![Battery](docs/images/battery.jpg) |

| Solar Chargers | Settings & Diagnostics |
| :---: | :---: |
| ![Solar](docs/images/solar.jpg) | ![Settings](docs/images/settings.jpg) |
-->

---

## Features

- **6-Page Touchscreen Dashboard (800×480 LVGL 8)**
  - **Overview** — 4-quadrant energy dashboard: Solar PV (power, daily yield, charge state, array voltage, today's peak), Grid / AC Input (power, voltage, frequency, active source, connection status), Battery (color-coded SoC bar, charging/discharging power, voltage, current, time remaining, temperature), and AC Loads (power, output voltage, frequency, inverter state, mode).
  - **Battery** — Detailed SoC gauge, charge/discharge status, estimated time remaining, consumed Ah, voltage, current, instantaneous power, temperature, and resolved battery device name.
  - **Solar** — Current solar output, charger state & error code, today/yesterday yield, today's peak power, array voltage & current, charger battery voltage, and resolved MPPT device name.
  - **AC** — Multi-phase AC consumption, inverter state/mode, output voltage/frequency, active AC input source, grid status, voltage/frequency, and resolved VE.Bus/inverter device name.
  - **Devices** — Live list of discovered Victron D-Bus services with friendly `CustomName` / `ProductName` labels and last-seen timestamps.
  - **Settings & Diagnostics** — On-screen backlight brightness controls (`-10%`, `+10%`, `50%`, `75%`, `100%`), auto-sleep timer (`Never`, `1`, `3`, `5`, `10 min`), restart button, and live Wi-Fi/MQTT/heap/PSRAM/touch diagnostics.
- **Smart Backlight & Sleep Management**
  - Tap anywhere to wake from sleep without triggering accidental button presses (wake-up tap is swallowed until release).
  - Steady `HIGH`/`LOW` at 100%/0% and **300 Hz** LEDC PWM for 10–99% dimming on the Sunton backlight driver.
- **Web Configuration Portal & JSON API**
  - Built-in dark-themed configuration UI accessible via both the setup SoftAP (`192.168.4.1`) and your LAN IP.
  - Built-in Wi-Fi network scanner (`/scan`), discovered Victron device dropdown selectors (supports `battery`, `solarcharger`, `vebus`, and `inverter`), display settings, and a live `/api/status` JSON telemetry endpoint.
- **Reliable ESP32-S3 RGB Bring-Up**
  - Staged network startup (display renders first, SoftAP starts at 2.5 s, Wi-Fi STA connects at 6 s, MQTT connects once IP is assigned) to avoid DMA/clock contention with the RGB LCD peripheral.
  - 2048-byte MQTT packet buffer to handle larger Victron JSON messages without truncation.

---

## Hardware Requirements

| Component | Specification |
| --- | --- |
| **Board** | Sunton **ESP32-8048S070C** (capacitive touch version — *not* XPT2046 resistive) |
| **MCU / Memory** | ESP32-S3, 16 MB QIO Flash, 8 MB OPI PSRAM |
| **Display** | 7.0" 800×480 ST7262-compatible 16-bit parallel RGB565 panel |
| **Touch** | **GT911** capacitive touch controller over I²C (`SDA=19`, `SCL=20`, `RST=38`, addr `0x5D` or `0x14`) |
| **Backlight** | `GPIO 2` (`BL_CTR`, active HIGH / 300 Hz PWM) |
| **Victron Host** | Cerbo GX / Ekrano GX / Raspberry Pi running Venus OS with **MQTT on LAN** enabled |

See [docs/HARDWARE.md](docs/HARDWARE.md) for the complete RGB pin table, panel timings, GT911 register notes, and memory layout.

---

## Quick Start

### 1. Enable MQTT on your Cerbo GX
1. On the Cerbo GX (or Remote Console), go to **Settings → Services**.
2. Enable **MQTT on LAN (Plaintext)** (wording varies slightly by Venus OS version).
3. Note your **VRM Portal ID** from **Settings → VRM online portal → VRM Portal ID** and your Cerbo GX LAN IP address.

### 2. Build and Flash with PlatformIO

Clone the repository and open it in VS Code with the PlatformIO extension, or use the PlatformIO CLI:

```bash
# Build
pio run -e esp32-8048s070

# Upload (adjust port for your system, e.g. /dev/ttyUSB0 or COM3)
pio run -e esp32-8048s070 -t upload --upload-port /dev/ttyUSB0

# Optional: inspect serial boot diagnostics
pio device monitor -p /dev/ttyUSB0 -b 115200
```

> **Linux permission tip:** If uploading fails with permission errors on `/dev/ttyUSB0`, add your user to the `dialout` group and re-login:
> ```bash
> sudo usermod -aG dialout "$USER"
> ```

### 3. Configure Wi-Fi & Cerbo GX
1. After boot, connect your phone or computer to the setup access point:
   - **SSID:** `VenusDisplay-xxxxxx` (last 6 hex digits of the ESP32 MAC)
   - **Password:** `venusdisplay`
2. Open **`http://192.168.4.1`** in a browser.
3. Click **Scan Wi-Fi Networks** (or type your SSID), enter your Wi-Fi password, and set:
   - **Cerbo GX IP Address / Host** (e.g. `192.168.1.150`)
   - **MQTT Port** (`1883`)
   - **VRM Portal ID** *(strongly recommended — Venus OS often suppresses notifications until a keepalive is sent to `R/<portal-id>/keepalive`, so cold-start auto-discovery may wait)*
   - **MQTT Username / Password** (optional, if configured on your broker)
4. Click **Save & Reboot Monitor**.
5. Once connected to your LAN, the ESP32's IP address appears in the top-right status bar. Visit `http://<ESP32-IP>` to view discovered Victron services and optionally pin specific battery, solar charger, or inverter instances.

---

## Web Interface & HTTP Endpoints

The embedded web server runs on port `80` on both the SoftAP (`192.168.4.1`) and your LAN IP:

| Endpoint | Method | Description |
| --- | --- | --- |
| `/` | `GET` | Configuration portal, live Wi-Fi/MQTT status, device selectors, and discovered services list |
| `/scan` | `GET` | Returns nearby Wi-Fi networks as a JSON array (`[{"ssid":"...","rssi":-55}, ...]`) |
| `/api/status` | `GET` | Live JSON telemetry and system health snapshot (useful for Home Assistant / Node-RED) |
| `/save` | `POST` | Persists settings to ESP32 NVS (`Preferences`) and reboots |
| `/reboot` | `POST` | Reboots the display |

Example `/api/status` payload:
```json
{
  "wifi_rssi": -58,
  "ip": "192.168.1.120",
  "mqtt_connected": true,
  "mqtt_messages": 1482,
  "portal_id": "b827eb123456",
  "solar_power": 642.0,
  "solar_yield_today": 2.84,
  "battery_soc": 87.5,
  "battery_power": 310.0,
  "battery_voltage": 26.82,
  "battery_current": 11.6,
  "ac_load": 295.0,
  "grid_power": 0.0,
  "grid_voltage": 231.4,
  "brightness": 100,
  "sleep_timeout": 300,
  "uptime_sec": 912,
  "free_heap": 112640,
  "free_psram": 7614464
}
```

---

## MQTT Data Model

- Subscribes to `N/<portal-id>/#` (or `N/#` when Portal ID is blank) and publishes `{}` to `R/<portal-id>/keepalive` every **30 seconds**.
- Values expire and revert to `--` after **90 seconds** without updates (`STALE_MS`).
- Automatically aggregates 3-phase AC consumption (`L1 + L2 + L3`) and AC input/grid power, and falls back smoothly between device-specific services (`battery`, `solarcharger`, `vebus`/`inverter`) and `system/0` aggregates.
- Decodes Victron charger state, inverter state, inverter mode, and active AC input source codes into human-readable labels.

For the full topic list, state/mode code tables, and `mosquitto_sub`/`mosquitto_pub` test commands, see [docs/TOPICS.md](docs/TOPICS.md).

---

## Build Configuration

Pinned library dependencies in [platformio.ini](platformio.ini):

- `espressif32@6.10.0` (Arduino framework)
- `moononournation/GFX Library for Arduino@1.4.9`
- `lvgl/lvgl@8.3.11` (configured via [include/lv_conf.h](include/lv_conf.h) with custom `millis()` tick and 96 KB LVGL heap)
- `knolleary/PubSubClient@^2.8` (with `-DMQTT_MAX_PACKET_SIZE=2048`)
- `bblanchon/ArduinoJson@^6.21.5`

### Staged Bring-Up Flag (`VENUS_TEST_STAGE`)

You can isolate subsystems during hardware bring-up by changing `-DVENUS_TEST_STAGE` in [platformio.ini](platformio.ini):

| Stage | Enabled Subsystems |
| --- | --- |
| `0` | Display + GT911 touch only |
| `1` | Display + touch + SoftAP + web server |
| `2` | Stage 1 + home Wi-Fi STA connection |
| `3` *(default)* | Stage 2 + Cerbo GX MQTT + keepalive |

---

## Security Notice

- Settings are stored in ESP32 NVS (`Preferences`).
- **The web configuration interface is not authenticated**, and the setup SoftAP uses a default password (`venusdisplay`) and remains active for easy recovery.
- Before permanent installation:
  1. Change `apPass` in [src/main.cpp](src/main.cpp).
  2. Keep the display and Cerbo GX MQTT broker on a **trusted private LAN** — never expose port `80` or `1883` to the internet.
  3. Do not rely on this display for safety-critical or automated control decisions.

---

## Troubleshooting

| Symptom | What to Check |
| --- | --- |
| **Screen stays blank/black** | Verify board is **ESP32-8048S070C** (ST7262 RGB + GPIO2 backlight). Check serial output at 115200 baud for `RGB display initialized successfully` and `LVGL flushCount`. Ensure USB power supply provides sufficient current (5 V / ≥1 A; weak USB ports can brown out the 7" backlight). |
| **Touch not responding** | Check serial log for `GT911 touch address: 0x5D (detected)`. This firmware targets the **GT911 capacitive** variant, not the XPT2046 resistive variant. |
| **MQTT connects, values show `--`** | Confirm **VRM Portal ID** is set accurately, **MQTT on LAN** is enabled on the Cerbo GX, and test with `mosquitto_sub` (see [docs/TOPICS.md](docs/TOPICS.md)). |
| **Wi-Fi / MQTT disconnects** | Check signal strength (RSSI) on the **Settings** tab. Avoid placing the 7" PCB antenna directly against metal enclosures. |
| **Upload fails (`Permission denied` / port not found)** | Close any open serial monitor before flashing. On Linux, confirm membership in the `dialout` group and check the port with `pio device list`. |

---

## Project Structure

```text
Venus_Cerbo_ESP32_8048S070/
├── platformio.ini        # Board, PSRAM/flash flags, and pinned dependencies
├── include/
│   └── lv_conf.h         # LVGL 8 configuration (RGB565, fonts, millis tick)
├── src/
│   └── main.cpp          # Firmware: display/touch, MQTT parser, LVGL UI, web server
├── docs/
│   ├── HARDWARE.md       # Sunton ESP32-8048S070C pinout, timings, and driver notes
│   ├── TOPICS.md         # Victron Venus OS MQTT topics, enums, and CLI test commands
│   └── images/           # Display photos and web UI screenshots
├── LICENSE               # MIT License
└── README.md             # Project overview and quick start
```

---

## References

- [Arduino_GFX Dev Device Declaration (ESP32-8048S070)](https://github.com/moononournation/Arduino_GFX/wiki/Dev-Device-Declaration)
- [Sunton ESP32-8048S070 Hardware Pinout (ESP3D)](https://www.esp3d.io/esp3d-tft/version_1x/hardware/esp32-s3/sunton-70-8048/)
- [Victron Venus OS `dbus-mqtt` Documentation](https://github.com/victronenergy/venus/wiki/dbus-mqtt)

---

## License & Disclaimer

Released under the [MIT License](LICENSE).

Not affiliated with or endorsed by Victron Energy. Provided as-is for personal monitoring on trusted local networks.
