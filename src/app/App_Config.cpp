/**
 * App_Config.cpp
 * Per-install settings in NVS; the only reader of include/Secrets.h.
 * Without Secrets.h (or with APP_USE_SECRETS=0) all defaults are empty and the device is set up
 * on screen (Wi-Fi) and from the device page (database). Values are shared under s_mux.
 **/

#include "App_Config.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <nvs.h>
#include "platform_hooks.h"
#include <stdio.h>
#include <string.h>

#include "AppDefaults.h" // APP_USE_SECRETS

#if APP_USE_SECRETS && __has_include("Secrets.h")
#include "Secrets.h"
#define DEFAULTS_FROM "Secrets.h"
#else
#define SECRET_WIFI_SSID ""
#define SECRET_WIFI_PASS ""
#define SECRET_INFLUX_URL ""
#define SECRET_INFLUX_ORG ""
#define SECRET_INFLUX_BUCKET ""
#define SECRET_INFLUX_TOKEN ""
#define DEFAULTS_FROM "none"
#endif

static const char *TAG = "config";

// NVS namespace (shared with platform_esp32.c); one key per record.
#define NVS_NS "helia"
#define V_WIFI 1
#define V_INFLUX 1
#define V_TOKEN 1

struct Token
{
  char v[128];
};

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static App_WifiCfg s_wifi;
static App_InfluxCfg s_influx;
static Token s_token;
static volatile uint32_t s_influxGen = 1;

// A default longer than its field is a build error rather than a silent truncation.
#define FITS(lit, field) static_assert(sizeof(lit) <= sizeof(field), #lit " is too long")
FITS(SECRET_WIFI_SSID, s_wifi.ssid);
FITS(SECRET_WIFI_PASS, s_wifi.pass);
FITS(SECRET_INFLUX_URL, s_influx.url);
FITS(SECRET_INFLUX_ORG, s_influx.org);
FITS(SECRET_INFLUX_BUCKET, s_influx.bucket);
FITS(SECRET_INFLUX_TOKEN, s_token.v);
#undef FITS

// ---------------------------------------------------------------- records
#define REC_MAX 256 // largest record, version byte included
static_assert(1 + sizeof(Token) <= REC_MAX && 1 + sizeof(App_InfluxCfg) <= REC_MAX, "REC_MAX too small");

bool App_Config_LoadRec(const char *key, uint8_t ver, void *buf, size_t size)
{
  if (size + 1 > REC_MAX)
  {
    return false;
  }
  nvs_handle_t h;
  if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK)
  {
    return false; // nothing saved yet
  }
  uint8_t rec[REC_MAX];
  size_t n = sizeof(rec);
  const esp_err_t err = nvs_get_blob(h, key, rec, &n);
  nvs_close(h);
  const bool ok = err == ESP_OK && n == size + 1 && rec[0] == ver;
  if (ok)
  {
    memcpy(buf, rec + 1, size);
  }
  else if (err == ESP_OK)
  {
    ESP_LOGW(TAG, "saved '%s' is from another firmware: default used", key);
  }
  memset(rec, 0, sizeof(rec)); // may hold a password or the token
  return ok;
}

bool App_Config_SaveRec(const char *key, uint8_t ver, const void *buf, size_t size)
{
  uint8_t rec[REC_MAX];
  if (size + 1 > sizeof(rec))
  {
    return false;
  }
  rec[0] = ver;
  memcpy(rec + 1, buf, size);
  nvs_handle_t h;
  esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
  if (err == ESP_OK)
  {
    err = nvs_set_blob(h, key, rec, size + 1);
    if (err == ESP_OK)
    {
      err = nvs_commit(h);
    }
    nvs_close(h);
  }
  memset(rec, 0, sizeof(rec));
  if (err != ESP_OK)
  {
    ESP_LOGW(TAG, "saving '%s' failed: %s", key, esp_err_to_name(err));
  }
  return err == ESP_OK;
}

template <typename T> static void terminate(T &s) { s[sizeof(s) - 1] = '\0'; }

