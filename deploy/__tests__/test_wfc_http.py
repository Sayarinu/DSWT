"""Production WFC shares the gateway's network namespace and publishes only HTTP."""

import json
import os
from pathlib import Path
import subprocess
import unittest


COMPOSE = Path(__file__).resolve().parents[1] / "compose.yaml"


class WfcDeploymentTests(unittest.TestCase):
    def test_pause_service_publishes_direct_http_and_keeps_gp_private(self):
        env = dict(os.environ, DSWT_VERSION="test", DSWT_UID="65532", DSWT_GID="65532", WT_WFC_DOMAIN="")
        result = subprocess.check_output(["docker", "compose", "-f", str(COMPOSE), "config", "--format", "json"],
                                         env=env, text=True)
        services = json.loads(result)["services"]
        wfc = services["wfc"]
        self.assertEqual(wfc["network_mode"], "service:netns")
        env = wfc["environment"]
        self.assertEqual(env["WT_WFC_HTTP_ADDRESS"], "0.0.0.0")
        self.assertEqual(env["WT_WFC_ADDRESS"], "127.0.0.1")
        self.assertEqual(env["WT_WFC_GPSP_PORT"], "29901")
        self.assertEqual(env["WT_WFC_GP_PORT"], "29900")
        self.assertEqual(env.get("WT_WFC_PROXY_V1", "0"), "0")
        self.assertEqual(env["WT_WFC_DOMAIN"], "dswt.sayarin.xyz")
        self.assertEqual(env["WT_GTS_PORT"], services["gts"]["environment"]["WT_GTS_PORT"])
        alerts = (COMPOSE.parent / "observability/rules.yml").read_text()
        self.assertRegex(alerts, r'alert: ServiceDown\s+expr: up\{job=~"[^"]*\bgts\b[^"]*"\} == 0')
        ports = {(name, port["host_ip"], int(port["published"]), port["target"], port["protocol"])
                 for name, service in services.items() for port in service.get("ports", [])}
        self.assertEqual(ports, {
            ("netns", "0.0.0.0", 80, int(env["WT_WFC_NAS_PORT"]), "tcp"),
            ("netns", "0.0.0.0", 443, int(services["gateway"]["environment"]["WT_HTTP_PORT"]), "tcp"),
            ("netns", "127.0.0.1", 3000, 3000, "tcp"),
        })
