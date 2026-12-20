/**
 * TimeSync.cpp
 * SNTP setup, manual clock setting and epoch helpers.
 **/
#include "TimeSync.h"

#include <Arduino.h>
#include <esp_sntp.h>
#include <sys/time.h>
#include <time.h>

static volatile uint32_t s_syncCount;
static volatile uint32_t s_lastSync;
static volatile TimeSync::Source s_source = TimeSync::Source::None;

static void onSync(struct timeval *tv)
{
  s_syncCount = s_syncCount + 1;
  s_lastSync = (uint32_t)tv->tv_sec;
  s_source = TimeSync::Source::Ntp;
}

void TimeSync::begin(const char *server1, const char *server2, uint32_t validAfterEpoch, uint32_t syncIntervalMs)
{
  _validAfter = validAfterEpoch;
  sntp_set_time_sync_notification_cb(onSync);
  esp_sntp_set_sync_interval(syncIntervalMs); // keeps polling on its own; failed polls are retried
  configTime(0, 0, server1, server2);
}

bool TimeSync::set(uint64_t epochMs)
{
  if (epochMs / 1000 < _validAfter)
    return false;
  struct timeval tv = {
      .tv_sec = (time_t)(epochMs / 1000),
      .tv_usec = (suseconds_t)((epochMs % 1000) * 1000),
  };
  if (settimeofday(&tv, nullptr) != 0)
    return false;
  s_lastSync = (uint32_t)tv.tv_sec;
  s_source = Source::Manual;
  s_syncCount = s_syncCount + 1;
  return true;
}

TimeSync::Source TimeSync::source() const
{
  return s_source;
}

bool TimeSync::valid() const
{
  return (uint32_t)time(nullptr) >= _validAfter;
}

uint32_t TimeSync::now() const
{
  return valid() ? (uint32_t)time(nullptr) : 0;
}

uint64_t TimeSync::nowMs() const
{
  if (!valid())
    return 0;
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return (uint64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

uint32_t TimeSync::msToEpoch(uint32_t millisValue) const
{
  uint64_t nowEpochMs = nowMs();
  if (nowEpochMs == 0)
    return 0;
  int32_t delta = (int32_t)(millisValue - millis()); // negative = in the past
  return (uint32_t)(((int64_t)nowEpochMs + delta + 500) / 1000);
}

uint32_t TimeSync::syncCount() const
{
  return s_syncCount;
}

uint32_t TimeSync::lastSyncEpoch() const
{
  return s_lastSync;
}
