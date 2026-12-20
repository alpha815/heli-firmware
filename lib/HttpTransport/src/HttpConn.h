/**
 * HttpConn.h
 * One plain TCP connection, the only platform-specific part of HttpTransport: Arduino
 * NetworkClient on the device, BSD sockets on the host (tests). On the device `.local` names
 * resolve too (lwIP sends a one-shot mDNS query).
 **/
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef ARDUINO
#include <NetworkClient.h>
#endif

class HttpConn
{
public:
  HttpConn() = default;
  ~HttpConn() { close(); }
  HttpConn(const HttpConn &) = delete;
  HttpConn &operator=(const HttpConn &) = delete;

  bool connect(const char *host, uint16_t port, uint32_t timeoutMs); // closes any open one first
  bool write(const uint8_t *data, size_t n, uint32_t timeoutMs); // all bytes, or false
  // Waits up to timeoutMs for data: > 0 bytes read, 0 timed out, -1 closed by the peer or error.
  int read(uint8_t *buf, size_t n, uint32_t timeoutMs);
  void close(); // safe to call when not open
  bool isOpen() const;

  static uint32_t nowMs(); // monotonic milliseconds

private:
#ifdef ARDUINO
  NetworkClient _c;
  bool _open = false;
#else
  int _fd = -1;
#endif
};
