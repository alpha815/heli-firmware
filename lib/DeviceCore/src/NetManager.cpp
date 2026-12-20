/**
 * NetManager.cpp
 * Wi-Fi station/hotspot state machine: reconnect pacing, scan, join and mDNS.
 **/
#include "NetManager.h"

#include <ESPmDNS.h>

static constexpr uint32_t kScanStartMs = 3000;  // radio must accept the scan within this
static constexpr uint32_t kBeginRetryMs = 500;  // station start refused (busy): retry this often
static constexpr uint8_t kJoinFailCount = 2;    // same failure this many times ends a join early

static bool is_auth_reason(uint8_t r)
{
  return r == WIFI_REASON_AUTH_FAIL || r == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || r == WIFI_REASON_HANDSHAKE_TIMEOUT ||
         r == WIFI_REASON_MIC_FAILURE || r == WIFI_REASON_802_1X_AUTH_FAILED;
}

static bool is_security_reason(uint8_t r)
{
  return r == WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY || r == WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD;
}

// Stops any connect attempt and starts one with these credentials. false: the radio refused.
// autoReconnect: let the core retry by itself after a failure (every ~2 s).
static bool sta_begin(const char *ssid, const char *pass, bool autoReconnect)
{
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, false);
  const bool ok = WiFi.begin(ssid, pass) != WL_CONNECT_FAILED;
  WiFi.setAutoReconnect(autoReconnect);
  return ok;
}

void NetManager::begin(const Config &cfg)
{
  _cfg = cfg;
  strlcpy(_ssid, cfg.ssid ? cfg.ssid : "", sizeof(_ssid));
  strlcpy(_pass, cfg.pass ? cfg.pass : "", sizeof(_pass));
  _downSinceMs = millis();
  _lastRetryMs = millis();

  WiFi.persistent(false); // credentials are kept by the caller, not in the Wi-Fi NVS area
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(_cfg.hostname);
  WiFi.setAutoReconnect(true);
  WiFi.onEvent([this](arduino_event_id_t, arduino_event_info_t info) { onDisconnect(info.wifi_sta_disconnected.reason); },
               ARDUINO_EVENT_WIFI_STA_DISCONNECTED);

  if (_ssid[0])
    WiFi.begin(_ssid, _pass);
  else
    startAp();

  _mdns = MDNS.begin(_cfg.hostname);
  if (_mdns && _cfg.httpPort)
    MDNS.addService("http", "tcp", _cfg.httpPort);
}

void NetManager::run()
{
  const uint32_t now = millis();
  const bool up = connected();

  if (up && !_wasConnected)
  {
    _connects++;
    _upSinceMs = now;
  }
  if (!up && _wasConnected)
    _downSinceMs = now;
  _wasConnected = up;

  runScan(now);
  runJoin(now, up);
  const bool busy = _scan == Scan::Starting || _scan == Scan::Running || _join == Join::Trying;

  if (up)
  {
    if (_apActive && !_apForced && !busy && now - _upSinceMs >= _cfg.apCloseDelayMs)
      stopAp();
    return;
  }

  if (!_ssid[0] || busy)
    return; // hotspot only, or the station is in use

  // With the hotspot up the core does not retry by itself: each attempt scans all channels, and
  // the hotspot shares the radio, so a constant retry loop makes it hard to find and join.
  // Fewer attempts still while a device is connected to it (someone may be setting it up).
  const uint32_t retryMs = _apActive && WiFi.softAPgetStationNum() > 0 ? _cfg.apClientRetryMs : _cfg.retryMs;
  if (now - _lastRetryMs >= retryMs)
  {
    _lastRetryMs = now;
    connectSaved();
  }

  if (!_apActive && now - _downSinceMs >= _cfg.apFallbackMs)
    startAp();
}

