// Host-обёртка для tests/test_dns_wire.py и tests/test_net_probe.py: гоняет на
// ПК разбор DNS (src/dns_wire.cpp) и сетевую часть перебора адресов
// (src/net_probe.cpp) — те же исходники, что в прошивке.
//   build <имя> <номер>                 -> HEX <запрос>  | FAIL
//   parse <запрос.bin> <ответ.bin>      -> <ИТОГ> [адреса]
//   parsemany <запрос.bin> <пачка.bin>  -> по строке <ИТОГ> [адреса] на пакет;
//                                          пачка — [длина LE16][пакет]...
//   usable <адрес>                      -> YES | NO
//   list <адрес>...                     -> принятые списком адреса
//   dns <сервер> <имя>                  -> <мс> [адреса]
//   collect <имя> <серверы,> <уже,>     -> <мс> [адреса]   («-» — пусто)
//   probe <порт> <адрес>...             -> <мс> [номера ответивших]
//   tunnel <прокси> <порт> <учётка> <узел> <порт> <срок мс> <файл|->
//                                       -> OK <мс> <hex первых байт от узла>
//                                        | FAIL <мс> <причина>
//          файл — что послать узлу сквозь туннель (src/proxy_tunnel.cpp)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

#include <Arduino.h>

#include <lwip/sockets.h>

#include "zifi/dns_wire.hpp"
#include "zifi/net_probe.hpp"
#include "zifi/proxy_tunnel.hpp"

using namespace zifi;

