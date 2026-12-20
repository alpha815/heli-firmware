/**
 * platform_esp32.c
 * GUI platform hooks on the JC8012P4A1: settings in NVS (place, time zone, setup flag, display,
 * units, week), backlight, clock, restart and factory reset. Wi-Fi, keys, portal and OTA hooks
 * live in src/app. SD card import and storage are not implemented.
 * All hooks run in the LVGL task with the lock held.
 **/
#include "platform.h"
#include "platform_hooks.h"
#include "AppDefaults.h"
#include "tz_table.h"
#include "display/esp_lcd_jc8012.h"

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "lvgl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *TAG = "platform";

/* ---------------------------------------------------------------- saved settings (NVS)
 * One key per setting: a version byte, then the struct. A record loads only if version and size
 * match, else the default is used (bump the version when a struct changes meaning). Unversioned
 * records (bare struct) load as version 1 and are rewritten in this format. */
#define NVS_NS "helia"
#define CFG_MAX 256                                             /* largest setting */

/* format versions */
#define V_TZ      1
#define V_PLACE   1
#define V_SETUP   1
#define V_DISPLAY 1
#define V_UNITS   1
#define V_WEEK    1

_Static_assert(sizeof(location_t) < CFG_MAX && sizeof(display_cfg_t) < CFG_MAX && sizeof(units_cfg_t) < CFG_MAX &&
                   sizeof(week_cfg_t) < CFG_MAX, "a setting is larger than CFG_MAX");

static bool cfg_read(const char *key, uint8_t ver, void *buf, size_t size)
{
    nvs_handle_t h;
    if (size + 1 > CFG_MAX || nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;  /* nothing saved yet */
    uint8_t rec[CFG_MAX];
    size_t n = sizeof(rec);
    const esp_err_t err = nvs_get_blob(h, key, rec, &n);
    nvs_close(h);
    if (err != ESP_OK) return false;
    if (n == size + 1 && rec[0] == ver) {
        memcpy(buf, rec + 1, size);
        return true;
    }
    if (n == size && ver == 1) {                                /* unversioned record */
        memcpy(buf, rec, size);
        return true;
    }
    ESP_LOGW(TAG, "saved '%s' is from another firmware (%u B, v%u): default used", key, (unsigned)n,
             (unsigned)(n ? rec[0] : 0));
    return false;
}

static void cfg_write(const char *key, uint8_t ver, const void *buf, size_t size)
{
    if (size + 1 > CFG_MAX) return;
    uint8_t rec[CFG_MAX], old[CFG_MAX];
    rec[0] = ver;
    memcpy(rec + 1, buf, size);
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        size_t n = sizeof(old);
        if (nvs_get_blob(h, key, old, &n) == ESP_OK && n == size + 1 && !memcmp(old, rec, n)) {
            nvs_close(h);                                       /* unchanged: no flash write */
            return;
        }
        err = nvs_set_blob(h, key, rec, size + 1);
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) ESP_LOGW(TAG, "saving '%s' failed: %s", key, esp_err_to_name(err));
}

/* ---------------------------------------------------------------- time zone */
static char s_tz[40];

static void tz_apply(const char *id)
{
    const tz_zone_t *z = id ? tz_find(id) : NULL;
    if (!z) z = tz_find(APP_TZ_DEFAULT);
    snprintf(s_tz, sizeof(s_tz), "%s", z->id);
    setenv("TZ", z->posix, 1);
    tzset();
}

static void place_load(void);
static void setup_load(void);
static void settings_load(void);

void platform_init(void)
{
    setup_load();
    char id[sizeof(s_tz)] = "";
    const bool tz_saved = cfg_read("tz", V_TZ, id, sizeof(id));
    id[sizeof(id) - 1] = '\0';
    tz_apply(tz_saved ? id : APP_TZ_DEFAULT);                   /* saved zone, else default */
    if (tz_saved) cfg_write("tz", V_TZ, s_tz, sizeof(s_tz));    /* rewrite in current format */
    place_load();
    settings_load();
    ESP_LOGI(TAG, "time zone %s", s_tz);
}

