/**
 * App_OpenMeteoClient.cpp
 * weather_model.h and the place search over lib/OpenMeteo.
 **/

#include "App_OpenMeteoClient.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <math.h>
#include <string.h>

#include "AppDefaults.h"
#include "App_DataTask.h"
#include "App_Net.h"
#include "OpenMeteoClient.h"
#include "platform_hooks.h"
#include "weather_model.h"

static const char *TAG = "weather";

static OpenMeteoClient s_om;

// Data task only.
static OmForecast *s_fc;     // PSRAM
static OmAir *s_air;         // PSRAM
static wx_snapshot_t *s_build; // PSRAM: the next snapshot, built here and then swapped in
static location_t s_place;   // the place the data is for
static bool s_placeKnown;
static time_t s_nextFetch;   // 0 = fetch now
static volatile float s_elevation = NAN; // m, of the current place's forecast cell
static OmPlace s_places[LOC_RESULTS_MAX];
static location_t s_locs[LOC_RESULTS_MAX];

// Shared with the GUI thread, under s_lock.
static SemaphoreHandle_t s_lock;
static wx_snapshot_t *s_snap; // PSRAM, published
static double s_snapLat, s_snapLon; // the place s_snap is for
static time_t s_lastOk;
static char s_lastError[64];

// Place search request (GUI thread -> data task), under s_mux.
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static struct
{
  bool pending;
  char query[64];
  location_search_cb_t cb;
  void *user;
} s_search;

// ---------------------------------------------------------------- mapping (weather_model.h)

// WMO weather code -> OWM condition id (the GUI's icons and themes).
static uint16_t owm_id(int wmo)
{
  switch (wmo)
  {
  case 0: return 800;
  case 1: return 801;
  case 2: return 802;
  case 3: return 804;
  case 45: case 48: return 741;
  case 51: case 53: case 55: case 56: case 57: return 300;
  case 61: case 80: return 500;
  case 63: case 81: return 501;
  case 65: case 82: return 502;
  case 66: case 67: return 511;
  case 71: case 77: case 85: return 600;
  case 73: return 601;
  case 75: case 86: return 602;
  case 95: return 211;
  case 96: case 99: return 202;
  default: return 804;
  }
}

static const char *wmo_text(int wmo)
{
  switch (wmo)
  {
  case 0: return "Clear";
  case 1: return "Mainly clear";
  case 2: return "Partly cloudy";
  case 3: return "Overcast";
  case 45: return "Fog";
  case 48: return "Freezing fog";
  case 51: return "Light drizzle";
  case 53: return "Drizzle";
  case 55: return "Heavy drizzle";
  case 56: case 57: return "Freezing drizzle";
  case 61: return "Light rain";
  case 63: return "Rain";
  case 65: return "Heavy rain";
  case 66: case 67: return "Freezing rain";
  case 71: return "Light snow";
  case 73: return "Snow";
  case 75: return "Heavy snow";
  case 77: return "Snow grains";
  case 80: return "Light showers";
  case 81: return "Showers";
  case 82: return "Heavy showers";
  case 85: case 86: return "Snow showers";
  case 95: return "Thunderstorm";
  case 96: case 99: return "Thunderstorm with hail";
  default: return "Cloudy";
  }
}

// European AQI bands 0-20-40-60-80-100+ -> 1..5 (Good .. Very poor); 0 = none.
static uint8_t eaqi_level(int eaqi)
{
  if (eaqi < 0)
  {
    return 0;
  }
  return eaqi <= 20 ? 1 : eaqi <= 40 ? 2 : eaqi <= 60 ? 3 : eaqi <= 80 ? 4 : 5;
}

static uint8_t pct(float v) { return isfinite(v) ? (uint8_t)lroundf(fminf(100, fmaxf(0, v))) : 0; }

