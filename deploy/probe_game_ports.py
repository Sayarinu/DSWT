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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("host", help="VPS hostname or IPv4 address")
    parser.add_argument("--domain", default="dswt.sayarin.xyz", help="configured WFC domain for conntest")
    parser.add_argument("--check-source", action="store_true",
                        help="require the observed UDP endpoints to match the sockets (use on a host without client-side NAT)")
    args = parser.parse_args()
    try:
        address = socket.gethostbyname(args.host)
    except OSError as error:
        parser.exit(1, f"{args.host}: {error}\n")
    failed = False
    game_ports = (
        ("GP TCP", 29900, gp, ()),
        ("GPSP TCP", 29901, connect, ()),
        ("QR2 UDP", 27900, udp_probe, (qr2, args.check_source)),
        ("browser TCP", 28910, connect, ()),
        ("NATNEG UDP", 27901, udp_probe, (natneg, args.check_source)),
        ("conntest TCP", 80, conntest, (args.domain,)),
    )
    for service, port, check, arguments in game_ports:
        label = f"{service} {port}"
        try:
            detail = check(address, port, *arguments)
            print(f"PASS {label}" + (f" — {detail}" if detail else ""))
        except (OSError, ValueError, http.client.HTTPException) as error:
            print(f"FAIL {label}: {error}", file=sys.stderr)
            failed = True
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
