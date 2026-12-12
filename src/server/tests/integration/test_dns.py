"""Exercise the authoritative DNS process with independent UDP and TCP clients."""

import contextlib
import os
import random
import re
import selectors
import socket
import struct
import subprocess
import sys
import time
import unittest
import urllib.request


BINARY = sys.argv.pop(1) if __name__ == "__main__" else None
LOOPBACK = "127.0.0.1"
TARGET = "192.0.2.45"
NAMES = (
    "conntest.nintendowifi.net",
    "nas.nintendowifi.net",
    "gamestats2.gs.nintendowifi.net",
    "gpcm.gs.nintendowifi.net",
    "gpsp.gs.nintendowifi.net",
    "pkvldtprod.nintendo.co.jp",
    "pokemondpds.available.gs.nintendowifi.net",
    "pokemondpds.master.gs.nintendowifi.net",
    "pokemondpds.ms4.gs.nintendowifi.net",
    "pokemondpds.natneg1.gs.nintendowifi.net",
    "pokemondpds.natneg2.gs.nintendowifi.net",
    "syachi2ds.available.gs.nintendowifi.net",
    "syachi2ds.master.gs.nintendowifi.net",
    "syachi2ds.ms10.gs.nintendowifi.net",
    "syachi2ds.natneg1.gs.nintendowifi.net",
    "syachi2ds.natneg2.gs.nintendowifi.net",
    "syachi2ds.natneg3.gs.nintendowifi.net",
)


def encode_name(name):
    return b"".join(bytes([len(label)]) + label.encode("ascii") for label in name.split(".")) + b"\0"


def make_query(identifier, name, qtype=1, qclass=1):
    return struct.pack("!HHHHHH", identifier, 0x0100, 1, 0, 0, 0) + encode_name(name) + struct.pack("!HH", qtype, qclass)


def read_exact(sock, size):
    data = bytearray()
    while len(data) < size:
        chunk = sock.recv(size - len(data))
        if not chunk:
            raise EOFError("DNS closed before a complete response")
        data.extend(chunk)
    return bytes(data)


def counts(packet):
    return struct.unpack("!HHHH", packet[4:12])


