"""Public game listeners and the Hetzner ingress contract."""

import json
import os
import re
from pathlib import Path
import subprocess
import unittest


COMPOSE = Path(__file__).resolve().parents[1] / "compose.yaml"


class GamePortDeploymentTests(unittest.TestCase):
    def test_only_netns_publishes_the_game_ports_and_loopback_grafana(self):
        env = dict(os.environ, DSWT_VERSION="test", DSWT_UID="65532", DSWT_GID="65532", WT_WFC_DOMAIN="")
        result = subprocess.check_output(["docker", "compose", "-f", str(COMPOSE), "config", "--format", "json"],
                                         env=env, text=True)
        services = json.loads(result)["services"]
        wfc = services["wfc"]
        self.assertEqual(wfc["network_mode"], "service:netns")
        env = wfc["environment"]
        self.assertEqual(env["WT_WFC_HTTP_ADDRESS"], "0.0.0.0")
        self.assertEqual(env["WT_WFC_ADDRESS"], "0.0.0.0")
        self.assertEqual(env["WT_WFC_NAS_PORT"], "8081")
        self.assertEqual(services["gateway"]["environment"]["WT_HTTP_PORT"], "8443")
        self.assertEqual(env["WT_WFC_GPSP_PORT"], "29901")
        self.assertEqual(env["WT_WFC_GP_PORT"], "29900")
        self.assertEqual(env.get("WT_WFC_PROXY_V1", "0"), "0")
        self.assertEqual(env["WT_WFC_DOMAIN"], "dswt.sayarin.xyz")
        self.assertEqual(env["WT_GTS_PORT"], services["gts"]["environment"]["WT_GTS_PORT"])
        alerts = (COMPOSE.parent / "observability/rules.yml").read_text()
        self.assertRegex(alerts, r'alert: Service Down\s+expr: up\{job=~"[^"]*\bgts\b[^"]*"\} == 0')
        match = services["match"]
        self.assertEqual(match["network_mode"], "service:netns")
        settings = match["environment"]
        self.assertEqual(settings["WT_MATCH_ADDRESS"], "0.0.0.0")
        self.assertEqual(settings.get("WT_MATCH_QR_PORT", "27900"), "27900")
        self.assertEqual(settings.get("WT_MATCH_BROWSER_PORT", "28910"), "28910")
        self.assertEqual(settings.get("WT_MATCH_NAT_PORT", "27901"), "27901")
        ports = {(name, port["host_ip"], int(port["published"]), port["target"], port["protocol"])
                 for name, service in services.items() for port in service.get("ports", [])}
        self.assertEqual(ports, {
            ("netns", "0.0.0.0", 80, 8081, "tcp"),
            ("netns", "0.0.0.0", 443, 8443, "tcp"),
            ("netns", "0.0.0.0", 29900, 29900, "tcp"),
            ("netns", "0.0.0.0", 29901, 29901, "tcp"),
            ("netns", "0.0.0.0", 27900, 27900, "udp"),
            ("netns", "0.0.0.0", 28910, 28910, "tcp"),
            ("netns", "0.0.0.0", 27901, 27901, "udp"),
            ("netns", "127.0.0.1", 3000, 3000, "tcp"),
        })

    def test_full_hetzner_ingress(self):
        main = (COMPOSE.parent / "terraform/main.tf").read_text()
        firewall = main.split('resource "hcloud_firewall" "dswt" {', 1)[1].split("\n}", 1)[0]
        self.assertNotIn('dynamic "rule"', firewall)
        rules = []
        for block in re.findall(r"\brule\s*\{([^{}]*)\}", firewall):
            fields = dict(re.findall(r"^\s*(\w+)\s*=\s*(.+)$", block, re.M))
            rules.append((json.loads(fields["direction"]), json.loads(fields["protocol"]),
                          json.loads(fields["port"]), fields["source_ips"]))
        ipv4 = '["0.0.0.0/0"]'
        self.assertCountEqual(rules, [
            ("in", "tcp", "443", '["0.0.0.0/0", "::/0"]'),
            ("in", "tcp", "80", ipv4),
            ("in", "tcp", "29900", ipv4),
            ("in", "tcp", "29901", ipv4),
            ("in", "udp", "27900", ipv4),
            ("in", "tcp", "28910", ipv4),
            ("in", "udp", "27901", ipv4),
        ])

    def test_public_terraform_omits_private_settings_resource_ids_and_ssh(self):
        source = "\n".join(path.read_text() for path in (COMPOSE.parent / "terraform").glob("*.tf"))
        for setting in ("server_type", "location", "image"):
            with self.subTest(setting=setting):
                variable = re.search(rf'\bvariable\s+"{setting}"\s*\{{([^}}]*)\}}', source)
                self.assertIsNotNone(variable)
                self.assertNotRegex(variable[1], r"\bdefault\s*=")
                self.assertRegex(variable[1], r"\bsensitive\s*=\s*true\b")
                values = re.findall(rf"\b{setting}\s*=\s*(\S+)", source)
                self.assertCountEqual(values, [f"var.{setting}"] * (3 if setting == "location" else 1))
        self.assertNotRegex(source, r"\bimport\s*\{")
        self.assertNotRegex(source, r"\bprimary_ip-\d+|\b\d{6,}\b")
        for value in re.findall(r"\b(?:id|\w+_ids?|ipv4|ipv6|ssh_keys)\s*=\s*(\[[^\]]*\]|\S+)", source):
            self.assertNotRegex(value, r"\b\d+\b")
        self.assertNotRegex(source, r'\bport\s*=\s*"?22\b')
