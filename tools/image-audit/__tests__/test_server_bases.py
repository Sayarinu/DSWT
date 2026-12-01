from pathlib import Path
import re
import unittest

from dockerfile_pins import additions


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
        self.server = stages("src/server/Dockerfile")
        self.bases = stages("tools/server-base/Dockerfile")

    def test_server_builds_offline_on_the_two_published_bases(self):
        self.assertEqual(list(self.server), ["build", "production"])
        for stage, target in (("build", "build-base"), ("production", "runtime-base")):
            self.assertRegex(self.server[stage][0], rf"^FROM ghcr\.io/sayarinu/dswt-server-{target}@sha256:[0-9a-f]{{64}}$")
        for stage in self.server.values():
            for instruction in stage:
                self.assertNotRegex(instruction, r"(?i)\b(apt(?:-get)?|curl|wget|ADD)\b")
                if instruction.startswith("RUN "):
                    self.assertTrue(instruction.startswith("RUN --network=none "))

    def test_bases_pin_ubuntu_and_the_snapshot_ca_package(self):
        ubuntu = self.bases["certificates"][0]
        self.assertRegex(ubuntu, r"^FROM ubuntu:24\.04@sha256:[0-9a-f]{64}$")
        self.assertEqual(self.bases["base"][0], ubuntu)
        snapshot = re.search(r"^URIs: (\S+)$", (ROOT / "src/server/ubuntu.sources").read_text(), re.M)[1]
        downloads = additions(self.bases["certificates"])
        self.assertEqual(len(downloads), 1)
        self.assertRegex(downloads[0], rf"^ADD --checksum=sha256:[0-9a-f]{{64}} {re.escape(snapshot)}pool/.+/ca-certificates_[^/ ]+\.deb /tmp/ca\.deb$")
        self.assertIn("COPY src/server/ubuntu.sources /etc/apt/sources.list.d/ubuntu.sources", self.bases["base"])

    def test_inherited_labels_identify_repository_and_snapshot(self):
        snapshot = re.search(r"/(\d{8}T\d{6}Z)/", (ROOT / "src/server/ubuntu.sources").read_text())[1]
        labels = " ".join(s for s in self.bases["base"] if s.startswith("LABEL "))
        self.assertIn('org.opencontainers.image.source="https://github.com/Sayarinu/DSWT"', labels)
        self.assertRegex(labels, rf'org\.opencontainers\.image\.description="[^"]*{snapshot}[^"]*"')
