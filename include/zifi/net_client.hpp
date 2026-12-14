#pragma once

#include <WiFi.h>
#include <WiFiClientSecure.h>

#include <stddef.h>
#include <stdint.h>

#include "zifi/dns_wire.hpp"
#include "zifi/tls_tunnel.hpp"

namespace zifi {

// Один исходящий TCP-клиент. HTTP-заголовок разбирается на ESP, а тело остаётся
// в TCP и вытягивается Z80 командами NET_RECV.
// Все методы вызываются только сетевой задачей ядра 0.
class NetClient {
 public:
  NetClient();

  bool open(const char* host, uint16_t port, char* error, size_t errorSize);
  bool sendAll(const uint8_t* data, size_t length,
               char* error, size_t errorSize);
  bool receive(uint8_t* output, size_t limit, size_t& received, bool& eof,
               char* error, size_t errorSize);
  bool httpGet(const char* host, uint16_t port, const char* path,
               uint16_t& statusCode, uint32_t& contentLength,
               char* error, size_t errorSize);
  bool probe(const char* host, uint16_t port, uint16_t& elapsedMs);
  void setProxy(const char* host, uint16_t port);
  // «proxy_https: always» в zifi.ini: HTTPS только через прокси. Без этого
  // прокси для HTTPS — запасной путь после неудачи прямого. Признак живёт
  // отдельно от самого прокси: если прокси не задан или не ответил, HTTPS в
  // этом режиме даёт ошибку, а не уходит молча напрямую.
  static void setProxyHttpsAlways(bool always) { proxyHttpsAlways_ = always; }
  void clearProxy();
  bool proxyEnabled() const { return proxyEnabled_; }
  const char* proxyHost() const { return proxyHost_; }
  uint16_t proxyPort() const { return proxyPort_; }
  void close();
  bool active();

 private:
  bool openTls(const char* host, uint16_t port,
               char* error, size_t errorSize);
  bool applyRedirect(uint16_t& port, bool& useTls,
                     char* error, size_t errorSize);
  bool readHttpHeader(uint16_t& statusCode, uint32_t& contentLength,
                      char* error, size_t errorSize);
  bool tlsPeerClosed() const;
  // Одна попытка TLS по готовому адресу. code — код mbedTLS (−1 — время
  // вышло), detail — его текст.
  bool connectTlsTo(const Ipv4& address, uint16_t port, const char* host,
                    int& code, char* detail, size_t detailSize);
  // TLS с узлом сквозь прокси из zifi.ini. why — причина отказа самого
  // прокси (см. proxyTunnelOpen) либо «tls», когда туннель открылся, а
  // рукопожатие с узлом не прошло.
  bool connectTlsViaProxy(const char* host, uint16_t port, char* why,
                          size_t whySize);
  bool proxyUsable() const;
  bool recallRoute(const char* host, Ipv4& address, bool& viaProxy) const;
  void rememberRoute(const char* host, const Ipv4& address, bool viaProxy);
  void forgetRoute(const char* host);

  // Как узел открылся в прошлый раз: по какому адресу либо через прокси.
  // Обновлятор WC открывает соединение на каждый файл: без этой памяти каждое
  // из них заново тратило бы секунды на молчащие адреса. Двух записей
  // хватает: api.github.com и raw.githubusercontent.com.
  struct GoodRoute {
    char host[64];
    Ipv4 address;
    bool viaProxy;
  };

  WiFiClient client_;
  TunnelTlsClient secureClient_;
  WiFiClient* transport_;
  bool transportTls_;
  bool caBundleLoaded_;
  bool bodyActive_;
  bool bodyLengthKnown_;
  uint32_t bodyExpected_;
  uint32_t bodyReceived_;
  uint32_t bodyLastActivityMs_;
  // Прокси один на всё устройство — он из zifi.ini, — а клиентов два: общий
  // и свой у обновлятора WC. Поэтому настройка общая для всех экземпляров.
  // Меняет её только сетевая задача, командой WIFI_INI, до начала сеансов.
  static char proxyHost_[128];
  static uint16_t proxyPort_;
  static bool proxyEnabled_;
  static bool proxyHttpsAlways_;
  // Крупные HTTP-буферы живут в объекте, а не на стеке сетевой задачи: поверх
  // httpGet на том же стеке выполняется ресурсоёмкое TLS-рукопожатие mbedTLS.
  char httpHeader_[2049];
  char httpHost_[128];
  char httpPath_[384];
  char httpRequest_[640];
  char redirectLocation_[512];
  uint8_t pending_[256];
  size_t pendingOffset_;
  size_t pendingLength_;
  GoodRoute goodRoutes_[2];
  uint8_t goodNext_;
};

}  // namespace zifi