static void fill_slot(wx_slot_t *s, const OmHour &h)
{
  s->dt = h.t;
  s->temp = h.temp;
  s->feels = h.feels;
  s->pressure = h.pressure;
  s->cond_id = owm_id(h.wmo);
  s->pop = h.pop < 0 ? 0 : (uint8_t)h.pop;
  s->rain_mm = isfinite(h.precip) ? h.precip : 0;
  s->wind_kmh = isfinite(h.windKmh) ? h.windKmh : 0;
  s->wind_deg = isfinite(h.windDeg) ? (uint16_t)(lroundf(h.windDeg) % 360) : 0;
  s->hum = pct(h.rh);
  s->day = h.isDay == 1;
  s->uv = h.uv; // NAN: the model has none
  s->aqi = 0;
  s->pm25 = NAN;
}

static void build(wx_snapshot_t *w, time_t now, bool airOk)
{
  memset(w, 0, sizeof(*w));
  w->ok = true;
  w->updated = now;
  snprintf(w->place, sizeof(w->place), "%s", s_place.name);
  w->utc_offset_s = s_fc->utcOffset;

  w->n_sun = s_fc->nDays < WX_SUN_DAYS ? s_fc->nDays : WX_SUN_DAYS;
  for (int k = 0; k < w->n_sun; k++)
  {
    w->sun[k].rise = s_fc->sunrise[k];
    w->sun[k].set = s_fc->sunset[k];
  }
  w->sunrise = w->n_sun ? w->sun[0].rise : 0;
  w->sunset = w->n_sun ? w->sun[0].set : 0;

  fill_slot(&w->now, s_fc->current);
  w->now.pop = 0;
  snprintf(w->cond_text, sizeof(w->cond_text), "%s", wmo_text(s_fc->current.wmo));

  // Hourly steps from the next whole hour on; the area air joined by hour.
  for (uint16_t i = 0; i < s_fc->nHours && w->n < WX_SLOTS_MAX; i++)
  {
    const OmHour &h = s_fc->hourly[i];
    if (h.t <= now)
    {
      continue;
    }
    wx_slot_t *s = &w->slot[w->n++];
    fill_slot(s, h);
    if (airOk && s_air->nHours)
    {
      const time_t d = h.t - s_air->hourly[0].t;
      const long k = d >= 0 && d % 3600 == 0 ? (long)(d / 3600) : -1;
      if (k >= 0 && k < s_air->nHours && s_air->hourly[k].t == h.t)
      {
        s->aqi = eaqi_level(s_air->hourly[k].eaqi);
        s->pm25 = s_air->hourly[k].pm25;
      }
    }
  }

  w->air.ok = airOk && s_air->current.eaqi >= 0;
  w->air.aqi = airOk ? eaqi_level(s_air->current.eaqi) : 0;
  w->air.pm25 = airOk ? s_air->current.pm25 : NAN;
}

// ---------------------------------------------------------------- data task

static void set_error(const char *what, const OmResult &r)
{
  xSemaphoreTake(s_lock, portMAX_DELAY);
  if (r.err == OmErr::Network)
  {
    snprintf(s_lastError, sizeof(s_lastError), "No answer from %s", what);
  }
  else
  {
    snprintf(s_lastError, sizeof(s_lastError), "%s: %s", what, r.msg[0] ? r.msg : omErrName(r.err));
  }
  xSemaphoreGive(s_lock);
}

// Marks a server request in flight for data_busy() (the status bar spinner).
struct BusyScope
{
  BusyScope() { App_DataTask_BusyBegin(); }
  ~BusyScope() { App_DataTask_BusyEnd(); }
};

static void run_search(void)
{
  char query[64];
  location_search_cb_t cb;
  void *user;
  portENTER_CRITICAL(&s_mux);
  const bool pending = s_search.pending;
  memcpy(query, s_search.query, sizeof(query));
  cb = s_search.cb;
  user = s_search.user;
  s_search.pending = false;
  portEXIT_CRITICAL(&s_mux);
  if (!pending)
  {
    return;
  }

  int n = -1;
  if (App_Net_IsUp())
  {
    int found = 0;
    BusyScope busy;
    const OmResult r = s_om.geocode(query, s_places, LOC_RESULTS_MAX, &found);
    ESP_LOGI(TAG, "search '%s': %s, %d places, %u ms", query, omErrName(r.err), found, (unsigned)r.totalMs);
    if (r.ok())
    {
      n = found;
      for (int i = 0; i < n; i++)
      {
        location_t &l = s_locs[i];
        const OmPlace &p = s_places[i];
        snprintf(l.name, sizeof(l.name), "%s", p.name);
        snprintf(l.district, sizeof(l.district), "%s", p.admin2);
        snprintf(l.region, sizeof(l.region), "%s", p.admin1);
        snprintf(l.country, sizeof(l.country), "%s", p.country);
        snprintf(l.tz, sizeof(l.tz), "%s", p.timezone);
        l.lat = p.lat;
        l.lon = p.lon;
      }
    }
  }
  cb(n >= 0 ? s_locs : nullptr, n, user);
}

