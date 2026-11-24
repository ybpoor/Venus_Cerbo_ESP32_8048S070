# Hardware Reference — Sunton ESP32-8048S070C

This project targets the **Sunton ESP32-8048S070C** 7.0-inch 800×480 capacitive-touch smart display module.

---

## Board & Memory Configuration

Configured in [platformio.ini](../platformio.ini):

- **MCU:** ESP32-S3 (240 MHz dual-core)
- **Flash:** 16 MB QIO (`default_16MB.csv` partition table)
- **PSRAM:** 8 MB OPI (`board_build.arduino.memory_type = qio_opi`, `-DBOARD_HAS_PSRAM`)
- **USB-Serial bridge:** CH340 (`1a86:7523`, typically `/dev/ttyUSB0`)

### LVGL & Framebuffer Memory Layout
- **RGB framebuffer:** Allocated in 8 MB OPI PSRAM by `Arduino_ESP32RGBPanel`.
- **LVGL draw buffers:** Two `800 × 20` RGB565 buffers (`2 × 32,000 = 64,000` bytes total) allocated in **internal DMA-capable SRAM** (`MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA`) for tear-free, low-latency flushes.
- **LVGL heap:** `96 KB` (`LV_MEM_SIZE` in [include/lv_conf.h](../include/lv_conf.h)).
- **LVGL tick:** Custom Arduino `millis()` tick (`LV_TICK_CUSTOM 1`); do not also call `lv_tick_inc()`.

---

## Verified Pin Mapping

### 16-Bit Parallel RGB565 Display (ST7262-compatible)

| Signal | GPIO | Signal | GPIO | Signal | GPIO |
| --- | --- | --- | --- | --- | --- |
| `DE` | `41` | `R0` | `14` | `G0` | `9` |
| `VSYNC` | `40` | `R1` | `21` | `G1` | `46` |
| `HSYNC` | `39` | `R2` | `47` | `G2` | `3` |
| `PCLK` | `42` | `R3` | `48` | `G3` | `8` |
| `B0` | `15` | `R4` | `45` | `G4` | `16` |
| `B1` | `7` | `B3` | `5` | `G5` | `1` |
| `B2` | `6` | `B4` | `4` | `BL` | `2` |

### Verified RGB Timing Parameters
| Parameter | Horizontal | Vertical |
| --- | --- | --- |
| Polarity | `0` | `0` |
| Front Porch | `210` | `22` |
| Pulse Width | `30` | `13` |
| Back Porch | `16` | `10` |
| PCLK Active Neg | `1` | — |
| Pixel Clock | `16 MHz` | — |

---

## Capacitive Touch (GT911)

> **Important:** This firmware is for the **capacitive GT911** (`8048S070C`) variant, not the resistive XPT2046 variant.

| Signal | GPIO | Notes |
| --- | --- | --- |
| `SDA` | `19` | I²C at 400 kHz |
| `SCL` | `20` | I²C at 400 kHz |
| `RST` | `38` | Pulsed LOW 12 ms, then HIGH + 120 ms settle |

- **Detected I²C address:** `0x5D` (auto-probes `0x5D` and `0x14`)
- **Register addressing:** 16-bit **MSB-first** (high byte, then low byte)
- **Key registers:**
  - `0x8140` — 4-byte Product ID (`"911 "`)
  - `0x814E` — Touch status (bit 7 = ready flag, bits 3:0 = touch count; write `0` to acknowledge)
  - `0x814F` — First touch point coordinates (`tx = pt[1] | (pt[2] << 8)`, `ty = pt[3] | (pt[4] << 8)`)

---

## Backlight Control (`GPIO 2`)

- **100% (default at boot):** Detaches LEDC and drives `GPIO 2` with steady `digitalWrite(BL, HIGH)` after `gfx->begin()` and `gfx->fillScreen(0)` (avoids boot flash and matches verified board behavior).
- **0% (screen sleep):** Detaches LEDC and drives `GPIO 2` with `digitalWrite(BL, LOW)`.
- **10–99% (dimming):** Uses LEDC channel `1` at **300 Hz** (8-bit resolution). Higher PWM frequencies (e.g. 5 kHz) can prevent the onboard boost driver (`U5`: PT4103/MT9284/AP3031) from lighting up on some Sunton 8048S070 hardware revisions.
