"""Independent NAS/GP client against the WFC executable and a private PostgreSQL cluster."""

import base64
from concurrent.futures import ThreadPoolExecutor
import hashlib
import http.client
import os
from pathlib import Path
import random
import selectors
import socket
import subprocess
import sys
import time
import unittest

from test_ledger import LedgerFixture


ENCODE = bytes.maketrans(b"+/=", b".-*")
DECODE = bytes.maketrans(b".-*", b"+/=")
FINAL = b"\\final\\"
ACCOUNT = {"userid": "0000123456789", "passwd": "019", "gamecd": "IPKE"}
SAVE = "ADAJ01234ab"
NAS_HOST = "nas.dswt.sayarin.xyz"
CARTRIDGE_NAS = "nas.nintendowifi.net"


def form(fields):
    pairs = []
    for name, value in fields.items():
        raw = value if isinstance(value, bytes) else value.encode()
        pairs.append(name.encode() + b"=" + base64.b64encode(raw).translate(ENCODE))
    return b"&".join(pairs)


def decode(body):
    pairs = (item.split(b"=", 1) for item in body.split(b"&"))
    return {k.decode(): base64.b64decode(v.translate(DECODE), validate=True).decode() for k, v in pairs}


def challenge_hash(challenge, token, first, second):
    def digest(text):
        return hashlib.md5(text.encode()).hexdigest()
    secret = digest(challenge)
    return digest(secret + " " * 48 + token + first + second + secret)


def command(name, **fields):
    return ("\\" + name + "\\" + "".join(f"\\{k}\\{v}" for k, v in fields.items())).encode() + FINAL


