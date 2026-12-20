/**
 * NetManager.h
 * Wi-Fi station with reconnect, setup hotspot (AP+STA), async scan, live join of a new network
 * and mDNS (<hostname>.local, _http._tcp when httpPort is set).
 * Call run() regularly from one task; all other calls from that same task.
 **/
#pragma once

#include <Arduino.h>
#include <WiFi.h>

class NetManager
{
public:
  static constexpr size_t kSsidMax = 32;
  static constexpr size_t kPassMax = 64;

  struct Config
  {
    const char *ssid; // empty: hotspot only (copied)
    const char *pass; // copied
    const char *hostname;
    const char *apSsid; // nullptr or empty: no hotspot (Wi-Fi is set up some other way)
    const char *apPass; // >= 8 chars, or empty for an open AP
    uint32_t apFallbackMs;   // hotspot opens after the station has been down this long
    uint32_t apCloseDelayMs; // hotspot closes after the station has been up this long
    uint32_t retryMs;         // reconnect attempt interval while down
    uint32_t apClientRetryMs; // ...while the hotspot has a device connected (each attempt scans all channels)
    uint16_t httpPort; // 0: don't advertise a web server
  };

  enum class Scan : uint8_t
  {
    Idle,
    Starting, // waiting for the radio to accept the scan
    Running,
    Done, // results readable until scanClear() or the next scan
    Failed,
  };

  enum class Join : uint8_t
  {
    Idle,
    Trying,
    Ok,
    Failed,
  };

  enum class JoinError : uint8_t
  {
    None,
    NotFound, // no network with that name in range
    Auth,     // wrong password (or the access point refused the handshake)
    Security, // found, but its security type doesn't match or isn't supported
    Timeout,
  };

  struct Network
  {
    char ssid[kSsidMax + 1];
    int8_t rssi;
    uint8_t channel;
    wifi_auth_mode_t auth;
  };

  // Copies the credentials, starts the station (or the hotspot if there is no SSID) and mDNS.
  void begin(const Config &cfg);
  // Drives reconnects, hotspot open/close, scan and join. Call regularly.
  void run();

  bool connected() const { return WiFi.isConnected(); }
  const char *ssid() const { return _ssid; } // current credentials (empty: none)
  bool apActive() const { return _apActive; }
  bool apForced() const { return _apForced; }
  // Keeps the hotspot open regardless of the station state; off closes it now if connected.
  void setApForced(bool on);
  uint32_t apCloseInMs() const; // hotspot closes in this long (0: not scheduled)
  bool mdnsActive() const { return _mdns; }
  int8_t rssi() const { return connected() ? (int8_t)WiFi.RSSI() : 0; } // dBm, 0 when down
  IPAddress ip() const { return WiFi.localIP(); }   // station address
  IPAddress apIp() const { return WiFi.softAPIP(); } // hotspot address
  uint32_t connects() const { return _connects; }     // successful station connections
  uint32_t downSinceMs() const { return _downSinceMs; } // millis() when the link went down (valid while down)

  // Starts an async scan; pauses station connect attempts while down. false: scan or join running.
  bool startScan();
  Scan scanState() const { return _scan; }
  int16_t scanCount() const { return _scan == Scan::Done ? _scanCount : 0; } // 0 unless Done
  bool scanResult(int16_t i, Network &out) const; // false: no results or index out of range
  void scanClear(); // frees the results; state back to Idle (Failed stays readable until the next scan)

  // Tries new credentials; on success they replace the current ones, on failure the previous
  // network is rejoined. false: busy or invalid.
  bool join(const char *ssid, const char *pass, uint32_t timeoutMs);
  void forget(); // drops the current credentials and disconnects (the hotspot opens, if configured)
  Join joinState() const { return _join; }
  JoinError joinError() const { return _joinErr; } // valid when joinState() is Failed
  const char *joinSsid() const { return _joinSsid; } // SSID of the last join attempt
  uint8_t joinReason() const { return _joinReason; } // last WIFI_REASON_* seen during the attempt
  uint32_t joinElapsedMs() const; // duration of the current or last join (0: none)

  static const char *joinErrorName(JoinError e); // short lowercase name, "" for None

private:
  void startAp();
  void stopAp();
  void connectSaved();
  void runScan(uint32_t now);
  void runJoin(uint32_t now, bool up);
  void endJoin(JoinError err);
  void onDisconnect(uint8_t reason);

  Config _cfg = {};
  char _ssid[kSsidMax + 1] = {};
  char _pass[kPassMax + 1] = {};
  bool _apActive = false;
  bool _apForced = false;
  bool _mdns = false;
  bool _wasConnected = false;
  uint32_t _downSinceMs = 0;
  uint32_t _upSinceMs = 0;
  uint32_t _lastRetryMs = 0;
  uint32_t _connects = 0;

  Scan _scan = Scan::Idle;
  int16_t _scanCount = 0;
  uint32_t _scanStartMs = 0;
  bool _staPaused = false; // station connect attempts paused for a scan

  Join _join = Join::Idle;
  JoinError _joinErr = JoinError::None;
  char _joinSsid[kSsidMax + 1] = {};
  char _joinPass[kPassMax + 1] = {};
  uint32_t _joinStartMs = 0;
  uint32_t _joinTimeoutMs = 0;
  uint32_t _joinEndMs = 0;
  bool _joinBegun = false;
  // Written by the Wi-Fi event task, read by run().
  volatile uint8_t _joinReason = 0;
  volatile uint8_t _authFails = 0;
  volatile uint8_t _notFound = 0;
  volatile uint8_t _secFails = 0;
};
