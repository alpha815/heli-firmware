/**
 * HttpTransport.h
 * Small HTTP/1.1 client (http:// only, one request per connection) used by the InfluxDB and
 * Open-Meteo clients. The body is pulled and streamed through one kBufSize buffer; read() /
 * readBytes() also make it an ArduinoJson reader. Nothing is logged, so header values such as
 * an Authorization token never leave this class. Not thread-safe: one task per instance.
 **/
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "HttpConn.h"

enum class HttpErr : uint8_t
{
  None,
  BadUrl,      // not a valid http:// URL
  Unsupported, // https:// or another scheme
  Connect,     // name did not resolve, or the connection was refused / timed out
  Send,        // the request could not be written
  Timeout,     // no bytes from the server within timeoutMs
  Closed,      // the server closed before the response was complete
  BadResponse, // malformed status line, header or chunk framing
  TooLong,     // a header or chunk-size line exceeds kLineMax
};
const char *httpErrName(HttpErr e); // short name for logs

struct HttpHeader
{
  const char *name;
  const char *value;
};

struct HttpRequest
{
  const char *method = "GET";
  const char *url = nullptr; // http://host[:port][/path][?query], already encoded
  const HttpHeader *headers = nullptr;
  size_t headerCount = 0;
  const void *body = nullptr;
  size_t bodyLen = 0;
  uint32_t timeoutMs = 8000; // bounds the connect and each wait for more bytes, not the total
};

struct HttpUrl
{
  char host[64];
  uint16_t port;
  const char *path; // points into the parsed URL string; "" means "/"
};
// false: not http(s)://host... ; *https tells the two apart when the scheme is https.
bool httpParseUrl(const char *url, HttpUrl *out, bool *https = nullptr);

// Percent-encodes in (RFC 3986 unreserved characters stay) into out. false: out too small.
bool httpUrlEncode(const char *in, char *out, size_t outSize);

class HttpTransport
{
public:
  static constexpr size_t kBufSize = 1024; // receive buffer, also used to build the request head
  static constexpr size_t kLineMax = 512;  // longest status / header / chunk-size line

  HttpTransport() = default;
  ~HttpTransport() { close(); }
  HttpTransport(const HttpTransport &) = delete;
  HttpTransport &operator=(const HttpTransport &) = delete;

  // Connects, sends the request and reads the status line and headers. HttpErr::None means a
  // response arrived (whatever its status); then read the body and close().
  HttpErr open(const HttpRequest &req);

  int status() const { return _status; }                 // 0 until open() succeeded
  int64_t contentLength() const { return _contentLength; } // -1 when not given
  bool chunked() const { return _mode == Mode::Chunked; }

  // Body: > 0 bytes, 0 = end of body, -1 = error (see error()).
  int read(uint8_t *buf, size_t n);
  int read(); // one byte, -1 at the end or on error
  size_t readBytes(char *buf, size_t n); // fills buf unless the body ends first
  // Reads and drops the rest of the body (at most maxBytes). false: error or more was left.
  bool skipBody(size_t maxBytes);

  void close(); // drops the connection; safe to call more than once

  HttpErr error() const { return _err; }
  uint32_t headerMs() const { return _headerMs; } // open() until the end of the headers
  uint32_t elapsedMs() const;                       // since open()
  size_t bodyBytes() const { return _bodyBytes; }   // body bytes handed out so far

private:
  enum class Mode : uint8_t
  {
    None,
    Length,
    Chunked,
    UntilClose,
    Done
  };

  bool fill();                               // at least one byte in _buf, or false (sets _err)
  bool readLine(char *out, size_t max);      // one line without CR/LF
  bool sendHead(const HttpRequest &req, const HttpUrl &u);
  bool parseHeaders();
  bool nextChunk();                          // _remain = next chunk size; Mode::Done after the last
  HttpErr fail(HttpErr e);

  HttpConn _conn;
  uint8_t _buf[kBufSize];
  size_t _pos = 0, _len = 0;
  uint32_t _timeoutMs = 8000;
  uint32_t _startMs = 0, _headerMs = 0;
  int _status = 0;
  int64_t _contentLength = -1;
  uint64_t _remain = 0; // bytes left in the body (Length) or in the current chunk (Chunked)
  bool _chunkCrlf = false; // a chunk's trailing CRLF is still to be read
  size_t _bodyBytes = 0;
  Mode _mode = Mode::None;
  HttpErr _err = HttpErr::None;
};
