#!/usr/bin/env python3
"""Build and inspect private local OCI images. Never publish or reset a workspace."""

import argparse
import ast
from collections import Counter
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tarfile
from urllib.parse import unquote
import urllib.request
import uuid

import oci


EXPECTED_CORE_RESOURCES = 1731
LEGACY_TLS_SOURCES = 2
TRIVY_SCHEMA = 2


ROOT = Path(__file__).resolve().parents[2]
PINS = Path(__file__).with_name("pins.json")
PUBLIC_SELFTESTS = Path(__file__).with_name("public-selftests.json")
SERVICES = ("server", "validator", "legacy-tls")
SERVER_CODEC_INPUTS = (
    "src/client/core/src/wonder_trade/pokemon_codec.c",
    "src/client/core/include/wonder_trade/pokemon_codec.h",
    "src/client/core/include/wonder_trade/wire_layout.h",
)
SOURCE_REPOSITORY = "https://github.com/Sayarinu/DSWT"


def digest_file(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def write_json(path, data):
    with path.open("x") as output:
        json.dump(data, output, indent=2, sort_keys=True)
        output.write("\n")


@contextmanager
def server_pull_credentials(config, docker_config):
    # Forward only the GHCR login, and clear it before any scanner mounts the workspace.
    source = docker_config / "config.json"
    settings = json.loads(source.read_text()) if source.is_file() else {}
    helper = settings.get("credHelpers", {}).get("ghcr.io") or settings.get("credsStore")
    auth = settings.get("auths", {}).get("ghcr.io")
    if helper:
        credentials = {"credHelpers": {"ghcr.io": helper}}
    elif auth:
        credentials = {"auths": {"ghcr.io": auth}}
    else:
        raise ValueError("Run docker login ghcr.io with read access to the private server base images")
    try:
        config.write_text(json.dumps(credentials))
        yield
    finally:
        config.write_text("{}")


def service_base_pins(dockerfile, service="server"):
    repositories = json.loads(PINS.read_text())["server_bases"]
    source = dockerfile.read_text()
    lines = re.findall(r"^\s*(FROM\b[^\n]*)", source, re.I | re.M)
    if service == "server" and len(lines) != len(repositories):
        raise ValueError("Expected exactly the two published server bases")
    pins = {}
    for stage, repository in repositories.items():
        match = re.findall(rf"^FROM ({re.escape(repository)}@sha256:[0-9a-f]{{64}}) AS {stage}$", source, re.M)
        if len(match) != 1:
            raise ValueError(f"Expected one pinned {service} base for {stage}")
        pins[stage] = match[0]
    if service == "legacy-tls":
        sources = re.findall(r"^ADD --checksum=sha256:([0-9a-f]{64}) (https://\S+) ", source, re.M)
        if len(sources) != LEGACY_TLS_SOURCES:
            raise ValueError("Expected two checksum-pinned legacy TLS sources")
    return pins


def server_base_pins(dockerfile):
    return service_base_pins(dockerfile)


def verify_server_bases(workspace, report, metadata, service="server"):
    dockerfile = workspace / "contexts" / service / "src" / service / "Dockerfile"
    pins = service_base_pins(dockerfile, service)
    pin_name = "server_bases" if service == "server" else "legacy_tls_bases"
    if report["pins"][pin_name] != pins:
        raise ValueError(f"Reported {service} bases differ from the staged Dockerfile")
    expected = []
    for ref in pins.values():
        repo, digest = ref.split("@")
        expected.append((f"pkg:docker/{repo}?digest={digest}&platform={report['platform']}", digest[7:]))
    if service == "legacy-tls":
        for digest, url in re.findall(r"^ADD --checksum=sha256:([0-9a-f]{64}) (\S+) ", dockerfile.read_text(), re.M):
            expected.append((url, digest))
    for statement in metadata["provenance"]:
        predicate = statement["predicate"]
        if statement["predicateType"] == "https://slsa.dev/provenance/v1":
            materials = predicate["buildDefinition"]["resolvedDependencies"]
        else:
            materials = predicate["materials"]
        actual = [(unquote(item["uri"]), item["digest"]["sha256"]) for item in materials]
        if sorted(expected) != sorted(actual):
            raise ValueError(f"BuildKit provenance differs from the pinned {service} inputs")


def command(args, **kwargs):
    return subprocess.run(args, text=True, check=True, **kwargs)


def git(*args):
    return command(["git", "-C", str(ROOT), *args], stdout=subprocess.PIPE).stdout.strip()


def context_files(root, service, tracked):
    rules = (root / "src" / service / "Dockerfile.dockerignore").read_text().splitlines()
    if [r for r in rules if r and not r.startswith("#")][0] != "**":
        raise ValueError("Service context must deny all files first")
    included = set()
    for rule in rules:
        if not rule or rule.startswith("#") or rule == "**":
            continue
        if not rule.startswith("!") or rule.endswith("/") or any(c in rule for c in "*?[]"):
            raise ValueError("Use literal service context allowances")
        path = oci.safe_path(rule[1:].rstrip("/"))
        if not rule.endswith("/"):
            included.add(path)
    expected = {p for p in tracked if p.startswith(f"src/{service}/") and (root / p).exists()}
    expected.update(("LICENSE", "NOTICE"))
    if service == "server":
        expected.update(SERVER_CODEC_INPUTS)
    if service == "validator":
        expected.add("src/server/proto/trade.proto")
    if included != expected:
        raise ValueError(f"Update src/{service}/Dockerfile.dockerignore for reviewed tracked files: "
                         f"missing={sorted(expected - included)}, unexpected={sorted(included - expected)}")
    for name in included:
        path = root / name
        info = path.lstat()
        if (path.resolve() != path.absolute() or not stat.S_ISREG(info.st_mode) or info.st_nlink != 1
                or oci.prohibited(name)):
            raise ValueError("Build inputs must be ordinary unlinked source files: " + name)
    return sorted(included)


def stage_context(root, destination, service, tracked):
    inventory = {}
    for name in context_files(root, service, tracked):
        source, target = root / name, destination / name
        target.parent.mkdir(parents=True, exist_ok=True)
        data = source.read_bytes()
        if oci.PRIVATE_SENTINEL in data:
            raise ValueError("Private sentinel in approved source input")
        target.write_bytes(data)
        # The private workspace protects host inputs; image notices stay readable.
        target.chmod(0o755 if source.stat().st_mode & 0o111 else 0o644)
        inventory[name] = {"sha256": oci.sha256(data), "size": len(data)}
    for path in destination.rglob("*"):
        if path.is_dir():
            path.chmod(0o755)
    return inventory


def audit_sources(image, context, service, pkhex_archive=None):
    expected = {}
    if service in ("server", "legacy-tls"):
        for name in ("LICENSE", "NOTICE"):
            expected["usr/share/dswt/" + name] = (context / name).read_bytes()
        if service == "server":
            for path in (context / "src/server/migrations").iterdir():
                expected["usr/local/share/dswt/migrations/" + path.name] = path.read_bytes()
        else:
            for name in ("LICENSE.openssl", "LICENSE.nginx"):
                expected["usr/share/dswt-legacy-tls/" + name] = (context / "src/legacy-tls" / name).read_bytes()
    elif service == "validator":
        for path in context.rglob("*"):
            if path.is_file():
                expected[oci.SOURCE + path.relative_to(context).as_posix()] = path.read_bytes()
        pin = dict(line.split("=", 1) for line in (context / "src/validator/upstream.env").read_text().splitlines())
        if digest_file(pkhex_archive) != pin["PKHEX_ARCHIVE_SHA256"]:
            raise ValueError("Pinned PKHeX source archive hash mismatch")
        prefix = "PKHeX-" + pin["PKHEX_REVISION"] + "/"
        with tarfile.open(pkhex_archive, "r:gz") as archive:
            for entry in archive:
                path = oci.safe_path(entry.name)
                if entry.isdir() and path == prefix.rstrip("/"):
                    continue
                if not path.startswith(prefix):
                    raise ValueError("Unexpected PKHeX source archive root")
                relative = path[len(prefix):]
                if not (relative in ("LICENSE", "Directory.Build.props") or relative.startswith("PKHeX.Core/")):
                    continue
                if entry.isdir():
                    continue
                if not entry.isfile():
                    raise ValueError("Linked PKHeX source file")
                expected[oci.SOURCE + "src/validator/.deps/pkhex/" + relative] = archive.extractfile(entry).read()
        for line in (context / "src/validator/runtime-sources.tsv").read_text().splitlines():
            if not line or line.startswith("#"):
                continue
            name, _, revision, digest, _ = line.split()
            path = oci.SOURCE + f"src/validator/.deps/runtime-source/{name}-{revision}.tar.gz"
            if oci.sha256(image.data(path)) != digest:
                raise ValueError("Runtime source archive mismatch: " + name)
            expected[path] = image.data(path)
        packaged = {p for p, item in image.files.items() if p.startswith(oci.SOURCE) and item["type"] != "directory"}
        if packaged != set(expected):
            raise ValueError("Packaged corresponding source differs from exact approved inputs")
    for path, data in expected.items():
        if image.data(path) != data:
            raise ValueError("Missing or changed packaged source/notice: " + path)
    notices = {}
    for package, _ in installed_packages(image):
        path = "usr/share/doc/" + package + "/copyright"
        resolved, entry = image.resolve_file(path)
        notices[path] = {"resolved": resolved, "sha256": entry["sha256"]}
    if service == "validator":
        for path in ("usr/share/dotnet/LICENSE.txt", "usr/share/dotnet/ThirdPartyNotices.txt"):
            if image.files.get(path, {}).get("type") != "file":
                raise ValueError("Missing .NET runtime notice: " + path)
            notices[path] = {"resolved": path, "sha256": image.files[path]["sha256"]}
    return {"verified_source_files": len(expected), "source_inventory": {p: oci.sha256(data) for p, data in sorted(expected.items())},
            "base_notices": notices}


def installed_packages(image):
    packages = set()
    for paragraph in image.data("var/lib/dpkg/status").decode().split("\n\n"):
        fields = dict(line.split(": ", 1) for line in paragraph.splitlines() if ": " in line and not line.startswith(" "))
        if fields.get("Status", "").endswith(" ok installed"):
            packages.add((fields["Package"], fields["Version"]))
    if not any(name == "libc6" for name, _ in packages):
        raise ValueError("Exported image has no complete installed dpkg inventory")
    return packages


def verified_public_selftests(workspace):
    policy = json.loads(PUBLIC_SELFTESTS.read_text())
    source = policy["source"]
    archive = workspace / "gnutls-source.tar.xz"
    if digest_file(archive) != source["archive_sha256"]:
        raise ValueError("Public self-test source archive hash mismatch")
    with tarfile.open(archive, "r:xz") as upstream:
        data = upstream.extractfile(source["file"]).read()
    if oci.sha256(data) != source["file_sha256"]:
        raise ValueError("Public self-test source file hash mismatch")
    keys = {}
    for match in re.finditer(rb'const char (\w+)\[\]\s*=\s*((?:"(?:[^"\\]|\\.)*"\s*)+);', data):
        value = "".join(ast.literal_eval(s.decode()) for s in re.findall(rb'"(?:[^"\\]|\\.)*"', match[2])).encode()
        for block in oci.KEY_BLOCK.finditer(value):
            keys[oci.sha256(block.group())] = match[1].decode()
    if keys != policy["keys"]:
        raise ValueError("Public self-test key hashes do not match pinned source constants")
    return policy


def public_selftest_bindings(image, policy):
    if image.public_selftests and (policy["package"]["name"], policy["package"]["version"]) not in installed_packages(image):
        raise ValueError("Public self-test library does not match installed package")


def resource_evidence(image, resources):
    prefix = oci.SOURCE + "src/validator/.deps/pkhex/PKHeX.Core/Resources/"
    def manifest_name(path):
        folder, name = path[len(prefix):].rsplit("/", 1)
        # Match MSBuild's directory identifiers for this exact pinned source.
        return "PKHeX.Core.Resources." + folder.replace("-", "_").replace("/", ".") + "." + name
    expected = {manifest_name(path):
                {"sha256": entry["sha256"], "size": entry["size"]}
                for path, entry in image.files.items() if path.startswith(prefix) and entry["type"] == "file"}
    assembly = image.files["app/PKHeX.Core.dll"]["sha256"]
    if (len(expected) != EXPECTED_CORE_RESOURCES or resources.get("resources") != expected or resources.get("count") != EXPECTED_CORE_RESOURCES
            or resources.get("assembly_sha256") != assembly):
        raise ValueError("Embedded resource evidence does not match the exported assembly/source")
    return {"count": EXPECTED_CORE_RESOURCES, "assembly_sha256": assembly}


def evidence_bindings(workspace, report, service, image, metadata):
    if metadata["config"].get("Labels", {}).get("org.opencontainers.image.revision") != report["source_commit"]:
        raise ValueError("Source commit does not match OCI revision label")
    database = {name: digest_file(workspace / "cache/db" / name) for name in ("trivy.db", "metadata.json")}
    if database != report["advisory_database"] or json.loads((workspace / "cache/db/metadata.json").read_text()) != report["advisory_metadata"]:
        raise ValueError("Advisory database summary does not match retained bytes")
    if service in ("server", "legacy-tls"):
        verify_server_bases(workspace, report, metadata, service)
    if service == "validator":
        resources = json.loads((workspace / "validator.resources.json").read_text())
        if resource_evidence(image, resources) != report["images"][service]["embedded_resources"]:
            raise ValueError("Embedded resource summary mismatch")


def build_digest_bindings(workspace, service, metadata):
    build = json.loads((workspace / (service + ".build.json")).read_text())
    descriptor = build.get("containerimage.descriptor", {})
    if (build.get("containerimage.digest") != metadata["index_digest"] or descriptor.get("digest") != metadata["index_digest"]
            or descriptor.get("mediaType") != "application/vnd.oci.image.index.v1+json"
            or ("containerimage.config.digest" in build and build["containerimage.config.digest"] != metadata["config_digest"])):
        raise ValueError("Exported image digests differ from BuildKit output metadata")


def package_version(package):
    return ((str(package["Epoch"]) + ":" if package.get("Epoch") else "") + package["Version"]
            + ("-" + package["Release"] if package.get("Release") else ""))


def scanner_coverage(report, sbom, service, context, config_digest, expected_os):
    if report.get("SchemaVersion") != TRIVY_SCHEMA or report.get("ArtifactType") != "container_image":
        raise ValueError("Unsupported or empty scanner result")
    if report.get("Metadata", {}).get("ImageID") != config_digest:
        raise ValueError("Scanner image ID does not bind the audited OCI configuration")
    results = report.get("Results", [])
    os_packages = [p for r in results if r.get("Class") == "os-pkgs" for p in r.get("Packages", [])]
    actual_os = {(p["Name"], package_version(p)) for p in os_packages}
    if not expected_os or actual_os != expected_os:
        raise ValueError("Scanner OS inventory differs from installed dpkg packages: "
                         f"missing={sorted(expected_os - actual_os)}, unexpected={sorted(actual_os - expected_os)}")
    runtime = [p for r in results if r.get("Target", "").lstrip("/") == "app/Validator.deps.json"
               for p in r.get("Packages", [])]
    if service == "validator":
        actual = {(p["Name"], p["Version"]) for p in runtime}
        locked = json.loads((context / "src/validator/packages.lock.json").read_text())["dependencies"]["net10.0"]
        required = {(name, value["resolved"]) for name, value in locked.items()
                    if value["type"] != "Project" and name != "Grpc.Tools"}
        if not required.issubset(actual):
            raise ValueError("Scanner missed locked .NET runtime packages: " + str(sorted(required - actual)))
    components = {(p.get("name"), p.get("version")) for p in sbom.get("components", [])}
    if sbom.get("bomFormat") != "CycloneDX" or not components:
        raise ValueError("Missing CycloneDX component coverage")
    for package in os_packages + runtime:
        if (package["Name"], package_version(package)) not in components:
            raise ValueError("SBOM omitted a scanned OS/runtime package: " + package["Name"])
    licenses = [license for r in results for license in r.get("Licenses", [])]
    if not licenses:
        raise ValueError("License inventory is empty; do not interpret it as clearance")
    vulnerabilities = [v for r in results for v in r.get("Vulnerabilities", [])]
    if {v["VulnerabilityID"] for v in vulnerabilities} != {v["id"] for v in sbom.get("vulnerabilities", [])}:
        raise ValueError("SBOM vulnerability coverage differs from the explicit vulnerability scan")
    return {"os_packages": len(os_packages), "dotnet_runtime_packages": len(runtime),
            "sbom_components": len(components), "license_records": len(licenses),
            "vulnerabilities_by_severity": dict(Counter(v["Severity"] for v in vulnerabilities)),
            "license_limitation": ".NET deps.json has no license detection; exact retained notices/source are verified separately",
            "publication_permitted": False}


class Runner:
    def __init__(self, workspace, platform):
        self.workspace, self.platform = workspace, platform
        self.pins = json.loads(PINS.read_text())
        self.name = "dswt-audit-" + uuid.uuid4().hex
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(("DOCKER_", "BUILDX_", "BUILDKIT_"))}
        endpoint = os.environ.get("DOCKER_HOST") if not os.environ.get("DOCKER_CONTEXT") else None
        if not endpoint:
            context = json.loads(command(["docker", "context", "inspect"], stdout=subprocess.PIPE).stdout)
            endpoint = context[0]["Endpoints"]["docker"]["Host"]
        if not endpoint.startswith("unix:///"):
            raise ValueError("Image audit requires a local Unix Docker socket")
        config = workspace / "docker-config"
        config.mkdir()
        write_json(config / "config.json", {})
        self.docker_config = Path(os.environ.get("DOCKER_CONFIG", Path.home() / ".docker"))
        plugin = self.docker_config / "cli-plugins/docker-buildx"
        if plugin.is_file():
            (config / "cli-plugins").mkdir()
            (config / "cli-plugins/docker-buildx").symlink_to(plugin.resolve())
        self.docker = ["docker", "--config", str(config), "--host", endpoint]
        self.owned_builder = False
        self.cleanup_attempt = 0
        self.test_image = self.name + "-validator-tests"
        self.legacy_test_image = self.name + "-legacy-tls-tests"

    def run(self, args, log, *, capture=False):
        print(log, flush=True)
        with (self.workspace / (log + ".log")).open("x") as output:
            result = command(self.docker + args, env=self.env, stdout=subprocess.PIPE if capture else output, stderr=output)
            return result.stdout if capture else None

    def build(self, service, *, test=False):
        target = service + ("-tests" if test else "")
        args = ["buildx", "build", "--builder", self.name, "--platform", self.platform,
                "--file", str(self.workspace / "contexts" / service / "src" / service / "Dockerfile"),
                # The test image only runs here, and Docker's classic image store can't load provenance.
                "--provenance=" + ("false" if test else "mode=max"), "--sbom=false", "--progress=plain",
                "--label", "org.opencontainers.image.revision=" + git("rev-parse", "HEAD"),
                # GHCR links a published package to the repository this label names.
                "--label", "org.opencontainers.image.source=" + SOURCE_REPOSITORY]
        if test:
            image = self.test_image if service == "validator" else self.legacy_test_image
            args += ["--target", service + "-tests", "--load", "--tag", image]
        else:
            args += ["--tag", self.name + "-" + service + ":local",
                     "--output", f"type=oci,dest={self.workspace / (service + '.oci.tar')},compression=gzip,force-compression=true",
                     "--metadata-file", str(self.workspace / (service + ".build.json"))]
        self.run(args + [str(self.workspace / "contexts" / service)], "build-" + target)

    def prove_context(self, service, expected):
        context = self.workspace / "context-probes" / service
        shutil.copytree(self.workspace / "contexts" / service, context)
        unexpected = {
            "server": ("src/server/src/unexpected_private.cpp", "src/server/tests/unit/unexpected_private.cpp"),
            "validator": ("src/validator/UnexpectedPrivate.cs", "src/validator/tests/UnexpectedPrivate.cs"),
            "legacy-tls": ("src/legacy-tls/unexpected_private.conf", "src/legacy-tls/tests/unexpected_private.py"),
        }
        sentinels = ["game/private.nds", f"src/{service}/.env", f"src/{service}/unlisted.txt", *unexpected[service]]
        for name in sentinels:
            path = context / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(oci.PRIVATE_SENTINEL)
        (context / "Dockerfile").write_text("FROM scratch\nCOPY . /context/\n")
        shutil.copyfile(context / "src" / service / "Dockerfile.dockerignore", context / "Dockerfile.dockerignore")
        exported = self.workspace / (service + ".context.tar")
        self.run(["buildx", "build", "--builder", self.name, "--platform", self.platform, "--provenance=false",
                  "--output", "type=tar,dest=" + str(exported), str(context)], "prove-context-" + service)
        actual = {}
        with tarfile.open(exported, "r:") as archive:
            for entry in archive:
                if entry.isdir():
                    continue
                path = oci.safe_path(entry.name)
                if not entry.isfile() or not path.startswith("context/") or path[8:] in actual:
                    raise ValueError("Unexpected file in real Docker context export")
                data = archive.extractfile(entry).read()
                actual[path[8:]] = {"sha256": oci.sha256(data), "size": len(data)}
        if actual != expected:
            raise ValueError("Real Docker context leaked or omitted files; inspect " + str(exported))
        return {"verified_files": len(actual), "excluded_sentinels": sentinels}

    def scanner(self, arguments, log, *, offline=True, output=None):
        args = ["run", "--rm", "--name", self.name + "-scanner", "--platform", self.platform,
                "--user", f"{os.getuid()}:{os.getgid()}", "--cpus", "2", "--memory", "2g", "--pids-limit", "128",
                "--read-only", "--cap-drop", "ALL", "--security-opt", "no-new-privileges",
                "--network", "none" if offline else "bridge", "--tmpfs", "/tmp:rw,nosuid,nodev,size=768m"]
        if offline:
            args += ["--tmpfs", f"/tmp/trivy:rw,noexec,nosuid,nodev,size=256m,uid={os.getuid()},gid={os.getgid()},mode=0700",
                     "--mount", f"type=bind,src={self.workspace / 'cache/db'},dst=/tmp/trivy/db,readonly",
                     "--mount", f"type=bind,src={self.workspace},dst=/audit,readonly"]
        else:
            args += ["--mount", f"type=bind,src={self.workspace / 'cache'},dst=/tmp/trivy"]
        args += [self.pins["trivy"]["image"], "--cache-dir", "/tmp/trivy", *arguments]
        result = self.run(args, log, capture=output is not None)
        if output:
            (self.workspace / output).write_text(result)

    def execute(self, report):
        public_policy = verified_public_selftests(self.workspace)
        report["public_selftest_policy"] = public_policy
        buildkit_config = self.workspace / "buildkitd.toml"
        buildkit_config.write_text('[worker.oci]\n  max-parallelism = 2\n')
        self.owned_builder = True
        self.run(["buildx", "create", "--name", self.name, "--driver", "docker-container",
                  "--driver-opt", "image=" + self.pins["buildkit"]["image"],
                  "--driver-opt", "memory=4g", "--driver-opt", "cpu-period=100000", "--driver-opt", "cpu-quota=200000",
                  "--buildkitd-config", str(buildkit_config), "--bootstrap"], "create-builder")
        report["context_proofs"] = {service: self.prove_context(service, report["contexts"][service]) for service in SERVICES}
        with server_pull_credentials(self.workspace / "docker-config/config.json", self.docker_config):
            self.build("server")
            self.build("legacy-tls")
            self.build("legacy-tls", test=True)
        self.run(["run", "--rm", "--name", self.name + "-legacy-tests", "--platform", self.platform,
                  "--network", "none", "--read-only", "--cap-drop", "ALL", "--security-opt", "no-new-privileges",
                  "--tmpfs", "/tmp:rw,nosuid,nodev,size=64m", self.legacy_test_image], "test-legacy-tls")
        self.build("validator")
        self.build("validator", test=True)
        self.cleanup()  # Release builder memory before the scanner or resource inspector runs.
        (self.workspace / "cache").mkdir()
        self.scanner(["image", "--download-db-only", "--no-progress", "--db-repository", self.pins["advisory_repository"]],
                     "download-advisories", offline=False)
        report["advisory_database"] = {name: digest_file(self.workspace / "cache/db" / name)
                                       for name in ("trivy.db", "metadata.json")}
        report["advisory_metadata"] = json.loads((self.workspace / "cache/db/metadata.json").read_text())
        for service in SERVICES:
            archive = oci.Archive(self.workspace / (service + ".oci.tar"), public_policy)
            try:
                image, metadata = archive.inspect(self.platform)
                archive.write_layout(self.workspace / (service + ".oci"))
            finally:
                archive.close()
            build_digest_bindings(self.workspace, service, metadata)
            public_selftest_bindings(image, public_policy)
            context = self.workspace / "contexts" / service
            metadata["source"] = audit_sources(image, context, service, self.workspace / "pkhex-source.tar.gz")
            write_json(self.workspace / (service + ".filesystem.json"), image.inventory())
            if service == "validator":
                inspection = self.workspace / "inspection"
                for path, entry in image.files.items():
                    if "data" in entry:
                        target = inspection / path
                        target.parent.mkdir(parents=True, exist_ok=True)
                        target.write_bytes(entry["data"])
                result = self.run(["run", "--rm", "--name", self.name + "-resources", "--platform", self.platform,
                                   "--user", f"{os.getuid()}:{os.getgid()}", "--network", "none", "--read-only",
                                   "--cap-drop", "ALL", "--security-opt", "no-new-privileges", "--cpus", "2", "--memory", "512m",
                                   "--pids-limit", "128", "--tmpfs", "/tmp:rw,noexec,nosuid,nodev,size=64m",
                                   "--mount", f"type=bind,src={inspection},dst=/inspection,readonly",
                                   self.test_image, "--audit-image", "/inspection"], "audit-embedded-resources", capture=True)
                resources = json.loads(result)
                write_json(self.workspace / "validator.resources.json", resources)
                metadata["embedded_resources"] = resource_evidence(image, resources)
            shared = ["image", "--input", "/audit/" + service + ".oci", "--scanners", "vuln,license", "--license-full",
                      "--list-all-pkgs", "--skip-db-update", "--skip-java-db-update", "--offline-scan", "--no-progress"]
            self.scanner(shared + ["--format", "json"], "scan-" + service, output=service + ".trivy.json")
            self.scanner(shared + ["--format", "cyclonedx"], "sbom-" + service, output=service + ".cdx.json")
            metadata["scan"] = scanner_coverage(json.loads((self.workspace / (service + ".trivy.json")).read_text()),
                                                 json.loads((self.workspace / (service + ".cdx.json")).read_text()), service, context,
                                                 metadata["config_digest"], installed_packages(image))
            if report["advisory_database"] != {n: digest_file(self.workspace / "cache/db" / n) for n in report["advisory_database"]}:
                raise ValueError("Advisory database changed between offline scans")
            report["images"][service] = metadata
            evidence_bindings(self.workspace, report, service, image, metadata)

    def cleanup(self):
        if self.owned_builder:
            self.cleanup_attempt += 1
            self.run(["buildx", "rm", "--force", self.name], "remove-owned-builder-" + str(self.cleanup_attempt))
            self.owned_builder = False


