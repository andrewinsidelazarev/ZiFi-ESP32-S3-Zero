"""Открытие TLS: прямой путь, туннель через прокси, перебор адресов
(NetClient::openTls).

Декабрь 2026: онлайн-обновление и WC Update у человека отвечали
«tls: ERROR - Generic error» — код −1 клиента TLS ядра Arduino, то есть «TCP
не соединился либо рукопожатие не уложилось в срок»: провайдер не пускал ESP к
GitHub. Прошивка брала один адрес и делала одну попытку, а прокси из zifi.ini
годился только для обычного HTTP. Тесты держат то, что эту ошибку закрывает:
порядок шагов, проверку сертификата по имени на любом пути и короткие тексты
ошибок, которые помещаются в окно update.sna.

Сетевая часть проверяется на настоящей сети: tests/test_proxy_tunnel.py
(прокси), tests/test_net_probe.py (адреса), tests/test_dns_wire.py (DNS).
"""
import pathlib
import re
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]


def read(*parts: str) -> str:
    return (ROOT.joinpath(*parts)).read_text(encoding='utf-8').replace('\r\n', '\n')


SOURCE = read('src', 'net_client.cpp')
HEADER = read('include', 'zifi', 'net_client.hpp')
PROBE = read('src', 'net_probe.cpp')
PROBE_HEADER = read('include', 'zifi', 'net_probe.hpp')
TUNNEL = read('src', 'proxy_tunnel.cpp')
TLS_TUNNEL = read('src', 'tls_tunnel.cpp')
UPDATER_UI = read('Online Update', 'src', 'ui.asm')

# update.sna показывает строку состояния в UI_STATUS_WIDTH знаков, из них 13
# занимает «update-check:».
STATUS_WIDTH = int(re.search(r'UI_STATUS_WIDTH\s+equ\s+(\d+)', UPDATER_UI).group(1))
VISIBLE = STATUS_WIDTH - len('update-check:')


def body(name: str) -> str:
    start = SOURCE.index(f'NetClient::{name}(')
    ends = [value for value in (SOURCE.find('\nbool NetClient::', start + 1),
                                SOURCE.find('\nvoid NetClient::', start + 1))
            if value != -1]
    return SOURCE[start:min(ends)] if ends else SOURCE[start:]


def constant(text: str, name: str) -> int:
    match = re.search(rf'constexpr \w+ {name} = (\d+);', text)
    assert match, name
    return int(match.group(1))


