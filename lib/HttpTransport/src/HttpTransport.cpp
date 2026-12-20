/**
 * HttpTransport.cpp
 * HTTP/1.1 request writer and streaming response reader (Content-Length, chunked, until-close).
 **/
#include "HttpTransport.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *httpErrName(HttpErr e)
{
  switch (e)
  {
  case HttpErr::None: return "ok";
  case HttpErr::BadUrl: return "bad URL";
  case HttpErr::Unsupported: return "unsupported scheme";
  case HttpErr::Connect: return "cannot connect";
  case HttpErr::Send: return "send failed";
  case HttpErr::Timeout: return "timed out";
  case HttpErr::Closed: return "connection closed";
  case HttpErr::BadResponse: return "bad response";
  case HttpErr::TooLong: return "response line too long";
  }
  return "?";
}

// ---------------------------------------------------------------- URL helpers

static bool prefix_ci(const char *s, const char *p)
{
  for (; *p; s++, p++)
  {
    if (tolower((unsigned char)*s) != *p)
    {
      return false;
    }
  }
  return true;
}

bool httpParseUrl(const char *url, HttpUrl *out, bool *https)
{
  if (https)
  {
    *https = false;
  }
  if (!url || !out)
  {
    return false;
  }
  const char *p;
  if (prefix_ci(url, "http://"))
  {
    p = url + 7;
    out->port = 80;
  }
  else if (prefix_ci(url, "https://"))
  {
    p = url + 8;
    out->port = 443;
    if (https)
    {
      *https = true;
    }
  }
  else
  {
    return false;
  }
  size_t h = 0;
  while (p[h] && p[h] != ':' && p[h] != '/' && p[h] != '?')
  {
    h++;
  }
  if (h == 0 || h >= sizeof(out->host))
  {
    return false;
  }
  memcpy(out->host, p, h);
  out->host[h] = '\0';
  p += h;
  if (*p == ':')
  {
    char *end;
    const long port = strtol(p + 1, &end, 10);
    if (end == p + 1 || port <= 0 || port > 65535)
    {
      return false;
    }
    out->port = (uint16_t)port;
    p = end;
  }
  if (*p && *p != '/' && *p != '?')
  {
    return false;
  }
  out->path = p;
  return true;
}

bool httpUrlEncode(const char *in, char *out, size_t outSize)
{
  static const char hex[] = "0123456789ABCDEF";
  size_t o = 0;
  for (const unsigned char *s = (const unsigned char *)in; *s; s++)
  {
    const bool plain = isalnum(*s) || *s == '-' || *s == '_' || *s == '.' || *s == '~';
    const size_t need = plain ? 1 : 3;
    if (o + need >= outSize)
    {
      if (outSize)
      {
        out[0] = '\0';
      }
      return false;
    }
    if (plain)
    {
      out[o++] = (char)*s;
    }
    else
    {
      out[o++] = '%';
      out[o++] = hex[*s >> 4];
      out[o++] = hex[*s & 15];
    }
  }
  if (o >= outSize)
  {
    return false;
  }
  out[o] = '\0';
  return true;
}

// ---------------------------------------------------------------- request

HttpErr HttpTransport::fail(HttpErr e)
{
  _err = e;
  _mode = Mode::Done;
  _conn.close();
  return e;
}

uint32_t HttpTransport::elapsedMs() const { return HttpConn::nowMs() - _startMs; }

void HttpTransport::close()
{
  _conn.close();
  _mode = Mode::None;
  _pos = _len = 0;
}

namespace
{
// Builds the request head in the (not yet used) receive buffer, flushing when it fills up.
struct HeadWriter
{
  HttpConn &conn;
  uint8_t *buf;
  size_t cap, len = 0;
  uint32_t timeoutMs;
  bool ok = true;

  void put(const char *s, size_t n)
  {
    while (ok && n > 0)
    {
      if (len == cap)
      {
        ok = conn.write(buf, len, timeoutMs);
        len = 0;
      }
      const size_t k = n < cap - len ? n : cap - len;
      memcpy(buf + len, s, k);
      len += k;
      s += k;
      n -= k;
    }
  }
  void put(const char *s) { put(s, strlen(s)); }
  bool flush()
  {
    if (ok && len)
    {
      ok = conn.write(buf, len, timeoutMs);
    }
    len = 0;
    return ok;
  }
};
} // namespace

