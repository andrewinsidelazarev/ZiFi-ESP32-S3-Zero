"""Туннель TLS сквозь HTTP-прокси из zifi.ini (src/proxy_tunnel.cpp).

Декабрь 2026: у человека провайдер не пускал ESP к GitHub — онлайн-обновление
и WC Update отвечали «tls: ERROR - Generic error». В zifi.ini давно есть
прокси, но шёл через него только обычный HTTP. Теперь, когда прямое соединение
не вышло, прошивка просит у прокси туннель (CONNECT) и ведёт TLS с самим
узлом сквозь него: сертификат по-прежнему проверяет ESP.

Здесь тот же исходник прошивки работает на ПК с сокетами Windows:
- против поддельных прокси на этом же компьютере — все виды ответов и отказов;
- против настоящего прокси, если его адрес задан в переменной окружения
  ZIFI_TEST_PROXY=адрес:порт (в репозитории адреса нет): сквозь туннель
  уходит приветствие TLS, и узел GitHub отвечает своим.
Без Visual Studio Build Tools тесты пропускаются.
"""
import os
import pathlib
import re
import socket
import struct
import tempfile
import threading
import time
import unittest

from test_dns_wire import ROOT, build_host, run

SOURCE = (ROOT / 'src' / 'net_client.cpp').read_text(encoding='utf-8')
AUTH = re.search(r'kProxyAuthorization\[\] = "([^"]+)"', SOURCE).group(1)
REAL_PROXY = os.environ.get('ZIFI_TEST_PROXY', '')
OK_REPLY = b'HTTP/1.1 200 Connection established\r\nProxy-agent: test\r\n\r\n'


def client_hello(host: str) -> bytes:
    """Приветствие TLS 1.2 с именем узла (SNI) — как первый пакет ESP."""
    name = host.encode('ascii')
    server_name = struct.pack('>HBH', len(name) + 3, 0, len(name)) + name
    groups = struct.pack('>HHH', 4, 0x001D, 0x0017)
    signatures = struct.pack('>H', 8) + bytes.fromhex('0403040105030501')
    extensions = (struct.pack('>HH', 0, len(server_name)) + server_name +
                  struct.pack('>HH', 10, len(groups)) + groups +
                  struct.pack('>HHBB', 11, 2, 1, 0) +
                  struct.pack('>HH', 13, len(signatures)) + signatures)
    ciphers = bytes.fromhex('c02bc02fc02cc030cca9cca8')
    body = (b'\x03\x03' + os.urandom(32) + b'\x00' +
            struct.pack('>H', len(ciphers)) + ciphers + b'\x01\x00' +
            struct.pack('>H', len(extensions)) + extensions)
    handshake = b'\x01' + len(body).to_bytes(3, 'big') + body
    return b'\x16\x03\x01' + struct.pack('>H', len(handshake)) + handshake


class FakeProxy:
    """Прокси на 127.0.0.1: принимает одно соединение и ведёт себя как задано."""

    def __init__(self, behave) -> None:
        self.listener = socket.socket()
        self.listener.bind(('127.0.0.1', 0))
        self.listener.listen(1)
        self.port = self.listener.getsockname()[1]
        self.request = b''
        self.after = b''
        self.behave = behave
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()

    def serve(self) -> None:
        try:
            client, _ = self.listener.accept()
        except OSError:
            return
        with client:
            client.settimeout(5)
            try:
                while b'\r\n\r\n' not in self.request:
                    part = client.recv(4096)
                    if not part:
                        return
                    self.request += part
                self.behave(self, client)
            except OSError:
                pass

    def read_after(self, client: socket.socket, size: int) -> None:
        """Что клиент прислал уже сквозь туннель."""
        try:
            while len(self.after) < size:
                part = client.recv(4096)
                if not part:
                    return
                self.after += part
        except OSError:
            pass

    def close(self) -> None:
        self.listener.close()
        self.thread.join(timeout=6)


