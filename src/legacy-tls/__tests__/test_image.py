import os
from pathlib import Path
import re
import subprocess
import unittest


ROOT = Path(__file__).resolve().parents[3]
DOCKERFILE = ROOT / "src/legacy-tls/Dockerfile"


class ImageTest(unittest.TestCase):
    def test_production_build_and_end_to_end_contract(self):
        suffix = str(os.getpid())
        production_tag = f"dswt-legacy-tls-production:test-{suffix}"
        test_tag = f"dswt-legacy-tls-test:test-{suffix}"
        build_options = []
        source = DOCKERFILE.read_text(encoding="utf-8")
        for stage, name in (("build", "BUILD_BASE"), ("production", "RUNTIME_BASE")):
            override = os.environ.get(f"DSWT_LEGACY_TLS_{name}")
            if override:
                pinned = re.search(rf"^FROM (\S+) AS {stage}$", source, re.MULTILINE).group(1)
                build_options.extend(("--build-context", f"{pinned}=docker-image://{override}"))

        try:
            for target, tag in (("production", production_tag), ("legacy-tls-tests", test_tag)):
                subprocess.run(
                    [
                        "docker",
                        "build",
                        "--target",
                        target,
                        "--tag",
                        tag,
                        "--file",
                        str(DOCKERFILE),
                        *build_options,
                        str(ROOT),
                    ],
                    cwd=ROOT,
                    check=True,
                    timeout=900,
                )

            version = subprocess.run(
                [
                    "docker",
                    "run",
                    "--rm",
                    "--read-only",
                    "--network",
                    "none",
                    "--entrypoint",
                    "/usr/local/sbin/nginx",
                    production_tag,
                    "-V",
                ],
                check=True,
                capture_output=True,
                text=True,
                timeout=30,
            )
            self.assertIn("--with-http_ssl_module", version.stderr)
            self.assertIn("--without-pcre", version.stderr)

            subprocess.run(
                [
                    "docker",
                    "run",
                    "--rm",
                    "--read-only",
                    "--cap-drop",
                    "ALL",
                    "--security-opt",
                    "no-new-privileges",
                    "--pids-limit",
                    "32",
                    "--network",
                    "none",
                    "--memory",
                    "128m",
                    "--user",
                    "65532:65532",
                    "--tmpfs",
                    "/tmp:rw,noexec,nosuid,nodev,size=16m,mode=1777",
                    test_tag,
                ],
                check=True,
                timeout=120,
            )
        finally:
            for tag in (test_tag, production_tag):
                subprocess.run(
                    ["docker", "image", "rm", "-f", tag],
                    check=False,
                    capture_output=True,
                    timeout=30,
                )


if __name__ == "__main__":
    unittest.main()
