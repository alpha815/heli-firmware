/**
 * Secrets.example.h
 * Optional build-time defaults. Copy to include/Secrets.h (git-ignored) and fill in.
 * Used on first start and after a factory reset; values set on the device take precedence.
 * Without it (or with -DAPP_USE_SECRETS=0) everything is set up on the device.
 **/
#pragma once

#define SECRET_WIFI_SSID ""
#define SECRET_WIFI_PASS ""
#define SECRET_INFLUX_URL "" // http://host:8086
#define SECRET_INFLUX_ORG ""
#define SECRET_INFLUX_BUCKET ""
#define SECRET_INFLUX_TOKEN ""
