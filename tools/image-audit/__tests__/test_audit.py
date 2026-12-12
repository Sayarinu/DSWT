import copy
import gzip
import io
import json
from pathlib import Path
import sys
import subprocess
import tempfile
import tarfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import audit
import oci


class ContextTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name).resolve()
        self.tracked = {"LICENSE", "NOTICE", "src/server/Dockerfile", "src/server/Dockerfile.dockerignore", "src/server/src/main.cpp"}
        self.tracked.update(audit.SERVER_CODEC_INPUTS)
        for name in self.tracked:
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("reviewed source " + name)
        self.rules = self.root / "src/server/Dockerfile.dockerignore"
        self.rules.write_text("**\n" + "".join("!" + p + "\n" for p in sorted(self.tracked)))

    def test_nested_private_files_are_not_staged_even_with_source_extensions(self):
        for name in ("game/private.nds", "src/server/src/unexpected.cpp", "src/server/.env", "src/server/private.txt"):
            path = self.root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(oci.PRIVATE_SENTINEL)
        result = audit.stage_context(self.root, self.root / "output", "server", self.tracked)
        self.assertEqual(set(result), self.tracked)
        self.assertEqual({p.relative_to(self.root / "output").as_posix() for p in (self.root / "output").rglob("*") if p.is_file()}, self.tracked)
        self.assertEqual((self.root / "output/src/server/src").stat().st_mode & 0o777, 0o755)
        self.assertEqual((self.root / "output/src/server/src/main.cpp").stat().st_mode & 0o777, 0o644)

    def test_new_tracked_source_requires_an_explicit_allowlist_update(self):
        (self.root / "src/server/src/new.cpp").write_text("new code")
        with self.assertRaisesRegex(ValueError, "Update src/server/Dockerfile.dockerignore"):
            audit.context_files(self.root, "server", self.tracked | {"src/server/src/new.cpp"})

    def test_parent_or_wildcard_allowance_cannot_mask_private_descendants(self):
        for rule in ("!src/server/", "!src/server/**", "!src/server/src/*.cpp"):
            with self.subTest(rule=rule):
                self.rules.write_text("**\n" + rule + "\n")
                with self.assertRaisesRegex(ValueError, "literal"):
                    audit.context_files(self.root, "server", self.tracked)

    def test_symlinks_and_private_marker_in_approved_source_are_rejected(self):
        source = self.root / "src/server/src/main.cpp"
        source.write_bytes(oci.PRIVATE_SENTINEL)
        with self.assertRaisesRegex(ValueError, "Private sentinel"):
            audit.stage_context(self.root, self.root / "output", "server", self.tracked)
        source.unlink()
        source.symlink_to(self.root / "LICENSE")
        with self.assertRaisesRegex(ValueError, "unlinked"):
            audit.context_files(self.root, "server", self.tracked)

    def test_real_repository_allowlists_cover_all_tracked_service_files(self):
        tracked = set(audit.git("ls-files").splitlines())
        for service in audit.SERVICES:
            with self.subTest(service=service):
                audit.context_files(audit.ROOT, service, tracked)

    def test_old_python_is_rejected_before_workspace_or_network_operations(self):
        with patch.object(sys, "version_info", (3, 9)), patch.object(audit, "workspace_path") as workspace:
            with self.assertRaisesRegex(ValueError, "Python 3.12"):
                audit.main()
            workspace.assert_not_called()


class EvidenceTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.context = Path(self.temp.name)

    def test_private_builder_uses_only_ghcr_and_clears_credentials_on_failure(self):
        private = self.context / "isolated.json"
        settings = {"auths": {"ghcr.io": {"auth": "example"}, "elsewhere": {"auth": "unrelated"}},
                    "proxies": {"default": {"httpProxy": "unrelated"}}}
        for extra, expected in [
            ({}, {"auths": {"ghcr.io": {"auth": "example"}}}),
            ({"credsStore": "desktop"}, {"credHelpers": {"ghcr.io": "desktop"}}),
            ({"credsStore": "desktop", "credHelpers": {"ghcr.io": "pass"}}, {"credHelpers": {"ghcr.io": "pass"}}),
        ]:
            (self.context / "config.json").write_text(json.dumps(settings | extra))
            with self.assertRaisesRegex(RuntimeError, "build failed"):
                with audit.server_pull_credentials(private, self.context):
                    self.assertEqual(json.loads(private.read_text()), expected)
                    raise RuntimeError("build failed")
            self.assertEqual(json.loads(private.read_text()), {})
        (self.context / "config.json").write_text("{}")
        with self.assertRaisesRegex(ValueError, "docker login ghcr.io"):
            with audit.server_pull_credentials(private, self.context):
                self.fail("Missing credentials")

    def test_server_report_is_bound_to_staged_pins_and_oci_provenance(self):
        dockerfile = self.context / "contexts/server/src/server/Dockerfile"
        dockerfile.parent.mkdir(parents=True)
        repos = json.loads(audit.PINS.read_text())["server_bases"]
        pins = {stage: repo + "@sha256:" + digit * 64 for (stage, repo), digit in zip(repos.items(), "ab", strict=True)}
        dockerfile.write_text("".join(f"FROM {ref} AS {stage}\n" for stage, ref in pins.items()))
        materials = [{"uri": f"pkg:docker/{repo}?digest=sha256%3A{pins[stage][-64:]}&platform=linux%2Famd64",
                      "digest": {"sha256": pins[stage][-64:]}} for stage, repo in repos.items()]
        report = {"platform": "linux/amd64", "pins": {"server_bases": pins}}
        for version, predicate in [("v0.2", {"materials": materials}),
                                   ("v1", {"buildDefinition": {"resolvedDependencies": materials}})]:
            metadata = {"provenance": [{"predicateType": "https://slsa.dev/provenance/" + version, "predicate": predicate}]}
            audit.verify_server_bases(self.context, report, metadata)
            with self.assertRaisesRegex(ValueError, "staged Dockerfile"):
                audit.verify_server_bases(self.context, report | {"pins": {"server_bases": {}}}, metadata)
            for change in (lambda m: m.pop(), lambda m: m.append(copy.deepcopy(m[0])),
                           lambda m: m[0]["digest"].update(sha256="c" * 64),
                           lambda m: m[0].update(uri=m[1]["uri"])):
                altered = copy.deepcopy(materials)
                change(altered)
                with patch.dict(predicate if version == "v0.2" else predicate["buildDefinition"],
                                {"materials" if version == "v0.2" else "resolvedDependencies": altered}):
                    with self.assertRaisesRegex(ValueError, "provenance"):
                        audit.verify_server_bases(self.context, report, metadata)
        for invalid in (dockerfile.read_text().replace("@sha256:", ":tag-"),
                        dockerfile.read_text().replace("ghcr.io", "another.registry"),
                        dockerfile.read_text() + "FROM scratch AS extra\n"):
            dockerfile.write_text(invalid)
            with self.assertRaisesRegex(ValueError, "server base"):
                audit.server_base_pins(dockerfile)

    def test_legacy_provenance_binds_the_base_images_and_source_downloads(self):
        dockerfile = self.context / "contexts/legacy-tls/src/legacy-tls/Dockerfile"
        dockerfile.parent.mkdir(parents=True)
        repos = json.loads(audit.PINS.read_text())["server_bases"]
        pins = {stage: repo + "@sha256:" + digit * 64 for (stage, repo), digit in zip(repos.items(), "ab", strict=True)}
        sources = [("https://example.test/nginx.tar.gz", "c" * 64), ("https://example.test/openssl.tar.gz", "d" * 64)]
        dockerfile.write_text("".join(f"FROM {ref} AS {stage}\n" for stage, ref in pins.items()) +
                              "".join(f"ADD --checksum=sha256:{digest} {url} /tmp/source\n" for url, digest in sources))
        materials = [{"uri": f"pkg:docker/{repo}?digest=sha256:{pins[stage][-64:]}&platform=linux/amd64",
                      "digest": {"sha256": pins[stage][-64:]}} for stage, repo in repos.items()]
        materials += [{"uri": url, "digest": {"sha256": digest}} for url, digest in sources]
        report = {"platform": "linux/amd64", "pins": {"legacy_tls_bases": pins}}
        metadata = {"provenance": [{"predicateType": "https://slsa.dev/provenance/v1",
                                    "predicate": {"buildDefinition": {"resolvedDependencies": materials}}}]}
        audit.verify_server_bases(self.context, report, metadata, "legacy-tls")
        metadata["provenance"][0]["predicate"]["buildDefinition"]["resolvedDependencies"] = materials[:-1]
        with self.assertRaisesRegex(ValueError, "provenance"):
            audit.verify_server_bases(self.context, report, metadata, "legacy-tls")

    def test_only_published_images_carry_provenance(self):
        # Docker's classic image store, used on GitHub runners, refuses to load provenance.
        runner = audit.Runner.__new__(audit.Runner)
        runner.workspace, runner.platform, runner.name = self.context, "linux/amd64", "owned-test-builder"
        runner.test_image = "owned-test-image"
        calls = []
        runner.run = lambda args, log: calls.append(args)
        with patch.object(audit, "git", return_value="0" * 40):
            runner.build("validator")
            runner.build("validator", test=True)
        self.assertIn("--provenance=mode=max", calls[0])
        self.assertNotIn("--load", calls[0])
        self.assertIn("--provenance=false", calls[1])
        self.assertIn("--load", calls[1])

    def test_failed_builder_removal_can_retry_without_overwriting_failure_log(self):
        runner = audit.Runner.__new__(audit.Runner)
        runner.workspace, runner.docker, runner.env = self.context, ["docker"], {}
        runner.name, runner.owned_builder, runner.cleanup_attempt = "owned-test-builder", True, 0
        error = subprocess.CalledProcessError(1, ["docker", "buildx", "rm"])
        with patch.object(audit, "command", side_effect=[error, None]) as command:
            with self.assertRaises(subprocess.CalledProcessError):
                runner.cleanup()
            self.assertTrue(runner.owned_builder)
            runner.cleanup()
            runner.cleanup()
            self.assertFalse(runner.owned_builder)
            self.assertEqual(command.call_count, 2)
            self.assertEqual(command.call_args_list[0].args, command.call_args_list[1].args)
        self.assertEqual({p.name for p in self.context.glob("*.log")},
                         {"remove-owned-builder-1.log", "remove-owned-builder-2.log"})

    def test_public_selftests_bind_source_constants_and_installed_package(self):
        key = (b'-----' + b'BEGIN PRIVATE KEY-----') + b"A" * 64 + (b'-----' + b'END PRIVATE KEY-----')
        source = b'const char sample[] = "' + key + b'";'
        archive = io.BytesIO()
        with tarfile.open(fileobj=archive, mode="w:xz") as output:
            entry = tarfile.TarInfo("source.c")
            entry.size = len(source)
            output.addfile(entry, io.BytesIO(source))
        (self.context / "gnutls-source.tar.xz").write_bytes(archive.getvalue())
        policy = {"source": {"archive_sha256": oci.sha256(archive.getvalue()), "file": "source.c",
                             "file_sha256": oci.sha256(source)}, "keys": {oci.sha256(key): "sample"},
                  "package": {"name": "libgnutls30t64", "version": "fixed"}}
        policy_path = self.context / "policy.json"
        policy_path.write_text(json.dumps(policy))
        with patch.object(audit, "PUBLIC_SELFTESTS", policy_path):
            self.assertEqual(audit.verified_public_selftests(self.context), policy)
            policy["keys"] = {oci.sha256(key): "wrong_constant"}
            policy_path.write_text(json.dumps(policy))
            with self.assertRaisesRegex(ValueError, "source constants"):
                audit.verified_public_selftests(self.context)
        image = oci.Image()
        image.public_selftests = [{"path": "library"}]
        image.files["var/lib/dpkg/status"] = {"type": "file", "data": b"Package: libc6\nStatus: install ok installed\nVersion: 1\n\n"}
        with self.assertRaisesRegex(ValueError, "installed package"):
            audit.public_selftest_bindings(image, policy)

    def test_missing_or_changed_canonical_notice_is_rejected(self):
        image = oci.Image()
        for name in ("LICENSE", "NOTICE"):
            (self.context / name).write_bytes(name.encode())
            image.files["usr/share/dswt/" + name] = {"type": "file", "data": name.encode()}
        (self.context / "src/server/migrations").mkdir(parents=True)
        for i in range(20):
            image.files[f"usr/share/doc/package{i}/copyright"] = {"type": "file", "sha256": "1" * 64}
        image.files["var/lib/dpkg/status"] = {"type": "file", "data": b"Package: libc6\nStatus: install ok installed\nVersion: 1\n\n"}
        image.files["usr/share/doc/libc6/copyright"] = {"type": "file", "sha256": "2" * 64}
        self.assertEqual(audit.audit_sources(image, self.context, "server")["verified_source_files"], 2)
        image.files["usr/share/dswt/NOTICE"]["data"] = b"different notice"
        with self.assertRaisesRegex(ValueError, "changed packaged"):
            audit.audit_sources(image, self.context, "server")
        del image.files["usr/share/dswt/NOTICE"]
        with self.assertRaisesRegex(ValueError, "Missing required"):
            audit.audit_sources(image, self.context, "server")

    def test_pinned_core_and_runtime_archives_are_bound_to_packaged_source(self):
        context = self.context / "context"
        (context / "src/validator").mkdir(parents=True)
        output = io.BytesIO()
        core = {"LICENSE": b"upstream license", "Directory.Build.props": b"props", "PKHeX.Core/Example.cs": b"core source"}
        with tarfile.open(fileobj=output, mode="w:gz") as archive:
            for name, data in core.items():
                entry = tarfile.TarInfo("PKHeX-revision/" + name)
                entry.size = len(data)
                archive.addfile(entry, io.BytesIO(data))
        reference = self.context / "reference.tar.gz"
        reference.write_bytes(output.getvalue())
        runtime = gzip.compress(b"complete pinned runtime source")
        inputs = {"LICENSE": b"root license", "NOTICE": b"root notice",
                  "src/validator/upstream.env": f"PKHEX_REVISION=revision\nPKHEX_ARCHIVE_SHA256={oci.sha256(output.getvalue())}\n".encode(),
                  "src/validator/runtime-sources.tsv": f"grpc-dotnet grpc/grpc-dotnet revision {oci.sha256(runtime)} 1.0\n".encode()}
        image = oci.Image()
        for name, data in inputs.items():
            (context / name).write_bytes(data)
            image.files[oci.SOURCE + name] = {"type": "file", "data": data}
        for name, data in core.items():
            image.files[oci.SOURCE + "src/validator/.deps/pkhex/" + name] = {"type": "file", "data": data}
        runtime_path = oci.SOURCE + "src/validator/.deps/runtime-source/grpc-dotnet-revision.tar.gz"
        image.files[runtime_path] = {"type": "file", "data": runtime}
        for name in [f"usr/share/doc/package{i}/copyright" for i in range(20)] + ["usr/share/dotnet/LICENSE.txt", "usr/share/dotnet/ThirdPartyNotices.txt"]:
            image.files[name] = {"type": "file", "sha256": "1" * 64}
        image.files["var/lib/dpkg/status"] = {"type": "file", "data": b"Package: libc6\nStatus: install ok installed\nVersion: 1\n\n"}
        image.files["usr/share/doc/libc6/copyright"] = {"type": "file", "sha256": "2" * 64}
        self.assertEqual(audit.audit_sources(image, context, "validator", reference)["verified_source_files"], 8)
        core_path = oci.SOURCE + "src/validator/.deps/pkhex/PKHeX.Core/Example.cs"
        image.files[core_path]["data"] = b"changed core"
        with self.assertRaisesRegex(ValueError, "changed packaged"):
            audit.audit_sources(image, context, "validator", reference)
        image.files[core_path]["data"] = core["PKHeX.Core/Example.cs"]
        image.files[runtime_path]["data"] = b"tampered archive"
        with self.assertRaisesRegex(ValueError, "Runtime source archive mismatch"):
            audit.audit_sources(image, context, "validator", reference)
        reference.write_bytes(b"tampered reference")
        with self.assertRaisesRegex(ValueError, "source archive hash mismatch"):
            audit.audit_sources(image, context, "validator", reference)

    def test_missing_required_package_notice_fails_with_many_other_notices(self):
        image = oci.Image()
        for name in ("LICENSE", "NOTICE"):
            (self.context / name).write_bytes(name.encode())
            image.files["usr/share/dswt/" + name] = {"type": "file", "data": name.encode()}
        (self.context / "src/server/migrations").mkdir(parents=True)
        image.files["var/lib/dpkg/status"] = {"type": "file", "data": b"Package: libc6\nStatus: install ok installed\nVersion: 1\n\nPackage: libpq5\nStatus: install ok installed\nVersion: 16\n\n"}
        for name in ["libc6", "postgresql-16"] + ["unrelated" + str(i) for i in range(25)]:
            image.files[f"usr/share/doc/{name}/copyright"] = {"type": "file", "sha256": "1" * 64}
        image.files["usr/share/doc/libpq5"] = {"type": "symlink", "target": "postgresql-16"}
        self.assertEqual(audit.audit_sources(image, self.context, "server")["base_notices"]["usr/share/doc/libpq5/copyright"]["resolved"],
                         "usr/share/doc/postgresql-16/copyright")
        del image.files["usr/share/doc/postgresql-16/copyright"]
        with self.assertRaisesRegex(ValueError, "Missing required image file"):
            audit.audit_sources(image, self.context, "server")

    def scan(self):
        packages = [{"Name": "libc6" if i == 0 else "libpq5" if i == 1 else "p" + str(i), "Version": "1"} for i in range(25)]
        self.expected_os = {(p["Name"], p["Version"]) for p in packages}
        report = {"SchemaVersion": 2, "ArtifactType": "container_image", "Metadata": {"ImageID": "sha256:config"}, "Results": [
            {"Class": "os-pkgs", "Packages": packages, "Licenses": [{"Name": "MIT"}],
             "Vulnerabilities": [{"VulnerabilityID": "CVE-example", "Severity": "HIGH"}]}]}
        sbom = {"bomFormat": "CycloneDX", "components": [{"name": p["Name"], "version": p["Version"]} for p in packages],
                "vulnerabilities": [{"id": "CVE-example"}]}
        return report, sbom

    def test_findings_remain_visible_but_missing_scan_coverage_fails(self):
        report, sbom = self.scan()
        result = audit.scanner_coverage(report, sbom, "server", self.context, "sha256:config", self.expected_os)
        self.assertEqual(result["vulnerabilities_by_severity"], {"HIGH": 1})
        self.assertFalse(result["publication_permitted"])
        for missing in ("Packages", "Licenses"):
            altered = copy.deepcopy(report)
            del altered["Results"][0][missing]
            with self.assertRaises(ValueError):
                audit.scanner_coverage(altered, sbom, "server", self.context, "sha256:config", self.expected_os)
        for missing in ("components", "vulnerabilities"):
            altered = copy.deepcopy(sbom)
            del altered[missing]
            with self.assertRaises(ValueError):
                audit.scanner_coverage(report, altered, "server", self.context, "sha256:config", self.expected_os)
        with self.assertRaisesRegex(ValueError, "configuration"):
            audit.scanner_coverage(report, sbom, "server", self.context, "sha256:other", self.expected_os)

    def test_one_missing_runtime_os_package_fails_despite_many_other_packages(self):
        report, sbom = self.scan()
        report["Results"][0]["Packages"] = [p for p in report["Results"][0]["Packages"] if p["Name"] != "libpq5"]
        self.assertGreater(len(report["Results"][0]["Packages"]), 20)
        with self.assertRaisesRegex(ValueError, "libpq5"):
            audit.scanner_coverage(report, sbom, "server", self.context, "sha256:config", self.expected_os)

    def test_os_version_binding_includes_trivy_epoch_and_release(self):
        report, sbom = self.scan()
        package = report["Results"][0]["Packages"][0]
        package.update(Epoch=1, Release="0ubuntu1")
        sbom["components"][0]["version"] = "1:1-0ubuntu1"
        self.expected_os.remove(("libc6", "1"))
        self.expected_os.add(("libc6", "1:1-0ubuntu1"))
        audit.scanner_coverage(report, sbom, "server", self.context, "sha256:config", self.expected_os)
        package["Release"] = "0ubuntu2"
        with self.assertRaisesRegex(ValueError, "OS inventory"):
            audit.scanner_coverage(report, sbom, "server", self.context, "sha256:config", self.expected_os)

    def test_buildkit_output_metadata_must_identify_the_image_index(self):
        path = self.context / "server.build.json"
        build = {"containerimage.digest": "sha256:index", "containerimage.descriptor": {
            "digest": "sha256:index", "mediaType": "application/vnd.oci.image.index.v1+json"}}
        path.write_text(json.dumps(build))
        metadata = {"index_digest": "sha256:index", "config_digest": "sha256:config"}
        audit.build_digest_bindings(self.context, "server", metadata)
        build["containerimage.digest"] = "sha256:config"
        path.write_text(json.dumps(build))
        with self.assertRaisesRegex(ValueError, "BuildKit"):
            audit.build_digest_bindings(self.context, "server", metadata)

    def test_single_field_report_mutations_do_not_pass_internal_evidence_bindings(self):
        database = self.context / "cache/db"
        database.mkdir(parents=True)
        (database / "trivy.db").write_bytes(b"fixed advisory bytes")
        (database / "metadata.json").write_text('{"UpdatedAt":"2026-10-28"}')
        image = oci.Image()
        prefix = oci.SOURCE + "src/validator/.deps/pkhex/PKHeX.Core/Resources/"
        resources = {}
        for i in range(1731):
            value = {"size": 1, "sha256": oci.sha256(bytes([i % 256]))}
            path = f"text/other/es-419/{i}-es-419.txt"
            image.files[prefix + path] = dict(value, type="file")
            resources[f"PKHeX.Core.Resources.text.other.es_419.{i}-es-419.txt"] = value
        image.files["app/PKHeX.Core.dll"] = {"sha256": "assembly hash"}
        audit.write_json(self.context / "validator.resources.json", {"count": 1731, "assembly_sha256": "assembly hash", "resources": resources})
        report = {"source_commit": "commit", "advisory_database": {name: audit.digest_file(database / name) for name in ("trivy.db", "metadata.json")},
                  "advisory_metadata": {"UpdatedAt": "2026-10-28"}, "images": {"validator": {"embedded_resources": {"count": 1731, "assembly_sha256": "assembly hash"}}}}
        metadata = {"config": {"Labels": {"org.opencontainers.image.revision": "commit"}}}
        audit.evidence_bindings(self.context, report, "validator", image, metadata)
        for field in ("commit", "database", "metadata", "resources"):
            altered = copy.deepcopy(report)
            if field == "commit":
                altered["source_commit"] = "different commit"
            elif field == "database":
                altered["advisory_database"]["trivy.db"] = "different hash"
            elif field == "metadata":
                altered["advisory_metadata"]["UpdatedAt"] = "different date"
            else:
                altered["images"]["validator"]["embedded_resources"]["count"] = 0
            with self.subTest(field=field), self.assertRaises(ValueError):
                audit.evidence_bindings(self.context, altered, "validator", image, metadata)

    def test_dotnet_runtime_coverage_cannot_be_replaced_by_source_lockfile_results(self):
        (self.context / "src/validator").mkdir(parents=True)
        (self.context / "src/validator/packages.lock.json").write_text(json.dumps({"dependencies": {"net10.0": {
            "Google.Protobuf": {"type": "Direct", "resolved": "3.36.2"}}}}))
        report, sbom = self.scan()
        report["Results"].append({"Target": "source/src/validator/packages.lock.json", "Packages": [{"Name": "Google.Protobuf", "Version": "3.36.2"}]})
        sbom["components"].append({"name": "Google.Protobuf", "version": "3.36.2"})
        with self.assertRaisesRegex(ValueError, "runtime packages"):
            audit.scanner_coverage(report, sbom, "validator", self.context, "sha256:config", self.expected_os)
        report["Results"][-1]["Target"] = "app/Validator.deps.json"
        result = audit.scanner_coverage(report, sbom, "validator", self.context, "sha256:config", self.expected_os)
        self.assertEqual(result["dotnet_runtime_packages"], 1)


if __name__ == "__main__":
    unittest.main()
