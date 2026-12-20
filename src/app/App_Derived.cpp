/**
 * App_Derived.cpp
 * AQI, heat index, sea-level pressure and gap bridging.
 **/

#include "App_Derived.h"

#include <math.h>

// US EPA PM2.5 breakpoints (2024 revision): {conc lo, conc hi, AQI lo, AQI hi}.
// Concentration is truncated to 0.1 µg/m³ first, as EPA specifies.
float App_Derived_AqiFromPm25(float pm25)
{
  if (!isfinite(pm25))
  {
    return NAN;
  }
  static const float bp[][4] = {
      {0.0f, 9.0f, 0, 50},       {9.1f, 35.4f, 51, 100},     {35.5f, 55.4f, 101, 150},
      {55.5f, 125.4f, 151, 200}, {125.5f, 225.4f, 201, 300}, {225.5f, 325.4f, 301, 500},
  };
  const float c = floorf(fmaxf(pm25, 0.0f) * 10.0f) / 10.0f;
  for (const auto &b : bp)
  {
    if (c <= b[1])
    {
      return b[2] + (b[3] - b[2]) * (fmaxf(c, b[0]) - b[0]) / (b[1] - b[0]);
    }
  }
  return 500.0f;
}

// NWS heat index (Steadman, then Rothfusz with adjustments), blended toward the air temperature
// between 10 and 20 °C so cool readings report their own temperature.
float App_Derived_HeatIndex(float tC, float rh)
{
  if (!isfinite(tC) || !isfinite(rh))
  {
    return NAN;
  }
  const double T = tC * 9.0 / 5.0 + 32.0;
  double hi = 0.5 * (T + 61.0 + (T - 68.0) * 1.2 + rh * 0.094);
  if ((hi + T) / 2.0 >= 80.0)
  {
    hi = -42.379 + 2.04901523 * T + 10.14333127 * rh - 0.22475541 * T * rh - 0.00683783 * T * T -
         0.05481717 * rh * rh + 0.00122874 * T * T * rh + 0.00085282 * T * rh * rh - 0.00000199 * T * T * rh * rh;
    if (rh < 13 && T >= 80 && T <= 112)
    {
      hi -= ((13 - rh) / 4) * sqrt((17 - fabs(T - 95)) / 17);
    }
    else if (rh > 85 && T >= 80 && T <= 87)
    {
      hi += ((rh - 85) / 10) * ((87 - T) / 5);
    }
  }
  const double w = fmin(1.0, fmax(0.0, (tC - 10.0) / 10.0));
  return (float)(tC + w * ((hi - 32.0) * 5.0 / 9.0 - tC));
}

// International barometric formula (ISA, 15 °C at sea level); used for live values and charts alike.
float App_Derived_PressureMsl(float p, float elevation)
{
  if (!isfinite(p) || !isfinite(elevation))
  {
    return NAN;
  }
  return (float)(p * pow(1.0 - 0.0065 * elevation / 288.15, -5.255));
}

void App_Derived_Bridge(float *y, int n, int maxRun)
{
  if (maxRun <= 0)
  {
    return;
  }
  int last = -1; // index of the last finite point
  for (int i = 0; i < n; i++)
  {
    if (!isfinite(y[i]))
    {
      continue;
    }
    const int run = i - last - 1;
    if (last >= 0 && run > 0 && run <= maxRun)
    {
      for (int k = 1; k <= run; k++)
      {
        y[last + k] = y[last] + (y[i] - y[last]) * (float)k / (float)(run + 1);
      }
    }
    last = i;
  }
}
