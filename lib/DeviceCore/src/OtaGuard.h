/**
 * OtaGuard.h
 * Firmware update rollback guard: a "pending verify" image is confirmed after the caller reports
 * it healthy for confirmMs without interruption; otherwise it rolls back giveUpMs after boot.
 * A reset while pending also rolls back. Images flashed over USB are never pending.
 **/
#pragma once

#include <stdint.h>

class OtaGuard
{
public:
  enum class State : uint8_t
  {
    None,      // not started from an update
    Pending,   // waiting to be confirmed
    Confirmed, // confirmed in this boot
  };

  // Reads the running image state. giveUpMs is measured from boot (millis()).
  void begin(uint32_t confirmMs, uint32_t giveUpMs);
  // Call regularly; healthy is the caller's verdict (e.g. Wi-Fi up so a new update is possible).
  // May reboot into the previous image.
  void run(bool healthy);

  State state() const { return _state; }
  static const char *stateName(State s); // "none", "pending" or "confirmed"

private:
  State _state = State::None;
  uint32_t _confirmMs = 0;
  uint32_t _giveUpMs = 0;
  uint32_t _healthySinceMs = 0;
  bool _healthy = false;
};
