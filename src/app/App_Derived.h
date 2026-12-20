/**
 * App_Derived.h
 * Derived metrics (AQI, heat index, sea-level pressure) and chart gap bridging.
 * All functions use GUI base units and propagate NAN.
 **/
#pragma once

#include <stdint.h>

float App_Derived_AqiFromPm25(float pm25);              // US EPA AQI (2024 breakpoints), 0..500
float App_Derived_HeatIndex(float tC, float rh);         // NWS heat index, °C (= tC when cool)
float App_Derived_PressureMsl(float p, float elevation); // station hPa -> sea level hPa (ISA)

// Linearly fills interior NAN runs of at most maxRun points; longer runs and edge runs stay gaps.
void App_Derived_Bridge(float *y, int n, int maxRun);
