/**
 * App_Portal.cpp
 * Device page web server (esp_http_server).
 * Start/stop requests come from the LVGL thread; the server is stopped only by App_Portal_Run
 * (loop task) and never during an upload. Firmware arrives in pieces of at most OTA_PIECE_MAX
 * to bound the Wi-Fi driver's internal-RAM use. The token and pairing code are never logged.
 **/

#include "App_Portal.h"

#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "AppDefaults.h"
#include "App_Config.h"
#include "App_DataTask.h"
#include "App_Ota.h"
#include "App_PortalPage.h"
#include "climate_model.h"
#include "platform_hooks.h"

static const char *TAG = "portal";

#define DB_BODY_MAX 1536 // the database form, url-encoded
#define OTA_CHUNK 4096        // socket reads (App_Ota keeps the image in PSRAM)
#define OTA_PIECE_MAX 32768   // largest piece the page may send (it sends 16 KB)

static SemaphoreHandle_t s_srvLock; // s_srv: started and stopped under it
static httpd_handle_t s_srv;

// The open page (s_mux).
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static struct
{
  bool open; // requests are accepted
  char code[8];
  int64_t deadlineUs;
  uint8_t tries; // wrong codes so far
  keys_portal_cb_t cb;
  void *user;
  bool evPending; // cb to call (loop task)
  keys_portal_ev_t ev;
  uint8_t evMask;
  bool stopReq; // stop the server once nothing is being uploaded
} s;
// Upload state. s_upLock is held while a piece is written, so App_Portal_Run can safely end
// an abandoned upload.
static SemaphoreHandle_t s_upLock;
static volatile bool s_uploading; // from the first piece to the last, or a failure
static uint32_t s_upNext, s_upTotal; // s_upLock
static int64_t s_upLastUs;           // s_upLock: when the last piece arrived

// Closes the page: refuses further requests, notifies the GUI (ev) and stops the server.
static void close_page(keys_portal_ev_t ev, uint8_t mask)
{
  portENTER_CRITICAL(&s_mux);
  if (s.open)
  {
    s.open = false;
    s.stopReq = true;
    s.evPending = true;
    s.ev = ev;
    s.evMask = mask;
  }
  portEXIT_CRITICAL(&s_mux);
}

// ---------------------------------------------------------------- responses
static esp_err_t send_json(httpd_req_t *req, const char *status, const char *json)
{
  httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, json);
}

// Appends s as a JSON string ("..." with \ " and control characters escaped).
static void json_str(char *out, size_t n, const char *v)
{
  size_t len = strlen(out);
  if (len + 1 >= n)
  {
    return;
  }
  out[len++] = '"';
  for (; *v && len + 7 < n; v++)
  {
    const unsigned char c = (unsigned char)*v;
    if (c == '"' || c == '\\')
    {
      out[len++] = '\\';
      out[len++] = (char)c;
    }
    else if (c < 0x20)
    {
      len += snprintf(out + len, n - len, "\\u%04x", c);
    }
    else
    {
      out[len++] = (char)c;
    }
  }
  out[len++] = '"';
  out[len] = '\0';
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *why)
{
  char b[160] = "{\"error\":";
  json_str(b, sizeof(b) - 1, why);
  strcat(b, "}");
  return send_json(req, status, b);
}

// Checks that the page is open and the request carries the pairing code (X-Code); answers if not.
static bool authorized(httpd_req_t *req)
{
  char code[sizeof(s.code)] = "";
  if (httpd_req_get_hdr_value_str(req, "X-Code", code, sizeof(code)) != ESP_OK)
  {
    code[0] = '\0';
  }
  enum
  {
    OK,
    CLOSED,
    WRONG,
    LOCKED
  } r;
  portENTER_CRITICAL(&s_mux);
  if (!s.open)
  {
    r = CLOSED;
  }
  else if (code[0] && strcmp(code, s.code) == 0)
  {
    r = OK;
  }
  else
  {
    r = ++s.tries >= APP_PORTAL_MAX_TRIES ? LOCKED : WRONG;
  }
  portEXIT_CRITICAL(&s_mux);
  memset(code, 0, sizeof(code));
  switch (r)
  {
  case OK:
    return true;
  case CLOSED:
    send_error(req, "403 Forbidden", "The page is closed. Open it again on the display: Settings, Database, Keys.");
    return false;
  case LOCKED:
    ESP_LOGW(TAG, "too many wrong codes: page closed");
    close_page(KEYS_PORTAL_CLOSED, 0);
    send_error(req, "403 Forbidden", "Too many wrong codes. Open the page again on the display.");
    return false;
  default:
    send_error(req, "401 Unauthorized", "Wrong code. Type the code shown on the display.");
    return false;
  }
}

