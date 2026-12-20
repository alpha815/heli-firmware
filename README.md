# Helia display firmware

Firmware for **Helia**, a bedside smart display built on an ESP32-P4 board with a
10.1" 1280×800 touchscreen. It shows the weather forecast, the outdoor air quality and the
readings of your own indoor and outdoor air sensors on one glanceable screen, and dims into a
night clock at bedtime.

![Home](docs/screenshots/home.png)

| | |
|---|---|
| ![Forecast](docs/screenshots/forecast.png) | ![Outside](docs/screenshots/outside.png) |
| **Forecast:** five days, the next 24 hours, daylight and moon | **Outside:** outdoor sensor readings and area air quality |
| ![Bedroom](docs/screenshots/bedroom.png) | ![CO₂ history](docs/screenshots/detail_co2.png) |
| **Bedroom:** air quality index, CO₂, particles and last night | **History:** any metric over 1 hour to 30 days, against the previous period |
| ![Particles history](docs/screenshots/detail_opm.png) | ![Home at night](docs/screenshots/home_night.png) |
| **Particles:** PM1, PM2.5 and PM10 on one page | **Night:** the scene follows the time and the weather |
| ![Night clock](docs/screenshots/night.png) | ![Settings](docs/screenshots/settings.png) |
| **Night clock:** a dim bedside clock with the room's air | **Settings:** display, Wi-Fi, location, database, units, updates |

## What it does

