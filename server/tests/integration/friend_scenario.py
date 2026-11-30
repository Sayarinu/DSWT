"""Two Companion clients at the HTTPS boundary, with synthetic legality decisions."""

from concurrent.futures import ThreadPoolExecutor
import os
import struct
import subprocess

from gateway_scenario import GatewayScenario, SNAPSHOT


class FriendScenario(GatewayScenario):
    def trainer(self, client):
        index = self.save_ids.index(client.save) + 1
        return struct.pack('<8H', 0x012b + index, 0x012c, 0x012d, 0, 0, 0, 0, 1000 + index)

    def command(self, client, action, body=b'', counter=0):
        if action in (1, 2):
            body = body[:-1] + self.trainer(client) + body[-1:]
        return self.frame(8, bytes([action]) + body, client, counter=counter, version=5)

    def confirm(self, client, code, pokemon):
        return self.frame(2, struct.pack('<Q', 1) + pokemon + bytes([1]) + code,
                          client, counter=1, version=5)

    def setup_room(self):
        a, b, outsider = (self.enroll(os.urandom(32)) for _ in range(3))
        create = self.command(a, 1, bytes([1]), 1)
        created = self.post(create)
        self.test.assertEqual(created[:3], (1, 2, 1))
        self.test.assertEqual(self.post(create), created)
        self.test.assertEqual(created[3][150:], bytes(16))
        code = created[3][:10]
        self.test.assertRegex(code, rb'^[0-9a-f]{10}$')
        self.test.assertEqual(self.post(self.command(b, 2, code + bytes([0]), 1))[0], 6)
        self.test.assertEqual(self.post(self.command(b, 2, code + bytes([1]), 1))[:3], (1, 2, 1))
        self.test.assertEqual(self.post(self.command(a, 4, code))[3][150:], self.trainer(b))
        self.test.assertEqual(self.post(self.command(outsider, 2, code + bytes([1]), 1))[0], 6)
        self.test.assertEqual(self.post(self.command(outsider, 4, code))[0], 6)
        for species in (3, 8):  # Illegal and ineligible for the peer's Platinum game.
            self.test.assertEqual(self.post(self.command(a, 3, code + bytes([0, 50]) + self.pokemon(species), 2))[0], 8)
        first, second = self.pokemon(7), self.pokemon(1)
        stage = self.command(a, 3, code + bytes([0, 50]) + first, 2)
        busy = self.release.with_suffix('.busy')
        busy.touch()
        self.test.assertEqual(self.post(stage)[:3], (11, 2, 1))
        busy.unlink()
        self.test.assertEqual(self.post(stage)[:3], (1, 3, 1))
        self.test.assertEqual(self.post(self.command(b, 3, code + bytes([1, 25]) + second, 2))[:3], (1, 3, 1))
        for owner, peer, level in ((a, second, 25), (b, first, 50)):
            view = self.post(self.command(owner, 4, code))[3]
            self.test.assertEqual((view[12], view[14:150]), (level, peer))
            self.test.assertEqual(view[150:], self.trainer(b if owner == a else a))
            self.test.assertEqual(self.post(self.command(owner, 6))[3], view)
        self.test.assertEqual(self.test.sql("SELECT count(*) FROM dswt.offers"), '0')
        return a, b, outsider, code, first, second

    def strict_room(self):
        host, guest = (self.enroll(os.urandom(32)) for _ in range(2))
        for malformed in (b'', bytes([7]), bytes([1, 2]), bytes([2]) + b'x' * 11):
            self.post(self.frame(8, malformed, host, counter=1, version=5), status=400)
        code = self.post(self.command(host, 1, bytes([0]), 1))[3][:10]
        self.test.assertEqual(self.post(self.command(guest, 2, code + bytes([0]), 1))[0], 1)
        custom = self.command(guest, 3, code + bytes([0, 50]) + self.pokemon(7), 2)
        self.test.assertEqual(self.post(custom)[0], 8)
        cancel = self.command(guest, 5, code, 2)
        self.test.assertEqual(self.post(cancel), self.post(cancel))
        self.test.assertEqual(self.post(self.command(host, 6))[3], bytes(166))
        self.test.assertEqual(self.post(self.command(guest, 2, code + bytes([0]), 3))[0], 6)
        self.test.assertEqual(self.test.sql("SELECT count(*) FROM dswt.offers"), '0')

    def join_budget(self):
        host, guest = (self.enroll(os.urandom(32)) for _ in range(2))
        room = self.post(self.command(host, 1, bytes([1]), 1))[3][:10]
        gen5 = self.enroll(os.urandom(32), variant=0x04140200)
        self.test.assertEqual(self.post(self.command(gen5, 2, room + bytes([1]), 1)), (6, 1, 1, b''))
        missing = b'0' * 10 if room != b'0' * 10 else b'f' * 10
        for code in (room, missing, room, missing):
            self.test.assertEqual(self.post(self.command(guest, 2, code + bytes([0]), 1)), (6, 1, 1, b''))
        self.test.assertEqual(self.post(self.command(guest, 2, room + bytes([1]), 1)), (11, 1, 1, b''))
        other = self.enroll(os.urandom(32))
        self.test.assertEqual(self.post(self.command(other, 2, room + bytes([1]), 1))[0], 1)

    def match(self, expected):
        result = subprocess.run([str(self.test.matcher_binary), '--match', os.urandom(16).hex()],
                       env=self.env, capture_output=True, timeout=10)
        self.test.assertEqual(result.returncode, 0 if expected else 1, result.stderr)

    def swap(self):
        a, b, outsider, code, first, second = self.setup_room()
        public = self.submit(outsider)[1]
        self.test.assertEqual(public[0], 1)
        confirm = self.confirm(a, code, first)
        busy = self.release.with_suffix('.busy')
        busy.touch()
        self.test.assertEqual(self.post(confirm)[:3], (11, 1, 1))
        busy.unlink()
        first_offer = self.post(confirm)
        self.test.assertEqual(first_offer[:3], (1, 2, 2))
        self.match(False)
        self.test.assertEqual(self.test.sql("SELECT count(*) FROM dswt.matches"), '0')
        # Drop the backend process between confirmations. A new instance must
        # return both the old receipt and the immutable preview from PostgreSQL.
        self.backend.terminate()
        self.backend.wait(timeout=5)
        self.first_enrollment = self.first_submission = None
        self.backend = self.start(self.test.gateway_fixture, DSWT_GATEWAY_FIXTURE_RELEASE=str(self.release))
        port = int(self.mark(self.backend, b'TEST_BACKEND ').split()[-1])
        self.gateway, self.port = self.start_gateway(port)
        self.test.assertEqual(self.post(confirm), first_offer)
        self.test.assertEqual(self.post(self.command(b, 6))[3][14:150], first)
        second_offer = self.post(self.confirm(b, code, second))
        self.test.assertEqual(second_offer[:3], (1, 2, 2))
        self.match(True)
        for owner, submitted, peer in ((a, first_offer, second), (b, second_offer, first)):
            trade = SNAPSHOT.unpack_from(submitted[3], 8)[0]
            collected = self.post(self.frame(5, trade, owner))
            self.test.assertEqual(collected[:3], (1, 2, 3))
            self.test.assertEqual(collected[3][138:], peer)
        self.test.assertEqual(self.test.sql("SELECT count(*) FROM dswt.matches"), '1')
        self.test.assertEqual(self.test.sql("SELECT count(*) FROM dswt.receipts WHERE delivery_kind=1"), '2')

    def cancel_sealed(self):
        a, b, _, code, first, second = self.setup_room()
        trades = []
        for player, pokemon in ((a, first), (b, second)):
            result = self.post(self.confirm(player, code, pokemon))
            self.test.assertEqual(result[0], 1)
            trades.append(SNAPSHOT.unpack_from(result[3], 8)[0])
        self.test.assertEqual(self.post(self.frame(4, trades[0], a, counter=2))[0], 1)
        self.match(False)
        for player, trade, own in zip((a, b), trades, (first, second)):
            delivery = self.post(self.frame(5, trade, player, version=3))
            self.test.assertEqual(delivery[0], 1)
            self.test.assertEqual(delivery[3][138:], own)
            self.test.assertEqual(SNAPSHOT.unpack_from(delivery[3])[1:3], (3, 2))
        self.test.assertEqual(self.test.sql("SELECT count(*) FROM dswt.receipts WHERE delivery_kind=2"), '2')

    def cancel_or_expire(self, expire):
        if expire:
            self.test.sql("ALTER TABLE dswt.friend_rooms ALTER expires_at SET DEFAULT (now()+interval '8 seconds')")
        a, b, outsider, code, first, second = self.setup_room()
        accepted = self.post(self.confirm(a, code, first))
        trade = SNAPSHOT.unpack_from(accepted[3], 8)[0]
        if expire:
            self.test.sql(f"SET statement_timeout='15s'; SELECT pg_sleep(greatest(0,extract(epoch FROM expires_at-clock_timestamp()))+.01) FROM dswt.friend_rooms WHERE code='{code.decode()}'")
            self.test.assertEqual(self.post(self.confirm(b, code, second))[0], 8)
        else:
            with ThreadPoolExecutor(max_workers=2) as workers:
                cancel = workers.submit(self.post, self.command(a, 5, code, 3))
                confirm = workers.submit(self.post, self.confirm(b, code, second))
                outcomes = (cancel.result()[0], confirm.result()[0])
            self.test.assertIn(outcomes, ((1, 8), (6, 1)))
            if outcomes == (6, 1):
                self.match(True)
                self.test.assertEqual(self.post(self.frame(5, trade, a))[3][138:], second)
                return
        if expire:
            # Fast-forward the retention worker after the immutable deadline.
            self.test.sql("""CREATE OR REPLACE FUNCTION dswt.friend_retention() RETURNS interval
                LANGUAGE sql IMMUTABLE AS $$ SELECT interval '0 seconds' $$;
                SELECT dswt.prune_friend_rooms()""")
            self.test.assertEqual(self.test.sql("SELECT count(*) FROM dswt.friend_members"), '0')
            self.test.assertEqual(self.test.sql("SELECT count(*) FROM dswt.friend_rooms"), '1')
        self.match(False)
        self.test.assertEqual(self.post(self.command(outsider, 2, code + bytes([1]), 1))[0], 6)
        collected = self.post(self.frame(5, trade, a, version=3))
        self.test.assertEqual((collected[0], collected[3][138:]), (1, first))
        self.test.assertEqual(SNAPSHOT.unpack_from(collected[3])[1:3], (3, 2))
        self.test.assertEqual(self.test.sql("SELECT count(*) FROM dswt.matches"), '0')
