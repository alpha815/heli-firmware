/**
 * App_Net.cpp
 * Wi-Fi station, network time and the GUI's Wi-Fi hooks.
 **/

#include "App_Net.h"

#include <Arduino.h>
#include <WiFi.h>
#include <esp_log.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "AppDefaults.h"
#include "App_Config.h"
#include "NetManager.h"
#include "TimeSync.h"
#include "platform_hooks.h"

static const char *TAG = "net";

#define SCAN_LIST_MAX 20 // networks handed to the GUI (strongest first, one entry per name)

static NetManager s_net;
static TimeSync s_time;
static bool s_inited;
static volatile bool s_up;

// Shared with the GUI thread, under s_mux: the status copy and the pending requests.
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static wifi_status_t s_status;
static struct
{
  bool scan;
  wifi_scan_cb_t scanCb;
  void *scanUser;
  bool join;
  char ssid[33];
  char pass[65];
  wifi_connect_cb_t joinCb;
  void *joinUser;
  bool forget;
} s_req;

// Requests in progress (loop task only).
static struct
{
  bool scanning;
  wifi_scan_cb_t scanCb;
  void *scanUser;
  bool joining;
  wifi_connect_cb_t joinCb;
  void *joinUser;
  char joinPass[65]; // saved with the network once the join works, then wiped
} s_run;

static void wipe(volatile char *p, size_t n)
{
  while (n--)
  {
    *p++ = 0;
  }
}

esp_err_t App_Net_Init(void)
{
  App_WifiCfg w;
  App_Config_Wifi(&w); // NetManager copies it
  NetManager::Config c = {};
  c.ssid = w.ssid;
  c.pass = w.pass;
  c.hostname = APP_HOSTNAME;
  c.apSsid = APP_AP_SSID;
  c.apPass = APP_AP_PASS;
  c.apFallbackMs = APP_AP_FALLBACK_MS;
  c.apCloseDelayMs = APP_AP_CLOSE_DELAY_MS;
  c.retryMs = APP_NET_RETRY_MS;
  c.apClientRetryMs = APP_NET_RETRY_MS;
  c.httpPort = 0;
  s_net.begin(c);

  // configTime() inside TimeSync::begin() resets TZ to UTC: restore the platform's zone.
  char tz[64];
  const char *cur = getenv("TZ");
  snprintf(tz, sizeof(tz), "%s", cur ? cur : "");
  s_time.begin(APP_NTP_SERVER_1, APP_NTP_SERVER_2, APP_TIME_VALID_AFTER, APP_NTP_SYNC_MS);
  if (tz[0])
  {
    setenv("TZ", tz, 1);
    tzset();
  }

  portENTER_CRITICAL(&s_mux);
  snprintf(s_status.mac, sizeof(s_status.mac), "%s", WiFi.macAddress().c_str());
  portEXIT_CRITICAL(&s_mux);
  s_inited = true;
  ESP_LOGI(TAG, "Wi-Fi started: '%s'%s, mDNS %s.local", w.ssid, w.ssid[0] ? "" : " (none configured)", APP_HOSTNAME);
  wipe(w.pass, sizeof(w.pass));
  return ESP_OK;
}

bool App_Net_IsUp(void) { return s_up; }
bool App_Net_TimeValid(void) { return s_time.valid(); }

// ---------------------------------------------------------------- loop task

static void update_status(bool up)
{
  wifi_status_t st;
  portENTER_CRITICAL(&s_mux);
  st = s_status;
  portEXIT_CRITICAL(&s_mux);

  st.connected = up && s_net.ssid()[0]; // just forgotten: report disconnected regardless of the link
  if (st.connected)
  {
    snprintf(st.ssid, sizeof(st.ssid), "%s", WiFi.SSID().c_str());
    snprintf(st.ip, sizeof(st.ip), "%s", WiFi.localIP().toString().c_str());
    st.rssi = s_net.rssi();
  }
  else
  {
    st.ssid[0] = st.ip[0] = '\0';
    st.rssi = 0;
  }

  portENTER_CRITICAL(&s_mux);
  s_status = st;
  portEXIT_CRITICAL(&s_mux);
}

