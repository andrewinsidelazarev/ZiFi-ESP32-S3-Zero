#include "zifi/tls_tunnel.hpp"

#include <Arduino.h>

#include <lwip/sockets.h>
#include <mbedtls/x509_crt.h>
#include <string.h>

// Функция набора корневых сертификатов библиотеки WiFiClientSecure. Её
// заголовок называется так же, как заголовок ESP-IDF (esp_crt_bundle.h),
// поэтому объявление повторено здесь — без гадания, какой из двух подключится.
extern "C" esp_err_t arduino_esp_crt_bundle_attach(void* conf);

namespace zifi {
namespace {

// Та же строка, что у start_ssl_client ядра.
constexpr char kPersonalization[] = "esp32-tls";

}  // namespace

bool TunnelTlsClient::startOverSocket(int socket, const char* host,
                                      uint32_t socketTimeoutMs) {
  // Прежний сеанс закрыт вызывающим (NetClient::close). stop() здесь лишь
  // гарантирует чистые структуры mbedTLS, как перед обычным connect.
  stop();
  _lastError = 0;
  sslclient_context* ssl = sslclient;
  if (socket < 0 || host == nullptr || *host == 0 || !_use_ca_bundle) {
    if (socket >= 0) {
      lwip_close(socket);
    }
    _lastError = MBEDTLS_ERR_SSL_BAD_INPUT_DATA;
    return false;
  }

  // С этого места сокет принадлежит клиенту: при любой неудаче его закроет
  // stop(), тем же путём, что после неудачного connect.
  ssl->socket = socket;
  ssl->socket_timeout = socketTimeoutMs;
  struct timeval wait;
  wait.tv_sec = socketTimeoutMs / 1000;
  wait.tv_usec = static_cast<long>(socketTimeoutMs % 1000) * 1000;
  int enable = 1;
  lwip_setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
  lwip_setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &wait, sizeof(wait));
  lwip_setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &enable, sizeof(enable));
  lwip_setsockopt(socket, SOL_SOCKET, SO_KEEPALIVE, &enable, sizeof(enable));

  // Дальше — порядок start_ssl_client для случая «набор корневых сертификатов».
  mbedtls_entropy_init(&ssl->entropy_ctx);
  int result = mbedtls_ctr_drbg_seed(
      &ssl->drbg_ctx, mbedtls_entropy_func, &ssl->entropy_ctx,
      reinterpret_cast<const unsigned char*>(kPersonalization),
      strlen(kPersonalization));
  if (result == 0) {
    result = mbedtls_ssl_config_defaults(&ssl->ssl_conf, MBEDTLS_SSL_IS_CLIENT,
                                         MBEDTLS_SSL_TRANSPORT_STREAM,
                                         MBEDTLS_SSL_PRESET_DEFAULT);
  }
  if (result == 0) {
    // Проверка сертификата обязательна: через прокси она — единственное, что
    // отличает настоящий GitHub от подставленного узла.
    mbedtls_ssl_conf_authmode(&ssl->ssl_conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    if (arduino_esp_crt_bundle_attach(&ssl->ssl_conf) != ESP_OK) {
      result = MBEDTLS_ERR_X509_FATAL_ERROR;
    }
  }
  if (result == 0) {
    result = mbedtls_ssl_set_hostname(&ssl->ssl_ctx, host);
  }
  if (result == 0) {
    mbedtls_ssl_conf_rng(&ssl->ssl_conf, mbedtls_ctr_drbg_random,
                         &ssl->drbg_ctx);
    result = mbedtls_ssl_setup(&ssl->ssl_ctx, &ssl->ssl_conf);
  }
  if (result == 0) {
    mbedtls_ssl_set_bio(&ssl->ssl_ctx, &ssl->socket, mbedtls_net_send,
                        mbedtls_net_recv, nullptr);
    const uint32_t started = millis();
    while ((result = mbedtls_ssl_handshake(&ssl->ssl_ctx)) != 0) {
      if (result != MBEDTLS_ERR_SSL_WANT_READ &&
          result != MBEDTLS_ERR_SSL_WANT_WRITE) {
        break;
      }
      if (static_cast<uint32_t>(millis() - started) > ssl->handshake_timeout) {
        result = -1;
        break;
      }
      vTaskDelay(2);
    }
  }
  if (result == 0 && mbedtls_ssl_get_verify_result(&ssl->ssl_ctx) != 0) {
    result = MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
  }
  if (result != 0) {
    stop();
    _lastError = result;
    return false;
  }
  _connected = true;
  return true;
}

}  // namespace zifi
