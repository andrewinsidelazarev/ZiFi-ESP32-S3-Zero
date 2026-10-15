#pragma once

#include <Arduino.h>

#include "zifi/protocol.hpp"

namespace zifi {

// Единственный владелец UART0 на ядре 1. Любая текстовая печать запрещена: Z80
// воспримет её как часть двоичного потока и потеряет синхронизацию.
class UartTransport {
 public:
  static constexpr int8_t kRxPin = 44;
  static constexpr int8_t kTxPin = 43;
  static constexpr uint32_t kBaudRate = 115200;

  using IdleHook = void (*)(void* context);
  using UnexpectedHandler = void (*)(void* context, const PacketView& packet);

  explicit UartTransport(HardwareSerial& serial);

  void begin();
  bool poll(PacketView& packet);
  // Приёмник UART0 умеет «затыкаться». При переполнении драйвер сбрасывает
  // аппаратную очередь, и если в этот момент пришёл очередной байт, указатели
  // FIFO расходятся: байты накапливаются в железе, но наверх не выдаются. На
  // Evo это выглядело как «esp_info.sna не видит ESP» и лечилось только
  // кнопкой RESET на модуле. Второй вид затыка — поток идёт, но сдвинут, и ни
  // один кадр не собирается. Обе проверки идут на холостом ходу, а лечение
  // одно: полностью переоткрыть UART0.
  bool checkStall(uint32_t nowMs);
  // Выбросить всё принятое, не разбирая кадры. Нужно на старте: пока идут
  // монтирование LittleFS и резервирование памяти, UART никто не читает.
  size_t discardInput();
  // Сколько раз приёмник пришлось переоткрыть. Уходит в SYS_INFO.
  uint32_t stallRecoveries() const { return stallRecoveries_; }
  bool send(uint8_t command, const uint8_t* data = nullptr, uint16_t length = 0);
  bool sendAck() { return send(kAck); }
  bool sendError(const char* text);
  void flush();

  // Ждёт ответ Z80 на VFS-команду. Необязательная фоновая функция оставлена
  // для служебных вызовов; в двухъядерном STOR сеть работает независимо.
  bool waitFor(uint8_t wanted, uint32_t timeoutMs, PacketView& packet,
               IdleHook idleHook = nullptr, void* idleContext = nullptr,
               UnexpectedHandler unexpected = nullptr,
               void* unexpectedContext = nullptr);

  const FrameParser& parser() const { return parser_; }

 private:
  static constexpr size_t kRxChunkSize = 256;
  static constexpr size_t kTxChunkSize = kMaxPayload;
  // 4 КиБ — это 355 мс потока на 115200, то есть больше самой долгой паузы
  // между чтениями UART во время инициализации прошивки.
  static constexpr size_t kRxBufferSize = 4096;
  static constexpr uint32_t kStallCheckMs = 250;
  // Шесть проверок подряд — около 1,5 с. В норме драйвер забирает байт из
  // аппаратной очереди через ~1 мс (тайм-аут приёмника), поэтому столько
  // времени байты могут лежать в ней только при расхождении указателей.
  static constexpr uint8_t kStallStrikes = 6;
  // Столько ошибок разбора без единого собранного кадра считаем сдвинутым
  // потоком. Одиночный обрыв кадра при сбросе Evo даёт одну ошибку.
  static constexpr uint32_t kGarbageLimit = 64;

  static bool writerThunk(void* context, const uint8_t* data, size_t length);
  bool writeAll(const uint8_t* data, size_t length);
  void configure();
  uint32_t parserErrors() const;

  HardwareSerial& serial_;
  FrameParser parser_;
  // HardwareSerial умеет читать сразу массив. Непрочитанный хвост сохраняется
  // между poll(), поэтому два кадра из одного UART-блока не смешиваются и не
  // теряются после возврата первого PacketView.
  uint8_t rxChunk_[kRxChunkSize];
  size_t rxChunkOffset_;
  size_t rxChunkLength_;
  uint32_t stallCheckedAtMs_;
  uint32_t stallRecoveries_;
  // Счётчик ошибок разбора на момент последнего успешного кадра: от него
  // считается, сколько мусора пришло без единого кадра.
  uint32_t errorsAtLastFrame_;
  uint8_t stallStrikes_;
};

}  // namespace zifi
