/**
 * App_DataTask.cpp
 * Network task for the data clients; GUI refresh and busy hooks.
 **/

#include "App_DataTask.h"

#include <Arduino.h>
#include <esp_log.h>
#include <time.h>

#include "AppDefaults.h"
#include "App_InfluxClient.h"
#include "App_OpenMeteoClient.h"
#include "climate_model.h"
#include "platform_hooks.h"

static const char *TAG = "data";

static TaskHandle_t s_task;
static volatile int s_busy; // written by the data task only; read by the GUI

static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static struct
{
  bool pending; // from climate_refresh until its cb has run
  refresh_cb_t cb;
  void *user;
} s_ref;

// Services every client and returns the first error. force: fetch now, ignoring poll timers.
static esp_err_t service_all(time_t now, bool force)
{
  esp_err_t err = App_OpenMeteoClient_Service(now, force);
  const esp_err_t e = App_InfluxClient_Service(now, force);
  if (err == ESP_OK)
  {
    err = e;
  }
  return err;
}

// A query is due now: loop again without waiting. One query per pass keeps interactive
// requests from queueing behind a long cache warm-up.
static bool more_work(void)
{
  return App_InfluxClient_HasWork(time(nullptr));
}

static void data_task(void *)
{
  UBaseType_t lowWater = 0;
  bool more = false;
  for (;;)
  {
    ulTaskNotifyTake(pdTRUE, more ? 0 : pdMS_TO_TICKS(1000));

    portENTER_CRITICAL(&s_mux);
    const bool force = s_ref.pending;
    const refresh_cb_t cb = s_ref.cb;
    void *const user = s_ref.user;
    portEXIT_CRITICAL(&s_mux);

    esp_err_t err = service_all(time(nullptr), force);

    if (force)
    {
      // the refresh is done when every query it made due has run
      while (more_work())
      {
        const esp_err_t e = service_all(time(nullptr), false);
        if (err == ESP_OK)
        {
          err = e;
        }
      }
      portENTER_CRITICAL(&s_mux);
      s_ref.pending = false; // before cb: it may ask again
      s_ref.cb = nullptr;
      portEXIT_CRITICAL(&s_mux);
      ESP_LOGI(TAG, "refresh: %s", esp_err_to_name(err));
      if (cb)
      {
        cb(err, user);
      }
    }

    more = more_work();

    const UBaseType_t hw = uxTaskGetStackHighWaterMark(nullptr);
    if (!lowWater || hw < lowWater)
    {
      lowWater = hw;
      ESP_LOGD(TAG, "stack headroom %u B", (unsigned)hw);
    }
  }
}

esp_err_t App_DataTask_Start(void)
{
  if (s_task)
  {
    return ESP_OK;
  }
  if (xTaskCreatePinnedToCore(data_task, "data", APP_DATA_TASK_STACK, nullptr, APP_DATA_TASK_PRIO, &s_task,
                              APP_DATA_TASK_CORE) != pdPASS)
  {
    ESP_LOGE(TAG, "task create failed");
    return ESP_ERR_NO_MEM;
  }
  return ESP_OK;
}

void App_DataTask_Wake(void)
{
  if (s_task)
  {
    xTaskNotifyGive(s_task);
  }
}

void App_DataTask_BusyBegin(void)
{
  s_busy = s_busy + 1;
}

void App_DataTask_BusyEnd(void)
{
  if (s_busy > 0)
  {
    s_busy = s_busy - 1;
  }
}

// ---- GUI hooks ----

bool data_busy(void)
{
  return s_busy > 0;
}

esp_err_t climate_refresh(refresh_cb_t cb, void *user)
{
  if (!s_task)
  {
    return ESP_ERR_INVALID_STATE;
  }
  portENTER_CRITICAL(&s_mux);
  if (s_ref.pending)
  {
    portEXIT_CRITICAL(&s_mux);
    return ESP_ERR_INVALID_STATE; // one at a time; cb is not called
  }
  s_ref.pending = true;
  s_ref.cb = cb;
  s_ref.user = user;
  portEXIT_CRITICAL(&s_mux);
  App_DataTask_Wake();
  return ESP_OK;
}
