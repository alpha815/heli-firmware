/**
 * App_Ota.cpp
 * Firmware update writer, GUI status hooks and rollback guard.
 * The image is received into PSRAM first, then flashed: erasing flash while receiving stalls
 * the socket until Wi-Fi runs out of internal RAM. Flash is written per 64 KB block from a
 * small internal buffer. Progress: receiving is the first half, writing the second.
 **/

#include "App_Ota.h"

#include <Arduino.h>
#include <OtaGuard.h>
#include <bootloader_common.h>
#include <esp_app_desc.h>
#include <esp_app_format.h>
#include <esp_heap_caps.h>
#include <esp_image_format.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <string.h>
#include <time.h>

#include "AppDefaults.h"
#include "App_Config.h"
#include "App_Net.h"
#include "platform_hooks.h"

static const char *TAG = "ota";

#define ERASE_BLOCK 0x10000
// An app image starts with its header, the first segment's header, then the app description.
#define HEAD_LEN (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t))

// Last completed update (Settings > About), NVS key "ota".
#define V_OTA 1
struct OtaRec
{
  int64_t at;    // when it was installed, 0 = clock not set then
  char from[32]; // the version it replaced
  char to[32];   // the version installed (differs from the running one after a rollback)
};

static OtaGuard s_guard;

// Status (s_mux): what the GUI and the page see.
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static ota_state_t s_state = OTA_IDLE;
static char s_newVer[32];
static uint32_t s_done, s_total;
static char s_error[96];
static OtaRec s_last;
static int64_t s_restartAtUs; // OTA_RESTARTING: when

// Writer (the updating task only).
#define WRITE_CHUNK 4096
static bool s_active; // between Begin and Finish / a failure
static const esp_partition_t *s_part;
static uint8_t *s_img; // PSRAM, s_total bytes
static uint32_t s_rx;  // received so far

// ---------------------------------------------------------------- status
static void set_state(ota_state_t st)
{
  portENTER_CRITICAL(&s_mux);
  s_state = st;
  portEXIT_CRITICAL(&s_mux);
}

// Ends the update. A rejected file is reported to the page only; later failures also on screen.
static esp_err_t fail(const char *why, esp_err_t err)
{
  s_active = false;
  free(s_img);
  s_img = nullptr;
  portENTER_CRITICAL(&s_mux);
  snprintf(s_error, sizeof(s_error), "%s", why);
  if (s_state != OTA_IDLE)
  {
    s_state = OTA_FAILED;
  }
  portEXIT_CRITICAL(&s_mux);
  ESP_LOGW(TAG, "update failed: %s (%s)", why, esp_err_to_name(err));
  return err;
}

void ota_get_status(ota_status_t *o)
{
  memset(o, 0, sizeof(*o));
  snprintf(o->cur_version, sizeof(o->cur_version), "%s", esp_app_get_description()->version);
  portENTER_CRITICAL(&s_mux);
  o->state = s_state;
  memcpy(o->new_version, s_newVer, sizeof(o->new_version));
  o->done = s_done;
  o->total = s_total;
  memcpy(o->error, s_error, sizeof(o->error));
  o->last_at = (time_t)s_last.at;
  memcpy(o->last_from, s_last.from, sizeof(o->last_from));
  portEXIT_CRITICAL(&s_mux);
  o->percent = o->state == OTA_DOWNLOADING && o->total ? (int8_t)((uint64_t)o->done * 100 / o->total) : -1;
  o->new_version[sizeof(o->new_version) - 1] = '\0';
  o->error[sizeof(o->error) - 1] = '\0';
  o->last_from[sizeof(o->last_from) - 1] = '\0';
}

void ota_dismiss(void)
{
  portENTER_CRITICAL(&s_mux);
  if (s_state == OTA_FAILED)
  {
    s_state = OTA_IDLE;
  }
  portEXIT_CRITICAL(&s_mux);
}

bool App_Ota_Busy(void)
{
  portENTER_CRITICAL(&s_mux);
  const bool busy = s_active || s_state == OTA_VERIFYING || s_state == OTA_RESTARTING;
  portEXIT_CRITICAL(&s_mux);
  return busy;
}

void App_Ota_Error(char *out, size_t n)
{
  portENTER_CRITICAL(&s_mux);
  snprintf(out, n, "%s", s_error);
  portEXIT_CRITICAL(&s_mux);
}