class TlsOpenOrderTest(unittest.TestCase):
    def test_steps_go_in_order(self) -> None:
        text = body('openTls')
        order = [text.index('recallRoute(host, first, viaProxy)'),
                 text.index('WiFi.hostByName(host, resolved)'),
                 text.index('connectTlsTo(first, port, host'),
                 text.index('if (!proxyTried && proxyUsable())'),
                 text.index('collectAddresses(host, servers, 2, tried, addresses)'),
                 text.index('tcpProbe(addresses, port, alive)'),
                 text.index('"tls t/o %u.%u.%u.%u tcp %u/%u"')]
        self.assertEqual(order, sorted(order))

    def test_usual_path_makes_no_extra_requests(self) -> None:
        """Пока первый адрес отвечает, нет ни прокси, ни своего DNS, ни пробы:
        путь тот же, что был до правки, — один поиск имени и одно соединение."""
        text = body('openTls')
        success = text.index('rememberRoute(host, first, false)')
        for later in ('if (!proxyTried && proxyUsable())', 'collectAddresses(',
                      'tcpProbe('):
            self.assertLess(success, text.index(later), later)
        self.assertIn('return true;', text[success:text.index('if (remembered) {')])

    def test_proxy_goes_before_address_search(self) -> None:
        """Прокси выручает при любой причине отказа и отвечает за секунду-две,
        поэтому идёт сразу после первой прямой попытки."""
        text = body('openTls')
        self.assertLess(text.index('rememberRoute(host, first, true)'),
                        text.index('collectAddresses('))

    def test_proxy_route_is_remembered_and_dropped(self) -> None:
        """Узел, открывшийся через прокси, в следующий раз идёт туда сразу: WC
        Update открывает соединение на каждый файл. Отказал прокси — запись
        стирается, и всё начинается с прямого пути."""
        text = body('openTls')
        start = text.index('if (remembered && viaProxy) {')
        first_step = text.index('WiFi.hostByName(host, resolved)')
        block = text[start:first_step]
        self.assertIn('connectTlsViaProxy(host, port, proxyWhy, sizeof(proxyWhy))', block)
        self.assertIn('forgetRoute(host);\n    remembered = false;', block)
        # Вторая попытка через прокси в том же открытии не делается.
        self.assertEqual(text[start:].count('proxyTried = true;'), 2)
        self.assertIn('if (!proxyTried && proxyUsable())', text)

    def test_direct_address_is_remembered_and_dead_one_forgotten(self) -> None:
        text = body('openTls')
        self.assertEqual(text.count('rememberRoute(host,'), 3)
        self.assertIn('if (remembered) {\n      forgetRoute(host);', text)

    def test_tried_address_gets_second_chance_last(self) -> None:
        text = body('openTls')
        self.assertIn('addresses.add(tried[index]);', text)
        self.assertIn('if (tried.contains(address) != (pass == 1)) {\n            continue;',
                      text)

    def test_open_time_is_bounded(self) -> None:
        tcp = constant(SOURCE, 'kTcpConnectSeconds') * 1000
        handshake = constant(SOURCE, 'kTlsHandshakeSeconds') * 1000
        budget = constant(SOURCE, 'kTlsOpenBudgetMs')
        tunnel = constant(SOURCE, 'kProxyTunnelMs')
        probe = constant(PROBE_HEADER, 'kProbeMs')
        dns = constant(PROBE_HEADER, 'kDnsTryMs') * 2 * 5     # пять серверов
        self.assertLessEqual(constant(SOURCE, 'kTlsMaxAttempts'), 4)
        # lwIP повторяет SYN через 3 с: окно обязано вместить и повтор; меньше
        # срока sendAll (8 с) оно быть не может — это же срок записи.
        self.assertGreaterEqual(tcp, 8000)
        text = body('openTls')
        self.assertIn('const bool timeLeft =\n'
                      '      static_cast<uint32_t>(millis() - started) < kTlsOpenBudgetMs;',
                      text)
        self.assertIn('static_cast<uint32_t>(millis() - started) >= kTlsOpenBudgetMs) {\n'
                      '            continue;', text)
        # Худшие случаи. WC Update терпит 60 с тишины ESP — надо уложиться.
        # 1) Всё висит до своих сроков: первая попытка и прокси, дальше время
        #    вышло и перебор не начинается.
        self.assertLess((tcp + handshake) + (tunnel + handshake), 60000)
        # 2) Перебор начался на исходе срока: серверы имён молчат, проба ждёт
        #    до конца, а на попытку времени уже нет — она не начинается.
        self.assertLess(budget + dns + probe, 60000)
        # 3) Попытка началась перед самым исходом срока и идёт до конца.
        self.assertLess(budget + (tcp + handshake), 60000)