// ---------------------------------------------------------------- handlers
static esp_err_t page_get(httpd_req_t *req)
{
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, kPortalPage, sizeof(kPortalPage) - 1);
}

static esp_err_t info_get(httpd_req_t *req)
{
  if (!authorized(req))
  {
    return ESP_OK;
  }
  const esp_app_desc_t *d = esp_app_get_description();
  db_status_t db;
  climate_get_db_status(&db); // url, org, bucket as saved; connected, last error
  portENTER_CRITICAL(&s_mux);
  const int64_t left = (s.deadlineUs - esp_timer_get_time()) / 1000000;
  portEXIT_CRITICAL(&s_mux);

  char b[768] = "{\"version\":";
  char built[40];
  snprintf(built, sizeof(built), "%s %s", d->date, d->time);
  json_str(b, sizeof(b), d->version);
  strlcat(b, ",\"built\":", sizeof(b));
  json_str(b, sizeof(b), built);
  strlcat(b, ",\"url\":", sizeof(b));
  json_str(b, sizeof(b), db.url);
  strlcat(b, ",\"org\":", sizeof(b));
  json_str(b, sizeof(b), db.org);
  strlcat(b, ",\"bucket\":", sizeof(b));
  json_str(b, sizeof(b), db.bucket);
  strlcat(b, ",\"error\":", sizeof(b));
  json_str(b, sizeof(b), db.last_error);
  const size_t len = strlen(b);
  snprintf(b + len, sizeof(b) - len, ",\"token\":%s,\"connected\":%s,\"max\":%u,\"left\":%d}",
           App_Config_HasInfluxToken() ? "true" : "false", db.connected ? "true" : "false",
           (unsigned)App_Ota_MaxSize(), left > 0 ? (int)left : 0);
  return send_json(req, "200 OK", b);
}

