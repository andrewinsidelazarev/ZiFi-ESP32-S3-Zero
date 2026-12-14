#include "zifi/proxy_tunnel.hpp"

#include <Arduino.h>

#include <errno.h>
#include <lwip/sockets.h>
#include <stdio.h>
#include <string.h>

// Буферы запроса и ответа лежат в кадре функции и должны освободиться до
// рукопожатия TLS, которому нужен весь стек задачи: функция не встраивается.
#if defined(__GNUC__)
#define ZIFI_NOINLINE __attribute__((noinline))
#else
#define ZIFI_NOINLINE
#endif

namespace zifi {
namespace {

// Заголовок ответа прокси длиннее не бывает; больше — это уже не прокси.
constexpr size_t kMaxReplyHeader = 2048;

void setWhy(char* why, size_t whySize, const char* text) {
  if (why != nullptr && whySize != 0) {
    snprintf(why, whySize, "%s", text);
  }
}

bool waitSocket(int fd, bool forWrite, uint32_t ms) {
  if (ms == 0) {
    return false;
  }
  fd_set set;
  FD_ZERO(&set);
  FD_SET(fd, &set);
  struct timeval wait;
  wait.tv_sec = ms / 1000;
  wait.tv_usec = static_cast<long>(ms % 1000) * 1000;
  return select(fd + 1, forWrite ? nullptr : &set, forWrite ? &set : nullptr,
                nullptr, &wait) > 0;
}

bool wouldBlock() {
  return errno == EAGAIN || errno == EWOULDBLOCK;
}

}  // namespace

ZIFI_NOINLINE
int proxyTunnelOpen(const Ipv4& proxy, uint16_t proxyPort,
                    const char* authorization, const char* host,
                    uint16_t port, uint32_t timeoutMs, char* why,
                    size_t whySize) {
  setWhy(why, whySize, "");
  if (host == nullptr || *host == 0 || authorization == nullptr) {
    setWhy(why, whySize, "name");
    return -1;
  }
  char request[400];
  const int requestLength = snprintf(
      request, sizeof(request),
      "CONNECT %s:%u HTTP/1.1\r\n"
      "Host: %s:%u\r\n"
      "Proxy-Authorization: %s\r\n"
      "User-Agent: ZiFi (ZX Evo)\r\n\r\n",
      host, static_cast<unsigned>(port), host, static_cast<unsigned>(port),
      authorization);
  if (requestLength <= 0 ||
      static_cast<size_t>(requestLength) >= sizeof(request)) {
    setWhy(why, whySize, "name");
    return -1;
  }

  const uint32_t started = millis();
  const auto left = [started, timeoutMs]() -> uint32_t {
    const uint32_t elapsed = millis() - started;
    return elapsed >= timeoutMs ? 0 : timeoutMs - elapsed;
  };

  const int fd = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (fd < 0) {
    setWhy(why, whySize, "socket");
    return -1;
  }
  // Сокет неблокирующий с самого начала и таким остаётся: клиент TLS ядра
  // Arduino работает только с неблокирующим сокетом.
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
  int enable = 1;
  lwip_setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enable, sizeof(enable));

  struct sockaddr_in to;
  memset(&to, 0, sizeof(to));
  to.sin_family = AF_INET;
  to.sin_port = htons(proxyPort);
  memcpy(&to.sin_addr.s_addr, proxy.b, 4);
  if (lwip_connect(fd, reinterpret_cast<struct sockaddr*>(&to), sizeof(to)) !=
      0) {
    int socketError = 0;
    socklen_t length = sizeof(socketError);
    if (errno != EINPROGRESS || !waitSocket(fd, true, left()) ||
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &socketError, &length) != 0 ||
        socketError != 0) {
      lwip_close(fd);
      setWhy(why, whySize, "tcp");
      return -1;
    }
  }

  size_t sent = 0;
  while (sent < static_cast<size_t>(requestLength)) {
    const int wrote = static_cast<int>(
        lwip_send(fd, request + sent, requestLength - sent, 0));
    if (wrote > 0) {
      sent += static_cast<size_t>(wrote);
      continue;
    }
    if (wrote < 0 && wouldBlock() && waitSocket(fd, true, left())) {
      continue;
    }
    lwip_close(fd);
    setWhy(why, whySize, "send");
    return -1;
  }

  // Ответ читается по байту и ровно до пустой строки. Всё, что идёт дальше,
  // — уже байты самого узла: их должен получить клиент TLS, а не мы.
  char status[16];
  size_t received = 0;
  unsigned lineEnd = 0;  // сколько знаков «\r\n\r\n» уже подряд
  while (lineEnd < 4) {
    char value = 0;
    const int got = static_cast<int>(lwip_recv(fd, &value, 1, 0));
    if (got == 1) {
      if (received < sizeof(status) - 1) {
        status[received] = value;
      }
      if (++received > kMaxReplyHeader) {
        lwip_close(fd);
        setWhy(why, whySize, "reply");
        return -1;
      }
      const bool expected = value == ((lineEnd & 1) == 0 ? '\r' : '\n');
      lineEnd = expected ? lineEnd + 1 : (value == '\r' ? 1 : 0);
      continue;
    }
    if (got < 0 && wouldBlock()) {
      if (waitSocket(fd, false, left())) {
        continue;
      }
      lwip_close(fd);
      setWhy(why, whySize, "t/o");
      return -1;
    }
    lwip_close(fd);
    setWhy(why, whySize, "closed");
    return -1;
  }
  status[received < sizeof(status) - 1 ? received : sizeof(status) - 1] = 0;

  // «HTTP/1.x NNN …»: нужны только три цифры кода.
  unsigned code = 0;
  if (strncmp(status, "HTTP/1.", 7) != 0 || status[8] != ' ' ||
      sscanf(status + 9, "%3u", &code) != 1) {
    lwip_close(fd);
    setWhy(why, whySize, "reply");
    return -1;
  }
  if (code != 200) {
    lwip_close(fd);
    if (why != nullptr && whySize != 0) {
      snprintf(why, whySize, "%u", code);
    }
    return -1;
  }
  return fd;
}

}  // namespace zifi
