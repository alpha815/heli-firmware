/**
 * AppDefaults.h
 * Compile-time defaults for every firmware tunable (plain macros, C and C++).
 * Override with -DAPP_...=... in platformio.ini or in include/AppDefaults.local.h (git-ignored).
 * Credentials are not here: they are set on the device or come from Secrets.h.
 **/
#pragma once

#if __has_include("AppDefaults.local.h")
#include "AppDefaults.local.h"
#endif

#ifndef APP_USE_SECRETS
// 1: include/Secrets.h, when present, supplies the Wi-Fi and database defaults.
// 0: empty defaults; everything is set up on the device.
#define APP_USE_SECRETS 1
#endif

// ---------------------------------------------------------------- boot / fail-safe
#ifndef APP_FAILSAFE_RESTART_S
#define APP_FAILSAFE_RESTART_S 60 // restart this long after a fatal init error (0 = stay halted)
#endif
#ifndef APP_FAILSAFE_REPORT_S
#define APP_FAILSAFE_REPORT_S 5 // repeat the failure on the log this often
#endif
#ifndef APP_FIRST_FRAME_WAIT_MS
#define APP_FIRST_FRAME_WAIT_MS 3000 // max wait for the boot screen before the backlight turns on
#endif
#ifndef APP_TOUCH_INIT_CORE
#define APP_TOUCH_INIT_CORE 0 // touch firmware load runs here while LVGL starts on core 1
#endif
#ifndef APP_TOUCH_INIT_PRIO
#define APP_TOUCH_INIT_PRIO 1
#endif
#ifndef APP_TOUCH_INIT_STACK
#define APP_TOUCH_INIT_STACK (6 * 1024)
#endif
#ifndef APP_START_TASK_CORE
#define APP_START_TASK_CORE 0 // network/data start-up runs here while the GUI builds on core 1
#endif
#ifndef APP_START_TASK_STACK
#define APP_START_TASK_STACK (8 * 1024)
#endif

// ---------------------------------------------------------------- GUI
#ifndef APP_HOME_TIMEOUT_MS
#define APP_HOME_TIMEOUT_MS 60000 // back to Home after this long without a touch; 0: never (ui_set_home_timeout)
#endif

// ---------------------------------------------------------------- time
#ifndef APP_TZ_DEFAULT
#define APP_TZ_DEFAULT "Etc/UTC" // IANA id from the GUI's tz_table, until one is chosen in Settings
#endif
#ifndef APP_NTP_SERVER_1
#define APP_NTP_SERVER_1 "pool.ntp.org"
#endif
#ifndef APP_NTP_SERVER_2
#define APP_NTP_SERVER_2 "time.google.com"
#endif
#ifndef APP_TIME_VALID_AFTER
#define APP_TIME_VALID_AFTER 1767225600UL // 2026-01-01 UTC: an earlier clock is unset
#endif

// ---------------------------------------------------------------- default place (Settings > Location)
// None by default. To preset one, define APP_PLACE_NAME, _DISTRICT, _REGION, _COUNTRY,
// _TZ (IANA id), _LAT and _LON, e.g. in AppDefaults.local.h.

// ---------------------------------------------------------------- network
#ifndef APP_HOSTNAME
#define APP_HOSTNAME "helia" // mDNS name: helia.local
#endif
#ifndef APP_NET_RETRY_MS
#define APP_NET_RETRY_MS 30000 // explicit reconnect attempt while down (the core also retries on its own)
#endif
#ifndef APP_NET_JOIN_TIMEOUT_MS
#define APP_NET_JOIN_TIMEOUT_MS 25000 // joining a network chosen on screen (the GUI gives up at 30 s)
#endif
#ifndef APP_NET_STATUS_MS
#define APP_NET_STATUS_MS 2000 // how often the Wi-Fi status shown by the GUI is refreshed
#endif
#ifndef APP_AP_SSID
#define APP_AP_SSID "" // setup hotspot; empty = none (Wi-Fi is set up on the touchscreen)
#endif
#ifndef APP_AP_PASS
#define APP_AP_PASS "" // >= 8 characters, or empty for an open hotspot
#endif
#ifndef APP_AP_FALLBACK_MS
#define APP_AP_FALLBACK_MS 300000 // station down this long opens the hotspot (if one is configured)
#endif
#ifndef APP_AP_CLOSE_DELAY_MS
#define APP_AP_CLOSE_DELAY_MS 60000
#endif
#ifndef APP_NTP_SYNC_MS
#define APP_NTP_SYNC_MS (3UL * 3600 * 1000) // SNTP re-sync interval
#endif
#ifndef APP_HTTP_TIMEOUT_MS
#define APP_HTTP_TIMEOUT_MS 8000 // connect timeout and longest silence inside a response
#endif