def workspace_path(value):
    path = Path(value).absolute()
    if path != path.resolve() or not path.is_relative_to(ROOT / "game") or path == ROOT / "game":
        raise ValueError("Use a new private workspace below ignored game/ without symlinks")
    return path


def verify(workspace):
    report = json.loads((workspace / "report.json").read_text())
    if report.get("status") != "complete" or report.get("publication_permitted") is not False:
        raise ValueError("Audit did not complete; preserve and inspect its failure report")
    for name, expected in report["artifacts"].items():
        path = workspace / oci.safe_path(name)
        if path.is_symlink() or not path.is_file() or path.stat().st_size != expected["size"] or digest_file(path) != expected["sha256"]:
            raise ValueError("Audit artifact changed: " + name)
    public_policy = verified_public_selftests(workspace)
    if public_policy != report["public_selftest_policy"]:
        raise ValueError("Public self-test source/policy summary mismatch")
    for service in SERVICES:
        archive = oci.Archive(workspace / (service + ".oci.tar"), public_policy)
        try:
            image, metadata = archive.inspect(report["platform"])
            archive.verify_layout(workspace / (service + ".oci"))
        finally:
            archive.close()
        recorded = report["images"][service]
        build_digest_bindings(workspace, service, metadata)
        public_selftest_bindings(image, public_policy)
        evidence_bindings(workspace, report, service, image, metadata)
        for key in ("layout_index_digest", "index_digest", "manifest_digest", "config_digest", "layers", "provenance", "config", "public_selftests"):
            if metadata[key] != recorded[key]:
                raise ValueError("OCI report binding mismatch: " + key)
        if image.inventory() != json.loads((workspace / (service + ".filesystem.json")).read_text()):
            raise ValueError("Final filesystem report mismatch")
        context = workspace / "contexts" / service
        if audit_sources(image, context, service, workspace / "pkhex-source.tar.gz") != recorded["source"]:
            raise ValueError("Source evidence mismatch")
        coverage = scanner_coverage(json.loads((workspace / (service + ".trivy.json")).read_text()),
                                    json.loads((workspace / (service + ".cdx.json")).read_text()), service, context,
                                    metadata["config_digest"], installed_packages(image))
        if coverage != recorded["scan"]:
            raise ValueError("Scanner coverage report mismatch")
    print("Verified OCI bytes, all layers, final files, source/notices and digest-bound reports; publication remains blocked.")


