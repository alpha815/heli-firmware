/**
 * App_DataTask.h
 * Single task that performs all network I/O for the data clients, one request at a time.
 * Wakes every second (or on App_DataTask_Wake) and runs each client's Service().
 * Also implements the GUI hooks climate_refresh (pull-to-refresh) and data_busy.
 **/
#pragma once

#include "esp_err.h"

// Creates the data task.
esp_err_t App_DataTask_Start(void);
// Any task: a request is waiting, run the services now.
void App_DataTask_Wake(void);

// Data task only: bracket each server request (data_busy() is true in between).
void App_DataTask_BusyBegin(void);
void App_DataTask_BusyEnd(void);
