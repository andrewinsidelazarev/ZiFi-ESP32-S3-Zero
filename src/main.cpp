#include <Arduino.h>
#include <WiFi.h>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "zifi/config.hpp"
#include "zifi/config_store.hpp"
#include "zifi/diagnostic_log.hpp"
#include "zifi/ftp_server.hpp"
#include "zifi/net_client.hpp"
#include "zifi/ntp_client.hpp"
#include "zifi/weather_service.hpp"
#include "zifi/online_updater.hpp"
#include "zifi/ota_server.hpp"
#include "zifi/protocol.hpp"
#include "zifi/smb_server.hpp"
#include "zifi/uart_transport.hpp"
#include "zifi/vfs_bridge.hpp"
#include "zifi/wc_update_service.hpp"

// Arduino по умолчанию подтверждает новую OTA-прошивку ещё до setup(). Для
// настоящего rollback откладываем подтверждение до запуска UART, VFS и второго
// ядра. Сигнатура переопределяет weak-функцию Arduino core.
extern "C" bool verifyRollbackLater() {
  return true;
}

namespace zifi {
namespace {

constexpr uint32_t kWifiTimeoutMs = 10000;
// Сколько попытка подключения к той же сети может идти сама, прежде чем
// начинать её заново. Повторяет попытку Arduino (setAutoReconnect), поэтому
// команда Z80, пришедшая посреди подключения, обязана дождаться, а не
// оборвать: с медленной точкой доступа (дольше kWifiTimeoutMs) заставка
// погоды повторяла WIFI_INI через 10, 20, 30 секунд, и каждый повтор начинал
// всё сначала — погода не приходила никогда.
constexpr uint32_t kWifiAttemptMs = 30000;
// Обычному TCP хватало 6 КиБ, но цепочка processHttpGet -> WiFiClientSecure ->
// mbedTLS использует существенно больше стека во время проверки сертификата и
// рукопожатия. Переполнение этой задачи перезапускает ESP, а Z80 продолжает
// ждать уже потерянный ответ NET_HTTP_GET. Оставляем измеримый запас.
constexpr uint32_t kNetworkStackBytes = 16384;
constexpr UBaseType_t kNetworkPriority = 2;
constexpr BaseType_t kNetworkCore = 0;
constexpr uint32_t kWifiSignalIntervalMs = 2000;
// Сколько ждать после подачи питания, прежде чем включать радио Wi-Fi. После
// выключения и включения Evo esp_info.sna перестал видеть ESP, а кнопка RESET
// на самом модуле всё лечила. Отличие холодного старта от этой кнопки одно:
// питание ещё нарастает. Поэтому самый большой импульс тока у ESP32-S3 —
// включение радио — переносим на момент, когда 3,3 В основной платы уже
// установились. Для Z80 задержка незаметна: UART обслуживается с первых
// миллисекунд, а Wi-Fi нужен только после запуска плагина.
constexpr uint32_t kRadioSettleMs = 2500;
// Прошлый запуск кончился просадкой питания — ждём заметно дольше.
constexpr uint32_t kRadioSettleBrownoutMs = 8000;
// Сколько файловый сервер может молчать, прежде чем радио снова начнёт спать.
constexpr uint32_t kWifiAwakeIdleMs = 10UL * 60UL * 1000UL;
// Сколько сетевая задача ждёт конца сеанса обновления WC по команде STOP.
// Задача заканчивает текущий обмен с SD; его пределы — до трёх минут, но
// плагин дольше не ждёт: следующий запуск всё равно начнётся с перезапуска ESP.
constexpr uint32_t kWcuStopTimeoutMs = 20000;
// Событие обновлятора теряться не должно: это строки списка файлов.
constexpr uint32_t kWcuEventWaitMs = 5000;
constexpr size_t kWifiSignalBarWidth = 16;

uint8_t wifiSignalPercent(int32_t rssi) {
  if (rssi <= -90) {
    return 0;
  }
  if (rssi >= -50) {
    return 100;
  }
  return static_cast<uint8_t>((rssi + 90) * 100 / 40);
}

size_t formatWifiSignal(char* output, size_t capacity, bool connected,
                        int32_t rssi) {
  if (output == nullptr || capacity < 30) {
    return 0;
  }
  const uint8_t percent = connected ? wifiSignalPercent(rssi) : 0;
  const size_t filled =
      (static_cast<size_t>(percent) * kWifiSignalBarWidth + 50) / 100;
  size_t length = static_cast<size_t>(snprintf(output, capacity, "Wi-Fi ["));
  for (size_t index = 0; index < kWifiSignalBarWidth; ++index) {
    output[length++] = index < filled ? '#' : '.';
  }
  const int suffix = snprintf(output + length, capacity - length,
                              "] %3u%%", static_cast<unsigned>(percent));
  if (suffix < 0 || static_cast<size_t>(suffix) >= capacity - length) {
    output[0] = 0;
    return 0;
  }
  return length + static_cast<size_t>(suffix);
}

bool runningFirmwareIsPending() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
  return running != nullptr &&
         esp_ota_get_state_partition(running, &state) == ESP_OK &&
         state == ESP_OTA_IMG_PENDING_VERIFY;
}

bool confirmRunningFirmware() {
  return !runningFirmwareIsPending() ||
         esp_ota_mark_app_valid_cancel_rollback() == ESP_OK;
}

void rejectRunningFirmware() {
  if (runningFirmwareIsPending()) {
    // При наличии предыдущего исправного слота функция сама перезагрузит ESP.
    // Для первой factory-установки откат может быть невозможен — тогда она
    // просто вернёт ошибку, а UART останется доступен для диагностики.
    esp_ota_mark_app_invalid_rollback_and_reboot();
  }
}

void copyIp(uint8_t* output, const IPAddress& address) {
  for (uint8_t index = 0; index < 4; ++index) {
    output[index] = address[index];
  }
}

bool parseReleaseVersion(const char* text, unsigned& major, unsigned& minor,
                         unsigned& patch) {
  if (text == nullptr) {
    return false;
  }
  int consumed = 0;
  return sscanf(text, "s3-native-%u.%u.%u%n", &major, &minor, &patch,
                &consumed) == 3 && text[consumed] == 0;
}

uint8_t comparePublishedVersion(const char* installed,
                                const char* published) {
  if (installed != nullptr && published != nullptr &&
      strcmp(installed, published) == 0) {
    return kOnlineUpdateSame;
  }
  unsigned installedMajor = 0;
  unsigned installedMinor = 0;
  unsigned installedPatch = 0;
  unsigned publishedMajor = 0;
  unsigned publishedMinor = 0;
  unsigned publishedPatch = 0;
  if (!parseReleaseVersion(installed, installedMajor, installedMinor,
                           installedPatch) ||
      !parseReleaseVersion(published, publishedMajor, publishedMinor,
                           publishedPatch)) {
    return kOnlineUpdateDifferent;
  }
  if (publishedMajor != installedMajor) {
    return publishedMajor > installedMajor ? kOnlineUpdateNewer
                                            : kOnlineUpdateOlder;
  }
  if (publishedMinor != installedMinor) {
    return publishedMinor > installedMinor ? kOnlineUpdateNewer
                                            : kOnlineUpdateOlder;
  }
  if (publishedPatch != installedPatch) {
    return publishedPatch > installedPatch ? kOnlineUpdateNewer
                                            : kOnlineUpdateOlder;
  }
  return kOnlineUpdateDifferent;
}

// В очередях между ядрами передаётся только однобайтовый сигнал. Сами тела
// команд и ответов живут в PSRAM. Потоковые данные VFS передаются отдельно
// через два SPSC-кольца VfsBridge, поэтому управляющий слот не блокирует поток.
struct IntercoreExchange {
  uint8_t requestCommand;
  uint16_t requestLength;
  alignas(4) uint8_t request[kMaxPayload];
  uint8_t responseCommand;
  uint16_t responseLength;
  alignas(4) uint8_t response[kMaxPayload];
  char error[49];
};

// Сетевое ядро не пишет UART напрямую. Короткие индикаторные события серверов
// копируются в эту очередь и отправляются владельцем UART на ядре 1.
struct IntercoreEvent {
  uint8_t command;
  uint16_t length;
  uint8_t data[kMaxEventPayload];
};

static_assert(sizeof(IntercoreExchange) < 3 * 1024,
              "inter-core exchange unexpectedly grew");

class Application {
 public:
  Application();

