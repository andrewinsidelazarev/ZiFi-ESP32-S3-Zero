#pragma once

#include <stddef.h>
#include <stdint.h>

namespace zifi {

// Свой запрос DNS нужен ради одного: получить ВСЕ адреса узла. lwIP из ответа
// берёт только первый, а у raw.githubusercontent.com их четыре. Когда у
// провайдера отвечает лишь часть из них, прошивка с одним адресом и одной
// попыткой получала «tls: ERROR - Generic error», хотя браузер на ПК в той же
// сети открывал GitHub без труда: он перебирает адреса.
//
// Здесь только сборка и разбор пакетов — без сети и без Arduino, чтобы всё
// это проверялось на ПК (tests/test_dns_wire.py).

// Адрес IPv4 в порядке записи: b[0].b[1].b[2].b[3].
struct Ipv4 {
  uint8_t b[4];
};

inline bool sameIpv4(const Ipv4& left, const Ipv4& right) {
  return left.b[0] == right.b[0] && left.b[1] == right.b[1] &&
         left.b[2] == right.b[2] && left.b[3] == right.b[3];
}

// Можно ли к адресу подключаться. 0.x.x.x, 127.x.x.x и групповые адреса сервер
// имён отдаёт вместо настоящего, когда узел у него «закрыт»: соединение с
// таким адресом не состоится никогда, и тратить на него попытку незачем.
// Частные сети (10.x, 192.168.x) годятся: узел может стоять в сети дома.
bool ipv4Usable(const Ipv4& address);

// Адреса одного узла без повторов, в порядке поступления.
class Ipv4List {
 public:
  static constexpr size_t kCapacity = 6;

  Ipv4List() : count_(0), items_{} {}

  // false — адрес негодный, уже есть в списке либо места больше нет.
  bool add(const Ipv4& address);
  bool contains(const Ipv4& address) const;
  size_t size() const { return count_; }
  const Ipv4& operator[](size_t index) const { return items_[index]; }

 private:
  size_t count_;
  Ipv4 items_[kCapacity];
};

// Ответ без EDNS длиннее не бывает, запрос короче всегда.
constexpr size_t kDnsPacketSize = 512;

// Собрать запрос записей A. Возвращает длину пакета; 0 — имя не годится
// (пустое, длиннее 253 знаков, метка длиннее 63) или буфер мал.
size_t dnsBuildQuery(const char* host, uint16_t id, uint8_t* packet,
                     size_t limit);

enum class DnsAnswer : uint8_t {
  kAddresses,  // в ответе есть хотя бы один адрес (годные добавлены в список)
  kEmpty,      // ответ наш, но адресов IPv4 в нём нет
  kRefused,    // сервер ответил отказом: такого имени нет, сбой и т. п.
  kForeign,    // пакет не на наш запрос — ждать дальше
  kBroken,     // пакет наш, но разобрать его нельзя
};

// Разобрать ответ на запрос query. Номер запроса и сам вопрос сверяются с
// отправленными: чужой или подложенный пакет с другим именем не подойдёт.
DnsAnswer dnsParseAnswer(const uint8_t* query, size_t queryLength,
                         const uint8_t* packet, size_t length,
                         Ipv4List& list);

}  // namespace zifi
