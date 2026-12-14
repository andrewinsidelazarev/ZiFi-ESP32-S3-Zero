"""Сборка и разбор пакетов DNS в прошивке (src/dns_wire.cpp).

Свой запрос DNS прошивке нужен, чтобы получить все адреса узла: lwIP берёт из
ответа только первый. Когда у провайдера отвечает лишь часть адресов GitHub,
обновление с одним адресом получало «tls: ERROR - Generic error».

Ответ сервера имён — чужие данные: обрезанный, подложенный или мусорный пакет
обязан давать отказ, а не выход за буфер. Исходник собирается MSVC на ПК
вместе с tests/net_probe_host.cpp; без Visual Studio Build Tools тесты
пропускаются.
"""
import pathlib
import random
import struct
import subprocess
import tempfile
import unittest

from test_weather_parse import ROOT, build_exe

BUILD = ROOT / '.test-build' / 'net_probe'
GITHUB = ['185.199.108.133', '185.199.109.133', '185.199.110.133', '185.199.111.133']
TYPE_A, TYPE_CNAME, TYPE_AAAA = 1, 5, 28


def build_host() -> pathlib.Path | None:
    # tests/stubs_probe стоит раньше include: исходники прошивки получают
    # подмены Arduino.h, esp_system.h и lwip/sockets.h (сокеты Windows).
    return build_exe(BUILD, 'net_probe_host.exe',
                     [ROOT / 'tests' / 'stubs_probe', ROOT / 'include'],
                     [(ROOT / 'src' / 'dns_wire.cpp', 'dns_wire.obj'),
                      (ROOT / 'src' / 'net_probe.cpp', 'net_probe.obj'),
                      (ROOT / 'src' / 'proxy_tunnel.cpp', 'proxy_tunnel.obj'),
                      (ROOT / 'tests' / 'net_probe_host.cpp', 'host.obj')])


def run(exe: pathlib.Path, *args: str, timeout: float = 60) -> str:
    result = subprocess.run([str(exe), *args], capture_output=True, text=True,
                            timeout=timeout)
    if result.returncode != 0:
        raise AssertionError(f'{args}: код {result.returncode}\n{result.stderr}')
    return result.stdout.strip()


def qname(host: str) -> bytes:
    return b''.join(bytes([len(label)]) + label.encode('ascii')
                    for label in host.split('.')) + b'\x00'


def make_query(host: str, ident: int) -> bytes:
    return (struct.pack('>HHHHHH', ident, 0x0100, 1, 0, 0, 0) + qname(host) +
            struct.pack('>HH', TYPE_A, 1))


def ip(text: str) -> bytes:
    return bytes(int(part) for part in text.split('.'))


def record(rtype: int, data: bytes, name: bytes = b'\xc0\x0c') -> bytes:
    """Запись ответа. Имя по умолчанию — ссылка на имя из вопроса (смещение 12)."""
    return name + struct.pack('>HHIH', rtype, 1, 60, len(data)) + data


def make_answer(query: bytes, records: list[bytes], rcode: int = 0,
                flags: int = 0x8180, count: int | None = None) -> bytes:
    return (query[:2] +
            struct.pack('>HHHHH', flags | rcode, 1,
                        len(records) if count is None else count, 0, 0) +
            query[12:] + b''.join(records))


