"""Two independent retail wire clients through the production HTTP and backend binaries."""

import base64
import hashlib
import hmac
import http.client
import itertools
import os
from pathlib import Path
import re
import selectors
import socket
import struct
import subprocess
import sys
import threading
import time
import unittest

from test_ledger import LedgerFixture
from test_wfc import CARTRIDGE_NAS, NAS_HOST, WfcClient, command

SALT = {4: b"sAdeqWo3voLeC5r16DYv", 5: b"HZEdGCzcGGLvguqUEKQN"}
HOST = "gamestats2.gs.dswt.sayarin.xyz"
VALIDATION_HOST = "vld.dswt.sayarin.xyz"
CHECK_PATH = "/pokemon/validate"
CHECK_DENIED = struct.pack(">BI", 0, 1) + bytes(128)
KEY = bytes(range(32))
OK = b"\x01\x00"
EMPTY = b"\x05\x00"
LISTED = b"\x04\x00"
REFUSED = b"\x08\x00"


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def metrics(port):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    try:
        conn.request("GET", "/metrics")
        response = conn.getresponse()
        if response.status != 200:
            raise AssertionError("metrics listener unavailable")
        return response.read().decode()
    finally:
        conn.close()


def encode(gen, player, data):
    clear = struct.pack("<I", player)
    if gen == 5:
        clear += struct.pack("<I", len(data))
    clear += data
    total = sum(clear)
    if gen == 4:
        mask = 0x4A3B2C1D
        seed = total | total << 16
        stream = bytearray()
        for byte in clear:
            seed = (69 * seed + 4369) % (1 << 31)
            stream.append(byte ^ ((seed >> 16) & 255))
        clear = stream
    else:
        mask = 0x2DB842B2
    return base64.urlsafe_b64encode(struct.pack(">I", total ^ mask) + clear).decode()


def crypt(data, seed):
    for i in range(0, len(data), 2):
        seed = (0x41C64E6D * seed + 0x6073) & 0xFFFFFFFF
        word = struct.unpack_from("<H", data, i)[0] ^ (seed >> 16)
        struct.pack_into("<H", data, i, word)
    return data


def listing(gen, species, wanted, version=None):
    personality = 0x12000 + species
    blocks = bytearray(128)
    struct.pack_into("<H", blocks, 0, species)
    blocks[0x78 - 8] = gen
    checksum = sum(struct.unpack("<64H", blocks)) & 65535
    order = list(itertools.permutations(range(4)))[((personality >> 13) & 31) % 24]
    shuffled = bytearray().join(blocks[i * 32 : (i + 1) * 32] for i in order)
    core = struct.pack("<IHH", personality, 0, checksum) + crypt(shuffled, checksum)
    party = bytearray((236 if gen == 4 else 220) - len(core))
    party[4] = 25
    result = bytearray(292 if gen == 4 else 296)
    result[: 136 + len(party)] = core + crypt(party, personality)
    struct.pack_into("<HBBHBBB", result, 236, species, 1, 25, wanted, 3, 0, 0)
    result[0x122 if gen == 4 else 0x124] = version or (12 if gen == 4 else 23)
    return bytes(result)


def upload(gen, record, target=None, receipt=bytes(128)):
    if gen == 4:
        return record if target is None else record + struct.pack("<I", target)
    return record + struct.pack("<I", target or 0) + receipt + struct.pack("<I", len(receipt))


