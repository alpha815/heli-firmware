/**
 * OtaGuard.cpp
 * Confirms or rolls back a pending OTA image based on uptime health.
 **/
#include "OtaGuard.h"

#include <Arduino.h>
#include <esp_ota_ops.h>

// Overrides the core's weak default (which confirms every update right at boot).
extern "C" bool verifyRollbackLater()
{
  return true;
}

void OtaGuard::begin(uint32_t confirmMs, uint32_t giveUpMs)
{
  _confirmMs = confirmMs;
  _giveUpMs = giveUpMs;

  esp_ota_img_states_t st;
  const esp_partition_t *running = esp_ota_get_running_partition();
  if (running && esp_ota_get_state_partition(running, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY)
    _state = State::Pending;
}

void OtaGuard::run(bool healthy)
{
  if (_state != State::Pending)
    return;

  const uint32_t now = millis();
  if (healthy && !_healthy)
    _healthySinceMs = now;
  _healthy = healthy;

  if (healthy && now - _healthySinceMs >= _confirmMs)
  {
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK)
      _state = State::Confirmed;
    return;
  }

  if (now >= _giveUpMs)
  {
    Serial.println("update not confirmed in time, rolling back");
    Serial.flush();
    esp_ota_mark_app_invalid_rollback_and_reboot(); // returns only if there is nothing to roll back to
    esp_ota_mark_app_valid_cancel_rollback();
    _state = State::Confirmed;
  }
}

const char *OtaGuard::stateName(State s)
{
  switch (s)
  {
  case State::Pending:
    return "pending";
  case State::Confirmed:
    return "confirmed";
  default:
    return "none";
  }
}