// ESP_OK once the forecast is in; an air-quality failure is only reported in last_error.
static esp_err_t fetch(time_t now)
{
  BusyScope busy; // to the end: the GUI takes the new snapshot when busy drops
  OmResult r = s_om.forecast(s_place.lat, s_place.lon, s_fc);
  if (!r.ok())
  {
    ESP_LOGW(TAG, "forecast: %s '%s' (%u ms)", omErrName(r.err), r.msg, (unsigned)r.totalMs);
    set_error("forecast", r);
    s_nextFetch = now + APP_OM_RETRY_S;
    return r.err == OmErr::Network ? ESP_ERR_TIMEOUT : ESP_FAIL;
  }
  const uint32_t fcMs = r.totalMs;
  const OmResult ra = s_om.airQuality(s_place.lat, s_place.lon, s_air);
  if (!ra.ok())
  {
    ESP_LOGW(TAG, "air: %s '%s'", omErrName(ra.err), ra.msg);
  }

  build(s_build, now, ra.ok());
  xSemaphoreTake(s_lock, portMAX_DELAY);
  wx_snapshot_t *t = s_snap; // swap: the GUI reads the new one from now on
  s_snap = s_build;
  s_build = t;
  s_snapLat = s_place.lat;
  s_snapLon = s_place.lon;
  s_elevation = s_fc->elevation;
  s_lastOk = now;
  if (ra.ok())
  {
    s_lastError[0] = '\0';
  }
  else
  {
    snprintf(s_lastError, sizeof(s_lastError), "Area air: %s", ra.err == OmErr::Network ? "no answer" : ra.msg);
  }
  xSemaphoreGive(s_lock);

  s_nextFetch = now + APP_OM_POLL_S;
  ESP_LOGI(TAG, "%s: %u slots, now %.1f C '%s', area AQI %u; forecast %u B %u ms, air %u ms", s_place.name,
           s_snap->n, s_snap->now.temp, s_snap->cond_text, s_snap->air.aqi, (unsigned)r.bytes, (unsigned)fcMs,
           (unsigned)ra.totalMs);
  return ESP_OK;
}

esp_err_t App_OpenMeteoClient_Service(time_t now, bool force)
{
  if (!s_fc)
  {
    return ESP_ERR_INVALID_STATE;
  }
  run_search(); // interactive: before any poll

  location_t loc;
  if (!location_cfg_load(&loc))
  {
    s_placeKnown = false;
    return ESP_OK; // nothing to fetch
  }
  if (!s_placeKnown || loc.lat != s_place.lat || loc.lon != s_place.lon)
  {
    s_place = loc;
    s_placeKnown = true;
    s_nextFetch = 0; // a new place: fetch at once
    s_elevation = NAN;
  }
  if (force)
  {
    s_nextFetch = 0;
  }
  if (now < s_nextFetch)
  {
    return ESP_OK;
  }
  // The slots start at the next whole hour: that needs the real time.
  if (!App_Net_IsUp() || !App_Net_TimeValid())
  {
    return force ? ESP_ERR_INVALID_STATE : ESP_OK; // fetched as soon as both are there
  }
  return fetch(now);
}

