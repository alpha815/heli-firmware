/**
 * App_Display.cpp
 * Panel, touch, LVGL and GUI start-up; backlight on after the first frame.
 **/

#include "App_Display.h"

#include <Arduino.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <lvgl.h>

#include "AppDefaults.h"
#include "display/esp_lcd_jc8012.h"
#include "display/lv_port.h"
#include "platform_hooks.h"
#include "display/touch_task.h"
#include "ui.h"

// Panel is 800x1280 portrait, GUI is 1280x800 landscape: clockwise rotation, 0 or 90.
#ifndef DISPLAY_ROTATION_DEG
#define DISPLAY_ROTATION_DEG 90
#endif
static_assert(DISPLAY_ROTATION_DEG == 0 || DISPLAY_ROTATION_DEG == 90, "DISPLAY_ROTATION_DEG must be 0 or 90");

static const char *TAG = "display";

static esp_err_t board_lcd_init(lvgl_port_config_t *lv_cfg)
{
  jc8012_lcd_config_t lcd_cfg = JC8012_LCD_DEFAULT_CONFIG();
  lcd_cfg.enable_touch = false; // started later by touch_init_task
  lcd_cfg.brightness = 0;       // dark until the GUI's first frame is on the panel
  esp_err_t err = jc8012_lcd_init(&lcd_cfg);
  if (err != ESP_OK)
  {
    return err;
  }

  lv_cfg->panel = jc8012_lcd_get_panel();
  // Touch runs in its own INT-driven task; LVGL reads its samples ("not pressed" until it runs).
  lv_cfg->touch_read = touch_task_read;
  lv_cfg->hor_res = jc8012_lcd_get_width();
  lv_cfg->ver_res = jc8012_lcd_get_height();
  lv_cfg->rotation = (lvgl_port_rotation_t)(DISPLAY_ROTATION_DEG / 90); // PPA, touch follows
  return ESP_OK;
}

// Loads the GSL3680 firmware (~1.3 s of I2C) on the other core so the boot screen need not wait.
static void touch_init_task(void *arg)
{
  (void)arg;
  const uint32_t t0 = millis();
  esp_err_t err = jc8012_touch_init();
  esp_lcd_touch_handle_t tp = jc8012_touch_get_handle();
  if (err == ESP_OK && tp)
  {
    err = touch_task_start(tp, jc8012_touch_get_int_gpio());
  }
  if (err == ESP_OK)
  {
    ESP_LOGI(TAG, "touch ready in %u ms (at %u ms), stack headroom %u B", (unsigned)(millis() - t0),
             (unsigned)millis(), (unsigned)uxTaskGetStackHighWaterMark(nullptr));
  }
  else
  {
    ESP_LOGE(TAG, "touch not available: %s (the display runs without it)", esp_err_to_name(err));
  }
  vTaskDelete(nullptr);
}

// Set by the LVGL task once the first frame is rendered.
static volatile bool s_first_frame = false;
static esp_timer_handle_t s_bl_timer;
static uint32_t s_bl_t0;
static uint8_t s_brightness;

// esp_timer callback (5 ms): turns the backlight on once the first frame is on the panel.
static void backlight_poll(void *arg)
{
  (void)arg;
  const uint32_t waited = millis() - s_bl_t0;
  const bool shown = s_first_frame && lvgl_port_wait_shown(0);
  if (!shown && waited < APP_FIRST_FRAME_WAIT_MS)
  {
    return;
  }
  esp_timer_stop(s_bl_timer);
  display_set_backlight(s_brightness);
  if (shown)
  {
    ESP_LOGI(TAG, "boot screen on the panel %u ms after ui_init: backlight on", (unsigned)waited);
  }
  else
  {
    ESP_LOGW(TAG, "no frame on the panel after %u ms: backlight on anyway", (unsigned)waited);
  }
}
static void first_frame_cb(lv_event_t *e)
{
  (void)e;
  s_first_frame = true;
}

esp_err_t App_Display_Init(void)
{
  lvgl_port_config_t lv_cfg;
  esp_err_t err = board_lcd_init(&lv_cfg);
  if (err != ESP_OK)
  {
    ESP_LOGE(TAG, "LCD init failed: %s", esp_err_to_name(err));
    return err;
  }
  if (xTaskCreatePinnedToCore(touch_init_task, "touch_init", APP_TOUCH_INIT_STACK, nullptr, APP_TOUCH_INIT_PRIO,
                              nullptr, APP_TOUCH_INIT_CORE) != pdPASS)
  {
    ESP_LOGE(TAG, "touch init task: out of memory (the display runs without touch)");
  }

  err = lvgl_port_init(&lv_cfg);
  if (err != ESP_OK)
  {
    ESP_LOGE(TAG, "LVGL port init failed: %s", esp_err_to_name(err));
    return err;
  }

  {
    LvglLock lock; // ui_init() must run with the LVGL lock held (ui.h)
    ui_init();
    ui_set_home_timeout(APP_HOME_TIMEOUT_MS);
    lv_display_add_event_cb(lvgl_port_get_display(), first_frame_cb, LV_EVENT_REFR_READY, nullptr);
  }
  ESP_LOGI(TAG, "ui_init done, loopTask stack headroom %u B", (unsigned)uxTaskGetStackHighWaterMark(nullptr));

  // Backlight on once the first frame is shown, polled from an esp_timer because the LVGL task
  // keeps this core busy while the GUI builds its pages.
  display_cfg_t disp_cfg;
  display_cfg_load(&disp_cfg);
  s_brightness = disp_cfg.brightness;
  s_bl_t0 = millis();
  const esp_timer_create_args_t ta = {backlight_poll, nullptr, ESP_TIMER_TASK, "backlight", true};
  if (esp_timer_create(&ta, &s_bl_timer) != ESP_OK || esp_timer_start_periodic(s_bl_timer, 5000) != ESP_OK)
  {
    display_set_backlight(s_brightness); // no timer: on now (the panel was cleared to black)
  }
  return ESP_OK;
}