  void begin();
  void pollUart();

 private:
  static void networkTaskEntry(void* context);
  static bool networkEventEntry(void* context, uint8_t command,
                                 const uint8_t* data, uint16_t length);
  static bool wcuEventEntry(void* context, uint8_t command,
                            const uint8_t* data, uint16_t length);
  static bool onlineUpdateProgressEntry(void* context, uint8_t stage,
                                        uint8_t percent);
  void networkTaskLoop();
  void updateWifiPowerSave(bool fileServerRunning, uint32_t now);
  void processNetworkRequest();
  void processWifiConnect();
  void processWifiIni();
  void processNtp();
  void processWeather();
  void processFtpStart();
  void processFtpStop();
  void processFtpRamStats();
  void processSmbStart();
  void processSmbStop();
  void processWcuStart();
  void processWcuApply();
  void processWcuStop();
  void processWcuSync();
  void processUpdateStart();
  void processUpdateStop();
  void processOnlineUpdateCheck();
  void processOnlineUpdate();
  void processNetOpen();
  void processNetSend();
  void processNetReceive();
  void processNetClose();
  void processHttpGet();
  void processNetProbe();
  void processIpConfig();
  void processNetProxyStatus();
  void updateProxyState();
  void onWifiConnected();

  void handle(const PacketView& packet);
  void handleSysInfo();
  void handleReset();
  void pollNetworkResponse();
  void pollNetworkEvent();
  bool submitNetwork(uint8_t command, const uint8_t* data, uint16_t length);
  bool enqueueNetworkEvent(uint8_t command, const uint8_t* data,
                           uint16_t length);
  void sendWifiFailure(uint8_t responseCommand);
  void sendNtpFailure();
  void sendNetworkFailure(uint8_t command);
  void clearError();
  void reportError(const char* format, ...);

  bool connectWifi(const char* ssid, const char* password);
  void prepareWifiResponse(uint8_t responseCommand, bool connected);
  void setNetworkError(const char* format, ...);
  static bool copyString(const uint8_t* data, size_t length, size_t offset,
                         char* output, size_t capacity, size_t& nextOffset,
                         bool requireTerminator);