def main():
    if sys.version_info < (3, 12):
        raise ValueError("Python 3.12 or newer is required; use a separately installed python3.12 without changing system Python")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("run", "verify"))
    parser.add_argument("--workspace", required=True)
    parser.add_argument("--platform", choices=("linux/amd64",), default="linux/amd64")
    args = parser.parse_args()
    os.umask(0o077)
    workspace = workspace_path(args.workspace)
    if args.command == "verify":
        verify(workspace)
        return
    workspace.parent.mkdir(parents=True, exist_ok=True)
    workspace.mkdir(mode=0o700)
    report = {"version": 1, "status": "failed", "publication_permitted": False, "platform": args.platform,
              "source_commit": git("rev-parse", "HEAD"), "source_dirty": bool(git("status", "--porcelain")),
              "pins": json.loads(PINS.read_text()), "contexts": {}, "images": {}}
    runner = None
    try:
        tracked = set(git("ls-files").splitlines())
        for service in SERVICES:
            report["contexts"][service] = stage_context(ROOT, workspace / "contexts" / service, service, tracked)
        report["pins"]["server_bases"] = server_base_pins(workspace / "contexts/server/src/server/Dockerfile")
        report["pins"]["legacy_tls_bases"] = service_base_pins(
            workspace / "contexts/legacy-tls/src/legacy-tls/Dockerfile", "legacy-tls")
        pin = dict(line.split("=", 1) for line in (ROOT / "src/validator/upstream.env").read_text().splitlines())
        url = "https://codeload.github.com/kwsch/PKHeX/tar.gz/" + pin["PKHEX_REVISION"]
        with urllib.request.urlopen(url, timeout=120) as source, (workspace / "pkhex-source.tar.gz").open("xb") as target:
            shutil.copyfileobj(source, target)
        if digest_file(workspace / "pkhex-source.tar.gz") != pin["PKHEX_ARCHIVE_SHA256"]:
            raise ValueError("PKHeX reference download failed pinned digest check")
        url = json.loads(PUBLIC_SELFTESTS.read_text())["source"]["url"]
        with urllib.request.urlopen(url, timeout=120) as source, (workspace / "gnutls-source.tar.xz").open("xb") as target:
            shutil.copyfileobj(source, target)
        runner = Runner(workspace, args.platform)
        report["owned_builder"] = runner.name
        runner.execute(report)
        report["status"] = "complete"
    except Exception as error:
        report["error"] = str(error)
        raise
    finally:
        try:
            if runner:
                runner.cleanup()
        except Exception as error:
            report["status"], report["cleanup_error"] = "failed", str(error)
            raise
        finally:
            report["artifacts"] = {p.relative_to(workspace).as_posix(): {"size": p.stat().st_size, "sha256": digest_file(p)}
                                   for p in workspace.rglob("*") if p.is_file() and not p.is_symlink()
                                   and not p.is_relative_to(workspace / "docker-config")}
            write_json(workspace / "report.json", report)
    print(json.dumps({name: value["scan"] for name, value in report["images"].items()}, indent=2))
    print("Private audit completed; publication remains blocked. Report: " + str(workspace / "report.json"))


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, subprocess.SubprocessError, tarfile.TarError, KeyError) as error:
        print("Image audit failed: " + str(error), file=sys.stderr)
        sys.exit(1)
