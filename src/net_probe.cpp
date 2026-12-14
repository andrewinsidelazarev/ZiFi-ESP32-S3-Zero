#include "zifi/net_probe.hpp"

#include <Arduino.h>

#include <errno.h>
#include <esp_system.h>
#include <lwip/sockets.h>
#include <string.h>

// Буферы пакетов и наборы сокетов лежат в кадрах этих функций и должны
// освободиться до рукопожатия TLS, которому нужен весь стек задачи. Поэтому
// функции не встраиваются в вызывающую.
#if defined(__GNUC__)
#define ZIFI_NOINLINE __attribute__((noinline))
#else
#define ZIFI_NOINLINE
#endif

namespace zifi {
namespace {

constexpr uint16_t kDnsPort = 53;
// Запасные серверы имён. К ним обращаемся, только когда сервер из настроек
// сети не дал ни одного адреса, по которому ещё не ходили: он молчит, отдаёт
// заглушку вроде 0.0.0.0 либо все его адреса уже не ответили. Подменить узел
// чужой ответ не может: сертификат и имя проверяются при любом адресе.
constexpr Ipv4 kPublicDns[] = {
    {{8, 8, 8, 8}}, {{1, 1, 1, 1}}, {{77, 88, 8, 8}}};

void fillSockaddr(struct sockaddr_in& to, const Ipv4& address, uint16_t port) {
  memset(&to, 0, sizeof(to));
  to.sin_family = AF_INET;
  to.sin_port = htons(port);
  memcpy(&to.sin_addr.s_addr, address.b, 4);
}

bool hasFresh(const Ipv4List& list, const Ipv4List& tried) {
  for (size_t index = 0; index < list.size(); ++index) {
    if (!tried.contains(list[index])) {
      return true;
    }
  }
  return false;
}

}  // namespace

ZIFI_NOINLINE
void dnsAsk(const Ipv4& server, const char* host, Ipv4List& list) {
  uint8_t query[272];
  uint8_t answer[kDnsPacketSize];
  const size_t queryLength = dnsBuildQuery(
      host, static_cast<uint16_t>(esp_random()), query, sizeof(query));
  if (queryLength == 0) {
    return;
  }
  const int fd = lwip_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) {
    return;
  }
  struct sockaddr_in to;
  fillSockaddr(to, server, kDnsPort);
  struct timeval wait;
  wait.tv_sec = 0;
  wait.tv_usec = static_cast<long>(kDnsTryMs) * 1000;
  lwip_setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));

  bool answered = false;
  for (unsigned attempt = 0; attempt < 2 && !answered; ++attempt) {
    if (lwip_sendto(fd, query, queryLength, 0,
                    reinterpret_cast<struct sockaddr*>(&to),
                    sizeof(to)) != static_cast<int>(queryLength)) {
      break;
    }
    const uint32_t sent = millis();
    while (static_cast<uint32_t>(millis() - sent) < kDnsTryMs) {
      struct sockaddr_in from;
      socklen_t fromLength = sizeof(from);
      const int got = static_cast<int>(
          lwip_recvfrom(fd, answer, sizeof(answer), 0,
                        reinterpret_cast<struct sockaddr*>(&from),
                        &fromLength));
      if (got <= 0) {
        break;  // время ожидания вышло — отправить ещё раз
      }
      if (from.sin_addr.s_addr != to.sin_addr.s_addr) {
        continue;
      }
      if (dnsParseAnswer(query, queryLength, answer,
                         static_cast<size_t>(got), list) !=
          DnsAnswer::kForeign) {
        answered = true;  // наш ответ, каким бы он ни был: повтор не нужен
        break;
      }
    }
  }
  lwip_close(fd);
}

void collectAddresses(const char* host, const Ipv4* systemServers,
                      size_t systemCount, const Ipv4List& tried,
                      Ipv4List& list) {
  Ipv4List asked;
  for (size_t index = 0; index < systemCount; ++index) {
    if (asked.add(systemServers[index])) {
      dnsAsk(systemServers[index], host, list);
    }
  }
  for (const Ipv4& server : kPublicDns) {
    if (hasFresh(list, tried)) {
      return;
    }
    if (asked.add(server)) {
      dnsAsk(server, host, list);
    }
  }
}

// Живой адрес находится за одно время отклика сети, а не за сумму ожиданий
// по каждому молчащему: соединения начинаются все разом.
ZIFI_NOINLINE
size_t tcpProbe(const Ipv4List& addresses, uint16_t port, uint8_t* alive) {
  int sockets[Ipv4List::kCapacity];
  size_t pending = 0;
  size_t aliveCount = 0;
  for (size_t index = 0; index < addresses.size(); ++index) {
    sockets[index] = -1;
    const int fd = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
      continue;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    // Проба закрывается сбросом, а не обычным завершением: иначе блок
    // соединения lwIP висел бы до подтверждения от сервера. Где ядро собрано
    // без SO_LINGER, вызов просто не сработает.
    struct linger reset;
    reset.l_onoff = 1;
    reset.l_linger = 0;
    lwip_setsockopt(fd, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset));
    struct sockaddr_in to;
    fillSockaddr(to, addresses[index], port);
    const int result = lwip_connect(
        fd, reinterpret_cast<struct sockaddr*>(&to), sizeof(to));
    if (result == 0) {
      alive[aliveCount++] = static_cast<uint8_t>(index);
      lwip_close(fd);
    } else if (errno == EINPROGRESS) {
      sockets[index] = fd;
      ++pending;
    } else {
      lwip_close(fd);
    }
  }

  const uint32_t started = millis();
  // Кто-то соединился сразу — остальным хватит короткой отсрочки.
  uint32_t deadline = aliveCount != 0 ? kProbeGraceMs : kProbeMs;
  while (pending != 0) {
    const uint32_t elapsed = millis() - started;
    if (elapsed >= deadline) {
      break;
    }
    fd_set writable;
    FD_ZERO(&writable);
    int highest = -1;
    for (size_t index = 0; index < addresses.size(); ++index) {
      if (sockets[index] >= 0) {
        FD_SET(sockets[index], &writable);
        if (sockets[index] > highest) {
          highest = sockets[index];
        }
      }
    }
    struct timeval wait;
    wait.tv_sec = (deadline - elapsed) / 1000;
    wait.tv_usec = static_cast<long>((deadline - elapsed) % 1000) * 1000;
    if (select(highest + 1, nullptr, &writable, nullptr, &wait) <= 0) {
      break;
    }
    for (size_t index = 0; index < addresses.size(); ++index) {
      if (sockets[index] < 0 || !FD_ISSET(sockets[index], &writable)) {
        continue;
      }
      // Сокет «готов к записи» и при отказе: что вышло, говорит SO_ERROR.
      int socketError = 0;
      socklen_t length = sizeof(socketError);
      const bool connected =
          getsockopt(sockets[index], SOL_SOCKET, SO_ERROR, &socketError,
                     &length) == 0 &&
          socketError == 0;
      lwip_close(sockets[index]);
      sockets[index] = -1;
      --pending;
      if (connected) {
        alive[aliveCount++] = static_cast<uint8_t>(index);
        if (aliveCount == 1) {
          // Живой адрес найден: остальным даём лишь короткую отсрочку.
          const uint32_t grace = millis() - started + kProbeGraceMs;
          if (grace < deadline) {
            deadline = grace;
          }
        }
      }
    }
  }
  for (size_t index = 0; index < addresses.size(); ++index) {
    if (sockets[index] >= 0) {
      lwip_close(sockets[index]);
    }
  }
  return aliveCount;
}

}  // namespace zifi
