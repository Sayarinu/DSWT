"""Two synthetic consoles using the retail QR2, browser and NATNEG wire formats."""

import base64
import contextlib
import os
import random
import select
import socket
import struct
import subprocess
import sys
import time
import unittest
import urllib.request


BINARY = sys.argv.pop(1) if __name__ == "__main__" else None
LOOPBACK = "127.0.0.1"
MAGIC = bytes.fromhex("fd fc 1e 66 6a b2")
INSTANCE = bytes.fromhex("13 00 14 15")
CHALLENGE = b"SimTest!"
GAMES = {2: (b"pokemondpds", b"1vTlwb"), 4: (b"syachi2ds", b"tXH2sN")}


def nts(value):
    return value + b"\0"


def endpoint(address):
    return socket.inet_aton(address[0]) + struct.pack("!H", address[1])


def unpack_endpoint(data):
    return socket.inet_ntoa(data[:4]), int.from_bytes(data[4:], "big")


def qr_proof(challenge, key):
    deck = list(range(256))
    j = 0
    for i in range(256):
        j = (j + deck[i] + key[i % len(key)]) % 256
        deck[i], deck[j] = deck[j], deck[i]
    x = y = 0
    encoded = bytearray()
    for byte in challenge:
        x = (x + 1 + byte) % 256
        y = (y + deck[x]) % 256
        deck[x], deck[y] = deck[y], deck[x]
        encoded.append(byte ^ deck[(deck[x] + deck[y]) % 256])
    return base64.b64encode(encoded + bytes(-len(encoded) % 3))


def read_exact(sock, n):
    result = bytearray()
    while len(result) < n:
        chunk = sock.recv(n - len(result))
        if not chunk:
            raise EOFError("browser closed before the end of its response")
        result.extend(chunk)
    return bytes(result)


class ListStream:
    def __init__(self, sock, game_key):
        self.socket = sock
        prefix_size = read_exact(sock, 1)[0] ^ 0xec
        read_exact(sock, prefix_size)
        salt = read_exact(sock, read_exact(sock, 1)[0] ^ 0xea)
        key = bytearray(CHALLENGE)
        for i, byte in enumerate(salt):
            key[i * game_key[i % len(game_key)] % len(key)] ^= key[i % len(key)] ^ byte
        cards = list(range(256))
        total = draws = 0
        for top in range(255, 0, -1):
            mask = (1 << top.bit_length()) - 1
            for attempt in range(12):
                # The key position continues across draws and shuffle rounds.
                total = (cards[total] + key[draws % len(key)]) % 256
                draws += 1
                if draws % len(key) == 0:
                    total = (total + len(key)) % 256
                pick = total & mask
                if attempt == 11:
                    pick %= top
                if pick <= top:
                    break
            cards[top], cards[pick] = cards[pick], cards[top]
        self.deck = cards
        self.rotor, self.ratchet, self.avalanche, self.plain, self.cipher = (cards[i] for i in (1, 3, 5, 7, total))

    def read(self, n):
        result = bytearray()
        d = self.deck
        for x in read_exact(self.socket, n):
            self.ratchet = (self.ratchet + d[self.rotor]) % 256
            self.rotor = (self.rotor + 1) % 256
            c, h, p, r = self.cipher, self.ratchet, self.plain, self.rotor
            saved = d[c]
            d[c] = d[h]
            d[h] = d[p]
            d[p] = d[r]
            d[r] = saved
            self.avalanche = (self.avalanche + d[saved]) % 256
            self.plain = x ^ d[(d[self.avalanche] + d[r]) % 256] ^ d[d[(d[p] + d[c] + d[h]) % 256]]
            self.cipher = x
            result.append(self.plain)
        return bytes(result)

    def text(self):
        value = bytearray()
        while len(value) <= 255:
            byte = self.read(1)
            if byte == b"\0":
                return bytes(value)
            value.extend(byte)
        raise ValueError("unterminated browser field")


def frame(body):
    return struct.pack("!H", 2 + len(body)) + body


DEFAULT_FIELDS = (b"dwc_pid", b"dwc_mver", b"localport")


def list_request(game, predicate, options=128, limit=6, requested=DEFAULT_FIELDS):
    names = b"".join(b"\\" + key for key in requested)
    return frame(b"\0\1\3" + struct.pack("<I", 0) + nts(game) * 2 + CHALLENGE + nts(predicate)
                 + nts(names) + struct.pack("!I", options)
                 + (bytes(4) if options & 8 else b"") + (struct.pack("<I", limit) if options & 128 else b""))


def nat_packet(version, kind, cookie, body):
    return MAGIC + bytes([version, kind]) + cookie + body


