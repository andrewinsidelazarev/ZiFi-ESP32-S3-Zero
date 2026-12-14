#include "zifi/dns_wire.hpp"

#include <string.h>

namespace zifi {
namespace {

constexpr size_t kHeaderSize = 12;
constexpr uint16_t kTypeA = 1;
constexpr uint16_t kClassIn = 1;

uint16_t be16(const uint8_t* at) {
  return static_cast<uint16_t>((at[0] << 8) | at[1]);
}

uint8_t lowerAscii(uint8_t value) {
  return value >= 'A' && value <= 'Z' ? static_cast<uint8_t>(value + 32)
                                      : value;
}

// Пройти имя начиная с offset. Имя кончается нулевой меткой либо ссылкой на
// прежнее место пакета (два байта, старшие биты 11): дальше ссылки в записи
// ничего от имени нет, поэтому по самой ссылке ходить не нужно.
bool skipName(const uint8_t* packet, size_t length, size_t& offset) {
  while (offset < length) {
    const uint8_t label = packet[offset];
    if (label == 0) {
      ++offset;
      return true;
    }
    if ((label & 0xC0) == 0xC0) {
      if (offset + 2 > length) {
        return false;
      }
      offset += 2;
      return true;
    }
    if ((label & 0xC0) != 0) {
      return false;
    }
    offset += 1 + static_cast<size_t>(label);
  }
  return false;
}

}  // namespace

bool ipv4Usable(const Ipv4& address) {
  return address.b[0] != 0 && address.b[0] != 127 && address.b[0] < 224;
}

bool Ipv4List::contains(const Ipv4& address) const {
  for (size_t index = 0; index < count_; ++index) {
    if (sameIpv4(items_[index], address)) {
      return true;
    }
  }
  return false;
}

bool Ipv4List::add(const Ipv4& address) {
  if (!ipv4Usable(address) || contains(address) || count_ >= kCapacity) {
    return false;
  }
  items_[count_++] = address;
  return true;
}

size_t dnsBuildQuery(const char* host, uint16_t id, uint8_t* packet,
                     size_t limit) {
  if (host == nullptr || packet == nullptr) {
    return 0;
  }
  size_t hostLength = strlen(host);
  if (hostLength != 0 && host[hostLength - 1] == '.') {
    --hostLength;  // «example.com.» — то же имя, точка лишь отмечает корень
  }
  // Имя на проводе: по байту длины на метку и завершающий ноль.
  if (hostLength == 0 || hostLength > 253 ||
      limit < kHeaderSize + hostLength + 2 + 4) {
    return 0;
  }

  memset(packet, 0, kHeaderSize);
  packet[0] = static_cast<uint8_t>(id >> 8);
  packet[1] = static_cast<uint8_t>(id);
  packet[2] = 0x01;  // RD: просим сервер пройти всю цепочку до адресов
  packet[5] = 1;     // один вопрос

  size_t offset = kHeaderSize;
  size_t labelStart = 0;
  for (size_t index = 0; index <= hostLength; ++index) {
    if (index != hostLength && host[index] != '.') {
      continue;
    }
    const size_t labelLength = index - labelStart;
    if (labelLength == 0 || labelLength > 63) {
      return 0;
    }
    packet[offset++] = static_cast<uint8_t>(labelLength);
    memcpy(packet + offset, host + labelStart, labelLength);
    offset += labelLength;
    labelStart = index + 1;
  }
  packet[offset++] = 0;
  packet[offset++] = 0;
  packet[offset++] = static_cast<uint8_t>(kTypeA);
  packet[offset++] = 0;
  packet[offset++] = static_cast<uint8_t>(kClassIn);
  return offset;
}

DnsAnswer dnsParseAnswer(const uint8_t* query, size_t queryLength,
                         const uint8_t* packet, size_t length,
                         Ipv4List& list) {
  if (query == nullptr || packet == nullptr || queryLength <= kHeaderSize ||
      length < kHeaderSize) {
    return DnsAnswer::kForeign;
  }
  // Номер запроса и признак «это ответ».
  if (packet[0] != query[0] || packet[1] != query[1] ||
      (packet[2] & 0x80) == 0) {
    return DnsAnswer::kForeign;
  }
  // Вопрос в ответе обязан повторять наш. Регистр букв сервер вправе сменить.
  const size_t questionLength = queryLength - kHeaderSize;
  if (be16(packet + 4) != 1 || length < kHeaderSize + questionLength) {
    return DnsAnswer::kForeign;
  }
  for (size_t index = 0; index < questionLength; ++index) {
    if (lowerAscii(packet[kHeaderSize + index]) !=
        lowerAscii(query[kHeaderSize + index])) {
      return DnsAnswer::kForeign;
    }
  }
  if ((packet[3] & 0x0F) != 0) {
    return DnsAnswer::kRefused;
  }

  const uint16_t answers = be16(packet + 6);
  size_t offset = kHeaderSize + questionLength;
  bool found = false;
  for (uint16_t index = 0; index < answers; ++index) {
    if (!skipName(packet, length, offset) || offset + 10 > length) {
      // Обрезанный ответ (больше 512 байт) — не беда: что успели, то взяли.
      return found ? DnsAnswer::kAddresses : DnsAnswer::kBroken;
    }
    const uint16_t type = be16(packet + offset);
    const uint16_t recordClass = be16(packet + offset + 2);
    const size_t dataLength = be16(packet + offset + 8);
    offset += 10;
    if (offset + dataLength > length) {
      return found ? DnsAnswer::kAddresses : DnsAnswer::kBroken;
    }
    // Записи CNAME (узел — псевдоним другого) просто пропускаются: адреса
    // конечного имени сервер кладёт в тот же раздел ответа.
    if (type == kTypeA && recordClass == kClassIn && dataLength == 4) {
      Ipv4 address{};
      memcpy(address.b, packet + offset, 4);
      list.add(address);
      found = true;
    }
    offset += dataLength;
  }
  return found ? DnsAnswer::kAddresses : DnsAnswer::kEmpty;
}

}  // namespace zifi
