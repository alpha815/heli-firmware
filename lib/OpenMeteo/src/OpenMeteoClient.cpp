/**
 * OpenMeteoClient.cpp
 * Open-Meteo URL building, filtered streaming JSON parse (PSRAM allocator) and result mapping.
 * Requests use timeformat=unixtime, so no date parsing is needed.
 **/
#include "OpenMeteoClient.h"

#include <ArduinoJson.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ARDUINO
#include <esp_heap_caps.h>
#endif

const char *omErrName(OmErr e)
{
  switch (e)
  {
  case OmErr::None: return "ok";
  case OmErr::BadArgs: return "bad arguments";
  case OmErr::Network: return "network";
  case OmErr::Http: return "http error";
  case OmErr::Api: return "api error";
  case OmErr::Parse: return "bad response";
  case OmErr::NoMemory: return "out of memory";
  }
  return "?";
}

// ---------------------------------------------------------------- JSON memory: PSRAM on the device

namespace
{
class PsramAllocator : public ArduinoJson::Allocator
{
public:
  void *allocate(size_t size) override
  {
#ifdef ARDUINO
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(size); // a board without PSRAM still works
#else
    return malloc(size);
#endif
  }
  void deallocate(void *p) override { free(p); }
  void *reallocate(void *p, size_t size) override
  {
#ifdef ARDUINO
    void *q = heap_caps_realloc(p, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return q ? q : realloc(p, size);
#else
    return realloc(p, size);
#endif
  }
};
PsramAllocator s_alloc;

float num(JsonVariantConst v) { return v.is<float>() ? v.as<float>() : NAN; }
int code(JsonVariantConst v) { return v.is<int>() ? v.as<int>() : -1; }
time_t when(JsonVariantConst v) { return v.is<int64_t>() ? (time_t)v.as<int64_t>() : 0; }

void copy_str(char *dst, size_t n, JsonVariantConst v)
{
  snprintf(dst, n, "%s", v.is<const char *>() ? v.as<const char *>() : "");
}

// One hourly variable into every step (arrays are walked once: indexing them is O(i)).
template <typename T, typename Conv>
void column(JsonObjectConst hourly, const char *key, OmHour *hours, uint16_t n, T OmHour::*field, Conv conv,
            T missing)
{
  uint16_t i = 0;
  for (JsonVariantConst v : hourly[key].as<JsonArrayConst>())
  {
    if (i >= n)
    {
      break;
    }
    hours[i++].*field = conv(v);
  }
  for (; i < n; i++)
  {
    hours[i].*field = missing;
  }
}

void read_hour(JsonObjectConst o, OmHour *h)
{
  h->t = when(o["time"]);
  h->temp = num(o["temperature_2m"]);
  h->feels = num(o["apparent_temperature"]);
  h->rh = num(o["relative_humidity_2m"]);
  h->pressure = num(o["pressure_msl"]);
  h->precip = num(o["precipitation"]);
  h->windKmh = num(o["wind_speed_10m"]);
  h->windDeg = num(o["wind_direction_10m"]);
  h->uv = num(o["uv_index"]);
  h->wmo = (int16_t)code(o["weather_code"]);
  h->pop = (int8_t)code(o["precipitation_probability"]);
  h->isDay = (int8_t)code(o["is_day"]);
}

const char kVars[] = "temperature_2m,relative_humidity_2m,apparent_temperature,is_day,precipitation,"
                     "weather_code,pressure_msl,wind_speed_10m,wind_direction_10m,uv_index";

const char kFilterForecast[] = "{\"latitude\":true,\"longitude\":true,\"elevation\":true,\"utc_offset_seconds\":true,"
                               "\"timezone\":true,\"current\":true,\"hourly\":true,\"daily\":true,"
                               "\"error\":true,\"reason\":true}";
const char kFilterAir[] = "{\"current\":true,\"hourly\":true,\"error\":true,\"reason\":true}";
const char kFilterGeo[] = "{\"results\":[{\"name\":true,\"admin1\":true,\"admin2\":true,\"country\":true,"
                          "\"timezone\":true,\"latitude\":true,\"longitude\":true,\"elevation\":true}],"
                          "\"error\":true,\"reason\":true}";

bool coords_ok(double lat, double lon)
{
  return lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180;
}
} // namespace

// ---------------------------------------------------------------- client

void OpenMeteoClient::begin(const OmConfig &cfg)
{
  snprintf(_forecastHost, sizeof(_forecastHost), "%s", cfg.forecastHost ? cfg.forecastHost : "");
  snprintf(_airHost, sizeof(_airHost), "%s", cfg.airHost ? cfg.airHost : "");
  snprintf(_geoHost, sizeof(_geoHost), "%s", cfg.geoHost ? cfg.geoHost : "");
  snprintf(_model, sizeof(_model), "%s", cfg.model ? cfg.model : "");
  snprintf(_lang, sizeof(_lang), "%s", cfg.language && cfg.language[0] ? cfg.language : "en");
  _forecastDays = cfg.forecastDays < 1 ? 1 : cfg.forecastDays > OM_DAYS_MAX ? OM_DAYS_MAX : cfg.forecastDays;
  _forecastHours = cfg.forecastHours > OM_HOURS_MAX ? OM_HOURS_MAX : cfg.forecastHours;
  const uint8_t airMax = OM_AIR_HOURS_MAX / 24;
  _airDays = cfg.airDays < 1 ? 1 : cfg.airDays > airMax ? airMax : cfg.airDays;
  _timeoutMs = cfg.timeoutMs ? cfg.timeoutMs : 8000;
}

template <typename Fill>
OmResult OpenMeteoClient::get(const char *filterJson, Fill fill)
{
  OmResult r;
  static const HttpHeader kHeaders[] = {{"Accept", "application/json"}};
  HttpRequest req;
  req.url = _url;
  req.headers = kHeaders;
  req.headerCount = 1;
  req.timeoutMs = _timeoutMs;

  r.net = _http.open(req);
  r.latencyMs = _http.headerMs();
  if (r.net != HttpErr::None)
  {
    r.err = OmErr::Network;
    snprintf(r.msg, sizeof(r.msg), "%s", httpErrName(r.net));
    r.totalMs = _http.elapsedMs();
    _http.close();
    return r;
  }
  r.http = _http.status();

  JsonDocument filter(&s_alloc);
  deserializeJson(filter, filterJson);
  JsonDocument doc(&s_alloc);
  const DeserializationError de = deserializeJson(doc, _http, DeserializationOption::Filter(filter));
  r.bytes = _http.bodyBytes();

  if (_http.error() != HttpErr::None)
  {
    r.net = _http.error();
    r.err = OmErr::Network;
    snprintf(r.msg, sizeof(r.msg), "%s", httpErrName(r.net));
  }
  else if (de == DeserializationError::NoMemory || doc.overflowed())
  {
    r.err = OmErr::NoMemory;
    snprintf(r.msg, sizeof(r.msg), "JSON document out of memory");
  }
  else if (!de && doc["error"] == true)
  {
    r.err = OmErr::Api;
    snprintf(r.msg, sizeof(r.msg), "%s", doc["reason"] | "error");
  }
  else if (r.http != 200)
  {
    r.err = OmErr::Http;
    snprintf(r.msg, sizeof(r.msg), "HTTP %d", r.http);
  }
  else if (de)
  {
    r.err = OmErr::Parse;
    snprintf(r.msg, sizeof(r.msg), "JSON: %s", de.c_str());
  }
  else
  {
    r.err = fill(doc.as<JsonObjectConst>(), r);
  }
  r.totalMs = _http.elapsedMs();
  _http.close();
  return r;
}

OmResult OpenMeteoClient::forecast(double lat, double lon, OmForecast *out)
{
  OmResult r;
  char model[48] = "", hours[32] = "";
  if (_model[0])
  {
    snprintf(model, sizeof(model), "&models=%s", _model);
  }
  if (_forecastHours)
  {
    snprintf(hours, sizeof(hours), "&forecast_hours=%u", (unsigned)_forecastHours);
  }
  const int len = snprintf(_url, sizeof(_url),
                           "http://%s/v1/forecast?latitude=%.5f&longitude=%.5f%s&current=%s"
                           "&hourly=%s,precipitation_probability&daily=sunrise,sunset&timezone=auto"
                           "&forecast_days=%u%s&timeformat=unixtime&wind_speed_unit=kmh",
                           _forecastHost, lat, lon, model, kVars, kVars, (unsigned)_forecastDays, hours);
  if (!out || !coords_ok(lat, lon) || len <= 0 || (size_t)len >= sizeof(_url))
  {
    r.err = OmErr::BadArgs;
    snprintf(r.msg, sizeof(r.msg), "bad coordinates or URL");
    return r;
  }

  return get(kFilterForecast, [out](JsonObjectConst root, OmResult &res) {
    JsonObjectConst hourly = root["hourly"];
    JsonArrayConst times = hourly["time"];
    if (times.isNull())
    {
      snprintf(res.msg, sizeof(res.msg), "no hourly data");
      return OmErr::Parse;
    }
    out->lat = root["latitude"] | NAN;
    out->lon = root["longitude"] | NAN;
    out->elevation = num(root["elevation"]);
    out->utcOffset = root["utc_offset_seconds"] | 0;
    copy_str(out->timezone, sizeof(out->timezone), root["timezone"]);
    read_hour(root["current"], &out->current);
    out->current.pop = -1;

    const uint16_t n = (uint16_t)(times.size() < OM_HOURS_MAX ? times.size() : OM_HOURS_MAX);
    out->nHours = n;
    OmHour *h = out->hourly;
    column<time_t>(hourly, "time", h, n, &OmHour::t, when, 0);
    column<float>(hourly, "temperature_2m", h, n, &OmHour::temp, num, NAN);
    column<float>(hourly, "apparent_temperature", h, n, &OmHour::feels, num, NAN);
    column<float>(hourly, "relative_humidity_2m", h, n, &OmHour::rh, num, NAN);
    column<float>(hourly, "pressure_msl", h, n, &OmHour::pressure, num, NAN);
    column<float>(hourly, "precipitation", h, n, &OmHour::precip, num, NAN);
    column<float>(hourly, "wind_speed_10m", h, n, &OmHour::windKmh, num, NAN);
    column<float>(hourly, "wind_direction_10m", h, n, &OmHour::windDeg, num, NAN);
    column<float>(hourly, "uv_index", h, n, &OmHour::uv, num, NAN);
    column<int16_t>(hourly, "weather_code", h, n, &OmHour::wmo, [](JsonVariantConst v) { return (int16_t)code(v); }, -1);
    column<int8_t>(hourly, "precipitation_probability", h, n, &OmHour::pop,
                   [](JsonVariantConst v) { return (int8_t)code(v); }, -1);
    column<int8_t>(hourly, "is_day", h, n, &OmHour::isDay, [](JsonVariantConst v) { return (int8_t)code(v); }, -1);

    JsonObjectConst daily = root["daily"];
    uint8_t d = 0;
    for (JsonVariantConst v : daily["time"].as<JsonArrayConst>())
    {
      if (d >= OM_DAYS_MAX)
      {
        break;
      }
      out->day[d++] = when(v);
    }
    out->nDays = d;
    uint8_t i = 0;
    for (JsonVariantConst v : daily["sunrise"].as<JsonArrayConst>())
    {
      if (i >= d)
      {
        break;
      }
      out->sunrise[i++] = when(v);
    }
    for (; i < d; i++)
    {
      out->sunrise[i] = 0;
    }
    i = 0;
    for (JsonVariantConst v : daily["sunset"].as<JsonArrayConst>())
    {
      if (i >= d)
      {
        break;
      }
      out->sunset[i++] = when(v);
    }
    for (; i < d; i++)
    {
      out->sunset[i] = 0;
    }
    return OmErr::None;
  });
}

OmResult OpenMeteoClient::airQuality(double lat, double lon, OmAir *out)
{
  OmResult r;
  const int len = snprintf(_url, sizeof(_url),
                           "http://%s/v1/air-quality?latitude=%.5f&longitude=%.5f"
                           "&current=pm2_5,european_aqi&hourly=pm2_5,european_aqi&timezone=auto"
                           "&forecast_days=%u&timeformat=unixtime",
                           _airHost, lat, lon, (unsigned)_airDays);
  if (!out || !coords_ok(lat, lon) || len <= 0 || (size_t)len >= sizeof(_url))
  {
    r.err = OmErr::BadArgs;
    snprintf(r.msg, sizeof(r.msg), "bad coordinates or URL");
    return r;
  }

  return get(kFilterAir, [out](JsonObjectConst root, OmResult &res) {
    JsonObjectConst hourly = root["hourly"];
    JsonArrayConst times = hourly["time"];
    if (times.isNull())
    {
      snprintf(res.msg, sizeof(res.msg), "no hourly data");
      return OmErr::Parse;
    }
    JsonObjectConst cur = root["current"];
    out->current.t = when(cur["time"]);
    out->current.pm25 = num(cur["pm2_5"]);
    out->current.eaqi = (int16_t)code(cur["european_aqi"]);

    const uint16_t n = (uint16_t)(times.size() < OM_AIR_HOURS_MAX ? times.size() : OM_AIR_HOURS_MAX);
    out->nHours = n;
    uint16_t i = 0;
    for (JsonVariantConst v : times)
    {
      if (i >= n)
      {
        break;
      }
      out->hourly[i++].t = when(v);
    }
    i = 0;
    for (JsonVariantConst v : hourly["pm2_5"].as<JsonArrayConst>())
    {
      if (i >= n)
      {
        break;
      }
      out->hourly[i++].pm25 = num(v);
    }
    for (; i < n; i++)
    {
      out->hourly[i].pm25 = NAN;
    }
    i = 0;
    for (JsonVariantConst v : hourly["european_aqi"].as<JsonArrayConst>())
    {
      if (i >= n)
      {
        break;
      }
      out->hourly[i++].eaqi = (int16_t)code(v);
    }
    for (; i < n; i++)
    {
      out->hourly[i].eaqi = -1;
    }
    return OmErr::None;
  });
}

OmResult OpenMeteoClient::geocode(const char *query, OmPlace *out, int max, int *n)
{
  OmResult r;
  if (n)
  {
    *n = 0;
  }
  char name[96 * 3];
  if (max > OM_PLACES_MAX)
  {
    max = OM_PLACES_MAX;
  }
  if (!query || !query[0] || !out || !n || max < 1 || !httpUrlEncode(query, name, sizeof(name)))
  {
    r.err = OmErr::BadArgs;
    snprintf(r.msg, sizeof(r.msg), "bad query");
    return r;
  }
  const int len = snprintf(_url, sizeof(_url), "http://%s/v1/search?name=%s&count=%d&language=%s&format=json",
                           _geoHost, name, max, _lang);
  if (len <= 0 || (size_t)len >= sizeof(_url))
  {
    r.err = OmErr::BadArgs;
    snprintf(r.msg, sizeof(r.msg), "query too long");
    return r;
  }

  return get(kFilterGeo, [out, max, n](JsonObjectConst root, OmResult &) {
    int k = 0;
    for (JsonObjectConst p : root["results"].as<JsonArrayConst>()) // no "results" key: no match
    {
      if (k >= max)
      {
        break;
      }
      OmPlace &o = out[k++];
      copy_str(o.name, sizeof(o.name), p["name"]);
      copy_str(o.admin2, sizeof(o.admin2), p["admin2"]);
      copy_str(o.admin1, sizeof(o.admin1), p["admin1"]);
      copy_str(o.country, sizeof(o.country), p["country"]);
      copy_str(o.timezone, sizeof(o.timezone), p["timezone"]);
      o.lat = p["latitude"] | NAN;
      o.lon = p["longitude"] | NAN;
      o.elevation = num(p["elevation"]);
    }
    *n = k;
    return OmErr::None;
  });
}
