/**
 * App.h
 * Start-up sequence and main loop work, called from main.cpp.
 **/
#pragma once

#include "esp_err.h"

// Runs every init step in order; stops at the first failure and names it in *failed_step.
esp_err_t App_Init(const char **failed_step);

// One pass of the main loop (loopTask, core 1).
void App_Loop(void);
