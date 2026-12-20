/**
 * test_main.cpp (test_clients)
 * Device smoke test for the data clients: Wi-Fi, then real InfluxDB and Open-Meteo requests with
 * heap numbers. Needs a filled-in include/Secrets.h (see include/Secrets.example.h).
 * Run: pio test -e esp32-p4-evboard -f test_clients (replaces the app; reflash it afterwards).
 **/

#include <Arduino.h>
#include <ESPmDNS.h>
#include <WiFi.h>
#include "HttpTransport.h"
#include <esp_heap_caps.h>
#include <math.h>
#include <unity.h>

#include "AppDefaults.h"
#include "InfluxClient.h"
#include "OpenMeteoClient.h"
#include "Secrets.h"

static InfluxClient s_influx;
static OpenMeteoClient s_om;

static void heap(const char *when)
{
  printf("[heap] %-18s internal free %u (min %u, largest %u)  PSRAM free %u\n", when,
         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
         (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
         (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
         (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static void test_wifi(void)
{
  heap("before Wi-Fi");
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(APP_HOSTNAME);
  WiFi.begin(SECRET_WIFI_SSID, SECRET_WIFI_PASS);
  for (int i = 0; i < 300 && !WiFi.isConnected(); i++)
  {
    delay(100);
  }
  TEST_ASSERT_TRUE_MESSAGE(WiFi.isConnected(), "Wi-Fi did not connect in 30 s");
  printf("ip %s rssi %d\n", WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
  heap("Wi-Fi up");
}

// Reports how the InfluxDB host resolves: system resolver, then (for .local) the mDNS responder.
static void test_resolve(void)
{
  HttpUrl u;
  TEST_ASSERT_TRUE(httpParseUrl(SECRET_INFLUX_URL, &u));
  IPAddress ip;
  uint32_t t0 = millis();
  int ok = WiFi.hostByName(u.host, ip);
  printf("hostByName(%s): %d -> %s in %u ms\n", u.host, ok, ip.toString().c_str(), (unsigned)(millis() - t0));
  const size_t n = strlen(u.host);
  if (n > 6 && !strcmp(u.host + n - 6, ".local"))
  {
    char name[64];
    snprintf(name, sizeof(name), "%.*s", (int)(n - 6), u.host);
    t0 = millis();
    printf("MDNS.begin: %d\n", (int)MDNS.begin(APP_HOSTNAME));
    ip = MDNS.queryHost(name, 3000);
    printf("MDNS.queryHost(%s): %s in %u ms\n", name, ip.toString().c_str(), (unsigned)(millis() - t0));
    t0 = millis();
    ok = WiFi.hostByName(u.host, ip);
    printf("hostByName after MDNS.begin: %d -> %s in %u ms\n", ok, ip.toString().c_str(), (unsigned)(millis() - t0));
  }
}

static void test_influx_ping(void)
{
  InfluxConfig cfg;
  cfg.url = SECRET_INFLUX_URL;
  cfg.org = SECRET_INFLUX_ORG;
  cfg.token = SECRET_INFLUX_TOKEN;
  cfg.timeoutMs = APP_HTTP_TIMEOUT_MS;
  TEST_ASSERT_TRUE(s_influx.begin(cfg));
  const InfluxResult r = s_influx.ping(); // also resolves the host (.local through mDNS)
  printf("ping: %s http %d, %u ms '%s'\n", influxErrName(r.err), r.http, (unsigned)r.latencyMs, r.msg);
  TEST_ASSERT_TRUE_MESSAGE(r.ok(), r.msg);
}

struct LastRows
{
  int n = 0;
  float indoorT = NAN;
};
static bool on_last(const FluxRow &row, void *user)
{
  LastRows *a = (LastRows *)user;
  const char *loc = row.get("loc"), *field = row.get("_field");
  float v;
  if (loc && field && row.getFloat("_value", &v))
  {
    printf("  %-7s %-5s %g\n", loc, field, v);
    if (!strcmp(loc, "indoor") && !strcmp(field, "t"))
    {
      a->indoorT = v;
    }
  }
  a->n++;
  return true;
}

static void test_influx_last(void)
{
  char q[384];
  snprintf(q, sizeof(q),
           // fixed query: the app's queries live in AppSchema.h, which would pull in the GUI
           "from(bucket: \"%s\") |> range(start: %s) |> filter(fn: (r) => r._measurement == \"air\" and "
           "(r.loc == \"indoor\" or r.loc == \"outdoor\") and (r._field == \"t\" or r._field == \"rh\" or r._field == "
           "\"co2\" or r._field == \"pm25\")) |> last()",
           SECRET_INFLUX_BUCKET, APP_INFLUX_LIVE_RANGE);
  LastRows rows;
  const InfluxResult r = s_influx.query(q, on_last, &rows);
  printf("last(): %s http %d, %u rows, latency %u ms, total %u ms '%s'\n", influxErrName(r.err), r.http,
         (unsigned)r.rows, (unsigned)r.latencyMs, (unsigned)r.totalMs, r.msg);
  heap("after influx last");
  TEST_ASSERT_TRUE_MESSAGE(r.ok(), r.msg);
  TEST_ASSERT_GREATER_THAN(0, rows.n);
  TEST_ASSERT_FALSE(isnan(rows.indoorT));
}

static bool count_row(const FluxRow &, void *user)
{
  (*(uint32_t *)user)++;
  return true;
}

static void test_influx_stream(void)
{
  char q[192];
  snprintf(q, sizeof(q), "from(bucket: \"%s\") |> range(start: -1d) |> filter(fn: (r) => r._measurement == \"air\")",
           SECRET_INFLUX_BUCKET);
  uint32_t n = 0;
  const InfluxResult r = s_influx.query(q, count_row, &n);
  printf("1 day raw: %s, %u rows in %u ms\n", influxErrName(r.err), (unsigned)r.rows, (unsigned)r.totalMs);
  heap("after influx 1d raw");
  TEST_ASSERT_TRUE_MESSAGE(r.ok(), r.msg);
  TEST_ASSERT_GREATER_THAN(1000, n);
}

static void test_openmeteo(void)
{
  OmConfig cfg;
  cfg.forecastHost = APP_OM_FORECAST_HOST;
  cfg.airHost = APP_OM_AIR_HOST;
  cfg.geoHost = APP_OM_GEO_HOST;
  cfg.model = APP_OM_MODEL;
  cfg.forecastDays = APP_OM_FORECAST_DAYS;
  cfg.airDays = APP_OM_AIR_DAYS;
  cfg.timeoutMs = APP_HTTP_TIMEOUT_MS;
  s_om.begin(cfg);

  OmForecast *f = (OmForecast *)heap_caps_calloc(1, sizeof(OmForecast), MALLOC_CAP_SPIRAM);
  OmAir *a = (OmAir *)heap_caps_calloc(1, sizeof(OmAir), MALLOC_CAP_SPIRAM);
  TEST_ASSERT_NOT_NULL(f);
  TEST_ASSERT_NOT_NULL(a);

  OmResult r = s_om.forecast(APP_PLACE_LAT, APP_PLACE_LON, f);
  printf("forecast: %s http %d, %u B in %u ms; %u hours, %u days, now %.1f C wmo %d '%s'\n", omErrName(r.err), r.http,
         (unsigned)r.bytes, (unsigned)r.totalMs, f->nHours, f->nDays, f->current.temp, f->current.wmo, r.msg);
  heap("after forecast");
  TEST_ASSERT_TRUE_MESSAGE(r.ok(), r.msg);
  TEST_ASSERT_GREATER_OR_EQUAL(140, f->nHours);

  r = s_om.airQuality(APP_PLACE_LAT, APP_PLACE_LON, a);
  printf("air: %s, %u hours, pm2.5 %.1f eaqi %d '%s'\n", omErrName(r.err), a->nHours, a->current.pm25,
         a->current.eaqi, r.msg);
  TEST_ASSERT_TRUE_MESSAGE(r.ok(), r.msg);

  OmPlace places[8];
  int n = 0;
  r = s_om.geocode("London", places, 8, &n);
  printf("geocode: %s, %d places, first %s / %s\n", omErrName(r.err), n, n ? places[0].name : "-",
         n ? places[0].admin2 : "-");
  TEST_ASSERT_TRUE_MESSAGE(r.ok(), r.msg);
  TEST_ASSERT_GREATER_THAN(0, n);

  heap_caps_free(f);
  heap_caps_free(a);
  heap("end");
}

void setup()
{
  delay(2000); // let the test runner open the port
  UNITY_BEGIN();
  RUN_TEST(test_wifi);
  RUN_TEST(test_resolve);
  RUN_TEST(test_influx_ping);
  RUN_TEST(test_influx_last);
  RUN_TEST(test_influx_stream);
  RUN_TEST(test_openmeteo);
  UNITY_END();
}

void loop() { delay(1000); }
