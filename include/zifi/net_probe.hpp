#pragma once

#include <stddef.h>
#include <stdint.h>

#include "zifi/dns_wire.hpp"

namespace zifi {

// Сетевая часть перебора адресов узла (см. NetClient::openTls): запрос DNS
// напрямую по UDP и одновременная проба TCP. Здесь только сокеты lwIP, без
// Arduino WiFi: этот же исходник собирается на ПК и проверяется на настоящей
// сети, с молчащими адресами в том числе (tests/test_net_probe.py).

// Проба адресов: сколько ждать ответа на SYN и сколько ещё собирать
// остальных после первого ответившего.
constexpr uint32_t kProbeMs = 4000;
constexpr uint32_t kProbeGraceMs = 200;
// Один запрос DNS: две отправки с таким ожиданием каждая.
constexpr uint32_t kDnsTryMs = 800;

// Спросить один сервер имён обо всех адресах узла. Годные адреса добавляются
// в list; молчание и отказ сервера список не меняют.
void dnsAsk(const Ipv4& server, const char* host, Ipv4List& list);

// Все адреса узла. Сначала спрашиваются серверы имён из настроек сети
// (systemServers; пустые и повторные пропускаются), затем запасные — только
// пока в списке нет ни одного адреса, по которому ещё не ходили (tried).
void collectAddresses(const char* host, const Ipv4* systemServers,
                      size_t systemCount, const Ipv4List& tried,
                      Ipv4List& list);

// Одновременно постучаться во все адреса. В alive (не меньше
// Ipv4List::kCapacity байт) кладутся номера ответивших в порядке ответа;
// возвращается их число.
size_t tcpProbe(const Ipv4List& addresses, uint16_t port, uint8_t* alive);

}  // namespace zifi