  UartTransport transport_;
  IniConfig config_;
  ConfigStore configStore_;
  VfsBridge vfsBridge_;
  NetClient netClient_;
  OnlineUpdater onlineUpdater_;
  WeatherService weather_;
  FtpServer ftp_;
  SmbServer smb_;
  WcUpdateService wcu_;
  OtaServer ota_;
  IntercoreExchange* exchange_;
  QueueHandle_t requestQueue_;
  QueueHandle_t responseQueue_;
  QueueHandle_t eventQueue_;
  TaskHandle_t networkTask_;
  volatile bool networkReady_;
  bool requestPending_;
  bool exchangeInPsram_;
  bool configStoreReady_;
  bool restartAfterOnlineUpdate_;
  uint8_t lastStep_;
  char lastError_[49];
  char activeSsid_[33];
  char activePassword_[64];
  uint8_t proxyStatus_;
  char activeProxy_[64];
  // Последний обмен с файловым сервером: событие клиента FTP/SMB. Пишут SMB-
  // задача и сетевая задача, читает сетевая — обе на ядре 0.
  volatile uint32_t fileActivityMs_;
  bool fileServerWasRunning_;
  bool wifiAwake_;
  // Момент (мс от старта прошивки), раньше которого сетевая задача не включает
  // радио. Ноль означает «включать сразу»: питание уже установилось.
  uint32_t radioSettleUntilMs_;
  bool radioBrownout_;
  // Момент начала текущей попытки подключения; 0 — попытки не было. Единица
  // в младшем бите нужна, чтобы отличать её от нуля на первой миллисекунде.
  uint32_t wifiBeganMs_;
  // Для этого подключения уже сделаны разовые шаги: время по NTP и прокси.
  bool wifiConfigured_;
  // Прокси проверен в ходе текущей команды — второй раз не нужно.
  bool proxyUpdated_;
  uint8_t configCache_[ConfigStore::kMaxIniSize];
  uint8_t response_[kMaxPayload];
};

static_assert(sizeof(Application) <= 20 * 1024,
              "UART/core-1 static RAM budget exceeded");

Application::Application()
    : transport_(Serial),
      config_(),
      configStore_(),
      vfsBridge_(transport_),
      netClient_(),
      onlineUpdater_(netClient_),
      weather_(netClient_),
      ftp_(vfsBridge_, networkEventEntry, this),
      smb_(vfsBridge_, networkEventEntry, this),
      wcu_(vfsBridge_, wcuEventEntry, this),
      ota_(),
      exchange_(nullptr),
      requestQueue_(nullptr),
      responseQueue_(nullptr),
      eventQueue_(nullptr),
      networkTask_(nullptr),
      networkReady_(false),
      requestPending_(false),
      exchangeInPsram_(false),
      configStoreReady_(false),
      restartAfterOnlineUpdate_(false),
      lastStep_(0),
      lastError_{},
      activeSsid_{},
      activePassword_{},
      proxyStatus_(0),
      activeProxy_{},
      fileActivityMs_(0),
      fileServerWasRunning_(false),
      wifiAwake_(false),
      radioSettleUntilMs_(0),
      radioBrownout_(false),
      wifiBeganMs_(0),
      wifiConfigured_(false),
      proxyUpdated_(false),
      configCache_{},
      response_{} {}

void Application::clearError() {
  lastError_[0] = 0;
}

void Application::reportError(const char* format, ...) {
  va_list arguments;
  va_start(arguments, format);
  vsnprintf(lastError_, sizeof(lastError_), format, arguments);
  va_end(arguments);
  transport_.sendError(lastError_);
}

void Application::setNetworkError(const char* format, ...) {
  if (exchange_ == nullptr) {
    return;
  }
  va_list arguments;
  va_start(arguments, format);
  vsnprintf(exchange_->error, sizeof(exchange_->error), format, arguments);
  va_end(arguments);
}

bool Application::copyString(const uint8_t* data, size_t length, size_t offset,
                             char* output, size_t capacity,
                             size_t& nextOffset, bool requireTerminator) {
  if (data == nullptr || output == nullptr || capacity == 0 || offset > length) {
    return false;
  }
  size_t end = offset;
  while (end < length && data[end] != 0) {
    ++end;
  }
  if ((requireTerminator && end == length) || end - offset >= capacity) {
    return false;
  }
  memcpy(output, data + offset, end - offset);
  output[end - offset] = 0;
  nextOffset = end < length ? end + 1 : end;
  return true;
}

void Application::begin() {
  // Сначала забираем UART0 себе и запрещаем SDK-отладку на протокольной линии.
  transport_.begin();
  esp_log_level_set("*", ESP_LOG_NONE);
  clearError();
  bool startupHealthy = true;

  // Радио включится не сразу: см. networkTaskLoop(). Отсчёт ведётся от старта
  // прошивки, поэтому время, уже потраченное на инициализацию, идёт в зачёт.
  // Программный сброс (SYS_RESET из update.sna, перезапуск после OTA) ждать не
  // должен: питание к этому моменту давно установилось.
  const esp_reset_reason_t resetReason = esp_reset_reason();
  radioBrownout_ = resetReason == ESP_RST_BROWNOUT;
  if (radioBrownout_) {
    radioSettleUntilMs_ = kRadioSettleBrownoutMs;
  } else if (resetReason == ESP_RST_POWERON || resetReason == ESP_RST_UNKNOWN) {
    radioSettleUntilMs_ = kRadioSettleMs;
  }

  // WIFI_INI сохраняется целиком. После SYS_RESET сеть поднимается без участия
  // zifi.spg — это обязательное условие для update.sna.
  char configError[64] = {};
  configStoreReady_ = configStore_.begin(configError, sizeof(configError));
  if (!configStoreReady_) {
    snprintf(lastError_, sizeof(lastError_), "cfg:%s", configError);
    startupHealthy = false;
  } else {
    size_t configLength = 0;
    if (configStore_.load(configCache_, sizeof(configCache_), configLength,
                          configError, sizeof(configError))) {
      char parseError[64] = {};
      if (!config_.parse(configCache_, configLength,
                         parseError, sizeof(parseError))) {
        snprintf(lastError_, sizeof(lastError_), "cfg parse:%s", parseError);
        startupHealthy = false;
      }
    } else if (strcmp(configError, "no saved config") != 0) {
      snprintf(lastError_, sizeof(lastError_), "cfg:%s", configError);
      startupHealthy = false;
    }
  }
  // Монтирование LittleFS — самая долгая пауза без чтения UART. Ответить Z80
  // прошивка ещё не может, а непрочитанный поток за это время переполняет
  // приёмник; после переполнения драйвер сбрасывает аппаратную очередь, и
  // приёмник способен заткнуться насовсем.
  transport_.discardInput();

#if ZIFI_DIAGNOSTIC_LOG
  // Журнал монтирует тот же именованный LittleFS-раздел, поэтому запускаем
  // его только после окончания загрузки конфигурации. Запись BOOT переживает
  // последующий panic/watchdog reset и показывает его причину при чтении.
  if (diagnosticLogBegin()) {
    diagnosticLogEvent("BOOT firmware=%s reset_reason=%d",
                       ZIFI_BUILD_VERSION,
                       static_cast<int>(esp_reset_reason()));
  }
#endif

  if (psramFound()) {
    exchange_ = static_cast<IntercoreExchange*>(heap_caps_calloc(
        1, sizeof(IntercoreExchange), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    exchangeInPsram_ = exchange_ != nullptr;
  }
  if (exchange_ == nullptr) {
    exchange_ = static_cast<IntercoreExchange*>(heap_caps_calloc(
        1, sizeof(IntercoreExchange), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  }
  requestQueue_ = xQueueCreate(1, sizeof(uint8_t));
  responseQueue_ = xQueueCreate(1, sizeof(uint8_t));
  eventQueue_ = xQueueCreate(8, sizeof(IntercoreEvent));
  if (exchange_ == nullptr || requestQueue_ == nullptr ||
      responseQueue_ == nullptr || eventQueue_ == nullptr) {
    snprintf(lastError_, sizeof(lastError_), "intercore init");
    rejectRunningFirmware();
    return;
  }

  if (!vfsBridge_.begin(psramFound())) {
    snprintf(lastError_, sizeof(lastError_), "vfs bridge init");
    startupHealthy = false;
  }
  transport_.discardInput();

  if (xTaskCreatePinnedToCore(networkTaskEntry, "zifi-net",
                              kNetworkStackBytes, this, kNetworkPriority,
                              &networkTask_, kNetworkCore) != pdPASS) {
    snprintf(lastError_, sizeof(lastError_), "network task");
    rejectRunningFirmware();
    return;
  }
  const uint32_t started = millis();
  while (!networkReady_ && static_cast<uint32_t>(millis() - started) < 1000) {
    transport_.discardInput();
    delay(1);
  }
  if (!networkReady_) {
    snprintf(lastError_, sizeof(lastError_), "network core timeout");
    startupHealthy = false;
  }

  if (startupHealthy) {
    if (!confirmRunningFirmware()) {
      snprintf(lastError_, sizeof(lastError_), "ota confirm failed");
    }
  } else {
    rejectRunningFirmware();
  }
}

void Application::networkTaskEntry(void* context) {
  static_cast<Application*>(context)->networkTaskLoop();
}

bool Application::networkEventEntry(void* context, uint8_t command,
                                     const uint8_t* data, uint16_t length) {
  auto* self = static_cast<Application*>(context);
  // Клиент подключился, дал команду или идёт передача — это обмен. Шкала Wi-Fi
  // (kEventWifiSignal) обменом не считается: её шлёт сама прошивка.
  if (command >= kEventFtpClient && command <= kEventSmbProgress) {
    self->fileActivityMs_ = millis();
  }
  return self->enqueueNetworkEvent(command, data, length);
}

bool Application::wcuEventEntry(void* context, uint8_t command,
                                const uint8_t* data, uint16_t length) {
  auto* self = static_cast<Application*>(context);
  self->fileActivityMs_ = millis();
  if (self->eventQueue_ == nullptr || length > sizeof(IntercoreEvent::data) ||
      (length != 0 && data == nullptr)) {
    return false;
  }
  IntercoreEvent event{};
  event.command = command;
  event.length = length;
  if (length != 0) {
    memcpy(event.data, data, length);
  }
  // В отличие от индикации FTP/SMB, строки списка терять нельзя: ждём место.
  return xQueueSend(self->eventQueue_, &event,
                    pdMS_TO_TICKS(kWcuEventWaitMs)) == pdTRUE;
}

void Application::updateWifiPowerSave(bool fileServerRunning, uint32_t now) {
  if (fileServerRunning && !fileServerWasRunning_) {
    fileActivityMs_ = now;  // запуск сервера — тоже обмен
  }
  fileServerWasRunning_ = fileServerRunning;
  bool awake = false;
  if (fileServerRunning) {
    // Обмен — это и событие клиента, и любой файловый запрос к Z80: мост
    // запоминает время каждой заявки. Длинная передача FTP идёт без команд,
    // но окна чтения и записи уходят через мост постоянно.
    uint32_t last = fileActivityMs_;
    const uint32_t vfs = vfsBridge_.pendingSinceMs();
    if (static_cast<int32_t>(vfs - last) > 0) {
      last = vfs;
    }
    awake = static_cast<uint32_t>(now - last) < kWifiAwakeIdleMs;
  }
  if (awake == wifiAwake_) {
    return;
  }
  // Без энергосбережения радио слушает эфир постоянно: запрос не ждёт маяка
  // точки доступа, а на занятом эфире ESP не теряет кадры. Цена — больший ток,
  // поэтому только пока с сервером работают.
  WiFi.setSleep(!awake);
  wifiAwake_ = awake;
  diagnosticLogEvent("NET wifi-power-save=%u", awake ? 0U : 1U);
}

bool Application::onlineUpdateProgressEntry(void* context, uint8_t stage,
                                            uint8_t percent) {
  const uint8_t data[2] = {stage, percent};
  return static_cast<Application*>(context)->enqueueNetworkEvent(
      kEventOnlineUpdateProgress, data, sizeof(data));
}

bool Application::enqueueNetworkEvent(uint8_t command, const uint8_t* data,
                                      uint16_t length) {
  if (eventQueue_ == nullptr || length > sizeof(IntercoreEvent::data) ||
      (length != 0 && data == nullptr)) {
    return false;
  }
  IntercoreEvent event{};
  event.command = command;
  event.length = length;
  if (length != 0) {
    memcpy(event.data, data, length);
  }
  // События служат только для индикации. Переполненная очередь не должна
  // останавливать FTP-сокет или файловую операцию.
  return xQueueSend(eventQueue_, &event, 0) == pdTRUE;
}

void Application::networkTaskLoop() {
  // Всё прикладное состояние Wi-Fi принадлежит ядру 0. ARDUINO_EVENT_RUNNING_CORE
  // также закреплён за ядром 0 в platformio.ini. Ядро 1 общается с сетью только
  // через очереди, поэтому UART/VFS не блокируется на DNS, AP или UDP.
  //
  // Задача объявляет себя запущенной до включения радио: begin() ждёт этот
  // признак не дольше секунды и иначе счёл бы прошивку негодной, а для свежего
  // OTA-образа это откат на прежний слот.
  networkReady_ = true;
  while (millis() < radioSettleUntilMs_) {
    // Переходник подаёт 3,3 В основной платы прямо на пад 3V3 модуля, минуя
    // его LDO. Пока это питание после включения Evo не установилось, импульс
    // тока от включения радио сбрасывал модуль — ровно тогда, когда Z80
    // впервые ищет ESP.
    vTaskDelay(pdMS_TO_TICKS(25));
  }
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  if (radioBrownout_) {
    // Прошлый запуск кончился сбросом по просадке: 3,3 В основной платы на
    // пределе. Первую ассоциацию делаем на пониженной мощности — слабый
    // сигнал лучше, чем повторный сброс по кругу.
    WiFi.setTxPower(WIFI_POWER_13dBm);
  }
  WiFi.setAutoReconnect(true);
  if (config_.ssid()[0] != 0) {
    const char* password = config_.password();
    WiFi.begin(config_.ssid(), password);
    snprintf(activeSsid_, sizeof(activeSsid_), "%s", config_.ssid());
    snprintf(activePassword_, sizeof(activePassword_), "%s", password);
    // Попытка пошла. Команда WIFI_INI от Z80 должна её дождаться, а не начать
    // заново: см. connectWifi.
    wifiBeganMs_ = millis() | 1;
  }
  diagnosticLogEvent("NET task-start wifi_status=%d",
                     static_cast<int>(WiFi.status()));

  uint8_t token = 0;
  uint32_t lastDiagnosticFlushMs = 0;
  uint32_t lastWifiSignalMs = 0;
  bool wifiSignalActive = false;
  for (;;) {
    if (xQueueReceive(requestQueue_, &token, pdMS_TO_TICKS(2)) == pdTRUE) {
      processNetworkRequest();
      xQueueOverwrite(responseQueue_, &token);
    }
    // OTA, FTP и SMB запускаются взаимоисключающе. SMB-протокол исполняется в
    // своей задаче ядра 0, а здесь обслуживаются лёгкие NBNS/WS-Discovery.
    smb_.pollDiscovery();
    if (ota_.running()) {
      ota_.poll();
    } else if (!smb_.running()) {
      ftp_.poll();
    }
    // RSSI читается локально на сетевом ядре и уходит отдельным индикаторным
    // событием, пока работает FTP или SMB. Никаких SYS_INFO/FILEX-команд для
    // шкалы не создаётся.
    const bool fileServerRunning = smb_.running() || ftp_.running();
    const uint32_t signalNow = millis();
    if (fileServerRunning &&
        (!wifiSignalActive ||
         static_cast<uint32_t>(signalNow - lastWifiSignalMs) >=
             kWifiSignalIntervalMs)) {
      char signal[31] = {};
      const bool connected = WiFi.status() == WL_CONNECTED;
      const size_t length = formatWifiSignal(
          signal, sizeof(signal), connected, connected ? WiFi.RSSI() : -127);
      if (length != 0) {
        enqueueNetworkEvent(kEventWifiSignal,
                            reinterpret_cast<const uint8_t*>(signal),
                            static_cast<uint16_t>(length));
      }
      lastWifiSignalMs = signalNow;
      wifiSignalActive = true;
    } else if (!fileServerRunning) {
      wifiSignalActive = false;
    }
    updateWifiPowerSave(fileServerRunning || wcu_.running(), signalNow);
#if ZIFI_DIAGNOSTIC_LOG
    // LittleFS блокирует flash cache. Сохранять журнал можно только когда ни
    // один сетевой файловый сервер и UART/VFS не способны принять работу.
    const uint32_t now = millis();
    if (!smb_.running() && !ftp_.running() && !ota_.running() &&
        !vfsBridge_.requestPending() &&
        vfsBridge_.networkToVfsAvailable() == 0 &&
        vfsBridge_.vfsToNetworkAvailable() == 0 &&
        static_cast<uint32_t>(now - lastDiagnosticFlushMs) >= 1000) {
      diagnosticLogFlush();
      lastDiagnosticFlushMs = now;
    }
#endif
  }
}

bool Application::connectWifi(const char* ssid, const char* password) {
  if (ssid == nullptr || *ssid == 0) {
    return false;
  }
  const char* safePassword = password == nullptr ? "" : password;
  const bool sameNetwork = strcmp(activeSsid_, ssid) == 0 &&
                           strcmp(activePassword_, safePassword) == 0;
  const wl_status_t status = WiFi.status();
  if (status == WL_CONNECTED && sameNetwork) {
    onWifiConnected();
    return true;
  }

  // Главное правило: уже идущее подключение к той же сети не обрывать, а
  // дожидаться. Повторять его будет само Arduino (setAutoReconnect).
  // WL_STOPPED в ядре Arduino 2.x нет, поэтому остановленное радио видно
  // только как WL_NO_SHIELD.
  const bool restart =
      !sameNetwork ||                   // другая сеть или другой пароль
      status == WL_CONNECT_FAILED ||    // неверный пароль: Arduino не повторяет
      status == WL_NO_SHIELD ||         // радио не запущено
      wifiBeganMs_ == 0 ||              // попытки не было вовсе
      static_cast<uint32_t>(millis() - wifiBeganMs_) >= kWifiAttemptMs;
  if (restart) {
    WiFi.disconnect(false, false);
    delay(10);
    WiFi.begin(ssid, safePassword);
    // Сеть запоминается в начале попытки, а не после успеха: иначе следующая
    // команда сочтёт её другой и оборвёт то, что почти подключилось.
    snprintf(activeSsid_, sizeof(activeSsid_), "%s", ssid);
    snprintf(activePassword_, sizeof(activePassword_), "%s", safePassword);
    wifiBeganMs_ = millis() | 1;
    wifiConfigured_ = false;
  }
  const uint32_t started = millis();
  while (WiFi.status() != WL_CONNECTED &&
         static_cast<uint32_t>(millis() - started) < kWifiTimeoutMs) {
    vTaskDelay(pdMS_TO_TICKS(25));
  }
  if (WiFi.status() != WL_CONNECTED) {
    // Попытка не обрывается: она продолжается в фоне, и следующая команда
    // Z80 застанет её уже законченной.
    return false;
  }
  onWifiConnected();
  return true;
}

// Разовые шаги на одно подключение: время по NTP и состояние прокси.
// Подключение может завершиться уже после ответа Z80, поэтому их делает та
// команда, которая первой застала сеть поднятой.
void Application::onWifiConnected() {
  if (wifiConfigured_) {
    return;
  }
  wifiConfigured_ = true;
  configTime(config_.timezoneHours() * 3600, 0, "pool.ntp.org", "time.google.com");
  updateProxyState();
  proxyUpdated_ = true;
}

void Application::updateProxyState() {
  const char* host = config_.proxyHost();
  const uint16_t port = config_.proxyPort();
  // Режим «только через прокси» берётся из zifi.ini при любом исходе пробы
  // ниже: с недоступным прокси HTTPS обязан дать ошибку, а не уйти напрямую.
  NetClient::setProxyHttpsAlways(config_.proxyHttpsAlways());
  if (host == nullptr || *host == 0) {
    proxyStatus_ = 0;
    activeProxy_[0] = 0;
    netClient_.clearProxy();
    return;
  }
  snprintf(activeProxy_, sizeof(activeProxy_), "%s:%u", host, port);
  if (WiFi.status() == WL_CONNECTED) {
    uint16_t elapsedMs = 0;
    if (netClient_.probe(host, port, elapsedMs)) {
      proxyStatus_ = 1;
      netClient_.setProxy(host, port);
    } else {
      proxyStatus_ = 2;
      netClient_.clearProxy();
    }
  } else {
    proxyStatus_ = 0;
    netClient_.clearProxy();
  }
}

void Application::prepareWifiResponse(uint8_t responseCommand,
                                      bool connected) {
  exchange_->responseCommand = responseCommand;
  exchange_->responseLength = 5;
  memset(exchange_->response, 0, 5);
  if (!connected) {
    return;
  }
  exchange_->response[0] = 1;
  const IPAddress address = WiFi.localIP();
  for (uint8_t index = 0; index < 4; ++index) {
    exchange_->response[index + 1] = address[index];
  }
}

void Application::processWifiConnect() {
  char ssid[33];
  char password[64];
  size_t next = 0;
  size_t ignored = 0;
  if (ota_.running()) {
    setNetworkError("ota active");
    prepareWifiResponse(kRespWifiConnect, false);
    return;
  }
  if (!copyString(exchange_->request, exchange_->requestLength, 0,
                  ssid, sizeof(ssid), next, true) ||
      !copyString(exchange_->request, exchange_->requestLength, next,
                  password, sizeof(password), ignored, false)) {
    setNetworkError("wifi payload");
    prepareWifiResponse(kRespWifiConnect, false);
    return;
  }
  const bool connected = connectWifi(ssid, password);
  if (!connected) {
    setNetworkError("wifi timeout");
  }
  prepareWifiResponse(kRespWifiConnect, connected);
}

void Application::processWifiIni() {
  char error[64];
  if (ota_.running()) {
    setNetworkError("ota active");
    prepareWifiResponse(kRespWifiIni, false);
    return;
  }
  if (exchange_->requestLength == 0 ||
      exchange_->requestLength > ConfigStore::kMaxIniSize ||
      !config_.parse(exchange_->request, exchange_->requestLength,
                     error, sizeof(error))) {
    setNetworkError("ini:%s", error[0] == 0 ? "invalid" : error);
    prepareWifiResponse(kRespWifiIni, false);
    return;
  }
  const ConfigSaveResult saved = configStoreReady_
      ? configStore_.saveIfChanged(exchange_->request,
                                   exchange_->requestLength,
                                   error, sizeof(error))
      : ConfigSaveResult::kError;
  if (saved == ConfigSaveResult::kError) {
    setNetworkError("ini cache:%s",
                    configStoreReady_ ? error : "unavailable");
  }
  proxyUpdated_ = false;
  const bool connected = connectWifi(config_.ssid(), config_.password());
  if (!connected) {
    setNetworkError("wifi timeout");
  }
  if (!proxyUpdated_) {
    // Сеть была поднята раньше, connectWifi прокси не проверял, а новый ini
    // мог его сменить. В любом случае проверка идёт ровно один раз: каждая
    // стоит до трёх секунд, а Z80 ждёт ответа на WIFI_INI.
    updateProxyState();
  }
  prepareWifiResponse(kRespWifiIni, connected);
}

void Application::processNetProxyStatus() {
  exchange_->responseCommand = kRespNetProxyStatus;
  exchange_->response[0] = proxyStatus_;
  size_t len = 1;
  if (activeProxy_[0] != 0) {
    const size_t slen = strlen(activeProxy_);
    if (slen < sizeof(exchange_->response) - 2) {
      memcpy(exchange_->response + 1, activeProxy_, slen);
      len += slen;
    }
  }
  exchange_->response[len] = 0;
  exchange_->responseLength = static_cast<uint16_t>(len);
}

void Application::processNtp() {
  char result[15] = {};
  char error[64];
  bool ok = false;
  if (ota_.running()) {
    memset(result, '0', 14);
    snprintf(error, sizeof(error), "ota active");
  } else {
    ok = queryNtp(config_.timezoneHours(), result,
                  error, sizeof(error));
  }
  if (!ok) {
    setNetworkError("ntp:%s", error);
  }
  exchange_->responseCommand = kRespNetNtp;
  exchange_->responseLength = 14;
  memcpy(exchange_->response, result, 14);
}

// WEATHER_GET: запись погоды для заставки Wild Commander. Место берётся из
// сохранённого zifi.ini (country:, zip:). При ошибке ответ короткий
// [0][версия], а причина уходит докладом #EE перед ним.
void Application::processWeather() {
  char error[64] = {};
  exchange_->responseCommand = kRespWeatherGet;
  bool ok = false;
  if (ota_.running()) {
    snprintf(error, sizeof(error), "ota active");
  } else {
    ok = weather_.get(config_, exchange_->response, error, sizeof(error));
  }
  if (ok) {
    exchange_->responseLength = static_cast<uint16_t>(kWeatherRecordSize);
    return;
  }
  setNetworkError("weather:%s", error);
  exchange_->response[0] = 0;
  exchange_->response[1] = kWeatherRecordVersion;
  exchange_->responseLength = 2;
}

void Application::processFtpStart() {
  exchange_->responseCommand = kRespFtpStart;
  exchange_->responseLength = 3;
  memset(exchange_->response, 0, 3);
  if (ota_.running()) {
    setNetworkError("ftp:ota active");
    return;
  }
  netClient_.close();
  // Обновлятор WC — тоже пользователь VFS-моста: пока его задача жива,
  // FTP запускать нельзя.
  if (!wcu_.stop(kWcuStopTimeoutMs)) {
    setNetworkError("ftp:wc update stopping");
    return;
  }
  if (!smb_.stop()) {
    setNetworkError("ftp:smb stopping");
    return;
  }
  ftp_.stop();
  char error[64] = {};
  uint16_t port = 0;
  ftp_.setTimezoneHours(config_.timezoneHours());
  const bool started = ftp_.start(exchange_->request, exchange_->requestLength,
                                  port, error, sizeof(error));
  if (started) {
    exchange_->response[0] = 1;
    writeLe16(exchange_->response + 1, port);
  } else {
    setNetworkError("ftp:%s", error);
  }
}

void Application::processFtpStop() {
  ftp_.stop();
  exchange_->responseCommand = kRespFtpStop;
  exchange_->responseLength = 1;
  exchange_->response[0] = 1;
}

void Application::processFtpRamStats() {
  exchange_->responseCommand = kRespFtpRamStats;
  exchange_->responseLength = static_cast<uint16_t>(
      ftp_.makeRamStats(exchange_->response, sizeof(exchange_->response)));
}

void Application::processSmbStart() {
  // Ответ: [успех][порт LE16][NBNS 0/1]. Последний байт позволяет плагину
  // честно показать, удалось ли занять UDP/137 для заданного имени SMB.
  exchange_->responseCommand = kRespSmbStart;
  exchange_->responseLength = 4;
  memset(exchange_->response, 0, 4);
  if (ota_.running()) {
    setNetworkError("smb:ota active");
    return;
  }
  netClient_.close();
  ftp_.stop();
  if (!wcu_.stop(kWcuStopTimeoutMs)) {
    setNetworkError("smb:wc update stopping");
    return;
  }
  if (!smb_.stop()) {
    setNetworkError("smb:previous stopping");
    return;
  }
  char error[64] = {};
  uint16_t port = 0;
  bool netbios = false;
  smb_.setTimezoneHours(config_.timezoneHours());
  if (!smb_.start(exchange_->request, exchange_->requestLength, port, netbios,
                  error, sizeof(error))) {
    setNetworkError("smb:%s", error);
    return;
  }
  exchange_->response[0] = 1;
  writeLe16(exchange_->response + 1, port);
  exchange_->response[3] = netbios ? 1 : 0;
}

void Application::processSmbStop() {
  exchange_->responseCommand = kRespSmbStop;
  exchange_->responseLength = 1;
  exchange_->response[0] = smb_.stop() ? 1 : 0;
  if (exchange_->response[0] == 0) {
    setNetworkError("smb:stop timeout");
  }
}

void Application::processWcuStart() {
  exchange_->responseCommand = kRespWcuStart;
  exchange_->responseLength = 1;
  exchange_->response[0] = 0;
  if (ota_.running()) {
    setNetworkError("wcu:ota active");
    return;
  }
  netClient_.close();
  ftp_.stop();
  if (!smb_.stop() || !wcu_.stop(kWcuStopTimeoutMs)) {
    setNetworkError("wcu:previous stopping");
    return;
  }
  if (WiFi.status() != WL_CONNECTED) {
    setNetworkError("wcu:no wifi");
    return;
  }
  char error[64] = {};
  if (!wcu_.start(exchange_->request, exchange_->requestLength, error,
                  sizeof(error))) {
    setNetworkError("wcu:%s", error);
    return;
  }
  exchange_->response[0] = 1;
}

void Application::processWcuApply() {
  exchange_->responseCommand = kRespWcuApply;
  exchange_->responseLength = 1;
  exchange_->response[0] =
      wcu_.apply(exchange_->request, exchange_->requestLength) ? 1 : 0;
}

void Application::processWcuStop() {
  exchange_->responseCommand = kRespWcuStop;
  exchange_->responseLength = 1;
  exchange_->response[0] = wcu_.stop(kWcuStopTimeoutMs) ? 1 : 0;
}

void Application::processWcuSync() {
  exchange_->responseCommand = kRespWcuSync;
  exchange_->responseLength = 1;
  exchange_->response[0] = wcu_.sync() ? 1 : 0;
}

void Application::processUpdateStart() {
  exchange_->responseCommand = kRespUpdateStart;
  exchange_->responseLength = 7;
  memset(exchange_->response, 0, 7);

  bool connected = WiFi.status() == WL_CONNECTED;
  if (!connected && config_.ssid()[0] != 0) {
    connected = connectWifi(config_.ssid(), config_.password());
  }
  if (!connected) {
    setNetworkError("ota:no wifi config");
    return;
  }

  netClient_.close();
  ftp_.stop();
  if (!smb_.stop()) {
    setNetworkError("ota:smb stopping");
    return;
  }
#if ZIFI_DIAGNOSTIC_LOG
  // Здесь SMB/FTP уже остановлены, поэтому можно сохранить весь журнал
  // завершившегося прогона до того, как OTA начнёт писать другой flash-раздел.
  diagnosticLogFlush();
#endif
  char error[64] = {};
  const bool started = ota_.running() ||
      ota_.start(OtaServer::kDefaultPort, error, sizeof(error));
  if (!started) {
    setNetworkError("ota:%s", error);
    return;
  }
  exchange_->response[0] = 1;
  copyIp(exchange_->response + 1, WiFi.localIP());
  writeLe16(exchange_->response + 5, ota_.port());
}

void Application::processUpdateStop() {
  ota_.stop();
  exchange_->responseCommand = kRespUpdateStop;
  exchange_->responseLength = 1;
  exchange_->response[0] = 1;
}

void Application::processOnlineUpdateCheck() {
  exchange_->responseCommand = kRespOnlineUpdateCheck;
  exchange_->responseLength = 1;
  exchange_->response[0] = 0;

  bool connected = WiFi.status() == WL_CONNECTED;
  if (!connected && config_.ssid()[0] != 0) {
    connected = connectWifi(config_.ssid(), config_.password());
  }
  if (!connected) {
    setNetworkError("update-check:no wifi");
    return;
  }
  if (ota_.running()) {
    setNetworkError("update-check:ota listener active");
    return;
  }

  netClient_.close();
  OnlineUpdateManifest manifest{};
  char error[64] = {};
  if (!onlineUpdater_.check(exchange_->request, sizeof(exchange_->request),
                            manifest, onlineUpdateProgressEntry, this, error,
                            sizeof(error))) {
    setNetworkError("update-check:%s", error);
    return;
  }
  const size_t versionLength = strlen(manifest.version);
  exchange_->response[0] = 1;
  exchange_->response[1] =
      comparePublishedVersion(ZIFI_BUILD_VERSION, manifest.version);
  memcpy(exchange_->response + 2, manifest.version, versionLength);
  exchange_->responseLength = static_cast<uint16_t>(2 + versionLength);
}

void Application::processOnlineUpdate() {
  exchange_->responseCommand = kRespOnlineUpdate;
  exchange_->responseLength = 1;
  exchange_->response[0] = 0;
  restartAfterOnlineUpdate_ = false;

  bool connected = WiFi.status() == WL_CONNECTED;
  if (!connected && config_.ssid()[0] != 0) {
    connected = connectWifi(config_.ssid(), config_.password());
  }
  if (!connected) {
    setNetworkError("update:no wifi");
    return;
  }
  if (ota_.running()) {
    setNetworkError("update:ota listener active");
    return;
  }

  netClient_.close();
  ftp_.stop();
  if (!smb_.stop()) {
    setNetworkError("update:smb stopping");
    return;
  }
#if ZIFI_DIAGNOSTIC_LOG
  diagnosticLogFlush();
#endif

  char error[64] = {};
  uint8_t digest[32] = {};
  if (!onlineUpdater_.install(
          exchange_->request, sizeof(exchange_->request), digest,
          onlineUpdateProgressEntry, this, error, sizeof(error))) {
    setNetworkError("update:%s", error);
    return;
  }
  exchange_->response[0] = 1;
  memcpy(exchange_->response + 1, digest, sizeof(digest));
  exchange_->responseLength = 1 + sizeof(digest);
  restartAfterOnlineUpdate_ = true;
}

void Application::processNetOpen() {
  char host[254];
  size_t next = 0;
  exchange_->responseCommand = kRespNetOpen;
  exchange_->responseLength = 1;
  exchange_->response[0] = 0;
  if (ota_.running()) {
    setNetworkError("open:ota active");
    return;
  }
  if (!copyString(exchange_->request, exchange_->requestLength, 0,
                  host, sizeof(host), next, false) || host[0] == 0) {
    setNetworkError("open:no host");
    return;
  }
  uint16_t port = 80;
  if (next + 2 <= exchange_->requestLength) {
    port = readLe16(exchange_->request + next);
  }
  ftp_.stop();
  char error[64] = {};
  bool opened = false;
  if (WiFi.status() != WL_CONNECTED) {
    snprintf(error, sizeof(error), "no wifi");
  } else {
    opened = netClient_.open(host, port, error, sizeof(error));
  }
  exchange_->response[0] = opened ? 1 : 0;
  if (!opened) {
    setNetworkError("open:%s", error);
  }
}

void Application::processNetSend() {
  char error[64] = {};
  const bool sent = netClient_.sendAll(exchange_->request,
                                       exchange_->requestLength,
                                       error, sizeof(error));
  exchange_->responseCommand = kRespNetSend;
  exchange_->responseLength = 1;
  exchange_->response[0] = sent ? 1 : 0;
  if (!sent) {
    setNetworkError("send:%s", error);
  }
}

void Application::processNetReceive() {
  size_t limit = kMaxPayload - 1;
  if (exchange_->requestLength >= 2) {
    limit = readLe16(exchange_->request);
    if (limit < 1) {
      limit = 1;
    }
    if (limit > kMaxPayload - 1) {
      limit = kMaxPayload - 1;
    }
  }
  size_t received = 0;
  bool eof = false;
  char error[64] = {};
  exchange_->responseCommand = kRespNetRecv;
  if (!netClient_.receive(exchange_->response + 1, limit, received, eof,
                          error, sizeof(error))) {
    setNetworkError("recv:%s", error);
    exchange_->response[0] = 1;
    exchange_->responseLength = 1;
    return;
  }
  exchange_->response[0] = eof ? 1 : 0;
  exchange_->responseLength = static_cast<uint16_t>(received + 1);
}

void Application::processNetClose() {
  netClient_.close();
  exchange_->responseCommand = kRespNetClose;
  exchange_->responseLength = 1;
  exchange_->response[0] = 1;
}

void Application::processHttpGet() {
  char host[254];
  char path[384];
  size_t next = 0;
  size_t afterPath = 0;
  bool valid = copyString(exchange_->request, exchange_->requestLength, 0,
                          host, sizeof(host), next, true) &&
               host[0] != 0 && next + 2 <= exchange_->requestLength;
  uint16_t port = 80;
  if (valid) {
    port = readLe16(exchange_->request + next);
    next += 2;
    valid = copyString(exchange_->request, exchange_->requestLength, next,
                       path, sizeof(path), afterPath, false);
  }
  exchange_->responseCommand = kRespNetHttpGet;
  exchange_->responseLength = 7;
  memset(exchange_->response, 0, 7);
  if (ota_.running()) {
    setNetworkError("get:ota active");
    return;
  }
  if (!valid) {
    setNetworkError("get:bad payload");
    return;
  }
  if (path[0] == 0) {
    snprintf(path, sizeof(path), "/");
  }
  ftp_.stop();
  uint16_t statusCode = 0;
  uint32_t contentLength = 0;
  char error[64] = {};
  bool ok = false;
  if (WiFi.status() != WL_CONNECTED) {
    snprintf(error, sizeof(error), "no wifi");
  } else {
    ok = netClient_.httpGet(host, port, path, statusCode, contentLength,
                            error, sizeof(error));
  }
  if (ok) {
    exchange_->response[0] = 1;
    writeLe16(exchange_->response + 1, statusCode);
    writeLe32(exchange_->response + 3, contentLength);
  } else {
    setNetworkError("get:%s", error);
  }
}

void Application::processNetProbe() {
  char host[254];
  size_t next = 0;
  exchange_->responseCommand = kRespNetPing;
  exchange_->responseLength = 3;
  memset(exchange_->response, 0, 3);
  if (ota_.running()) {
    setNetworkError("ping:ota active");
    return;
  }
  if (!copyString(exchange_->request, exchange_->requestLength, 0,
                  host, sizeof(host), next, false) || host[0] == 0) {
    setNetworkError("ping:no host");
    return;
  }
  ftp_.stop();
  uint16_t elapsed = 0;
  const bool connected = WiFi.status() == WL_CONNECTED &&
                         netClient_.probe(host, 80, elapsed);
  exchange_->response[0] = connected ? 1 : 0;
  writeLe16(exchange_->response + 1, connected ? elapsed : 0);
  // Таймаут сетевой пробы — нормальный отрицательный результат, а не ошибка.
}

void Application::processIpConfig() {
  exchange_->responseCommand = kRespNetIpConfig;
  exchange_->responseLength = 16;
  memset(exchange_->response, 0, 16);
  if (WiFi.status() == WL_CONNECTED) {
    copyIp(exchange_->response, WiFi.localIP());
    copyIp(exchange_->response + 4, WiFi.subnetMask());
    copyIp(exchange_->response + 8, WiFi.gatewayIP());
    copyIp(exchange_->response + 12, WiFi.dnsIP(0));
  }
}

void Application::processNetworkRequest() {
  exchange_->responseCommand = kError;
  exchange_->responseLength = 0;
  exchange_->error[0] = 0;
  switch (exchange_->requestCommand) {
    case kWifiConnect:
      processWifiConnect();
      break;
    case kWifiIni:
      processWifiIni();
      break;
    case kNetNtp:
      processNtp();
      break;
    case kWeatherGet:
      processWeather();
      break;
    case kFtpStart:
      processFtpStart();
      break;
    case kFtpStop:
      processFtpStop();
      break;
    case kFtpRamStats:
      processFtpRamStats();
      break;
    case kSmbStart:
      processSmbStart();
      break;
    case kSmbStop:
      processSmbStop();
      break;
    case kWcuStart:
      processWcuStart();
      break;
    case kWcuApply:
      processWcuApply();
      break;
    case kWcuStop:
      processWcuStop();
      break;
    case kWcuSync:
      processWcuSync();
      break;
    case kUpdateStart:
      processUpdateStart();
      break;
    case kUpdateStop:
      processUpdateStop();
      break;
    case kOnlineUpdateCheck:
      processOnlineUpdateCheck();
      break;
    case kOnlineUpdate:
      processOnlineUpdate();
      break;
    case kNetOpen:
      processNetOpen();
      break;
    case kNetSend:
      processNetSend();
      break;
    case kNetRecv:
      processNetReceive();
      break;
    case kNetClose:
      processNetClose();
      break;
    case kNetHttpGet:
      processHttpGet();
      break;
    case kNetPing:
      processNetProbe();
      break;
    case kNetIpConfig:
      processIpConfig();
      break;
    case kNetProxyStatus:
      processNetProxyStatus();
      break;
    default:
      setNetworkError("network command:%02X", exchange_->requestCommand);
      break;
  }
}

bool Application::submitNetwork(uint8_t command, const uint8_t* data,
                                uint16_t length) {
  if (!networkReady_ || exchange_ == nullptr || requestPending_ ||
      length > sizeof(exchange_->request) ||
      (length != 0 && data == nullptr)) {
    return false;
  }
  exchange_->requestCommand = command;
  exchange_->requestLength = length;
  if (length != 0) {
    memcpy(exchange_->request, data, length);
  }
  const uint8_t token = 1;
  if (xQueueSend(requestQueue_, &token, 0) != pdTRUE) {
    return false;
  }
  requestPending_ = true;
  return true;
}

void Application::sendWifiFailure(uint8_t responseCommand) {
  const uint8_t failed[5] = {};
  transport_.send(responseCommand, failed, sizeof(failed));
}

void Application::sendNtpFailure() {
  const uint8_t failed[14] = {};
  transport_.send(kRespNetNtp, failed, sizeof(failed));
}

void Application::sendNetworkFailure(uint8_t command) {
  uint8_t failed[16] = {};
  switch (command) {
    case kFtpStart:
      transport_.send(kRespFtpStart, failed, 3);
      break;
    case kFtpStop:
      transport_.send(kRespFtpStop, failed, 1);
      break;
    case kFtpRamStats:
      transport_.send(kRespFtpRamStats);
      break;
    case kSmbStart:
      transport_.send(kRespSmbStart, failed, 4);
      break;
    case kSmbStop:
      transport_.send(kRespSmbStop, failed, 1);
      break;
    case kWcuStart:
      transport_.send(kRespWcuStart, failed, 1);
      break;
    case kWcuApply:
      transport_.send(kRespWcuApply, failed, 1);
      break;
    case kWcuStop:
      transport_.send(kRespWcuStop, failed, 1);
      break;
    case kWcuSync:
      transport_.send(kRespWcuSync, failed, 1);
      break;
    case kUpdateStart:
      transport_.send(kRespUpdateStart, failed, 7);
      break;
    case kUpdateStop:
      transport_.send(kRespUpdateStop, failed, 1);
      break;
    case kOnlineUpdateCheck:
      transport_.send(kRespOnlineUpdateCheck, failed, 1);
      break;
    case kOnlineUpdate:
      transport_.send(kRespOnlineUpdate, failed, 1);
      break;
    case kNetOpen:
      transport_.send(kRespNetOpen, failed, 1);
      break;
    case kNetSend:
      transport_.send(kRespNetSend, failed, 1);
      break;
    case kNetRecv:
      failed[0] = 1;
      transport_.send(kRespNetRecv, failed, 1);
      break;
    case kNetClose:
      transport_.send(kRespNetClose, failed, 1);
      break;
    case kNetHttpGet:
      transport_.send(kRespNetHttpGet, failed, 7);
      break;
    case kNetPing:
      transport_.send(kRespNetPing, failed, 3);
      break;
    case kNetIpConfig:
      transport_.send(kRespNetIpConfig, failed, 16);
      break;
    case kNetProxyStatus:
      transport_.send(kRespNetProxyStatus, failed, 1);
      break;
    case kWeatherGet:
      failed[1] = kWeatherRecordVersion;
      transport_.send(kRespWeatherGet, failed, 2);
      break;
    case kNetNtp:
      sendNtpFailure();
      break;
  }
}

void Application::pollNetworkResponse() {
  if (!requestPending_) {
    return;
  }
  uint8_t token = 0;
  if (xQueueReceive(responseQueue_, &token, 0) != pdTRUE) {
    return;
  }
  requestPending_ = false;
  if (exchange_->error[0] != 0) {
    reportError("%s", exchange_->error);
  } else {
    clearError();
  }
  transport_.send(exchange_->responseCommand, exchange_->response,
                  exchange_->responseLength);
  if (restartAfterOnlineUpdate_ &&
      exchange_->responseCommand == kRespOnlineUpdate &&
      exchange_->responseLength != 0 && exchange_->response[0] != 0) {
    restartAfterOnlineUpdate_ = false;
    // Сначала физически отправляем Z80 финальный SHA-verified ответ. Только
    // после этого можно перезапускаться в уже выбранный OTA-раздел.
    transport_.flush();
    delay(250);
    ESP.restart();
  }
}

void Application::pollNetworkEvent() {
  if (eventQueue_ == nullptr) {
    return;
  }
  IntercoreEvent event{};
  if (xQueueReceive(eventQueue_, &event, 0) == pdTRUE) {
    transport_.send(event.command, event.data, event.length);
  }
}

void Application::handleSysInfo() {
  transport_.sendAck();
  const char* proxyStr = proxyStatus_ == 1 ? activeProxy_
                       : (proxyStatus_ == 2 ? "UNREACHABLE" : "OFF");
  const int length = snprintf(
      reinterpret_cast<char*>(response_), sizeof(response_),
      "RAM:%uB PSRAM:%u/%uB Flash:%uB Sketch:%uB RST:%u "
      "UARTRX:%u/%u/%u CORE:UART+VFS1/NET+EVT0 NETSTK:%uB CTRL:%s "
      "VFSBUF:%s:%u+%u PROXY:%s FW:%s",
      ESP.getFreeHeap(), ESP.getFreePsram(), ESP.getPsramSize(),
      ESP.getFlashChipSize(), ESP.getSketchSize(),
      static_cast<unsigned>(esp_reset_reason()),
      static_cast<unsigned>(transport_.parser().resyncCount()),
      static_cast<unsigned>(transport_.parser().badChecksumCount()),
      static_cast<unsigned>(transport_.stallRecoveries()),
      static_cast<unsigned>(networkTask_ != nullptr
                                ? uxTaskGetStackHighWaterMark(networkTask_)
                                : 0),
      exchangeInPsram_ ? "PSRAM" : "RAM",
      vfsBridge_.buffersInPsram() ? "PSRAM" : "RAM",
      static_cast<unsigned>(vfsBridge_.ringCapacity()),
      static_cast<unsigned>(vfsBridge_.ringCapacity()),
      proxyStr, ZIFI_BUILD_VERSION);
  if (length <= 0) {
    reportError("sysinfo format");
    transport_.send(kRespSysInfo);
    return;
  }
  const size_t used = static_cast<size_t>(length) < sizeof(response_)
                          ? static_cast<size_t>(length)
                          : sizeof(response_) - 1;
  transport_.send(kRespSysInfo, response_, static_cast<uint16_t>(used));
  // Native-плагины считают этап 8 признаком успешно полученного SYS_INFO.
  lastStep_ = 8;
  clearError();
}

void Application::handleReset() {
  transport_.sendAck();
  transport_.flush();
  delay(100);
  ESP.restart();
}

void Application::handle(const PacketView& packet) {
  if (packet.command != kGetStep) {
    lastStep_ = packet.command;
  }
  switch (packet.command) {
    case kEcho:
      transport_.send(kEcho, packet.data, packet.length);
      clearError();
      break;
    case kPing:
      transport_.send(kReady);
      break;
    case kGetStep: {
      response_[0] = lastStep_;
      const size_t errorLength = strlen(lastError_);
      memcpy(response_ + 1, lastError_, errorLength);
      transport_.send(kRespGetStep, response_,
                      static_cast<uint16_t>(errorLength + 1));
      break;
    }
    case kSysInfo:
      handleSysInfo();
      break;
    case kWifiConnect:
      transport_.sendAck();
      if (!submitNetwork(packet.command, packet.data, packet.length)) {
        reportError("network busy");
        sendWifiFailure(kRespWifiConnect);
      }
      break;
    case kWifiIni:
      transport_.sendAck();
      if (!submitNetwork(packet.command, packet.data, packet.length)) {
        reportError("network busy");
        sendWifiFailure(kRespWifiIni);
      }
      break;
    case kNetNtp:
      transport_.sendAck();
      if (!submitNetwork(packet.command, nullptr, 0)) {
        reportError("network busy");
        sendNtpFailure();
      }
      break;
    case kFtpStart:
    case kFtpStop:
    case kFtpRamStats:
    case kSmbStart:
    case kSmbStop:
    case kWcuStart:
    case kWcuApply:
    case kWcuStop:
    case kWcuSync:
    case kUpdateStart:
    case kUpdateStop:
    case kOnlineUpdateCheck:
    case kOnlineUpdate:
    case kNetOpen:
    case kNetSend:
    case kNetClose:
    case kNetHttpGet:
    case kNetPing:
    case kNetIpConfig:
    case kNetProxyStatus:
    case kWeatherGet:
      transport_.sendAck();
      if (!submitNetwork(packet.command, packet.data, packet.length)) {
        reportError("network busy");
        sendNetworkFailure(packet.command);
      }
      break;
    case kNetRecv:
      // NET_RECV по историческому контракту отвечает сразу, без ACK.
      if (!submitNetwork(packet.command, packet.data, packet.length)) {
        reportError("network busy");
        sendNetworkFailure(packet.command);
      }
      break;
    case kSysReset:
      handleReset();
      break;
    default:
      reportError("unsupported:%02X", packet.command);
      break;
  }
}

void Application::pollUart() {
  // Сначала обслуживаем запрос ядра 0 к файловой системе. Внутри VfsClient
  // UART остаётся под единственным владельцем ядра 1 до получения ответа Z80.
  vfsBridge_.pollCore1();
  pollNetworkResponse();
  pollNetworkEvent();
  PacketView packet;
  if (transport_.poll(packet)) {
    handle(packet);
  } else {
    // Проверка идёт только на холостом ходу. Если приёмник UART0 заткнулся,
    // прошивка переоткроет его сама — без кнопки RESET на модуле.
    transport_.checkStall(millis());
    // Та же пауза до 1 мс, что прежний delay(1), но заявка моста будит сразу.
    vfsBridge_.waitForRequest(1);
  }
}

Application application;

}  // namespace
}  // namespace zifi

void setup() {
  zifi::application.begin();
}

void loop() {
  // Arduino loopTask у ESP32-S3 закреплён за ядром 1. Только этот путь владеет
  // UART0; сетевая задача создана отдельно на ядре 0.
  zifi::application.pollUart();
}