uint32_t App_Ota_MaxSize(void)
{
  const esp_partition_t *p = esp_ota_get_next_update_partition(nullptr);
  return p ? (uint32_t)p->size : 0;
}

// ---------------------------------------------------------------- writer
// Checks the header: an app image for this chip, revision and project.
static bool head_ok(const char **why)
{
  esp_image_header_t h;
  esp_app_desc_t d;
  memcpy(&h, s_img, sizeof(h));
  memcpy(&d, s_img + sizeof(h) + sizeof(esp_image_segment_header_t), sizeof(d));
  const esp_app_desc_t *run = esp_app_get_description();
  if (h.magic != ESP_IMAGE_HEADER_MAGIC || d.magic_word != ESP_APP_DESC_MAGIC_WORD)
  {
    *why = "Not a firmware file (.bin)";
    return false;
  }
  if (bootloader_common_check_chip_validity(&h, ESP_IMAGE_APPLICATION) != ESP_OK)
  {
    *why = "Built for another chip or chip revision";
    return false;
  }
  if (strncmp(d.project_name, run->project_name, sizeof(d.project_name)) != 0)
  {
    *why = "Firmware for another device";
    return false;
  }
  portENTER_CRITICAL(&s_mux);
  memcpy(s_newVer, d.version, sizeof(s_newVer));
  s_newVer[sizeof(s_newVer) - 1] = '\0';
  portEXIT_CRITICAL(&s_mux);
  return true;
}

static void progress(uint32_t rx, uint32_t written)
{
  portENTER_CRITICAL(&s_mux);
  s_done = (uint32_t)(((uint64_t)rx + written) / 2);
  portEXIT_CRITICAL(&s_mux);
}

// Writes s_img to the spare partition.
static esp_err_t write_image(void)
{
  uint8_t *buf = (uint8_t *)heap_caps_malloc(WRITE_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!buf)
  {
    return fail("Out of memory", ESP_ERR_NO_MEM);
  }
  const int64_t t0 = esp_timer_get_time();
  esp_err_t err = ESP_OK;
  uint32_t erased = 0;
  for (uint32_t off = 0; off < s_total && err == ESP_OK; off += WRITE_CHUNK)
  {
    const uint32_t n = s_total - off < WRITE_CHUNK ? s_total - off : WRITE_CHUNK;
    if (off + n > erased)
    {
      const uint32_t len = s_part->size - erased < ERASE_BLOCK ? s_part->size - erased : ERASE_BLOCK;
      err = esp_partition_erase_range(s_part, erased, len);
      erased += len;
      if (err != ESP_OK)
      {
        break;
      }
    }
    memcpy(buf, s_img + off, n);
    err = esp_partition_write(s_part, off, buf, n);
    progress(s_total, off + n);
  }
  free(buf);
  if (err != ESP_OK)
  {
    return fail("Writing to flash failed", err);
  }
  ESP_LOGI(TAG, "written in %u ms", (unsigned)((esp_timer_get_time() - t0) / 1000));
  return ESP_OK;
}

esp_err_t App_Ota_Begin(uint32_t total)
{
  if (App_Ota_Busy())
  {
    return ESP_ERR_INVALID_STATE; // the running update goes on
  }
  set_state(OTA_IDLE); // a failure still shown is replaced
  s_active = true;
  s_part = esp_ota_get_next_update_partition(nullptr);
  s_rx = 0;
  s_total = total;
  portENTER_CRITICAL(&s_mux);
  s_newVer[0] = '\0';
  s_error[0] = '\0';
  s_done = 0;
  portEXIT_CRITICAL(&s_mux);
  if (!s_part)
  {
    return fail("No update partition", ESP_ERR_NOT_FOUND);
  }
  if (total < HEAD_LEN)
  {
    return fail("Not a firmware file (.bin)", ESP_ERR_INVALID_SIZE);
  }
  if (total > s_part->size)
  {
    return fail("The file is too big for this display", ESP_ERR_INVALID_SIZE);
  }
  s_img = (uint8_t *)heap_caps_malloc(total, MALLOC_CAP_SPIRAM);
  if (!s_img)
  {
    return fail("Out of memory", ESP_ERR_NO_MEM);
  }
  ESP_LOGI(TAG, "update: %u bytes for %s", (unsigned)total, s_part->label);
  return ESP_OK;
}

