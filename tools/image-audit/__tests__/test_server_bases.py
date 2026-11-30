from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[3]


def stages(path):
    instructions = {}
    for line in (ROOT / path).read_text().replace("\\\n", " ").splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        if line.startswith("FROM "):
            _, image, _, name = line.split()
            instructions[name] = stage = [f"FROM {image}"]
        else:
            stage.append(" ".join(line.split()))
    return instructions


class ServerBaseTests(unittest.TestCase):
    def setUp(self):
        self.server = stages("server/Dockerfile")
        self.bases = stages("tools/server-base/Dockerfile")

    def test_ubuntu_digest_ca_bootstrap_and_sources_match_server(self):
        for name in ("certificates", "base"):
            with self.subTest(stage=name):
                self.assertRegex(self.server[name][0], r"^FROM ubuntu:24\.04@sha256:[0-9a-f]{64}$")
                instructions = [s for s in self.bases[name] if not s.startswith("LABEL ")]
                self.assertEqual(instructions, self.server[name])

    def test_package_installs_match_server_with_retries_on_update_and_install(self):
        for target, name in (("build-base", "build"), ("runtime-base", "production")):
            with self.subTest(target=target):
                installs = [s for s in self.server[name] if s.startswith("RUN ") and "apt-get " in s]
                self.assertTrue(installs)
                expected = [s.replace("apt-get ", "apt-get -o Acquire::Retries=8 ") for s in installs]
                self.assertEqual(self.bases[target], [self.server[name][0], *expected])

    def test_inherited_labels_identify_repository_and_snapshot(self):
        snapshot = re.search(r"/(\d{8}T\d{6}Z)/", (ROOT / "server/ubuntu.sources").read_text())[1]
        labels = " ".join(s for s in self.bases["base"] if s.startswith("LABEL "))
        self.assertIn('org.opencontainers.image.source="https://github.com/Sayarinu/DSWT"', labels)
        self.assertRegex(labels, rf'org\.opencontainers\.image\.description="[^"]*{snapshot}[^"]*"')