void tz_cfg_load(char *id, size_t n)
{
    if (!s_tz[0]) tz_apply(APP_TZ_DEFAULT);
    snprintf(id, n, "%s", s_tz);
}
void tz_cfg_save(const char *id)
{
    tz_apply(id);
    cfg_write("tz", V_TZ, s_tz, sizeof(s_tz));
}

/* ---------------------------------------------------------------- clock */
time_t platform_time(void)
{
    return time(NULL);
}

bool platform_time_synced(void)
{
    return time(NULL) > (time_t)APP_TIME_VALID_AFTER;           /* SNTP has answered */
}
const char *platform_time_server(void) { return APP_NTP_SERVER_1; }

/* ---------------------------------------------------------------- first start
 * Flag unset (new device or after factory reset): the GUI runs its setup flow, then calls
 * setup_set_done(). */
static bool s_setup_done;

static void setup_load(void)
{
    uint8_t v = 0;
    s_setup_done = cfg_read("setup", V_SETUP, &v, sizeof(v)) && v == 1;
    if (!s_setup_done) ESP_LOGI(TAG, "first start: setup not done yet");
}
bool setup_done(void) { return s_setup_done; }
void setup_set_done(void)
{
    const uint8_t v = 1;
    s_setup_done = true;
    cfg_write("setup", V_SETUP, &v, sizeof(v));
    ESP_LOGI(TAG, "setup done");
}

/* ---------------------------------------------------------------- Wi-Fi: src/app/App_Net.cpp */

/* ---------------------------------------------------------------- display */
static display_cfg_t s_display = {
    .brightness = 80,
    .timeout_s = 0,
    .auto_dim = false,
    .night_start_h = 22,
    .night_end_h = 7,
    .dim_brightness = 20,
    .night_clock = true,
    .night_tone = 0,
};
void display_cfg_load(display_cfg_t *out) { *out = s_display; }
void display_cfg_save(const display_cfg_t *cfg)
{
    s_display = *cfg;
    cfg_write("display", V_DISPLAY, cfg, sizeof(*cfg));
}
void display_set_backlight(uint8_t percent) { jc8012_lcd_set_brightness(percent > 100 ? 100 : percent); }

/* ---------------------------------------------------------------- units, your week */
static units_cfg_t s_units;                                     /* zero = metric, 24 h */
void units_cfg_load(units_cfg_t *out) { *out = s_units; }
void units_cfg_save(const units_cfg_t *cfg)
{
    s_units = *cfg;
    cfg_write("units", V_UNITS, cfg, sizeof(*cfg));
}

static week_cfg_t s_week = {0x7E, 510, 1080, 480, 870, 0};     /* Mon-Sat, 08:30-18:00, laundry 08:00-14:30 */
void week_cfg_load(week_cfg_t *out) { *out = s_week; }
void week_cfg_save(const week_cfg_t *cfg)
{
    s_week = *cfg;
    cfg_write("week", V_WEEK, cfg, sizeof(*cfg));
}

/* At boot: saved display, units and week, else the defaults above. */
static void settings_load(void)
{
    display_cfg_t d;
    units_cfg_t u;
    week_cfg_t w;
    const bool hd = cfg_read("display", V_DISPLAY, &d, sizeof(d));
    const bool hu = cfg_read("units", V_UNITS, &u, sizeof(u));
    const bool hw = cfg_read("week", V_WEEK, &w, sizeof(w));
    if (hd) s_display = d;
    if (hu) s_units = u;
    if (hw) s_week = w;
    ESP_LOGI(TAG, "settings: display %s (brightness %u %%), units %s, week %s", hd ? "saved" : "default",
             (unsigned)s_display.brightness, hu ? "saved" : "default", hw ? "saved" : "default");
}

