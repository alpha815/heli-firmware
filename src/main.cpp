/**
 * main.cpp
 * Arduino entry point: runs App_Init() and holds the device in a fail-safe trap on error.
 **/

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <esp_system.h>

#include "AppDefaults.h"
#include "app/App.h"

static const char *TAG = "main";

// Logs every failed heap allocation, so an out-of-memory deep in FreeRTOS / newlib is traceable.
static void on_alloc_failed(size_t size, uint32_t caps, const char *func)
{
  esp_rom_printf("alloc failed: %u B, caps 0x%08x, in %s; internal free %u B, largest %u B\n",
                 (unsigned)size, (unsigned)caps, func, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
}

// Parks the device after a fatal init error: repeats the failure on the log, then restarts
// after APP_FAILSAFE_RESTART_S (0 = stay here).
[[noreturn]] static void failsafe_trap(const char *step, esp_err_t err)
{
  const uint32_t since = millis();
  for (;;)
  {
    ESP_LOGE(TAG, "FAIL-SAFE: init step '%s' failed: %s (0x%x)", step, esp_err_to_name(err), (unsigned)err);
    if (APP_FAILSAFE_RESTART_S > 0 && millis() - since >= APP_FAILSAFE_RESTART_S * 1000UL)
    {
      ESP_LOGE(TAG, "FAIL-SAFE: restarting");
      esp_restart();
    }
    delay(APP_FAILSAFE_REPORT_S * 1000UL);
  }
}

void setup()
{
  heap_caps_register_failed_alloc_callback(on_alloc_failed);
  Serial.begin(115200);

  const char *step = "?";
  const esp_err_t err = App_Init(&step);
  if (err != ESP_OK)
  {
    failsafe_trap(step, err);
  }
}

void loop()
{
  App_Loop();
}