class Retail(WfcClient, LedgerFixture):
    @classmethod
    def start(cls):
        # PostgreSQL's real archiver advances pg_stat_archiver. A sentinel lets
        # the test hold the archive across a save checkpoint.
        archive = cls.root / "archive"
        archive.mkdir(exist_ok=True)
        with (cls.data / "postgresql.auto.conf").open("a") as settings:
            settings.write(
                f"\narchive_mode=on\narchive_command='while test -e {archive}/hold; do sleep 0.1; done; cp %p {archive}/%f'\n"
            )
        super().start()

    def launch(self, binary, pattern, **settings):
        process = subprocess.Popen(
            [binary],
            env=dict(self.env, PGDATABASE=self.database, **settings),
            stdout=subprocess.PIPE,
            stderr=self.log,
            text=True,
        )

        def stop():
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=8)
            process.stdout.close()

        self.addCleanup(stop)
        with selectors.DefaultSelector() as select:
            select.register(process.stdout, selectors.EVENT_READ)
            self.assertTrue(select.select(10), "listener startup timeout")
            line = process.stdout.readline()
        match = re.fullmatch(pattern, line.strip())
        self.assertIsNotNone(match, line)
        return process, int(match[1])

    def setUp(self):
        super().setUp()
        # Start each visit with a healthy archive, including after the held-archive case.
        segment = self.sql("SELECT pg_walfile_name(pg_current_wal_insert_lsn())")
        self.sql("SELECT pg_switch_wal()")
        deadline = time.monotonic() + 15
        while self.sql("SELECT last_archived_wal FROM pg_stat_archiver") < segment:
            self.assertLess(time.monotonic(), deadline, "archive did not cover migrations")
            time.sleep(0.05)
        self.log = (self.root / f"{self.database}.log").open("w+")
        self.addCleanup(self.log.close)
        _, self.validator = self.launch(self.validator_binary, r"Validator (\d+)")
        self.gts_port = free_port()
        self.start_backend()
        self.start_gateway()
        self.launch_wfc(WT_GTS_PORT=str(self.gts_port))
        self.tokens, self.accounts, self.saves = {}, {}, {}
        self.owner = int(self.login(self.ticket())[1]["profileid"])
        self.searcher = int(self.login(self.ticket("ADAJ7654321"), source="127.0.0.2")[1]["profileid"])
        self.sources = {self.owner: "127.0.0.1", self.searcher: "127.0.0.2"}

    def start_backend(self, workers=2):
        self.backend_metrics = free_port()
        self.backend, self.backend_port = self.launch(
            self.backend_binary,
            r"Trade backend listening on loopback port (\d+)",
            WT_BACKEND_ADDRESS="127.0.0.1:0",
            DSWT_DATABASE_URL=f"dbname={self.database}",
            WT_LEGALITY_TARGET=f"127.0.0.1:{self.validator}",
            WT_LEGALITY_POLICY="gts-fixture",
            WT_VALIDATOR_WORKERS=str(workers),
            WT_METRICS_PORT=str(self.backend_metrics),
        )

    def start_gateway(self):
        self.gts_metrics = free_port()
        self.gateway, self.port = self.launch(
            self.gts_binary,
            r"HTTP listening on 127\.0\.0\.1:(\d+)",
            WT_GTS_PORT=str(self.gts_port),
            WT_GTS_CHALLENGE_KEY=KEY.hex(),
            WT_TRADE_TARGET=f"127.0.0.1:{self.backend_port}",
            WT_METRICS_PORT=str(self.gts_metrics),
        )

    def gen5_login(self, shared_address=False):
        self.cartridge_login(5, shared_address)

    def cartridge_login(self, gen, shared_address=False, *, owner_host=NAS_HOST):
        family = "IRAJ" if gen == 5 else "ADAJ"
        for role, code, game, user, addr in (
            ("owner", "01234ab", "IRBO" if gen == 5 else "IPKE", "0000123456789", "127.0.0.1"),
            ("searcher", "7654321", "IRDO" if gen == 5 else "CPUE", "0000123456790",
             "127.0.0.1" if shared_address else "127.0.0.2"),
        ):
            account = dict(userid=user, gamecd=game, source=addr, host=owner_host if role == "owner" else NAS_HOST)
            self.saves[addr, game] = family + code
            ticket = self.nas("login", gsbrcd=family + code, **account)
            pid = int(self.login(ticket, gen_v=gen == 5, source=addr)[1]["profileid"])
            if gen == 5:
                self.tokens[pid] = self.nas("SVCLOC", svc="0000", **account)["servicetoken"].encode()
            self.accounts[pid] = account
            self.sources[pid] = addr
            setattr(self, role, pid)

    def reboot_into_gts(self, gen):
        """Retail GTS screens log in with DWC_NASLoginAsync only: an empty save code and no GP login."""
        self.sql("UPDATE dswt.wfc_login_addresses SET expires_at=now()")
        for pid, account in self.accounts.items():
            self.assertEqual(self.http(self.url(gen, pid, "info", age=0)), (403, b""))
            self.nas("login", gsbrcd="", **account)
            if gen == 5:
                self.tokens[pid] = self.nas("SVCLOC", svc="0000", **account)["servicetoken"].encode()

    def retail_gen_v_gts_login(self):
        """Black and White sign in with the save, ask for a service token, then log in again with no save code."""
        self.sql("UPDATE dswt.wfc_login_addresses SET expires_at=now()")
        for pid, account in self.accounts.items():
            ticket = self.nas("login", gsbrcd=self.saves[account["source"], account["gamecd"]], **account)
            self.login(ticket, gen_v=True, source=account["source"])
            self.tokens[pid] = self.nas("SVCLOC", svc="0000", **account)["servicetoken"].encode()
            self.nas("login", gsbrcd="", **account)

    def uses_cartridge_hosts(self, player):
        return self.accounts.get(player, {}).get("host") == CARTRIDGE_NAS

    def check(self, player, record):
        body = self.tokens[player] + b"\x00\x00\x01" + record[:220]
        host = "pkvldtprod.nintendo.co.jp" if self.uses_cartridge_hosts(player) else VALIDATION_HOST
        return self.http(CHECK_PATH, host=host, source=self.sources[player], method="POST", body=body)

    def checked_upload(self, gen, player, record, target=None):
        if gen == 4:
            return upload(gen, record, target)
        status, body = self.check(player, record)
        self.assertEqual((status, len(body), body[:5]), (200, 133, bytes(5)))
        self.assertNotEqual(body[5:], bytes(128))
        return upload(gen, record, target, body[5:])

    def http(self, target, *, host=None, discard=False, source=None, headers=None, method="GET", body=None):
        pid = re.search(r"[?]pid=(\d+)", target)
        player = int(pid[1]) if pid else None
        if host is None:
            host = "gamestats2.gs.nintendowifi.net" if self.uses_cartridge_hosts(player) else HOST
        if source is None:
            source = self.sources.get(player, "127.0.0.1")
        conn = http.client.HTTPConnection("127.0.0.1", self.nas_port, timeout=8, source_address=(source, 0))
        try:
            conn.request(method, target, body=body, headers={"Host": host, **(headers or {})})
            response = conn.getresponse()
            if discard and response.status == 200:
                return response.status, None
            data = response.read()
            self.assertEqual(int(response.getheader("Content-Length")), len(data))
            return response.status, data
        finally:
            conn.close()

    def url(self, gen, player, op, data=b"", age=None, encoded=None):
        prefix = "/pokemondpds/" if gen == 4 else "/syachi2ds/web/"
        path = prefix + ("common/" if op == "setProfile" else "worldexchange/") + op + ".asp"
        first = f"{path}?pid={player}"
        if age is None:
            status, challenge = self.http(first)
            self.assertEqual(status, 200)
            self.assertRegex(challenge, rb"^[!-~]{32}$")
        else:
            stamp = struct.pack("<I", int(time.time()) - age)
            tag = hmac.digest(KEY, stamp + struct.pack("<IB", player, gen) + path.encode(), "sha256")
            challenge = (stamp + tag[:12]).hex().encode()
        digest = hashlib.sha1(SALT[gen] + challenge).hexdigest()
        return f"{first}&hash={digest}&data={encoded if encoded is not None else encode(gen, player, data)}"

    def success(self, gen, player, op, data=b"", *, discard=False):
        target = self.url(gen, player, op, data)
        status, body = self.http(target, discard=discard)
        self.assertEqual(status, 200, op)
        if discard:
            return target
        if gen == 5:
            body, suffix = body[:-40], body[-40:]
            self.assertEqual(
                suffix, hashlib.sha1(SALT[5] + base64.urlsafe_b64encode(body) + SALT[5]).hexdigest().encode()
            )
        return body

    def journey(self, gen):
        owner, searcher = self.owner, self.searcher
        offered, partner = listing(gen, 1, 2), listing(gen, 2, 1)
        work = b"" if gen == 4 else bytes([0xCA]) * 432
        finish = bytes(range(8))
        search = struct.pack("<HBBBBB", 1, 3, 0, 0, 0, 7)
        prefix = OK if gen == 5 else b""
        call = lambda pid, op, data=b"": self.success(gen, pid, op, data)
        self.assertEqual(call(owner, "info"), OK)
        self.assertEqual(call(owner, "setProfile", bytes(range(100))), bytes(8))
        self.assertEqual(call(owner, "setProfile", bytes(reversed(range(100)))), bytes(8))
        self.assertEqual(
            self.sql("SELECT encode(profile,'hex') FROM dswt.gts_profiles"), bytes(reversed(range(100))).hex()
        )
        self.assertEqual(call(searcher, "search", search), prefix)
        self.assertEqual(call(owner, "post", self.checked_upload(gen, owner, offered)), OK)
        self.assertEqual(self.http(self.url(gen, owner, "post_finish", finish, age=121)), (403, b""))
        self.assertEqual(self.sql("SELECT state FROM dswt.gts_listings"), "pending")
        self.assertEqual(call(owner, "post_finish", finish), OK)
        self.assertEqual(call(owner, "result", work), LISTED)
        advertised = call(owner, "get", work)
        self.assertEqual(advertised[:236], offered[:236])
        self.assertEqual(call(searcher, "search", search + b"\x00"), prefix + advertised)
        self.assertEqual(call(searcher, "exchange", self.checked_upload(gen, searcher, partner, owner)), advertised)
        self.assertEqual(self.http(self.url(gen, searcher, "exchange_finish", finish, age=121)), (403, b""))
        self.assertEqual(self.sql("SELECT state FROM dswt.gts_listings"), "reserved")
        # Lose the finish body after the server sends its headers, then restart
        # the front end and replay the original second GET.
        retry = self.success(gen, searcher, "exchange_finish", finish, discard=True)
        self.gateway.terminate()
        self.gateway.wait(8)
        self.start_gateway()
        status, body = self.http(retry)
        self.assertEqual(
            (status, body), (200, OK + (b"729abc61b2d89c9b4ed122265c827524a032cb42" if gen == 5 else b""))
        )
        self.assertEqual(call(searcher, "result", work), EMPTY)
        # A request with a valid cartridge hash must still come from the login address.
        deletion = self.url(gen, owner, "delete", work)
        self.assertEqual(self.http(deletion, source="127.0.0.2", headers={"X-DSWT-Peer": "127.0.0.1"}), (403, b""))
        arrival = call(owner, "result", work)
        self.assertEqual(arrival[:236], partner[:236])
        self.assertEqual(call(owner, "get", work), arrival)
        self.assertEqual(call(owner, "delete", work), OK)
        self.assertEqual(call(owner, "delete", work), OK)
        self.assertEqual(call(owner, "result", work), EMPTY)
        # Reverse the roles so each player also collects a traded arrival.
        self.assertEqual(call(searcher, "post", self.checked_upload(gen, searcher, offered)), OK)
        self.assertEqual(call(searcher, "post_finish", finish), OK)
        advertised = call(owner, "search", search)[len(prefix) :]
        self.assertEqual(call(owner, "exchange", self.checked_upload(gen, owner, partner, searcher)), advertised)
        self.assertEqual(call(owner, "exchange_finish", finish), OK)
        self.assertEqual(call(searcher, "result", work)[:236], partner[:236])
        self.assertEqual(call(searcher, "delete", work), OK)
        for player in (owner, searcher):
            self.assertEqual(call(player, "post", self.checked_upload(gen, player, offered)), OK)
            self.assertEqual(call(player, "post_finish", finish), OK)
            self.assertEqual(call(player, "get", work)[:236], offered[:236])
            self.assertEqual(call(player, "return"), OK)
            self.assertEqual(call(player, "return"), OK)
            self.assertEqual(call(player, "result", work), EMPTY)
        self.tool("verify")
        self.assertIn("dswt_gts_deposits_total 4\n", metrics(self.backend_metrics))
        samples = metrics(self.gts_metrics)
        self.assertIn('dswt_requests_total{service="gts",operation="search",result="ok"} 1\n', samples)
        self.assertIn('dswt_request_duration_seconds_count{service="gts",operation="exchange"} 1\n', samples)

    def test_gen_iv_cartridge(self):
        self.journey(4)

    def test_gen_v_cartridge(self):
        self.gen5_login()
        self.journey(5)

    def test_gen_iv_cartridge_after_a_reboot_without_gp_login(self):
        self.cartridge_login(4, owner_host=CARTRIDGE_NAS)
        self.reboot_into_gts(4)
        self.assertEqual(self.success(4, self.owner, "post", listing(4, 3, 2)), REFUSED)
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.gts_listings"), "0")
        self.journey(4)

    def test_gen_v_cartridge_after_a_reboot_without_gp_login(self):
        self.gen5_login()
        self.reboot_into_gts(5)
        self.journey(5)

    def test_gen_v_cartridge_after_the_retail_gts_login_order(self):
        self.cartridge_login(5, owner_host=CARTRIDGE_NAS)
        self.retail_gen_v_gts_login()
        self.assertEqual(self.check(self.owner, listing(5, 3, 2)), (200, CHECK_DENIED))
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.gts_listings"), "0")
        self.journey(5)

    def test_nas_login_authorizes_only_its_own_console_and_address(self):
        self.cartridge_login(4)
        self.sql("UPDATE dswt.wfc_login_addresses SET expires_at=now()")
        owner = self.accounts[self.owner]
        self.nas("login", gsbrcd="", **(owner | dict(source="127.0.0.5")))
        self.assertEqual(self.http(self.url(4, self.owner, "info", age=0)), (403, b""))
        self.nas("login", gsbrcd="", **(self.accounts[self.searcher] | dict(source=owner["source"])))
        self.assertEqual(self.http(self.url(4, self.owner, "info", age=0)), (403, b""))
        self.nas("login", gsbrcd="", **(owner | dict(gamecd="IRBO")))
        self.assertEqual(self.http(self.url(4, self.owner, "info", age=0)), (403, b""))
        self.nas("login", gsbrcd="", **owner)
        self.assertEqual(self.success(4, self.owner, "info"), OK)

    def test_validation_refusal_identity_and_changed_upload(self):
        self.gen5_login(shared_address=True)
        offered, different = listing(5, 1, 2), listing(5, 2, 1)
        for species in (3, 4):
            self.assertEqual(self.check(self.owner, listing(5, species, 2)), (200, CHECK_DENIED))
        authorized = self.checked_upload(5, self.owner, offered)
        swapped = different + authorized[len(offered):]
        self.assertEqual(self.success(5, self.owner, "post", swapped), REFUSED)
        self.assertEqual(self.success(5, self.searcher, "post", authorized), REFUSED)
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.gts_listings"), "0")

        token = self.tokens[self.owner]
        body = token + b"\0\0\1" + offered[:220]

        def post(data, **kwargs):
            return self.http(CHECK_PATH, host=VALIDATION_HOST, method="POST", body=data, **kwargs)

        self.assertEqual(post(body, source="127.0.0.2", headers={"X-DSWT-Peer": "127.0.0.1"}), (401, b""))
        gp_token = self.ticket("IRAJ01234ab", "IRBO")["token"].encode()
        self.assertEqual(post(gp_token + body[len(token):]), (401, b""))
        self.assertEqual(post(b"0" * len(token) + body[len(token):]), (401, b""))
        bad_core = bytearray(body)
        bad_core[-220 + 6] ^= 1
        for data in (b"", body[:-1], body + b"x", token + b"\0\1\0" + offered[:220],
                     token + b"x\0\1" + offered[:220], b"!" + body[1:], bad_core, bytes(8193)):
            self.assertEqual(post(data), (400, b""))
        self.assertEqual(self.http(CHECK_PATH, host=VALIDATION_HOST), (400, b""))
        self.assertEqual(self.http(CHECK_PATH, host=HOST, method="POST", body=body), (400, b""))
        self.assertEqual(self.http("/other", host=VALIDATION_HOST, method="POST", body=body), (404, b""))
        samples = metrics(self.gts_metrics)
        for result in ("ok", "unauthenticated", "illegal_pokemon", "invalid_request"):
            self.assertRegex(samples, rf'dswt_requests_total\{{service="gts",operation="validate",result="{result}"\}} [1-9]')
        self.sql("UPDATE dswt.wfc_login_addresses SET expires_at=now()")
        self.assertEqual(post(body), (401, b""))

    def test_validation_budget_follows_authenticated_pid(self):
        self.gen5_login(shared_address=True)
        offered = listing(5, 1, 2)
        statuses = [self.check(self.owner, offered)[0] for _ in range(16)]
        self.assertIn(200, statuses)
        self.assertIn(408, statuses)
        self.assertEqual(self.check(self.searcher, offered)[0], 200)

    def test_refusal_and_malformed_operations_leave_ledger_empty(self):
        for gen in (4, 5):
            for op, target in (("post", None), ("exchange", 9)):
                for species in (3, 4):  # illegal and custom-compatible
                    self.assertEqual(
                        self.success(gen, 1, op, upload(gen, listing(gen, species, 2), target)), REFUSED
                    )
            for at in (6, 236, 238, 239):
                changed = bytearray(listing(gen, 1, 2))
                changed[at] ^= 1
                self.assertEqual(self.http(self.url(gen, 1, "post", upload(gen, changed))), (400, b""))
            for op, data in (
                ("search", bytes(6)),
                ("setProfile", bytes(99)),
                ("post_finish", bytes(7)),
                ("info", b"x"),
            ):
                self.assertEqual(self.http(self.url(gen, 1, op, data)), (400, b""))
            for encoded in ("!!!!", encode(gen, 2, b"")):
                self.assertEqual(self.http(self.url(gen, 1, "info", encoded=encoded)), (400, b""))
        for table in ("gts_listings", "gts_exchanges", "gts_searches", "gts_profiles"):
            self.assertEqual(self.sql("SELECT count(*) FROM dswt." + table), "0")
        self.assertEqual(
            self.http("/pokemondpds/worldexchange/info.asp?pid=1", host="nas.dswt.sayarin.xyz")[0], 404
        )
        self.log.flush()
        self.assertNotIn("data=", Path(self.log.name).read_text())

    def test_busy_barrier_and_database_failures_are_transport_errors(self):
        self.gen5_login()
        offered = listing(5, 1, 2)
        approved = self.checked_upload(5, self.owner, offered)
        self.gateway.terminate()
        self.gateway.wait(8)
        self.backend.terminate()
        self.backend.wait(8)
        self.start_backend(workers=1)
        self.start_gateway()
        self.assertEqual(self.check(self.owner, offered), (408, b""))
        self.assertIn('operation="validate",result="capacity"} 1\n', metrics(self.gts_metrics))
        self.assertEqual(self.http(self.url(4, 1, "post", listing(4, 1, 2))), (503, b""))
        self.assertEqual(self.http(self.url(5, self.owner, "post", approved)), (503, b""))
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.gts_listings"), "0")
        self.assertIn('dswt_validator_queue_rejections_total{source="gts"} 3\n', metrics(self.backend_metrics))
        self.gateway.terminate()
        self.gateway.wait(8)
        self.backend.terminate()
        self.backend.wait(8)
        self.start_backend()
        self.start_gateway()
        self.assertEqual(self.checked_upload(5, self.owner, offered), approved)
        hold = self.root / "archive/hold"
        hold.touch()
        self.addCleanup(hold.unlink)
        self.assertEqual(self.http(self.url(4, 1, "setProfile", bytes(100))), (503, b""))
        self.sql("ALTER TABLE dswt.gts_listings RENAME TO unavailable")
        self.assertEqual(self.http(self.url(4, 1, "result")), (503, b""))

    def test_write_waits_out_a_slow_archive(self):
        # Production's archive has taken just over 2 s; retail treats the 503 as fatal.
        self.gen5_login()
        offered = self.checked_upload(5, self.owner, listing(5, 1, 2))
        self.assertEqual(self.success(5, self.owner, "post", offered), OK)
        self.assertEqual(self.success(5, self.owner, "post_finish", bytes(8)), OK)
        hold = self.root / "archive/hold"
        hold.touch()
        release = threading.Timer(2.4, hold.unlink)
        release.start()
        self.addCleanup(lambda: (release.cancel(), hold.unlink(missing_ok=True)))
        self.assertEqual(self.success(5, self.owner, "return"), OK)

    def test_destination_eligibility_in_search_and_both_exchange_directions(self):
        self.gen5_login()
        gen, owner, searcher = 5, self.owner, self.searcher
        search = struct.pack("<HBBBBB", 5, 3, 0, 0, 0, 7)
        restricted = listing(gen, 5, 2, version=23)
        self.assertEqual(self.success(gen, owner, "post", self.checked_upload(gen, owner, restricted)), OK)
        self.assertEqual(self.success(gen, owner, "post_finish", bytes(8)), OK)
        self.assertEqual(self.success(gen, searcher, "setProfile", bytes([21]) + bytes(99)), bytes(8))
        self.assertEqual(self.success(gen, searcher, "search", search), OK)
        self.assertEqual(self.success(gen, searcher, "setProfile", bytes([23]) + bytes(99)), bytes(8))
        visible = self.success(gen, searcher, "search", search)
        self.assertEqual(visible[2:238], restricted[:236])
        wrong_receiver = self.checked_upload(gen, searcher, listing(gen, 2, 5, version=21), owner)
        self.assertEqual(self.success(gen, searcher, "exchange", wrong_receiver), REFUSED)
        self.assertEqual(self.success(gen, owner, "return"), OK)
        self.assertEqual(self.success(gen, owner, "post", self.checked_upload(gen, owner, listing(gen, 2, 5, version=21))), OK)
        self.assertEqual(self.success(gen, owner, "post_finish", bytes(8)), OK)
        self.assertGreater(len(self.success(gen, searcher, "search", bytes([2]) + search[1:])), 2)
        self.assertEqual(self.success(gen, searcher, "exchange", self.checked_upload(gen, searcher, restricted, owner)), REFUSED)
        self.assertEqual(self.sql("SELECT state FROM dswt.gts_listings"), "listed")

    def test_online_gp_refreshes_gts_access_until_disconnect(self):
        window = 4
        self.shutdown(self.process)
        self.launch_wfc(WT_GTS_PORT=str(self.gts_port), WT_WFC_KEEPALIVE_MS="100",
                        WT_WFC_GTS_LOGIN_SECONDS=str(window))
        online, _ = self.login(self.ticket())
        leaving, session = self.login(self.ticket("ADAJ7654321"), source="127.0.0.2")
        owner_info = self.url(4, self.owner, "info")
        other_info = self.url(4, self.searcher, "info")
        leaving.sendall(command("logout", sesskey=session["sesskey"]))
        self.assertEqual(self.http(other_info), (200, OK))

        def wait_for_expiry(target):
            deadline = time.monotonic() + window + 3
            while True:
                response = self.http(target)
                if response == (403, b""):
                    return
                self.assertEqual(response, (200, OK))
                self.assertLess(time.monotonic(), deadline, "closed GP session kept refreshing GTS access")
                time.sleep(0.2)

        # The second player logged in later. Its expiry puts the first player
        # beyond its original window without a second login or GP command.
        wait_for_expiry(other_info)
        self.assertEqual(self.success(4, self.owner, "info"), OK)
        online.close()
        self.assertEqual(self.http(owner_info), (200, OK))
        wait_for_expiry(owner_info)

    def test_first_login_without_a_save_code_can_set_a_gts_profile(self):
        first = int(self.login(self.ticket("", "IPKE"), source="127.0.0.4")[1]["profileid"])
        self.sources[first] = "127.0.0.4"
        self.assertNotIn(first, (self.owner, self.searcher))
        self.assertEqual(self.success(4, first, "info"), OK)
        self.assertEqual(self.success(4, first, "setProfile", bytes(range(100))), bytes(8))

    def test_login_required_on_both_legs_and_expires(self):
        first = f"/pokemondpds/worldexchange/info.asp?pid={self.owner}"
        pending = self.url(4, self.owner, "info")
        self.assertEqual(self.http(first, source="127.0.0.2", headers={"X-DSWT-Peer": "127.0.0.1"}), (403, b""))
        self.login(self.ticket(), bad=True, source="127.0.0.3")
        self.assertEqual(self.http(pending)[0], 200)
        self.assertEqual(self.http(pending, source="127.0.0.3"), (403, b""))
        self.login(self.ticket(), source="127.0.0.3")
        self.assertEqual(self.http(pending), (403, b""))
        self.assertEqual(self.http(pending, source="127.0.0.3")[0], 200)
        self.sql("UPDATE dswt.wfc_login_addresses SET expires_at=now()")
        for target in (first, pending):
            self.assertEqual(self.http(target, source="127.0.0.3"), (403, b""))

    def test_listener_charges_each_forwarded_network(self):
        # Seed distinct active logins for this listener load check. The trade journeys
        # exercise actual NAS/GP redemption.
        self.sql("INSERT INTO dswt.wfc_profiles(userid,gsbrcd) SELECT 1,'load'||n FROM generate_series(1,150) n")
        self.sql("INSERT INTO dswt.wfc_login_addresses SELECT profileid, "
                 "inet '127.1.0.0'+profileid::bigint, now()+interval '1 hour' "
                 "FROM dswt.wfc_profiles WHERE gsbrcd LIKE 'load%'")
        pids = self.sql("SELECT profileid FROM dswt.wfc_profiles WHERE gsbrcd LIKE 'load%'").splitlines()
        self.assertEqual(len(pids), 150)
        for pid in pids:
            path = "/pokemondpds/worldexchange/info.asp?pid=" + pid
            self.assertEqual(self.http(path, source=f"127.1.0.{pid}", headers={"X-DSWT-Peer": "192.0.2.1"})[0], 200)

    def test_forged_headers_cannot_split_one_clients_job_budget(self):
        path = "/pokemondpds/worldexchange/info.asp?pid="
        # Stay below WFC's 128-connection burst and above the GTS job burst of 64.
        statuses = [self.http(f"{path}{n}&invalid", source="127.0.0.3",
                              headers={"X-DSWT-Peer": f"192.0.2.{n}"})[0] for n in range(1, 101)]
        self.assertIn(400, statuses)
        self.assertIn(503, statuses)
        self.assertEqual(self.http(path + str(self.owner))[0], 200)

    def test_search_budget_is_per_player(self):
        # An invalid search never needs a database connection, but still costs a search token.
        target = self.url(4, 1, "search", b"x")
        statuses = [self.http(target)[0] for _ in range(16)]
        self.assertIn(400, statuses)
        self.assertIn(429, statuses)
        self.assertEqual(self.http(self.url(4, 2, "search", b"x"))[0], 400)


if __name__ == "__main__":
    if os.geteuid() == 0:
        os.execvp("runuser", ["runuser", "-u", "postgres", "--", sys.executable, __file__, *sys.argv[1:]])
    Retail.binary, Retail.migrations, Retail.gts_binary, Retail.backend_binary, Retail.validator_binary, Retail.wfc = map(
        Path, sys.argv[1:]
    )
    unittest.main(argv=[sys.argv[0]], verbosity=2)
