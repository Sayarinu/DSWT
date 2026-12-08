"""Exercise the migration/replay tool and schema against a private PostgreSQL cluster."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import http.client
import os
from pathlib import Path
import shutil
import selectors
import struct
import socket
import threading
import subprocess
import sys
import tempfile
import time
import unittest
import uuid


def identifier(value):
    return str(uuid.UUID(int=value))


def literal(value):
    return "'" + value.replace("'", "''") + "'"


def blob(value):
    return "decode(" + literal(value.hex()) + ", 'hex')"


class LedgerFixture(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory(prefix="dswt-ledger-", dir="/tmp")
        cls.root = Path(cls.directory.name)
        cls.data = cls.root / "data"
        cls.pg_bin = Path(subprocess.check_output(["pg_config", "--bindir"], text=True).strip())
        cls.env = {key: value for key, value in os.environ.items()
                   if not key.startswith("PG") and key != "DSWT_DATABASE_URL"}
        cls.env.update(PGHOST=str(cls.root), PGPORT="55432", PGUSER="ledger_owner", PGCONNECT_TIMEOUT="3",
                       PGOPTIONS="-c statement_timeout=5000 -c lock_timeout=3000")
        subprocess.run([str(cls.pg_bin / "initdb"), "-D", str(cls.data), "-A", "trust",
                        "-U", "ledger_owner", "--no-locale", "--encoding=UTF8"],
                       check=True, capture_output=True, env=cls.env)
        cls.start()
        cls.serial = 0

    @classmethod
    def start(cls, *, durable=True):
        fsync = "on" if durable else "off"
        subprocess.run([str(cls.pg_bin / "pg_ctl"), "-D", str(cls.data), "-l", str(cls.root / "postgres.log"),
                        "-o", f"-k {cls.root} -p 55432 -c listen_addresses='' -c shared_buffers=16MB "
                              f"-c max_connections=16 -c fsync={fsync} -c full_page_writes=on", "-w", "start"],
                       check=True, capture_output=True, env=cls.env)

    @classmethod
    def stop(cls):
        subprocess.run([str(cls.pg_bin / "pg_ctl"), "-D", str(cls.data), "-m", "immediate", "-w", "stop"],
                       check=True, capture_output=True, env=cls.env)

    @classmethod
    def tearDownClass(cls):
        cls.stop()
        cls.directory.cleanup()

    def setUp(self):
        type(self).serial += 1
        self.database = f"case_{self.serial}"
        self.sql(f"CREATE DATABASE {self.database}", database="postgres")
        self.tool("migrate", str(self.migrations))

    def sql(self, text, *, ok=True, database=None):
        result = subprocess.run(["psql", "-X", "-A", "-t", "-q", "-v", "ON_ERROR_STOP=1",
                                 "--dbname", database or self.database], input=text,
                                capture_output=True, text=True, env=self.env)
        if ok:
            self.assertEqual(result.returncode, 0, result.stderr)
        else:
            self.assertNotEqual(result.returncode, 0, "Unexpected successful database command")
        return result.stdout.strip()

    def tool(self, *arguments, ok=True):
        env = dict(self.env, PGDATABASE=self.database)
        result = subprocess.run([str(self.binary), *arguments], env=env, capture_output=True, text=True)
        if ok:
            self.assertEqual(result.returncode, 0, result.stderr)
        else:
            self.assertNotEqual(result.returncode, 0, "Unexpected successful ledger command")
        return result.stdout + result.stderr


class LedgerTests(LedgerFixture):
    def enroll(self, owner=1, variant=1, *, ok=True):
        # Schemas before 0004 have no variant table; their upgrade backfills code 1.
        if self.sql("SELECT to_regclass('dswt.identity_variants') IS NULL") == "t":
            variant = None
        self.sql(f"""BEGIN;
            INSERT INTO dswt.save_identities(save_id,enrollment_id,credential_verifier)
                VALUES ('{identifier(owner)}','{identifier(owner + 100)}',{blob(bytes([owner]) * 32)});
            INSERT INTO dswt.trade_events(save_id,sequence,kind,state)
                VALUES ('{identifier(owner)}',1,1,0);
            {"" if variant is None else f"INSERT INTO dswt.identity_variants VALUES ('{identifier(owner)}',{variant});"}
            COMMIT;""", ok=ok)

    def submit_sql(self, owner=1, *, trade=None, asset=None, operation=None, sequence=2, counter=1,
                   destinations=2):
        trade = trade or owner + 1000
        asset = asset or owner + 2000
        operation = operation or owner + 3000
        payload = bytes(136)
        digest = hashlib.sha256(payload).digest()
        # Schemas before 0005 have no destination table; their upgrade backfills Platinum only.
        if self.sql("SELECT to_regclass('dswt.offer_destinations') IS NULL") == "t":
            destinations = None
        # Schemas from 0006 record each offer's name screening; Submit records a pass.
        preferences = self.sql("SELECT to_regclass('dswt.offer_preferences') IS NOT NULL") == "t"
        screened = self.sql("SELECT to_regclass('dswt.offer_screenings') IS NOT NULL") == "t"
        return f"""
            INSERT INTO dswt.payloads VALUES ('{identifier(asset)}',{blob(payload)},{blob(digest)});
            INSERT INTO dswt.offers(trade_id,save_id,offered_asset_id,state,receipt_id,last_event) VALUES
                ('{identifier(trade)}','{identifier(owner)}','{identifier(asset)}',1,NULL,{sequence});
            {"" if destinations is None else
             f"INSERT INTO dswt.offer_destinations VALUES ('{identifier(trade)}',{destinations});"}
            {f"INSERT INTO dswt.offer_preferences VALUES ('{identifier(trade)}',false,false);" if preferences else ""}
            {f"INSERT INTO dswt.offer_screenings VALUES ('{identifier(trade)}',1,false);" if screened else ""}
            INSERT INTO dswt.ownership VALUES
                ('{identifier(asset)}','{identifier(owner)}','{identifier(trade)}',1,{sequence});
            INSERT INTO dswt.operations VALUES ('{identifier(owner)}','{identifier(operation)}',
                {counter},2,{blob(bytes([3]) * 32)},1,{sequence},{blob(bytes(146))});
            INSERT INTO dswt.trade_events(save_id,sequence,kind,trade_id,operation_id,
                asset_id,payload_sha256,state) VALUES ('{identifier(owner)}',{sequence},2,
                '{identifier(trade)}','{identifier(operation)}','{identifier(asset)}',{blob(digest)},1);
        """

    def submit(self, owner=1, **options):
        self.sql("BEGIN;" + self.submit_sql(owner, **options) + "COMMIT;")

    def cancel(self, owner=1):
        trade, asset, operation, receipt = [identifier(owner + delta) for delta in (1000, 2000, 4000, 5000)]
        self.sql(f"""BEGIN;
            INSERT INTO dswt.receipts VALUES ('{receipt}','{trade}','{identifier(owner)}','{asset}',2,NULL);
            UPDATE dswt.offers SET state=3,receipt_id='{receipt}',last_event=3 WHERE trade_id='{trade}';
            UPDATE dswt.ownership SET location=2,last_event=3 WHERE asset_id='{asset}';
            INSERT INTO dswt.operations VALUES ('{identifier(owner)}','{operation}',2,4,
                {blob(bytes([4]) * 32)},1,3,{blob(bytes(146))});
            INSERT INTO dswt.trade_events(save_id,sequence,kind,trade_id,operation_id,asset_id,
                payload_sha256,receipt_id,state) VALUES ('{identifier(owner)}',3,4,'{trade}','{operation}',
                '{asset}',{blob(hashlib.sha256(bytes(136)).digest())},'{receipt}',3);
            COMMIT;""")

    def acknowledge(self, owner=1):
        trade, operation, receipt = [identifier(owner + delta) for delta in (1000, 6000, 5000)]
        asset = self.sql(f"SELECT asset_id FROM dswt.receipts WHERE receipt_id='{receipt}'")
        counter, sequence = self.sql("SELECT next_counter||':'||(event_highwater+1) FROM dswt.save_identities "
                                     f"WHERE save_id='{identifier(owner)}'").split(':')
        self.sql(f"""BEGIN;
            UPDATE dswt.offers SET state=4,last_event={sequence} WHERE trade_id='{trade}';
            UPDATE dswt.ownership SET location=3,last_event={sequence} WHERE asset_id='{asset}';
            INSERT INTO dswt.operations VALUES ('{identifier(owner)}','{operation}',{counter},6,
                {blob(bytes([6]) * 32)},1,{sequence},{blob(bytes(146))});
            INSERT INTO dswt.acknowledgements VALUES ('{receipt}','{identifier(owner)}','{operation}',
                {blob(hashlib.sha256(bytes(136)).digest())},18446744073709551615);
            INSERT INTO dswt.trade_events(save_id,sequence,kind,trade_id,operation_id,asset_id,
                payload_sha256,receipt_id,state) VALUES ('{identifier(owner)}',{sequence},5,'{trade}','{operation}',
                '{asset}',{blob(hashlib.sha256(bytes(136)).digest())},'{receipt}',4);
            COMMIT;""")

    def match_sql(self, sequences=None, *, record_attempt=True):
        match = identifier(7001)
        text = f"INSERT INTO dswt.matches VALUES ('{match}','{identifier(8001)}'," \
               f"'{identifier(1001)}','{identifier(1002)}');"
        if record_attempt:
            text += f"INSERT INTO dswt.matcher_attempts VALUES ('{identifier(8001)}','{match}');"
        for owner in (1, 2):
            sequence = (sequences or {}).get(owner, 3)
            peer = 3 - owner
            trade, receipt = identifier(owner + 1000), identifier(owner + 5000)
            asset = identifier(peer + 2000)
            text += f"""
                INSERT INTO dswt.receipts VALUES ('{receipt}','{trade}','{identifier(owner)}',
                    '{asset}',1,'{match}');
                UPDATE dswt.offers SET state=2,receipt_id='{receipt}',last_event={sequence} WHERE trade_id='{trade}';
                UPDATE dswt.ownership SET save_id='{identifier(owner)}',trade_id='{trade}',location=2,
                    last_event={sequence} WHERE asset_id='{asset}';
                INSERT INTO dswt.trade_events(save_id,sequence,kind,trade_id,asset_id,payload_sha256,
                    receipt_id,state) VALUES ('{identifier(owner)}',{sequence},3,'{trade}','{asset}',
                    {blob(hashlib.sha256(bytes(136)).digest())},'{receipt}',2);
            """
        return text

    def rejection_sql(self, owner=1, sequence=2, counter=1, operation=None):
        operation = operation or owner + 3000
        return f"""
            INSERT INTO dswt.operations VALUES ('{identifier(owner)}','{identifier(operation)}',{counter},2,
                {blob(bytes([3]) * 32)},8,{sequence},{blob(b'')});
            INSERT INTO dswt.trade_events(save_id,sequence,kind,operation_id,payload_sha256,state)
                VALUES ('{identifier(owner)}',{sequence},6,'{identifier(operation)}',
                    {blob(hashlib.sha256(bytes(136)).digest())},0);
        """

    def test_empty_and_existing_migrations_and_replay(self):
        self.assertIn("events: 0", self.tool("verify"))
        self.enroll()
        self.submit()
        before = self.tool("verify")
        self.tool("migrate", str(self.migrations))
        self.assertEqual(self.tool("verify"), before)
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.payloads"), "1")

    def test_forward_migration_is_atomic_and_checksummed(self):
        self.enroll()
        copied = self.root / self.database
        shutil.copytree(self.migrations, copied)
        installed_count = len(list(self.migrations.glob("*.sql")))
        upgrade = copied / f"{installed_count + 1:04d}_upgrade.sql"
        upgrade.write_text("CREATE TABLE dswt_meta.upgrade_test(id integer); SELECT missing_function();")
        self.tool("migrate", str(copied), ok=False)
        self.assertEqual(self.sql("SELECT to_regclass('dswt_meta.upgrade_test') IS NULL"), "t")
        self.assertEqual(self.sql("SELECT count(*) FROM dswt_meta.schema_migrations"), str(installed_count))
        upgrade.write_text("CREATE TABLE dswt_meta.upgrade_test(id integer);")
        self.tool("migrate", str(copied))
        self.tool("verify")
        upgrade.write_text(upgrade.read_text() + "\n-- changed")
        self.assertIn("changed", self.tool("migrate", str(copied), ok=False))
        self.tool("migrate", str(self.migrations), ok=False)

    def test_matcher_upgrade_retains_existing_matches_and_replay(self):
        previous = self.root / "v1_migrations"
        previous.mkdir()
        shutil.copy(self.migrations / "0001_ledger.sql", previous)
        self.database = f"upgrade_{self.serial}"
        self.sql(f"CREATE DATABASE {self.database}", database="postgres")
        self.tool("migrate", str(previous))
        for owner in (1, 2):
            self.enroll(owner)
            self.submit(owner)
        self.sql("BEGIN;" + self.match_sql(record_attempt=False) + "COMMIT;")
        self.tool("verify")
        self.tool("migrate", str(self.migrations))
        self.assertEqual(self.sql("SELECT operation_id::text||'|'||match_id::text FROM dswt.matcher_attempts"),
                         f"{identifier(8001)}|{identifier(7001)}")
        self.tool("verify")

    def test_observation_upgrade_preserves_old_images_and_reports_unknown_time(self):
        previous = self.root / "v2_observation_migrations"
        previous.mkdir()
        for name in ("0001_ledger.sql", "0002_matcher.sql"):
            shutil.copy(self.migrations / name, previous)
        self.database = f"observed_{self.serial}"
        self.sql(f"CREATE DATABASE {self.database}", database="postgres")
        self.tool("migrate", str(previous))
        self.enroll(); self.submit()
        images = self.sql("SELECT md5(string_agg(after_image::text,'|' ORDER BY sequence)) FROM dswt.audit_journal")
        before = int(self.sql("SELECT max(sequence) FROM dswt.audit_journal"))
        self.tool("migrate", str(self.migrations))
        # Later migrations may journal new rows; the images that existed must not change.
        old = f"FROM dswt.audit_journal WHERE sequence <= {before}"
        self.assertEqual(self.sql("SELECT allow_custom::int||':'||requires_custom::int FROM dswt.offer_preferences"), "0:0")
        self.assertEqual(self.sql(f"SELECT count(*) {old} AND recorded_at IS NOT NULL"), "0")
        self.assertEqual(self.sql(f"SELECT md5(string_agg(after_image::text,'|' ORDER BY sequence)) {old}"), images)
        self.tool("verify")
        self.cancel()
        self.assertEqual(self.sql("SELECT recorded_at IS NOT NULL FROM dswt.audit_journal WHERE table_name='offers' AND after_image->>'state'='3'"), "t")
        self.tool("verify")

    def scrape_metrics(self):
        """Start the backend on this database and return its first ledger sample."""
        with socket.socket() as reserve:
            reserve.bind(("127.0.0.1", 0))
            port = reserve.getsockname()[1]
        env = dict(self.env, PGDATABASE=self.database, WT_BACKEND_ADDRESS="127.0.0.1:0", WT_METRICS_PORT=str(port),
                   WT_LEGALITY_POLICY="synthetic-policy", DSWT_DATABASE_URL=f"host={self.root} port=55432 user=ledger_owner dbname={self.database}")
        log = (self.root / f"metrics-{self.serial}.log").open("wb")
        process = subprocess.Popen([str(self.backend_binary)], env=env, stdout=log, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 10
            while True:
                try:
                    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
                    try:
                        connection.request("GET", "/metrics")
                        response = connection.getresponse()
                        text = response.read().decode()
                    finally:
                        connection.close()
                    if response.status == 200 and "dswt_database_up 1\n" in text:
                        return text
                except OSError:
                    pass
                if time.monotonic() >= deadline:
                    self.fail("private ledger metrics did not become ready")
                time.sleep(0.05)
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill(); process.wait(timeout=5)
                self.fail("metrics sampler blocked shutdown")
            log.close()

    def test_private_metrics_observe_real_ledger_counts_without_changing_evidence(self):
        self.enroll(); self.submit()
        before = self.tool("verify")
        text = self.scrape_metrics()
        self.assertIn("dswt_queued_offers 1\n", text)
        self.assertIn("dswt_pending_deliveries 0\n", text)
        for source in ("wonder_trade", "gts", "companion_friend_trade"):
            for metric in ("depth", "wait_seconds_count", "wait_seconds_sum", "rejections_total"):
                self.assertIn(f'dswt_validator_queue_{metric}{{source="{source}"}} 0\n', text)
        self.assertIn("dswt_unknown_queue_ages 0\n", text)
        self.assertNotIn("dswt_oldest_queue_age_seconds NaN", text)
        self.assertNotIn(identifier(1), text)
        self.assertEqual(self.tool("verify"), before)

    def test_metrics_count_only_offers_the_matcher_could_pair(self):
        # Platinum, Black, and a Diamond owner whose Pokémon only Diamond can hold: no two can trade.
        for owner, variant, destinations in ((1, 1, 2), (2, 0x04150200, 8), (3, 0x010A0200, 1)):
            self.enroll(owner, variant); self.submit(owner, destinations=destinations)
        text = self.scrape_metrics()
        self.assertIn("dswt_queued_offers 3\n", text)
        self.assertIn("dswt_matchable_offers 0\n", text)
        self.assertIn("dswt_oldest_matchable_pair_age_seconds 0\n", text)
        # A second Platinum owner can trade with the first.
        self.enroll(4, 1); self.submit(4, destinations=2)
        text = self.scrape_metrics()
        self.assertIn("dswt_matchable_offers 2\n", text)
        self.assertRegex(text, r"\ndswt_oldest_matchable_pair_age_seconds \d+(\.\d+)?(e[-+]?\d+)?\n")

    def test_metrics_shutdown_does_not_wait_for_a_stalled_database(self):
        for phase in ("startup", "query", "query-timeout"):
            with self.subTest(phase=phase), socket.socket() as listener:
                listener.bind(("127.0.0.1", 0)); listener.listen(); listener.settimeout(5)
                entered, release, disconnected = threading.Event(), threading.Event(), threading.Event()
                failures = []

                def peer():
                    try:
                        with listener.accept()[0] as connection:
                            connection.settimeout(5)
                            def read(size):
                                data = b""
                                while len(data) < size:
                                    part = connection.recv(size - len(data))
                                    if not part: raise EOFError("incomplete database packet")
                                    data += part
                                return data
                            length = struct.unpack("!I", read(4))[0]
                            read(length - 4)
                            if phase != "startup":
                                # PostgreSQL v3 AuthenticationOk, then ReadyForQuery.
                                connection.sendall(b"R" + struct.pack("!II", 8, 0) + b"Z" + struct.pack("!I", 5) + b"I")
                                if read(1) != b"Q": raise ValueError("missing sampler query")
                                read(struct.unpack("!I", read(4))[0] - 4)
                            entered.set()
                            if phase == "query-timeout":
                                while connection.recv(1024): pass
                                disconnected.set()
                            else:
                                release.wait(10)  # Never respond while shutdown is measured.
                    except Exception as error:
                        failures.append(error)
                        entered.set()

                thread = threading.Thread(target=peer)
                thread.start()
                env = dict(self.env, WT_BACKEND_ADDRESS="127.0.0.1:0", WT_METRICS_PORT="1", WT_LEGALITY_POLICY="synthetic-policy",
                           DSWT_DATABASE_URL=f"host=127.0.0.1 port={listener.getsockname()[1]} dbname=stalled sslmode=disable gssencmode=disable")
                # Reserve a normal unprivileged exporter port, independently of the fake database.
                with socket.socket() as reserve:
                    reserve.bind(("127.0.0.1", 0)); env["WT_METRICS_PORT"] = str(reserve.getsockname()[1])
                with (self.root / f"stalled-metrics-{phase}.log").open("wb") as log:
                    process = subprocess.Popen([str(self.backend_binary)], env=env, stdout=log, stderr=subprocess.STDOUT)
                    try:
                        self.assertTrue(entered.wait(5), "sampler did not reach the database checkpoint")
                        self.assertEqual(failures, [])
                        self.assertIsNone(process.poll())
                        deadline = time.monotonic() + 5
                        while "Trade backend listening on loopback port " not in Path(log.name).read_text():
                            self.assertIsNone(process.poll())
                            self.assertLess(time.monotonic(), deadline, "backend did not become ready")
                            time.sleep(0.01)
                        # Allow startup's signal registration after its listening marker.
                        time.sleep(0.05)
                        if phase == "query-timeout":
                            self.assertTrue(disconnected.wait(2), "query has no client-side deadline")
                            self.assertIsNone(process.poll(), "sampler failure stopped the service")
                        process.terminate()
                        process.wait(timeout=2)
                        self.assertEqual(process.returncode, 0)
                    finally:
                        if process.poll() is None:
                            process.kill(); process.wait(timeout=5)
                        release.set(); thread.join(timeout=5)
                        self.assertFalse(thread.is_alive())

    def test_metrics_refuse_blocking_service_discovery_before_libpq_defaults(self):
        service_file = self.root / f"service-{self.serial}.conf"
        os.mkfifo(service_file)
        for setting in ("env", "empty-env", "empty-explicit"):
            with self.subTest(setting=setting), socket.socket() as reserve:
                reserve.bind(("127.0.0.1", 0)); port = reserve.getsockname()[1]
            env = dict(self.env, WT_BACKEND_ADDRESS="127.0.0.1:0", WT_METRICS_PORT=str(port), WT_LEGALITY_POLICY="synthetic-policy",
                       DSWT_DATABASE_URL=f"host={self.root} port=55432 user=ledger_owner dbname={self.database}",
                       PGSERVICEFILE=str(service_file))
            if setting == "empty-explicit": env["DSWT_DATABASE_URL"] += " service=''"
            else: env["PGSERVICE"] = "stalled" if setting == "env" else ""
            process = subprocess.Popen([str(self.backend_binary)], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            try:
                with selectors.DefaultSelector() as selector:
                    selector.register(process.stdout, selectors.EVENT_READ)
                    self.assertTrue(selector.select(5), "backend did not start")
                    self.assertTrue(process.stdout.readline().startswith(b"Trade backend listening on loopback port "))
                time.sleep(0.05)
                connection = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
                try:
                    connection.request("GET", "/metrics")
                    self.assertIn(b"dswt_database_up 0\n", connection.getresponse().read())
                finally:
                    connection.close()
                process.terminate(); process.communicate(timeout=2)
                self.assertEqual(process.returncode, 0)
            finally:
                if process.poll() is None:
                    process.kill(); process.communicate(timeout=5)
                process.stdout.close(); process.stderr.close()

    def test_matcher_attempts_are_immutable_and_replayed(self):
        operation = identifier(9001)
        self.sql(f"INSERT INTO dswt.matcher_attempts VALUES ('{operation}',NULL)")
        self.tool("verify")
        for statement in (f"DELETE FROM dswt.matcher_attempts WHERE operation_id='{operation}'",
                          "TRUNCATE dswt.matcher_attempts",
                          f"UPDATE dswt.matcher_attempts SET match_id=NULL WHERE operation_id='{operation}'",
                          f"INSERT INTO dswt.matcher_attempts VALUES ('{identifier(9002)}','{identifier(7001)}')"):
            self.sql(statement, ok=False)
        self.sql("BEGIN; SET LOCAL session_replication_role=replica; "
                 f"DELETE FROM dswt.matcher_attempts WHERE operation_id='{operation}'; COMMIT;")
        self.assertIn("23514", self.tool("verify", ok=False))

    def test_pair_requires_a_matching_attempt_in_writes_and_replay(self):
        for owner in (1, 2):
            self.enroll(owner)
            self.submit(owner)
        self.sql("BEGIN;" + self.match_sql(record_attempt=False) + "COMMIT;", ok=False)
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.matches"), "0")
        self.sql(f"INSERT INTO dswt.matcher_attempts VALUES ('{identifier(8001)}',NULL)")
        self.sql("BEGIN;" + self.match_sql(record_attempt=False) + "COMMIT;", ok=False)
        self.tool("verify")
        # Start from a valid pair, then corrupt both projection and audit so
        # replay's graph checks, rather than only image comparison, must reject it.
        self.sql("BEGIN; SET LOCAL session_replication_role=replica; "
                 "DELETE FROM dswt.matcher_attempts; "
                 "DELETE FROM dswt.audit_journal WHERE table_name='matcher_attempts'; COMMIT;")
        self.sql("BEGIN;" + self.match_sql() + "COMMIT;")
        self.tool("verify")
        self.sql("BEGIN; SET LOCAL session_replication_role=replica; "
                 "DELETE FROM dswt.matcher_attempts; "
                 "DELETE FROM dswt.audit_journal WHERE table_name='matcher_attempts'; COMMIT;")
        self.assertIn("23514", self.tool("verify", ok=False))
        self.sql("INSERT INTO dswt.matcher_attempts SELECT operation_id,match_id FROM dswt.matches")
        self.tool("verify")
        self.sql("BEGIN; SET LOCAL session_replication_role=replica; "
                 "UPDATE dswt.matcher_attempts SET match_id=NULL; "
                 "UPDATE dswt.audit_journal SET after_image=jsonb_set(after_image,'{match_id}','null'::jsonb) "
                 "WHERE table_name='matcher_attempts'; COMMIT;")
        self.assertIn("23514", self.tool("verify", ok=False))

    def test_failed_transition_rolls_back_payload_counter_and_journal(self):
        self.enroll()
        before = self.tool("verify")
        self.sql("BEGIN;" + self.submit_sql() + "SELECT 1/0; COMMIT;", ok=False)
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.payloads"), "0")
        self.assertEqual(self.sql("SELECT next_counter||':'||event_highwater FROM dswt.save_identities"), "1:1")
        self.assertEqual(self.tool("verify"), before)

    def test_pending_offer_and_operation_uniqueness(self):
        self.enroll()
        self.submit()
        before = self.tool("verify")
        self.sql("BEGIN;" + self.submit_sql(trade=11001, asset=12001, operation=13001,
                                         sequence=3, counter=2) + "COMMIT;", ok=False)
        self.sql(f"INSERT INTO dswt.operations SELECT * FROM dswt.operations", ok=False)
        self.assertEqual(self.tool("verify"), before)

    def test_payload_hash_is_not_a_global_pokemon_identity(self):
        for owner in (1, 2):
            self.enroll(owner)
            self.submit(owner)
        self.assertEqual(self.sql("SELECT count(DISTINCT sha256)||':'||count(*) FROM dswt.payloads"), "1:2")
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.ownership"), "2")
        self.tool("verify")

    def test_match_commits_both_owners_and_receipts(self):
        for owner in (1, 2):
            self.enroll(owner)
            self.submit(owner)
        before = self.tool("verify")
        partial = f"INSERT INTO dswt.matches VALUES ('{identifier(7001)}','{identifier(8001)}'," \
                  f"'{identifier(1001)}','{identifier(1002)}');"
        self.sql("BEGIN;" + partial + "COMMIT;", ok=False)
        self.assertEqual(self.tool("verify"), before)
        self.sql("BEGIN;" + self.match_sql() + "COMMIT;")
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.receipts"), "2")
        self.assertEqual(self.sql("SELECT asset_id FROM dswt.ownership WHERE save_id='" + identifier(1) + "'"),
                         identifier(2002))
        self.assertEqual(self.sql("SELECT asset_id FROM dswt.ownership WHERE save_id='" + identifier(2) + "'"),
                         identifier(2001))
        for owner in (1, 2):
            self.acknowledge(owner)
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.acknowledgements"), "2")
        self.tool("verify")

    def test_match_and_acknowledge_with_unequal_owner_histories(self):
        self.enroll(1)
        for sequence in range(2, 5):
            self.sql("BEGIN;" + self.rejection_sql(1, sequence, sequence - 1, 10000 + sequence) + "COMMIT;")
        self.sql("BEGIN;" + self.submit_sql(1, sequence=5, counter=4) + "COMMIT;")
        self.enroll(2)
        self.submit(2)
        self.sql("BEGIN;" + self.match_sql({1: 6, 2: 3}) + "COMMIT;")
        for owner in (1, 2):
            self.acknowledge(owner)
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.acknowledgements"), "2")
        self.tool("verify")

    def test_foreign_receipt_cannot_be_acknowledged(self):
        for owner in (1, 2):
            self.enroll(owner)
            self.submit(owner)
        self.cancel(1)
        self.sql(f"INSERT INTO dswt.acknowledgements VALUES ('{identifier(5001)}','{identifier(2)}',"
                 f"'{identifier(3002)}',{blob(bytes(32))},1)", ok=False)
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.acknowledgements"), "0")
        self.tool("verify")

    def test_concurrent_deposits_have_one_winner(self):
        self.enroll()
        commands = ["BEGIN;" + self.submit_sql(trade=11000 + n, asset=12000 + n, operation=13000 + n) +
                    "COMMIT;" for n in (1, 2)]
        def attempt(command):
            return subprocess.run(["psql", "-X", "-q", "-v", "ON_ERROR_STOP=1", "--dbname", self.database],
                                  input=command, text=True, capture_output=True, env=self.env).returncode
        with ThreadPoolExecutor(max_workers=2) as executor:
            codes = list(executor.map(attempt, commands))
        self.assertEqual(sum(code == 0 for code in codes), 1)
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.offers"), "1")
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.payloads"), "1")
        self.assertEqual(self.sql("SELECT next_counter FROM dswt.save_identities"), "2")
        self.tool("verify")

    def test_cancel_acknowledge_retains_all_evidence(self):
        self.enroll()
        self.submit()
        self.cancel()
        self.acknowledge()
        self.assertEqual(self.sql("SELECT state FROM dswt.offers"), "4")
        for table in ("payloads", "ownership", "receipts", "acknowledgements"):
            self.assertEqual(self.sql(f"SELECT count(*) FROM dswt.{table}"), "1")
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.operations"), "3")
        self.tool("verify")

    def test_server_return_needs_a_refused_screening_and_no_operation(self):
        self.enroll()
        self.submit()
        trade, asset, receipt = [identifier(1 + delta) for delta in (1000, 2000, 5000)]
        server_return = f"""BEGIN;
            INSERT INTO dswt.receipts VALUES ('{receipt}','{trade}','{identifier(1)}','{asset}',2,NULL);
            UPDATE dswt.offers SET state=3,receipt_id='{receipt}',last_event=3 WHERE trade_id='{trade}';
            UPDATE dswt.ownership SET location=2,last_event=3 WHERE asset_id='{asset}';
            INSERT INTO dswt.trade_events(save_id,sequence,kind,trade_id,asset_id,payload_sha256,receipt_id,state)
                VALUES ('{identifier(1)}',3,4,'{trade}','{asset}',{blob(hashlib.sha256(bytes(136)).digest())},'{receipt}',3);
            COMMIT;"""
        # The owner did not cancel and the name passed: nothing may hand the offer back.
        self.sql(server_return, ok=False)
        self.assertEqual(self.sql("SELECT state FROM dswt.offers"), "1")
        self.sql(f"INSERT INTO dswt.offer_screenings VALUES ('{trade}',2,true)")
        self.sql(server_return)
        self.assertEqual(self.sql("SELECT state FROM dswt.offers"), "3")
        self.assertEqual(self.sql("SELECT next_counter FROM dswt.save_identities"), "2")
        self.sql(f"UPDATE dswt.offer_screenings SET refused=false WHERE trade_id='{trade}'", ok=False)
        self.acknowledge()
        self.tool("verify")

    def test_no_ownerless_or_extra_unassigned_asset(self):
        self.enroll()
        self.submit()
        self.sql(f"INSERT INTO dswt.payloads VALUES ('{identifier(777)}',{blob(bytes(136))},"
                 f"{blob(hashlib.sha256(bytes(136)).digest())})", ok=False)
        self.sql(f"""BEGIN;
            INSERT INTO dswt.payloads SELECT '{identifier(778)}',pk4,sha256 FROM dswt.payloads;
            INSERT INTO dswt.ownership SELECT '{identifier(778)}',save_id,trade_id,location,last_event
                FROM dswt.ownership;
            COMMIT;""", ok=False)
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.payloads"), "1")
        self.tool("verify")

    def test_no_partial_checkpoint_event_or_ack(self):
        self.enroll()
        self.submit()
        self.sql("UPDATE dswt.save_identities SET next_counter=99", ok=False)
        self.sql("UPDATE dswt.save_identities SET event_highwater=1", ok=False)
        self.sql(f"INSERT INTO dswt.trade_events(save_id,sequence,kind,state) "
                 f"VALUES ('{identifier(1)}',4,1,0)", ok=False)
        self.cancel()
        self.sql("UPDATE dswt.offers SET state=4,last_event=3", ok=False)
        self.tool("verify")

    def test_rejected_submission_retains_digest_without_creating_asset(self):
        self.enroll()
        self.sql("BEGIN;" + self.rejection_sql() + "COMMIT;")
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.payloads"), "0")
        self.assertEqual(self.sql("SELECT next_counter||':'||event_highwater FROM dswt.save_identities"), "2:2")
        self.assertEqual(self.sql("SELECT result FROM dswt.operations"), "8")
        self.tool("verify")

    def test_rejected_submission_cannot_create_queued_ownership(self):
        self.enroll()
        text = self.submit_sql()
        success = f"{blob(bytes([3]) * 32)},1,2,{blob(bytes(146))}"
        rejection = f"{blob(bytes([3]) * 32)},8,2,{blob(b'')}"
        self.assertEqual(text.count(success), 1)
        text = text.replace(success, rejection).replace(f"'{identifier(1)}',2,2,", f"'{identifier(1)}',2,6,")
        self.sql("BEGIN;" + text + "COMMIT;", ok=False)
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.payloads"), "0")
        self.assertEqual(self.sql("SELECT next_counter FROM dswt.save_identities"), "1")
        self.tool("verify")

    def test_replay_detects_ownerless_payload_after_audited_bypass(self):
        payload = bytes(136)
        self.sql("BEGIN; SET LOCAL session_replication_role=replica; "
                 "ALTER TABLE dswt.payloads ENABLE ALWAYS TRIGGER audit_rows; "
                 f"INSERT INTO dswt.payloads VALUES ('{identifier(777)}',{blob(payload)},"
                 f"{blob(hashlib.sha256(payload).digest())}); "
                 "ALTER TABLE dswt.payloads ENABLE TRIGGER audit_rows; COMMIT;")
        self.assertIn("23514", self.tool("verify", ok=False))

    def test_variant_upgrade_marks_existing_identities_legacy_platinum(self):
        previous = self.root / "v3_variant_migrations"
        previous.mkdir()
        for name in ("0001_ledger.sql", "0002_matcher.sql", "0003_observation_time.sql"):
            shutil.copy(self.migrations / name, previous)
        self.database = f"variant_{self.serial}"
        self.sql(f"CREATE DATABASE {self.database}", database="postgres")
        self.tool("migrate", str(previous))
        for owner in (1, 2):
            self.enroll(owner)
        self.submit()
        self.tool("verify")
        self.tool("migrate", str(self.migrations))
        self.assertEqual(self.sql("SELECT string_agg(variant::text, ',' ORDER BY save_id) "
                                  "FROM dswt.identity_variants"), "1,1")
        self.tool("verify")
        # Diamond JPN, Platinum ENG Rev 1, SoulSilver KOR: family<<24|version<<16|language<<8|revision.
        for owner, variant in ((3, 0x010A0100), (4, 0x020C0201), (5, 0x03080800)):
            self.enroll(owner, variant)
        before = self.tool("verify")
        # An identity commits only with one known variant.
        for variant in (0, 2, 0x020A0200, 0x020C0600, 0x040C0200, 1 << 32, -1):
            self.enroll(9, variant, ok=False)
        self.sql(f"""BEGIN; INSERT INTO dswt.save_identities(save_id,enrollment_id,credential_verifier)
            VALUES ('{identifier(9)}','{identifier(109)}',{blob(bytes([9]) * 32)});
            INSERT INTO dswt.trade_events(save_id,sequence,kind,state) VALUES ('{identifier(9)}',1,1,0);
            COMMIT;""", ok=False)
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.save_identities"), "5")
        self.sql(f"UPDATE dswt.identity_variants SET variant={0x020C0200}", ok=False)
        self.sql("DELETE FROM dswt.identity_variants", ok=False)
        self.sql("TRUNCATE dswt.identity_variants", ok=False)
        self.assertEqual(self.tool("verify"), before)
        # A variant removed outside the guards is caught by replay.
        self.sql("BEGIN; SET LOCAL session_replication_role=replica; "
                 f"DELETE FROM dswt.identity_variants WHERE save_id='{identifier(4)}'; COMMIT;")
        self.assertIn("23514", self.tool("verify", ok=False))

    def test_destination_upgrade_marks_existing_offers_platinum_only(self):
        previous = self.root / "v4_destination_migrations"
        previous.mkdir()
        for name in ("0001_ledger.sql", "0002_matcher.sql", "0003_observation_time.sql",
                     "0004_identity_variants.sql"):
            shutil.copy(self.migrations / name, previous)
        self.database = f"destination_{self.serial}"
        self.sql(f"CREATE DATABASE {self.database}", database="postgres")
        self.tool("migrate", str(previous))
        for owner in (1, 2):
            self.enroll(owner)
        self.submit(1)
        self.cancel(1)
        self.submit(2)
        self.tool("verify")
        self.tool("migrate", str(self.migrations))
        self.assertEqual(self.sql("SELECT string_agg(destinations::text, ',' ORDER BY trade_id) "
                                  "FROM dswt.offer_destinations"), "2,2")
        self.tool("verify")
        self.enroll(3)
        for destinations in (0, 8, -1):
            self.sql("BEGIN;" + self.submit_sql(3, destinations=destinations) + "COMMIT;", ok=False)
        # An offer commits only together with its destination set.
        self.sql("BEGIN;" + self.submit_sql(3, destinations=None) + "COMMIT;", ok=False)
        self.submit(3, destinations=7)
        before = self.tool("verify")
        self.sql("UPDATE dswt.offer_destinations SET destinations=7", ok=False)
        self.sql("DELETE FROM dswt.offer_destinations", ok=False)
        self.sql("TRUNCATE dswt.offer_destinations", ok=False)
        self.assertEqual(self.tool("verify"), before)
        # A destination set removed outside the guards is caught by replay.
        self.sql("BEGIN; SET LOCAL session_replication_role=replica; "
                 f"DELETE FROM dswt.offer_destinations WHERE trade_id='{identifier(1002)}'; COMMIT;")
        self.assertIn("23514", self.tool("verify", ok=False))

    def test_gen5_upgrade_adds_families_and_keeps_generations_apart(self):
        previous = self.root / "v7_gen5_migrations"
        previous.mkdir()
        for name in ("0001_ledger.sql", "0002_matcher.sql", "0003_observation_time.sql",
                     "0004_identity_variants.sql", "0005_offer_destinations.sql",
                     "0006_offer_screenings.sql", "0007_refusals.sql"):
            shutil.copy(self.migrations / name, previous)
        self.database = f"gen5_{self.serial}"
        self.sql(f"CREATE DATABASE {self.database}", database="postgres")
        self.tool("migrate", str(previous))
        # Black ENG: unknown before this migration.
        self.enroll(9, 0x04150200, ok=False)
        self.enroll(1)
        self.submit(1, destinations=7)
        self.tool("verify")
        self.tool("migrate", str(self.migrations))
        self.tool("verify")
        # Black JPN, White ENG, White 2 KOR Rev 1, Black 2 GER.
        for owner, variant in ((2, 0x04150100), (3, 0x04140200), (4, 0x05160801), (5, 0x05170500)):
            self.enroll(owner, variant)
        for variant in (0x04160200, 0x05150200, 0x04150600, 0x06150200, 0x02140200):
            self.enroll(9, variant, ok=False)
        self.enroll(6)
        # A Gen V owner's offer names only Gen V games, a Gen IV owner's only Gen IV games.
        for owner, destinations in ((2, 7), (2, 1), (2, 9), (2, 32), (6, 8), (6, 16), (6, 24)):
            self.sql("BEGIN;" + self.submit_sql(owner, destinations=destinations) + "COMMIT;", ok=False)
        self.submit(2, destinations=24)
        self.submit(4, destinations=16)
        self.submit(6, destinations=3)
        self.assertEqual(self.sql("SELECT string_agg(destinations::text, ',' ORDER BY trade_id) "
                                  "FROM dswt.offer_destinations"), "7,24,16,3")
        self.tool("verify")

    def test_operation_has_exactly_one_outcome_event(self):
        self.enroll()
        self.submit()
        before = self.tool("verify")
        self.sql("INSERT INTO dswt.trade_events SELECT save_id,3,version,kind,trade_id,operation_id,"
                 "asset_id,payload_sha256,receipt_id,state FROM dswt.trade_events WHERE sequence=2", ok=False)
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.trade_events WHERE operation_id IS NOT NULL"), "1")
        self.assertEqual(self.tool("verify"), before)

    def test_checkpoint_gaps_fail_on_write_and_replay(self):
        self.sql(f"INSERT INTO dswt.save_identities VALUES ('{identifier(1)}','{identifier(101)}',"
                 f"{blob(bytes(32))},1,5)", ok=False)
        self.enroll()
        self.sql("BEGIN; UPDATE dswt.save_identities SET event_highwater=5;" +
                 self.rejection_sql(sequence=6) + "COMMIT;", ok=False)
        self.tool("verify")
        # Bypass only the initial guard to prove the replay fold checks bootstrap state independently.
        self.sql("ALTER TABLE dswt.save_identities DISABLE TRIGGER identity_initial")
        try:
            self.sql(f"BEGIN; INSERT INTO dswt.save_identities VALUES ('{identifier(2)}',"
                     f"'{identifier(102)}',{blob(bytes(32))},1,5);" + self.rejection_sql(2, 6) +
                     f"INSERT INTO dswt.identity_variants VALUES ('{identifier(2)}',1); COMMIT;")
        finally:
            self.sql("ALTER TABLE dswt.save_identities ENABLE TRIGGER identity_initial")
        self.assertIn("23514", self.tool("verify", ok=False))

    def test_acknowledged_trade_cannot_regress_on_write_or_replay(self):
        self.enroll()
        self.submit()
        self.cancel()
        self.acknowledge()
        before = self.tool("verify")
        regression = "UPDATE dswt.offers SET state=3,last_event=3; " \
                     "UPDATE dswt.ownership SET location=2,last_event=3;"
        self.sql("BEGIN;" + regression + "COMMIT;", ok=False)
        self.assertEqual(self.tool("verify"), before)
        # Retain the audit images while simulating a privileged bypass of write guards.
        self.sql("BEGIN; SET LOCAL session_replication_role=replica; "
                 "ALTER TABLE dswt.offers ENABLE ALWAYS TRIGGER audit_rows; "
                 "ALTER TABLE dswt.ownership ENABLE ALWAYS TRIGGER audit_rows; " + regression +
                 "ALTER TABLE dswt.offers ENABLE TRIGGER audit_rows; "
                 "ALTER TABLE dswt.ownership ENABLE TRIGGER audit_rows; COMMIT;")
        self.assertIn("23514", self.tool("verify", ok=False))

    def test_immutable_payload_operations_and_retained_journal(self):
        self.enroll()
        self.submit()
        for table in ("save_identities", "payloads", "offers", "ownership", "operations", "trade_events", "audit_journal"):
            self.sql(f"DELETE FROM dswt.{table}", ok=False)
            self.sql(f"TRUNCATE dswt.{table} CASCADE", ok=False)
        for table in ("payloads", "operations", "trade_events", "audit_journal"):
            self.sql(f"UPDATE dswt.{table} SET " +
                     ("version=version" if table in ("trade_events", "audit_journal") else
                      "pk4=pk4" if table == "payloads" else "counter=counter"), ok=False)
        self.tool("verify")

    def test_immediate_restart_preserves_committed_pending_trade(self):
        self.enroll()
        self.submit()
        before = self.tool("verify")
        self.stop()
        self.start()
        self.assertEqual(self.tool("verify"), before)
        self.assertEqual(self.sql("SELECT state FROM dswt.offers"), "1")

    def test_replay_detects_tampered_projection_without_repair(self):
        self.enroll()
        self.sql("ALTER TABLE dswt.save_identities DISABLE TRIGGER audit_rows; "
                 "ALTER TABLE dswt.save_identities DISABLE TRIGGER identity_columns; "
                 f"UPDATE dswt.save_identities SET credential_verifier={blob(bytes([7]) * 32)}; "
                 "ALTER TABLE dswt.save_identities ENABLE TRIGGER audit_rows; "
                 "ALTER TABLE dswt.save_identities ENABLE TRIGGER identity_columns;")
        before = self.sql("SELECT encode(credential_verifier,'hex') FROM dswt.save_identities")
        self.assertIn("23514", self.tool("verify", ok=False))
        self.assertEqual(self.sql("SELECT encode(credential_verifier,'hex') FROM dswt.save_identities"), before)

    def test_replay_detects_missing_preimage(self):
        self.enroll()
        self.sql("ALTER TABLE dswt.audit_journal DISABLE TRIGGER retain_audit; "
                 "DELETE FROM dswt.audit_journal WHERE sequence=(SELECT min(sequence) FROM dswt.audit_journal); "
                 "ALTER TABLE dswt.audit_journal ENABLE TRIGGER retain_audit;")
        self.assertIn("23514", self.tool("verify", ok=False))

    def test_replay_rejects_audited_change_of_immutable_payload(self):
        self.enroll()
        self.submit()
        payload = bytes([1]) + bytes(135)
        # Simulate privileged corruption while retaining its audit event.
        self.sql("BEGIN; SET LOCAL session_replication_role=replica; "
                 "ALTER TABLE dswt.payloads ENABLE ALWAYS TRIGGER audit_rows; "
                 f"UPDATE dswt.payloads SET pk4={blob(payload)},sha256={blob(hashlib.sha256(payload).digest())}; "
                 "ALTER TABLE dswt.payloads ENABLE TRIGGER audit_rows; COMMIT;")
        self.assertEqual(self.sql("SELECT count(*) FROM dswt.audit_journal "
                                  "WHERE table_name='payloads' AND before_image IS NOT NULL"), "1")
        self.assertIn("23514", self.tool("verify", ok=False))

    def test_full_u64_and_fractional_values(self):
        self.assertEqual(self.sql("SELECT 18446744073709551615::dswt.u64"), "18446744073709551615")
        for value in ("-1", "18446744073709551616", "1.5"):
            with self.subTest(value=value):
                self.sql(f"SELECT ({value})::dswt.u64", ok=False)

    def test_cli_errors_do_not_expose_server_diagnostics(self):
        copied = self.root / self.database
        shutil.copytree(self.migrations, copied)
        version = len(list(self.migrations.glob("*.sql"))) + 1
        (copied / f"{version:04d}_secret.sql").write_text("DO $$ BEGIN RAISE EXCEPTION 'PRIVATE_SENTINEL'; END $$;")
        output = self.tool("migrate", str(copied), ok=False)
        self.assertIn("P0001", output)
        self.assertNotIn("PRIVATE_SENTINEL", output)

    def test_unsafe_database_settings_are_rejected(self):
        self.stop()
        self.start(durable=False)
        try:
            self.assertEqual(self.sql("SHOW fsync"), "off")
            self.assertIn("durable database settings", self.tool("verify", ok=False))
        finally:
            self.stop()
            self.start()
            self.assertEqual(self.sql("SHOW fsync"), "on")

    def test_native_identity_contract(self):
        result = subprocess.run([str(self.identity_binary)], env=dict(self.env, PGDATABASE=self.database),
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        rows = self.sql("SELECT replace(save_id::text,'-','')||'|'||encode(credential_verifier,'hex') "
                        "FROM dswt.save_identities").splitlines()
        for row in rows:
            save_id, verifier = row.split('|')
            expected = {hashlib.sha256(b'DSWT save credential v1\x00' + bytes.fromhex(save_id) +
                                       bytes([value]) * 32).hexdigest() for value in (0x51, 0x52)}
            self.assertTrue(verifier in expected, "Stored verifier differs from the protocol formula")
        self.tool("verify")

    def test_native_matcher_contract(self):
        environment = dict(self.env, PGDATABASE=self.database)
        result = subprocess.run([str(self.matcher_binary)], env=environment,
                                capture_output=True, text=True, timeout=45)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.tool("verify")
        self.stop()
        self.start()
        result = subprocess.run([str(self.matcher_binary), "--verify-restart"], env=environment,
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.tool("verify")

    def test_friend_strict_consent_and_cancel(self):
        from friend_scenario import FriendScenario
        FriendScenario(self).strict_room()
        self.tool("verify")

    def test_friend_failed_join_budget(self):
        from friend_scenario import FriendScenario
        FriendScenario(self).join_budget()

    def test_friend_retention_preserves_counter_and_replay(self):
        self.enroll()
        owner = identifier(1)
        self.sql(f"""INSERT INTO dswt.friend_rooms(code,allow_custom,expires_at)
            VALUES ('012345abcd',false,now()-dswt.friend_retention()-interval '1 hour');
            INSERT INTO dswt.friend_members(code,guest,save_id,trainer) VALUES
                ('012345abcd',false,'{owner}',{blob(bytes(16))});
            INSERT INTO dswt.friend_commands VALUES ('{owner}',1,'{identifier(42)}',
                {blob(bytes(32))},{blob(bytes(166))},now()-dswt.friend_retention()-interval '1 hour');
            INSERT INTO dswt.friend_cursors VALUES ('{owner}',2);
            SELECT dswt.prune_friend_rooms()""")
        for table in ('friend_rooms', 'friend_members', 'friend_commands'):
            self.assertEqual(self.sql(f"SELECT count(*) FROM dswt.{table}"), '0')
        self.assertEqual(self.sql("SELECT next_counter FROM dswt.friend_cursors"), '2')
        self.tool("verify")
        self.sql("INSERT INTO dswt.friend_rooms(code,allow_custom) VALUES ('012345abcd',false)", ok=False)

    def test_friend_replay_uses_the_room_at_event_time(self):
        self.sql("INSERT INTO dswt.friend_rooms(code,allow_custom) VALUES ('012345abcd',false)")
        self.enroll()
        self.sql("UPDATE dswt.friend_rooms SET closed=true")
        self.assertEqual(self.sql("""SELECT dswt.friend_authorized('012345abcd','trade_events',
            jsonb_build_object('save_id',save_id,'sequence',sequence)) FROM dswt.trade_events"""), 'f')
        self.tool("verify")

    def test_friend_room_tampering_breaks_replay(self):
        self.sql("INSERT INTO dswt.friend_rooms(code,allow_custom) VALUES ('012345abcd',false)")
        self.sql("UPDATE dswt.friend_rooms SET expires_at=now()", ok=False)
        self.sql("UPDATE dswt.friend_rooms SET closed=true")
        self.sql("UPDATE dswt.friend_rooms SET closed=false", ok=False)
        self.tool("verify")
        self.sql("""ALTER TABLE dswt.friend_rooms DISABLE TRIGGER USER;
            UPDATE dswt.friend_rooms SET expires_at=now();
            ALTER TABLE dswt.friend_rooms ENABLE TRIGGER USER""")
        self.assertIn("23514", self.tool("verify", ok=False))

    def test_friend_swap_and_restart(self):
        from friend_scenario import FriendScenario
        FriendScenario(self).swap()
        self.tool("verify")

    def test_friend_confirm_and_cancel(self):
        from friend_scenario import FriendScenario
        FriendScenario(self).cancel_or_expire(False)
        self.tool("verify")

    def test_friend_owner_cancel_returns_both_escrows(self):
        from friend_scenario import FriendScenario
        FriendScenario(self).cancel_sealed()
        self.tool("verify")

    def test_friend_expiry_and_return(self):
        from friend_scenario import FriendScenario
        FriendScenario(self).cancel_or_expire(True)
        self.tool("verify")

    def test_https_trade_gateway(self):
        from gateway_scenario import exercise
        exercise(self)
        self.tool("verify")

    def test_visit_outlasts_a_player_pause(self):
        from gateway_scenario import kept_visit
        kept_visit(self)

    def test_native_trade_contract(self):
        environment = dict(self.env, PGDATABASE=self.database)
        result = subprocess.run([str(self.trade_binary)], env=environment, capture_output=True, text=True, timeout=45)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        # Independent v1 wire oracle: credentials are excluded from request
        # identity, and saved outcomes use the documented snapshot field order.
        rows = self.sql("""SELECT replace(op.save_id::text,'-',''),replace(op.operation_id::text,'-',''),
            op.counter,op.opcode,encode(op.request_sha256,'hex'),op.event_sequence,encode(op.outcome,'hex'),
            replace(e.trade_id::text,'-',''),replace(o.offered_asset_id::text,'-',''),encode(p.sha256,'hex'),
            coalesce(replace(r.asset_id::text,'-',''),''),coalesce(encode(q.sha256,'hex'),''),
            coalesce(replace(r.receipt_id::text,'-',''),''),coalesce(r.delivery_kind,0),e.state,
            coalesce(encode(a.applied_sha256,'hex'),''),coalesce(a.applied_generation,0),
            encode(CASE WHEN op.opcode=2 THEN p.pk4 ELSE q.pk4 END,'hex')
            FROM dswt.operations op JOIN dswt.trade_events e
                ON (op.save_id,op.event_sequence)=(e.save_id,e.sequence)
            JOIN dswt.offers o ON o.trade_id=e.trade_id
            JOIN dswt.payloads p ON p.asset_id=o.offered_asset_id
            LEFT JOIN dswt.receipts r ON r.receipt_id=e.receipt_id
            LEFT JOIN dswt.payloads q ON q.asset_id=r.asset_id
            LEFT JOIN dswt.acknowledgements a ON a.save_id=op.save_id AND a.operation_id=op.operation_id
            WHERE op.result=1""").splitlines()
        self.assertGreater(len(rows), 0)
        for row in rows:
            (save, operation, counter, opcode, request_hash, sequence, outcome, trade, asset, digest,
             received, received_digest, receipt, kind, state, applied, generation, pk4) = row.split('|')
            opcode, sequence = int(opcode), int(sequence)
            raw = lambda value, size: bytes.fromhex(value) if value else bytes(size)
            # A historical submission has no receipt even if its live offer
            # later matched or returned. Its event joins the immutable payload.
            if opcode == 2:
                body = struct.pack('<Q', 1) + bytes.fromhex(pk4) + bytes.fromhex(digest)
            elif opcode == 4:
                body = bytes.fromhex(trade)
            else:
                body = (bytes.fromhex(trade + receipt + received_digest + applied) +
                        struct.pack('<Q', int(generation)))
            frame = struct.pack('<4sBBH16s16s32sQ', b'WTDS', 1, opcode, len(body),
                                bytes.fromhex(operation), bytes.fromhex(save), bytes([0x51]) * 32, int(counter)) + body
            self.assertEqual(hashlib.sha256(frame[:40] + frame[72:]).hexdigest(), request_hash)
            expected = struct.pack('<Q16sBB16s32s16s32s16sQ', sequence, bytes.fromhex(trade), int(state), int(kind),
                                   bytes.fromhex(asset), bytes.fromhex(digest), raw(received, 16),
                                   raw(received_digest, 32), raw(receipt, 16), sequence)
            self.assertEqual(bytes.fromhex(outcome), expected)
        self.tool("verify")
        self.stop()
        self.start()
        result = subprocess.run([str(self.trade_binary), "--verify-restart"], env=environment,
                                capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.tool("verify")


def main():
    if os.geteuid() == 0:
        os.execvp("runuser", ["runuser", "-u", "postgres", "--", sys.executable, __file__, *sys.argv[1:]])
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("migrations", type=Path)
    parser.add_argument("identity_binary", type=Path)
    parser.add_argument("trade_binary", type=Path)
    parser.add_argument("matcher_binary", type=Path)
    parser.add_argument("server_binary", type=Path)
    parser.add_argument("backend_binary", type=Path)
    parser.add_argument("gateway_fixture", type=Path)
    parser.add_argument("--suite", choices=("ledger", "friend", "visit", "all"), default="all")
    args = parser.parse_args()
    LedgerTests.binary = args.binary.resolve()
    LedgerTests.migrations = args.migrations.resolve()
    LedgerTests.identity_binary = args.identity_binary.resolve()
    LedgerTests.trade_binary = args.trade_binary.resolve()
    LedgerTests.matcher_binary = args.matcher_binary.resolve()
    LedgerTests.server_binary = args.server_binary.resolve()
    LedgerTests.backend_binary = args.backend_binary.resolve()
    LedgerTests.gateway_fixture = args.gateway_fixture.resolve()
    tests = unittest.defaultTestLoader.loadTestsFromTestCase(LedgerTests)
    if args.suite != "all":
        suite = lambda test: next((name for name in ("friend", "visit") if f".test_{name}_" in test.id()), "ledger")
        tests = unittest.TestSuite(test for test in tests if suite(test) == args.suite)
    result = unittest.TextTestRunner(verbosity=2).run(tests)
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    raise SystemExit(main())