/* ---------------------------------------------------------------- location (search: App_OpenMeteoClient) */
#ifdef APP_PLACE_NAME
static location_t s_loc = {APP_PLACE_NAME, APP_PLACE_DISTRICT, APP_PLACE_REGION, APP_PLACE_COUNTRY,
                           APP_PLACE_TZ, APP_PLACE_LAT, APP_PLACE_LON};
static bool s_loc_set = true;
#else
static location_t s_loc;          /* no default place: chosen in Settings > Location */
static bool s_loc_set = false;
#endif
static portMUX_TYPE s_loc_mux = portMUX_INITIALIZER_UNLOCKED;   /* read by the data task too */

bool location_cfg_load(location_t *out)
{
    portENTER_CRITICAL(&s_loc_mux);
    if (out) *out = s_loc;
    const bool set = s_loc_set;
    portEXIT_CRITICAL(&s_loc_mux);
    return set;
}
void location_cfg_save(const location_t *loc)
{
    portENTER_CRITICAL(&s_loc_mux);                             /* weather client picks it up within 1 s */
    s_loc = *loc;
    s_loc_set = true;
    portEXIT_CRITICAL(&s_loc_mux);
    cfg_write("place", V_PLACE, loc, sizeof(*loc));
    ESP_LOGI(TAG, "place saved: %s (%s), %.4f, %.4f", loc->name, loc->district, loc->lat, loc->lon);
}

/* At boot: saved place, else the default (APP_PLACE_*, if defined). */
static void place_load(void)
{
    location_t l;
    if (!cfg_read("place", V_PLACE, &l, sizeof(l))) return;
    cfg_write("place", V_PLACE, &l, sizeof(l));                 /* rewrite in current format */
    l.name[sizeof(l.name) - 1] = l.district[sizeof(l.district) - 1] = '\0';
    portENTER_CRITICAL(&s_loc_mux);
    s_loc = l;
    s_loc_set = true;
    portEXIT_CRITICAL(&s_loc_mux);
    ESP_LOGI(TAG, "saved place: %s (%s)", l.name, l.district);
}

/* ---------------------------------------------------------------- keys
 * keys_saved() is in App_Config. SD card import is not implemented: keys_sd_import() always
 * reports KEYS_SD_NO_CARD; keys_sd_path() is only the file name shown in the GUI. */
const char *keys_sd_path(void) { return "secrets.txt"; }

static struct { keys_sd_cb_t cb; void *user; } s_sd;
static void sd_done(lv_timer_t *t)
{
    (void)t;
    s_sd.cb(KEYS_SD_NO_CARD, 0, s_sd.user);
}
esp_err_t keys_sd_import(keys_sd_cb_t cb, void *user)
{
    s_sd.cb = cb; s_sd.user = user;
    lv_timer_set_repeat_count(lv_timer_create(sd_done, 900, NULL), 1);
    return ESP_OK;
}

/* keys_portal_start / keys_portal_stop: App_Portal. ota_get_status / ota_dismiss: App_Ota. */

/* ---------------------------------------------------------------- system */
void platform_restart(void)
{
    ESP_LOGW(TAG, "restart");
    esp_restart();
}

void platform_factory_reset(void)
{
    ESP_LOGW(TAG, "factory reset: erasing NVS");
    const esp_err_t err = nvs_flash_erase();                    /* de-initializes it first */
    if (err != ESP_OK) ESP_LOGE(TAG, "factory reset: NVS erase failed: %s", esp_err_to_name(err));
    else ESP_LOGW(TAG, "factory reset: NVS erased, restarting into setup");
    esp_restart();                                              /* backlight goes off first (jc8012 driver) */
}

/* ---------------------------------------------------------------- storage (none mounted) */
int storage_get_info(storage_info_t *out, int max)
{
    (void)out; (void)max;
    return 0;
}
