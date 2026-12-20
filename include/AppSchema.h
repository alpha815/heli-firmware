/**
 * AppSchema.h
 * Maps each GUI metric to its InfluxDB measurement, node tag and field; all Flux queries are
 * built from this table. A metric without a row is shown as "not installed".
 * Values must reach the GUI in base units (°C, %, hPa, km/h, mm, lx, µg/m³, ppm): use `scale`.
 **/
#pragma once

#include <stddef.h>
#include "climate_model.h" // metric_id_t (the GUI's metric list)

// ---------------------------------------------------------------- measurement and nodes
#define SCHEMA_MEASUREMENT "air"
#define SCHEMA_NODE_TAG "loc" // tag that identifies a sensor node (by location, not by board)
#define SCHEMA_NODE_INDOOR "indoor"   // BME680 + SCD41 + SPS30
#define SCHEMA_NODE_OUTDOOR "outdoor" // PM + T/RH
// Optional weather station node:
// #define SCHEMA_NODE_STATION "station"

// Report period per node. Chart gaps up to 2 periods are bridged; longer ones stay gaps.
typedef struct
{
  const char *node;  // a SCHEMA_NODE_* value
  uint16_t period_s; // report period
} schema_node_t;

static const schema_node_t SCHEMA_NODES[] = {
    {SCHEMA_NODE_INDOOR, 60},
    {SCHEMA_NODE_OUTDOOR, 120},
    // {SCHEMA_NODE_STATION, 60},
};
#define SCHEMA_NODE_COUNT (sizeof(SCHEMA_NODES) / sizeof(SCHEMA_NODES[0]))

// ---------------------------------------------------------------- how a metric is made
typedef enum
{
  SCHEMA_RAW,            // field as stored (times scale)
  SCHEMA_AQI_FROM_PM25,  // US EPA AQI from the PM2.5 field (field)
  SCHEMA_HEAT_INDEX,     // NWS heat index from temperature (field) and humidity (field2)
  SCHEMA_PRESSURE_MSL,   // station pressure (field) reduced to sea level with the place's elevation
} schema_kind_t;

typedef struct
{
  metric_id_t metric;
  schema_kind_t kind;
  const char *node;   // a SCHEMA_NODE_* value
  const char *field;  // the field read (the first input for derived kinds)
  const char *field2; // the second input (SCHEMA_HEAT_INDEX: humidity), else NULL
  float scale;        // database unit -> GUI base unit (inputs of derived kinds are scaled first)
} schema_metric_t;

// Included by App_InfluxClient.cpp only (one translation unit).
static const schema_metric_t SCHEMA_METRICS[] = {
    //  metric        kind                   node                 field    field2  scale
    // indoor node
    {M_IN_TEMP,    SCHEMA_RAW,            SCHEMA_NODE_INDOOR,  "t",     NULL,   1.0f}, // BSEC-compensated (alt: SCD41 "t_co2")
    {M_IN_HUM,     SCHEMA_RAW,            SCHEMA_NODE_INDOOR,  "rh",    NULL,   1.0f}, // (alt: "rh_co2")
    {M_IN_CO2,     SCHEMA_RAW,            SCHEMA_NODE_INDOOR,  "co2",   NULL,   1.0f},
    {M_IN_PM1,     SCHEMA_RAW,            SCHEMA_NODE_INDOOR,  "pm1",   NULL,   1.0f},
    {M_IN_PM25,    SCHEMA_RAW,            SCHEMA_NODE_INDOOR,  "pm25",  NULL,   1.0f},
    {M_IN_PM4,     SCHEMA_RAW,            SCHEMA_NODE_INDOOR,  "pm4",   NULL,   1.0f},
    {M_IN_PM10,    SCHEMA_RAW,            SCHEMA_NODE_INDOOR,  "pm10",  NULL,   1.0f},
    {M_IN_AQI,     SCHEMA_AQI_FROM_PM25,  SCHEMA_NODE_INDOOR,  "pm25",  NULL,   1.0f},
    {M_IN_HEAT,    SCHEMA_HEAT_INDEX,     SCHEMA_NODE_INDOOR,  "t",     "rh",   1.0f},
    // outdoor node
    {M_OUT_TEMP,   SCHEMA_RAW,            SCHEMA_NODE_OUTDOOR, "t",     NULL,   1.0f},
    {M_OUT_HUM,    SCHEMA_RAW,            SCHEMA_NODE_OUTDOOR, "rh",    NULL,   1.0f},
    {M_OUT_DEW,    SCHEMA_RAW,            SCHEMA_NODE_OUTDOOR, "dp",    NULL,   1.0f},
    {M_OUT_PM1,    SCHEMA_RAW,            SCHEMA_NODE_OUTDOOR, "pm1",   NULL,   1.0f}, // ATM (alt: CF=1 "pm1c")
    {M_OUT_PM25,   SCHEMA_RAW,            SCHEMA_NODE_OUTDOOR, "pm25",  NULL,   1.0f}, // ATM (alt: CF=1 "pm25c")
    {M_OUT_PM10,   SCHEMA_RAW,            SCHEMA_NODE_OUTDOOR, "pm10",  NULL,   1.0f}, // ATM (alt: "pm10c")
    {M_OUT_AQI,    SCHEMA_AQI_FROM_PM25,  SCHEMA_NODE_OUTDOOR, "pm25",  NULL,   1.0f},
    {M_OUT_HEAT,   SCHEMA_HEAT_INDEX,     SCHEMA_NODE_OUTDOOR, "t",     "rh",   1.0f},
    // pressure: the indoor BME680 serves for outdoors too (same value)
    {M_OUT_PRESS,  SCHEMA_PRESSURE_MSL,   SCHEMA_NODE_INDOOR,  "p",     NULL,   1.0f},
    // weather station: M_OUT_WIND, M_OUT_WDIR, M_OUT_GUST, M_OUT_RAIN, M_OUT_LUX stay
    // "not installed" until rows like these are added:
    // {M_OUT_WIND, SCHEMA_RAW, SCHEMA_NODE_STATION, "w_speed", NULL, 3.6f}, // if stored in m/s
    // {M_OUT_WDIR, SCHEMA_RAW, SCHEMA_NODE_STATION, "w_dir",   NULL, 1.0f},
};
#define SCHEMA_METRIC_COUNT (sizeof(SCHEMA_METRICS) / sizeof(SCHEMA_METRICS[0]))
