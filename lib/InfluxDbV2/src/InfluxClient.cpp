/**
 * InfluxClient.cpp
 * Flux query/ping requests and mapping of HTTP and parser errors to InfluxResult.
 **/
#include "InfluxClient.h"

#include <stdio.h>
#include <string.h>

const char *influxErrName(InfluxErr e)
{
  switch (e)
  {
  case InfluxErr::None: return "ok";
  case InfluxErr::NotConfigured: return "not configured";
  case InfluxErr::Network: return "network";
  case InfluxErr::Auth: return "unauthorized";
  case InfluxErr::Http: return "http error";
  case InfluxErr::Query: return "query error";
  case InfluxErr::Parse: return "parse error";
  }
  return "?";
}

// Zeroes a buffer that held the token (volatile: not optimized away).
static void wipe(volatile char *p, size_t n)
{
  while (n--)
  {
    *p++ = 0;
  }
}

bool InfluxClient::begin(const InfluxConfig &cfg)
{
  _timeoutMs = cfg.timeoutMs ? cfg.timeoutMs : 8000;
  setToken(cfg.token);
  HttpUrl u;
  bool https = false;
  const bool ok = cfg.url && cfg.org && strlen(cfg.url) < sizeof(_url) && strlen(cfg.org) < sizeof(_org) &&
                  httpParseUrl(cfg.url, &u, &https) && !https;
  snprintf(_url, sizeof(_url), "%s", ok ? cfg.url : "");
  snprintf(_org, sizeof(_org), "%s", ok ? cfg.org : "");
  // a trailing '/' would double up in "{url}/api/v2/query"
  for (size_t n = strlen(_url); n && _url[n - 1] == '/'; n--)
  {
    _url[n - 1] = '\0';
  }
  return ok;
}

void InfluxClient::setToken(const char *token)
{
  wipe(_token, sizeof(_token));
  if (token && strlen(token) < sizeof(_token))
  {
    strcpy(_token, token);
  }
}

// Copies the "message" string of an InfluxDB error body ({"code":..,"message":".."}).
static void json_message(const char *body, char *out, size_t n)
{
  out[0] = '\0';
  const char *p = strstr(body, "\"message\"");
  if (!p || !(p = strchr(p + 9, ':')) || !(p = strchr(p, '"')))
  {
    return;
  }
  size_t o = 0;
  for (p++; *p && *p != '"' && o + 1 < n; p++)
  {
    if (*p == '\\' && p[1])
    {
      p++;
      out[o++] = (*p == 'n' || *p == 't' || *p == 'r') ? ' ' : *p; // keep it one line
      continue;
    }
    out[o++] = *p;
  }
  out[o] = '\0';
}

// Status >= 400: fills r from the status and the error body.
static void http_failure(HttpTransport &http, InfluxResult &r)
{
  if (r.http == 401 || r.http == 403)
  {
    r.err = InfluxErr::Auth;
    snprintf(r.msg, sizeof(r.msg), "%d %s", r.http, r.http == 401 ? "Unauthorized" : "Forbidden");
    return;
  }
  r.err = InfluxErr::Http;
  char body[192];
  const size_t n = http.readBytes(body, sizeof(body) - 1);
  body[n] = '\0';
  char m[88];
  json_message(body, m, sizeof(m));
  snprintf(r.msg, sizeof(r.msg), "%d %s", r.http, m[0] ? m : "error");
}

InfluxResult InfluxClient::query(const char *flux, FluxRowFn fn, void *user)
{
  InfluxResult r;
  if (!configured() || !flux)
  {
    r.err = InfluxErr::NotConfigured;
    snprintf(r.msg, sizeof(r.msg), "%s", !_token[0] ? "no token configured" : "no database configured");
    return r;
  }

  char org[sizeof(_org) * 3];
  char url[sizeof(_url) + sizeof(org) + 24];
  httpUrlEncode(_org, org, sizeof(org));
  snprintf(url, sizeof(url), "%s/api/v2/query?org=%s", _url, org);

  char auth[sizeof(_token) + 8];
  snprintf(auth, sizeof(auth), "Token %s", _token);
  const HttpHeader headers[] = {
      {"Authorization", auth},
      {"Content-Type", "application/vnd.flux"},
      {"Accept", "application/csv"},
  };
  HttpRequest req;
  req.method = "POST";
  req.url = url;
  req.headers = headers;
  req.headerCount = sizeof(headers) / sizeof(headers[0]);
  req.body = flux;
  req.bodyLen = strlen(flux);
  req.timeoutMs = _timeoutMs;

  r.net = _http.open(req);
  wipe(auth, sizeof(auth));
  r.latencyMs = _http.headerMs();
  if (r.net != HttpErr::None)
  {
    r.err = InfluxErr::Network;
    snprintf(r.msg, sizeof(r.msg), "%s", httpErrName(r.net));
    r.totalMs = _http.elapsedMs();
    _http.close();
    return r;
  }
  r.http = _http.status();
  if (r.http != 200)
  {
    http_failure(_http, r);
    r.totalMs = _http.elapsedMs();
    _http.close();
    return r;
  }

  _parser.begin(fn, user);
  char buf[256];
  for (;;)
  {
    const int n = _http.read((uint8_t *)buf, sizeof(buf));
    if (n < 0)
    {
      r.net = _http.error();
      r.err = InfluxErr::Network;
      snprintf(r.msg, sizeof(r.msg), "%s", httpErrName(r.net));
      break;
    }
    if (n == 0 ? !_parser.finish() : !_parser.feed(buf, (size_t)n))
    {
      break;
    }
    if (n == 0)
    {
      break;
    }
  }
  r.rows = _parser.rows();
  r.stopped = _parser.stopped();
  if (r.err == InfluxErr::None)
  {
    switch (_parser.error())
    {
    case FluxCsvErr::None:
      break;
    case FluxCsvErr::QueryError:
      r.err = InfluxErr::Query;
      snprintf(r.msg, sizeof(r.msg), "%s", _parser.message());
      break;
    case FluxCsvErr::TooLong:
    case FluxCsvErr::TooManyCols:
      r.err = InfluxErr::Parse;
      snprintf(r.msg, sizeof(r.msg), "%s",
               _parser.error() == FluxCsvErr::TooLong ? "result row too long" : "too many result columns");
      break;
    }
  }
  r.totalMs = _http.elapsedMs();
  _http.close();
  return r;
}

InfluxResult InfluxClient::ping()
{
  InfluxResult r;
  if (!_url[0])
  {
    r.err = InfluxErr::NotConfigured;
    snprintf(r.msg, sizeof(r.msg), "no database configured");
    return r;
  }
  char url[sizeof(_url) + 8];
  snprintf(url, sizeof(url), "%s/ping", _url);
  HttpRequest req;
  req.url = url;
  req.timeoutMs = _timeoutMs;
  r.net = _http.open(req);
  r.latencyMs = _http.headerMs();
  if (r.net != HttpErr::None)
  {
    r.err = InfluxErr::Network;
    snprintf(r.msg, sizeof(r.msg), "%s", httpErrName(r.net));
  }
  else
  {
    r.http = _http.status();
    if (r.http >= 400)
    {
      http_failure(_http, r);
    }
    else
    {
      _http.skipBody(1024);
    }
  }
  r.totalMs = _http.elapsedMs();
  _http.close();
  return r;
}
