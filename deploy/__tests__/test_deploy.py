"""Check how deploy/dswt.py treats credentials, host keys and the pinned certificate, without a server."""

import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("dswt_deploy", ROOT / "deploy/dswt.py")
dswt = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(dswt)
REAL_RUN = subprocess.run


def retail_issuer(directory):
    """A generated Nintendo-free stand-in for the non-CA Wii signing certificate."""
    root_key, root = directory / "root.key", directory / "root.pem"
    key, request, certificate = directory / "issuer.key", directory / "issuer.csr", directory / "issuer.pem"
    REAL_RUN(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", str(root_key), "-out", str(root),
              "-days", "1", "-subj", "/CN=Generated test root"], check=True, capture_output=True)
    REAL_RUN(["openssl", "req", "-new", "-newkey", "rsa:2048", "-nodes", "-keyout", str(key), "-out", str(request),
              "-subj", "/CN=Generated non-CA issuer"], check=True, capture_output=True)
    extensions = directory / "issuer.ext"
    extensions.write_text("basicConstraints=critical,CA:FALSE\n")
    REAL_RUN(["openssl", "x509", "-req", "-in", str(request), "-CA", str(root), "-CAkey", str(root_key),
              "-CAcreateserial", "-out", str(certificate), "-days", "1", "-sha256", "-extfile", str(extensions)],
             check=True, capture_output=True)
    return key, certificate


class Stop(Exception):
    pass


def certificate(directory, name):
    key, pem = directory / f"{name}.key", directory / f"{name}.pem"
    REAL_RUN(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes",
              "-keyout", str(key), "-out", str(pem), "-days", "1", "-subj", "/CN=test"],
             check=True, capture_output=True)
    return dswt.pin(key), pem.read_text()


class DeployTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.keys = tempfile.TemporaryDirectory()
        directory = Path(cls.keys.name)
        cls.pin, cls.pem = certificate(directory, "current")
        cls.other_pin, cls.other_pem = certificate(directory, "other")

    @classmethod
    def tearDownClass(cls):
        cls.keys.cleanup()

    def test_gts_uses_private_namespace_and_loopback_backend(self):
        self.assertIn("gts", dswt.APPLICATIONS)
        services = (ROOT / "deploy/compose.yaml").read_text().split("\n  gts:\n", 1)[1]
        spec = re.split(r"^  [\w-]+:$", services, maxsplit=1, flags=re.M)[0]
        self.assertIn("<<: [*server, *private-network]", spec)
        self.assertIn("entrypoint: [/usr/local/bin/dswt-gts]", spec)
        self.assertIn('WT_GTS_PORT: &gts-port "8082"', spec)
        self.assertIn("WT_TRADE_TARGET: 127.0.0.1:50053", spec)
        self.assertNotIn("ports:", spec)
        self.assertNotIn("volumes:", spec)

    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.local = Path(temporary.name) / "game/dswt-production"
        (self.local / "tls").mkdir(parents=True)
        profile = {"hostname": "example.test", "ipv4": "192.0.2.1", "port": 443, "current_spki_sha256": self.pin}
        (self.local / "tls/connection.json").write_text(json.dumps(profile))
        (self.local.parents[1] / ".env").write_text("DSWT_RETAIL_IPV4=192.0.2.20\n")
        patcher = mock.patch.object(dswt, "LOCAL", self.local)
        patcher.start()
        self.addCleanup(patcher.stop)

    def target(self, served=None, **options):
        target = dswt.Target(Path("/keys/deploy"), **options)
        def run(script, capture=False, check=True):
            if script.startswith("cat "):
                return SimpleNamespace(returncode=0 if served else 1, stdout=served or "")
            return SimpleNamespace(returncode=0, stdout="")
        target.run = mock.Mock(side_effect=run)
        return target

    def write_terraform_env(self, omit=None):
        settings = {
            "R2_ACCOUNT_ID": "test-account",
            "DSWT_TERRAFORM_KEY": "test-key",
            "HETZNER_API_TOKEN": "test-token",
            "DSWT_SERVER_TYPE": "test-size",
            "DSWT_SERVER_LOCATION": "test-location",
            "DSWT_SERVER_IMAGE": "test-image",
        }
        (self.local.parents[1] / ".env").write_text("".join(
            f"{key}={value}\n" for key, value in settings.items() if key != omit))

    def test_terraform_passes_server_settings_in_the_environment(self):
        self.write_terraform_env()
        with mock.patch.dict(os.environ, {}, clear=True), \
                mock.patch.object(dswt, "r2_credentials", return_value=("key", "secret")), \
                mock.patch.object(dswt.subprocess, "run") as run:
            dswt.terraform(["plan"])
        self.assertEqual(run.call_args.args[0], ["terraform", f"-chdir={ROOT}/deploy/terraform", "plan"])
        environment = run.call_args.kwargs["env"]
        self.assertEqual(environment["TF_VAR_server_type"], "test-size")
        self.assertEqual(environment["TF_VAR_location"], "test-location")
        self.assertEqual(environment["TF_VAR_image"], "test-image")

    def test_terraform_names_each_missing_server_setting_before_requesting_credentials(self):
        for key in ("DSWT_SERVER_TYPE", "DSWT_SERVER_LOCATION", "DSWT_SERVER_IMAGE"):
            with self.subTest(key=key), mock.patch.object(dswt, "r2_credentials") as credentials, \
                    mock.patch.object(dswt.subprocess, "run") as run:
                self.write_terraform_env(omit=key)
                with self.assertRaisesRegex(ValueError, rf"Set {key} in the ignored \.env"):
                    dswt.terraform(["plan"])
                credentials.assert_not_called()
                run.assert_not_called()

    def test_gts_key_survives_deploy_and_is_private(self):
        remote = self.local / "remote"
        (remote / "secrets").mkdir(parents=True)
        target = self.target()
        target.run.side_effect = lambda script: REAL_RUN(["sh", "-c", script], check=True, capture_output=True)
        with mock.patch.object(dswt, "REMOTE", str(remote)):
            target.write_environment("first")
            key = remote / "secrets/gts-challenge-key"
            original = key.read_text().strip()
            self.assertRegex(original, r"^[0-9a-f]{64}$")
            target.write_environment("second")
            self.assertEqual(key.read_text().strip(), original)
            env = remote / ".env"
            lines = env.read_text().splitlines()
            self.assertIn(f"WT_GTS_CHALLENGE_KEY={original}", lines)
            self.assertIn("DSWT_GAME_IPV4=192.0.2.1", lines)
            self.assertIn("DSWT_RETAIL_IPV4=192.0.2.20", lines)
            for path in (env, key):
                self.assertEqual(path.stat().st_mode & 0o777, 0o600)

    def test_retail_provisioning_signs_both_names_and_installs_only_through_stdin(self):
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            issuer_key, issuer = retail_issuer(directory)
            server_key = directory / "server.key"
            REAL_RUN(["openssl", "genrsa", "-out", str(server_key), "1024"], check=True, capture_output=True)
            target = self.target()
            target.install_secret = mock.Mock()
            target.verify_retail_credentials = mock.Mock()
            with mock.patch.object(dswt.subprocess, "run", wraps=REAL_RUN) as run:
                target.install_retail_credentials(server_key, issuer_key, issuer)
            calls = {call.args[0]: call.args[1] for call in target.install_secret.call_args_list}
            self.assertEqual(list(calls), ["wii-nwc.key", "wii-nwc.crt", "retail-chain.pem", "retail-key.pem"])
            self.assertEqual(calls["retail-key.pem"], server_key.read_text())
            self.assertEqual(calls["retail-chain.pem"].count("BEGIN CERTIFICATE"), 2)
            leaf = directory / "leaf.pem"
            leaf.write_text(calls["retail-chain.pem"].split("-----END CERTIFICATE-----\n", 1)[0] +
                            "-----END CERTIFICATE-----\n")
            names = REAL_RUN(["openssl", "x509", "-in", str(leaf), "-noout", "-ext", "subjectAltName"],
                             check=True, capture_output=True, text=True).stdout
            self.assertIn("DNS:nas.nintendowifi.net", names)
            self.assertIn("DNS:pkvldtprod.nintendo.co.jp", names)
            subject = REAL_RUN(["openssl", "x509", "-in", str(leaf), "-noout", "-subject", "-nameopt", "RFC2253"],
                               check=True, capture_output=True, text=True).stdout
            self.assertIn("CN=*.*.*", subject)
            for host in ("nas.nintendowifi.net", "pkvldtprod.nintendo.co.jp"):
                REAL_RUN(["openssl", "x509", "-in", str(leaf), "-noout", "-checkhost", host], check=True,
                         capture_output=True)
            for command in run.call_args_list:
                self.assertNotIn(server_key.read_text().splitlines()[1], " ".join(map(str, command.args[0])))
                self.assertNotIn(issuer_key.read_text().splitlines()[1], " ".join(map(str, command.args[0])))
            target.verify_retail_credentials.assert_called_once_with()

    def test_retail_address_must_already_be_configured_on_the_host(self):
        target = self.target()
        target.run = mock.Mock(return_value=SimpleNamespace(returncode=0, stdout=""))
        target.verify_retail_address()
        target.run.return_value = SimpleNamespace(returncode=1, stdout="")
        with self.assertRaisesRegex(RuntimeError, "netplan"):
            target.verify_retail_address()

    def test_environment_refuses_to_share_the_retail_and_primary_address(self):
        (self.local.parents[1] / ".env").write_text("DSWT_RETAIL_IPV4=192.0.2.1\n")
        target = self.target()
        with self.assertRaisesRegex(ValueError, "must differ"):
            target.write_environment("0123456789ab")
        target.run.assert_not_called()

    def test_write_credentials_uses_private_files_and_validates_profile(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            environment = {name: "test-value" for name in (
                "DISCORD_WEBHOOK_URL", "DISCORD_ALERT_USER_ID", "DSWT_BACKUP_PASSWORD", "R2_ACCOUNT_ID",
                "DSWT_BACKUPS_KEY", "DSWT_SSH_KEY", "DSWT_KNOWN_HOSTS")}
            environment["DSWT_RETAIL_IPV4"] = "192.0.2.20"
            profile = {"hostname": "localhost", "ipv4": "127.0.0.1", "port": 8443, "current_spki_sha256": "a" * 64}
            environment["DSWT_CONNECTION_JSON"] = json.dumps(profile)
            with mock.patch.dict(os.environ, environment), mock.patch("builtins.print"):
                dswt.write_credentials(root, root)
            self.assertEqual(json.loads((root / "game/dswt-production/tls/connection.json").read_text()), profile)
            for name in (".env", "dswt-deploy/id_ed25519", "dswt-deploy/known_hosts"):
                self.assertEqual((root / name).stat().st_mode & 0o777, 0o600)
            with mock.patch.dict(os.environ, environment | {"DSWT_RETAIL_IPV4": "not-an-ip"}), mock.patch("builtins.print"):
                with self.assertRaisesRegex(ValueError, "floating IPv4"):
                    dswt.write_credentials(root, root)
            with mock.patch.dict(os.environ, environment | {"DSWT_CONNECTION_JSON": "{}"}), mock.patch("builtins.print"):
                with self.assertRaisesRegex(ValueError, "not a ROM profile"):
                    dswt.write_credentials(root, root)

    def test_known_hosts_makes_host_keys_strict_and_default_is_unchanged(self):
        default = dswt.Target(Path("/keys/deploy"))
        self.assertEqual(default.ssh, ["ssh", "-i", "/keys/deploy", "-o", "IdentitiesOnly=yes", "-o", "BatchMode=yes"])
        strict = dswt.Target(Path("/keys/deploy"), Path("/run/known_hosts")).ssh
        self.assertEqual(strict[:len(default.ssh)], default.ssh)
        self.assertIn("StrictHostKeyChecking=yes", strict)
        self.assertIn("UserKnownHostsFile=/run/known_hosts", strict)
        self.assertIn("GlobalKnownHostsFile=/dev/null", strict)

    def test_ssh_host_changes_only_the_destination_and_keeps_the_host_key(self):
        default = dswt.Target(Path("/keys/deploy"), Path("/run/known_hosts"))
        self.assertEqual(default.address, "dswt@192.0.2.1")
        self.assertFalse([option for option in default.ssh if option.startswith("HostKeyAlias")])
        routed = dswt.Target(Path("/keys/deploy"), Path("/run/known_hosts"), "dswt-server.example.ts.net")
        self.assertEqual(routed.address, "dswt@dswt-server.example.ts.net")
        options = routed.ssh[:]
        alias = options.index("HostKeyAlias=192.0.2.1")
        self.assertEqual(options.pop(alias - 1), "-o")
        options.remove("HostKeyAlias=192.0.2.1")
        self.assertEqual(options, default.ssh)
        self.assertEqual(routed.profile["ipv4"], "192.0.2.1")
        self.assertEqual(dswt.Target(Path("/keys/deploy"), None, "100.64.0.7").address, "dswt@100.64.0.7")
        for host in ("-oProxyCommand=true", "host name", "host;true", "user@host", "fd7a:115c:a1e0::1"):
            with self.subTest(host=host), self.assertRaises(ValueError):
                dswt.Target(Path("/keys/deploy"), None, host)

    def test_ssh_host_comes_from_the_flag_or_the_environment(self):
        for arguments, environment, expected in ((["--ssh-host", "100.64.0.7"], {}, "100.64.0.7"),
                                                 ([], {"DSWT_SSH_HOST": "dswt-server"}, "dswt-server"),
                                                 ([], {}, None)):
            with self.subTest(arguments=arguments), mock.patch.dict(os.environ, environment, clear=True), \
                    mock.patch("sys.argv", ["dswt.py", "verify", *arguments]), \
                    mock.patch.object(dswt, "Target", side_effect=Stop) as target:
                with self.assertRaises(Stop):
                    dswt.main()
                self.assertEqual(target.call_args.args[2], expected)

    def test_served_certificate_must_exist_and_match_the_profile(self):
        self.assertEqual(self.target(self.pem).served_certificate(), self.pem)
        with self.assertRaisesRegex(RuntimeError, "no TLS certificate"):
            self.target(None).served_certificate()
        with self.assertRaisesRegex(RuntimeError, "does not match"):
            self.target(self.other_pem).served_certificate()

    def sync_calls(self, target):
        """The commands sync runs up to and including its certificate check."""
        calls = []
        def run(arguments, **options):
            calls.append(arguments)
            return SimpleNamespace(returncode=0, stdout="")
        with mock.patch.object(dswt.subprocess, "run", side_effect=run), \
                mock.patch.object(target, "served_certificate", side_effect=Stop):
            with self.assertRaises(Stop):
                target.sync("0123456789ab")
        return calls

    def test_sync_uploads_local_tls_files_without_overwriting(self):
        (self.local / "tls/current.key").write_text("key")
        (self.local / "tls/current.pem").write_text(self.pem)
        tls = [call for call in self.sync_calls(self.target(self.pem)) if str(self.local / "tls/current.key") in call]
        self.assertEqual(len(tls), 1)
        self.assertIn("--ignore-existing", tls[0])
        self.assertIn(str(self.local / "tls/current.pem"), tls[0])

    def test_sync_installs_scheduled_archive_pruning(self):
        target = self.target(self.pem)
        calls = self.sync_calls(target)
        scripts = [call for call in calls if str(dswt.ROOT / "deploy/rotate-archive.sh") in call]
        self.assertEqual(len(scripts), 1)
        self.assertIn("--chmod=F755", scripts[0])
        crontab = [call.args[0] for call in target.run.call_args_list if "crontab" in call.args[0]]
        self.assertEqual(len(crontab), 1)
        # Replaces any earlier entry instead of adding one per deploy.
        self.assertIn("grep -v rotate-archive.sh", crontab[0])
        self.assertIn(f"{dswt.REMOTE}/rotate-archive.sh", crontab[0])
        self.assertTrue(dswt.ROTATION.startswith("*/10 * * * * "))

    def test_small_archive_still_prunes_expired_friend_rooms(self):
        script = self.local / "rotate-archive.sh"
        script.write_bytes((ROOT / "deploy/rotate-archive.sh").read_bytes())
        docker = self.local / "docker"
        docker.write_text("""#!/bin/sh
case " $* " in
    *" psql "*) cat > retention.sql ;;
    *" du -sm /archive "*) echo 1 ;;
    *) exit 1 ;;
esac
""")
        docker.chmod(0o755)
        env = dict(os.environ, PATH=f"{self.local}:{os.environ['PATH']}", DSWT_ARCHIVE_LIMIT_MB="4096")
        REAL_RUN(["sh", str(script)], env=env, check=True, capture_output=True)
        self.assertIn("SELECT dswt.prune_friend_rooms()", (self.local / "retention.sql").read_text())

    def test_tidy_rotates_through_the_shared_script(self):
        target = self.target(self.pem)
        target.compose = mock.Mock()
        target.tidy()
        scripts = [call.args[0] for call in target.run.call_args_list]
        self.assertEqual(scripts[0], f"{dswt.REMOTE}/rotate-archive.sh now")
        self.assertFalse([call for call in target.compose.call_args_list if "pg_basebackup" in call.args])

    def test_sync_without_local_tls_files_uploads_none_and_still_checks_the_pin(self):
        calls = self.sync_calls(self.target(self.pem))
        self.assertFalse([call for call in calls if any(str(self.local / "tls") in str(part) for part in call)])
        self.assertTrue(calls)

    def test_sync_refuses_half_of_the_local_tls_pair(self):
        (self.local / "tls/current.pem").write_text(self.pem)
        with self.assertRaisesRegex(ValueError, "together"), mock.patch.object(dswt.subprocess, "run"):
            self.target(self.pem).sync("0123456789ab")

    def test_ready_trusts_the_local_certificate_or_else_the_verified_served_one(self):
        served = self.target(self.pem)
        self.assertEqual(served.pinned_certificate(), self.pem)
        self.assertEqual(served.pinned_certificate(), self.pem)
        self.assertEqual(served.run.call_count, 1)
        with self.assertRaisesRegex(RuntimeError, "does not match"):
            self.target(self.other_pem).pinned_certificate()
        (self.local / "tls/current.pem").write_text(self.other_pem)
        local = self.target(None)
        self.assertEqual(local.pinned_certificate(), self.other_pem)
        local.run.assert_not_called()

    def pull(self, environment):
        calls = []
        def check_output(arguments, **options):
            calls.append((arguments, options))
            if arguments[:3] == ["gh", "auth", "token"]:
                return "gh-token\n"
            return "unix:///var/run/docker.sock\n" if arguments[1] == "context" else "digest\n"
        def run(arguments, **options):
            calls.append((arguments, options))
            return SimpleNamespace(returncode=0)
        with mock.patch.dict(os.environ, environment, clear=True), \
                mock.patch.object(dswt.subprocess, "check_output", side_effect=check_output), \
                mock.patch.object(dswt.subprocess, "run", side_effect=run), mock.patch("builtins.print"):
            dswt.pull_images("0123456789ab")
        return calls

    def test_registry_token_comes_from_the_environment_without_gh(self):
        calls = self.pull({"DSWT_REGISTRY_TOKEN": "ci-token", "GITHUB_ACTOR": "owner", "PATH": os.environ.get("PATH", "")})
        self.assertFalse([arguments for arguments, _ in calls if arguments[0] == "gh"])
        login = [(arguments, options) for arguments, options in calls if "login" in arguments]
        self.assertEqual(len(login), 1)
        arguments, options = login[0]
        self.assertEqual(options["input"], "ci-token")
        self.assertEqual(arguments[arguments.index("--username") + 1], "owner")
        for arguments, options in calls:
            self.assertNotIn("ci-token", " ".join(arguments))
            self.assertNotIn("DSWT_REGISTRY_TOKEN", options.get("env", {}))

    def test_published_digests_are_pulled_instead_of_the_tag(self):
        server, validator, legacy = ("sha256:" + letter * 64 for letter in "abc")
        calls = self.pull({"DSWT_REGISTRY_TOKEN": "ci-token", "GITHUB_ACTIONS": "true", "DSWT_SERVER_DIGEST": server,
                           "DSWT_VALIDATOR_DIGEST": validator, "DSWT_LEGACY_TLS_DIGEST": legacy,
                           "PATH": os.environ.get("PATH", "")})
        pulls = [arguments[-1] for arguments, _ in calls if "pull" in arguments]
        self.assertEqual(pulls, [f"{dswt.REGISTRY}/dswt-server@{server}", f"{dswt.REGISTRY}/dswt-validator@{validator}",
                                 f"{dswt.REGISTRY}/dswt-legacy-tls@{legacy}"])
        tags = [arguments[-2:] for arguments, _ in calls if "tag" in arguments]
        self.assertEqual(tags, [[pulls[0], "dswt-server:0123456789ab"], [pulls[1], "dswt-validator:0123456789ab"],
                                [pulls[2], "dswt-legacy-tls:0123456789ab"]])

    def test_ci_refuses_to_pull_a_movable_tag(self):
        for environment in ({"GITHUB_ACTIONS": "true"},
                            {"DSWT_SERVER_DIGEST": "sha256:" + "a" * 64},
                            {"DSWT_SERVER_DIGEST": "sha256:" + "a" * 64, "DSWT_VALIDATOR_DIGEST": "latest"}):
            with self.subTest(environment=environment), self.assertRaisesRegex(ValueError, "digest"):
                self.pull(dict(environment, DSWT_REGISTRY_TOKEN="ci-token"))

    def test_registry_token_falls_back_to_gh(self):
        calls = self.pull({"PATH": os.environ.get("PATH", "")})
        self.assertIn(["gh", "auth", "token"], [arguments for arguments, _ in calls])
        login = [(arguments, options) for arguments, options in calls if "login" in arguments][0]
        self.assertEqual(login[1]["input"], "gh-token")
        self.assertEqual(login[0][login[0].index("--username") + 1], "token")


if __name__ == "__main__":
    unittest.main()
