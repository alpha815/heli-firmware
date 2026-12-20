/**
 * App_Ota.h
 * Firmware update: writes an image to the spare partition, verifies it and boots it.
 * A new image is confirmed after Wi-Fi has been up for APP_OTA_CONFIRM_MS, else rolled back.
 * Implements the GUI hooks ota_get_status and ota_dismiss.
 **/
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

// Starts the rollback guard.
esp_err_t App_Ota_Init(void);
// Loop task: rollback guard and the restart after an update.
void App_Ota_Run(void);

// Starts an update of total bytes (one at a time). Any error ends it; see App_Ota_Error().
esp_err_t App_Ota_Begin(uint32_t total);
// Appends the next piece of the image (any size, in order).
esp_err_t App_Ota_Write(const void *data, size_t n);
// Verifies the image and sets it to boot (~20 s, blocking); restarts shortly after.
esp_err_t App_Ota_Finish(void);
// Cancels the update with a reason.
void App_Ota_Abort(const char *why);

bool App_Ota_Busy(void);                // an update is being written or checked
void App_Ota_Error(char *out, size_t n); // reason for the last failure
uint32_t App_Ota_MaxSize(void);         // spare partition size in bytes
