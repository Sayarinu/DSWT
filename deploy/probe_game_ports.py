#!/usr/bin/env python3
"""Check public IPv4 game listeners from outside the VPS, without a game account."""

import argparse
from http import HTTPStatus
import http.client
import re
import secrets
import socket
import struct
import sys


TIMEOUT = 5
DNS_TCP_FRAME_BYTES = 2
DNS_MAX_TTL = 300
GAME = b"pokemondpds\0"
QR_REPLY_MAGIC = b"\xfe\xfd"
QR_CHALLENGE = b"\x01"
QR_HEARTBEAT = b"\x03"
QR_AVAILABLE = b"\x09"
NAT_MAGIC = bytes.fromhex("fd fc 1e 66 6a b2")
NAT_V2 = b"\x02"
NAT_V4 = b"\x04"
NAT_INIT = b"\x00"
NAT_INIT_ACK = b"\x01"
NAT_ADDRESS_CHECK = b"\x0a"
NAT_ADDRESS_REPLY = b"\x0b"
# INIT fields select the game port, the first peer, and a shared socket.
NAT_SHARED_GAME_PORT = bytes((0, 0, 1))


def expect(valid, message):
    if not valid:
        raise ValueError(message)


def connect(address, port):
    with socket.create_connection((address, port), timeout=TIMEOUT):
        pass


def gp(address, port):
    with socket.create_connection((address, port), timeout=TIMEOUT) as sock, sock.makefile("rb") as stream:
        prefix = b"\\lc\\1\\challenge\\"
        expect(stream.read(len(prefix)) == prefix, "missing GP login challenge")


def exchange(sock, packet):
    sock.send(packet)
    return sock.recv(256)


def observed(sock, packed, check_source):
    address, port = struct.unpack("!4sH", packed)
    peer = socket.inet_ntoa(address), port
    local = sock.getsockname()
    if check_source:
        expect(peer == local, f"service saw {peer}, client bound {local}")
    return f"service saw {peer[0]}:{peer[1]} (client {local[0]}:{local[1]})"


def udp_probe(address, port, probe, check_source):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.settimeout(TIMEOUT)
        sock.connect((address, port))
        return probe(sock, check_source)


def qr2(sock, check_source):
    availability = exchange(sock, QR_AVAILABLE + bytes(4) + GAME)
    expect(availability == QR_REPLY_MAGIC + QR_AVAILABLE + bytes(4), "invalid availability reply")
    instance = secrets.token_bytes(4)
    challenge = exchange(sock, QR_HEARTBEAT + instance + b"gamename\0" + GAME + b"statechanged\x003\0\0")
    prefix = QR_REPLY_MAGIC + QR_CHALLENGE + instance
    expect(challenge.startswith(prefix)
           and re.fullmatch(rb"[0-9A-F]{30}\x00", challenge[len(prefix):]), "invalid QR2 challenge")
    return observed(sock, bytes.fromhex(challenge[-13:-1].decode("ascii")), check_source)


def natneg(sock, check_source):
    cookie = secrets.token_bytes(4)
    request = NAT_MAGIC + NAT_V2 + NAT_INIT + cookie + NAT_SHARED_GAME_PORT + bytes(6) + GAME
    expect(exchange(sock, request) == NAT_MAGIC + NAT_V2 + NAT_INIT_ACK + cookie + bytes(9), "invalid NATNEG INIT ack")
    # The v4 address check uses a mapping index (0..3) in the cookie field.
    mapping = bytes(4)
    reply = exchange(sock, NAT_MAGIC + NAT_V4 + NAT_ADDRESS_CHECK + mapping + bytes(9))
    prefix = NAT_MAGIC + NAT_V4 + NAT_ADDRESS_REPLY + mapping + bytes(3)
    expect(len(reply) == len(prefix) + 6 and reply.startswith(prefix), "invalid NATNEG address reply")
    return observed(sock, reply[len(prefix):], check_source)


def conntest(address, port, domain):
    conn = http.client.HTTPConnection(address, port, timeout=TIMEOUT)
    try:
        conn.request("GET", "/", headers={"Host": "conntest." + domain})
        response = conn.getresponse()
        expect(response.status == HTTPStatus.OK and response.read(4) == b"OK\n", "expected HTTP 200 and OK")
    finally:
        conn.close()


def dns_name(name):
    return b"".join(bytes((len(label),)) + label.encode("ascii") for label in name.rstrip(".").split(".")) + b"\0"


