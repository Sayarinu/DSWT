#!/usr/bin/env python3
"""Manage an isolated local Wonder Trade stack without resetting retained state."""

import argparse
import fcntl
import http.client
import importlib.util
import ipaddress
import json
import os
from pathlib import Path
import re
import secrets
import socket
import ssl
import stat
import subprocess
import sys
import time
import uuid


from http import HTTPStatus

FIRST_USER_PORT = 1024
MAX_PORT = 65535


ROOT = Path(__file__).resolve().parents[2]
COMPOSE = Path(__file__).with_name("compose.yaml")
OBSERVABILITY = Path(__file__).with_name("compose.observability.yaml")
PRODUCTION = Path(__file__).with_name("compose.production.yaml")
OBSERVABILITY_CONFIG = Path(__file__).with_name("observability")
LABEL = "studio.nouvellelune.dswt.local-workspace"
SERVER_PLATFORM = "linux/amd64"
SERVICES = ("database", "gateway", "validator", "backend")
OBSERVABILITY_SERVICES = ("prometheus", "alertmanager", "loki", "alloy", "grafana", "capture")
DEFAULT_PORT = 8443
# Owned retained volumes; the tmpfs probe is a bounded filesystem for resource-pressure alert tests.
OBSERVABILITY_VOLUMES = ("prometheus", "alertmanager", "loki", "pressure")


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


wire = load_module("local_stack_wire", ROOT / "src/shared/protocol/wire.py")
connection_profile = load_module("local_stack_connection", ROOT / "scripts/build/configure-connection.py")


def workspace_path(value):
    path = Path(value).absolute()
    if path != path.resolve() or not path.is_relative_to(ROOT / "game") or path == ROOT / "game":
        raise ValueError("Use a workspace below the ignored game directory without symlinks")
    return path


def private_file(path):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or info.st_uid != os.getuid():
        raise ValueError("Workspace files must be owned regular files without links")
    if info.st_mode & 0o077:
        raise ValueError("Private workspace files must have mode 0600")


def save_manifest(workspace, manifest):
    temporary = workspace / ".manifest.new"
    descriptor = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        with os.fdopen(descriptor, "w") as output:
            json.dump(manifest, output, indent=2)
            output.write("\n")
            output.flush()
            os.fsync(output.fileno())
        os.replace(temporary, workspace / "manifest.json")
        directory = os.open(workspace, os.O_RDONLY)
        try:
            os.fsync(directory)
        finally:
            os.close(directory)
    finally:
        temporary.unlink(missing_ok=True)


def valid_port(value):
    return type(value) is int and FIRST_USER_PORT <= value <= MAX_PORT