class DnsWireTest(unittest.TestCase):
    exe: pathlib.Path

    @classmethod
    def setUpClass(cls) -> None:
        exe = build_host()
        if exe is None:
            raise unittest.SkipTest('нет Visual Studio Build Tools')
        cls.exe = exe
        cls.folder = pathlib.Path(tempfile.mkdtemp(prefix='dns_wire_'))
        cls.counter = 0

    def file(self, data: bytes) -> str:
        type(self).counter += 1
        path = self.folder / f'{self.counter}.bin'
        path.write_bytes(data)
        return str(path)

    def parse(self, query: bytes, answer: bytes) -> list[str]:
        return run(self.exe, 'parse', self.file(query), self.file(answer)).split()

    def parse_many(self, query: bytes, packets: list[bytes]) -> list[list[str]]:
        pack = b''.join(struct.pack('<H', len(packet)) + packet for packet in packets)
        lines = run(self.exe, 'parsemany', self.file(query), self.file(pack)).splitlines()
        self.assertEqual(len(lines), len(packets))
        return [line.split() for line in lines]

    # --- запрос ---------------------------------------------------------------

    def test_query_bytes(self) -> None:
        for host in ('raw.githubusercontent.com', 'api.github.com', 'a.b', 'localhost'):
            self.assertEqual(run(self.exe, 'build', host, '0x1234'),
                             'HEX ' + make_query(host, 0x1234).hex())

    def test_query_trailing_dot_is_same_name(self) -> None:
        self.assertEqual(run(self.exe, 'build', 'api.github.com.', '7'),
                         'HEX ' + make_query('api.github.com', 7).hex())

    def test_query_rejects_bad_names(self) -> None:
        bad = ['.', 'a..b', '.a', 'a' * 64 + '.com',
               '.'.join(['a' * 60] * 5)]          # 304 знака — длиннее 253
        for host in bad:
            self.assertEqual(run(self.exe, 'build', host, '1'), 'FAIL', host)

    def test_query_longest_legal_name(self) -> None:
        host = '.'.join(['a' * 63, 'b' * 63, 'c' * 63, 'd' * 61])   # 253 знака
        self.assertEqual(len(host), 253)
        self.assertEqual(run(self.exe, 'build', host, '1'),
                         'HEX ' + make_query(host, 1).hex())

    # --- годность адресов -------------------------------------------------------

    def test_usable_addresses(self) -> None:
        for address in ('185.199.108.133', '140.82.121.6', '10.0.0.1',
                        '192.168.1.1', '1.1.1.1', '223.255.255.255'):
            self.assertEqual(run(self.exe, 'usable', address), 'YES', address)
        for address in ('0.0.0.0', '0.1.2.3', '127.0.0.1', '127.9.9.9',
                        '224.0.0.1', '239.255.255.250', '255.255.255.255'):
            self.assertEqual(run(self.exe, 'usable', address), 'NO', address)

    def test_list_drops_repeats_bad_and_overflow(self) -> None:
        many = [f'10.0.0.{n}' for n in range(1, 10)]
        self.assertEqual(run(self.exe, 'list', '10.0.0.1', '0.0.0.0', '10.0.0.1',
                             '127.0.0.1', *many).split(),
                         ['LIST'] + many[:6])

    # --- разбор ответа ----------------------------------------------------------

    def test_four_addresses_in_order(self) -> None:
        query = make_query('raw.githubusercontent.com', 0xBEEF)
        answer = make_answer(query, [record(TYPE_A, ip(a)) for a in GITHUB])
        self.assertEqual(self.parse(query, answer), ['ADDRESSES'] + GITHUB)

    def test_cname_chain_and_full_names(self) -> None:
        query = make_query('www.example.org', 1)
        records = [record(TYPE_CNAME, qname('edge.example.net')),
                   record(TYPE_A, ip('93.184.216.34'), qname('edge.example.net')),
                   record(TYPE_AAAA, bytes(16), qname('edge.example.net')),
                   record(TYPE_A, ip('93.184.216.35'), qname('edge.example.net'))]
        self.assertEqual(self.parse(query, make_answer(query, records)),
                         ['ADDRESSES', '93.184.216.34', '93.184.216.35'])

    def test_question_case_may_differ(self) -> None:
        query = make_query('api.github.com', 5)
        upper = make_query('API.GitHub.COM', 5)
        answer = make_answer(upper, [record(TYPE_A, ip('140.82.121.6'))])
        self.assertEqual(self.parse(query, answer), ['ADDRESSES', '140.82.121.6'])

    def test_foreign_packets(self) -> None:
        query = make_query('api.github.com', 0x0102)
        good = [record(TYPE_A, ip('140.82.121.6'))]
        other_id = make_answer(make_query('api.github.com', 0x0103), good)
        other_name = make_answer(make_query('api.github.org', 0x0102), good)
        not_reply = make_answer(query, good, flags=0x0100)
        two_questions = bytearray(make_answer(query, good))
        two_questions[5] = 2
        for packet in (other_id, other_name, not_reply, bytes(two_questions),
                       b'', b'\x01\x02', query[:11]):
            self.assertEqual(self.parse(query, packet), ['FOREIGN'], packet.hex())

    def test_refused_and_empty(self) -> None:
        query = make_query('no-such-host.example', 9)
        for rcode in (1, 2, 3, 5):
            self.assertEqual(self.parse(query, make_answer(query, [], rcode=rcode)),
                             ['REFUSED'])
        self.assertEqual(self.parse(query, make_answer(query, [])), ['EMPTY'])
        only_v6 = make_answer(query, [record(TYPE_AAAA, bytes(16))])
        self.assertEqual(self.parse(query, only_v6), ['EMPTY'])

    def test_stub_addresses_are_not_taken(self) -> None:
        """Сервер имён «закрытого» узла отдаёт 0.0.0.0 или 127.0.0.1: ответ есть,
        но подключаться не к чему — список остаётся пустым."""
        query = make_query('raw.githubusercontent.com', 3)
        for stub in ('0.0.0.0', '127.0.0.1'):
            answer = make_answer(query, [record(TYPE_A, ip(stub))])
            self.assertEqual(self.parse(query, answer), ['ADDRESSES'])
        mixed = make_answer(query, [record(TYPE_A, ip('0.0.0.0')),
                                    record(TYPE_A, ip(GITHUB[1]))])
        self.assertEqual(self.parse(query, mixed), ['ADDRESSES', GITHUB[1]])

    def test_repeats_and_overflow(self) -> None:
        query = make_query('many.example', 4)
        addresses = [f'198.51.100.{n}' for n in range(1, 13)]
        records = [record(TYPE_A, ip(a)) for a in addresses + addresses]
        self.assertEqual(self.parse(query, make_answer(query, records)),
                         ['ADDRESSES'] + addresses[:6])

    def test_wrong_record_sizes_are_skipped(self) -> None:
        query = make_query('odd.example', 4)
        records = [record(TYPE_A, b'\x01\x02\x03'),            # адрес из 3 байт
                   record(TYPE_A, b'\x01\x02\x03\x04\x05'),    # и из 5
                   record(TYPE_A, ip('198.51.100.7'))]
        self.assertEqual(self.parse(query, make_answer(query, records)),
                         ['ADDRESSES', '198.51.100.7'])

    def test_every_truncation(self) -> None:
        """Пакет, обрезанный в любом месте, не роняет разбор и не даёт адресов,
        которых в обрезке нет целиком."""
        query = make_query('raw.githubusercontent.com', 0x7777)
        records = [record(TYPE_CNAME, qname('cdn.example.net'))]
        records += [record(TYPE_A, ip(a), qname('cdn.example.net')) for a in GITHUB]
        full = make_answer(query, records)
        ends = []                       # где кончается каждая запись A
        offset = len(query) + len(records[0])
        for item in records[1:]:
            offset += len(item)
            ends.append(offset)
        results = self.parse_many(query, [full[:cut] for cut in range(len(full) + 1)])
        for cut, result in enumerate(results):
            whole = sum(1 for end in ends if end <= cut)
            if cut < len(query):
                self.assertEqual(result, ['FOREIGN'], cut)
            elif whole == 0:
                self.assertEqual(result, ['BROKEN'], cut)
            else:
                self.assertEqual(result, ['ADDRESSES'] + GITHUB[:whole], cut)
        self.assertEqual(results[-1], ['ADDRESSES'] + GITHUB)

    def test_lying_counts_and_lengths(self) -> None:
        query = make_query('liar.example', 0x4242)
        one = [record(TYPE_A, ip('198.51.100.9'))]
        more_than_sent = make_answer(query, one, count=50)
        self.assertEqual(self.parse(query, more_than_sent), ['ADDRESSES', '198.51.100.9'])
        huge_data = make_answer(query, [b'\xc0\x0c' + struct.pack('>HHIH', TYPE_A, 1, 60, 0xFFFF)])
        self.assertEqual(self.parse(query, huge_data), ['BROKEN'])
        # Имя из одних ссылок и метка, уходящая за край пакета.
        self.assertEqual(self.parse(query, make_answer(query, [b'\xc0'])), ['BROKEN'])
        self.assertEqual(self.parse(query, make_answer(query, [b'\x3f' + b'a' * 10])), ['BROKEN'])
        self.assertEqual(self.parse(query, make_answer(query, [b'\x80\x01\x02'])), ['BROKEN'])

    def test_random_garbage(self) -> None:
        """Мусор после верного заголовка и вопроса: любой итог, но без падения."""
        randomizer = random.Random(20261214)
        query = make_query('raw.githubusercontent.com', 0x5151)
        head = make_answer(query, [], count=0)[:len(query)]
        packets = []
        for _ in range(3000):
            count = randomizer.choice([0, 1, 2, 4, 9, 255, 65535])
            tail = bytes(randomizer.getrandbits(8)
                         for _ in range(randomizer.randrange(0, 120)))
            packets.append(head[:6] + struct.pack('>H', count) + head[8:] + tail)
        allowed = {'ADDRESSES', 'EMPTY', 'BROKEN'}
        for result in self.parse_many(query, packets):
            self.assertIn(result[0], allowed)
            self.assertLessEqual(len(result) - 1, 6)


if __name__ == '__main__':
    unittest.main()