def dns_exchange(address, port, name, tcp):
    identifier = secrets.token_bytes(2)
    question = dns_name(name) + struct.pack("!HH", 1, 1)
    query = identifier + struct.pack("!HHHHH", 0x0100, 1, 0, 0, 0) + question
    if tcp:
        with socket.create_connection((address, port), timeout=TIMEOUT) as sock:
            sock.sendall(struct.pack("!H", len(query)) + query)
            framing = sock.recv(2)
            expect(len(framing) == DNS_TCP_FRAME_BYTES, "truncated DNS TCP length")
            size = struct.unpack("!H", framing)[0]
            reply = b""
            while len(reply) < size:
                chunk = sock.recv(size - len(reply))
                expect(bool(chunk), "truncated DNS TCP reply")
                reply += chunk
    else:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.settimeout(TIMEOUT)
            sock.connect((address, port))
            sock.send(query)
            reply = sock.recv(512)
    expect(len(reply) >= 12 + len(question) and reply[:2] == identifier, "invalid DNS response")
    flags, questions, answers = struct.unpack("!HHH", reply[2:8])
    expect(questions == 1 and reply[12:12 + len(question)] == question, "DNS response question mismatch")
    expect(not flags & 0x0080, "DNS recursion is available")
    rcode = flags & 15
    expected = 0 if name == "nas.nintendowifi.net" else (3 if name.endswith(".nintendowifi.net") else 5)
    expect(rcode == expected, f"unexpected DNS RCODE {rcode}, wanted {expected}")
    if rcode:
        expect(answers == 0, "negative DNS response contains answers")
        return f"{name} returned RCODE {rcode}"
    expect(answers == 1 and flags & 0x0400 and len(reply) == 12 + len(question) + 16,
           "supported DNS name did not return one authoritative A answer")
    answer = reply[-16:]
    expect(answer[:2] == b"\xc0\x0c" and answer[2:6] == struct.pack("!HH", 1, 1)
           and answer[10:12] == b"\0\4" and struct.unpack("!I", answer[6:10])[0] <= DNS_MAX_TTL,
           "invalid DNS A answer")
    return socket.inet_ntoa(answer[-4:])


def dns_probe(address, port, expected_address, tcp):
    found = dns_exchange(address, port, "nas.nintendowifi.net", tcp)
    expect(found == expected_address, f"retail DNS returned {found}, wanted {expected_address}")
    for name in ("absent.nintendowifi.net", "example.invalid"):
        dns_exchange(address, port, name, tcp)
    return f"NAS {found}; NXDOMAIN/REFUSED and no recursion"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host", help="VPS hostname or IPv4 address")
    parser.add_argument("--domain", default="dswt.sayarin.xyz", help="configured WFC domain for conntest")
    parser.add_argument("--retail-host", help="floating retail IPv4; defaults to host")
    parser.add_argument("--check-source", action="store_true",
                        help="require the observed UDP endpoints to match the sockets (use on a host without client-side NAT)")
    args = parser.parse_args()
    try:
        address = socket.gethostbyname(args.host)
    except OSError as error:
        parser.exit(1, f"{args.host}: {error}\n")
    try:
        retail_address = socket.gethostbyname(args.retail_host or args.host)
    except OSError as error:
        parser.exit(1, f"{args.retail_host}: {error}\n")
    failed = False
    game_ports = (
        (address, "GP TCP", 29900, gp, ()),
        (address, "GPSP TCP", 29901, connect, ()),
        (address, "QR2 UDP", 27900, udp_probe, (qr2, args.check_source)),
        (address, "browser TCP", 28910, connect, ()),
        (address, "NATNEG UDP", 27901, udp_probe, (natneg, args.check_source)),
        (address, "conntest TCP", 80, conntest, (args.domain,)),
        (retail_address, "retail conntest TCP", 80, conntest, ("nintendowifi.net",)),
        (retail_address, "DNS UDP", 53, dns_probe, (retail_address, False)),
        (retail_address, "DNS TCP", 53, dns_probe, (retail_address, True)),
    )
    for endpoint, service, port, check, arguments in game_ports:
        label = f"{service} {port}"
        try:
            detail = check(endpoint, port, *arguments)
            print(f"PASS {label}" + (f" — {detail}" if detail else ""))
        except (OSError, ValueError, http.client.HTTPException) as error:
            print(f"FAIL {label}: {error}", file=sys.stderr)
            failed = True
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