// ---------------------------------------------------------------- data task (all network I/O)
#ifndef APP_DATA_TASK_CORE
#define APP_DATA_TASK_CORE 0 // LVGL renders on core 1
#endif
#ifndef APP_DATA_TASK_PRIO
#define APP_DATA_TASK_PRIO 1 // below LVGL (2) and touch
#endif
#ifndef APP_DATA_TASK_STACK
#define APP_DATA_TASK_STACK (8 * 1024)
#endif

// ---------------------------------------------------------------- InfluxDB (own sensors)
#ifndef APP_INFLUX_POLL_S
#define APP_INFLUX_POLL_S 60 // live values
#endif
#ifndef APP_INFLUX_LIVE_RANGE
#define APP_INFLUX_LIVE_RANGE "-30d" // how far back last() looks for a metric's latest value
#endif
#ifndef APP_INFLUX_STATS_S
#define APP_INFLUX_STATS_S 300 // today's low / high per field
#endif
#ifndef APP_INFLUX_RETRY_S
#define APP_INFLUX_RETRY_S 30 // after a failed query
#endif
#ifndef APP_INFLUX_CHART_MAX_S
#define APP_INFLUX_CHART_MAX_S 1800 // a chart range is refreshed at least this often (30D: today's bar)
#endif
#ifndef APP_INFLUX_BACKFILL_S
// A chart gap whose data resumed less than this long ago is re-fetched on each refresh, since
// sensors may upload a backlog after an outage (pull-to-refresh retries every gap).
#define APP_INFLUX_BACKFILL_S 3600
#endif
// measurement, node tags and field names: AppSchema.h

// ---------------------------------------------------------------- device page, firmware update
#ifndef APP_PORTAL_OPEN_S
#define APP_PORTAL_OPEN_S 300 // the page (and its server) closes itself after this
#endif
#ifndef APP_PORTAL_MAX_TRIES
#define APP_PORTAL_MAX_TRIES 5 // wrong pairing codes before the page closes
#endif
#ifndef APP_PORTAL_UPLOAD_IDLE_MS
#define APP_PORTAL_UPLOAD_IDLE_MS 15000 // a firmware upload with no piece for this long is dropped
#endif
#ifndef APP_PORTAL_TASK_CORE
#define APP_PORTAL_TASK_CORE 0
#endif
#ifndef APP_PORTAL_TASK_PRIO
#define APP_PORTAL_TASK_PRIO 2
#endif
#ifndef APP_PORTAL_TASK_STACK
#define APP_PORTAL_TASK_STACK (6 * 1024)
#endif
#ifndef APP_OTA_CONFIRM_MS
#define APP_OTA_CONFIRM_MS 60000 // a new image is kept after Wi-Fi has been up this long
#endif
#ifndef APP_OTA_GIVEUP_MS
#define APP_OTA_GIVEUP_MS 600000 // not kept by then (since boot): back to the previous image
#endif
#ifndef APP_OTA_RESTART_DELAY_MS
#define APP_OTA_RESTART_DELAY_MS 1500 // "Restarting into ..." on screen before the restart
#endif

// ---------------------------------------------------------------- Open-Meteo (forecast, area air, place search)
#ifndef APP_OM_FORECAST_HOST
#define APP_OM_FORECAST_HOST "api.open-meteo.com"
#endif
#ifndef APP_OM_AIR_HOST
#define APP_OM_AIR_HOST "air-quality-api.open-meteo.com"
#endif
#ifndef APP_OM_GEO_HOST
#define APP_OM_GEO_HOST "geocoding-api.open-meteo.com"
#endif
#ifndef APP_OM_MODEL
#define APP_OM_MODEL "ecmwf_ifs"
#endif
#ifndef APP_OM_FORECAST_DAYS
#define APP_OM_FORECAST_DAYS 6
#endif
#ifndef APP_OM_AIR_DAYS
#define APP_OM_AIR_DAYS 5
#endif
#ifndef APP_OM_POLL_S
#define APP_OM_POLL_S 600
#endif
#ifndef APP_OM_RETRY_S
#define APP_OM_RETRY_S 60 // after a failed fetch
#endif
