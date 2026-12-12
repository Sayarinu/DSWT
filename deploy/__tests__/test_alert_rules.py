"""Alert names and summaries as Discord shows them, and what each alert waits for."""

from pathlib import Path
import re
import unittest


RULES = (Path(__file__).resolve().parents[1] / "observability" / "rules.yml").read_text()


def alerts():
    """Each alert's name, expression and summary, in file order."""
    blocks = re.split(r"\n      - (?=alert: |record: )", RULES)
    found = []
    for block in blocks:
        name = re.match(r"alert: (.+)\n", block)
        if not name:
            continue
        expr = re.search(r"\n        expr: (?:>-\n((?:          .+\n?)+)|(.+))", block)
        summary = re.search(r"summary: (?:\"(.+)\"|(.+))\}$", block, re.MULTILINE)
        assert expr and summary, block
        found.append((name.group(1), " ".join((expr.group(1) or expr.group(2)).split()),
                      summary.group(1) or summary.group(2)))
    return found


class AlertRuleTests(unittest.TestCase):
    def test_rules_define_alerts(self):
        self.assertGreater(len(alerts()), 10)

    def test_names_are_title_case_words(self):
        for name, _, _ in alerts():
            with self.subTest(name=name):
                self.assertRegex(name, r"^(?:[A-Z][a-z]+|WAL)(?: (?:[A-Z][a-z]+|WAL))*$")

    def test_summaries_start_with_a_capital_letter(self):
        for name, _, summary in alerts():
            with self.subTest(name=name):
                self.assertRegex(summary, r"^[A-Z]")

    def test_dns_health_and_rate_limits_are_alerted(self):
        expressions = {name: expr for name, expr, _ in alerts()}
        self.assertIn('job=~"gateway|backend|wfc|gts|dns"', expressions["Service Down"])
        self.assertIn("dswt_dns_rate_limited_total", expressions["Dns Rate Limited"])
        self.assertIn("record: dswt_dns_queries_per_second", RULES)

    def test_matcher_stalled_waits_only_for_pairs_the_matcher_accepts(self):
        expressions = {name: expr for name, expr, _ in alerts()}
        self.assertEqual(expressions["Matcher Stalled"], "dswt_oldest_matchable_pair_age_seconds > 600")


if __name__ == "__main__":
    unittest.main()