void NetManager::setApForced(bool on)
{
  const bool wasForced = _apForced;
  _apForced = on;
  if (on && !_apActive)
    startAp();
  // Turned off while connected: close now (the close delay is for a fresh connection, so a setup
  // page can still show the result). Otherwise the automatic rules decide.
  const bool busy = _scan == Scan::Starting || _scan == Scan::Running || _join == Join::Trying;
  if (!on && wasForced && _apActive && connected() && !busy)
    stopAp();
}

uint32_t NetManager::apCloseInMs() const
{
  if (!_apActive || _apForced || !connected())
    return 0;
  const uint32_t up = millis() - _upSinceMs;
  return up >= _cfg.apCloseDelayMs ? 1 : _cfg.apCloseDelayMs - up;
}

// ---------------- scan ----------------

bool NetManager::startScan()
{
  if (_scan == Scan::Starting || _scan == Scan::Running || _join == Join::Trying)
    return false;
  WiFi.scanDelete();
  _scanCount = 0;
  if (!connected() && _ssid[0])
  {
    // A connect attempt in progress makes the radio refuse to scan.
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false, false);
    _staPaused = true;
  }
  _scan = Scan::Starting;
  _scanStartMs = millis();
  return true;
}

void NetManager::runScan(uint32_t now)
{
  if (_scan == Scan::Starting)
  {
    if (WiFi.scanNetworks(true, false) == WIFI_SCAN_RUNNING)
      _scan = Scan::Running;
    else if (now - _scanStartMs >= kScanStartMs)
      _scan = Scan::Failed;
  }
  else if (_scan == Scan::Running)
  {
    const int16_t n = WiFi.scanComplete();
    if (n >= 0)
    {
      _scanCount = n;
      _scan = Scan::Done;
    }
    else if (n == WIFI_SCAN_FAILED)
    {
      _scan = Scan::Failed;
    }
  }

  if (_staPaused && (_scan == Scan::Done || _scan == Scan::Failed))
  {
    _staPaused = false;
    connectSaved();
  }
}

bool NetManager::scanResult(int16_t i, Network &out) const
{
  if (_scan != Scan::Done || i < 0 || i >= _scanCount)
    return false;
  strlcpy(out.ssid, WiFi.SSID(i).c_str(), sizeof(out.ssid));
  out.rssi = (int8_t)WiFi.RSSI(i);
  out.channel = (uint8_t)WiFi.channel(i);
  out.auth = WiFi.encryptionType(i);
  return true;
}

void NetManager::scanClear()
{
  if (_scan == Scan::Starting || _scan == Scan::Running)
    return;
  WiFi.scanDelete();
  _scanCount = 0;
  if (_scan == Scan::Done)
    _scan = Scan::Idle;
}

// ---------------- join ----------------

bool NetManager::join(const char *ssid, const char *pass, uint32_t timeoutMs)
{
  if (_join == Join::Trying || _scan == Scan::Starting || _scan == Scan::Running)
    return false;
  if (!ssid || !ssid[0] || strlen(ssid) > kSsidMax || (pass && strlen(pass) > kPassMax))
    return false;

  strlcpy(_joinSsid, ssid, sizeof(_joinSsid));
  strlcpy(_joinPass, pass ? pass : "", sizeof(_joinPass));
  _join = Join::Trying;
  _joinErr = JoinError::None;
  _joinStartMs = millis();
  _joinEndMs = 0;
  _joinTimeoutMs = timeoutMs;
  _joinReason = 0;
  _authFails = 0;
  _notFound = 0;
  _secFails = 0;
  _staPaused = false;
  _joinBegun = sta_begin(_joinSsid, _joinPass, true); // refused (radio busy): runJoin() retries
  _lastRetryMs = _joinStartMs;
  return true;
}

