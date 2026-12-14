"""Перебор адресов узла на настоящей сети (src/net_probe.cpp).

Декабрь 2026: у человека онлайн-обновление и WC Update отвечали
«tls: ERROR - Generic error». Прошивка брала один адрес GitHub и делала одну
попытку. Теперь при неудаче она спрашивает у сервера имён все адреса узла и
одновременной пробой находит отвечающие.

Здесь тот же исходник прошивки работает на ПК с сокетами Windows: запрос DNS
к настоящим серверам и проба настоящих адресов, среди которых есть молчащие
(192.0.2.x — сеть для примеров, пакеты в неё пропадают). Без интернета и без
Visual Studio Build Tools тесты пропускаются.
"""
import pathlib
import socket
import struct
import unittest

from test_dns_wire import build_host, make_query, run

HOST = 'raw.githubusercontent.com'
DEAD = ['192.0.2.1', '192.0.2.2', '192.0.2.3']
PUBLIC = ['8.8.8.8', '1.1.1.1', '77.88.8.8']


def resolve_reference(server: str, host: str) -> list[str]:
    """Независимый от прошивки запрос DNS — эталон для сверки."""
    query = make_query(host, 0x6A6A)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
        udp.settimeout(3)
        udp.sendto(query, (server, 53))
        data, _ = udp.recvfrom(1500)
    answers = struct.unpack('>H', data[6:8])[0]
    offset = len(query)
    result = []
    for _ in range(answers):
        while True:                                  # имя записи
            label = data[offset]
            if label == 0:
                offset += 1
                break
            if label & 0xC0 == 0xC0:
                offset += 2
                break
            offset += 1 + label
        rtype, _, _, size = struct.unpack('>HHIH', data[offset:offset + 10])
        offset += 10
        if rtype == 1 and size == 4:
            result.append('.'.join(str(byte) for byte in data[offset:offset + 4]))
        offset += size
    return result


def lan_address() -> str:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp:
        udp.connect(('8.8.8.8', 53))
        return udp.getsockname()[0]


class NetProbeTest(unittest.TestCase):
    exe: pathlib.Path
    github: list[str]

    @classmethod
    def setUpClass(cls) -> None:
        exe = build_host()
        if exe is None:
            raise unittest.SkipTest('нет Visual Studio Build Tools')
        cls.exe = exe
        try:
            cls.github = resolve_reference('8.8.8.8', HOST)
            with socket.create_connection((cls.github[0], 443), timeout=5):
                pass
        except (OSError, IndexError) as problem:
            raise unittest.SkipTest(f'нет доступа в интернет: {problem}')

    def numbers(self, *args: str) -> tuple[int, list[str]]:
        parts = run(self.exe, *args).split()
        return int(parts[0]), parts[1:]

    # --- запрос DNS -----------------------------------------------------------

    def test_dns_returns_all_addresses(self) -> None:
        """Главное отличие от lwIP: адреса узла приходят все, а не первый."""
        self.assertGreaterEqual(len(self.github), 2, self.github)
        _, addresses = self.numbers('dns', '8.8.8.8', HOST)
        self.assertEqual(sorted(addresses), sorted(self.github))

    def test_dns_every_fallback_server_answers(self) -> None:
        answered = 0
        for server in PUBLIC:
            _, addresses = self.numbers('dns', server, HOST)
            if addresses:
                answered += 1
                for address in addresses:
                    self.assertTrue(address.startswith('185.199.'), (server, address))
        # Отдельный сервер из этой сети может быть недоступен, но не все разом.
        self.assertGreaterEqual(answered, 2)

    def test_dns_silent_server_gives_up_in_time(self) -> None:
        elapsed, addresses = self.numbers('dns', DEAD[0], HOST)
        self.assertEqual(addresses, [])
        self.assertLess(elapsed, 2200)          # две отправки по 0,8 с

    def test_dns_unknown_name(self) -> None:
        elapsed, addresses = self.numbers('dns', '8.8.8.8', 'no-such-host-zifi.invalid')
        self.assertEqual(addresses, [])
        self.assertLess(elapsed, 1500)          # отказ — это ответ, повтор не нужен

    # --- сбор адресов -----------------------------------------------------------

    def test_collect_uses_system_server(self) -> None:
        elapsed, addresses = self.numbers('collect', HOST, '8.8.8.8', '-')
        self.assertEqual(sorted(addresses), sorted(self.github))
        self.assertLess(elapsed, 1500)

    def test_collect_falls_back_when_system_server_is_silent(self) -> None:
        """Сервер имён из настроек сети молчит — адреса дают запасные."""
        elapsed, addresses = self.numbers('collect', HOST, f'{DEAD[0]},0.0.0.0', '-')
        self.assertGreaterEqual(len(addresses), 2)
        for address in addresses:
            self.assertTrue(address.startswith('185.199.'), address)
        self.assertLess(elapsed, 4000)

    def test_collect_without_system_servers(self) -> None:
        _, addresses = self.numbers('collect', HOST, '-', '-')
        self.assertGreaterEqual(len(addresses), 2)

    def test_collect_asks_further_when_all_addresses_were_tried(self) -> None:
        """Все адреса сервера из настроек уже испытаны — спрашиваются запасные.
        Новых адресов у GitHub они не знают, но и старые не теряются."""
        tried = ','.join(self.github)
        _, addresses = self.numbers('collect', HOST, '8.8.8.8', tried)
        self.assertEqual(sorted(addresses), sorted(self.github))

    # --- проба адресов ----------------------------------------------------------

    def test_probe_finds_the_only_live_address(self) -> None:
        """Тот самый случай: из нескольких адресов отвечает один. Он находится
        за время отклика сети, а не за сумму ожиданий молчащих."""
        elapsed, alive = self.numbers('probe', '443', DEAD[0], DEAD[1],
                                      self.github[0], DEAD[2])
        self.assertEqual(alive, ['2'])
        self.assertLess(elapsed, 1500)

    def test_probe_all_silent(self) -> None:
        elapsed, alive = self.numbers('probe', '443', *DEAD)
        self.assertEqual(alive, [])
        self.assertGreater(elapsed, 3500)
        self.assertLess(elapsed, 4700)

    def test_probe_all_live(self) -> None:
        elapsed, alive = self.numbers('probe', '443', *self.github)
        self.assertGreaterEqual(len(alive), 1)
        self.assertEqual(len(set(alive)), len(alive))
        for index in alive:
            self.assertLess(int(index), len(self.github))
        self.assertLess(elapsed, 1500)

    def test_probe_local_listener_and_closed_port(self) -> None:
        address = lan_address()
        with socket.socket() as listener:
            listener.bind((address, 0))
            listener.listen(4)
            port = listener.getsockname()[1]
            elapsed, alive = self.numbers('probe', str(port), address)
            self.assertEqual(alive, ['0'])
            self.assertLess(elapsed, 1000)
        # Сокет закрыт: порт никто не слушает, соединение отвергается.
        elapsed, alive = self.numbers('probe', str(port), address)
        self.assertEqual(alive, [])
        self.assertLess(elapsed, 4700)

    def test_probe_rejects_unusable_addresses(self) -> None:
        # 127.0.0.1 в список адресов узла не попадает вовсе — обёртка это видит.
        with self.assertRaises(AssertionError):
            run(self.exe, 'probe', '443', '127.0.0.1')


if __name__ == '__main__':
    unittest.main()
