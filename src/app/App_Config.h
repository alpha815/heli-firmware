/**
 * App_Config.h
 * Per-install settings (Wi-Fi, InfluxDB) persisted in NVS.
 * Defaults come from include/Secrets.h when present (APP_USE_SECRETS); saved values win.
 * All getters return copies; the token is never handed out by reference.
 **/
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

struct App_WifiCfg
{
  char ssid[33]; // empty: none configured
  char pass[65];
};

struct App_InfluxCfg
{
  char url[96]; // http://host:port
  char org[48];
  char bucket[48];
};

// Loads saved values, falling back to the compiled-in defaults.
esp_err_t App_Config_Init(void);

// Versioned NVS record [ver][struct], at most 255 bytes. Load returns false when none is saved
// or its version/size differs (the caller keeps its default).
bool App_Config_LoadRec(const char *key, uint8_t ver, void *buf, size_t size);
bool App_Config_SaveRec(const char *key, uint8_t ver, const void *buf, size_t size);

// Copies of the current values (any task).
void App_Config_Wifi(App_WifiCfg *out);
void App_Config_Influx(App_InfluxCfg *out);

// Saves the station network and makes it current (empty ssid: none).
bool App_Config_SaveWifi(const char *ssid, const char *pass);

// Saves the database settings (cfg NULL: unchanged) and token (NULL: unchanged, "": clear) and
// bumps App_Config_InfluxGen(). false: NVS error or token too long.
bool App_Config_SaveInflux(const App_InfluxCfg *cfg, const char *token);
// Changes on every database save; the Influx client reconnects when it does.
uint32_t App_Config_InfluxGen(void);

// True when a token is stored.
bool App_Config_HasInfluxToken(void);
// Copies the token into out (NUL-terminated). false: none configured or out too small.
bool App_Config_InfluxToken(char *out, size_t n);
