/**
 * OpenMeteoTypes.h
 * Open-Meteo results as plain structs, values as the provider gives them; times in UTC seconds.
 * Missing values: NAN for floats, -1 for integer codes and probabilities.
 * OmForecast is ~8 KB: allocate once, in PSRAM on the device.
 **/
#pragma once

#include <stdint.h>
#include <time.h>

#ifndef OM_HOURS_MAX
#define OM_HOURS_MAX 168 // hourly forecast steps kept (7 days)
#endif
#ifndef OM_DAYS_MAX
#define OM_DAYS_MAX 7
#endif
#ifndef OM_AIR_HOURS_MAX
#define OM_AIR_HOURS_MAX 168
#endif
#define OM_PLACES_MAX 10

struct OmHour
{
  time_t t;          // start of the hour (current: observation time)
  float temp;        // °C, 2 m
  float feels;       // °C, apparent temperature
  float rh;          // %
  float pressure;    // hPa, mean sea level
  float precip;      // mm in the hour (current: the preceding 15 min / hour)
  float windKmh;     // 10 m
  float windDeg;     // direction the wind comes FROM, 0 = north
  float uv;          // UV index, NAN when the model has none
  int16_t wmo;       // WMO weather code, -1 = none
  int8_t pop;        // precipitation probability %, -1 = none (always -1 for current)
  int8_t isDay;      // 1 day, 0 night, -1 unknown
};

struct OmForecast
{
  double lat, lon;   // grid cell the model used
  float elevation;   // m, of that cell
  int32_t utcOffset; // seconds, the place's time zone now
  char timezone[40]; // IANA id
  OmHour current;
  uint16_t nHours;
  OmHour hourly[OM_HOURS_MAX];
  uint8_t nDays;
  time_t day[OM_DAYS_MAX];     // local midnight of each day
  time_t sunrise[OM_DAYS_MAX]; // 0 = none that day (polar)
  time_t sunset[OM_DAYS_MAX];
};

struct OmAirHour
{
  time_t t;
  float pm25;   // µg/m³, NAN = none
  int16_t eaqi; // European AQI (0..100+), -1 = none
};

struct OmAir
{
  OmAirHour current;
  uint16_t nHours;
  OmAirHour hourly[OM_AIR_HOURS_MAX];
};

struct OmPlace
{
  char name[48];
  char admin2[48]; // district, "" if none
  char admin1[48]; // region / province
  char country[40];
  char timezone[40];
  double lat, lon;
  float elevation; // m, NAN if not given
};
