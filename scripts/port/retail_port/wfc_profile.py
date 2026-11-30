"""Build-time domain for the retail Wi-Fi services."""

import ipaddress
import os
import re
from typing import NamedTuple


STOCK_DOMAIN = b"nintendowifi.net"
TEST_DOMAIN = "wfc.dswt.invalid"
RELEASE_DOMAIN = "dswt.sayarin.xyz"
RESERVED_ENDPOINT_SUFFIXES = ("localhost", "local", "test", "example", "invalid", "internal", "lan", "home.arpa", "onion")
RESERVED = (*RESERVED_ENDPOINT_SUFFIXES, "example.com", "example.net", "example.org", STOCK_DOMAIN.decode())
MAX_CONNECTION_HEADER = 4 * 1024


class Profile(NamedTuple):
    domain: bytes
    release: bool = False


def is_production_endpoint(hostname, ipv4):
    hostname = hostname.lower().rstrip(".")
    return (ipaddress.IPv4Address(ipv4).is_global and
            not any(hostname == suffix or hostname.endswith("." + suffix) for suffix in RESERVED_ENDPOINT_SUFFIXES))


def production_header(path):
    # Retail ports consume the same generated header as the game, even in a later shell.
    with path.open(encoding="ascii") as stream:
        data = stream.read(MAX_CONNECTION_HEADER + 1)
    hostname = re.search(r'^#define WONDER_TRADE_HOSTNAME "([^"\r\n]+)"$', data, re.M)
    ipv4 = re.search(r"^#define WONDER_TRADE_IPV4 0x([0-9a-fA-F]{8})UL$", data, re.M)
    if len(data) > MAX_CONNECTION_HEADER or not hostname or not ipv4:
        raise ValueError(f"Invalid generated Wonder Trade connection header: {path}")
    return is_production_endpoint(hostname[1], int(ipv4[1], 16))


def configuration(release=False, *, connection_header=None):
    mode = os.environ.get("DSWT_WFC_RELEASE")
    if mode not in (None, "0", "1"):
        raise ValueError("DSWT_WFC_RELEASE must be 0 or 1")
    if not release:
        if mode is not None:
            release = mode == "1"
        elif connection_header is not None:
            release = production_header(connection_header)
    domain = os.environ.get("DSWT_WFC_DOMAIN", RELEASE_DOMAIN if release else TEST_DOMAIN).lower()
    label = r"[a-z0-9](?:[a-z0-9-]*[a-z0-9])?"
    if (len(domain) > len(STOCK_DOMAIN) or not re.fullmatch(rf"(?:{label}\.)+[a-z]+", domain)
            or domain == STOCK_DOMAIN.decode()):
        raise ValueError("DSWT_WFC_DOMAIN must be a DNS suffix of at most 16 characters")
    if release and any(domain == suffix or domain.endswith("." + suffix) for suffix in RESERVED):
        raise ValueError("Release WFC domain is a placeholder")
    return Profile(domain.encode(), release)
