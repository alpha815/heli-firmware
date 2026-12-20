/**
 * TimeSync.h
 * SNTP time (UTC) with optional manual setting; the next SNTP sync replaces a manual time.
 * The system clock keeps running across Wi-Fi outages once set.
 **/
#pragma once

#include <stdbool.h>
#include <stdint.h>

class TimeSync
{
public:
  enum class Source : uint8_t
  {
    None,
    Ntp,
    Manual,
  };

  // Starts SNTP. Server strings must stay valid for the program's lifetime (the client keeps the
  // pointers). The clock counts as valid once it reads >= validAfterEpoch.
  void begin(const char *server1, const char *server2, uint32_t validAfterEpoch, uint32_t syncIntervalMs);
  bool set(uint64_t epochMs); // false: before validAfterEpoch. Counts as a sync.
  Source source() const;      // where the last setting came from

  bool valid() const;              // clock has been set
  uint32_t now() const;            // epoch seconds (0 if not valid)
  uint64_t nowMs() const;          // epoch milliseconds (0 if not valid)
  uint32_t msToEpoch(uint32_t millisValue) const; // a past/future millis() → epoch s, rounded
  uint32_t syncCount() const;      // SNTP syncs plus manual settings since boot
  uint32_t lastSyncEpoch() const;  // 0 = never

private:
  uint32_t _validAfter = 0;
};