bool HttpTransport::sendHead(const HttpRequest &req, const HttpUrl &u)
{
  HeadWriter w{_conn, _buf, sizeof(_buf), 0, _timeoutMs};
  w.put(req.method ? req.method : "GET");
  w.put(" ");
  w.put(u.path[0] == '/' ? "" : "/");
  w.put(u.path);
  w.put(" HTTP/1.1\r\nHost: ");
  w.put(u.host);
  if (u.port != 80)
  {
    char port[8];
    snprintf(port, sizeof(port), ":%u", (unsigned)u.port);
    w.put(port);
  }
  w.put("\r\nUser-Agent: helia\r\nAccept-Encoding: identity\r\nConnection: close\r\n");
  if (req.body || (req.method && (!strcmp(req.method, "POST") || !strcmp(req.method, "PUT"))))
  {
    char cl[40];
    snprintf(cl, sizeof(cl), "Content-Length: %u\r\n", (unsigned)req.bodyLen);
    w.put(cl);
  }
  for (size_t i = 0; i < req.headerCount; i++)
  {
    w.put(req.headers[i].name);
    w.put(": ");
    w.put(req.headers[i].value);
    w.put("\r\n");
  }
  w.put("\r\n");
  if (!w.flush())
  {
    return false;
  }
  return !req.body || !req.bodyLen || _conn.write((const uint8_t *)req.body, req.bodyLen, _timeoutMs);
}

HttpErr HttpTransport::open(const HttpRequest &req)
{
  close();
  _startMs = HttpConn::nowMs();
  _headerMs = 0;
  _status = 0;
  _contentLength = -1;
  _remain = 0;
  _chunkCrlf = false;
  _bodyBytes = 0;
  _err = HttpErr::None;
  _timeoutMs = req.timeoutMs ? req.timeoutMs : 8000;

  HttpUrl u;
  bool https = false;
  if (!httpParseUrl(req.url, &u, &https))
  {
    return fail(HttpErr::BadUrl);
  }
  if (https)
  {
    return fail(HttpErr::Unsupported);
  }
  if (!_conn.connect(u.host, u.port, _timeoutMs))
  {
    return fail(HttpErr::Connect);
  }
  _mode = Mode::None;
  if (!sendHead(req, u))
  {
    return fail(HttpErr::Send);
  }
  if (!parseHeaders())
  {
    return fail(_err == HttpErr::None ? HttpErr::BadResponse : _err);
  }
  _headerMs = elapsedMs();

  const bool noBody = (req.method && !strcmp(req.method, "HEAD")) || _status == 204 || _status == 304;
  if (noBody || _contentLength == 0)
  {
    _mode = Mode::Done;
  }
  else if (_mode != Mode::Chunked)
  {
    _mode = _contentLength > 0 ? Mode::Length : Mode::UntilClose;
    _remain = _contentLength > 0 ? (uint64_t)_contentLength : 0;
  }
  return HttpErr::None;
}

// ---------------------------------------------------------------- response

bool HttpTransport::fill()
{
  if (_pos < _len)
  {
    return true;
  }
  const int r = _conn.read(_buf, sizeof(_buf), _timeoutMs);
  if (r > 0)
  {
    _pos = 0;
    _len = (size_t)r;
    return true;
  }
  _err = r == 0 ? HttpErr::Timeout : HttpErr::Closed;
  return false;
}

bool HttpTransport::readLine(char *out, size_t max)
{
  size_t n = 0;
  for (;;)
  {
    if (!fill())
    {
      return false;
    }
    const char c = (char)_buf[_pos++];
    if (c == '\n')
    {
      if (n && out[n - 1] == '\r')
      {
        n--;
      }
      out[n] = '\0';
      return true;
    }
    if (n + 1 >= max)
    {
      _err = HttpErr::TooLong;
      return false;
    }
    out[n++] = c;
  }
}

static bool name_is(const char *line, size_t nameLen, const char *name)
{
  return strlen(name) == nameLen && prefix_ci(line, name);
}

