/**
 * InfluxClient.h
 * InfluxDB v2 Flux queries (POST {url}/api/v2/query?org={org}) over plain http; the CSV result
 * streams through FluxCsvParser into a row callback. The token goes only into the Authorization
 * header: never logged, never in a URL or a message.
 * Not thread-safe. About 3 KB of buffers: make an instance static, not a stack variable.
 **/
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "FluxCsvParser.h"
#include "HttpTransport.h"

struct InfluxConfig
{
  const char *url;   // http://host:port (no trailing path)
  const char *org;
  const char *token; // may be empty and set later with setToken()
  uint32_t timeoutMs = 8000;
};

enum class InfluxErr : uint8_t
{
  None,
  NotConfigured, // no URL, org or token
  Network, // connect / timeout / drop; msg = the transport error
  Auth,    // 401 / 403
  Http,    // other status >= 400; msg = "<status> <server message>"
  Query,   // 200 with an error table; msg = the server's message
  Parse, // a row too long / too many columns for the parser
};
const char *influxErrName(InfluxErr e); // short name for logs

struct InfluxResult
{
  InfluxErr err = InfluxErr::None;
  HttpErr net = HttpErr::None;
  int http = 0;           // HTTP status, 0 if none arrived
  uint32_t latencyMs = 0; // request sent until the response headers arrived
  uint32_t totalMs = 0;   // the whole exchange
  uint32_t rows = 0;      // data rows handed to the callback
  bool stopped = false;   // the callback ended the parse early
  char msg[96] = ""; // human-readable error detail, never contains the token
  bool ok() const { return err == InfluxErr::None; }
};

class InfluxClient
{
public:
  bool begin(const InfluxConfig &cfg); // copies; false: URL or org too long / not http://
  void setToken(const char *token);    // copies; nullptr or "" clears it
  bool configured() const { return _url[0] && _org[0] && _token[0]; }

  // Runs a Flux query; fn gets each data row (return false to stop early).
  InfluxResult query(const char *flux, FluxRowFn fn, void *user);
  InfluxResult ping(); // GET /ping (no auth): reachability and round-trip time

private:
  char _url[96] = "";
  char _org[48] = "";
  char _token[128] = "";
  uint32_t _timeoutMs = 8000;
  HttpTransport _http;
  FluxCsvParser _parser;
};