class ProxyTunnelTest(unittest.TestCase):
    exe: pathlib.Path

    @classmethod
    def setUpClass(cls) -> None:
        exe = build_host()
        if exe is None:
            raise unittest.SkipTest('нет Visual Studio Build Tools')
        cls.exe = exe
        cls.folder = pathlib.Path(tempfile.mkdtemp(prefix='proxy_tunnel_'))

    def tunnel(self, proxy: str, port: int, host: str = 'example.org',
               target: int = 443, timeout: int = 3000, auth: str = AUTH,
               payload: bytes | None = None) -> list[str]:
        name = '-'
        if payload is not None:
            path = self.folder / 'payload.bin'
            path.write_bytes(payload)
            name = str(path)
        return run(self.exe, 'tunnel', proxy, str(port), auth, host, str(target),
                   str(timeout), name).split()

    def with_proxy(self, behave, **arguments) -> tuple[list[str], FakeProxy]:
        proxy = FakeProxy(behave)
        try:
            return self.tunnel('127.0.0.1', proxy.port, **arguments), proxy
        finally:
            proxy.close()

    # --- поддельный прокси ------------------------------------------------------

    def test_request_text(self) -> None:
        def behave(proxy: FakeProxy, client: socket.socket) -> None:
            client.sendall(OK_REPLY)

        result, proxy = self.with_proxy(behave, host='raw.githubusercontent.com')
        self.assertEqual(result[0], 'OK')
        self.assertEqual(proxy.request.decode('ascii'),
                         'CONNECT raw.githubusercontent.com:443 HTTP/1.1\r\n'
                         'Host: raw.githubusercontent.com:443\r\n'
                         f'Proxy-Authorization: {AUTH}\r\n'
                         'User-Agent: ZiFi (ZX Evo)\r\n\r\n')

    def test_bytes_after_reply_belong_to_host(self) -> None:
        """Ответ прокси и первые байты узла пришли одним куском: разбор ответа
        не должен съесть ни байта — их получит клиент TLS."""
        def behave(proxy: FakeProxy, client: socket.socket) -> None:
            client.sendall(OK_REPLY + b'HELLO-FROM-HOST')
            proxy.read_after(client, 5)

        result, proxy = self.with_proxy(behave, payload=b'hello')
        self.assertEqual(result[0], 'OK')
        self.assertEqual(bytes.fromhex(result[2]), b'HELLO-FROM-HOST')
        self.assertEqual(proxy.after, b'hello')

    def test_reply_in_single_bytes(self) -> None:
        def behave(proxy: FakeProxy, client: socket.socket) -> None:
            for index in range(len(OK_REPLY)):
                client.sendall(OK_REPLY[index:index + 1])
                time.sleep(0.01)
            client.sendall(b'DATA')
            time.sleep(0.5)

        result, _ = self.with_proxy(behave)
        self.assertEqual(result[0], 'OK')
        self.assertEqual(bytes.fromhex(result[2]), b'DATA')

    def test_http_10_reply_is_accepted(self) -> None:
        def behave(proxy: FakeProxy, client: socket.socket) -> None:
            client.sendall(b'HTTP/1.0 200 Connection established\r\n\r\n')
            time.sleep(0.4)

        result, _ = self.with_proxy(behave)
        self.assertEqual(result[0], 'OK')

    def test_refusals_carry_status(self) -> None:
        for status, text in ((407, 'Proxy Authentication Required'),
                             (403, 'Forbidden'), (502, 'Bad Gateway'),
                             (503, 'Service Unavailable')):
            def behave(proxy: FakeProxy, client: socket.socket,
                       line=f'HTTP/1.1 {status} {text}\r\n'.encode()) -> None:
                client.sendall(line + b'Content-Length: 0\r\n\r\n')
                time.sleep(0.3)

            result, _ = self.with_proxy(behave)
            self.assertEqual(result[0], 'FAIL', status)
            self.assertEqual(result[2], str(status))

    def test_silent_proxy_times_out(self) -> None:
        def behave(proxy: FakeProxy, client: socket.socket) -> None:
            time.sleep(3)

        result, _ = self.with_proxy(behave, timeout=1200)
        self.assertEqual(result[0], 'FAIL')
        self.assertEqual(result[2], 't/o')
        self.assertGreater(int(result[1]), 1000)
        self.assertLess(int(result[1]), 1800)

    def test_proxy_closes_without_reply(self) -> None:
        def behave(proxy: FakeProxy, client: socket.socket) -> None:
            client.shutdown(socket.SHUT_RDWR)

        result, _ = self.with_proxy(behave)
        self.assertEqual(result[0], 'FAIL')
        self.assertIn(result[2], ('closed', 't/o'))
        self.assertLess(int(result[1]), 1500)

    def test_not_a_proxy(self) -> None:
        def behave(proxy: FakeProxy, client: socket.socket) -> None:
            client.sendall(b'SSH-2.0-OpenSSH_9.6\r\n\r\n')
            time.sleep(0.3)

        result, _ = self.with_proxy(behave)
        self.assertEqual(result[:1] + result[2:], ['FAIL', 'reply'])

    def test_endless_header_is_cut(self) -> None:
        def behave(proxy: FakeProxy, client: socket.socket) -> None:
            client.sendall(b'HTTP/1.1 200 OK\r\n')
            for _ in range(200):
                client.sendall(b'X-Filler: ' + b'a' * 60 + b'\r\n')

        result, _ = self.with_proxy(behave, timeout=5000)
        self.assertEqual(result[:1] + result[2:], ['FAIL', 'reply'])

    def test_no_listener(self) -> None:
        with socket.socket() as probe:
            probe.bind(('127.0.0.1', 0))
            port = probe.getsockname()[1]
        result = self.tunnel('127.0.0.1', port, timeout=3000)
        self.assertEqual(result[:1] + result[2:], ['FAIL', 'tcp'])

    def test_unreachable_proxy(self) -> None:
        result = self.tunnel('192.0.2.1', 49281, timeout=1500)
        self.assertEqual(result[:1] + result[2:], ['FAIL', 'tcp'])
        self.assertLess(int(result[1]), 2200)

    def test_too_long_name(self) -> None:
        result = self.tunnel('127.0.0.1', 1, host='a' * 200)
        self.assertEqual(result[:1] + result[2:], ['FAIL', 'name'])

    # --- настоящий прокси -------------------------------------------------------

    def real(self) -> tuple[str, int]:
        if not REAL_PROXY:
            self.skipTest('адрес прокси не задан: ZIFI_TEST_PROXY=адрес:порт')
        address, port = REAL_PROXY.rsplit(':', 1)
        return address, int(port)

    def test_real_proxy_tunnels_tls_to_github(self) -> None:
        """Главная проверка: сквозь настоящий прокси узлы GitHub отвечают на
        приветствие TLS своим — запись рукопожатия, сообщение ServerHello."""
        address, port = self.real()
        for host in ('raw.githubusercontent.com', 'api.github.com'):
            result = self.tunnel(address, port, host=host, timeout=10000,
                                 payload=client_hello(host))
            self.assertEqual(result[0], 'OK', (host, result))
            reply = bytes.fromhex(result[2])
            self.assertGreaterEqual(len(reply), 6, host)
            self.assertEqual(reply[0], 0x16, host)       # запись рукопожатия
            self.assertEqual(reply[1], 0x03, host)       # TLS
            self.assertEqual(reply[5], 0x02, host)       # ServerHello
            self.assertLess(int(result[1]), 5000, host)

    def test_real_proxy_rejects_wrong_account(self) -> None:
        address, port = self.real()
        result = self.tunnel(address, port, host='api.github.com', timeout=10000,
                             auth='Basic bm9ib2R5Om5vcGU=')
        self.assertEqual(result[:1] + result[2:], ['FAIL', '407'])


if __name__ == '__main__':
    unittest.main()
