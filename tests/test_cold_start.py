"""Холодный старт ESP: отложенное радио и самовосстановление UART0.

Люди жаловались на Evo rev.B: прошил, esp_info.sna видит ESP, но после
выключения и включения Evo уже не видит, а кнопка RESET на самом модуле всё
лечит. Отличие холодного старта от этой кнопки одно — питание ещё нарастает,
поэтому включение радио (самый большой импульс тока) отложено до момента,
когда 3,3 В основной платы установились. Второй симптом — затык UART: после
переполнения приёмника драйвер сбрасывает аппаратную очередь и указатели FIFO
расходятся, байты лежат в железе и наверх не выдаются. Прошивка сама
переоткрывает UART0, а на старте не оставляет приёмник непрочитанным.

Проверяется исходный текст: сама прошивка на ПК не собирается.
"""
import pathlib
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


def function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    depth = 0
    for index in range(source.index("{", start), len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[start:index + 1]
    raise AssertionError(f"нет конца функции {signature}")


class ColdStartTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.main = (ROOT / "src" / "main.cpp").read_text(encoding="utf-8")
        cls.transport = (ROOT / "src" / "uart_transport.cpp").read_text(
            encoding="utf-8")
        cls.transport_hpp = (
            ROOT / "include" / "zifi" / "uart_transport.hpp").read_text(
                encoding="utf-8")

    # --- отложенное включение радио -----------------------------------------

    def test_settle_delays_are_declared(self) -> None:
        self.assertIn("constexpr uint32_t kRadioSettleMs = 2500;", self.main)
        self.assertIn("constexpr uint32_t kRadioSettleBrownoutMs = 8000;",
                      self.main)

    def test_only_cold_start_waits(self) -> None:
        begin = function_body(self.main, "void Application::begin()")
        self.assertIn("const esp_reset_reason_t resetReason = esp_reset_reason();",
                      begin)
        self.assertIn("radioBrownout_ = resetReason == ESP_RST_BROWNOUT;", begin)
        self.assertIn("radioSettleUntilMs_ = kRadioSettleBrownoutMs;", begin)
        self.assertIn("resetReason == ESP_RST_POWERON || resetReason == ESP_RST_UNKNOWN",
                      begin)
        self.assertIn("radioSettleUntilMs_ = kRadioSettleMs;", begin)
        # Программный сброс (SYS_RESET из update.sna, перезапуск после OTA)
        # ждать не должен: питание давно установилось.
        self.assertEqual(begin.count("radioSettleUntilMs_ ="), 2)
        self.assertNotIn("ESP_RST_SW", begin)

    def test_radio_starts_after_the_wait(self) -> None:
        loop = function_body(self.main, "void Application::networkTaskLoop()")
        wait = loop.index("while (millis() < radioSettleUntilMs_)")
        mode = loop.index("WiFi.mode(WIFI_STA);")
        self.assertLess(wait, mode, "радио включается только после ожидания")
        # Ядро 1 ждёт признак запуска сетевой задачи не дольше секунды, иначе
        # begin() объявит прошивку негодной, а для OTA-образа это откат.
        ready = loop.index("networkReady_ = true;")
        self.assertLess(ready, wait)
        self.assertEqual(self.main.count("networkReady_ = true;"), 1)

    def test_brownout_lowers_tx_power_once(self) -> None:
        loop = function_body(self.main, "void Application::networkTaskLoop()")
        self.assertIn("if (radioBrownout_)", loop)
        self.assertIn("WiFi.setTxPower(WIFI_POWER_13dBm);", loop)
        self.assertEqual(self.main.count("WiFi.setTxPower("), 1)

    # --- приёмник UART0 ------------------------------------------------------

    def test_startup_keeps_the_receiver_drained(self) -> None:
        begin = function_body(self.main, "void Application::begin()")
        # Монтирование LittleFS, мост VFS и ожидание сетевого ядра — паузы, в
        # которые приёмник прежде оставался непрочитанным.
        self.assertGreaterEqual(begin.count("transport_.discardInput();"), 3)

    def test_idle_poll_checks_the_receiver(self) -> None:
        poll = function_body(self.main, "void Application::pollUart()")
        handled = poll.index("handle(packet);")
        check = poll.index("transport_.checkStall(millis());")
        self.assertLess(handled, check, "проверка только на холостом ходу")
        self.assertEqual(self.main.count("checkStall("), 1)

    def test_stall_check_reopens_uart(self) -> None:
        check = function_body(self.transport, "bool UartTransport::checkStall(")
        # Первый признак: байты лежат в аппаратной очереди, наверх не идут.
        self.assertIn("serial_.available() <= 0 && hardwareRxFifoCount() != 0",
                      check)
        self.assertIn("stallStrikes_ < kStallStrikes", check)
        # Второй признак: поток идёт, но ни один кадр не собирается.
        self.assertIn("kGarbageLimit", check)
        # Лечение: полный перезапуск периферии, а не очистка буфера.
        self.assertIn("serial_.end();", check)
        self.assertIn("configure();", check)
        self.assertIn("++stallRecoveries_;", check)

    def test_hardware_fifo_counter_is_read_from_uart0(self) -> None:
        self.assertIn("#include <soc/uart_reg.h>", self.transport)
        self.assertIn("READ_PERI_REG(UART_STATUS_REG(0))", self.transport)
        self.assertIn("UART_RXFIFO_CNT_S", self.transport)

    def test_receive_buffer_tolerates_startup_pause(self) -> None:
        # 4 КиБ — это 355 мс потока на 115200.
        self.assertIn("constexpr size_t kRxBufferSize = 4096;",
                      self.transport_hpp)
        self.assertIn("serial_.setRxBufferSize(kRxBufferSize);", self.transport)

    def test_valid_frame_resets_the_garbage_counter(self) -> None:
        poll = function_body(self.transport, "bool UartTransport::poll(")
        self.assertIn("errorsAtLastFrame_ = parserErrors();", poll)

    # --- диагностика ---------------------------------------------------------

    def test_sys_info_reports_the_line_state(self) -> None:
        info = function_body(self.main, "void Application::handleSysInfo()")
        self.assertIn("UARTRX:%u/%u/%u", info)
        self.assertIn("transport_.parser().resyncCount()", info)
        self.assertIn("transport_.parser().badChecksumCount()", info)
        self.assertIn("transport_.stallRecoveries()", info)


if __name__ == "__main__":
    unittest.main()