namespace {

std::vector<uint8_t> readFile(const char* path) {
  std::vector<uint8_t> data;
  FILE* file = fopen(path, "rb");
  if (file == nullptr) {
    return data;
  }
  uint8_t buffer[4096];
  size_t got;
  while ((got = fread(buffer, 1, sizeof(buffer), file)) != 0) {
    data.insert(data.end(), buffer, buffer + got);
  }
  fclose(file);
  return data;
}

bool parseIp(const char* text, Ipv4& address) {
  unsigned a, b, c, d;
  char tail;
  if (sscanf(text, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 || a > 255 ||
      b > 255 || c > 255 || d > 255) {
    return false;
  }
  address = Ipv4{{static_cast<uint8_t>(a), static_cast<uint8_t>(b),
                  static_cast<uint8_t>(c), static_cast<uint8_t>(d)}};
  return true;
}

void printList(const Ipv4List& list) {
  for (size_t index = 0; index < list.size(); ++index) {
    printf(" %u.%u.%u.%u", list[index].b[0], list[index].b[1],
           list[index].b[2], list[index].b[3]);
  }
}

const char* verdictName(DnsAnswer verdict) {
  switch (verdict) {
    case DnsAnswer::kAddresses: return "ADDRESSES";
    case DnsAnswer::kEmpty: return "EMPTY";
    case DnsAnswer::kRefused: return "REFUSED";
    case DnsAnswer::kForeign: return "FOREIGN";
    default: return "BROKEN";
  }
}

void printParsed(const std::vector<uint8_t>& query, const uint8_t* packet,
                 size_t length) {
  Ipv4List list;
  const DnsAnswer verdict =
      dnsParseAnswer(query.data(), query.size(), packet, length, list);
  printf("%s", verdictName(verdict));
  printList(list);
  printf("\n");
}

// Список через запятую в необработанный массив: годность проверяет сам код.
std::vector<Ipv4> splitIps(const char* text) {
  std::vector<Ipv4> result;
  if (strcmp(text, "-") == 0) {
    return result;
  }
  std::string rest = text;
  size_t start = 0;
  while (start <= rest.size()) {
    size_t comma = rest.find(',', start);
    if (comma == std::string::npos) {
      comma = rest.size();
    }
    Ipv4 address{};
    if (parseIp(rest.substr(start, comma - start).c_str(), address)) {
      result.push_back(address);
    }
    start = comma + 1;
  }
  return result;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    return 2;
  }
  const std::string command = argv[1];

  if (command == "build" && argc == 4) {
    uint8_t packet[272];
    const size_t length = dnsBuildQuery(
        argv[2], static_cast<uint16_t>(strtoul(argv[3], nullptr, 0)), packet,
        sizeof(packet));
    if (length == 0) {
      printf("FAIL\n");
      return 0;
    }
    printf("HEX ");
    for (size_t index = 0; index < length; ++index) {
      printf("%02x", packet[index]);
    }
    printf("\n");
    return 0;
  }

  if (command == "parse" && argc == 4) {
    const std::vector<uint8_t> query = readFile(argv[2]);
    const std::vector<uint8_t> answer = readFile(argv[3]);
    printParsed(query, answer.data(), answer.size());
    return 0;
  }

  if (command == "parsemany" && argc == 4) {
    const std::vector<uint8_t> query = readFile(argv[2]);
    const std::vector<uint8_t> pack = readFile(argv[3]);
    size_t offset = 0;
    while (offset + 2 <= pack.size()) {
      const size_t length = pack[offset] | (pack[offset + 1] << 8);
      offset += 2;
      if (offset + length > pack.size()) {
        return 3;
      }
      // Каждый пакет — в своём буфере ровно по длине: выход за его край
      // ловится отладочной кучей, а не прячется в соседних данных пачки.
      std::vector<uint8_t> packet(pack.begin() + offset,
                                  pack.begin() + offset + length);
      printParsed(query, packet.data(), packet.size());
      offset += length;
    }
    return 0;
  }

  if (command == "usable" && argc == 3) {
    Ipv4 address{};
    printf("%s\n", parseIp(argv[2], address) && ipv4Usable(address) ? "YES"
                                                                    : "NO");
    return 0;
  }

  if (command == "list") {
    Ipv4List list;
    for (int index = 2; index < argc; ++index) {
      Ipv4 address{};
      if (parseIp(argv[index], address)) {
        list.add(address);
      }
    }
    printf("LIST");
    printList(list);
    printf("\n");
    return 0;
  }

  if (command == "dns" && argc == 4) {
    Ipv4 server{};
    if (!parseIp(argv[2], server)) {
      return 2;
    }
    Ipv4List list;
    const uint32_t started = millis();
    dnsAsk(server, argv[3], list);
    printf("%u", static_cast<unsigned>(millis() - started));
    printList(list);
    printf("\n");
    return 0;
  }

  if (command == "collect" && argc == 5) {
    const std::vector<Ipv4> servers = splitIps(argv[3]);
    Ipv4List tried;
    for (const Ipv4& address : splitIps(argv[4])) {
      tried.add(address);
    }
    Ipv4List list;
    const uint32_t started = millis();
    collectAddresses(argv[2], servers.data(), servers.size(), tried, list);
    printf("%u", static_cast<unsigned>(millis() - started));
    printList(list);
    printf("\n");
    return 0;
  }

  if (command == "probe" && argc >= 4) {
    Ipv4List list;
    for (int index = 3; index < argc; ++index) {
      Ipv4 address{};
      if (!parseIp(argv[index], address) || !list.add(address)) {
        return 2;
      }
    }
    uint8_t alive[Ipv4List::kCapacity];
    const uint32_t started = millis();
    const size_t count = tcpProbe(
        list, static_cast<uint16_t>(strtoul(argv[2], nullptr, 0)), alive);
    printf("%u", static_cast<unsigned>(millis() - started));
    for (size_t index = 0; index < count; ++index) {
      printf(" %u", alive[index]);
    }
    printf("\n");
    return 0;
  }

  if (command == "tunnel" && argc == 9) {
    Ipv4 proxy{};
    if (!parseIp(argv[2], proxy)) {
      return 2;
    }
    char why[16] = {};
    const uint32_t started = millis();
    const int fd = proxyTunnelOpen(
        proxy, static_cast<uint16_t>(strtoul(argv[3], nullptr, 0)), argv[4],
        argv[5], static_cast<uint16_t>(strtoul(argv[6], nullptr, 0)),
        static_cast<uint32_t>(strtoul(argv[7], nullptr, 0)), why, sizeof(why));
    const unsigned elapsed = static_cast<unsigned>(millis() - started);
    if (fd < 0) {
      printf("FAIL %u %s\n", elapsed, why);
      return 0;
    }
    // Туннель открыт: дальше это обычное соединение с узлом. Шлём, что дали,
    // и показываем первые байты ответа — так видно, что прокси прозрачен и
    // что разбор его ответа не съел ни байта от узла.
    if (strcmp(argv[8], "-") != 0) {
      const std::vector<uint8_t> payload = readFile(argv[8]);
      size_t sent = 0;
      const uint32_t sendStarted = millis();
      while (sent < payload.size() && millis() - sendStarted < 5000) {
        const int wrote =
            lwip_send(fd, payload.data() + sent, payload.size() - sent, 0);
        if (wrote > 0) {
          sent += static_cast<size_t>(wrote);
        } else {
          delay(5);
        }
      }
    }
    uint8_t reply[64];
    size_t got = 0;
    const uint32_t readStarted = millis();
    uint32_t lastByte = 0;
    // Ждём первого байта до 5 с, после него добираем ещё 300 мс.
    while (got < sizeof(reply) &&
           (got == 0 ? millis() - readStarted < 5000
                     : millis() - lastByte < 300)) {
      const int part = lwip_recv(fd, reply + got, sizeof(reply) - got, 0);
      if (part > 0) {
        got += static_cast<size_t>(part);
        lastByte = millis();
      } else if (part == 0) {
        break;
      } else {
        delay(5);
      }
    }
    lwip_close(fd);
    printf("OK %u ", elapsed);
    for (size_t index = 0; index < got; ++index) {
      printf("%02x", reply[index]);
    }
    printf("\n");
    return 0;
  }

  return 2;
}
