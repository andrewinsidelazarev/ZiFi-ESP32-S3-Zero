#include "zifi/uart_transport.hpp"

#include <soc/uart_reg.h>
#include <string.h>

namespace zifi {
namespace {

// Сколько байтов лежит в аппаратной очереди приёма UART0. Драйвер забирает их
// по прерыванию, поэтому в рабочем состоянии счётчик почти всегда нулевой.
uint32_t hardwareRxFifoCount() {
  return (READ_PERI_REG(UART_STATUS_REG(0)) >> UART_RXFIFO_CNT_S) &
         UART_RXFIFO_CNT_V;
}

}  // namespace

UartTransport::UartTransport(HardwareSerial& serial)
    : serial_(serial),
      parser_(),
      rxChunk_{},
      rxChunkOffset_(0),
      rxChunkLength_(0),
      stallCheckedAtMs_(0),
      stallRecoveries_(0),
      errorsAtLastFrame_(0),
      stallStrikes_(0) {}

void UartTransport::begin() {
  configure();
}

void UartTransport::configure() {
  // RX-буфер больше максимального кадра: даже если Wi-Fi на короткое время
  // занял CPU, полный пакет Z80 не должен потеряться посередине.
  serial_.setRxBufferSize(kRxBufferSize);
  // Пины заданы явно: у ESP32-S3 псевдоним Serial может обозначать USB CDC,
  // тогда как переходник физически подключён к UART0 GPIO44/GPIO43.
  serial_.begin(kBaudRate, SERIAL_8N1, kRxPin, kTxPin, false);
  // Флаг ставится после begin(), когда драйвер UART уже создан.
  serial_.setDebugOutput(false);
  rxChunkOffset_ = 0;
  rxChunkLength_ = 0;
  stallStrikes_ = 0;
  errorsAtLastFrame_ = parserErrors();
}

uint32_t UartTransport::parserErrors() const {
  return parser_.resyncCount() + parser_.badChecksumCount();
}

bool UartTransport::checkStall(uint32_t nowMs) {
  if (static_cast<uint32_t>(nowMs - stallCheckedAtMs_) < kStallCheckMs) {
    return false;
  }
  stallCheckedAtMs_ = nowMs;
  // Байты, которые драйвер не отдаёт наверх, — первый признак затыка. Если
  // наверху данные есть, их разберёт обычный poll().
  const bool stuckFifo = serial_.available() <= 0 && hardwareRxFifoCount() != 0;
  if (stuckFifo) {
    ++stallStrikes_;
  } else {
    stallStrikes_ = 0;
  }
  // Второй признак: поток идёт, но сдвинут, и ни один кадр не собирается.
  const bool garbageOnly =
      static_cast<uint32_t>(parserErrors() - errorsAtLastFrame_) >=
      kGarbageLimit;
  if (stallStrikes_ < kStallStrikes && !garbageOnly) {
    return false;
  }
  ++stallRecoveries_;
  // end() удаляет драйвер UART и отцепляет выводы, configure() создаёт их
  // заново. Только полный перезапуск периферии сводит указатели FIFO обратно;
  // раньше это делала лишь кнопка RESET на модуле.
  serial_.end();
  configure();
  parser_.reset();
  return true;
}

size_t UartTransport::discardInput() {
  size_t dropped = 0;
  // Предел проходов нужен на случай непрерывного мусора: вызывающая сторона
  // продолжает инициализацию, а не стоит в этом цикле.
  for (uint8_t pass = 0; pass < 16; ++pass) {
    const int available = serial_.available();
    if (available <= 0) {
      break;
    }
    const size_t wanted = static_cast<size_t>(available) < sizeof(rxChunk_)
                              ? static_cast<size_t>(available)
                              : sizeof(rxChunk_);
    dropped += serial_.read(rxChunk_, wanted);
  }
  rxChunkOffset_ = 0;
  rxChunkLength_ = 0;
  parser_.reset();
  errorsAtLastFrame_ = parserErrors();
  return dropped;
}

bool UartTransport::poll(PacketView& packet) {
  for (;;) {
    if (rxChunkOffset_ == rxChunkLength_) {
      rxChunkOffset_ = 0;
      rxChunkLength_ = 0;

      const int available = serial_.available();
      if (available <= 0) {
        parser_.checkTimeout(millis());
        return false;
      }
      const size_t wanted =
          static_cast<size_t>(available) < sizeof(rxChunk_)
              ? static_cast<size_t>(available)
              : sizeof(rxChunk_);
      rxChunkLength_ = serial_.read(rxChunk_, wanted);
      if (rxChunkLength_ == 0) {
        parser_.checkTimeout(millis());
        return false;
      }
    }

    // Для всех уже принятых байтов достаточно одного времени прихода. Раньше
    // millis() и HardwareSerial::read() вызывались для каждого байта кадра.
    const uint32_t receivedAt = millis();
    while (rxChunkOffset_ < rxChunkLength_) {
      const uint8_t value = rxChunk_[rxChunkOffset_++];
      if (!parser_.feed(value, receivedAt, packet)) {
        continue;
      }
      // Кадр собран: счётчик мусора отсчитывается заново от этого момента.
      errorsAtLastFrame_ = parserErrors();
      return true;
    }
  }
}

bool UartTransport::writerThunk(void* context, const uint8_t* data, size_t length) {
  return static_cast<UartTransport*>(context)->writeAll(data, length);
}

bool UartTransport::writeAll(const uint8_t* data, size_t length) {
  size_t offset = 0;
  uint32_t idleSince = millis();
  while (offset < length) {
    // UART/VFS работает на core 1, а Wi-Fi и SMB — на core 0. Поэтому кадр
    // можно передать одним блоком до 1024 байт без шестнадцати лишних yield().
    const size_t remaining = length - offset;
    const size_t part =
        remaining < kTxChunkSize ? remaining : kTxChunkSize;
    const size_t written = serial_.write(data + offset, part);
    if (written != 0) {
      offset += written;
      idleSince = millis();
      yield();
      continue;
    }
    if (static_cast<uint32_t>(millis() - idleSince) >= 2000) {
      return false;
    }
    delay(1);
  }
  return true;
}

bool UartTransport::send(uint8_t command, const uint8_t* data, uint16_t length) {
  return writeFrame(writerThunk, this, command, data, length);
}

bool UartTransport::sendError(const char* text) {
  if (text == nullptr) {
    text = "error";
  }
  const size_t textLength = strlen(text);
  const size_t sendLength = textLength < 48 ? textLength : 48;
  return send(kError, reinterpret_cast<const uint8_t*>(text),
              static_cast<uint16_t>(sendLength));
}

void UartTransport::flush() {
  serial_.flush();
}

bool UartTransport::waitFor(uint8_t wanted, uint32_t timeoutMs, PacketView& packet,
                            IdleHook idleHook, void* idleContext,
                            UnexpectedHandler unexpected,
                            void* unexpectedContext) {
  const uint32_t started = millis();
  // Вычитание беззнаковых millis() намеренно: оно корректно переживает
  // переполнение системного счётчика примерно раз в 49 суток.
  while (static_cast<uint32_t>(millis() - started) < timeoutMs) {
    if (idleHook != nullptr) {
      idleHook(idleContext);
    }
    if (poll(packet)) {
      if (packet.command == wanted) {
        return true;
      }
      if (unexpected != nullptr) {
        unexpected(unexpectedContext, packet);
      }
    } else {
      delay(1);
    }
    yield();
  }
  return false;
}

}  // namespace zifi