static int hex(char c)
{
  return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

// One field of an url-encoded form, decoded. false: missing, too long or malformed.
static bool form_field(const char *body, const char *key, char *out, size_t n)
{
  if (httpd_query_key_value(body, key, out, n) != ESP_OK)
  {
    out[0] = '\0';
    return false;
  }
  char *w = out;
  for (const char *r = out; *r; r++)
  {
    if (*r == '+')
    {
      *w++ = ' ';
    }
    else if (*r == '%')
    {
      const int hi = hex(r[1]), lo = hi < 0 ? -1 : hex(r[2]);
      if (lo < 0)
      {
        out[0] = '\0';
        return false;
      }
      *w++ = (char)(hi * 16 + lo);
      r += 2;
    }
    else
    {
      *w++ = *r;
    }
  }
  *w = '\0';
  return true;
}

static bool printable(const char *v)
{
  for (; *v; v++)
  {
    if ((unsigned char)*v <= 0x20 || (unsigned char)*v == 0x7f)
    {
      return false;
    }
  }
  return true;
}

// Safe inside Flux and JSON string literals: no quotes, backslashes or control characters.
static bool plain(const char *v)
{
  for (; *v; v++)
  {
    if ((unsigned char)*v < 0x20 || *v == '"' || *v == '\\' || (unsigned char)*v == 0x7f)
    {
      return false;
    }
  }
  return true;
}

static esp_err_t db_post(httpd_req_t *req)
{
  if (!authorized(req))
  {
    return ESP_OK;
  }
  if (req->content_len == 0 || req->content_len >= DB_BODY_MAX)
  {
    return send_error(req, "400 Bad Request", "Form too long");
  }
  char *body = (char *)heap_caps_calloc(1, DB_BODY_MAX, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  // the encoded token is up to 3 times its length; decoded it shrinks in place
  char *token = (char *)heap_caps_calloc(1, DB_BODY_MAX, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!body || !token)
  {
    free(body);
    free(token);
    return send_error(req, "500 Internal Server Error", "Out of memory");
  }
  size_t got = 0;
  while (got < req->content_len)
  {
    const int r = httpd_req_recv(req, body + got, req->content_len - got);
    if (r <= 0)
    {
      break;
    }
    got += (size_t)r;
  }

  const char *why = nullptr;
  App_InfluxCfg c = {};
  char enc[3 * sizeof(c.url)];
  if (got != req->content_len)
  {
    why = "Form not received";
  }
  else if (!form_field(body, "url", enc, sizeof(enc)) || strlen(enc) >= sizeof(c.url) ||
           strncmp(enc, "http://", 7) != 0 || strlen(enc) < 8 || !printable(enc))
  {
    why = "Server address: http://host:port (https is not supported)";
  }
  else
  {
    strcpy(c.url, enc);
    if (!form_field(body, "org", enc, sizeof(enc)) || !enc[0] || strlen(enc) >= sizeof(c.org) || !plain(enc))
    {
      why = "Organization: missing, too long or has quotes";
    }
    else
    {
      strcpy(c.org, enc);
      if (!form_field(body, "bucket", enc, sizeof(enc)) || !enc[0] || strlen(enc) >= sizeof(c.bucket) || !plain(enc))
      {
        why = "Bucket: missing, too long or has quotes";
      }
      else
      {
        strcpy(c.bucket, enc);
      }
    }
  }
  const bool hasToken = !why && form_field(body, "token", token, DB_BODY_MAX) && token[0];
  if (!why && hasToken && (strlen(token) >= 128 || !printable(token)))
  {
    why = "Token: too long or not valid";
  }
  memset(body, 0, DB_BODY_MAX); // held the token
  free(body);
  if (!why && !App_Config_SaveInflux(&c, hasToken ? token : nullptr))
  {
    why = "Could not save on the display";
  }
  memset(token, 0, DB_BODY_MAX);
  free(token);
  if (why)
  {
    return send_error(req, "400 Bad Request", why);
  }

  App_DataTask_Wake(); // reconnect now
  ESP_LOGI(TAG, "database settings received%s", hasToken ? ", token included" : "");
  if (hasToken)
  {
    close_page(KEYS_PORTAL_RECEIVED, 1u << KEY_INFLUX); // the GUI expects the page closed
  }
  return send_json(req, "200 OK", hasToken ? "{\"ok\":true,\"closed\":true}" : "{\"ok\":true,\"closed\":false}");
}

static bool hdr_u32(httpd_req_t *req, const char *name, uint32_t *out)
{
  char v[12];
  if (httpd_req_get_hdr_value_str(req, name, v, sizeof(v)) != ESP_OK || !v[0])
  {
    return false;
  }
  char *end = nullptr;
  const unsigned long n = strtoul(v, &end, 10);
  *out = (uint32_t)n;
  return *end == '\0';
}

// One piece of the firmware file (headers X-Offset, X-Total). The last piece is answered once
// the image is written and verified.
static esp_err_t ota_post(httpd_req_t *req)
{
  if (!authorized(req))
  {
    return ESP_OK;
  }
  uint32_t off = 0, total = 0;
  const size_t len = req->content_len;
  if (!hdr_u32(req, "X-Offset", &off) || !hdr_u32(req, "X-Total", &total) || !len || len > OTA_PIECE_MAX ||
      off + len > total)
  {
    return send_error(req, "400 Bad Request", "Send the file in pieces (X-Offset, X-Total)");
  }
  xSemaphoreTake(s_upLock, portMAX_DELAY);
  if (off == 0)
  {
    App_Ota_Abort("Upload started again"); // an earlier one left unfinished
    if (App_Ota_Begin(total) != ESP_OK)
    {
      const bool busy = App_Ota_Busy();
      char why[96];
      App_Ota_Error(why, sizeof(why));
      s_uploading = false;
      xSemaphoreGive(s_upLock);
      return send_error(req, busy ? "409 Conflict" : "400 Bad Request", busy ? "An update is already running" : why);
    }
    s_uploading = true;
    s_upNext = 0;
    s_upTotal = total;
  }
  else if (!s_uploading || off != s_upNext || total != s_upTotal)
  {
    xSemaphoreGive(s_upLock);
    return send_error(req, "409 Conflict", "Upload out of order: start it again");
  }

  uint8_t *buf = (uint8_t *)heap_caps_malloc(OTA_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  esp_err_t err = buf ? ESP_OK : ESP_ERR_NO_MEM;
  size_t left = len;
  int timeouts = 0;
  while (left && err == ESP_OK)
  {
    const int r = httpd_req_recv(req, (char *)buf, left < OTA_CHUNK ? left : OTA_CHUNK);
    if (r == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3)
    {
      continue;
    }
    if (r <= 0)
    {
      err = ESP_FAIL;
      break;
    }
    timeouts = 0;
    left -= (size_t)r;
    err = App_Ota_Write(buf, (size_t)r);
  }
  free(buf);
  if (err == ESP_ERR_NO_MEM || err == ESP_FAIL)
  {
    App_Ota_Abort(err == ESP_FAIL ? "Upload stopped: connection lost" : "Out of memory");
  }
  s_upNext = off + len;
  s_upLastUs = esp_timer_get_time();
  const bool last = err == ESP_OK && s_upNext == s_upTotal;
  if (last)
  {
    err = App_Ota_Finish(); // ~20 s
  }
  if (err != ESP_OK || last)
  {
    s_uploading = false;
  }
  xSemaphoreGive(s_upLock);

  if (err != ESP_OK)
  {
    char why[96];
    App_Ota_Error(why, sizeof(why));
    return send_error(req, "400 Bad Request", why[0] ? why : "Update stopped");
  }
  if (!last)
  {
    char b[48];
    snprintf(b, sizeof(b), "{\"ok\":true,\"next\":%u}", (unsigned)s_upNext);
    return send_json(req, "200 OK", b);
  }
  ota_status_t o;
  ota_get_status(&o);
  ESP_LOGI(TAG, "firmware received: %u KB", (unsigned)(total / 1024));
  char b[96] = "{\"ok\":true,\"version\":";
  json_str(b, sizeof(b) - 1, o.new_version);
  strcat(b, "}");
  return send_json(req, "200 OK", b);
}

// ---------------------------------------------------------------- server
static bool server_start(void)
{
  httpd_config_t c = HTTPD_DEFAULT_CONFIG();
  c.stack_size = APP_PORTAL_TASK_STACK;
  c.core_id = APP_PORTAL_TASK_CORE;
  c.task_priority = APP_PORTAL_TASK_PRIO;
  c.max_open_sockets = 3;
  c.lru_purge_enable = true;
  c.recv_wait_timeout = 10;
  c.send_wait_timeout = 10;
  c.max_uri_handlers = 6;
  if (httpd_start(&s_srv, &c) != ESP_OK)
  {
    s_srv = nullptr;
    return false;
  }
  static const httpd_uri_t uris[] = {
      {"/", HTTP_GET, page_get, nullptr},         {"/keys", HTTP_GET, page_get, nullptr},
      {"/api/info", HTTP_GET, info_get, nullptr}, {"/api/db", HTTP_POST, db_post, nullptr},
      {"/api/ota", HTTP_POST, ota_post, nullptr},
  };
  for (const httpd_uri_t &u : uris)
  {
    httpd_register_uri_handler(s_srv, &u);
  }
  return true;
}

esp_err_t App_Portal_Init(void)
{
  s_srvLock = xSemaphoreCreateMutex();
  s_upLock = xSemaphoreCreateMutex();
  return s_srvLock && s_upLock ? ESP_OK : ESP_ERR_NO_MEM;
}

void App_Portal_Run(void)
{
  // an upload whose next piece never came
  if (s_uploading && s_upLock && xSemaphoreTake(s_upLock, 0) == pdTRUE)
  {
    if (s_uploading && esp_timer_get_time() - s_upLastUs > (int64_t)APP_PORTAL_UPLOAD_IDLE_MS * 1000)
    {
      App_Ota_Abort("Upload stopped: connection lost");
      s_uploading = false;
    }
    xSemaphoreGive(s_upLock);
  }

  portENTER_CRITICAL(&s_mux);
  if (s.open && !s_uploading && esp_timer_get_time() >= s.deadlineUs)
  {
    s.open = false;
    s.stopReq = true;
    s.evPending = true;
    s.ev = KEYS_PORTAL_CLOSED;
    s.evMask = 0;
  }
  const bool fire = s.evPending;
  const keys_portal_cb_t cb = s.cb;
  void *const user = s.user;
  const keys_portal_ev_t ev = s.ev;
  const uint8_t mask = s.evMask;
  s.evPending = false;
  portEXIT_CRITICAL(&s_mux);
  if (fire)
  {
    ESP_LOGI(TAG, "page closed (%s)", ev == KEYS_PORTAL_RECEIVED ? "token received" : "timed out");
    if (cb)
    {
      cb(ev, mask, user);
    }
  }

  if (!s_srvLock || xSemaphoreTake(s_srvLock, 0) != pdTRUE)
  {
    return;
  }
  portENTER_CRITICAL(&s_mux);
  const bool stop = s.stopReq && !s_uploading && !App_Ota_Busy();
  if (stop)
  {
    s.stopReq = false;
  }
  portEXIT_CRITICAL(&s_mux);
  if (stop && s_srv)
  {
    httpd_stop(s_srv);
    s_srv = nullptr;
    ESP_LOGI(TAG, "server stopped");
  }
  xSemaphoreGive(s_srvLock);
}

// ---------------------------------------------------------------- GUI hooks (LVGL thread)
esp_err_t keys_portal_start(keys_portal_t *out, keys_portal_cb_t cb, void *user)
{
  wifi_status_t w;
  wifi_get_status(&w);
  if (!s_srvLock || !w.connected || !w.ip[0])
  {
    return ESP_ERR_INVALID_STATE;
  }
  xSemaphoreTake(s_srvLock, portMAX_DELAY);
  const bool up = s_srv || server_start();
  if (up)
  {
    char code[8];
    snprintf(code, sizeof(code), "%06u", (unsigned)(esp_random() % 1000000));
    portENTER_CRITICAL(&s_mux);
    memcpy(s.code, code, sizeof(s.code));
    s.open = true;
    s.deadlineUs = esp_timer_get_time() + (int64_t)APP_PORTAL_OPEN_S * 1000000;
    s.tries = 0;
    s.cb = cb;
    s.user = user;
    s.evPending = false;
    s.stopReq = false;
    portEXIT_CRITICAL(&s_mux);
    snprintf(out->qr, sizeof(out->qr), "http://%s/keys?c=%s", w.ip, code);
    snprintf(out->url, sizeof(out->url), "%s/keys", w.ip);
    snprintf(out->code, sizeof(out->code), "%.3s %.3s", code, code + 3);
    out->open_s = APP_PORTAL_OPEN_S;
    memset(code, 0, sizeof(code));
  }
  xSemaphoreGive(s_srvLock);
  if (!up)
  {
    ESP_LOGE(TAG, "server start failed");
    return ESP_FAIL;
  }
  ESP_LOGI(TAG, "page open at http://%s/keys for %d s", w.ip, APP_PORTAL_OPEN_S);
  return ESP_OK;
}

void keys_portal_stop(void)
{
  portENTER_CRITICAL(&s_mux);
  if (s.open)
  {
    s.open = false;
    s.stopReq = true;
  }
  s.cb = nullptr; // the GUI is done with it: no event after this
  s.evPending = false;
  portEXIT_CRITICAL(&s_mux);
}
