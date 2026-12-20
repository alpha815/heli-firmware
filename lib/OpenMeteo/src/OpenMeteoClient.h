/**
 * OpenMeteoClient.h
 * Open-Meteo forecast, air quality (CAMS) and place search over plain http (no API key).
 * Responses are filtered and parsed from the stream with ArduinoJson (document in PSRAM on the
 * device). Not thread-safe; ~2 KB of buffers, so make an instance static.
 * Open-Meteo data is CC BY 4.0 and must be credited to Open-Meteo where it is shown.
 **/
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "HttpTransport.h"
#include "OpenMeteoTypes.h"

struct OmConfig
{
  const char *forecastHost = "api.open-meteo.com";
  const char *airHost = "air-quality-api.open-meteo.com";
  const char *geoHost = "geocoding-api.open-meteo.com";
  const char *model = "ecmwf_ifs"; // "" = Open-Meteo's best match
  uint8_t forecastDays = 6;        // days of sunrise / sunset (and of hourly data if forecastHours = 0)
  uint16_t forecastHours = 144;    // hourly steps from the current hour; 0 = whole days from local midnight
  uint8_t airDays = 5;
  const char *language = "en"; // place names
  uint32_t timeoutMs = 8000;
};

enum class OmErr : uint8_t
{
  None,
  BadArgs,  // coordinates out of range, empty query, URL too long
  Network,  // see OmResult::net
  Http,     // unexpected status without an Open-Meteo error body
  Api,      // Open-Meteo answered {"error": true, "reason": ...}
  Parse,    // not the JSON expected
  NoMemory, // the JSON document could not grow
};
const char *omErrName(OmErr e); // short name for logs

struct OmResult
{
  OmErr err = OmErr::None;
  HttpErr net = HttpErr::None;
  int http = 0;           // HTTP status, 0 if none arrived
  uint32_t latencyMs = 0; // until the response headers
  uint32_t totalMs = 0;
  size_t bytes = 0;       // response body size
  char msg[64] = "";      // error detail
  bool ok() const { return err == OmErr::None; }
};

class OpenMeteoClient
{
public:
  void begin(const OmConfig &cfg); // copies the strings

  // /v1/forecast: current, hourly from the current hour, daily sunrise/sunset.
  OmResult forecast(double lat, double lon, OmForecast *out);
  // /v1/air-quality: pm2_5 and european_aqi, current and hourly.
  OmResult airQuality(double lat, double lon, OmAir *out);
  // /v1/search: place name to coordinates, admin areas and time zone.
  // Up to max places (<= OM_PLACES_MAX) into out; *n = how many (0 = no match, not an error).
  OmResult geocode(const char *query, OmPlace *out, int max, int *n);

private:
  template <typename Fill>
  OmResult get(const char *filterJson, Fill fill);

  char _forecastHost[64] = "";
  char _airHost[64] = "";
  char _geoHost[64] = "";
  char _model[32] = "";
  char _lang[8] = "en";
  uint8_t _forecastDays = 6;
  uint16_t _forecastHours = 144;
  uint8_t _airDays = 5;
  uint32_t _timeoutMs = 8000;
  char _url[768];
  HttpTransport _http;
};