def listen_ipv4(value):
    message = ("Use 127.0.0.1 or a private RFC 1918 unicast IPv4 listen address; "
               "the local stack uses test keys and must not be exposed publicly")
    if not isinstance(value, str):
        raise ValueError(message)
    try:
        address = ipaddress.IPv4Address(value)
    except ipaddress.AddressValueError as error:
        raise ValueError(message) from error
    if value != "127.0.0.1" and not any(address in ipaddress.IPv4Network(network)
                                        for network in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16")):
        raise ValueError(message)
    return str(address)


def write_console_profile(workspace, listen, output):
    listen = listen_ipv4(listen)
    current = read_manifest(workspace).get("listen", "127.0.0.1")
    if listen != current:
        raise ValueError(f"--listen must match the manifest's current listen address ({current}); run up --listen first")
    profile = json.loads((workspace / "tls/connection.json").read_text())
    profile["ipv4"] = listen
    connection_profile.header(profile)
    with output.open("x") as stream:
        json.dump(profile, stream, indent=2)
        stream.write("\n")
    print("Console connection profile:", output)


def valid_ports(port, observability):
    if observability is not None and (not isinstance(observability, dict) or set(observability) != {"grafana_port", "log_port"}):
        return False
    ports = [port, *(observability or {}).values()]
    return all(valid_port(item) for item in ports) and len(set(ports)) == len(ports)


def initialize(workspace, port=DEFAULT_PORT, observability=None, production=False):
    if not valid_ports(port, observability):
        raise ValueError("Use distinct host ports between 1024 and 65535")
    if production and observability:
        raise ValueError("The production profile does not include the observability services")
    workspace.parent.mkdir(parents=True, exist_ok=True)
    workspace.mkdir(mode=0o700)  # Exclusive: an existing run is never reinitialized.
    (workspace / "control").mkdir(mode=0o700)
    # Docker cannot create a nested socket mount below the read-only control bind.
    (workspace / "control/run").mkdir(mode=0o700)
    peer = load_module("local_stack_tls_peer", ROOT / "tools/local-stack/tls-test-server.py")
    peer.prepare(workspace / "tls", "10.64.0.1", "localhost", port)
    manifest = {
        "version": 1, "project": "dswt-local-" + uuid.uuid4().hex,
        "workspace": str(workspace), "profile": "tls/connection.json",
        "host_endpoint": f"https://localhost:{port}/wt/v1", "volumes_created": False,
        "database_system_id": None, "source_commit": None, "source_dirty": None, "images": {},
    }
    if port != DEFAULT_PORT:
        manifest["https_port"] = port
    if production:
        manifest["production"] = True
    if observability:
        observe = workspace / "observability"
        observe.mkdir(mode=0o700)
        for child in ("alerts", "textfile"):
            (observe / child).mkdir(mode=0o700)
        secret = os.open(observe / "grafana-admin-password", os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
        with os.fdopen(secret, "w") as output:
            output.write(secrets.token_hex(32))
        manifest["observability"] = dict(observability)
    save_manifest(workspace, manifest)


def https_port(manifest):
    return manifest.get("https_port", DEFAULT_PORT)


def read_manifest(workspace):
    info = workspace.lstat()
    if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
        raise ValueError("Use the original owned private workspace directory")
    path = workspace / "manifest.json"
    private_file(path)
    manifest = json.loads(path.read_text())
    if (not isinstance(manifest, dict) or manifest.get("version") != 1 or manifest.get("workspace") != str(workspace)
            or not isinstance(manifest.get("project"), str)
            or not re.fullmatch(r"dswt-local-[0-9a-f]{32}", manifest["project"])
            or type(manifest.get("volumes_created")) is not bool
            or manifest.get("profile") != "tls/connection.json"
            or ("https_port" in manifest and (not valid_port(manifest["https_port"]) or manifest["https_port"] == DEFAULT_PORT))
            or manifest.get("host_endpoint") != f"https://localhost:{https_port(manifest)}/wt/v1"
            or ("observability" in manifest and manifest["observability"] is None)
            or manifest.get("production", True) is not True
            or not valid_ports(https_port(manifest), manifest.get("observability"))
            or (manifest.get("database_system_id") is not None
                and (not isinstance(manifest["database_system_id"], str)
                     or not re.fullmatch(r"[0-9]+", manifest["database_system_id"])))):
        raise ValueError("Unsupported or moved workspace manifest; preserve its state")
    if "listen" in manifest:
        listen_ipv4(manifest["listen"])
    for child in ("tls", "control", "control/run"):
        if (workspace / child).is_symlink() or not (workspace / child).is_dir():
            raise ValueError("Workspace directories must not be replaced or linked")
    for name in ("current", "next", "untrusted"):
        private_file(workspace / "tls" / (name + ".key"))
    if "observability" in manifest:
        for child in ("observability", "observability/alerts", "observability/textfile"):
            if (workspace / child).is_symlink() or not (workspace / child).is_dir():
                raise ValueError("Workspace directories must not be replaced or linked")
        private_file(workspace / "observability/grafana-admin-password")
    return manifest


def command(arguments, *, env=None, capture=False, timeout=None, check=True):
    return subprocess.run(arguments, env=env, text=True, check=check,
                          stdout=subprocess.PIPE if capture else None,
                          stderr=subprocess.PIPE if capture else None, timeout=timeout)


class Stack:
    def __init__(self, workspace, manifest):
        self.workspace, self.manifest = workspace, manifest
        self.env = {key: value for key, value in os.environ.items()
                    if not key.startswith(("COMPOSE_", "DSWT_LOCAL_", "PG"))
                    and key not in ("DSWT_DATABASE_URL", "DATABASE_URL", "DOCKER_DEFAULT_PLATFORM")}
        endpoint = None
        if os.environ.get("DOCKER_HOST") and not os.environ.get("DOCKER_CONTEXT"):
            endpoint = os.environ["DOCKER_HOST"]
        if endpoint is None:
            context = json.loads(command(["docker", "context", "inspect"], env=self.env,
                                         capture=True, timeout=10).stdout)
            endpoint = context[0]["Endpoints"]["docker"]["Host"]
        if not isinstance(endpoint, str) or not endpoint.startswith("unix:///"):
            raise ValueError("Local stack requires a local Unix Docker socket; remote contexts are refused")
        self.env.pop("DOCKER_HOST", None)
        self.env.pop("DOCKER_CONTEXT", None)
        self.docker = ["docker", "--host", endpoint]
        architecture = self.run(["info", "--format", "{{.OSType}}/{{.Architecture}}"], capture=True).stdout.strip()
        platforms = {"linux/aarch64": "linux/arm64", "linux/arm64": "linux/arm64",
                     "linux/x86_64": "linux/amd64", "linux/amd64": "linux/amd64"}
        if architecture not in platforms:
            raise ValueError("Use a local Linux Docker engine on arm64 or amd64")
        self.env.update(DSWT_LOCAL_WORKSPACE=str(workspace), DSWT_LOCAL_PROJECT=manifest["project"],
                        DSWT_LOCAL_UID=str(os.getuid()), DSWT_LOCAL_GID=str(os.getgid()),
                        DSWT_LOCAL_PLATFORM=platforms[architecture], DSWT_LOCAL_HTTPS_PORT=str(https_port(manifest)),
                        DSWT_LOCAL_LISTEN=listen_ipv4(manifest.get("listen", "127.0.0.1")),
                        # Default attestations give every rebuild a new image ID; evidence binds to stable IDs.
                        BUILDX_NO_DEFAULT_ATTESTATIONS="1")
        self.observability = manifest.get("observability")
        if self.observability:
            self.env.update(DSWT_OBS_GRAFANA_PORT=str(self.observability["grafana_port"]),
                            DSWT_OBS_LOG_PORT=str(self.observability["log_port"]))
        self.production = manifest.get("production", False)
        self.services = SERVICES + (OBSERVABILITY_SERVICES if self.observability else ()) + (("matcher",) if self.production else ())
        self.ledger = "/usr/local/bin/dswt-ledger" if self.production else "/build/dswt-ledger"

    def run(self, arguments, **kwargs):
        return command(self.docker + arguments, env=self.env, **kwargs)

    def compose(self, *arguments, **kwargs):
        files = ["--file", str(COMPOSE)] + (["--file", str(OBSERVABILITY)] if self.observability else []) + (
            ["--file", str(PRODUCTION)] if self.production else [])
        return self.run(["compose", "--env-file", os.devnull, "--project-directory", str(COMPOSE.parent),
                         *files, "--project-name", self.manifest["project"], *arguments], **kwargs)

    def volumes(self, create=False):
        listing = self.run(["volume", "ls", "--format", "{{json .}}"], capture=True).stdout
        existing = {json.loads(line)["Name"] for line in listing.splitlines()}
        for suffix in ("data", "socket") + (OBSERVABILITY_VOLUMES if self.observability else ()) + (
                ("archive",) if self.production else ()):
            name = self.manifest["project"] + "-" + suffix
            if name not in existing:
                if not create or self.manifest["volumes_created"]:
                    raise ValueError("Retained local volume is missing; refusing to create a replacement: " + name)
                options = []
                if suffix == "pressure":
                    options = ["--opt", "type=tmpfs", "--opt", "device=tmpfs",
                               "--opt", f"o=size=16m,uid={os.getuid()},gid={os.getgid()},mode=0700"]
                self.run(["volume", "create", "--label", LABEL + "=" + self.manifest["project"], *options, name], capture=True)
            info = json.loads(self.run(["volume", "inspect", name], capture=True).stdout)[0]
            if (info.get("Labels") or {}).get(LABEL) != self.manifest["project"]:
                raise ValueError("Local volume ownership does not match this workspace")
        if not self.manifest["volumes_created"]:
            self.manifest["volumes_created"] = True
            save_manifest(self.workspace, self.manifest)

    def database_identity(self):
        result = self.compose("exec", "-T", "database", "psql", "-XAt", "-U", "dswt_local",
                              "-d", "dswt_e2e", "-c", "SELECT system_identifier FROM pg_control_system()",
                              capture=True, timeout=10)
        identity = result.stdout.strip()
        if not re.fullmatch(r"[0-9]+", identity):
            raise ValueError("Cannot identify the local database")
        prior = self.manifest["database_system_id"]
        if prior is not None and identity != prior:
            raise ValueError("Database identity changed; preserve the workspace and inspect recovery evidence")
        if prior is None:
            self.manifest["database_system_id"] = identity
            save_manifest(self.workspace, self.manifest)

    def superuser_sql(self, query):
        return self.compose("exec", "-T", "database", "psql", "-XAt", "-v", "ON_ERROR_STOP=1", "-U", "dswt_local",
                            "-d", "dswt_e2e", "-c", query, capture=True, timeout=30).stdout.strip()

    def prepare_production_database(self):
        """Serve as an unprivileged owner, and start the archive chain from a base backup."""
        if self.superuser_sql("SELECT count(*) FROM pg_roles WHERE rolname='dswt_service'") == "0":
            self.superuser_sql("CREATE ROLE dswt_service LOGIN NOSUPERUSER NOCREATEDB NOCREATEROLE")
        self.superuser_sql("ALTER DATABASE dswt_e2e OWNER TO dswt_service")
        self.superuser_sql("GRANT EXECUTE ON FUNCTION pg_switch_wal() TO dswt_service")
        archive = ["exec", "-T", "--user", "postgres", "database"]
        if self.compose(*archive, "test", "-e", "/archive/chain.armed", capture=True, timeout=10, check=False).returncode == 0:
            return
        self.compose(*archive, "/usr/local/bin/wal-archive.sh", "init", "/archive",
                     self.superuser_sql("SELECT system_identifier FROM pg_control_system()"),
                     self.superuser_sql("SELECT pg_walfile_name(pg_current_wal_insert_lsn())"), capture=True, timeout=30)
        self.compose(*archive, "pg_basebackup", "-h", "/var/run/postgresql", "-U", "dswt_local", "-D", "/archive/base",
                     "-X", "stream", "-c", "fast", capture=True, timeout=120)
        self.compose(*archive, "/usr/local/bin/wal-archive.sh", "arm", "/archive", capture=True, timeout=30)

    def hold_archive(self, held):
        self.compose("exec", "-T", "--user", "postgres", "database", *(("touch",) if held else ("rm", "-f")), "/archive/.hold",
                     capture=True, timeout=10)

    def ready(self, request_id=b"\x01" * 16):
        if not self.production:
            self.compose("exec", "-T", "backend", "/build/tests/dswt-device-fixture", "--check",
                         capture=True, timeout=10)
        context = ssl.create_default_context(cafile=str(self.workspace / "tls/current.pem"))
        context.minimum_version = context.maximum_version = ssl.TLSVersion.TLSv1_2
        context.set_ciphers("ECDHE-ECDSA-CHACHA20-POLY1305")
        request = wire.Request(wire.Operation.STATUS, request_id, b"\x02" * 16, b"\x03" * 32, 0, bytes(16))
        connection = http.client.HTTPConnection("localhost", https_port(self.manifest), timeout=5)
        try:
            with socket.create_connection((self.env["DSWT_LOCAL_LISTEN"], https_port(self.manifest)), timeout=5) as raw:
                # Connect to the published address while verifying the certificate's localhost identity.
                connection.sock = context.wrap_socket(raw, server_hostname="localhost")
                connection.request("POST", "/wt/v1", wire.encode_request(request),
                                   {"Content-Type": "application/octet-stream", "Connection": "close"})
                response = connection.getresponse()
                packet = response.read(wire.MAX_PACKET + 1)
                if response.status != HTTPStatus.OK or response.getheader("Content-Type") != "application/octet-stream":
                    raise ValueError("HTTPS trading endpoint is not ready")
                reply = wire.decode_response(packet)
                if (reply.request_id != request.request_id or reply.operation != request.operation
                        or reply.result != wire.Result.UNAUTHENTICATED or reply.next_counter or reply.event_highwater):
                    raise ValueError("Unexpected local trading readiness response")
        finally:
            connection.close()

    def up(self, listen="127.0.0.1"):
        self.env["DSWT_LOCAL_LISTEN"] = listen_ipv4(listen)
        self.volumes(create=True)
        self.compose("build", "gateway", "validator")
        applications = [service for service in self.services if service != "database"]
        self.compose("stop", *reversed(applications))
        self.compose("up", "-d", "--wait", "--wait-timeout", "90", "database")
        self.database_identity()
        if self.production:
            self.prepare_production_database()
        self.compose("run", "--rm", "--no-deps", "migrate")
        self.compose("up", "-d", "--force-recreate", *applications)
        deadline = time.monotonic() + 60
        while True:
            try:
                self.ready()
                break
            except (OSError, ValueError, subprocess.SubprocessError):
                if time.monotonic() >= deadline:
                    raise RuntimeError("Local stack did not become ready; state retained for inspection")
                time.sleep(1)
        self.manifest["source_commit"] = command(["git", "-C", str(ROOT), "rev-parse", "HEAD"], capture=True).stdout.strip()
        self.manifest["source_dirty"] = bool(command(["git", "-C", str(ROOT), "status", "--porcelain"], capture=True).stdout.strip())
        self.manifest["images"] = {}
        for service in self.services:
            container = self.compose("ps", "-q", service, capture=True).stdout.strip()
            self.manifest["images"][service] = self.run(["inspect", "--format", "{{.Image}}", container], capture=True).stdout.strip()
        if listen == "127.0.0.1":
            self.manifest.pop("listen", None)
        else:
            self.manifest["listen"] = listen
        save_manifest(self.workspace, self.manifest)
        print("Local stack ready:", self.manifest["host_endpoint"] + "; ROM profile:", self.workspace / self.manifest["profile"])
        if self.env["DSWT_LOCAL_LISTEN"] != "127.0.0.1":
            print(f"Console HTTPS listener: {self.env['DSWT_LOCAL_LISTEN']}:{https_port(self.manifest)} (TLS hostname: localhost)")
        if self.observability:
            print(f"Private Grafana: http://127.0.0.1:{self.observability['grafana_port']}/ (admin password in "
                  f"{self.workspace / 'observability/grafana-admin-password'})")

    def verify(self):
        self.volumes()
        self.database_identity()
        self.ready()
        self.compose("exec", "-T", "backend", self.ledger, "verify")
        print("Verified local services and ledger; no off-site durability claim")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--workspace", type=Path, default=ROOT / "game/local-e2e")
    parser.add_argument("action", choices=("init", "up", "down", "status", "verify", "console-profile"))
    parser.add_argument("--port", type=int, default=DEFAULT_PORT, help="init: host HTTPS port")
    parser.add_argument("--listen", help="up: bind HTTPS to this IPv4 (default: 127.0.0.1); console-profile: console-reachable IPv4")
    parser.add_argument("--output", type=Path, help="console-profile: write a new public connection JSON file")
    parser.add_argument("--observability", nargs=2, type=int, metavar=("GRAFANA_PORT", "LOG_PORT"),
                        help="init: enable the private local observability profile on these loopback ports")
    parser.add_argument("--production", action="store_true",
                        help="init: run the final image and production entrypoints with WAL archiving")
    args = parser.parse_args()
    if args.listen is not None and args.action not in ("up", "console-profile"):
        parser.error("--listen is only supported for up and console-profile")
    if args.output is not None and args.action != "console-profile":
        parser.error("--output is only supported for console-profile")
    if args.action == "console-profile" and (args.listen is None or args.output is None):
        parser.error("console-profile requires --listen and --output")
    try:
        if args.listen is not None:
            listen_ipv4(args.listen)
        workspace = workspace_path(args.workspace)
        if args.action == "init":
            initialize(workspace, args.port, args.observability and
                       {"grafana_port": args.observability[0], "log_port": args.observability[1]}, args.production)
            print("Initialized private local workspace:", workspace)
            return 0
        read_manifest(workspace)
        descriptor = os.open(workspace / ".lock", os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW, 0o600)
        try:
            private_file(workspace / ".lock")
            fcntl.flock(descriptor, fcntl.LOCK_EX | fcntl.LOCK_NB)
            if args.action == "console-profile":
                write_console_profile(workspace, args.listen, args.output)
                return 0
            stack = Stack(workspace, read_manifest(workspace))
            if args.action == "up":
                stack.up(args.listen or "127.0.0.1")
            elif args.action == "down":
                stack.compose("down")
                print("Stopped local stack; database, keys and workspace retained")
            elif args.action == "status":
                stack.compose("ps", "--all")
                stack.volumes()
                stack.database_identity()
                stack.ready()
                print("Local stack ready")
            else:
                stack.verify()
        finally:
            os.close(descriptor)
        return 0
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, subprocess.SubprocessError) as error:
        print("Local stack failed:", error, file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