// One entry per network name (the strongest), strongest first; hidden networks left out.
static void finish_scan(void)
{
  wifi_ap_t list[SCAN_LIST_MAX];
  int n = -1;
  if (s_net.scanState() == NetManager::Scan::Done)
  {
    n = 0;
    NetManager::Network net;
    for (int16_t i = 0; i < s_net.scanCount(); i++)
    {
      if (!s_net.scanResult(i, net) || !net.ssid[0])
      {
        continue;
      }
      int k = 0;
      while (k < n && strcmp(list[k].ssid, net.ssid) != 0)
      {
        k++;
      }
      if (k < n)
      {
        if (net.rssi > list[k].rssi)
        {
          list[k].rssi = net.rssi;
        }
        continue;
      }
      if (n == SCAN_LIST_MAX) // full: replace the weakest if this one is stronger
      {
        int weakest = 0;
        for (int j = 1; j < n; j++)
        {
          weakest = list[j].rssi < list[weakest].rssi ? j : weakest;
        }
        if (net.rssi <= list[weakest].rssi)
        {
          continue;
        }
        k = weakest;
      }
      else
      {
        k = n++;
      }
      snprintf(list[k].ssid, sizeof(list[k].ssid), "%s", net.ssid);
      list[k].rssi = net.rssi;
      list[k].secure = net.auth != WIFI_AUTH_OPEN;
    }
    for (int i = 1; i < n; i++) // by signal, strongest first
    {
      for (int j = i; j > 0 && list[j].rssi > list[j - 1].rssi; j--)
      {
        const wifi_ap_t t = list[j];
        list[j] = list[j - 1];
        list[j - 1] = t;
      }
    }
  }
  s_net.scanClear();
  s_run.scanning = false;
  ESP_LOGI(TAG, "scan: %d networks", n);
  s_run.scanCb(n >= 0 ? list : nullptr, n, s_run.scanUser);
}

static wifi_result_t join_result(NetManager::JoinError e)
{
  switch (e)
  {
  case NetManager::JoinError::Auth: return WIFI_ERR_AUTH;
  case NetManager::JoinError::NotFound: return WIFI_ERR_NO_AP;
  default: return WIFI_ERR_FAILED;
  }
}

