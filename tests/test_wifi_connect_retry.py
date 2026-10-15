"""Подключение к Wi-Fi не обрывается повторной командой.

С медленной точкой доступа (подключение дольше 10 с) погода не приходила
никогда: заставка повторяла `WIFI_INI` через 10, 20, 30 с, а прошивка на
каждую команду делала `WiFi.disconnect()` + `WiFi.begin()` и начинала всё
заново. Теперь уже идущая попытка к той же сети дожидается, повторяет её само
Arduino (`setAutoReconnect`), а начинается заново только по явной причине.
Вдобавок прокси из zifi.ini проверяется ровно один раз на команду: каждая
проверка стоит до трёх секунд, а Z80 всё это время ждёт ответа.

Проверяется исходный текст main.cpp: сама прошивка на ПК не собирается.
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


class WifiConnectRetryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.main = (ROOT / "src" / "main.cpp").read_text(encoding="utf-8")

    def test_attempt_lifetime_is_declared(self) -> None:
        self.assertIn("constexpr uint32_t kWifiAttemptMs = 30000;", self.main)
        self.assertIn("constexpr uint32_t kWifiTimeoutMs = 10000;", self.main)

    def test_running_attempt_is_not_restarted(self) -> None:
        connect = function_body(self.main, "bool Application::connectWifi(")
        # Перезапуск только по явной причине. WL_STOPPED в ядре Arduino 2.x
        # нет, остановленное радио видно как WL_NO_SHIELD.
        for reason in ("!sameNetwork",
                       "status == WL_CONNECT_FAILED",
                       "status == WL_NO_SHIELD",
                       "wifiBeganMs_ == 0",
                       "millis() - wifiBeganMs_) >= kWifiAttemptMs"):
            self.assertIn(reason, connect)
        self.assertIn("if (restart) {", connect)
        # Разрыв и новый begin() — только внутри этой ветки.
        restart = connect[connect.index("if (restart) {"):]
        self.assertIn("WiFi.disconnect(false, false);", restart)
        self.assertIn("WiFi.begin(ssid, safePassword);", restart)
        self.assertEqual(connect.count("WiFi.disconnect("), 1)
        self.assertEqual(connect.count("WiFi.begin("), 1)

    def test_network_is_remembered_when_the_attempt_starts(self) -> None:
        connect = function_body(self.main, "bool Application::connectWifi(")
        remember = connect.index('snprintf(activeSsid_')
        wait = connect.index("while (WiFi.status() != WL_CONNECTED")
        self.assertLess(remember, wait,
                        "сеть запоминается до ожидания, а не после успеха")
        self.assertIn("wifiBeganMs_ = millis() | 1;", connect)

    def test_timeout_leaves_the_attempt_running(self) -> None:
        connect = function_body(self.main, "bool Application::connectWifi(")
        tail = connect[connect.index("while (WiFi.status() != WL_CONNECTED"):]
        self.assertIn("return false;", tail)
        # После неудачного ожидания ничего не обрывается.
        self.assertNotIn("WiFi.disconnect(", tail)

    def test_post_connect_steps_run_once_per_connection(self) -> None:
        once = function_body(self.main, "void Application::onWifiConnected()")
        self.assertIn("if (wifiConfigured_)", once)
        self.assertIn("configTime(", once)
        self.assertIn("updateProxyState();", once)
        self.assertIn("proxyUpdated_ = true;", once)
        # Время по NTP задаётся только здесь: подключение может завершиться
        # уже после ответа Z80, и эти шаги делает следующая команда.
        self.assertEqual(self.main.count("configTime("), 1)
        connect = function_body(self.main, "bool Application::connectWifi(")
        self.assertEqual(connect.count("onWifiConnected();"), 2,
                         "и при уже поднятой сети, и после успешного ожидания")

    def test_boot_attempt_is_counted(self) -> None:
        loop = function_body(self.main, "void Application::networkTaskLoop()")
        begin = loop.index("WiFi.begin(config_.ssid(), password);")
        mark = loop.index("wifiBeganMs_ = millis() | 1;")
        self.assertLess(begin, mark,
                        "попытка при старте тоже считается идущей")

    def test_proxy_is_checked_once_per_wifi_ini(self) -> None:
        ini = function_body(self.main, "void Application::processWifiIni()")
        self.assertIn("proxyUpdated_ = false;", ini)
        self.assertIn("if (!proxyUpdated_) {", ini)
        self.assertEqual(ini.count("updateProxyState();"), 1)


if __name__ == "__main__":
    unittest.main()