class TlsVerificationTest(unittest.TestCase):
    def test_direct_connection_checks_name(self) -> None:
        """Соединение идёт по адресу, но имя узла передаётся клиенту TLS: по
        нему уходит SNI и сверяется сертификат. Без имени запасной сервер имён
        мог бы подсунуть чужой узел."""
        text = body('connectTlsTo')
        self.assertIn('secureClient_.connect(ip, port, host, nullptr, nullptr, nullptr)', text)
        self.assertNotIn('setInsecure', SOURCE)
        self.assertIn('secureClient_.setCACertBundle(kCaBundleStart)', SOURCE)
        # Прежнего соединения по имени, с одним адресом, больше нет.
        self.assertNotIn('secureClient_.connect(host', SOURCE)

    def test_tunnel_checks_certificate_of_the_host(self) -> None:
        """Через прокси проверка сертификата — единственное, что отличает
        настоящий GitHub от подставленного узла. Порядок настройки mbedTLS
        повторяет start_ssl_client ядра Arduino."""
        text = body('connectTlsViaProxy')
        self.assertIn('secureClient_.startOverSocket(tunnel, host,', text)
        steps = ['mbedtls_entropy_init(', 'mbedtls_ctr_drbg_seed(',
                 'mbedtls_ssl_config_defaults(',
                 'mbedtls_ssl_conf_authmode(&ssl->ssl_conf, MBEDTLS_SSL_VERIFY_REQUIRED)',
                 'arduino_esp_crt_bundle_attach(&ssl->ssl_conf)',
                 'mbedtls_ssl_set_hostname(&ssl->ssl_ctx, host)',
                 'mbedtls_ssl_conf_rng(', 'mbedtls_ssl_setup(',
                 'mbedtls_ssl_set_bio(', 'mbedtls_ssl_handshake(',
                 'mbedtls_ssl_get_verify_result(', '_connected = true;']
        order = [TLS_TUNNEL.index(step) for step in steps]
        self.assertEqual(order, sorted(order))
        self.assertNotIn('VERIFY_NONE', TLS_TUNNEL)
        self.assertNotIn('VERIFY_OPTIONAL', TLS_TUNNEL)
        # Без набора корневых сертификатов туннель не открывается вовсе.
        self.assertIn('!_use_ca_bundle', TLS_TUNNEL)

    def test_tunnel_failure_closes_socket(self) -> None:
        """Сокет туннеля после передачи клиенту закрывает клиент — в том числе
        при отказе рукопожатия, тем же stop(), что после неудачного connect."""
        failure = TLS_TUNNEL[TLS_TUNNEL.index('if (result != 0) {'):]
        self.assertLess(failure.index('stop();'), failure.index('return false;'))
        self.assertIn('ssl->socket = socket;', TLS_TUNNEL)

    def test_proxy_reads_reply_byte_by_byte(self) -> None:
        """За ответом прокси идут байты самого узла — их должен получить
        клиент TLS, поэтому ответ читается по одному байту до пустой строки."""
        self.assertIn('lwip_recv(fd, &value, 1, 0)', TUNNEL)
        self.assertIn('while (lineEnd < 4) {', TUNNEL)
        self.assertIn('fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);', TUNNEL)


class TlsErrorTextTest(unittest.TestCase):
    def test_texts_fit_updater_window(self) -> None:
        self.assertEqual(STATUS_WIDTH, 38)
        text = body('openTls')
        for wanted in ('"dns failed"', '"tcp 0/%u %u.%u.%u.%u"',
                       '"tls t/o %u.%u.%u.%u tcp %u/%u"', '"px:%s %s"'):
            self.assertIn(wanted, text)
        self.assertLessEqual(len('dns failed'), VISIBLE)
        self.assertLessEqual(len('tcp 0/6 255.255.255.255'), VISIBLE)
        # У «tls t/o» в окно обязан влезть адрес; хвост «tcp 1/4» — для окон шире.
        self.assertLessEqual(len('tls t/o 255.255.255.255'), VISIBLE)
        # С причиной прокси в окне остаются она и вид прямого отказа.
        self.assertLessEqual(len('px:closed tcp 0/6'), VISIBLE)

    def test_proxy_reason_goes_first(self) -> None:
        text = body('openTls')
        self.assertIn('snprintf(error, errorSize, "px:%s %s", proxyWhy, text);', text)

    def test_timeout_is_no_longer_generic_error(self) -> None:
        """Код −1 получает свой текст; текст mbedTLS остаётся для прочих кодов."""
        text = body('openTls')
        self.assertGreaterEqual(text.count('code == -1'), 2)
        self.assertGreaterEqual(text.count('"tls: %.40s"'), 2)


