from pathlib import Path
import json
import re
import unittest


TOOLS = Path(__file__).resolve().parents[2]
BUILDERS = {
    "flips": ("bps-patch", "build"),
    "rom-gen4": ("builders/rom-builder", None),
    "rom-dp": ("builders/rom-builder-dp", None),
    "rom-bw": ("builders/rom-builder-bw", None),
    "rom-bw2": ("builders/rom-builder-bw2", None),
    "dsd": ("builders/rom-builder-bw2", "dsd"),
    "companion": ("builders/companion-builder", None),
}


def stages(directory):
    result = {}
    dockerfile = (TOOLS / directory / "Dockerfile").read_text()
    for line in dockerfile.replace("\\\n", " ").splitlines():
        line = " ".join(line.split())
        if not line or line.startswith("#"):
            continue
        if line.startswith("FROM "):
            image, _, name = line[5:].partition(" AS ")
            stage = result[name or None] = list(result.get(image, [f"FROM {image}"]))
        else:
            stage.append(line)
    return result


def commands(stage):
    return [cmd for line in stage if line.startswith("RUN ") for cmd in line[4:].split(" && ")]


def sources(stage):
    return [cmd for cmd in commands(stage) if "/etc/apt/sources.list" in cmd]


def installs(stage):
    return [cmd.replace(" -o Acquire::Retries=8", "") for cmd in commands(stage)
            if cmd.startswith("apt-get ") and " install " in cmd]


class BuilderBaseTests(unittest.TestCase):
    def setUp(self):
        self.bases = stages("builder-bases")

    def test_repository_names_match_the_published_targets(self):
        repos = json.loads((TOOLS / "image-audit/pins.json").read_text())["builder_bases"]
        self.assertEqual(repos, {target: f"ghcr.io/sayarinu/dswt-{target}-base" for target in BUILDERS})

    def test_parent_image_architectures_and_install_transactions_match_each_builder(self):
        for target, (directory, stage) in BUILDERS.items():
            with self.subTest(target=target):
                base = self.bases[target]
                builder = stages(directory)[stage]
                self.assertEqual(base[0], builder[0])
                self.assertRegex(base[0], r"@sha256:[0-9a-f]{64}$")
                self.assertEqual([cmd for cmd in commands(base) if cmd.startswith("dpkg --add-architecture")],
                                 [cmd for cmd in commands(builder) if cmd.startswith("dpkg --add-architecture")])
                self.assertTrue(installs(base))
                self.assertEqual(installs(base), installs(builder))

    def test_fixed_sources_match_builders(self):
        for target, (directory, stage) in BUILDERS.items():
            if target in ("rom-gen4", "companion"):
                continue
            with self.subTest(target=target):
                base = self.bases[target]
                builder = stages(directory)[stage]
                self.assertTrue(sources(base))
                self.assertEqual(sources(base), sources(builder))
                self.assertEqual([line for line in base if line.startswith("ADD ")],
                                 [line for line in builder if line.startswith("ADD ") and line.endswith(" /tmp/ca.deb")])

    def test_live_archives_are_replaced_with_signed_noble_snapshots(self):
        self.assertEqual(sources(self.bases["rom-gen4"]), sources(self.bases["rom-dp"]))
        for target in ("rom-gen4", "companion"):
            with self.subTest(target=target):
                source, = sources(self.bases[target])
                self.assertRegex(source, r"'URIs: https://snapshot\.ubuntu\.com/ubuntu/\d{8}T\d{6}Z/'")
                self.assertIn("'Suites: noble noble-updates noble-security'", source)
                self.assertIn("'Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg'", source)
                self.assertTrue(source.endswith("> /etc/apt/sources.list.d/ubuntu.sources"))

    def test_only_the_snapshot_ca_package_is_added_to_any_base(self):
        ca = next(line for line in stages("bps-patch")["build"] if line.startswith("ADD "))
        for target in BUILDERS:
            with self.subTest(target=target):
                additions = [line for line in self.bases[target] if line.startswith(("COPY ", "ADD "))]
                self.assertEqual(additions, [] if target in ("companion", "dsd") else [ca])

    def test_base_labels_identify_source_and_snapshot_and_apt_retries_downloads(self):
        for target in BUILDERS:
            with self.subTest(target=target):
                base = self.bases[target]
                snapshot = re.search(r"/(\d{8}T\d{6}Z)\b", " ".join(sources(base)))[1]
                labels = " ".join(line for line in base if line.startswith("LABEL "))
                self.assertIn('org.opencontainers.image.source="https://github.com/Sayarinu/DSWT"', labels)
                self.assertRegex(labels, rf'org\.opencontainers\.image\.description="[^"]*{snapshot}[^"]*"')
                for cmd in commands(base):
                    if cmd.startswith("apt-get "):
                        self.assertIn("-o Acquire::Retries=8", cmd)
                        if cmd.endswith(" update"):
                            self.assertIn("-o APT::Update::Error-Mode=any", cmd)

    def test_bases_only_configure_apt_and_install_packages(self):
        allowed = re.compile(r"(apt-get |dpkg --add-architecture |dpkg-deb --extract /tmp/ca\.deb |mkdir -p /etc/ssl/certs$"
                             r"|cat /tmp/ca/usr/share/ca-certificates/mozilla/\*\.crt > /etc/ssl/certs/ca-certificates\.crt$"
                             r"|rm -r?f |printf '%s\\n' )")
        for target, stage in self.bases.items():
            with self.subTest(target=target):
                for cmd in commands(stage):
                    self.assertRegex(cmd, allowed)
                    if cmd.startswith("printf "):
                        self.assertRegex(cmd, r"> /etc/apt/sources\.list(\.d/[a-z]+\.sources)?$")
                    self.assertNotRegex(cmd, r"[|;`$()<&]")
                self.assertFalse([line for line in stage if line.split()[0] not in ("FROM", "RUN", "ADD", "ENV", "LABEL")])