class WfcClient:
    def launch_wfc(self, **overrides):
        with socket.socket() as reservation:
            reservation.bind(("127.0.0.1", 0))
            self.metrics_port = reservation.getsockname()[1]
        env = dict(self.env, DSWT_DATABASE_URL=f"dbname={self.database}", WT_WFC_ADDRESS="127.0.0.1",
                   WT_WFC_NAS_PORT="0", WT_WFC_GP_PORT="0", WT_WFC_GPSP_PORT="0", WT_METRICS_PORT=str(self.metrics_port),
                   WT_WFC_LOGINS_PER_SECOND="64", WT_WFC_SERVICE_HOST="services.test", WT_GTS_PORT="0")
        self.process = subprocess.Popen([self.wfc], env=env | overrides, stdout=subprocess.PIPE, text=True)
        self.addCleanup(self.shutdown, self.process)
        with selectors.DefaultSelector() as selector:
            selector.register(self.process.stdout, selectors.EVENT_READ)
            self.assertTrue(selector.select(timeout=5), "WFC startup timed out")
            line = self.process.stdout.readline()
        self.assertTrue(line.startswith("WFC listening on "), line)
        self.nas_port, self.gp_port, self.gpsp_port = map(int, line.split()[-3:])

    def shutdown(self, process):
        if process.poll() is None:
            process.terminate()
        try:
            self.assertEqual(process.wait(timeout=6), 0)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
            process.stdout.close()

    def nas_http(self, body, path="/ac", method="POST", host=NAS_HOST, headers=None, timeout=3, source="127.0.0.1"):
        conn = http.client.HTTPConnection("127.0.0.1", self.nas_port, timeout=timeout, source_address=(source, 0))
        # The DS sends HTTP/1.0 and a length-delimited form.
        conn._http_vsn, conn._http_vsn_str = 10, "HTTP/1.0"
        try:
            fields = {"Content-Type": "application/x-www-form-urlencoded", **(headers or {})}
            if host is not None:
                fields["Host"] = host
            conn.request(method, path, body, fields)
            response = conn.getresponse()
            return response.status, response.read()
        finally:
            conn.close()

    def nas(self, action, *, source="127.0.0.1", host=NAS_HOST, **fields):
        status, body = self.nas_http(form(ACCOUNT | {"action": action} | fields), source=source, host=host)
        self.assertEqual(status, 200)
        return decode(body)

    def metrics(self):
        conn = http.client.HTTPConnection("127.0.0.1", self.metrics_port, timeout=3)
        try:
            conn.request("GET", "/metrics")
            response = conn.getresponse()
            self.assertEqual(response.status, 200)
            return response.read().decode()
        finally:
            conn.close()

    def connect(self, source="127.0.0.1"):
        sock = socket.create_connection(("127.0.0.1", self.gp_port), timeout=3, source_address=(source, 0))
        self.addCleanup(sock.close)
        return sock

    def receive(self, sock):
        data = bytearray()
        while not data.endswith(FINAL):
            byte = sock.recv(1)
            self.assertTrue(byte, "GP closed before a complete response")
            data.extend(byte)
            self.assertLess(len(data), 4096)
        parts = data[:-len(FINAL)].decode().split("\\")[1:]
        self.assertEqual(len(parts) % 2, 0)
        return dict(zip(parts[::2], parts[1::2], strict=True))

    def ticket(self, save=SAVE, game_code=None, *, host=NAS_HOST):
        game = game_code or ("IREO" if save.startswith("IRAJ") else ACCOUNT["gamecd"])
        fields = self.nas("login", gsbrcd=save, gamecd=game, host=host)
        self.assertEqual(fields["returncd"], "001")
        self.assertEqual(fields["locator"], "gamespy.com")
        self.assertRegex(fields["datetime"], r"^\d{14}$")
        self.assertRegex(fields["challenge"], r"^[a-zA-Z0-9]{8}$")
        return fields

    def login(self, ticket, *, bad=False, source="127.0.0.1", gen_v=False, keepalives=0):
        sock = self.connect(source)
        greeting = self.receive(sock)
        self.assertEqual(greeting["lc"], "1")
        sock.sendall(command("ka") * keepalives)
        client, server = "kX4x32", greeting["challenge"]
        token, nas = ticket["token"], ticket["challenge"]
        family = (dict(productid="12230", gamename="syachi2ds", namespaceid="16", partnerid="11") if gen_v
                  else dict(productid="10727", gamename="pokemondpds", namespaceid="0"))
        frame = command("login", challenge=client, authtoken=token, port="0", **family, id="7",
                        response="0"*32 if bad else challenge_hash(nas, token, client, server))
        sock.sendall(frame[:-3])
        sock.sendall(frame[-3:])
        reply = self.receive(sock)
        if "error" not in reply:
            self.assertEqual(reply["lc"], "2")
            self.assertEqual(reply["id"], "7")
            self.assertGreater(int(reply["sesskey"]), 0)
            self.assertGreater(int(reply["profileid"]), 0)
            self.assertEqual(reply["proof"], challenge_hash(nas, token, server, client))
        return sock, reply

class WfcFixture(WfcClient, LedgerFixture):
    launch = WfcClient.launch_wfc
    http = WfcClient.nas_http


