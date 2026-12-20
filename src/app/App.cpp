/**
 * App.cpp
 * Start-up sequence and main loop work.
 **/

#include "App.h"

#include <Arduino.h>
#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "AppDefaults.h"
#include "App_Config.h"
#include "App_DataTask.h"
#include "App_Display.h"
#include "App_InfluxClient.h"
#include "App_Net.h"
#include "App_OpenMeteoClient.h"
#include "App_Ota.h"
#include "App_Portal.h"
#include "display/lv_port.h" // LVGL_PORT_TASK_PRIORITY
#include "platform/platform.h"

#define BOARD_NAME "JC8012P4A1"

static const char *TAG = "app";

static esp_err_t step_platform(void)
{
  platform_init(); // time zone before anything reads the clock
  return ESP_OK;
}

struct InitStep
{
  const char *name;
  esp_err_t (*run)(void);
};

// Run in order; a failing step stops the sequence. The display comes first so the boot screen
// is up while the rest starts.
static const InitStep kFront[] = {
    {"platform", step_platform},
    {"config", App_Config_Init},
    {"display", App_Display_Init},
};

// Run in a separate task on core 0 while the GUI builds its pages in the LVGL task on core 1.
// Until these are up, the GUI hooks report "no data yet".
static const InitStep kBack[] = {
    {"net", App_Net_Init},
    {"weather", App_OpenMeteoClient_Init},
    {"influx", App_InfluxClient_Init},
    {"data", App_DataTask_Start},
    {"ota", App_Ota_Init},
    {"portal", App_Portal_Init},
};

static esp_err_t run_steps(const InitStep *steps, size_t n, const char **failed_step)
{
  for (size_t i = 0; i < n; i++)
  {
    const uint32_t t0 = millis();
    const esp_err_t err = steps[i].run();
    ESP_LOGD(TAG, "step '%s': %u ms", steps[i].name, (unsigned)(millis() - t0));
    if (err != ESP_OK)
    {
      *failed_step = steps[i].name;
      return err;
    }
  }
  return ESP_OK;
}

static struct
{
  SemaphoreHandle_t done;
  const char *failed;
  esp_err_t err;
} s_start;

static void start_task(void *arg)
{
  (void)arg;
  s_start.err = run_steps(kBack, sizeof(kBack) / sizeof(kBack[0]), &s_start.failed);
  xSemaphoreGive(s_start.done);
  vTaskDelete(nullptr);
}

esp_err_t App_Init(const char **failed_step)
{
  const char *failed = "?";
  const esp_app_desc_t *app = esp_app_get_description(); // stamped by scripts/fw_version.py
  ESP_LOGI(TAG, "Booting %s: %s %s, built %s %s", BOARD_NAME, app->project_name, app->version, app->date, app->time);
  // Run above the LVGL task until the start task exists: once ui_init() releases the LVGL lock
  // the GUI builds its pages on this core and would otherwise starve this task (~2 s).
  const UBaseType_t prio = uxTaskPriorityGet(nullptr);
  vTaskPrioritySet(nullptr, LVGL_PORT_TASK_PRIORITY + 1);
  esp_err_t err = run_steps(kFront, sizeof(kFront) / sizeof(kFront[0]), &failed);
  if (err == ESP_OK)
  {
    s_start.done = xSemaphoreCreateBinary();
    if (!s_start.done || xTaskCreatePinnedToCore(start_task, "start", APP_START_TASK_STACK, nullptr, 1, nullptr,
                                                 APP_START_TASK_CORE) != pdPASS)
    {
      vTaskPrioritySet(nullptr, prio);
      failed = "start";
      err = ESP_ERR_NO_MEM;
    }
    else
    {
      vTaskPrioritySet(nullptr, prio);
      xSemaphoreTake(s_start.done, portMAX_DELAY);
      vSemaphoreDelete(s_start.done);
      err = s_start.err;
      failed = s_start.failed;
    }
  }
  vTaskPrioritySet(nullptr, prio);
  if (err != ESP_OK)
  {
    if (failed_step)
    {
      *failed_step = failed;
    }
    return err;
  }
  ESP_LOGI(TAG, "Free heap: internal %u B (min %u B), PSRAM %u B",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
  return ESP_OK;
}

void App_Loop(void)
{
  App_Net_Run();
  App_Ota_Run();
  App_Portal_Run();
  delay(100);
}