void App_Net_Run(void)
{
  if (!s_inited)
  {
    return;
  }
  s_net.run();

  // Requests from the GUI.
  bool doScan = false, doJoin = false, doForget = false;
  wifi_scan_cb_t scanCb = nullptr;
  void *scanUser = nullptr;
  wifi_connect_cb_t joinCb = nullptr;
  void *joinUser = nullptr;
  char ssid[33], pass[65];
  portENTER_CRITICAL(&s_mux);
  if (s_req.scan)
  {
    doScan = true;
    scanCb = s_req.scanCb;
    scanUser = s_req.scanUser;
    s_req.scan = false;
  }
  if (s_req.join)
  {
    doJoin = true;
    joinCb = s_req.joinCb;
    joinUser = s_req.joinUser;
    memcpy(ssid, s_req.ssid, sizeof(ssid));
    memcpy(pass, s_req.pass, sizeof(pass));
    wipe(s_req.pass, sizeof(s_req.pass));
    s_req.join = false;
  }
  doForget = s_req.forget;
  s_req.forget = false;
  portEXIT_CRITICAL(&s_mux);

  if (doForget)
  {
    ESP_LOGI(TAG, "forget network");
    s_net.forget();
    App_Config_SaveWifi("", ""); // stays forgotten after a restart
  }
  if (doScan)
  {
    if (s_run.scanning || !s_net.startScan())
    {
      scanCb(nullptr, -1, scanUser); // busy (a scan or a join is running)
    }
    else
    {
      s_run.scanning = true;
      s_run.scanCb = scanCb;
      s_run.scanUser = scanUser;
    }
  }
  if (doJoin)
  {
    const bool ok = !s_run.joining && s_net.join(ssid, pass, APP_NET_JOIN_TIMEOUT_MS);
    if (ok)
    {
      memcpy(s_run.joinPass, pass, sizeof(s_run.joinPass));
    }
    wipe(pass, sizeof(pass));
    if (!ok)
    {
      joinCb(WIFI_ERR_FAILED, joinUser);
    }
    else
    {
      ESP_LOGI(TAG, "joining '%s'", ssid);
      s_run.joining = true;
      s_run.joinCb = joinCb;
      s_run.joinUser = joinUser;
    }
  }

  // Requests in progress.
  if (s_run.scanning &&
      (s_net.scanState() == NetManager::Scan::Done || s_net.scanState() == NetManager::Scan::Failed))
  {
    finish_scan();
  }
  if (s_run.joining && (s_net.joinState() == NetManager::Join::Ok || s_net.joinState() == NetManager::Join::Failed))
  {
    const bool ok = s_net.joinState() == NetManager::Join::Ok;
    s_run.joining = false;
    ESP_LOGI(TAG, "join '%s': %s", s_net.joinSsid(), ok ? "ok" : NetManager::joinErrorName(s_net.joinError()));
    if (ok)
    {
      App_Config_SaveWifi(s_net.joinSsid(), s_run.joinPass); // the network to use from now on
    }
    wipe(s_run.joinPass, sizeof(s_run.joinPass));
    update_status(s_net.connected());
    s_run.joinCb(ok ? WIFI_CONNECTED : join_result(s_net.joinError()), s_run.joinUser);
  }

  // Link and clock changes; the status copy for the GUI.
  static uint32_t lastStatusMs;
  static bool timeLogged;
  const bool up = s_net.connected();
  const uint32_t now = millis();
  if (up != s_up)
  {
    s_up = up;
    update_status(up);
    lastStatusMs = now;
    if (up)
    {
      ESP_LOGI(TAG, "up: '%s' %s, rssi %d", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), (int)s_net.rssi());
    }
    else
    {
      ESP_LOGW(TAG, "down");
    }
  }
  else if (up && now - lastStatusMs >= APP_NET_STATUS_MS)
  {
    update_status(true);
    lastStatusMs = now;
  }
  if (!timeLogged && s_time.valid())
  {
    timeLogged = true;
    const time_t t = time(nullptr);
    struct tm lt;
    localtime_r(&t, &lt);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S %Z", &lt);
    ESP_LOGI(TAG, "clock set: %s", buf);
  }
}

// ---------------------------------------------------------------- GUI hooks (platform_hooks.h), LVGL thread

void wifi_get_status(wifi_status_t *out)
{
  portENTER_CRITICAL(&s_mux);
  *out = s_status;
  portEXIT_CRITICAL(&s_mux);
}

esp_err_t wifi_scan_async(wifi_scan_cb_t cb, void *user)
{
  if (!s_inited || !cb)
  {
    return ESP_ERR_INVALID_STATE;
  }
  portENTER_CRITICAL(&s_mux);
  s_req.scan = true;
  s_req.scanCb = cb;
  s_req.scanUser = user;
  portEXIT_CRITICAL(&s_mux);
  return ESP_OK;
}

esp_err_t wifi_connect_async(const char *ssid, const char *password, wifi_connect_cb_t cb, void *user)
{
  if (!s_inited || !cb)
  {
    return ESP_ERR_INVALID_STATE;
  }
  if (!ssid || !ssid[0] || strlen(ssid) > 32 || (password && strlen(password) > 64))
  {
    return ESP_ERR_INVALID_ARG;
  }
  portENTER_CRITICAL(&s_mux);
  s_req.join = true;
  strcpy(s_req.ssid, ssid);
  strcpy(s_req.pass, password ? password : "");
  s_req.joinCb = cb;
  s_req.joinUser = user;
  portEXIT_CRITICAL(&s_mux);
  return ESP_OK;
}

esp_err_t wifi_forget(void)
{
  if (!s_inited)
  {
    return ESP_ERR_INVALID_STATE;
  }
  portENTER_CRITICAL(&s_mux);
  s_req.forget = true;
  s_status.connected = false; // at once: the GUI shows the status right after this call
  s_status.ssid[0] = s_status.ip[0] = '\0';
  s_status.rssi = 0;
  portEXIT_CRITICAL(&s_mux);
  return ESP_OK;
}
