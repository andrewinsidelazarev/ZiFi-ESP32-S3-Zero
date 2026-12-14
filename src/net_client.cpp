#include "zifi/net_client.hpp"

#include "zifi/net_probe.hpp"
#include "zifi/proxy_tunnel.hpp"

#include <Arduino.h>

#include <ctype.h>
#include <errno.h>
#include <lwip/sockets.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

namespace zifi {
namespace {

extern const uint8_t kCaBundleStart[]
    asm("_binary_data_cert_x509_crt_bundle_bin_start");

void setError(char* error, size_t size, const char* text) {
  if (error != nullptr && size != 0) {
    snprintf(error, size, "%s", text == nullptr ? "error" : text);
  }
}

bool startsWithIgnoreCase(const char* begin, const char* end,
                          const char* prefix) {
  while (*prefix != 0) {
    if (begin == end ||
        tolower(static_cast<unsigned char>(*begin)) !=
            tolower(static_cast<unsigned char>(*prefix))) {
      return false;
    }
    ++begin;
    ++prefix;
  }
  return true;
}

bool containsIgnoreCase(const char* begin, const char* end,
                        const char* token) {
  const size_t tokenLength = strlen(token);
  for (const char* at = begin; at + tokenLength <= end; ++at) {
    if (startsWithIgnoreCase(at, end, token)) {
      return true;
    }
  }
  return false;
}

bool isRedirectStatus(uint16_t statusCode) {
  return statusCode == 301 || statusCode == 302 || statusCode == 303 ||
         statusCode == 307 || statusCode == 308;
}

// --- Открытие TLS: перебор адресов узла --------------------------------------
//
// Декабрь 2026: у человека онлайн-обновление и WC Update отвечали
// «tls: ERROR - Generic error», а остальная сеть работала. Этот текст — код −1
// клиента TLS ядра Arduino: TCP не соединился либо рукопожатие не уложилось в
// срок. Прошивка брала у DNS один адрес и делала одну попытку; у
// raw.githubusercontent.com адресов четыре, и когда провайдер пропускает лишь
// часть из них, одна попытка обречена. Теперь при неудаче берутся все адреса
// узла, одновременной пробой выясняется, какие отвечают, и TLS идёт к ним.

// Окно на TCP-соединение с одним адресом — те же 8 с, что у обычного HTTP
// (см. open). lwIP повторяет SYN через 3 с: в окно попадает и первый SYN, и
// его повтор. Это же число клиент TLS ядра берёт сроком на запись, поэтому
// меньше 8 с — срока sendAll — его делать нельзя.
constexpr uint32_t kTcpConnectSeconds = 8;
constexpr uint32_t kTlsHandshakeSeconds = 12;
// После этого срока новые попытки не начинаются. Z80 ждёт дольше: update.sna
// раз в 5 с проверяет ESP командой PING, WC Update терпит 60 с тишины.
constexpr uint32_t kTlsOpenBudgetMs = 30000;
constexpr unsigned kTlsMaxAttempts = 4;
// Срок на туннель: соединение с прокси, запрос и его ответ. Прокси отвечает,
// только соединившись с узлом, — отсюда запас.
constexpr uint32_t kProxyTunnelMs = 10000;
// Учётная запись прокси — та же, что в запросах обычного HTTP ниже.
constexpr char kProxyAuthorization[] = "Basic eng6eng=";

Ipv4 toIpv4(const IPAddress& address) {
  return Ipv4{{address[0], address[1], address[2], address[3]}};
}

}  // namespace

NetClient::NetClient()
    : client_(),
      secureClient_(),
      transport_(nullptr),
      transportTls_(false),
      caBundleLoaded_(false),
      bodyActive_(false),
      bodyLengthKnown_(false),
      bodyExpected_(0),
      bodyReceived_(0),
      bodyLastActivityMs_(0),
      httpHeader_{},
      httpHost_{},
      httpPath_{},
      httpRequest_{},
      redirectLocation_{},
      pending_{},
      pendingOffset_(0),
      pendingLength_(0),
      goodRoutes_{},
      goodNext_(0) {}

char NetClient::proxyHost_[128] = {};
uint16_t NetClient::proxyPort_ = 0;
bool NetClient::proxyEnabled_ = false;
bool NetClient::proxyHttpsAlways_ = false;

bool NetClient::active() {
  return pendingLength_ > pendingOffset_ ||
         (transport_ != nullptr &&
          (transport_->connected() || transport_->available() > 0));
}

void NetClient::close() {
  client_.stop();
  secureClient_.stop();
  transport_ = nullptr;
  transportTls_ = false;
  bodyActive_ = false;
  bodyLengthKnown_ = false;
  bodyExpected_ = 0;
  bodyReceived_ = 0;
  bodyLastActivityMs_ = 0;
  pendingOffset_ = 0;
  pendingLength_ = 0;
}

bool NetClient::open(const char* host, uint16_t port,
                     char* error, size_t errorSize) {
  close();
  if (host == nullptr || *host == 0) {
    setError(error, errorSize, "no host");
    return false;
  }
  client_.setNoDelay(true);
  // У ESP32 перегрузка connect принимает миллисекунды, а setTimeout — секунды.
  // Задаём их раздельно, чтобы недоступный узел не подвесил Z80 на часы.
  if (!client_.connect(host, port, 8000)) {
    close();
    setError(error, errorSize, "connect failed");
    return false;
  }
  client_.setTimeout(8);
  transport_ = &client_;
  transportTls_ = false;
  setError(error, errorSize, "");
  return true;
}

bool NetClient::openTls(const char* host, uint16_t port,
                        char* error, size_t errorSize) {
  close();
  if (host == nullptr || *host == 0) {
    setError(error, errorSize, "no host");
    return false;
  }
  if (!caBundleLoaded_) {
    secureClient_.setCACertBundle(kCaBundleStart);
    caBundleLoaded_ = true;
  }
  secureClient_.setNoDelay(true);
  secureClient_.setHandshakeTimeout(kTlsHandshakeSeconds);

  const uint32_t started = millis();
  unsigned attempts = 0;
  int code = 0;
  char detail[48]{};
  char proxyWhy[16]{};
  bool proxyTried = false;
  Ipv4List tried;

  // «proxy_https: always» в zifi.ini: только через прокси. Прямого пути тут
  // нет намеренно — иначе отказ прокси прошёл бы незамеченным.
  if (proxyHttpsAlways_) {
    if (!proxyUsable()) {
      // Прокси в zifi.ini не задан либо не ответил при подключении к Wi-Fi.
      setError(error, errorSize, "px:off");
      return false;
    }
    if (connectTlsViaProxy(host, port, proxyWhy, sizeof(proxyWhy))) {
      setError(error, errorSize, "");
      return true;
    }
    if (error != nullptr && errorSize != 0) {
      snprintf(error, errorSize, "px:%s", proxyWhy);
    }
    return false;
  }

  // Как узел открылся в прошлый раз. Если через прокси — сразу туда: прямой
  // путь у этого провайдера уже не сработал, и ждать его заново незачем.
  Ipv4 first{};
  bool viaProxy = false;
  bool remembered = recallRoute(host, first, viaProxy);
  if (remembered && viaProxy) {
    if (proxyUsable()) {
      proxyTried = true;
      if (connectTlsViaProxy(host, port, proxyWhy, sizeof(proxyWhy))) {
        setError(error, errorSize, "");
        return true;
      }
    }
    forgetRoute(host);
    remembered = false;
  }

  // Шаг 1 — обычный путь, как раньше: один адрес. Либо тот, по которому узел
  // ответил в прошлый раз, либо первый от сервера имён из настроек сети.
  bool haveFirst = remembered;
  if (!haveFirst) {
    IPAddress resolved;
    if (WiFi.hostByName(host, resolved)) {
      first = toIpv4(resolved);
      haveFirst = ipv4Usable(first);
    }
  }
  if (haveFirst) {
    tried.add(first);
    ++attempts;
    if (connectTlsTo(first, port, host, code, detail, sizeof(detail))) {
      rememberRoute(host, first, false);
      setError(error, errorSize, "");
      return true;
    }
    if (remembered) {
      forgetRoute(host);
    }
  }

  // Шаг 2 — прямо не вышло: туннель через прокси из zifi.ini. Он идёт раньше
  // перебора адресов: прокси выручает при любой причине отказа, в том числе
  // когда провайдер не пускает к узлу вовсе, и отвечает за секунду-две.
  if (!proxyTried && proxyUsable()) {
    proxyTried = true;
    if (connectTlsViaProxy(host, port, proxyWhy, sizeof(proxyWhy))) {
      rememberRoute(host, first, true);
      setError(error, errorSize, "");
      return true;
    }
  }

  // Что сказать, если дальше дело не пойдёт: итог шага 1. Тексты отказа
  // короткие намеренно: update.sna показывает после «update-check:» только
  // 25 знаков.
  char text[48]{};
  if (!haveFirst) {
    snprintf(text, sizeof(text), "dns failed");
  } else if (code == -1) {
    snprintf(text, sizeof(text), "tls t/o %u.%u.%u.%u", first.b[0], first.b[1],
             first.b[2], first.b[3]);
  } else if (detail[0] != 0) {
    snprintf(text, sizeof(text), "tls: %.40s", detail);
  } else {
    snprintf(text, sizeof(text), "tls connect failed");
  }

  // Шаг 3 — прокси нет или он не помог: все адреса узла. Уже испытанный адрес
  // тоже идёт в список, последним: проба покажет, жив ли он, и, если других
  // нет, по нему будет сделана вторая попытка. Если время уже вышло (и прямой
  // путь, и прокси висели до своих сроков), перебор не начинается: Z80 ждёт
  // ответа не бесконечно.
  Ipv4List addresses;
  IPAddress literal;
  const bool timeLeft =
      static_cast<uint32_t>(millis() - started) < kTlsOpenBudgetMs;
  if (timeLeft && !literal.fromString(host)) {
    const Ipv4 servers[2] = {toIpv4(WiFi.dnsIP(0)), toIpv4(WiFi.dnsIP(1))};
    collectAddresses(host, servers, 2, tried, addresses);
  }
  for (size_t index = 0; index < tried.size(); ++index) {
    addresses.add(tried[index]);
  }

  size_t aliveCount = 0;
  if (timeLeft && addresses.size() == 0) {
    snprintf(text, sizeof(text), "dns failed");
  } else if (timeLeft) {
    // Шаг 4 — проба всех адресов разом и TLS к ответившим.
    uint8_t alive[Ipv4List::kCapacity];
    aliveCount = tcpProbe(addresses, port, alive);
    if (aliveCount == 0) {
      // «tcp 0/4» — на TCP не ответил ни один адрес из четырёх.
      const Ipv4& shown = addresses[0];
      snprintf(text, sizeof(text), "tcp 0/%u %u.%u.%u.%u",
               static_cast<unsigned>(addresses.size()), shown.b[0], shown.b[1],
               shown.b[2], shown.b[3]);
    } else {
      Ipv4 last = addresses[alive[0]];
      bool probedAttempt = false;
      code = 0;
      detail[0] = 0;
      // Первый проход — адреса, по которым ещё не ходили; второй — повтор уже
      // испытанного: неудача шага 1 могла быть случайной потерей пакетов.
      for (unsigned pass = 0; pass < 2; ++pass) {
        for (size_t index = 0; index < aliveCount; ++index) {
          const Ipv4& address = addresses[alive[index]];
          if (tried.contains(address) != (pass == 1)) {
            continue;
          }
          // Новая попытка начинается, только пока есть время.
          if (attempts >= kTlsMaxAttempts ||
              static_cast<uint32_t>(millis() - started) >= kTlsOpenBudgetMs) {
            continue;
          }
          probedAttempt = true;
          ++attempts;
          last = address;
          if (connectTlsTo(address, port, host, code, detail,
                           sizeof(detail))) {
            rememberRoute(host, address, false);
            setError(error, errorSize, "");
            return true;
          }
        }
      }
      if (!probedAttempt) {
        // Проба прошла, но время вышло раньше попытки: остаётся итог шага 1.
      } else if (code == -1) {
        // −1 клиента TLS: TCP отвечает (проба прошла), а рукопожатие не
        // уложилось в срок. В хвосте — сколько адресов из скольких ответили.
        snprintf(text, sizeof(text), "tls t/o %u.%u.%u.%u tcp %u/%u",
                 last.b[0], last.b[1], last.b[2], last.b[3],
                 static_cast<unsigned>(aliveCount),
                 static_cast<unsigned>(addresses.size()));
      } else if (detail[0] != 0) {
        snprintf(text, sizeof(text), "tls: %.40s", detail);
      } else {
        snprintf(text, sizeof(text), "tls connect failed");
      }
    }
  }

  if (error != nullptr && errorSize != 0) {
    if (proxyTried) {
      // Прокси тоже пробовали. Его причина идёт первой: она короткая, и в
      // узком окне update.sna рядом с ней ещё помещается вид прямого отказа.
      snprintf(error, errorSize, "px:%s %s", proxyWhy, text);
    } else {
      snprintf(error, errorSize, "%s", text);
    }
  }
  return false;
}

bool NetClient::connectTlsTo(const Ipv4& address, uint16_t port,
                             const char* host, int& code, char* detail,
                             size_t detailSize) {
  // До соединения setTimeout задаёт окно TCP, после — тайм-аут чтения и записи.
  secureClient_.setTimeout(kTcpConnectSeconds);
  const IPAddress ip(address.b[0], address.b[1], address.b[2], address.b[3]);
  // Имя узла передаётся отдельно от адреса: по нему идёт SNI и сверяется
  // сертификат. Проверка та же, что при соединении по имени.
  if (secureClient_.connect(ip, port, host, nullptr, nullptr, nullptr)) {
    secureClient_.setTimeout(8);
    transport_ = &secureClient_;
    transportTls_ = true;
    code = 0;
    return true;
  }
  if (detailSize != 0) {
    detail[0] = 0;
  }
  code = secureClient_.lastError(detail, detailSize);
  secureClient_.stop();
  return false;
}

bool NetClient::proxyUsable() const {
  return proxyEnabled_ && proxyHost_[0] != 0 && proxyPort_ != 0;
}

bool NetClient::connectTlsViaProxy(const char* host, uint16_t port, char* why,
                                   size_t whySize) {
  IPAddress proxy;
  if (!WiFi.hostByName(proxyHost_, proxy)) {
    snprintf(why, whySize, "dns");
    return false;
  }
  const int tunnel =
      proxyTunnelOpen(toIpv4(proxy), proxyPort_, kProxyAuthorization, host,
                      port, kProxyTunnelMs, why, whySize);
  if (tunnel < 0) {
    return false;
  }
  // Сертификат и имя проверяются у самого узла, как при прямом соединении:
  // прокси только перекладывает байты.
  if (!secureClient_.startOverSocket(tunnel, host,
                                     kTcpConnectSeconds * 1000)) {
    snprintf(why, whySize, "tls");
    return false;
  }
  secureClient_.setTimeout(8);
  transport_ = &secureClient_;
  transportTls_ = true;
  return true;
}

bool NetClient::recallRoute(const char* host, Ipv4& address,
                            bool& viaProxy) const {
  for (const GoodRoute& entry : goodRoutes_) {
    if (entry.host[0] != 0 && strcasecmp(entry.host, host) == 0) {
      address = entry.address;
      viaProxy = entry.viaProxy;
      return true;
    }
  }
  return false;
}

void NetClient::rememberRoute(const char* host, const Ipv4& address,
                              bool viaProxy) {
  if (strlen(host) >= sizeof(goodRoutes_[0].host)) {
    return;
  }
  for (GoodRoute& entry : goodRoutes_) {
    if (entry.host[0] != 0 && strcasecmp(entry.host, host) == 0) {
      entry.address = address;
      entry.viaProxy = viaProxy;
      return;
    }
  }
  GoodRoute& entry = goodRoutes_[goodNext_];
  goodNext_ = static_cast<uint8_t>(
      (goodNext_ + 1) % (sizeof(goodRoutes_) / sizeof(goodRoutes_[0])));
  snprintf(entry.host, sizeof(entry.host), "%s", host);
  entry.address = address;
  entry.viaProxy = viaProxy;
}

void NetClient::forgetRoute(const char* host) {
  for (GoodRoute& entry : goodRoutes_) {
    if (strcasecmp(entry.host, host) == 0) {
      entry.host[0] = 0;
    }
  }
}

bool NetClient::sendAll(const uint8_t* data, size_t length,
                        char* error, size_t errorSize) {
  if (!active()) {
    setError(error, errorSize, "not open");
    return false;
  }
  if (data == nullptr && length != 0) {
    setError(error, errorSize, "send null");
    return false;
  }
  size_t offset = 0;
  uint32_t idleSince = millis();
  while (offset < length) {
    const size_t written = transport_->write(data + offset, length - offset);
    if (written != 0) {
      offset += written;
      idleSince = millis();
      vTaskDelay(1);
      continue;
    }
    if (!transport_->connected() ||
        static_cast<uint32_t>(millis() - idleSince) >= 8000) {
      setError(error, errorSize, "short send");
      return false;
    }
    vTaskDelay(pdMS_TO_TICKS(2));
  }
  setError(error, errorSize, "");
  return true;
}

bool NetClient::receive(uint8_t* output, size_t limit, size_t& received,
                        bool& eof, char* error, size_t errorSize) {
  received = 0;
  eof = false;
  if (output == nullptr || limit == 0) {
    setError(error, errorSize, "receive range");
    return false;
  }

  // Content-Length является границей тела HTTP, поэтому ждать отдельного FIN
  // от TLS после последнего байта не требуется. WiFiClientSecure некоторых
  // версий оставляет connected() истинным после close_notify.
  if (bodyActive_ && bodyLengthKnown_ && bodyReceived_ >= bodyExpected_) {
    eof = true;
    close();
    setError(error, errorSize, "");
    return true;
  }

  if (pendingOffset_ < pendingLength_) {
    const size_t pending = pendingLength_ - pendingOffset_;
    received = limit < pending ? limit : pending;
    if (bodyActive_ && bodyLengthKnown_) {
      const uint32_t remaining = bodyExpected_ - bodyReceived_;
      if (received > remaining) {
        received = static_cast<size_t>(remaining);
      }
    }
    memcpy(output, pending_ + pendingOffset_, received);
    pendingOffset_ += received;
    if (pendingOffset_ == pendingLength_) {
      pendingOffset_ = pendingLength_ = 0;
    }
    if (bodyActive_) {
      bodyReceived_ += static_cast<uint32_t>(received);
      bodyLastActivityMs_ = millis();
    }
    setError(error, errorSize, "");
    return true;
  }

  const int available = transport_ != nullptr ? transport_->available() : 0;
  if (available > 0) {
    const size_t have = static_cast<size_t>(available);
    size_t wanted = limit < have ? limit : have;
    if (bodyActive_ && bodyLengthKnown_) {
      const uint32_t remaining = bodyExpected_ - bodyReceived_;
      if (wanted > remaining) {
        wanted = static_cast<size_t>(remaining);
      }
    }
    const int count = transport_->read(output, wanted);
    if (count < 0) {
      setError(error, errorSize, "recv failed");
      return false;
    }
    received = static_cast<size_t>(count);
    if (bodyActive_ && received != 0) {
      bodyReceived_ += static_cast<uint32_t>(received);
      bodyLastActivityMs_ = millis();
    }
    setError(error, errorSize, "");
    return true;
  }

  // Для TLS проверяем также настоящий FIN нижележащего сокета: реализация
  // WiFiClientSecure может не сбросить connected() после close_notify.
  eof = transport_ == nullptr || !transport_->connected() ||
        (transportTls_ && tlsPeerClosed());
  if (eof) {
    close();
    setError(error, errorSize, "");
    return true;
  }

  // Сломанный сервер или потерянный TLS FIN больше не оставляет Z80 в вечном
  // цикле пустых NET_RECV. Это именно ошибка, а не успешный EOF: неизвестное
  // либо недополученное тело нельзя молча принять как целый файл.
  constexpr uint32_t kHttpBodyIdleTimeoutMs = 30000;
  if (bodyActive_ &&
      static_cast<uint32_t>(millis() - bodyLastActivityMs_) >=
          kHttpBodyIdleTimeoutMs) {
    close();
    setError(error, errorSize, "body timeout");
    return false;
  }
  setError(error, errorSize, "");
  return true;
}

bool NetClient::tlsPeerClosed() const {
  const int socket = secureClient_.fd();
  if (socket < 0) {
    return true;
  }
  uint8_t probe = 0;
  const int result = recv(socket, &probe, sizeof(probe),
                          MSG_PEEK | MSG_DONTWAIT);
  // Ноль — корректный TCP EOF. Остальные ошибки здесь не объявляем успехом:
  // тайм-аут тела выше превратит застрявший канал в явный отказ.
  return result == 0;
}

bool NetClient::readHttpHeader(uint16_t& statusCode, uint32_t& contentLength,
                               char* error, size_t errorSize) {
  if (transport_ == nullptr) {
    setError(error, errorSize, "not open");
    return false;
  }
  char* header = httpHeader_;
  redirectLocation_[0] = 0;
  size_t used = 0;
  const uint32_t started = millis();
  int bodyAt = -1;

  while (static_cast<uint32_t>(millis() - started) < 10000) {
    while (transport_->available() > 0 && used < sizeof(httpHeader_) - 1) {
      const int value = transport_->read();
      if (value < 0) {
        break;
      }
      header[used++] = static_cast<char>(value);
      if (used >= 4 && memcmp(header + used - 4, "\r\n\r\n", 4) == 0) {
        bodyAt = static_cast<int>(used);
        break;
      }
    }
    if (bodyAt >= 0) {
      break;
    }
    if (!transport_->connected() && transport_->available() == 0) {
      setError(error, errorSize, "closed in header");
      return false;
    }
    if (used == sizeof(httpHeader_) - 1) {
      setError(error, errorSize, "header too long");
      return false;
    }
    vTaskDelay(pdMS_TO_TICKS(2));
  }
  if (bodyAt < 0) {
    setError(error, errorSize, "header timeout");
    return false;
  }

  header[used] = 0;
  statusCode = 0;
  contentLength = 0;
  bodyLengthKnown_ = false;
  const char* firstSpace = strchr(header, ' ');
  if (firstSpace != nullptr) {
    statusCode = static_cast<uint16_t>(strtoul(firstSpace + 1, nullptr, 10));
  }
  bool chunked = false;
  const char* line = header;
  while (line < header + bodyAt) {
    const char* next = strstr(line, "\r\n");
    if (next == nullptr) {
      break;
    }
    constexpr char kLengthName[] = "content-length:";
    constexpr char kEncodingName[] = "transfer-encoding:";
    constexpr char kLocationName[] = "location:";
    if (startsWithIgnoreCase(line, next, kLengthName)) {
      const char* value = line + sizeof(kLengthName) - 1;
      while (value < next && (*value == ' ' || *value == '\t')) {
        ++value;
      }
      char* parsedEnd = nullptr;
      const unsigned long parsed = strtoul(value, &parsedEnd, 10);
      while (parsedEnd < next && (*parsedEnd == ' ' || *parsedEnd == '\t')) {
        ++parsedEnd;
      }
      if (parsedEnd == value || parsedEnd != next) {
        setError(error, errorSize, "bad content length");
        return false;
      }
      contentLength = static_cast<uint32_t>(parsed);
      bodyLengthKnown_ = true;
    } else if (startsWithIgnoreCase(line, next, kEncodingName) &&
               containsIgnoreCase(line + sizeof(kEncodingName) - 1, next,
                                  "chunked")) {
      chunked = true;
    } else if (startsWithIgnoreCase(line, next, kLocationName)) {
      const char* value = line + sizeof(kLocationName) - 1;
      while (value < next && (*value == ' ' || *value == '\t')) {
        ++value;
      }
      const char* valueEnd = next;
      while (valueEnd > value &&
             (valueEnd[-1] == ' ' || valueEnd[-1] == '\t')) {
        --valueEnd;
      }
      const size_t valueLength = static_cast<size_t>(valueEnd - value);
      if (valueLength < sizeof(redirectLocation_)) {
        memcpy(redirectLocation_, value, valueLength);
        redirectLocation_[valueLength] = 0;
      }
    }
    line = next + 2;
  }
  if (chunked && !isRedirectStatus(statusCode)) {
    setError(error, errorSize, "chunked unsupported");
    return false;
  }

  pendingOffset_ = 0;
  pendingLength_ = 0;
  setError(error, errorSize, "");
  return true;
}

bool NetClient::applyRedirect(uint16_t& port, bool& useTls,
                              char* error, size_t errorSize) {
  const char* location = redirectLocation_;
  const char* locationEnd = location + strlen(location);
  const bool wasTls = useTls;
  bool absolute = false;
  const char* authority = nullptr;

  if (startsWithIgnoreCase(location, locationEnd, "https://")) {
    absolute = true;
    useTls = true;
    authority = location + 8;
  } else if (startsWithIgnoreCase(location, locationEnd, "http://")) {
    absolute = true;
    useTls = false;
    authority = location + 7;
  } else if (location[0] == '/' && location[1] == '/') {
    absolute = true;
    authority = location + 2;
  }
  if (wasTls && !useTls) {
    setError(error, errorSize, "redirect tls downgrade");
    return false;
  }

  if (absolute) {
    const char* authorityEnd = authority;
    while (*authorityEnd != 0 && *authorityEnd != '/' &&
           *authorityEnd != '?' && *authorityEnd != '#') {
      ++authorityEnd;
    }
    const char* colon = nullptr;
    for (const char* at = authority; at < authorityEnd; ++at) {
      if (*at == ':') {
        colon = at;
      }
    }
    const char* hostEnd = colon != nullptr ? colon : authorityEnd;
    const size_t hostLength = static_cast<size_t>(hostEnd - authority);
    if (hostLength == 0 || hostLength >= sizeof(httpHost_)) {
      setError(error, errorSize, "redirect host");
      return false;
    }
    memcpy(httpHost_, authority, hostLength);
    httpHost_[hostLength] = 0;

    port = useTls ? 443 : 80;
    if (colon != nullptr) {
      char* portEnd = nullptr;
      const unsigned long parsed = strtoul(colon + 1, &portEnd, 10);
      if (portEnd != authorityEnd || parsed == 0 || parsed > 65535) {
        setError(error, errorSize, "redirect port");
        return false;
      }
      port = static_cast<uint16_t>(parsed);
    }

    if (*authorityEnd == '/') {
      if (snprintf(httpPath_, sizeof(httpPath_), "%s", authorityEnd) >=
          static_cast<int>(sizeof(httpPath_))) {
        setError(error, errorSize, "redirect path");
        return false;
      }
    } else if (*authorityEnd == '?') {
      if (snprintf(httpPath_, sizeof(httpPath_), "/%s", authorityEnd) >=
          static_cast<int>(sizeof(httpPath_))) {
        setError(error, errorSize, "redirect path");
        return false;
      }
    } else {
      snprintf(httpPath_, sizeof(httpPath_), "/");
    }
  } else if (location[0] == '/') {
    if (snprintf(httpPath_, sizeof(httpPath_), "%s", location) >=
        static_cast<int>(sizeof(httpPath_))) {
      setError(error, errorSize, "redirect path");
      return false;
    }
  } else if (location[0] == '?') {
    char* query = strchr(httpPath_, '?');
    if (query != nullptr) {
      *query = 0;
    }
    const size_t used = strlen(httpPath_);
    if (snprintf(httpPath_ + used, sizeof(httpPath_) - used, "%s", location) >=
        static_cast<int>(sizeof(httpPath_) - used)) {
      setError(error, errorSize, "redirect path");
      return false;
    }
  } else {
    char* slash = strrchr(httpPath_, '/');
    const size_t prefix = slash != nullptr
                              ? static_cast<size_t>(slash - httpPath_) + 1
                              : 1;
    httpPath_[prefix] = 0;
    if (snprintf(httpPath_ + prefix, sizeof(httpPath_) - prefix,
                 "%s", location) >=
        static_cast<int>(sizeof(httpPath_) - prefix)) {
      setError(error, errorSize, "redirect path");
      return false;
    }
  }

  char* fragment = strchr(httpPath_, '#');
  if (fragment != nullptr) {
    *fragment = 0;
  }
  if (httpPath_[0] == 0) {
    snprintf(httpPath_, sizeof(httpPath_), "/");
  }
  setError(error, errorSize, "");
  return true;
}

void NetClient::setProxy(const char* host, uint16_t port) {
  if (host != nullptr && *host != 0) {
    snprintf(proxyHost_, sizeof(proxyHost_), "%s", host);
    proxyPort_ = port != 0 ? port : 49281;
    proxyEnabled_ = true;
  } else {
    clearProxy();
  }
}

void NetClient::clearProxy() {
  proxyHost_[0] = 0;
  proxyPort_ = 0;
  proxyEnabled_ = false;
}

bool NetClient::httpGet(const char* host, uint16_t port, const char* path,
                        uint16_t& statusCode, uint32_t& contentLength,
                        char* error, size_t errorSize) {
  if (host == nullptr || *host == 0 ||
      snprintf(httpHost_, sizeof(httpHost_), "%s", host) >=
          static_cast<int>(sizeof(httpHost_))) {
    setError(error, errorSize, "http host");
    return false;
  }
  if (path == nullptr || *path == 0) {
    path = "/";
  }
  if (snprintf(httpPath_, sizeof(httpPath_), "%s", path) >=
      static_cast<int>(sizeof(httpPath_))) {
    setError(error, errorSize, "http path");
    return false;
  }

  constexpr unsigned kMaxRedirects = 5;
  bool useTls = port == 443;
  for (unsigned redirects = 0;; ++redirects) {
    // Настроенный простой HTTP proxy не умеет дать WiFiClientSecure проверяемый
    // TLS-туннель. HTTPS поэтому всегда идёт с ESP прямо на целевой сервер.
    const bool useProxy = !useTls && proxyEnabled_ && proxyHost_[0] != 0;
    const char* connectHost = useProxy ? proxyHost_ : httpHost_;
    const uint16_t connectPort = useProxy ? proxyPort_ : port;

    if (!(useTls ? openTls(connectHost, connectPort, error, errorSize)
                 : open(connectHost, connectPort, error, errorSize))) {
      return false;
    }

    int length = -1;
    if (useProxy && port != 80 && port != 0) {
      length = snprintf(
          httpRequest_, sizeof(httpRequest_),
          "GET http://%s:%u%s HTTP/1.0\r\n"
          "Host: %s:%u\r\n"
          "Proxy-Authorization: Basic eng6eng=\r\n"
          "User-Agent: ZiFi (ZX Evo)\r\n"
          "Accept: */*\r\n"
          "Accept-Encoding: identity\r\n"
          "Connection: close\r\n\r\n",
          httpHost_, port, httpPath_, httpHost_, port);
    } else if (useProxy) {
      length = snprintf(
          httpRequest_, sizeof(httpRequest_),
          "GET http://%s%s HTTP/1.0\r\n"
          "Host: %s\r\n"
          "Proxy-Authorization: Basic eng6eng=\r\n"
          "User-Agent: ZiFi (ZX Evo)\r\n"
          "Accept: */*\r\n"
          "Accept-Encoding: identity\r\n"
          "Connection: close\r\n\r\n",
          httpHost_, httpPath_, httpHost_);
    } else if (port != (useTls ? 443 : 80) && port != 0) {
      length = snprintf(
          httpRequest_, sizeof(httpRequest_),
          "GET %s HTTP/1.0\r\n"
          "Host: %s:%u\r\n"
          "User-Agent: ZiFi (ZX Evo)\r\n"
          "Accept: */*\r\n"
          "Accept-Encoding: identity\r\n"
          "Connection: close\r\n\r\n",
          httpPath_, httpHost_, port);
    } else {
      length = snprintf(
          httpRequest_, sizeof(httpRequest_),
          "GET %s HTTP/1.0\r\n"
          "Host: %s\r\n"
          "User-Agent: ZiFi (ZX Evo)\r\n"
          "Accept: */*\r\n"
          "Accept-Encoding: identity\r\n"
          "Connection: close\r\n\r\n",
          httpPath_, httpHost_);
    }

    if (length < 0 || static_cast<size_t>(length) >= sizeof(httpRequest_)) {
      close();
      setError(error, errorSize, "request too long");
      return false;
    }
    if (!sendAll(reinterpret_cast<const uint8_t*>(httpRequest_),
                 static_cast<size_t>(length), error, errorSize) ||
        !readHttpHeader(statusCode, contentLength, error, errorSize)) {
      close();
      return false;
    }
    if (!isRedirectStatus(statusCode)) {
      bodyActive_ = true;
      bodyExpected_ = contentLength;
      bodyReceived_ = 0;
      bodyLastActivityMs_ = millis();
      return true;
    }
    if (redirectLocation_[0] == 0) {
      close();
      setError(error, errorSize, "redirect no location");
      return false;
    }
    if (redirects >= kMaxRedirects - 1) {
      close();
      setError(error, errorSize, "too many redirects");
      return false;
    }
    close();
    if (!applyRedirect(port, useTls, error, errorSize)) {
      return false;
    }
  }
}

bool NetClient::probe(const char* host, uint16_t port, uint16_t& elapsedMs) {
  WiFiClient probeClient;
  const uint32_t started = millis();
  const bool connected = probeClient.connect(host, port, 3000);
  const uint32_t elapsed = millis() - started;
  probeClient.stop();
  elapsedMs = static_cast<uint16_t>(elapsed < 0xFFFFUL ? elapsed : 0xFFFFUL);
  return connected;
}

}  // namespace zifi
