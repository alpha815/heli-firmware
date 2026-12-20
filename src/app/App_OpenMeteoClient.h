/**
 * App_OpenMeteoClient.h
 * Forecast, area air quality and place search for the GUI over lib/OpenMeteo
 * (weather_get, weather_get_status, location_search_async).
 * Polls every APP_OM_POLL_S for the configured place; data in PSRAM, copied out under a mutex.
 **/
#pragma once

#include <stdbool.h>
#include <time.h>
#include "esp_err.h"

// Allocates buffers and configures the client.
esp_err_t App_OpenMeteoClient_Init(void);
// Data task only: runs a pending search and a due (or forced) fetch. ESP_OK unless that fetch
// failed; with force, also an error while network or clock is not ready.
esp_err_t App_OpenMeteoClient_Service(time_t now, bool force);

// Any task: elevation (m) of the place's forecast cell, NAN until the first forecast.
float App_OpenMeteoClient_Elevation(void);
