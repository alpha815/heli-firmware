/**
 * App_Portal.h
 * Device page: a short-lived local web server for database settings and firmware upload.
 * Opened from the GUI (keys_portal_start/stop) for APP_PORTAL_OPEN_S. API requests need the
 * pairing code shown on screen; the token is write-only. Plain http on the local network.
 **/
#pragma once

#include "esp_err.h"

// Prepares the portal (the server starts only when the GUI opens it).
esp_err_t App_Portal_Init(void);
// Loop task: timeouts, GUI callback, stopping the server.
void App_Portal_Run(void);
