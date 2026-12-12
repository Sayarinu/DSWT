"""Two independent GP clients exercise the retail friend flow against the real WFC listeners."""

from contextlib import contextmanager
import hashlib
import os
from pathlib import Path
import random
import socket
import subprocess
import time
import sys
import unittest

from test_wfc import CARTRIDGE_NAS, FINAL, NAS_HOST, WfcFixture, command

INVALID_GPSP_REQUEST = b"\\error\\\\err\\0\\errmsg\\Invalid GPSP request" + FINAL


def raw_frame(sock):
    result = bytearray()
    while not result.endswith(FINAL):
        byte = sock.recv(1)
        if not byte or len(result) >= 4096:
            raise AssertionError(f"Incomplete GP frame: {result!r}")
        result.extend(byte)
    return bytes(result)


class PeerConsole:
    """The second console uses its own byte-oriented encoder and key reader."""

    def __init__(self, test, ticket, gen_v):
        self.sock = test.connect()
        self.key = b""
        greeting = raw_frame(self.sock)
        server = self.field(greeting, b"challenge")
        client = b"Peer948"
        token = ticket["token"].encode()
        secret = hashlib.md5(ticket["challenge"].encode()).hexdigest().encode()

        def proof(first, second):
            return hashlib.md5(secret + bytes([32]) * 48 + token + first + second + secret).hexdigest().encode()

        family = {"gamename": "syachi2ds", "productid": 12230, "namespaceid": 16, "partnerid": 11} if gen_v else {
            "gamename": "pokemondpds", "productid": 10727, "namespaceid": 0}
        self.send("login", id=1, challenge=client, port=12345, authtoken=token, response=proof(client, server), **family)
        response = raw_frame(self.sock)
        test.assertEqual(self.field(response, b"proof"), proof(server, client))
        self.key = self.field(response, b"sesskey")
        self.pid = self.field(response, b"profileid").decode()

    @staticmethod
    def field(frame, key):
        return frame.split(b"\\" + key + b"\\", 1)[1].split(b"\\", 1)[0]

    def send(self, name, value=b"", **fields):
        if self.key:
            fields["sesskey"] = self.key
        tokens = [b"", name.encode(), value]
        for key, item in fields.items():
            tokens.extend((key.encode(), item if isinstance(item, bytes) else str(item).encode()))
        self.sock.sendall(b"\\".join(tokens) + FINAL)


def friend_code(pid, gen_v):
    profile = int(pid)
    data = profile.to_bytes(4, "little") + (b"JARI" if gen_v else b"JADA")
    if gen_v:
        check = hashlib.md5(data).digest()[0] >> 1
    else:
        check = 0
        for octet in data:
            check ^= octet
            for _ in range(8):
                check = ((check << 1) ^ (7 if check & 128 else 0)) & 255
        check &= 127
    return f"{(check << 32) | profile:012d}"


