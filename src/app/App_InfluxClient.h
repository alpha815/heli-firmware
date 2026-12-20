/**
 * App_InfluxClient.h
 * Sensor data for the GUI (climate_model.h) from InfluxDB, with queries built from AppSchema.h.
 * Live values, today's low/high, and per-range chart series cached in PSRAM; derived metrics
 * via App_Derived. Getters copy out under a mutex; network work runs on the data task.
 **/
#pragma once

#include <stdbool.h>
#include <time.h>
#include "esp_err.h"

// Allocates caches and the client.
esp_err_t App_InfluxClient_Init(void);

// Data task only: runs at most one due query. force marks everything due and retries all gaps;
// it also returns an error while network, clock or token is missing.
esp_err_t App_InfluxClient_Service(time_t now, bool force);

// Data task only: a query is due now (call Service again without waiting).
bool App_InfluxClient_HasWork(time_t now);
