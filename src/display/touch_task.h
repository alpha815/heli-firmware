/**
 * touch_task.h
 * Touch reader task: reads the GSL3680 (I2C + filter, ~1-2 ms) on core 0 when INT fires, so the
 * LVGL task never touches the bus. Falls back to polling if INT is missing or misses touches.
 * Samples (press, newest move, release) are queued so short taps are not lost.
 * Coordinates are native panel coordinates with the board correction applied.
 **/
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "driver/gpio.h"
#include "esp_err.h"
#include "drivers/esp_lcd_touch.h"

#ifdef __cplusplus
extern "C" {
#endif

// Start the task; it then owns tp. int_gpio = GPIO_NUM_NC polls. ESP_OK also if INT setup failed
// (falls back to polling).
esp_err_t touch_task_start(esp_lcd_touch_handle_t tp, gpio_num_t int_gpio);

// Stop the task and release the INT pin. The touch handle is not deleted.
void touch_task_stop(void);

// Next queued sample, or the current state if none (non-blocking, any task). True if more are queued.
bool touch_task_read(uint16_t *x, uint16_t *y, bool *pressed);

#ifdef __cplusplus
}
#endif