- **Weather forecast** from [Open-Meteo](https://open-meteo.com) (free, no API key): current
  conditions, hourly and daily forecast, sunrise and sunset, UV, for any place you search for on
  the device.
- **Area air quality** from Open-Meteo (CAMS): European AQI and PM2.5, now and hourly.
- **Your own sensors** from an InfluxDB v2 server: live values, today's low and high, and history
  charts (1 hour to 30 days) of temperature, humidity, CO₂, PM1/2.5/4/10 and pressure.
- **Derived values** computed on the device: US EPA AQI from PM2.5, heat index ("feels like"),
  and sea-level pressure.
- **Set up on the device:** Wi-Fi on the touchscreen, location by search, and database
  settings from a temporary web page on the display (pairing code required).
- **Firmware updates over Wi-Fi** from the same web page, with automatic rollback if the new
  image does not come up healthy.
- **Fail-safe start-up:** a fatal init error is logged and the device restarts instead of
  hanging half-initialized.

The InfluxDB part is optional. Without a database the display still shows the forecast and the
area air quality; the sensor pages show that no data source is set up.

## How it fits together

The GUI is a separate library, [helia-display-gui](https://github.com/alpha815/helia-display-gui)
(LVGL 9.6, with a PC simulator). It defines the data contracts (`climate_model.h`,
`weather_model.h`, `platform_hooks.h`). This repository is the firmware that runs it on the
board and implements those contracts.

```
include/          AppDefaults.h (every tunable), AppSchema.h (InfluxDB schema), lv_conf.h,
                  Secrets.example.h
src/main.cpp      Arduino entry point and fail-safe trap
src/app/          start-up sequence, settings (NVS), Wi-Fi, data task, InfluxDB and Open-Meteo
                  glue, device web page, OTA
src/display/      board driver (panel, backlight, touch), LVGL port with PPA rotation, touch task
src/drivers/      JD9365 panel and GSL3680 touch controller drivers (third party, see below)
src/platform/     GUI platform hooks: settings, backlight, clock, factory reset
lib/              reusable libraries: DeviceCore (Wi-Fi, SNTP, OTA rollback), HttpTransport,
                  InfluxDbV2 (Flux queries, streaming CSV), OpenMeteo
scripts/          fw_version.py: stamps the version into the image at build time
test/             on-device tests (data clients, PPA)
```

All network I/O runs in one data task on core 0; LVGL renders on core 1. The panel is portrait
800×1280; the GUI is landscape and rotated on the fly by the ESP32-P4's PPA.

## Hardware

| Part | Notes |
|---|---|
| **JC8012P4A1** ESP32-P4 board | 10.1" 800×1280 IPS (JD9365, MIPI-DSI 2-lane), GSL3680 capacitive touch, ESP32-C6 for Wi-Fi, 16 MB flash, PSRAM |
| USB-C cable | flashing and serial log |
| 5 V supply | through USB-C |

Optional, for the sensor pages:

- An **InfluxDB v2** server reachable over plain `http://` on your network.
- Sensor nodes writing to it. The default schema ([include/AppSchema.h](include/AppSchema.h))
  expects measurement `air`, a tag `loc` = `indoor` / `outdoor`, and fields such as `t`, `rh`,
  `co2`, `pm1`, `pm25`, `pm4`, `pm10`, `dp` and `p`. Edit that file to match your own
  measurement, tags, field names and units. Metrics without a row are shown as "not installed".

Other ESP32-P4 boards need their own panel and touch driver in `src/display/`.

## Build and flash

### 1. Tools

- [VS Code](https://code.visualstudio.com) with the **pioarduino IDE** extension (a PlatformIO
  fork with ESP32-P4 support), or PlatformIO Core on the command line.
- Git (the GUI library is fetched from GitHub at build time).

The first build downloads the ESP32 platform, toolchain, LVGL, ArduinoJson and the GUI; that
takes a while.

### 2. Optional build-time defaults

To skip the on-device setup on your own unit, copy the example and fill it in:

```bash
cp include/Secrets.example.h include/Secrets.h          # Wi-Fi and InfluxDB defaults
```

To preset the time zone and place, create `include/AppDefaults.local.h`:

```c
#define APP_TZ_DEFAULT     "Europe/London"
#define APP_PLACE_NAME     "London"
#define APP_PLACE_DISTRICT ""
#define APP_PLACE_REGION   "England"
#define APP_PLACE_COUNTRY  "United Kingdom"
#define APP_PLACE_TZ       "Europe/London"
#define APP_PLACE_LAT      51.5085
#define APP_PLACE_LON      -0.1257
```

Both files are git-ignored. Values saved on the device always take precedence, and a factory
reset brings these defaults back. Build with `-DAPP_USE_SECRETS=0` to ignore `Secrets.h`.

### 3. Build and upload

Connect the board over USB-C, then:

```bash
pio run                       # build
pio run -t upload             # build and flash
pio device monitor            # serial log at 115200 baud
```

In VS Code, use the PlatformIO toolbar (Build, Upload, Monitor) instead.

If the upload cannot connect, put the board in download mode: hold **BOOT**, press and release
**RESET**, release **BOOT**, then upload again.

### 4. Flashing a prebuilt image

The build also produces a single factory image,
`.pio/build/esp32-p4-evboard/firmware.factory.bin`, that contains the bootloader, partition
table and app. Flash it at offset 0 with esptool:

```bash
esptool.py --chip esp32p4 -b 921600 write_flash 0x0 firmware.factory.bin
```

Use `firmware.bin` for over-the-air updates (below), not the factory image.

## First start

1. **Wi-Fi:** choose your network on the touchscreen and enter the password.
2. **Location:** search for your town; the forecast starts within seconds.
3. **Database (optional):** in **Settings > Database > Keys**, open the device page. The display
   shows a URL (and QR code) and a pairing code. Open it in a browser on the same network and
   enter the server address (`http://host:8086`), organization, bucket and API token.
   The token is write-only: the page never shows it again, and it is never logged.

The page closes itself after 5 minutes or after 5 wrong pairing codes. The display also
answers as `helia.local` over mDNS.

## Updating the firmware

Open the device page as above and upload a new `firmware.bin`. The image is checked (chip,
revision and project name) before it is written, then verified and booted. It is kept once
Wi-Fi has been up for a minute; if it crashes or never connects, the device rolls back to the
previous firmware on its own.

The version comes from `custom_fw_version` in `platformio.ini` and the git state
(`0.1.0` for a clean, tagged `v0.1.0` checkout, `0.1.0+<commit>[.dirty]` otherwise). The
display shows it in **Settings**.

## Configuration

| File | What |
|---|---|
| [include/AppDefaults.h](include/AppDefaults.h) | every tunable: poll intervals, timeouts, hosts, task cores and stacks. Override with `-DAPP_...` in `platformio.ini` or in `AppDefaults.local.h` |
| [include/AppSchema.h](include/AppSchema.h) | where each metric lives in InfluxDB |
| [platformio.ini](platformio.ini) | build flags, versions, GUI library tag |

## Tests

On-device tests (they replace the app; flash it again afterwards):

```bash
pio test -e esp32-p4-evboard -f test_clients   # Wi-Fi, InfluxDB and Open-Meteo (needs Secrets.h)
pio test -e esp32-p4-evboard -f test_ppa       # PPA rotation stress test
```

## Security notes

- The device page and the InfluxDB connection use plain `http://` and are meant for a trusted
  local network. HTTPS is not supported.
- The device page runs only while it is opened from the display, needs the on-screen pairing
  code, and closes after a timeout or repeated wrong codes.
- Credentials are stored in the ESP32's NVS (not encrypted). A factory reset erases them.

## Credits: Open-Meteo

Weather data by [Open-Meteo.com](https://open-meteo.com/).

The forecast, the area air quality and the place search all come from
[Open-Meteo](https://open-meteo.com/), a free and open-source weather API that needs no API key
for non-commercial use. Thank you to the Open-Meteo project for making this data openly
available.

| Data | Open-Meteo API | Sources |
|---|---|---|
| Forecast: current conditions, hourly and daily, sunrise and sunset, UV | [Weather Forecast API](https://open-meteo.com/en/docs) | ECMWF IFS model by default (`APP_OM_MODEL`) |
| Area air quality: European AQI, PM2.5 | [Air Quality API](https://open-meteo.com/en/docs/air-quality-api) | CAMS (Copernicus Atmosphere Monitoring Service) |
| Place search: coordinates, region, time zone | [Geocoding API](https://open-meteo.com/en/docs/geocoding-api) | GeoNames |

The data is licensed under [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/), so it
must be credited wherever it is shown. Keep this attribution if you build on this project. See
Open-Meteo's [terms](https://open-meteo.com/en/terms) for usage limits, and their
[pricing](https://open-meteo.com/en/pricing) page if you want to use the API commercially.

## Licence

The code in this repository is released under the [MIT License](LICENSE), except for the
third-party files listed below, which keep their own licences:

| Files | Licence |
|---|---|
| `src/drivers/esp_lcd_jd9365.*`, `src/drivers/esp_lcd_touch.*`, `src/drivers/esp_panel_lcd_vendor_types.h` | Apache-2.0, Espressif Systems |
| `src/drivers/gsl_point_id.c` | GPL-2.0-or-later, Silead Inc. |
| `src/drivers/esp_lcd_touch_gsl3680_fw.h` | touch controller firmware supplied by the board vendor |
| `include/lv_conf.h` | based on LVGL's template (MIT) |

Because `gsl_point_id.c` is GPL-2.0-or-later, a firmware binary built from this repository
as-is is a combined work under the GPL's terms when you distribute it. The MIT licence applies
to the project's own source files.

Dependencies: [LVGL](https://lvgl.io) (MIT), [ArduinoJson](https://arduinojson.org) (MIT),
[helia-display-gui](https://github.com/alpha815/helia-display-gui) (MIT), Arduino-ESP32 and
ESP-IDF (Apache-2.0). Weather and air-quality data: see
[Credits: Open-Meteo](#credits-open-meteo).