class MatchServiceTests(unittest.TestCase):
    def start(self, **settings):
        self.stack = self.enterContext(contextlib.ExitStack())
        with socket.socket() as reserve:
            reserve.bind((LOOPBACK, 0))
            self.metrics_port = reserve.getsockname()[1]
        env = {k: v for k, v in os.environ.items() if not k.startswith("WT_")}
        env.update(WT_METRICS_PORT=str(self.metrics_port), WT_MATCH_QR_PORT="0", WT_MATCH_NAT_PORT="0",
                   WT_MATCH_BROWSER_PORT="0", **settings)
        service = subprocess.Popen([BINARY], stdout=subprocess.PIPE, text=True, env=env)
        self.stack.callback(service.stdout.close)
        self.stack.callback(service.wait, 5)
        self.stack.callback(service.terminate)
        self.assertTrue(select.select([service.stdout], [], [], 5)[0], "service startup timeout")
        qr, nat, browser = map(int, service.stdout.readline().split()[1::2])
        self.qr, self.nat, self.browser = [(LOOPBACK, p) for p in (qr, nat, browser)]

    def udp(self, address=LOOPBACK):
        sock = self.stack.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
        sock.bind((address, 0))
        sock.settimeout(2)
        return sock

    def tcp(self, address=LOOPBACK):
        return self.stack.enter_context(socket.create_connection(self.browser, timeout=2, source_address=(address, 0)))

    def metric(self, line):
        deadline = time.monotonic() + 3
        while True:
            with urllib.request.urlopen(f"http://{LOOPBACK}:{self.metrics_port}/metrics", timeout=2) as res:
                metrics = res.read().decode().splitlines()
            if line in metrics or time.monotonic() >= deadline:
                self.assertIn(line, metrics)
                return
            time.sleep(0.04)

    def advertise(self, host, version, pid=b"728", extra=None):
        game, key = GAMES[version]
        host.sendto(b"\x09" + bytes(4) + nts(game), self.qr)
        self.assertEqual(host.recvfrom(64), (bytes.fromhex("fe fd 09 00 00 00 00"), self.qr))
        fields = {b"gamename": game, b"statechanged": b"3", b"dwc_pid": pid, b"dwc_mver": b"3" if version == 2 else b"90",
                  b"natneg": b"1", b"localip0": b"10.0.0.2", b"localport": b"51111", b"publicport": b"1"}
        if extra:
            fields.update(extra)
        heartbeat = b"\3" + INSTANCE + b"".join(nts(k) + nts(v) for k, v in fields.items()) + bytes(7)
        host.sendto(heartbeat, self.qr)
        challenge = host.recv(128)
        self.assertEqual(challenge[:7], b"\xfe\xfd\1" + INSTANCE)
        self.assertEqual(challenge[-13:], nts(endpoint(host.getsockname()).hex().upper().encode()))
        host.sendto(b"\1" + INSTANCE + nts(qr_proof(challenge[7:-1], key)), self.qr)
        self.assertEqual(host.recv(128), b"\xfe\xfd\x0a" + INSTANCE)

    def query(self, sock, version, predicate, limit=6, requested=DEFAULT_FIELDS):
        game, key = GAMES[version]
        request = list_request(game, predicate, options=128 | 8, limit=limit, requested=requested)
        sock.sendall(request[:1])
        sock.sendall(request[1:])
        stream = ListStream(sock, key)
        self.assertEqual(stream.read(4), socket.inet_aton(sock.getsockname()[0]))
        stream.read(2)
        names = []
        for _ in range(stream.read(1)[0]):
            self.assertEqual(stream.read(1), b"\0")
            names.append(stream.text())
        self.assertEqual(names, list(requested))
        self.assertEqual(stream.read(1), b"\0")
        records = []
        while len(records) <= limit:
            flags, ip = stream.read(1)[0], stream.read(4)
            if ip == b"\xff" * 4:
                return records
            self.assertEqual(flags, 0x76)
            public = unpack_endpoint(ip + stream.read(2))
            self.assertEqual(unpack_endpoint(stream.read(6)), ("10.0.0.2", 51111))
            values = {}
            for name in names:
                self.assertEqual(stream.read(1), b"\xff")
                values[name] = stream.text()
            records.append((public, values))
        self.fail("response exceeded requested result limit")

    def negotiate(self, version, cookie, games, failure=False):
        controls = [self.udp(sock.getsockname()[0]) for sock in games]
        pkt = lambda kind, body: nat_packet(version, kind, cookie, body)
        if version == 4:
            for index, sock in enumerate(controls):
                body = bytes([index, 0]) + b"test"
                sock.sendto(pkt(15, body), self.nat)
                ack = sock.recv(128)
                self.assertEqual(ack, pkt(16, bytes([index, 1 + index]) + b"test"))
            self.assertEqual(controls[0].recv(128), pkt(16, b"\0\2test"))
        for index in range(2):
            for slot in range(3 if version == 2 else 4):
                sock = games[index] if slot == 0 else controls[index]
                body = bytes([slot, index, 1]) + endpoint(("10.0.0.2", 123)) + nts(GAMES[version][0])
                sock.sendto(pkt(0, body), self.nat)
                self.assertEqual(sock.recv(128), pkt(1, bytes([slot, index]) + bytes(7)))
                if slot == 1:
                    probe, source = sock.recvfrom(128)
                    self.assertEqual(probe, pkt(2, bytes([slot, index]) + bytes(7)))
                    self.assertNotEqual(source[1], self.nat[1])
                    sock.sendto(pkt(3, probe[12:]), source)
        for index, sock in enumerate(controls):
            connect = sock.recv(128)
            peer = games[1 - index].getsockname()
            self.assertEqual(connect, pkt(5, endpoint(peer) + bytes(2)))
            sock.sendto(pkt(6, bytes([0, index]) + bytes(7)), self.nat)
            if not failure:
                games[index].sendto(pkt(7, endpoint(peer) + bytes(2)), unpack_endpoint(connect[12:18]))
        if not failure:
            for index, sock in enumerate(games):
                self.assertEqual(sock.recvfrom(128), (pkt(7, endpoint(sock.getsockname()) + bytes(2)),
                                                      games[1 - index].getsockname()))
        if version == 4:
            for index, sock in enumerate(controls):
                body = bytes([0, index, int(not failure)]) + bytes(8) + nts(GAMES[4][0]).ljust(50, b"\0")
                for _ in range(2):  # the result counter must survive a lost REPORT_ACK
                    sock.sendto(pkt(13, body), self.nat)
                    self.assertEqual(sock.recv(128), pkt(14, bytes([0, index]) + bytes(7)))

    def journey(self, version):
        self.start()
        host, guest = self.udp(), self.udp("127.0.0.2")
        self.advertise(host, version)
        browser = self.tcp(guest.getsockname()[0])
        self.assertEqual(self.query(browser, version, b"dwc_pid = 729"), [])
        [(address, values)] = self.query(browser, version, b"dwc_pid = 728")
        self.assertEqual(values[b"dwc_mver"], b"3" if version == 2 else b"90")
        self.assertEqual(values[b"dwc_pid"], b"728")
        self.assertEqual(address, host.getsockname())
        cookie = b"\x01\x00\x03\x04"
        browser.sendall(frame(b"\2" + endpoint(address) + MAGIC + cookie))
        message = host.recv(128)
        self.assertEqual(message[:7], b"\xfe\xfd\6" + INSTANCE)
        self.assertEqual(message[11:], MAGIC + cookie)
        host.sendto(b"\7" + INSTANCE + message[7:11], self.qr)
        self.negotiate(version, message[-4:], [guest, host])
        self.metric("dswt_match_nat_success_total 1")
        self.metric("dswt_match_browser_queries_total 2")
        self.metric("dswt_match_sessions_advertised 1")
        game = GAMES[version][0]
        host.sendto(b"\3" + INSTANCE + b"gamename\0" + nts(game) + b"statechanged\x00" + b"2\0\0", self.qr)
        self.metric("dswt_match_sessions_advertised 0")
        self.assertEqual(self.query(browser, version, b"dwc_pid=728"), [])

    def test_two_consoles_gen_iv(self):
        self.journey(2)

    def test_two_consoles_gen_v(self):
        self.journey(4)

    def test_platinum_plaza_composite_key(self):
        self.start()
        host = self.udp()
        lobby = b"1234567890123456789"
        composite = b"ppw_lobby = '" + lobby + b"'"
        self.assertGreater(len(composite), 32)
        fields = {b"ppw_lobby": lobby, composite: composite}
        self.advertise(host, 2, extra=fields)
        self.metric("dswt_match_sessions_advertised 1")
        self.assertEqual(self.query(self.tcp(), 2, composite, requested=tuple(fields)),
                         [(host.getsockname(), fields)])

    def test_browser_slots_are_shared_across_source_addresses(self):
        self.start()
        held = [self.tcp() for _ in range(4)]
        for sock in held:
            self.assertEqual(self.query(sock, 2, b""), [])
        with self.tcp() as excess:
            self.assertEqual(excess.recv(1), b"")
        self.assertEqual(self.query(self.tcp("127.0.0.2"), 2, b""), [])
        held.pop().close()
        deadline = time.monotonic() + 2
        while True:
            try:
                with self.tcp() as replacement:
                    self.assertEqual(self.query(replacement, 2, b""), [])
                break
            except (EOFError, ConnectionError):
                if time.monotonic() >= deadline:
                    raise
                time.sleep(0.01)

    def test_result_limit_and_game_namespace(self):
        self.start()
        host, other = self.udp(), self.udp()
        self.advertise(host, 4)
        self.advertise(other, 4, pid=b"729")
        browser = self.tcp()
        self.assertEqual(len(self.query(browser, 4, b"", limit=1)), 1)
        self.assertEqual(self.query(browser, 4, b"", limit=0), [])
        self.assertEqual(self.query(browser, 2, b""), [])
        self.assertEqual({ep for ep, _ in self.query(browser, 4, b"")},
                         {host.getsockname(), other.getsockname()})

    def test_v4_failed_report_counted_once(self):
        self.start()
        self.negotiate(4, b"fail", [self.udp(), self.udp()], failure=True)
        self.metric('dswt_match_nat_failures_total{reason="peer_failure"} 1')
        self.metric("dswt_match_nat_success_total 0")

    def test_v4_address_and_reachability_detection(self):
        self.start(WT_MATCH_PROBE_ADDRESS="127.0.0.2")
        sock = self.udp()
        cookie = bytes(4)
        sock.sendto(nat_packet(4, 10, cookie, bytes(9)), self.nat)
        self.assertEqual(sock.recv(128), nat_packet(4, 11, cookie, bytes(3) + endpoint(sock.getsockname())))
        probes = {}
        for slot in (1, 2, 3):
            sock.sendto(nat_packet(4, 12, cookie, bytes([slot]) + bytes(8)), self.nat)
            data, sender = sock.recvfrom(128)
            self.assertEqual(data, nat_packet(4, 2, cookie, bytes([slot]) + bytes(8)))
            probes[slot] = sender
        self.assertFalse(select.select([sock], [], [], 0.1)[0])
        self.assertEqual(probes[1], self.nat)
        self.assertEqual(probes[2], ("127.0.0.2", self.nat[1]))
        self.assertNotEqual(probes[3][1], self.nat[1])

    def test_malformed_traffic_and_incomplete_streams(self):
        self.start(WT_MATCH_RATE="1024")
        sock = self.udp()
        rng = random.Random(949)
        for n in range(128):
            data = rng.randbytes(n)
            sock.sendto(bytes([3]) + INSTANCE + data, self.qr)
            sock.sendto(nat_packet(4, n % 17, b"fuzz", data), self.nat)
        sock.sendto(bytes(1600), self.qr)
        for data in [bytes(2), b"\xff\xff", frame(b"\2" + bytes(6)), frame(b"\0\1\3abc"),
                     list_request(GAMES[2][0], b"(" * 100 + b"a=2" + b")" * 100)]:
            with self.tcp() as browser:
                browser.sendall(data)
                self.assertEqual(browser.recv(1), b"")
        with self.tcp() as browser:
            browser.sendall(b"\x00")
        self.advertise(sock, 4)
        self.assertEqual(len(self.query(self.tcp(), 4, b"dwc_pid=728")), 1)

    def test_forward_on_a_fresh_browser_connection(self):
        self.start()
        host = self.udp()
        self.advertise(host, 4)
        browser = self.tcp()
        game, key = GAMES[4]
        data = b"reservation\0data"
        forward = frame(b"\2" + endpoint(host.getsockname()) + data)
        browser.sendall(list_request(game, b"", options=2) + forward)
        self.assertEqual(ListStream(browser, key).read(6), socket.inet_aton(LOOPBACK) + bytes(2))
        self.assertEqual(host.recv(128)[11:], data)

    def test_connection_and_per_ip_limits(self):
        self.start(WT_MATCH_CONNECTIONS="1", WT_MATCH_RATE="4")
        held = self.tcp()
        held.sendall(b"\0")
        with self.tcp() as second:
            self.assertEqual(second.recv(1), b"")
        sender = self.udp("127.0.0.2")
        request = b"\x09" + bytes(4) + nts(GAMES[2][0])
        for _ in range(4):
            sender.sendto(request, self.qr)
            self.assertEqual(sender.recv(64)[:3], b"\xfe\xfd\x09")
        sender.sendto(request, self.qr)
        other = self.udp("127.0.0.3")
        other.sendto(request, self.qr)
        self.assertEqual(other.recv(64)[:3], b"\xfe\xfd\x09")
        self.assertFalse(select.select([sender], [], [], 0.1)[0])


if __name__ == "__main__":
    unittest.main(verbosity=2)
