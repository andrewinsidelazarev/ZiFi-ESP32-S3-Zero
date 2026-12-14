#pragma once

#include <WiFiClientSecure.h>

#include <stdint.h>

namespace zifi {

// Клиент TLS ядра Arduino, умеющий начать TLS поверх уже открытого соединения.
//
// WiFiClientSecure ядра 2.x всегда сам открывает TCP к узлу, а при работе
// через прокси соединение уже есть — туннель, открытый методом CONNECT
// (proxy_tunnel.hpp). Здесь добавлено только начало сеанса: настройка mbedTLS
// и рукопожатие повторяют start_ssl_client ядра шаг в шаг, меняется одно —
// сокет не создаётся, а берётся готовый. Чтение, запись и закрытие остаются
// штатными, от WiFiClientSecure.
class TunnelTlsClient : public WiFiClientSecure {
 public:
  // socket — неблокирующий сокет lwIP с открытым туннелем; клиент забирает
  // его себе и закроет сам, в том числе при неудаче. host — имя узла: по нему
  // уходит SNI и сверяется сертификат. Нужен набор корневых сертификатов,
  // заданный через setCACertBundle. socketTimeoutMs — срок на запись.
  // При неудаче код mbedTLS даёт lastError(); −1 — рукопожатие не уложилось
  // в срок setHandshakeTimeout.
  bool startOverSocket(int socket, const char* host,
                       uint32_t socketTimeoutMs);
};

}  // namespace zifi