void NetManager::runJoin(uint32_t now, bool up)
{
  if (_join != Join::Trying)
    return;

  if (up && strcmp(WiFi.SSID().c_str(), _joinSsid) == 0)
  {
    strlcpy(_ssid, _joinSsid, sizeof(_ssid));
    strlcpy(_pass, _joinPass, sizeof(_pass));
    memset(_joinPass, 0, sizeof(_joinPass));
    _join = Join::Ok;
    _joinEndMs = now;
    return;
  }

  if (_authFails >= kJoinFailCount)
    endJoin(JoinError::Auth);
  else if (_secFails >= kJoinFailCount)
    endJoin(JoinError::Security);
  else if (_notFound >= kJoinFailCount)
    endJoin(JoinError::NotFound);
  else if (now - _joinStartMs >= _joinTimeoutMs)
    endJoin(is_auth_reason(_joinReason)       ? JoinError::Auth
            : is_security_reason(_joinReason) ? JoinError::Security
            : _joinReason == WIFI_REASON_NO_AP_FOUND ? JoinError::NotFound
                                                     : JoinError::Timeout);
  else if (!_joinBegun && now - _lastRetryMs >= kBeginRetryMs)
  {
    _lastRetryMs = now;
    _joinBegun = sta_begin(_joinSsid, _joinPass, true);
  }
}

void NetManager::endJoin(JoinError err)
{
  memset(_joinPass, 0, sizeof(_joinPass));
  _join = Join::Failed;
  _joinErr = err;
  _joinEndMs = millis();
  connectSaved(); // back to the previous network (or none)
}

uint32_t NetManager::joinElapsedMs() const
{
  if (_join == Join::Idle)
    return 0;
  return (_joinEndMs ? _joinEndMs : millis()) - _joinStartMs;
}

void NetManager::onDisconnect(uint8_t reason)
{
  if (_join != Join::Trying || reason == WIFI_REASON_ASSOC_LEAVE)
    return; // ASSOC_LEAVE: disconnect requested by this class
  _joinReason = reason;
  if (reason == WIFI_REASON_AUTH_FAIL)
    _authFails = kJoinFailCount; // the core does not retry after this one
  else if (is_auth_reason(reason))
    _authFails = _authFails + 1;
  else if (is_security_reason(reason))
    _secFails = _secFails + 1;
  else if (reason == WIFI_REASON_NO_AP_FOUND)
    _notFound = _notFound + 1;
}

const char *NetManager::joinErrorName(JoinError e)
{
  switch (e)
  {
  case JoinError::NotFound:
    return "not_found";
  case JoinError::Auth:
    return "auth";
  case JoinError::Security:
    return "security";
  case JoinError::Timeout:
    return "timeout";
  default:
    return "";
  }
}

// ---------------- station / hotspot ----------------

void NetManager::connectSaved()
{
  _lastRetryMs = millis();
  if (!_ssid[0])
  {
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false, false);
    WiFi.setAutoReconnect(true);
    if (!_apActive)
      startAp();
    return;
  }
  if (!sta_begin(_ssid, _pass, !_apActive))
    _lastRetryMs = millis() - _cfg.retryMs + kBeginRetryMs; // radio busy: try again shortly
}

void NetManager::forget()
{
  if (_join == Join::Trying)
    endJoin(JoinError::Timeout);
  memset(_pass, 0, sizeof(_pass));
  _ssid[0] = '\0';
  connectSaved(); // no credentials: disconnects (and opens the hotspot, if configured)
}

void NetManager::startAp()
{
  if (!_cfg.apSsid || !_cfg.apSsid[0])
    return; // no hotspot configured
  WiFi.mode(WIFI_AP_STA);
  const char *pass = (_cfg.apPass && strlen(_cfg.apPass) >= 8) ? _cfg.apPass : nullptr;
  _apActive = WiFi.softAP(_cfg.apSsid, pass);
  if (_apActive)
    WiFi.setAutoReconnect(false); // run() paces the station attempts now
}

void NetManager::stopAp()
{
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  _apActive = false;
  WiFi.setAutoReconnect(true);
}
