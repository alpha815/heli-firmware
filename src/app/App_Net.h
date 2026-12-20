/**
 * App_Net.h
 * Wi-Fi station and SNTP time (NetManager + TimeSync), plus the GUI's Wi-Fi hooks
 * (wifi_get_status, wifi_scan_async, wifi_connect_async, wifi_forget).
 * NetManager is driven only from App_Net_Run() on the loop task; GUI hooks queue requests.
 **/
#pragma once

#include "esp_err.h"

// Starts Wi-Fi with the network from App_Config (~2.5 s while the ESP32-C6 co-processor starts).
esp_err_t App_Net_Init(void);
// Loop task, every ~100 ms: drives NetManager, joins, scans and status.
void App_Net_Run(void);

// Any task: connected with an IP.
bool App_Net_IsUp(void);
// Any task: the clock has been set by SNTP.
bool App_Net_TimeValid(void);