class DnsServiceTests(unittest.TestCase):
    def setUp(self):
        self.random = random.Random(1142)
        self.process = None
        self.udp_socket = None

    def environment(self, **overrides):
        env = {key: value for key, value in os.environ.items() if not key.startswith("WT_")}
        env.update(WT_DNS_ADDRESS=LOOPBACK, WT_DNS_PORT="0", WT_DNS_IPV4=TARGET,
                   WT_DNS_QUERIES_PER_SECOND="128", WT_METRICS_PORT=str(self.metrics_port))
        env.update(overrides)
        return env

    def start(self, **overrides):
        with socket.socket() as reservation:
            reservation.bind((LOOPBACK, 0))
            self.metrics_port = reservation.getsockname()[1]
        self.process = subprocess.Popen([BINARY], env=self.environment(**overrides), stdout=subprocess.PIPE,
                                        stderr=subprocess.PIPE, text=True)
        self.addCleanup(self.stop)
        with selectors.DefaultSelector() as selector:
            selector.register(self.process.stdout, selectors.EVENT_READ)
            self.assertTrue(selector.select(timeout=5), "DNS startup timed out")
            line = self.process.stdout.readline()
        match = re.fullmatch(r"DNS listening on (\d+)\n", line)
        self.assertIsNotNone(match, line)
        self.port = int(match.group(1))
        self.server = (LOOPBACK, self.port)
        self.udp_socket = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp_socket.settimeout(2)
        self.addCleanup(self.udp_socket.close)

    def stop(self):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.assertEqual(self.process.wait(timeout=5), 0)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
                self.fail("DNS did not shut down")
        self.process.stdout.close()
        self.process.stderr.close()

    def query(self, name="nas.nintendowifi.net", **kwargs):
        return make_query(self.random.randrange(65536), name, **kwargs)

    def udp(self, query):
        self.udp_socket.sendto(query, self.server)
        packet, peer = self.udp_socket.recvfrom(1024)
        self.assertEqual(peer, self.server)
        return packet

    def tcp(self, query, fragmented=False, expect_close=False):
        with socket.create_connection(self.server, timeout=2) as sock:
            frame = struct.pack("!H", len(query)) + query
            if fragmented:
                sock.sendall(frame[:1])
                sock.sendall(frame[1:5])
                sock.sendall(frame[5:])
            else:
                sock.sendall(frame)
            size = struct.unpack("!H", read_exact(sock, 2))[0]
            packet = read_exact(sock, size)
            if expect_close:
                self.assertEqual(sock.recv(1), b"")
            return packet

    def assert_answer(self, packet, query):
        self.assertLessEqual(len(packet), 512)
        identifier, flags = struct.unpack("!HH", packet[:4])
        self.assertEqual(identifier, struct.unpack("!H", query[:2])[0])
        self.assertEqual(flags & 0x800F, 0x8000)
        self.assertTrue(flags & 0x0400)
        self.assertFalse(flags & 0x0080)
        self.assertEqual(counts(packet), (1, 1, 0, 0))
        self.assertEqual(packet[12:len(query)], query[12:])
        answer = packet[len(query):]
        self.assertEqual(len(answer), 16)
        name, qtype, qclass, ttl, length, address = struct.unpack("!HHHIH4s", answer)
        self.assertEqual((name, qtype, qclass, length), (0xC00C, 1, 1, 4))
        self.assertGreater(ttl, 0)
        self.assertEqual(socket.inet_ntoa(address), TARGET)

    def assert_status(self, packet, query, rcode, *, question=True, authoritative=False):
        self.assertEqual(struct.unpack("!H", packet[:2])[0], struct.unpack("!H", query[:2])[0])
        flags = struct.unpack("!H", packet[2:4])[0]
        self.assertEqual(flags & 0x800F, 0x8000 | rcode)
        self.assertEqual(bool(flags & 0x0400), authoritative)
        self.assertEqual(counts(packet), (1 if question else 0, 0, 0, 0))
        self.assertEqual(len(packet), len(query) if question else 12)
        if question:
            self.assertEqual(packet[12:], query[12:])

    def metrics(self):
        with urllib.request.urlopen(f"http://{LOOPBACK}:{self.metrics_port}/metrics", timeout=2) as response:
            self.assertEqual(response.status, 200)
            return response.read().decode()

    def metric(self, text, name, transport, result=None):
        labels = f'transport="{transport}"'
        if result is not None:
            labels += f',result="{result}"'
        prefix = f"{name}{{{labels}}} "
        values = [int(line[len(prefix):]) for line in text.splitlines() if line.startswith(prefix)]
        self.assertEqual(len(values), 1, prefix)
        return values[0]

    def test_every_required_hostname_over_udp_and_metrics(self):
        self.start()
        for index, name in enumerate(NAMES):
            mixed = "".join(c.upper() if (i + index) % 2 else c for i, c in enumerate(name))
            with self.subTest(name=name):
                query = self.query(mixed)
                self.assert_answer(self.udp(query), query)
        text = self.metrics()
        self.assertEqual(self.metric(text, "dswt_dns_queries_total", "udp", "answer"), len(NAMES))
        self.assertNotIn("peer=", text)
        self.assertNotIn("name=", text)
        self.assertNotIn("nintendowifi", text)

    def test_tcp_shares_port_accepts_fragmentation_and_closes_after_one_response(self):
        self.start()
        query = self.query("GaMeStAtS2.Gs.NiNtEnDoWiFi.NeT")
        self.assert_answer(self.tcp(query, fragmented=True, expect_close=True), query)

    def test_no_data_nxdomain_and_refused_are_scoped(self):
        self.start()
        for query in (self.query(qtype=28), self.query(qclass=3)):
            self.assert_status(self.udp(query), query, 0, authoritative=True)
        for name in ("unknown.nintendowifi.net", "nintendowifi.net", "unknown.nintendo.co.jp",
                     "nintendo.co.jp", "pokemondpds.natneg3.gs.nintendowifi.net"):
            query = self.query(name)
            with self.subTest(name=name):
                self.assert_status(self.udp(query), query, 3, authoritative=True)
        for name in ("example.com", "nintendowifi.net.example", "prefixnintendowifi.net"):
            query = self.query(name)
            with self.subTest(name=name):
                self.assert_status(self.udp(query), query, 5)
        query = self.query("pkvldtprod.nintendo.co.jp", qtype=28)
        self.assert_status(self.tcp(query), query, 0, authoritative=True)

    def test_malformed_udp_and_tcp_queries_and_service_survival(self):
        self.start()
        trailing = self.query() + b"junk"
        multiple = bytearray(self.query())
        multiple[5] = 2
        opcode = bytearray(self.query())
        opcode[2] = 0x10
        loop = struct.pack("!HHHHHH", self.random.randrange(65536), 0x0100, 1, 0, 0, 0) + b"\xc0\x0c" + struct.pack("!HH", 1, 1)
        escaped = bytearray(loop)
        escaped[12:14] = b"\xc0\xff"
        short = struct.pack("!H", self.random.randrange(65536))
        for query, rcode in ((trailing, 1), (bytes(multiple), 1), (bytes(opcode), 4), (loop, 1), (bytes(escaped), 1), (short, 1)):
            with self.subTest(rcode=rcode, query=query.hex()):
                self.assert_status(self.udp(query), query, rcode, question=False)
        self.assert_status(self.tcp(trailing), trailing, 1, question=False)
        with socket.create_connection(self.server, timeout=2) as sock:
            sock.sendall(struct.pack("!H", 513))
            self.assertEqual(sock.recv(1), b"")
        self.udp_socket.sendto(b"\x01", self.server)
        self.udp_socket.settimeout(0.15)
        with self.assertRaises(socket.timeout):
            self.udp_socket.recv(1024)
        self.udp_socket.settimeout(2)
        query = self.query()
        self.assert_answer(self.udp(query), query)

    def test_rate_limits_cover_both_transports_and_have_bounded_metrics(self):
        self.start(WT_DNS_QUERIES_PER_SECOND="1")
        queries = [self.query() for _ in range(12)]
        for query in queries:
            self.udp_socket.sendto(query, self.server)
        replies = [self.udp_socket.recvfrom(1024)[0] for _ in queries]
        self.assertIn(0, [struct.unpack("!H", reply[2:4])[0] & 15 for reply in replies])
        self.assertIn(5, [struct.unpack("!H", reply[2:4])[0] & 15 for reply in replies])
        tcp_replies = [self.tcp(self.query()) for _ in range(12)]
        self.assertIn(5, [struct.unpack("!H", reply[2:4])[0] & 15 for reply in tcp_replies])
        text = self.metrics()
        for transport in ("udp", "tcp"):
            limited = self.metric(text, "dswt_dns_rate_limited_total", transport)
            self.assertGreater(limited, 0)
            self.assertEqual(self.metric(text, "dswt_dns_queries_total", transport, "rate_limited"), limited)
        self.assertNotIn("peer=", text)
        self.assertNotIn("name=", text)
        self.assertNotIn("nintendowifi", text)

    def test_global_rate_limit_admits_independent_networks(self):
        self.start(WT_DNS_QUERIES_PER_SECOND="1")
        with contextlib.ExitStack() as stack:
            clients = []
            for index in range(96):
                sock = stack.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
                sock.bind((f"127.0.0.{index + 1}", 0))
                sock.settimeout(2)
                query = self.query()
                sock.sendto(query, self.server)
                clients.append((sock, query))
            replies = [sock.recvfrom(1024)[0] for sock, _ in clients]
        rcodes = [struct.unpack("!H", reply[2:4])[0] & 15 for reply in replies]
        self.assertIn(0, rcodes)
        self.assertIn(5, rcodes)

    def test_tcp_connections_are_bounded_per_network(self):
        self.start()
        with contextlib.ExitStack() as stack:
            held = [stack.enter_context(socket.create_connection(self.server, timeout=2)) for _ in range(8)]
            self.assertEqual(len(held), 8)
            with socket.create_connection(self.server, timeout=2) as excess:
                self.assertEqual(excess.recv(1), b"")
            query = self.query()
            self.assert_answer(self.udp(query), query)

    def test_tcp_partial_header_times_out(self):
        self.start()
        with socket.create_connection(self.server, timeout=2) as sock:
            sock.settimeout(7)
            sock.sendall(b"\x00")
            started = time.monotonic()
            self.assertEqual(sock.recv(1), b"")
            elapsed = time.monotonic() - started
            self.assertGreaterEqual(elapsed, 4)
            self.assertLess(elapsed, 7)
        query = self.query()
        self.assert_answer(self.udp(query), query)

    def test_target_address_is_required(self):
        with socket.socket() as reservation:
            reservation.bind((LOOPBACK, 0))
            self.metrics_port = reservation.getsockname()[1]
        env = self.environment()
        del env["WT_DNS_IPV4"]
        result = subprocess.run([BINARY], env=env, capture_output=True, timeout=5)
        self.assertEqual(result.returncode, 1)
        self.assertIn(b"WT_DNS_IPV4 is required", result.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