class NetClientShapeTest(unittest.TestCase):
    def test_plain_http_is_untouched(self) -> None:
        text = body('open')
        self.assertIn('client_.connect(host, port, 8000)', text)
        self.assertNotIn('tcpProbe', text)
        self.assertNotIn('proxyTunnelOpen', text)

    def test_proxy_setting_is_shared_by_all_clients(self) -> None:
        """Клиентов два — общий и свой у обновлятора WC, — а настройку прокси
        получает только общий. Поэтому она одна на все экземпляры."""
        for line in ('static char proxyHost_[128];', 'static uint16_t proxyPort_;',
                     'static bool proxyEnabled_;'):
            self.assertIn(line, HEADER)
        self.assertIn('char NetClient::proxyHost_[128] = {};', SOURCE)
        self.assertIn('NetClient client_;', read('include', 'zifi', 'wc_update_service.hpp'))

    def test_ini_always_means_proxy_only(self) -> None:
        """«proxy_https: always» в zifi.ini: HTTPS только через прокси. Нужен
        там, где провайдер не пускает к узлу вовсе, — и им же туннель
        проверяется на плате, у которой прямой путь работает. Поэтому прямого
        пути в этом режиме нет: отказ прокси обязан быть виден на экране."""
        config = read('src', 'config.cpp')
        self.assertIn('return equalNoCase(get("proxy_https", ""), "always");', config)
        main = read('src', 'main.cpp')
        update = main[main.index('void Application::updateProxyState() {'):]
        # Признак ставится до пробы прокси и не зависит от её исхода.
        self.assertLess(
            update.index('NetClient::setProxyHttpsAlways(config_.proxyHttpsAlways());'),
            update.index('netClient_.probe(host, port, elapsedMs)'))
        text = body('openTls')
        strict = text[text.index('if (proxyHttpsAlways_) {'):
                      text.index('recallRoute(host, first, viaProxy)')]
        self.assertIn('setError(error, errorSize, "px:off");\n      return false;', strict)
        self.assertIn('snprintf(error, errorSize, "px:%s", proxyWhy);\n    }\n'
                      '    return false;', strict)
        for direct in ('hostByName', 'connectTlsTo', 'tcpProbe', 'collectAddresses'):
            self.assertNotIn(direct, strict)
        # Без строки в ini поведение прежнее: сначала прямой путь.
        self.assertIn('bool NetClient::proxyHttpsAlways_ = false;', SOURCE)
        self.assertNotIn('proxyHttpsAlways_', body('clearProxy'))

    def test_proxy_account_is_the_same_as_for_http(self) -> None:
        account = re.search(r'kProxyAuthorization\[\] = "([^"]+)"', SOURCE).group(1)
        self.assertGreaterEqual(SOURCE.count(f'Proxy-Authorization: {account}'), 2)
        self.assertIn('kProxyAuthorization, host,', body('connectTlsViaProxy'))

    def test_fallback_dns_only_when_nothing_fresh(self) -> None:
        loop = PROBE[PROBE.index('for (const Ipv4& server : kPublicDns)'):]
        self.assertLess(loop.index('if (hasFresh(list, tried)) {\n      return;'),
                        loop.index('dnsAsk(server, host, list);'))

    def test_big_frames_leave_stack_before_handshake(self) -> None:
        """Буферы пакетов и запроса (до 800 байт) не должны лежать на стеке во
        время рукопожатия: ему нужен весь стек задачи."""
        self.assertIn('ZIFI_NOINLINE\nvoid dnsAsk(', PROBE)
        self.assertIn('ZIFI_NOINLINE\nsize_t tcpProbe(', PROBE)
        self.assertIn('ZIFI_NOINLINE\nint proxyTunnelOpen(', TUNNEL)
        for text in (PROBE, TUNNEL):
            self.assertIn('#define ZIFI_NOINLINE __attribute__((noinline))', text)


if __name__ == '__main__':
    unittest.main()