class FriendsTests(WfcFixture):
    def gpsp(self, frame):
        with socket.create_connection(("127.0.0.1", self.gpsp_port), timeout=3) as sock:
            sock.sendall(frame)
            chunks = bytearray()
            while part := sock.recv(4096):
                chunks.extend(part)
                self.assertLessEqual(len(chunks), 4096)
            return bytes(chunks)

    @contextmanager
    def database_lock(self, statement):
        with subprocess.Popen(["psql", "-XAtq", "-v", "ON_ERROR_STOP=1", "-d", self.database], env=self.env,
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as holder:
            try:
                holder.stdin.write(f"BEGIN; {statement}; SELECT 'locked';\n")
                holder.stdin.flush()
                self.assertEqual(holder.stdout.readline().strip(), "locked")
                yield
            finally:
                holder.stdin.close()

    def flow(self, gen_v, *, first_login=False, left_host=NAS_HOST, peer_host=NAS_HOST):
        self.launch()
        save = "IRAJ" if gen_v else "ADAJ"

        # A first login has no save code yet, only the cartridge's game code.
        def left_ticket():
            if first_login:
                return self.ticket("", "IRBO" if gen_v else "IPKE", host=left_host)
            return self.ticket(save + "01234ab", host=left_host)

        name = "000000123" + save + "7654321"
        left, a = self.login(left_ticket(), gen_v=gen_v)
        pid, key = a["profileid"], a["sesskey"]
        if gen_v:
            self.assertEqual(self.receive(left), {"bdy": "0", "list": ""})

        local_name = "000000987" + save + "01234ab"
        left.sendall(command("updatepro", sesskey=key, lastname=local_name) + command("ka"))
        self.assertIn("ka", self.receive(left))
        pal_pad_code = friend_code(pid, gen_v)

        def peer_login():
            ticket = self.nas("login", userid="0000123456799", gsbrcd=save + "7654321",
                              gamecd="IREO" if gen_v else "CPUE", host=peer_host)
            return PeerConsole(self, ticket, gen_v)

        peer = peer_login()
        if gen_v:
            self.assertEqual(raw_frame(peer.sock), b"\\bdy\\0\\list\\" + FINAL)
        peer.send("updatepro", lastname=name)
        peer.send("ka")
        self.assertEqual(raw_frame(peer.sock), command("ka"))

        search_context = dict(profileid=pid, sesskey=key, namespaceid=16 if gen_v else 0)
        if gen_v:
            search_context["partnerid"] = 11
        self.assertEqual(self.gpsp(command("search", lastname="unknown", **search_context)), b"\\bsrdone\\\\more\\0" + FINAL)
        matches = self.gpsp(command("search", lastname=name, **search_context))
        discovered = PeerConsole.field(matches, b"bsr").decode()
        self.assertEqual(matches, f"\\bsr\\{peer.pid}\\lastname\\{name}\\bsrdone\\\\more\\0".encode() + FINAL)
        self.assertEqual(self.gpsp(command("search", lastname=name, **(search_context | {"sesskey": "wrong"}))),
                         INVALID_GPSP_REQUEST)

        left.sendall(f"\\bm\\1\\sesskey\\{key}\\t\\{peer.pid}\\msg\\private".encode() + FINAL)
        self.assertIn("error", self.receive(left))
        peer.send("logout")
        self.assertEqual(peer.sock.recv(1), b"")
        left.sendall(command("addbuddy", sesskey=key, newprofileid=discovered, reason="Pal Pad") + command("ka"))
        self.assertIn("ka", self.receive(left))
        self.shutdown(self.process)
        self.launch()
        left, a = self.login(left_ticket(), gen_v=gen_v)
        key = a["sesskey"]
        if gen_v:
            self.assertEqual(self.receive(left), {"bdy": "0", "list": ""})
        peer = peer_login()
        if gen_v:
            self.assertEqual(raw_frame(peer.sock), b"\\bdy\\0\\list\\" + FINAL)
        request = raw_frame(peer.sock)
        self.assertEqual(peer.field(request, b"bm"), b"2")
        self.assertEqual(peer.field(request, b"f"), pid.encode())
        reason, sig = peer.field(request, b"msg").split(b"|signed|")
        self.assertEqual(reason, b"Pal Pad")
        self.assertRegex(sig, rb"^[0-9a-f]{32}$")
        registered = str(int(pal_pad_code) & 0xffffffff)
        self.assertEqual(peer.field(request, b"f").decode(), registered)
        peer.send("getprofile", profileid=registered, id=2)
        self.assertEqual(peer.field(raw_frame(peer.sock), b"lastname").decode(), local_name)
        peer.send("authadd", fromprofileid=pid, sig=b"x" * 32)
        peer.send("ka")
        self.assertEqual(raw_frame(peer.sock), command("ka"))

        stat, loc = "/SCM/2/SCN/1/VER/" + ("90/LCK/0" if gen_v else "3"), "AP8A+/=="
        left.sendall(f"\\status\\6\\sesskey\\{key}\\statstring\\{stat}\\locstring\\{loc}".encode() + FINAL + command("ka"))
        self.assertIn("ka", self.receive(left))
        peer.send("authadd", fromprofileid=pid, sig=sig)
        authorised = {"bm": "4" if gen_v else "1", "f": peer.pid,
                      "msg": "" if gen_v else "I have authorized your request to add me to your list"}
        self.assertEqual(self.receive(left), authorised)
        # Gen V deletes a status sender it cannot yet map to a PID. The auth callback resolves
        # the login name with getprofile and must see its pi before the first status.
        left.sendall(command("getprofile", sesskey=key, profileid=peer.pid, id=3))
        if gen_v:
            self.assertEqual(self.receive(left)["lastname"], name)
        self.assertEqual(self.receive(left)["bm"], "100")
        if not gen_v:
            self.assertEqual(self.receive(left)["lastname"], name)
        status_msg = f"|s|6|ss|{stat}|ls|{loc}|p|0"
        self.assertEqual(raw_frame(peer.sock), f"\\bm\\100\\f\\{pid}\\msg\\{status_msg}".encode() + FINAL)

        # A numeric friend code yields a PID directly for the reciprocal request.
        peer.send("addbuddy", newprofileid=registered, reason="")
        reverse = self.receive(left)
        self.assertEqual((reverse["bm"], reverse["f"]), ("2", peer.pid))
        left.sendall(command("authadd", sesskey=key, fromprofileid=peer.pid, sig=reverse["msg"].split("|signed|")[1]))
        notice = raw_frame(peer.sock)
        self.assertEqual(peer.field(notice, b"bm").decode(), authorised["bm"])
        self.assertEqual(peer.field(notice, b"msg").decode(), authorised["msg"])
        peer.send("status", b"4", statstring="/SCM/2/SCN/2", locstring="AAEC/v8=")
        self.assertEqual(self.receive(left), {"bm": "100", "f": peer.pid,
                         "msg": "|s|4|ss|/SCM/2/SCN/2|ls|AAEC/v8=|p|0"})

        prefix = b"GPCM90vMAT" if gen_v else b"GPCM3vMAT"
        for opcode in (b"\x01", b"\x0d"):
            payload = prefix + opcode + b"123/456/0"
            peer.send("bm", b"1", t=pid, msg=payload)
            self.assertEqual(raw_frame(left), b"\\bm\\1\\f\\" + peer.pid.encode() + b"\\msg\\" + payload + FINAL)
        # Only the service may issue control frames, even between confirmed buddies.
        controls = {"100": "|s|1|ip|0|p|0", "2": "test|signed|" + "a"*32, "4": "", "5": "",
                    "6": "", "102": "1", "103": "1", "1": "I have authorized your request to add me to your list"}
        for kind, message in controls.items():
            left.sendall(f"\\bm\\{kind}\\sesskey\\{key}\\t\\{peer.pid}\\msg\\{message}".encode() + FINAL)
            self.assertIn("error", self.receive(left))
        left.sendall(f"\\bm\\1\\sesskey\\{key}\\t\\{peer.pid}\\msg\\ready".encode() + FINAL)
        self.assertEqual(raw_frame(peer.sock), f"\\bm\\1\\f\\{pid}\\msg\\ready".encode() + FINAL)
        if gen_v:
            self.assertEqual(self.gpsp(command("otherslist", profileid=pid, sesskey=key, namespaceid=16,
                                               numopids=2, opids=f"{pid}|{peer.pid}")),
                             f"\\otherslist\\\\o\\{peer.pid}\\oldone\\".encode() + FINAL)
        metrics = self.metrics()
        for label in ("buddy_authorisations_total 2", 'forwarded_messages_total{type="1"} 3', "status_updates_total 2"):
            self.assertIn("dswt_wfc_" + label + "\n", metrics)
        peer.sock.close()
        offline = {"bm": "100", "f": peer.pid, "msg": "|s|0|ss||ls||p|0"}
        self.assertEqual(self.receive(left), offline)
        left.sendall(f"\\bm\\1\\sesskey\\{key}\\t\\{peer.pid}\\msg\\expired".encode() + FINAL + command("ka"))
        self.assertIn("ka", self.receive(left))
        peer = peer_login()
        if gen_v:
            self.assertEqual(self.receive(peer.sock), {"bdy": "1", "list": pid})
        self.assertEqual(peer.field(raw_frame(peer.sock), b"msg").decode(), status_msg)
        self.assertEqual(self.receive(left)["bm"], "100")

        self.shutdown(self.process)
        self.stop()
        self.start()
        self.launch()
        left, a = self.login(left_ticket(), gen_v=gen_v)
        if gen_v:
            self.assertEqual(self.receive(left), {"bdy": "1", "list": peer.pid})
        else:
            self.assertEqual(self.receive(left), offline)
        left.sendall(command("delbuddy", sesskey=a["sesskey"], delprofileid=peer.pid) + command("ka"))
        self.assertIn("ka", self.receive(left))
        peer = peer_login()
        if gen_v:
            self.assertEqual(self.receive(peer.sock), {"bdy": "0", "list": ""})
        peer.send("bm", b"1", t=pid, msg=b"gone")
        self.assertIn("error", self.receive(peer.sock))
        self.assertEqual(friend_code(12345678, gen_v), "283480187214" if gen_v else "077321757006")

    def test_gen_iv_pal_pad_and_reservation(self):
        self.flow(False)

    def test_gen_v_pal_pad_and_reservation(self):
        self.flow(True)

    def test_gen_iv_pal_pad_after_a_first_login_without_a_save_code(self):
        self.flow(False, first_login=True, left_host=CARTRIDGE_NAS)

    def test_gen_v_pal_pad_after_a_first_login_without_a_save_code(self):
        self.flow(True, first_login=True, left_host=CARTRIDGE_NAS)

    def test_gen_iv_pal_pad_between_two_cartridge_hosts(self):
        self.flow(False, left_host=CARTRIDGE_NAS, peer_host=CARTRIDGE_NAS)

    def test_gen_v_pal_pad_between_two_cartridge_hosts(self):
        self.flow(True, left_host=CARTRIDGE_NAS, peer_host=CARTRIDGE_NAS)

    def test_offline_authorisation_replays_and_live_deletion_revokes_routing(self):
        self.launch()
        left, a = self.login(self.ticket("IRAJ01234ab"), gen_v=True)
        self.receive(left)
        peer = PeerConsole(self, self.ticket("IRAJ7654321"), True)
        self.receive(peer.sock)
        request = command("addbuddy", sesskey=a["sesskey"], newprofileid=peer.pid, reason="")
        left.sendall(request + request + command("ka"))
        self.assertIn("ka", self.receive(left))
        notice = self.receive(peer.sock)
        sig = notice["msg"].split("|signed|")[1]
        left.sendall(command("logout", sesskey=a["sesskey"]))
        self.assertEqual(left.recv(1), b"")
        peer.send("authadd", fromprofileid=a["profileid"], sig=sig)
        self.assertEqual(self.receive(peer.sock)["msg"], "|s|0|ss||ls||p|0")
        self.shutdown(self.process)
        self.launch()
        left, a = self.login(self.ticket("IRAJ01234ab"), gen_v=True)
        self.assertEqual(self.receive(left), {"bdy": "1", "list": peer.pid})
        self.assertEqual(self.receive(left), {"bm": "4", "f": peer.pid, "msg": ""})
        left.sendall(command("getprofile", sesskey=a["sesskey"], profileid=peer.pid, id=8))
        self.assertEqual(self.receive(left)["profileid"], peer.pid)
        self.assertEqual(self.receive(left)["msg"], "|s|0|ss||ls||p|0")
        peer = PeerConsole(self, self.ticket("IRAJ7654321"), True)
        self.assertEqual(self.receive(peer.sock)["list"], a["profileid"])
        self.assertEqual(self.receive(peer.sock)["bm"], "100")
        self.assertEqual(self.receive(left)["bm"], "100")
        left.sendall(command("delbuddy", sesskey=a["sesskey"], delprofileid=peer.pid))
        self.assertEqual(self.receive(peer.sock)["msg"], "|s|0|ss||ls||p|0")
        self.assertEqual(self.receive(peer.sock), {"bm": "6", "f": a["profileid"], "msg": ""})
        peer.send("bm", b"1", t=a["profileid"], msg=b"gone")
        self.assertIn("error", self.receive(peer.sock))

    def test_pending_and_total_roster_limits(self):
        self.launch()
        left, a = self.login(self.ticket())
        # Pre-fill two offline profiles to each limit to avoid 96 redundant logins.
        ids = self.sql(f"INSERT INTO dswt.wfc_profiles(userid,gsbrcd) "
                       f"SELECT {a['userid']}, 'ADAJ'||lpad(i::text,7,'0') FROM generate_series(1,66) i "
                       "RETURNING profileid").splitlines()
        inbox, full = ids[:2]
        for target, size, authorised in ((inbox, 32, "false"), (full, 64, "true")):
            others = ",".join(ids[2:2+size])
            self.sql("INSERT INTO dswt.wfc_buddies(requester,recipient,reason,signature,authorised) "
                     f"SELECT profileid,{target},'',repeat('a',32),{authorised} FROM dswt.wfc_profiles "
                     f"WHERE profileid IN ({others})")
            left.sendall(command("addbuddy", sesskey=a["sesskey"], newprofileid=target, reason=""))
            self.assertIn("error", self.receive(left))
            self.assertEqual(self.sql(f"SELECT count(*) FROM dswt.wfc_buddies WHERE recipient={target}"), str(size))
            self.sql(f"DELETE FROM dswt.wfc_buddies WHERE requester={ids[2]} AND recipient={target}")
            left.sendall(command("addbuddy", sesskey=a["sesskey"], newprofileid=target, reason="") + command("ka"))
            self.assertIn("ka", self.receive(left))
            self.assertEqual(self.sql(f"SELECT count(*) FROM dswt.wfc_buddies WHERE recipient={target}"), str(size))
        self.assertIn('dswt_wfc_failures_total{reason="capacity"} 2\n', self.metrics())

    def test_receipt_contention_keeps_session_and_replays_authorisation(self):
        self.launch()
        ticket = self.ticket("IRAJ01234ab")
        left, a = self.login(ticket, gen_v=True)
        self.receive(left)
        peer = PeerConsole(self, self.ticket("IRAJ7654321"), True)
        self.receive(peer.sock)
        left.sendall(command("addbuddy", sesskey=a["sesskey"], newprofileid=peer.pid, reason=""))
        sig = self.receive(peer.sock)["msg"].split("|signed|")[1]
        peer.send("authadd", fromprofileid=a["profileid"], sig=sig)
        notice = {"bm": "4", "f": peer.pid, "msg": ""}
        self.assertEqual(self.receive(left), notice)
        with self.database_lock("LOCK TABLE dswt.wfc_buddies IN SHARE MODE"):
            left.settimeout(8)
            left.sendall(command("getprofile", sesskey=a["sesskey"], profileid=peer.pid, id=2) + command("ka"))
            self.assertEqual(self.receive(left)["profileid"], peer.pid)
            # These frames follow the receipt's database lock timeout in the same writer.
            self.assertEqual(self.receive(left)["bm"], "100")
            self.assertIn("ka", self.receive(left))
            self.assertEqual(self.sql("SELECT notice_pending FROM dswt.wfc_buddies"), "t")
            self.assertIn('dswt_wfc_failures_total{reason="capacity"} 1\n', self.metrics())
        left.sendall(command("logout", sesskey=a["sesskey"]))
        self.assertEqual(left.recv(1), b"")
        left, a = self.login(ticket, gen_v=True)
        self.assertEqual(self.receive(left)["list"], peer.pid)
        self.assertEqual(self.receive(left), notice)
        left.sendall(command("getprofile", sesskey=a["sesskey"], profileid=peer.pid, id=3))
        self.assertEqual(self.receive(left)["profileid"], peer.pid)
        self.assertEqual(self.receive(left)["bm"], "100")
        self.assertEqual(self.sql("SELECT notice_pending FROM dswt.wfc_buddies"), "f")

    def test_expiry_removes_only_old_pending_requests(self):
        self.launch()
        left, a = self.login(self.ticket())
        old, recent, friend = self.sql(
            f"INSERT INTO dswt.wfc_profiles(userid,gsbrcd) SELECT {a['userid']}, 'ADAJ000000'||i "
            "FROM generate_series(1,3) i RETURNING profileid").splitlines()
        for target in (old, recent, friend):
            left.sendall(command("addbuddy", sesskey=a["sesskey"], newprofileid=target, reason=""))
        left.sendall(command("ka"))
        self.assertIn("ka", self.receive(left))
        self.sql(f"UPDATE dswt.wfc_buddies SET requested_at=now()-interval '31 days', authorised=(recipient={friend})")
        self.sql(f"UPDATE dswt.wfc_buddies SET requested_at=now()-interval '29 days' WHERE recipient={recent}")
        # Retrying a pending request cannot extend its lifetime.
        left.sendall(command("addbuddy", sesskey=a["sesskey"], newprofileid=old, reason="retry") + command("ka"))
        self.assertIn("ka", self.receive(left))
        self.shutdown(self.process)
        self.launch()
        deadline = time.monotonic() + 5
        while self.sql(f"SELECT count(*) FROM dswt.wfc_buddies WHERE recipient={old}") != "0":
            self.assertLess(time.monotonic(), deadline)
            time.sleep(0.02)
        self.assertEqual(self.sql("SELECT recipient,authorised FROM dswt.wfc_buddies ORDER BY recipient").splitlines(),
                         [recent + "|f", friend + "|t"])
        left, a = self.login(self.ticket())
        self.assertEqual(self.receive(left)["f"], friend)
        left.sendall(command("addbuddy", sesskey=a["sesskey"], newprofileid=old, reason="new") + command("ka"))
        self.assertIn("ka", self.receive(left))
        self.assertEqual(self.sql(f"SELECT reason FROM dswt.wfc_buddies WHERE recipient={old}"), "new")

    def test_gpsp_completes_rate_limited_and_unavailable_searches(self):
        self.launch(WT_WFC_MESSAGES_PER_SECOND="1")
        left, a = self.login(self.ticket("IRAJ01234ab"), gen_v=True)
        self.receive(left)
        peer = PeerConsole(self, self.ticket("IRAJ7654321"), True)
        self.receive(peer.sock)
        peer.send("updatepro", lastname="pal")
        left.sendall(command("addbuddy", sesskey=a["sesskey"], newprofileid=peer.pid, reason=""))
        sig = self.receive(peer.sock)["msg"].split("|signed|")[1]
        peer.send("authadd", fromprofileid=a["profileid"], sig=sig)
        self.assertEqual(self.receive(left)["bm"], "4")

        context = dict(profileid=a["profileid"], sesskey=a["sesskey"], namespaceid=16)
        search = command("search", lastname="pal", partnerid=11, **context)
        empty = b"\\bsrdone\\\\more\\0" + FINAL
        match = f"\\bsr\\{peer.pid}\\lastname\\pal".encode() + empty
        reverse = command("otherslist", numopids=1, opids=peer.pid, **context)
        roster = f"\\otherslist\\\\o\\{peer.pid}\\oldone\\".encode() + FINAL
        with self.database_lock("LOCK TABLE dswt.wfc_profiles IN ACCESS EXCLUSIVE MODE"):
            self.assertEqual(self.gpsp(search), empty)
            for _ in range(6):
                self.assertEqual(self.gpsp(reverse), roster)
        self.assertIn('dswt_wfc_failures_total{reason="internal"} 1\n', self.metrics())
        self.assertIn("dswt_wfc_gpsp_searches_total 6\n", self.metrics())
        self.assertEqual(self.gpsp(search), match)
        for _ in range(12):
            reply = self.gpsp(search)
            if reply == empty:
                break
            self.assertEqual(reply, match)
        else:
            self.fail("profile search rate limit did not take effect")
        self.assertIn('dswt_wfc_failures_total{reason="rate"} 1\n', self.metrics())
        self.assertEqual(self.gpsp(reverse), roster)
        self.assertEqual(self.gpsp(command("search", lastname="", partnerid=11, **context)), INVALID_GPSP_REQUEST)
        self.assertEqual(self.gpsp(command("search", lastname="pal", partnerid=0, **context)), INVALID_GPSP_REQUEST)

    def test_namespace_caps_rates_and_malformed_requests(self):
        self.launch(WT_WFC_GPSP_CONNECTIONS="1", WT_WFC_MESSAGES_PER_SECOND="1")
        left, a = self.login(self.ticket())
        peer = PeerConsole(self, self.ticket("IRAJ7654321"), True)
        self.receive(peer.sock)
        peer.send("updatepro", lastname="private")
        peer.send("ka")
        self.assertIn("ka", self.receive(peer.sock))
        left.sendall(command("addbuddy", sesskey=a["sesskey"], newprofileid=peer.pid, reason=""))
        self.assertIn("error", self.receive(left))
        context = dict(sesskey=a["sesskey"], profileid=a["profileid"], namespaceid=0)
        self.assertEqual(self.gpsp(command("search", lastname="private", **context)), b"\\bsrdone\\\\more\\0" + FINAL)
        with socket.create_connection(("127.0.0.1", self.gpsp_port), timeout=3) as held:
            held.sendall(b"\\search\\")
            with socket.create_connection(("127.0.0.1", self.gpsp_port), timeout=3) as full:
                self.assertEqual(full.recv(1), b"")
            left.sendall(command("ka"))
            self.assertIn("ka", self.receive(left))
        for i in range(6):
            left.sendall(f"\\status\\1\\sesskey\\{a['sesskey']}\\statstring\\{i}\\locstring\\".encode() + FINAL)
        self.assertIn("error", self.receive(left))
        self.assertRegex(self.metrics(), r'dswt_wfc_failures_total\{reason="rate"\} [1-9]\d*')
        rng = random.Random(948)
        for _ in range(12):
            self.assertEqual(self.gpsp(b"\\search\\\\lastname\\" + rng.randbytes(20) + FINAL), INVALID_GPSP_REQUEST)
        self.assertIn("error", self.login(self.ticket("IRAJ7654321"))[1])


if __name__ == "__main__":
    if os.geteuid() == 0:
        os.execvp("runuser", ["runuser", "-u", "postgres", "--", sys.executable, __file__, *sys.argv[1:]])
    FriendsTests.wfc, FriendsTests.binary, FriendsTests.migrations = map(Path, sys.argv[1:])
    unittest.main(argv=[sys.argv[0]], verbosity=2)