esp_err_t App_Ota_Write(const void *data, size_t n)
{
  if (!s_active)
  {
    return ESP_ERR_INVALID_STATE;
  }
  if (n > s_total - s_rx)
  {
    return fail("The file is longer than announced", ESP_ERR_INVALID_SIZE);
  }
  const bool hadHead = s_rx >= HEAD_LEN;
  memcpy(s_img + s_rx, data, n);
  s_rx += n;
  if (!hadHead && s_rx >= HEAD_LEN)
  {
    const char *why = nullptr;
    if (!head_ok(&why))
    {
      return fail(why, ESP_ERR_INVALID_VERSION);
    }
    ESP_LOGI(TAG, "update to %s", s_newVer);
    set_state(OTA_DOWNLOADING); // from here on the display shows it
  }
  progress(s_rx, 0);
  return ESP_OK;
}

esp_err_t App_Ota_Finish(void)
{
  if (!s_active)
  {
    return ESP_ERR_INVALID_STATE;
  }
  if (s_rx != s_total)
  {
    return fail("Upload stopped before the end", ESP_ERR_INVALID_SIZE);
  }
  esp_err_t err = write_image();
  if (err != ESP_OK)
  {
    return err;
  }
  free(s_img);
  s_img = nullptr;
  set_state(OTA_VERIFYING);
  err = esp_ota_set_boot_partition(s_part); // checks the whole image first
  if (err != ESP_OK)
  {
    return fail("The file failed its check (damaged?)", err);
  }
  OtaRec r = {};
  r.at = App_Net_TimeValid() ? (int64_t)time(nullptr) : 0;
  snprintf(r.from, sizeof(r.from), "%s", esp_app_get_description()->version);
  portENTER_CRITICAL(&s_mux);
  memcpy(r.to, s_newVer, sizeof(r.to));
  portEXIT_CRITICAL(&s_mux);
  App_Config_SaveRec("ota", V_OTA, &r, sizeof(r));
  s_active = false;
  portENTER_CRITICAL(&s_mux);
  s_restartAtUs = esp_timer_get_time() + (int64_t)APP_OTA_RESTART_DELAY_MS * 1000;
  s_state = OTA_RESTARTING;
  portEXIT_CRITICAL(&s_mux);
  ESP_LOGI(TAG, "update to %s set to boot: restarting", r.to);
  return ESP_OK;
}

void App_Ota_Abort(const char *why)
{
  if (s_active)
  {
    fail(why ? why : "Update stopped", ESP_FAIL);
  }
}

// ---------------------------------------------------------------- init, loop
esp_err_t App_Ota_Init(void)
{
  const esp_app_desc_t *run = esp_app_get_description();
  OtaRec r = {};
  if (App_Config_LoadRec("ota", V_OTA, &r, sizeof(r)))
  {
    r.from[sizeof(r.from) - 1] = r.to[sizeof(r.to) - 1] = '\0';
    if (strncmp(r.to, run->version, sizeof(r.to)) == 0)
    {
      portENTER_CRITICAL(&s_mux);
      s_last = r;
      portEXIT_CRITICAL(&s_mux);
    }
    else
    {
      ESP_LOGW(TAG, "the update to %s is not running (rolled back, or flashed over USB since)", r.to);
    }
  }
  const esp_partition_t *bad = esp_ota_get_last_invalid_partition();
  esp_app_desc_t d;
  if (bad && esp_ota_get_partition_description(bad, &d) == ESP_OK)
  {
    ESP_LOGW(TAG, "%s (%s) was rolled back", d.version, bad->label);
  }

  s_guard.begin(APP_OTA_CONFIRM_MS, APP_OTA_GIVEUP_MS);
  const esp_partition_t *p = esp_ota_get_running_partition();
  ESP_LOGI(TAG, "running from %s%s; spare %u KB", p ? p->label : "?",
           s_guard.state() == OtaGuard::State::Pending ? " (new: kept once Wi-Fi is up)" : "",
           (unsigned)(App_Ota_MaxSize() / 1024));
  return ESP_OK;
}

void App_Ota_Run(void)
{
  const OtaGuard::State was = s_guard.state();
  s_guard.run(App_Net_IsUp());
  if (was == OtaGuard::State::Pending && s_guard.state() == OtaGuard::State::Confirmed)
  {
    ESP_LOGI(TAG, "update kept: %s", esp_app_get_description()->version);
  }

  portENTER_CRITICAL(&s_mux);
  const bool restart = s_state == OTA_RESTARTING && esp_timer_get_time() >= s_restartAtUs;
  portEXIT_CRITICAL(&s_mux);
  if (restart)
  {
    esp_restart();
  }
}
