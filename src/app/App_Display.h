/**
 * App_Display.h
 * Panel (JC8012P4A1, MIPI-DSI), touch, LVGL port and GUI start-up.
 **/
#pragma once

#include "esp_err.h"

// Brings up the panel, LVGL and the GUI; touch starts in the background and is optional.
// The backlight turns on once the boot screen is on the panel.
esp_err_t App_Display_Init(void);