esp_err_t App_OpenMeteoClient_Init(void)
{
  s_fc = (OmForecast *)heap_caps_calloc(1, sizeof(OmForecast), MALLOC_CAP_SPIRAM);
  s_air = (OmAir *)heap_caps_calloc(1, sizeof(OmAir), MALLOC_CAP_SPIRAM);
  s_snap = (wx_snapshot_t *)heap_caps_calloc(1, sizeof(wx_snapshot_t), MALLOC_CAP_SPIRAM);
  s_build = (wx_snapshot_t *)heap_caps_calloc(1, sizeof(wx_snapshot_t), MALLOC_CAP_SPIRAM);
  s_lock = xSemaphoreCreateMutex();
  if (!s_fc || !s_air || !s_snap || !s_build || !s_lock)
  {
    ESP_LOGE(TAG, "out of memory");
    return ESP_ERR_NO_MEM;
  }

  OmConfig cfg;
  cfg.forecastHost = APP_OM_FORECAST_HOST;
  cfg.airHost = APP_OM_AIR_HOST;
  cfg.geoHost = APP_OM_GEO_HOST;
  cfg.model = APP_OM_MODEL;
  cfg.forecastDays = APP_OM_FORECAST_DAYS;
  cfg.forecastHours = WX_SLOTS_MAX + 1; // from the current hour: the GUI's slots start at the next one
  cfg.airDays = APP_OM_AIR_DAYS;
  cfg.timeoutMs = APP_HTTP_TIMEOUT_MS;
  s_om.begin(cfg);
  return ESP_OK;
}

// ---------------------------------------------------------------- GUI side (weather_model.h, platform_hooks.h)

esp_err_t weather_get(wx_snapshot_t *out)
{
  if (!s_lock)
  {
    memset(out, 0, sizeof(*out));
    return ESP_OK;
  }
  // Only return data for the currently saved place; after a change, ok = false until it arrives.
  location_t loc;
  const bool placeSet = location_cfg_load(&loc);
  xSemaphoreTake(s_lock, portMAX_DELAY);
  const bool same = placeSet && s_snap->ok && loc.lat == s_snapLat && loc.lon == s_snapLon;
  if (same)
  {
    memcpy(out, s_snap, sizeof(*out));
  }
  xSemaphoreGive(s_lock);
  if (!same)
  {
    memset(out, 0, sizeof(*out)); // ok = false: no forecast (yet) for this place
  }
  return ESP_OK;
}

void weather_get_status(wx_status_t *out)
{
  memset(out, 0, sizeof(*out));
  snprintf(out->provider, sizeof(out->provider), "Open-Meteo");
  snprintf(out->host, sizeof(out->host), "%s", APP_OM_FORECAST_HOST);
  out->place_set = location_cfg_load(nullptr);
  out->poll_s = APP_OM_POLL_S;
  if (s_lock)
  {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    out->last_ok = s_lastOk;
    snprintf(out->last_error, sizeof(out->last_error), "%s", s_lastError);
    location_t loc;
    if (location_cfg_load(&loc) && (loc.lat != s_snapLat || loc.lon != s_snapLon))
    {
      out->last_ok = 0; // the last fetch was for another place
    }
    xSemaphoreGive(s_lock);
  }
  if (!out->place_set)
  {
    snprintf(out->last_error, sizeof(out->last_error), "No place chosen");
  }
  else if (!out->last_ok && !out->last_error[0] && !App_Net_IsUp())
  {
    snprintf(out->last_error, sizeof(out->last_error), "No network yet");
  }
}

esp_err_t location_search_async(const char *query, location_search_cb_t cb, void *user)
{
  if (!App_Net_IsUp())
  {
    return ESP_ERR_INVALID_STATE;
  }
  if (!query || !query[0] || !cb)
  {
    return ESP_ERR_INVALID_ARG;
  }
  portENTER_CRITICAL(&s_mux);
  const bool busy = s_search.pending;
  if (!busy)
  {
    s_search.pending = true;
    strlcpy(s_search.query, query, sizeof(s_search.query)); // no snprintf inside a critical section
    s_search.cb = cb;
    s_search.user = user;
  }
  portEXIT_CRITICAL(&s_mux);
  if (busy)
  {
    return ESP_FAIL; // one search at a time
  }
  App_DataTask_Wake();
  return ESP_OK;
}

float App_OpenMeteoClient_Elevation(void)
{
  return s_elevation;
}