// ---------------------------------------------------------------- init
esp_err_t App_Config_Init(void)
{
  App_WifiCfg w = {};
  const bool wSaved = App_Config_LoadRec("wifi", V_WIFI, &w, sizeof(w));
  if (!wSaved)
  {
    snprintf(w.ssid, sizeof(w.ssid), "%s", SECRET_WIFI_SSID);
    snprintf(w.pass, sizeof(w.pass), "%s", SECRET_WIFI_PASS);
  }
  terminate(w.ssid);
  terminate(w.pass);

  App_InfluxCfg db = {};
  const bool dbSaved = App_Config_LoadRec("influx", V_INFLUX, &db, sizeof(db));
  if (!dbSaved)
  {
    snprintf(db.url, sizeof(db.url), "%s", SECRET_INFLUX_URL);
    snprintf(db.org, sizeof(db.org), "%s", SECRET_INFLUX_ORG);
    snprintf(db.bucket, sizeof(db.bucket), "%s", SECRET_INFLUX_BUCKET);
  }
  terminate(db.url);
  terminate(db.org);
  terminate(db.bucket);

  Token t = {};
  const bool tSaved = App_Config_LoadRec("token", V_TOKEN, &t, sizeof(t));
  if (!tSaved)
  {
    snprintf(t.v, sizeof(t.v), "%s", SECRET_INFLUX_TOKEN);
  }
  terminate(t.v);

  portENTER_CRITICAL(&s_mux);
  s_wifi = w;
  s_influx = db;
  s_token = t;
  portEXIT_CRITICAL(&s_mux);

  // The Wi-Fi password and the token are never logged.
  ESP_LOGI(TAG, "factory defaults: %s", DEFAULTS_FROM);
  ESP_LOGI(TAG, "wifi '%s'%s (%s); influx %s org '%s' bucket '%s' (%s), token %s (%s)", w.ssid,
           w.ssid[0] ? "" : " (none)", wSaved ? "saved" : "default", db.url[0] ? db.url : "(none)", db.org,
           db.bucket, dbSaved ? "saved" : "default", t.v[0] ? "set" : "missing", tSaved ? "saved" : "default");
  memset(&w, 0, sizeof(w));
  memset(&t, 0, sizeof(t));
  return ESP_OK;
}

// ---------------------------------------------------------------- Wi-Fi
void App_Config_Wifi(App_WifiCfg *out)
{
  portENTER_CRITICAL(&s_mux);
  *out = s_wifi;
  portEXIT_CRITICAL(&s_mux);
}

bool App_Config_SaveWifi(const char *ssid, const char *pass)
{
  App_WifiCfg w = {};
  snprintf(w.ssid, sizeof(w.ssid), "%s", ssid ? ssid : "");
  snprintf(w.pass, sizeof(w.pass), "%s", pass ? pass : "");
  const bool ok = App_Config_SaveRec("wifi", V_WIFI, &w, sizeof(w));
  if (ok)
  {
    portENTER_CRITICAL(&s_mux);
    s_wifi = w;
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGI(TAG, "wifi saved: '%s'%s", w.ssid, w.ssid[0] ? "" : " (none)");
  }
  memset(&w, 0, sizeof(w));
  return ok;
}

// ---------------------------------------------------------------- database
void App_Config_Influx(App_InfluxCfg *out)
{
  portENTER_CRITICAL(&s_mux);
  *out = s_influx;
  portEXIT_CRITICAL(&s_mux);
}

uint32_t App_Config_InfluxGen(void) { return s_influxGen; }

bool App_Config_SaveInflux(const App_InfluxCfg *cfg, const char *token)
{
  App_InfluxCfg db = {};
  if (cfg)
  {
    db = *cfg;
    terminate(db.url);
    terminate(db.org);
    terminate(db.bucket);
  }
  Token t = {};
  if (token)
  {
    if (strlen(token) >= sizeof(t.v))
    {
      return false;
    }
    snprintf(t.v, sizeof(t.v), "%s", token);
  }
  bool ok = true;
  if (cfg)
  {
    ok = App_Config_SaveRec("influx", V_INFLUX, &db, sizeof(db));
  }
  if (ok && token)
  {
    ok = App_Config_SaveRec("token", V_TOKEN, &t, sizeof(t));
  }
  if (ok)
  {
    portENTER_CRITICAL(&s_mux);
    if (cfg)
    {
      s_influx = db;
    }
    if (token)
    {
      s_token = t;
    }
    s_influxGen = s_influxGen + 1;
    portEXIT_CRITICAL(&s_mux);
    if (cfg)
    {
      ESP_LOGI(TAG, "database saved: %s org '%s' bucket '%s'", db.url, db.org, db.bucket);
    }
    if (token)
    {
      ESP_LOGI(TAG, "token saved (%s)", t.v[0] ? "set" : "cleared");
    }
  }
  memset(&t, 0, sizeof(t));
  return ok;
}

bool App_Config_HasInfluxToken(void)
{
  portENTER_CRITICAL(&s_mux);
  const bool set = s_token.v[0] != '\0';
  portEXIT_CRITICAL(&s_mux);
  return set;
}

bool App_Config_InfluxToken(char *out, size_t n)
{
  bool ok = false;
  portENTER_CRITICAL(&s_mux);
  const size_t len = strlen(s_token.v);
  if (out && len && len < n)
  {
    memcpy(out, s_token.v, len + 1);
    ok = true;
  }
  portEXIT_CRITICAL(&s_mux);
  return ok;
}

// platform_hooks.h: reports whether the token is stored, never its value.
bool keys_saved(key_id_t k)
{
  return k == KEY_INFLUX && App_Config_HasInfluxToken();
}