class WfcTests(WfcFixture):
    def test_save_login_profile_readback_and_durable_reconnect(self):
        self.launch()
        for _ in range(2):
            created = self.nas("acctcreate")
            self.assertEqual((created["returncd"], created["retry"], created["userid"]), ("002", "0", ACCOUNT["userid"]))
        ticket = self.ticket()
        sock, first = self.login(ticket)
        session, pid = first["sesskey"], first["profileid"]
        get = command("getprofile", sesskey=session, profileid=pid, id="13")
        meta = command("updatepro", sesskey=session, firstname="test-console", aim="test-id", zipcode="game")
        sock.sendall(meta + get)
        before = self.receive(sock)
        self.assertEqual((before["pi"], before["id"], before["lastname"]), ("", "13", ""))
        self.assertRegex(before["sig"], r"^[0-9a-f]{32}$")
        pseudo = "000000abcADAJ01234ab"
        sock.sendall(command("updatepro", sesskey=session, lastname=pseudo, partnerid="0") + get + command("ka"))
        self.assertEqual(self.receive(sock)["lastname"], pseudo)
        self.assertIn("ka", self.receive(sock))
        self.assertIn("dswt_wfc_online_connections 1\n", self.metrics())
        sock.sendall(command("logout", sesskey=session))
        self.assertEqual(sock.recv(1), b"")
        metrics = self.metrics()
        self.assertIn("dswt_wfc_online_connections 0\n", metrics)
        self.assertIn("dswt_wfc_logins_total 1\n", metrics)
        # B2/W2 reuses both NAS fields after confirming its newly written lastname.
        rebound, second = self.login(ticket)
        self.assertEqual((second["userid"], second["profileid"]), (first["userid"], pid))
        rebound.sendall(command("getprofile", sesskey=second["sesskey"], profileid=pid, id="8"))
        self.assertEqual(self.receive(rebound)["lastname"], pseudo)
        self.shutdown(self.process)
        self.stop()
        self.start()
        self.launch()
        sock, again = self.login(self.ticket())
        self.assertEqual((again["userid"], again["profileid"]), (first["userid"], pid))
        sock.sendall(f"\\status\\1\\sesskey\\{again['sesskey']}\\statstring\\\\locstring\\".encode() + FINAL)
        sock.sendall(command("getprofile", sesskey=again["sesskey"], profileid=pid, id="2"))
        self.assertEqual(self.receive(sock)["lastname"], pseudo)
        with ThreadPoolExecutor(max_workers=2) as pool:
            tickets = list(pool.map(lambda _: self.ticket("ADAJ7654321"), range(2)))
        others = [self.login(t)[1] for t in tickets]
        self.assertEqual(others[0]["profileid"], others[1]["profileid"])
        self.assertNotEqual(others[0]["profileid"], pid)

    def test_three_redemptions_atomic_limit_takeover_and_expiry(self):
        self.launch()
        ticket = self.ticket()
        first, a = self.login(ticket)
        self.assertIn("error", self.login(ticket, bad=True)[1])
        first.sendall(command("ka"))
        self.assertIn("ka", self.receive(first))
        second, b = self.login(ticket)
        self.assertEqual(a["profileid"], b["profileid"])
        self.assertEqual(first.recv(1), b"")
        with ThreadPoolExecutor(max_workers=2) as pool:
            attempts = list(pool.map(lambda _: self.login(ticket), range(2)))
        self.assertEqual(sum("lc" in reply for _, reply in attempts), 1)
        sock, winning = next(pair for pair in attempts if "lc" in pair[1])
        self.assertEqual(second.recv(1), b"")
        self.assertEqual(self.sql("SELECT uses FROM dswt.wfc_tokens"), "3")
        self.assertIn("dswt_wfc_online_connections 1\n", self.metrics())
        # Takeover also applies across different NAS tickets for the same profile.
        replacement, last = self.login(self.ticket())
        self.assertEqual(winning["profileid"], last["profileid"])
        self.assertEqual(sock.recv(1), b"")
        replacement.sendall(command("updatepro", sesskey="wrong", lastname="replacement"))
        self.assertIn("fatal", self.receive(replacement))
        expired = self.ticket()
        self.assertEqual(self.sql("SELECT bool_and(expires_at BETWEEN now() + "
                                  "interval '110 seconds' AND now()+interval '120 seconds') FROM dswt.wfc_tokens"), "t")
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.wfc_login_addresses WHERE expires_at BETWEEN "
                                  "now()+interval '59 minutes' AND now()+interval '1 hour'"), "1")
        self.sql("UPDATE dswt.wfc_login_addresses SET expires_at=now()")
        self.sql("UPDATE dswt.wfc_tokens SET expires_at=now()-interval '1 second'")
        self.assertIn("error", self.login(expired)[1])
        metrics = self.metrics()
        for reason, count in (("proof", 1), ("token", 2), ("session", 1)):
            self.assertIn(f'dswt_wfc_failures_total{{reason="{reason}"}} {count}\n', metrics)
        self.shutdown(self.process)
        self.launch()
        # Wait for the service's startup expiry sweep to finish.
        deadline = time.monotonic() + 3
        while self.sql("SELECT (SELECT count(*) FROM dswt.wfc_tokens) + "
                       "(SELECT count(*) FROM dswt.wfc_login_addresses)") != "0":
            self.assertLess(time.monotonic(), deadline)
            time.sleep(0.02)

    def test_attested_ids_and_account_collisions(self):
        self.launch()
        ticket = self.ticket()
        self.assertIn("lc", self.login(ticket)[1])
        self.assertEqual(self.nas("acctcreate", passwd="999")["returncd"], "104")
        self.assertEqual(self.nas("login", passwd="999", gsbrcd=SAVE)["returncd"], "103")
        other = "0000123456790"
        self.assertEqual(self.nas("SVCLOC", svc="0000", userid=other)["returncd"], "007")
        self.assertEqual(self.nas("SVCLOC", svc="0000", userid=other, passwd="882")["returncd"], "103")
        self.assertEqual(self.nas("login", gsbrcd=SAVE, userid=other)["returncd"], "001")
        with ThreadPoolExecutor(max_workers=2) as pool:
            replies = list(pool.map(lambda pw: self.nas("login", userid="0000123456791", passwd=pw, gsbrcd=SAVE),
                                    ("231", "232")))
        self.assertEqual(sorted(r["returncd"] for r in replies), ["001", "103"])

    def test_first_login_with_an_empty_save_code_keeps_one_profile_per_family(self):
        self.launch()
        hg_sock, hg = self.login(self.ticket("", "IPKE"))
        hg_sock.sendall(command("updatepro", sesskey=hg["sesskey"], lastname="first") +
                        command("getprofile", sesskey=hg["sesskey"], profileid=hg["profileid"], id="3"))
        self.assertEqual(self.receive(hg_sock)["lastname"], "first")
        self.assertEqual(self.login(self.ticket("", "CPUE"))[1]["profileid"], hg["profileid"])
        bw = self.login(self.ticket("", "IRBO"), gen_v=True)[1]
        self.assertNotEqual(bw["profileid"], hg["profileid"])
        self.assertIn("error", self.login(self.ticket("", "IPKE"), gen_v=True)[1])
        self.assertIn("error", self.login(self.ticket("", "IRBO"))[1])
        self.assertNotEqual(self.login(self.ticket())[1]["profileid"], hg["profileid"])
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.wfc_login_addresses"), "3")
        for fields in ({"gsbrcd": ""}, {"gsbrcd": "", "gamecd": "ZZZZ"}, {"gsbrcd": "ADAJ0123"},
                       {"gsbrcd": "ADAJ01234a!"}):
            status, _ = self.http(form(ACCOUNT | {"action": "login", "gamecd": ""} | fields))
            self.assertEqual(status, 400, fields)

    def test_silent_gen_iv_session_receives_heartbeats_and_can_still_read_its_profile(self):
        interval_ms = 60
        self.launch(WT_WFC_KEEPALIVE_MS=str(interval_ms))
        sock, reply = self.login(self.ticket())
        start = time.monotonic()
        # Five production heartbeat periods equalled the old read timeout.
        for _ in range(7):
            self.assertEqual(self.receive(sock), {"ka": ""})
        self.assertGreater(time.monotonic() - start, 5 * interval_ms / 1000)
        sock.sendall(command("getprofile", sesskey=reply["sesskey"], profileid=reply["profileid"], id="2"))
        while "ka" in (profile := self.receive(sock)):
            self.assertLess(time.monotonic() - start, 3)
        self.assertEqual(profile["profileid"], reply["profileid"])

    def test_one_keepalive_before_login_is_ignored(self):
        self.launch()
        # Retail B2/W2 sends one when it waited at a prompt before opening GP.
        _, reply = self.login(self.ticket("IRAJ04tp5i5"), gen_v=True, keepalives=1)
        self.assertNotIn("error", reply)
        _, reply = self.login(self.ticket("IRAJ04tp5i5"), gen_v=True, keepalives=2)
        self.assertIn("fatal", reply)

    def test_unknown_commands_are_ignored_with_bounded_labels(self):
        self.launch()
        sock, reply = self.login(self.ticket())
        for name in ("novel1", "novel2"):
            sock.sendall(command(name, sesskey=reply["sesskey"]))
        sock.sendall(command("ka"))
        self.assertEqual(self.receive(sock), {"ka": ""})
        metrics = self.metrics()
        self.assertIn('dswt_wfc_ignored_commands_total{command="other"} 2\n', metrics)
        self.assertNotIn("novel", metrics)
        sock.sendall(command("novel", sesskey="wrong"))
        self.assertIn("fatal", self.receive(sock))

    def raw_http(self, request, source_address=None):
        with socket.create_connection(("127.0.0.1", self.nas_port), timeout=3, source_address=source_address) as sock:
            sock.sendall(request)
            with sock.makefile("rb") as response:
                return response.read()

    def test_host_routing_and_retail_conntest_response(self):
        self.launch()
        response = self.raw_http(b"GET / HTTP/1.0\r\nhOsT: CoNnTeSt.DsWt.SaYaRiN.xYz:80\r\n\r\n")
        head, body = response.split(b"\r\n\r\n", 1)
        lines = head.split(b"\r\n")
        self.assertEqual(lines[0], b"HTTP/1.0 200 OK")
        self.assertIn(b"Content-Length: 3", lines)
        self.assertIn(b"Content-Type: text/plain", lines)
        self.assertNotIn(b"Transfer-Encoding:", head)
        self.assertEqual(body, b"OK\n")
        self.assertEqual(self.http(b"", "/", "POST", "conntest.dswt.sayarin.xyz")[0], 405)
        self.assertEqual(self.http(b"", "/ac", "POST", "conntest.dswt.sayarin.xyz")[0], 404)
        word = form({"words": "A".encode("utf-16-le"), "wenc": "UTF-16LE"})
        self.assertEqual(decode(self.http(word, "/pr", host="NaS.DsWt.SaYaRiN.xYz:8081")[1])["prwords"], "0")
        self.assertEqual(self.http(b"", "/", "GET")[0], 404)
        for path in ("/pokemondpds/worldexchange/info.asp?pid=1", "/ac"):
            self.assertEqual(self.http(b"", path, "GET", "GAMESTATS2.GS.dswt.sayarin.xyz:80"), (502, b""))
        self.assertEqual(self.http(b"", "/pokemon/validate", "POST", "VLD.dswt.sayarin.xyz:80"), (502, b""))
        hosts = (None, "unknown.test", NAS_HOST + ".invalid", NAS_HOST + ":bad", NAS_HOST + ":65536",
                 NAS_HOST + ":80:80", "x" * 260, "prefix" + NAS_HOST)
        for host in hosts:
            with self.subTest(host=host):
                self.assertEqual(self.http(word, "/pr", host=host), (404, b""))
        duplicated = self.raw_http(b"GET / HTTP/1.0\r\nHost: conntest.dswt.sayarin.xyz\r\nHost: nas.dswt.sayarin.xyz\r\n\r\n")
        self.assertTrue(duplicated.startswith(b"HTTP/1.0 404 "))
        counters = [line for line in self.metrics().splitlines() if line.startswith("dswt_wfc_http_requests_total{")]
        expected = {"nas": 2, "conntest": 3, "gamestats2": 2, "vld": 1, "unknown": len(hosts) + 1}
        self.assertCountEqual(counters, [f'dswt_wfc_http_requests_total{{route="{r}"}} {n}' for r, n in expected.items()])

    def test_cartridge_hosts_share_profiles_with_the_configured_domain(self):
        self.launch(WT_WFC_DOMAIN="games.test")
        self.assertEqual(self.http(b"", "/", "GET", "Conntest.NintendoWifi.net:80"), (200, b"OK\n"))
        for gen_v, games in ((True, ("IRBO", "IRDO")), (False, ("ADAE", "CPUE", "IPKE"))):
            patched = self.ticket("", games[0], host="nas.games.test")
            expected = self.login(patched, gen_v=gen_v)[1]["profileid"]
            for game in games:
                with self.subTest(game=game):
                    ticket = self.ticket("", game, host=CARTRIDGE_NAS)
                    self.assertEqual(self.login(ticket, gen_v=gen_v)[1]["profileid"], expected)

    def test_cartridge_routes_reject_unlisted_and_ambiguous_hosts(self):
        self.launch()
        hosts = ("nas.test.nintendowifi.net", "nas.nintendowifi.net.invalid", "vld.nintendowifi.net",
                 "pkvldttest.nintendo.co.jp", "x.pkvldtprod.nintendo.co.jp", CARTRIDGE_NAS + ":65536")
        for host in hosts:
            with self.subTest(host=host):
                self.assertEqual(self.http(b"", "/ac", host=host), (404, b""))
        duplicate = self.raw_http(b"GET / HTTP/1.0\r\nHost: conntest.nintendowifi.net\r\n"
                                  b"Host: nas.nintendowifi.net\r\n\r\n")
        self.assertTrue(duplicate.startswith(b"HTTP/1.0 404 "))
        self.assertIn(f'dswt_wfc_http_requests_total{{route="unknown"}} {len(hosts) + 1}\n', self.metrics())

    def test_gts_proxy_bounds_reply_length_and_wait(self):
        with socket.socket() as upstream, ThreadPoolExecutor(max_workers=1) as pool:
            upstream.bind(("127.0.0.1", 0))
            upstream.listen()
            upstream.settimeout(5)
            self.launch(WT_GTS_PORT=str(upstream.getsockname()[1]))
            for header, expected in ((b"HTTP/1.0 200 OK\r\nContent-Length: 99999\r\n\r\n", 502), (b"", 504)):
                request = pool.submit(self.http, b"", "/", "GET", "gamestats2.gs.dswt.sayarin.xyz", timeout=10)
                sock, _ = upstream.accept()
                with sock:
                    sock.settimeout(3)
                    self.assertIn(b"GET / HTTP/1.0", sock.recv(2048))
                    if header:
                        sock.sendall(header)
                    self.assertEqual(request.result(timeout=9), (expected, b""))

    def test_domain_override_selects_all_routes(self):
        self.launch(WT_WFC_DOMAIN="Games.TEST")
        data = form(ACCOUNT | {"action": "acctcreate"})
        self.assertEqual(self.http(data), (404, b""))
        status, answer = self.http(data, host="nas.games.test")
        self.assertEqual((status, decode(answer)["returncd"]), (200, "002"))
        self.assertEqual(self.http(b"", "/", "GET", "conntest.games.test"), (200, b"OK\n"))
        self.assertEqual(self.http(b"", "/", "GET", "gamestats2.gs.games.test"), (502, b""))
        self.assertEqual(self.http(b"", "/pokemon/validate", "POST", "vld.games.test"), (502, b""))
        self.assertIn('dswt_wfc_http_requests_total{route="gamestats2"} 1', self.metrics())

    def test_direct_listener_rejects_proxy_preamble_and_uses_socket_peer(self):
        self.launch(WT_WFC_LOGINS_PER_SECOND="1")
        reply = self.raw_http(b"PROXY TCP4 198.51.100.1 192.0.2.1 12345 80\r\n"
                              b"GET / HTTP/1.0\r\nHost: conntest.dswt.sayarin.xyz\r\n\r\n")
        self.assertTrue(reply.startswith(b"HTTP/1.0 400 "))
        self.assertIn('dswt_wfc_http_requests_total{route="conntest"} 0', self.metrics())
        data = form(ACCOUNT | {"action": "acctcreate"})
        statuses = [self.http(data, headers={"X-Forwarded-For": f"198.51.100.{i}"})[0] for i in range(8)]
        self.assertEqual(statuses[0], 200)
        self.assertIn(429, statuses)

    def test_proxy_v1_refuses_unlisted_loopback_before_reading_a_header(self):
        self.launch(WT_WFC_PROXY_V1="1", WT_WFC_PROXY_PEERS="")
        with socket.create_connection(("127.0.0.1", self.nas_port), timeout=3) as peer:
            self.assertEqual(peer.recv(1), b"")
        self.assertIn('dswt_wfc_failures_total{reason="session"} 1\n', self.metrics())

    def test_proxy_v1_charges_the_forwarded_address(self):
        self.launch(WT_WFC_PROXY_V1="1", WT_WFC_PROXY_PEERS="127.0.0.1", WT_WFC_LOGINS_PER_SECOND="1")
        body = form(ACCOUNT | {"action": "login", "gsbrcd": SAVE})
        request = b"POST /ac HTTP/1.0\r\nHost: nas.dswt.sayarin.xyz\r\nContent-Length: %d\r\n\r\n" % len(body) + body
        def forward(addr):
            with socket.create_connection(("127.0.0.1", self.nas_port), timeout=3) as sock:
                sock.sendall(b"PRO")
                sock.sendall(f"XY TCP4 {addr} 192.0.2.1 44444 443\r\n".encode() + request)
                response = http.client.HTTPResponse(sock)
                response.begin()
                response.read()
                return response.status
        self.assertIn(429, [forward("192.0.2.10") for _ in range(6)])
        self.assertEqual(forward("192.0.2.11"), 200)
        for line in (b"PROXY TCP4 192.0.2.1 invalid 12 443\r\n", b"x"*107, b""):
            with socket.create_connection(("127.0.0.1", self.nas_port), timeout=3) as sock:
                sock.sendall(line + request)
                try:
                    self.assertEqual(sock.recv(1), b"")
                except ConnectionResetError:
                    pass

    def test_db_contention_leaves_gp_io_responsive(self):
        self.launch()
        sock, _ = self.login(self.ticket())
        with subprocess.Popen(["psql", "-XAtq", "-d", self.database], env=self.env, stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, text=True) as lock:
            def sql(text):
                lock.stdin.write(text + "\n")
                lock.stdin.flush()
            sql("BEGIN; LOCK TABLE dswt.wfc_profiles IN ACCESS EXCLUSIVE MODE; SELECT 'ready';")
            self.assertEqual(lock.stdout.readline().strip(), "ready")
            with ThreadPoolExecutor(max_workers=4) as pool:
                waits = [pool.submit(self.ticket) for _ in range(4)]
                try:
                    deadline = time.monotonic() + 1.5
                    while int(self.sql("SELECT count(*) FROM pg_stat_activity WHERE wait_event_type='Lock' "
                                       "AND query LIKE 'SELECT profileid FROM dswt.wfc_profiles%'")) < 4:
                        self.assertLess(time.monotonic(), deadline)
                    sock.settimeout(0.5)
                    sock.sendall(command("ka"))
                    self.assertIn("ka", self.receive(sock))
                finally:
                    sql("ROLLBACK;")
                    lock.stdin.close()
                for wait in waits:
                    wait.result()

    def test_word_filter_locator_and_bad_requests(self):
        self.launch()
        self.nas("acctcreate")
        located = self.nas("SVCLOC", svc="0000")
        self.assertEqual((located["returncd"], located["svchost"], located["statusdata"]), ("007", "services.test", "Y"))
        self.assertTrue(located["servicetoken"])
        words = "Pika\tイーブイ\tA".encode("utf-16-le")
        status, body = self.http(form({"words": words, "wenc": "UTF-16LE", "wregion": b"\x02"}), "/pr")
        self.assertEqual((status, decode(body)), (200, {"returncd": "000", "prwords": "000"}))
        self.assertEqual(self.http(b"", "/ac", "GET")[0], 405)
        self.assertEqual(self.http(b"", "/other")[0], 404)
        rng = random.Random(947)
        for _ in range(12):
            self.assertEqual(self.http(b"action=" + rng.randbytes(23))[0], 400)
        self.assertEqual(self.http(b"x=" + b"A"*8192)[0], 400)
        for payload in (command("getprofile", profileid=1), b"\\login\\\\id\\\x00" + FINAL, b"x"*4096):
            sock = self.connect()
            self.receive(sock)
            sock.sendall(payload)
            if len(payload) < 4096:
                self.assertIn("error", self.receive(sock))
            self.assertEqual(sock.recv(1), b"")
        self.assertIn("lc", self.login(self.ticket())[1])

    def test_four_nas_connections_per_network(self):
        self.launch()
        endpoint = ("127.0.0.1", self.nas_port)
        held = []
        for _ in range(4):
            sock = socket.create_connection(endpoint, timeout=3)
            self.addCleanup(sock.close)
            held.append(sock)
        with socket.create_connection(endpoint, timeout=3) as fifth:
            self.assertEqual(fifth.recv(1), b"")
        request = b"GET / HTTP/1.0\r\nHost: conntest.dswt.sayarin.xyz\r\n\r\n"
        self.assertTrue(self.raw_http(request, ("127.0.0.2", 0)).startswith(b"HTTP/1.0 200 OK\r\n"))
        for sock in held:
            sock.sendall(request)
            with http.client.HTTPResponse(sock) as response:
                response.begin()
                self.assertEqual((response.status, response.read()), (200, b"OK\n"))
        self.assertTrue(self.raw_http(request).startswith(b"HTTP/1.0 200 OK\r\n"))

    def test_separate_connection_caps(self):
        self.launch(WT_WFC_CONNECTIONS="2", WT_WFC_LOGINS_PER_SECOND="1")
        sockets = [self.connect(), self.connect()]
        for sock in sockets:
            self.assertEqual(self.receive(sock)["lc"], "1")
        self.assertEqual(self.connect().recv(1), b"")
        self.assertIn('dswt_wfc_failures_total{reason="capacity"} 1\n', self.metrics())
        self.assertEqual(self.nas("acctcreate")["returncd"], "002")
        sockets[0].close()
        with socket.create_connection(("127.0.0.1", self.nas_port), timeout=3) as one, \
                socket.create_connection(("127.0.0.1", self.nas_port), timeout=3) as two:
            for partial in (one, two):
                partial.sendall(b"POST /ac ")
            with socket.create_connection(("127.0.0.1", self.nas_port), timeout=3) as full:
                self.assertEqual(full.recv(1), b"")
            self.assertIn("lc", self.receive(self.connect()))

    def test_login_rate_limit_covers_both_endpoints(self):
        self.launch(WT_WFC_LOGINS_PER_SECOND="1")
        self.nas("acctcreate")
        statuses = [self.http(form(ACCOUNT | {"action": "login", "gsbrcd": SAVE}))[0] for _ in range(6)]
        self.assertIn(200, statuses)
        self.assertIn(429, statuses)
        rate_before = statuses.count(429)
        self.assertIn(f'dswt_wfc_failures_total{{reason="rate"}} {rate_before}\n', self.metrics())
        for _ in range(3):
            self.assertIn("error", self.login({"token": "unknown", "challenge": "12345678"})[1])
        metrics = self.metrics()
        count = next(int(line.split()[-1]) for line in metrics.splitlines() if 'reason="rate"' in line)
        self.assertGreater(count, rate_before)


if __name__ == "__main__":
    if os.geteuid() == 0:
        os.execvp("runuser", ["runuser", "-u", "postgres", "--", sys.executable, __file__, *sys.argv[1:]])
    WfcTests.wfc, WfcTests.binary, WfcTests.migrations = map(Path, sys.argv[1:])
    unittest.main(argv=[sys.argv[0]], verbosity=2)