bool HttpTransport::parseHeaders()
{
  char line[kLineMax];
  for (;;) // skip any 1xx interim response
  {
    if (!readLine(line, sizeof(line)))
    {
      return false;
    }
    if (strncmp(line, "HTTP/1.", 7) != 0 || strlen(line) < 12 || line[8] != ' ')
    {
      _err = HttpErr::BadResponse;
      return false;
    }
    _status = atoi(line + 9);
    if (_status < 100 || _status > 599)
    {
      _err = HttpErr::BadResponse;
      return false;
    }
    bool isChunked = false;
    for (;;)
    {
      if (!readLine(line, sizeof(line)))
      {
        return false;
      }
      if (!line[0])
      {
        break;
      }
      const char *colon = strchr(line, ':');
      if (!colon)
      {
        continue; // tolerate junk lines
      }
      const size_t nameLen = (size_t)(colon - line);
      const char *v = colon + 1;
      while (*v == ' ' || *v == '\t')
      {
        v++;
      }
      if (name_is(line, nameLen, "content-length"))
      {
        _contentLength = strtoll(v, nullptr, 10);
      }
      else if (name_is(line, nameLen, "transfer-encoding"))
      {
        for (const char *s = v; *s; s++)
        {
          if (prefix_ci(s, "chunked"))
          {
            isChunked = true;
          }
        }
      }
    }
    if (_status >= 200)
    {
      if (isChunked)
      {
        _mode = Mode::Chunked;
        _contentLength = -1;
      }
      return true;
    }
    _contentLength = -1;
  }
}

bool HttpTransport::nextChunk()
{
  char line[kLineMax];
  if (_chunkCrlf)
  {
    if (!readLine(line, sizeof(line)))
    {
      return false;
    }
    if (line[0])
    {
      _err = HttpErr::BadResponse;
      return false;
    }
    _chunkCrlf = false;
  }
  if (!readLine(line, sizeof(line)))
  {
    return false;
  }
  char *end;
  const unsigned long long size = strtoull(line, &end, 16);
  if (end == line)
  {
    _err = HttpErr::BadResponse;
    return false;
  }
  if (size == 0)
  {
    do // trailers, up to the empty line
    {
      if (!readLine(line, sizeof(line)))
      {
        return false;
      }
    } while (line[0]);
    _mode = Mode::Done;
    _conn.close();
    return true;
  }
  _remain = size;
  _chunkCrlf = true;
  return true;
}

int HttpTransport::read(uint8_t *out, size_t n)
{
  if (_err != HttpErr::None)
  {
    return -1;
  }
  if (n == 0)
  {
    return 0;
  }
  switch (_mode)
  {
  case Mode::None:
  case Mode::Done:
    return 0;
  case Mode::Chunked:
    if (_remain == 0 && !nextChunk())
    {
      fail(_err);
      return -1;
    }
    if (_mode == Mode::Done)
    {
      return 0;
    }
    break;
  case Mode::Length:
  case Mode::UntilClose:
    break;
  }

  if (!fill())
  {
    if (_mode == Mode::UntilClose && _err == HttpErr::Closed) // the server's close ends the body
    {
      _err = HttpErr::None;
      _mode = Mode::Done;
      _conn.close();
      return 0;
    }
    fail(_err);
    return -1;
  }
  size_t k = _len - _pos;
  if (k > n)
  {
    k = n;
  }
  if (_mode != Mode::UntilClose && k > _remain)
  {
    k = (size_t)_remain;
  }
  memcpy(out, _buf + _pos, k);
  _pos += k;
  _bodyBytes += k;
  if (_mode != Mode::UntilClose)
  {
    _remain -= k;
    if (_mode == Mode::Length && _remain == 0)
    {
      _mode = Mode::Done;
      _conn.close();
    }
  }
  return (int)k;
}

int HttpTransport::read()
{
  uint8_t b;
  return read(&b, 1) == 1 ? b : -1;
}

size_t HttpTransport::readBytes(char *buf, size_t n)
{
  size_t got = 0;
  while (got < n)
  {
    const int r = read((uint8_t *)buf + got, n - got);
    if (r <= 0)
    {
      break;
    }
    got += (size_t)r;
  }
  return got;
}

bool HttpTransport::skipBody(size_t maxBytes)
{
  uint8_t tmp[64];
  size_t skipped = 0;
  for (;;)
  {
    const int r = read(tmp, sizeof(tmp));
    if (r == 0)
    {
      return true;
    }
    if (r < 0)
    {
      return false;
    }
    skipped += (size_t)r;
    if (skipped > maxBytes)
    {
      return false;
    }
  }
}
