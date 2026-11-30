"""Exercise the C++ GTS store across a PostgreSQL crash and a fresh server process."""

import argparse
import os
from pathlib import Path
import subprocess
import sys
import unittest

from test_ledger import LedgerFixture


class GtsTests(LedgerFixture):
    def run_store(self, suite):
        result = subprocess.run([str(self.gts_binary), "--gtest_filter=" + suite],
                                env=dict(self.env, PGDATABASE=self.database),
                                capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_store_and_restart_mid_exchange(self):
        self.run_store("GtsStore.*:GtsRestart.Reserve")
        receipt = self.sql("SELECT encode(reply,'hex') FROM dswt.gts_exchanges WHERE searcher=951")
        self.assertEqual(len(bytes.fromhex(receipt)), 292)
        self.stop()
        self.start()
        self.run_store("GtsRestart.FinishAndReplay")
        self.assertEqual(self.sql("SELECT encode(reply,'hex') FROM dswt.gts_exchanges WHERE searcher=951"), receipt)
        self.tool("verify")

        # Release removes the live reservation but preserves its full preimage.
        self.assertEqual(self.sql("""SELECT count(*) FROM dswt.audit_journal
            WHERE table_name='gts_exchanges' AND row_key='{"searcher":812}'
              AND before_image->>'target'='810' AND before_image->>'finished'='false'
              AND after_image='null'::jsonb"""), "1")
        self.assertEqual(self.sql("""SELECT count(*) FROM dswt.audit_journal
            WHERE table_name='gts_listings' AND row_key='{"owner":830}'
              AND before_image->>'state'='pending' AND before_image->'revision'<>after_image->'revision'"""), "1")
        for table in ("gts_listings", "gts_exchanges", "gts_searches"):
            self.sql(f"TRUNCATE dswt.{table}", ok=False)
        self.sql("DELETE FROM dswt.gts_exchanges WHERE searcher=951", ok=False)

        # Bypass the audit trigger as a privileged operator might during a repair.
        self.sql("""BEGIN; SET LOCAL session_replication_role=replica;
            UPDATE dswt.gts_listings SET party=set_byte(party,0,0) WHERE owner=950; COMMIT""")
        self.assertIn("23514", self.tool("verify", ok=False))


if __name__ == "__main__":
    if os.geteuid() == 0:
        os.execvp("runuser", ["runuser", "-u", "postgres", "--", sys.executable, __file__, *sys.argv[1:]])
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("migrations", type=Path)
    parser.add_argument("gts_binary", type=Path)
    args = parser.parse_args()
    GtsTests.binary = args.binary.resolve()
    GtsTests.migrations = args.migrations.resolve()
    GtsTests.gts_binary = args.gts_binary.resolve()
    result = unittest.TextTestRunner(verbosity=2).run(unittest.defaultTestLoader.loadTestsFromTestCase(GtsTests))
    raise SystemExit(0 if result.wasSuccessful() else 1)
