/**
 * HttpConn.cpp
 * TCP connection: Arduino NetworkClient on the device, non-blocking BSD sockets on the host.
 **/
#include "HttpConn.h"

#ifdef ARDUINO
// ---------------------------------------------------------------- device: Arduino NetworkClient
#include <Arduino.h>

uint32_t HttpConn::nowMs() { return millis(); }

bool HttpConn::connect(const char *host, uint16_t port, uint32_t timeoutMs)
{
  close();
  _open = _c.connect(host, port, (int32_t)timeoutMs) == 1;
  if (_open)
  {
    _c.setNoDelay(true); // the request head and body go out as written
  }
  return _open;
}

bool HttpConn::write(const uint8_t *data, size_t n, uint32_t timeoutMs)
{
  const uint32_t start = nowMs();
  while (n > 0)
  {
    const size_t w = _c.write(data, n);
    if (w == 0)
    {
      if (!_c.connected() || nowMs() - start >= timeoutMs)
      {
        return false;
      }
      delay(1);
      continue;
    }
    data += w;
    n -= w;
  }
  return true;
}

int HttpConn::read(uint8_t *buf, size_t n, uint32_t timeoutMs)
{
  const uint32_t start = nowMs();
  for (;;)
  {
    const int avail = _c.available();
    if (avail > 0)
    {
      const int r = _c.read(buf, n < (size_t)avail ? n : (size_t)avail);
      return r > 0 ? r : -1;
    }
    if (!_c.connected())
    {
      return -1;
    }
    if (nowMs() - start >= timeoutMs)
    {
      return 0;
    }
    delay(1);
  }
}

void HttpConn::close()
{
  if (_open)
  {
    _c.stop();
    _open = false;
  }
}

bool HttpConn::isOpen() const { return _open; }

#else
// ---------------------------------------------------------------- host: BSD sockets
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

uint32_t HttpConn::nowMs()
{
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint32_t)(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}

static bool wait_fd(int fd, short ev, uint32_t timeoutMs)
{
  pollfd p = {fd, ev, 0};
  return poll(&p, 1, (int)timeoutMs) == 1;
}

bool HttpConn::connect(const char *host, uint16_t port, uint32_t timeoutMs)
{
  close();
  char portStr[8];
  snprintf(portStr, sizeof(portStr), "%u", (unsigned)port);
  addrinfo hints = {};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo *res = nullptr;
  if (getaddrinfo(host, portStr, &hints, &res) != 0 || !res)
  {
    return false;
  }
  int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (fd >= 0)
  {
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    int rc = ::connect(fd, res->ai_addr, res->ai_addrlen);
    if (rc != 0 && errno == EINPROGRESS && wait_fd(fd, POLLOUT, timeoutMs))
    {
      int soErr = 0;
      socklen_t len = sizeof(soErr);
      getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &len);
      rc = soErr == 0 ? 0 : -1;
    }
    if (rc != 0)
    {
      ::close(fd);
      fd = -1;
    }
  }
  freeaddrinfo(res);
  if (fd >= 0)
  {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  }
  _fd = fd;
  return _fd >= 0;
}

bool HttpConn::write(const uint8_t *data, size_t n, uint32_t timeoutMs)
{
  while (n > 0)
  {
    if (!wait_fd(_fd, POLLOUT, timeoutMs))
    {
      return false;
    }
    const ssize_t w = send(_fd, data, n, MSG_NOSIGNAL);
    if (w <= 0)
    {
      return false;
    }
    data += w;
    n -= (size_t)w;
  }
  return true;
}

int HttpConn::read(uint8_t *buf, size_t n, uint32_t timeoutMs)
{
  if (!wait_fd(_fd, POLLIN, timeoutMs))
  {
    return 0;
  }
  const ssize_t r = recv(_fd, buf, n, 0);
  return r > 0 ? (int)r : -1;
}

void HttpConn::close()
{
  if (_fd >= 0)
  {
    ::close(_fd);
    _fd = -1;
  }
}

bool HttpConn::isOpen() const { return _fd >= 0; }
#endif
