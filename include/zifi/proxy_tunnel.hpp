#pragma once

#include <stddef.h>
#include <stdint.h>

#include "zifi/dns_wire.hpp"

namespace zifi {

// Туннель сквозь HTTP-прокси из zifi.ini (метод CONNECT).
//
// Когда провайдер не пускает ESP к GitHub напрямую, прокси открывает TCP к
// узлу сам и дальше только перекладывает байты. TLS при этом идёт между ESP и
// самим узлом: сертификат проверяет ESP, прокси содержимого не видит и
// подменить его не может. Обычный запрос «GET http://…» такого не даёт —
// поэтому HTTPS раньше шёл только напрямую.
//
// Здесь лишь сокеты lwIP, без Arduino WiFi: этот же исходник собирается на ПК
// и проверяется на настоящем прокси (tests/test_proxy_tunnel.py).

// Соединиться с прокси и попросить туннель к host:port. authorization —
// значение заголовка Proxy-Authorization. timeoutMs — срок на всё: соединение,
// запрос и ответ прокси.
// Возвращает неблокирующий сокет lwIP, по которому можно сразу начинать
// рукопожатие TLS с узлом, либо -1. В why — короткая причина отказа:
// «tcp» (прокси не соединился), «t/o» (не ответил в срок), «closed» (оборвал),
// число (ответ прокси, например 407 или 502), «reply», «name», «socket», «send».
int proxyTunnelOpen(const Ipv4& proxy, uint16_t proxyPort,
                    const char* authorization, const char* host,
                    uint16_t port, uint32_t timeoutMs, char* why,
                    size_t whySize);

}  // namespace zifi
