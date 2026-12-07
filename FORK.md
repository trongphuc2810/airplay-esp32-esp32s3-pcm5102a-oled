# Fork: ESP32-S3 N16R8 + PCM5102A + SSD1306 0.91" (128×32)

This is a **personal fork** of [rbouteiller/airplay-esp32](https://github.com/rbouteiller/airplay-esp32),
based on upstream commit `35be6fc` (v0.3.0 line). All credit for the AirPlay 2
receiver firmware goes to **rbouteiller and the airplay-esp32 contributors**.
Licensed under **GPL-3.0-or-later**, same as upstream (see `LICENSE`,
`LICENSE-EXCEPTION`).

> Ghi chú tiếng Việt: đây là bản fork cá nhân cho board ESP32-S3 N16R8 + DAC
> PCM5102A + màn OLED SSD1306 0.91" 128×32. Toàn bộ công sức firmware gốc thuộc
> về tác giả rbouteiller và cộng đồng airplay-esp32. Bản fork chỉ thêm cấu hình
> phần cứng và vài tính năng hiển thị.

---

## Hardware targeted

| Part | Detail |
|------|--------|
| MCU | **ESP32-S3 (N16R8)** — 16 MB flash, 8 MB octal PSRAM |
| DAC | **PCM5102A** (I2S, line-out — needs an amplifier / powered speaker) |
| Display | **SSD1306 0.91" 128×32** monochrome OLED, I2C, addr `0x3C` |

### Wiring

**PCM5102A → ESP32-S3**

| PCM5102A | ESP32-S3 | Note |
|---|---|---|
| BCK  | GPIO11 | bit clock |
| LRCK / WS | GPIO13 | word select |
| DIN  | GPIO12 | data |
| SCK  | GPIO8  | MCLK from SoC (mirrors upstream default) |
| GND  | GPIO14 | virtual ground pin (mirrors upstream default) |
| VIN  | 3V3 | |
| XSMT | 3V3 | **must be high, otherwise muted → silence** |
| FMT / FLT / DEMP | GND | I2S Philips format |

> PCM5102A is a **line-level DAC**: connect its LOUT/ROUT to an amplifier
> (PAM8403, MAX98357A…) or a powered speaker. Passive speaker straight into the
> DAC will be near-silent.

**SSD1306 0.91" → ESP32-S3**

| OLED | ESP32-S3 |
|---|---|
| VCC | 3V3 |
| GND | GND |
| SDA | **GPIO4** |
| SCL | **GPIO5** |

---

## What this fork changes vs upstream

1. **New PlatformIO environment** `esp32s3-pcm5102a-oled`
   (`platformio.ini`) + `config/sdkconfig.defaults.esp32s3-pcm5102a-oled`.
   - 16 MB flash, octal PSRAM, Wi-Fi only (no Bluetooth).
   - I2S: BCK=11, WS=13, DIN=12, **SCK=8 (MCLK)**, **GND_IO=14**.
   - Display: SSD1306, I2C SDA=4 / SCL=5 / addr 0x3C, **128×32**.
2. **128×32 display support** in `components/display/display.c`
   (`CONFIG_DISPLAY_HEIGHT_32`): compact 2-line layout, metric-based vertical
   placement (no clipped accents, no vertical jumps).
3. **Vietnamese text**: title/artist use `u8g2_font_unifont_t_vietnamese2`;
   the scrolling clip window covers the full panel height so diacritics are not
   cut.
4. **Clock on the idle screen** (STANDBY and CONNECTED): large `logisoso22`
   time + weekday/date. SNTP is started on Wi-Fi `GOT_IP` (2 servers, no startup
   delay, TZ `ICT-7` = UTC+7). If NTP has not synced yet, it falls back to
   `AirPlay Ready` / `Connected`.
5. **Transient overlays** (new `display_show_*` API in `display.h`):
   - `display_show_volume()` → `VOL 65%` + bar for 2 s.
   - `display_show_codec()` → `ALAC 44.1k` / `AAC 48.0k` for 3 s (true codec +
     sample rate from the decoder).
   - `display_show_wifi()` → `WiFi OK` + IP for 5 s, or `Mất WiFi!` warning.
6. **Scroll jitter fix**: the scroll step is clamped to at most one frame
   (no 12 px jump when scrolling starts) and runs at 2 px/frame @ 80 ms.
7. Hooks added in `main/network/wifi.c` (SNTP + Wi-Fi overlay),
   `main/playback_control.c` (volume overlay) and
   `main/rtsp/rtsp_handlers.c` (codec overlay). `display_st7789.c` gets no-op
   stubs so TFT builds still link.

8. **Lean OLED-only profile**: the ST7789/LVGL display driver and the
   `esp_lvgl_port`/`lvgl` managed dependencies are removed (LVGL was being
   compiled on every ESP32-S3 build even though this profile never links it),
   and **Sendspin is disabled** (`CONFIG_SENDSPIN_ENABLE=n`) so it no longer
   allocates ~96 KB of PSRAM at boot. Use upstream if you need a TFT board or
   Sendspin.

9. **Audio audit fixes**: resampler output buffer sized for the largest
   upsample ratio (48/96/192 kHz), and display overlays are published
   atomically. Repaint cadence slowed (scroll 120 ms, overlay 200 ms) so the
   I2C traffic stays off the audio cores on long titles.

Everything else (AirPlay 2, web UI, OTA, EQ, …) is upstream code, unchanged.

---

## Build & flash

```bash
# Build
platformio run -e esp32s3-pcm5102a-oled

# Merged image (flash at 0x0)
esptool.py --chip esp32s3 merge-bin \
  -o airplay-esp32s3-pcm5102a-oled.bin \
  --flash-mode dio --flash-freq 80m --flash-size 16MB \
  0x0     .pio/build/esp32s3-pcm5102a-oled/bootloader.bin \
  0x8000  .pio/build/esp32s3-pcm5102a-oled/partitions.bin \
  0x19000 .pio/build/esp32s3-pcm5102a-oled/ota_data_initial.bin \
  0x20000 .pio/build/esp32s3-pcm5102a-oled/firmware.bin \
  0x620000 .pio/build/esp32s3-pcm5102a-oled/spiffs.bin

esptool.py --chip esp32s3 -p /dev/ttyUSB0 -b 460800 write_flash 0x0 airplay-esp32s3-pcm5102a-oled.bin
```

Or `pio run -e esp32s3-pcm5102a-oled -t upload`.

---

## Credits

- Upstream: **rbouteiller/airplay-esp32** — https://github.com/rbouteiller/airplay-esp32
  (GPL-3.0-or-later). This fork keeps the same license and all upstream history.
- u8g2 graphics library by Oliver Kraus (submodule `components/u8g2`).
- Espressif ESP-IDF, PlatformIO.
