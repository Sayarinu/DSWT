#!/usr/bin/env python3
"""Build DSWT images here, ship them to the VPS and run them with Docker Compose."""

import argparse
import base64
import hashlib
import http.client
import importlib.util
import ipaddress
import json
import os
from pathlib import Path
import re
import shlex
import ssl
import subprocess
import sys
import tempfile
import time
import urllib.request
import uuid

from http import HTTPStatus

ROOT = Path(__file__).resolve().parent.parent
LOCAL = Path(subprocess.check_output(["git", "-C", str(ROOT), "rev-parse", "--path-format=absolute", "--git-common-dir"],
                                     text=True).strip()).parent / "game/dswt-production"  # Survives worktree removal.
REGISTRY = "ghcr.io/sayarinu"
IMAGES = {"dswt-server": ("src/server/Dockerfile", "--platform", "linux/amd64", "--target", "production"),
          "dswt-validator": ("src/validator/Dockerfile",),
          "dswt-legacy-tls": ("src/legacy-tls/Dockerfile", "--platform", "linux/amd64", "--target", "production")}
REMOTE = "/opt/dswt"
REMOTE_USER = "dswt"
ADMIN = "dswt_admin"
VOLUMES = ("data", "socket", "archive", "prometheus", "alertmanager", "metrics")
RESTORE_TABLES = ("save_identities", "payloads", "offers", "ownership", "matches", "receipts", "trade_events", "audit_journal")
# Checks the archive's size every 10 minutes; rotate-archive.sh holds the threshold.
ROTATION = f"*/10 * * * * {REMOTE}/rotate-archive.sh 2>&1 | logger -t dswt-archive"
APPLICATIONS = ("netns", "validator", "gateway", "gts", "backend", "matcher", "wfc", "dns", "legacy-tls", "match",
                "prometheus", "alertmanager", "node-exporter", "grafana")


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    sys.modules[name] = module
    spec.loader.exec_module(module)
    return module


def pin(key):
    public = subprocess.check_output(["openssl", "pkey", "-in", str(key), "-pubout", "-outform", "DER"])
    return hashlib.sha256(public).hexdigest()


def certificate_pin(certificate):
    """The pin of the key a PEM certificate carries, as the ROM checks it."""
    public = subprocess.run(["openssl", "x509", "-noout", "-pubkey"], input=certificate.encode(), capture_output=True,
                            check=True).stdout
    der = subprocess.run(["openssl", "pkey", "-pubin", "-outform", "DER"], input=public, capture_output=True,
                         check=True).stdout
    return hashlib.sha256(der).hexdigest()


def create_keys(hostname, ipv4):
    """Create both pinned keys once. The ROM builds them in, so they are never replaced."""
    connection = load_module("connection", ROOT / "scripts/build/configure-connection.py")
    LOCAL.mkdir(mode=0o700, parents=True, exist_ok=True)
    directory = LOCAL / "tls"
    if directory.exists():
        raise ValueError(f"{directory} already exists; replacing it would strand every patched ROM")
    with tempfile.TemporaryDirectory(prefix=".tls-", dir=LOCAL) as temporary:
        stage = Path(temporary)
        for name in ("current", "next"):
            subprocess.run([
                "openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                "-pkeyopt", "ec_param_enc:named_curve", "-nodes",
                "-keyout", str(stage / f"{name}.key"), "-out", str(stage / f"{name}.pem"), "-days", "3650",
                "-subj", f"/CN={hostname}", "-addext", f"subjectAltName=DNS:{hostname}",
                "-addext", "basicConstraints=critical,CA:TRUE",
            ], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            (stage / f"{name}.key").chmod(0o600)
        profile = {"hostname": hostname, "ipv4": ipv4, "port": 443,
                   "current_spki_sha256": pin(stage / "current.key"), "next_spki_sha256": pin(stage / "next.key")}
        connection.header(profile)
        (stage / "connection.json").write_text(json.dumps(profile, indent=2) + "\n")
        stage.rename(directory)
    print(f"Created production keys and ROM profile in {directory}")
    print("Save tls/next.key somewhere safe outside this machine. It never goes on the server.")


def issue_retail_certificate(server_key, wii_key, wii_certificate, directory):
    """Sign the two retail HTTPS names with a Wii client certificate, in a private staging directory."""
    directory = Path(directory)
    normalized_key, normalized_certificate = directory / "wii-nwc.key", directory / "wii-nwc.crt"
    request, extensions = directory / "retail.csr", directory / "retail.ext"
    leaf = directory / "retail-leaf.pem"
    subprocess.run(["openssl", "pkey", "-in", str(wii_key), "-out", str(normalized_key)], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.run(["openssl", "x509", "-in", str(wii_certificate), "-out", str(normalized_certificate)], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    # The NTR SDK checks the common name before SANs, so the documented
    # nds-constraint profile uses a wildcard that matches every retail hostname.
    subprocess.run(["openssl", "req", "-new", "-key", str(server_key), "-out", str(request),
                    "-subj", "/CN=*.*.*"], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    extensions.write_text("basicConstraints=critical,CA:FALSE\n"
                          "keyUsage=critical,digitalSignature,keyEncipherment\n"
                          "subjectAltName=DNS:nas.nintendowifi.net,DNS:pkvldtprod.nintendo.co.jp\n")
    subprocess.run(["openssl", "x509", "-req", "-in", str(request), "-CA", str(normalized_certificate),
                    "-CAkey", str(normalized_key), "-CAcreateserial", "-out", str(leaf), "-days", "3650", "-sha1",
                    "-extfile", str(extensions)], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    chain = directory / "retail-chain.pem"
    chain.write_text(leaf.read_text() + normalized_certificate.read_text())
    for path in (normalized_key, normalized_certificate, chain):
        path.chmod(0o600)
    return normalized_key, normalized_certificate, chain


def local_secret(name):
    """A value from the checkout's ignored .env. Pass it on by stdin only: arguments appear in process lists."""
    env = LOCAL.parents[1] / ".env"
    for line in env.read_text().splitlines() if env.exists() else ():
        key, _, value = line.partition("=")
        if key.strip() == name and value.strip():
            return value.strip()
    return None


def r2_credentials(account, token):
    """R2's S3 access key ID and secret, which Cloudflare derives from an API token."""
    request = urllib.request.Request(f"https://api.cloudflare.com/client/v4/accounts/{account}/tokens/verify",
                                     headers={"Authorization": f"Bearer {token}", "User-Agent": "dswt-deploy"})
    with urllib.request.urlopen(request, timeout=20) as response:
        return json.load(response)["result"]["id"], hashlib.sha256(token.encode()).hexdigest()


def terraform(arguments):
    """Run Terraform in deploy/terraform with credentials from the ignored .env, never on a command line."""
    def required(name):
        value = local_secret(name)
        if not value:
            raise ValueError(f"Set {name} in the ignored .env")
        return value

    account = required("R2_ACCOUNT_ID")
    token = required("DSWT_TERRAFORM_KEY")
    environment = dict(os.environ, HCLOUD_TOKEN=required("HETZNER_API_TOKEN"),
                       TF_VAR_server_type=required("DSWT_SERVER_TYPE"),
                       TF_VAR_location=required("DSWT_SERVER_LOCATION"),
                       TF_VAR_image=required("DSWT_SERVER_IMAGE"),
                       AWS_ENDPOINT_URL_S3=f"https://{account}.r2.cloudflarestorage.com")
    environment["AWS_ACCESS_KEY_ID"], environment["AWS_SECRET_ACCESS_KEY"] = r2_credentials(account, token)
    return subprocess.run(["terraform", f"-chdir={ROOT}/deploy/terraform", *arguments], env=environment, check=False).returncode


def rclone_config(password):
    """rclone settings for the encrypted R2 remote."""
    account, token = local_secret("R2_ACCOUNT_ID"), local_secret("DSWT_BACKUPS_KEY")
    if not (account and token and password):
        raise ValueError("Set R2_ACCOUNT_ID, DSWT_BACKUPS_KEY and DSWT_BACKUP_PASSWORD in the ignored .env")
    key_id, secret = r2_credentials(account, token)
    return (f"[r2]\ntype = s3\nprovider = Cloudflare\naccess_key_id = {key_id}\n"
            f"secret_access_key = {secret}\n"
            f"endpoint = https://{account}.r2.cloudflarestorage.com\nno_check_bucket = true\n\n"
            f"[backup]\ntype = crypt\nremote = r2:dswt-backups/dswt\npassword = {password}\n")


def compose_image(service):
    match = re.search(rf"^  {service}:\n(?:.*\n)*?    image: (\S+)", (ROOT / "deploy/compose.yaml").read_text(), re.M)
    return match.group(1)


def restore_check():
    """Rebuild the ledger from R2 alone, in throwaway volumes, and report what it holds."""
    password = local_secret("DSWT_BACKUP_PASSWORD")
    uploader, postgres = compose_image("backup-uploader"), compose_image("database")
    def docker(*arguments, **options):
        return subprocess.run(["docker", *arguments], text=True, check=True, stdout=subprocess.PIPE, **options).stdout.strip()
    obscured = docker("run", "--rm", "-i", "--network", "none", uploader, "obscure", "-", input=password)
    name = "dswt-restore-" + uuid.uuid4().hex
    with tempfile.TemporaryDirectory(prefix="dswt-restore-") as directory:
        config = Path(directory) / "rclone.conf"
        config.write_text(rclone_config(obscured))
        config.chmod(0o644)
        os.chmod(directory, 0o755)
        try:
            docker("volume", "create", name)
            docker("run", "--rm", "-v", f"{name}:/r", "--entrypoint", "chown", postgres, "999:999", "/r")
            copy = ["run", "--rm", "--user", "999:999", "-e", "HOME=/tmp", "-v", f"{name}:/r", "-v", f"{config}:/c:ro", uploader,
                    "--config", "/c"]
            base = max(docker(*copy, "lsf", "--files-only", "backup:bases").split())
            docker(*copy, "copyto", f"backup:bases/{base}", "/r/base.tar.gz")
            docker(*copy, "copy", "backup:wal", "/r/wal")
            docker("run", "-d", "--name", name, "--network", "none", "--user", "999:999", "-v", f"{name}:/r", "--entrypoint", "sh", postgres, "-c",
                   # WAL uploaded since LUNE-753 is gzip-compressed; older files are plain.
                   "for f in /r/wal/*.gz; do [ ! -e \"$f\" ] || gunzip -f \"$f\" || exit 1; done && "
                   "install -d -m 0700 /r/data && tar -xzf /r/base.tar.gz -C /r/data && touch /r/data/recovery.signal && "
                   "exec postgres -D /r/data -c listen_addresses= -c archive_mode=off -c restore_command='cp /r/wal/%f %p'")
            sql = lambda query: docker("exec", name, "psql", "-XAt", "-U", ADMIN, "-d", "dswt", "-c", query)
            deadline = time.monotonic() + 120
            while True:
                try:
                    if sql("SELECT pg_is_in_recovery()") == "f":
                        break
                except subprocess.CalledProcessError:
                    pass
                if time.monotonic() >= deadline:
                    raise RuntimeError("The restored database did not finish recovering")
                time.sleep(2)
            restored = {table: sql(f"SELECT count(*) FROM dswt.{table}") for table in RESTORE_TABLES}
            restored["replay"] = sql("SELECT dswt.verify_replay()")
            return base, restored
        finally:
            subprocess.run(["docker", "rm", "-f", "-v", name], check=False, capture_output=True)
            subprocess.run(["docker", "volume", "rm", "-f", name], check=False, capture_output=True)


class Target:
    def __init__(self, ssh_key, known_hosts=None, ssh_host=None):
        self.profile = json.loads((LOCAL / "tls/connection.json").read_text())
        if ssh_host and not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9.-]*", ssh_host):
            raise ValueError("The SSH host must be a hostname or IPv4 address")
        self.address = f"{REMOTE_USER}@{ssh_host or self.profile['ipv4']}"
        self.ssh = ["ssh", "-i", str(ssh_key), "-o", "IdentitiesOnly=yes", "-o", "BatchMode=yes"]
        if ssh_host:
            # Another route to the same server, such as its tailnet address: check the host key recorded for the ROM's.
            self.ssh += ["-o", f"HostKeyAlias={self.profile['ipv4']}"]
        if known_hosts:
            # Trust only the keys in this file, never one seen for the first time.
            self.ssh += ["-o", "StrictHostKeyChecking=yes", "-o", f"UserKnownHostsFile={known_hosts}",
                         "-o", "GlobalKnownHostsFile=/dev/null"]
        self.certificate = None

    def run(self, script, capture=False, check=True):
        result = subprocess.run([*self.ssh, self.address, script], text=True, check=False,
                                stdout=subprocess.PIPE if capture else None)
        if check and result.returncode:
            raise RuntimeError(f"Server command failed ({result.returncode}): {script}")
        return result

    def compose(self, *arguments, capture=False, check=True):
        command = " ".join(shlex.quote(argument) for argument in arguments)
        return self.run(f"cd {REMOTE} && docker compose -p dswt {command}", capture, check)

    def sql(self, query):
        return self.compose("exec", "-T", "database", "psql", "-XAt", "-v", "ON_ERROR_STOP=1", "-U", ADMIN,
                            "-d", "dswt", "-c", query, capture=True).stdout.strip()

    def load(self, tags):
        save = subprocess.Popen(["docker", "save", *tags], stdout=subprocess.PIPE)
        compress = subprocess.Popen(["gzip", "-1"], stdin=save.stdout, stdout=subprocess.PIPE)
        save.stdout.close()
        load = subprocess.run([*self.ssh, self.address, "gunzip | docker load"], stdin=compress.stdout, check=False)
        compress.stdout.close()
        if save.wait() or compress.wait() or load.returncode:
            raise RuntimeError("Could not transfer the images")

    def install_secret(self, filename, value):
        """Replace a secret readable only by this user and its group, which a service can join."""
        path = f"{REMOTE}/secrets/{filename}"
        subprocess.run([*self.ssh, self.address, f"umask 027; cat > {path}.new && mv {path}.new {path}"],
                       input=value, text=True, check=True)

    def install_retail_credentials(self, server_key, wii_key, wii_certificate):
        """Provision retail TLS explicitly; routine CI deploys never receive the Wii signing key."""
        LOCAL.mkdir(mode=0o700, parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=".retail-", dir=LOCAL) as temporary:
            normalized_key, normalized_certificate, chain = issue_retail_certificate(
                server_key, wii_key, wii_certificate, temporary)
            for name, path in (("wii-nwc.key", normalized_key), ("wii-nwc.crt", normalized_certificate),
                               ("retail-chain.pem", chain), ("retail-key.pem", Path(server_key))):
                self.install_secret(name, path.read_text())
        self.verify_retail_credentials()

    def verify_retail_credentials(self):
        # Parse every credential and compare public keys without printing key material.
        self.run(f"""set -eu
cd {REMOTE}/secrets
for file in wii-nwc.key wii-nwc.crt retail-chain.pem retail-key.pem; do
    test -s "$file"
    case "$(stat -c %a "$file")" in 600|640) ;; *) echo "unsafe credential mode: $file"; exit 1;; esac
done
openssl pkey -in wii-nwc.key -noout
openssl pkey -in retail-key.pem -noout
openssl x509 -in wii-nwc.crt -noout
openssl x509 -in retail-chain.pem -noout
wii_public=$(openssl x509 -in wii-nwc.crt -noout -pubkey | openssl pkey -pubin -outform DER | sha256sum)
wii_private=$(openssl pkey -in wii-nwc.key -pubout -outform DER | sha256sum)
test "$wii_public" = "$wii_private"
leaf_public=$(openssl x509 -in retail-chain.pem -noout -pubkey | openssl pkey -pubin -outform DER | sha256sum)
leaf_private=$(openssl pkey -in retail-key.pem -pubout -outform DER | sha256sum)
test "$leaf_public" = "$leaf_private"
test "$(grep -c -- '-----BEGIN CERTIFICATE-----' retail-chain.pem)" -eq 2
awk '/-----BEGIN CERTIFICATE-----/{{count++}} count==2' retail-chain.pem | cmp - wii-nwc.crt
openssl x509 -in retail-chain.pem -noout -checkhost nas.nintendowifi.net
openssl x509 -in retail-chain.pem -noout -checkhost pkvldtprod.nintendo.co.jp
openssl x509 -in retail-chain.pem -noout -subject -nameopt RFC2253 | grep -Fq 'CN=*.*.*'""")

    def verify_retail_address(self):
        retail = local_secret("DSWT_RETAIL_IPV4")
        try:
            retail = str(ipaddress.IPv4Address(retail or ""))
        except ipaddress.AddressValueError as error:
            raise ValueError("Set DSWT_RETAIL_IPV4 to the floating IPv4 in the ignored .env") from error
        result = self.run(f"ip -4 -o addr show | awk '{{print $4}}' | grep -Fxq {shlex.quote(retail + '/32')}",
                          check=False)
        if result.returncode:
            raise RuntimeError(f"DSWT_RETAIL_IPV4 {retail} is not configured as a /32 on this host; apply netplan first")

    def write_environment(self, version):
        retail = local_secret("DSWT_RETAIL_IPV4")
        try:
            game = str(ipaddress.IPv4Address(self.profile["ipv4"]))
            retail = str(ipaddress.IPv4Address(retail or ""))
        except ipaddress.AddressValueError as error:
            raise ValueError("Set DSWT_RETAIL_IPV4 to the floating IPv4 in the ignored .env") from error
        if retail == game:
            raise ValueError("DSWT_RETAIL_IPV4 must differ from the primary IPv4 built into patched ROMs")
        # Install the completed key atomically; concurrent deploys use the winning file.
        self.run(f"""set -eu
cd {REMOTE}
umask 077
key=secrets/gts-challenge-key
tmp=$(mktemp ./secrets/gts-key.XXXXXXXX)
envtmp=$(mktemp ./.env.XXXXXXXX)
trap 'rm -f "$tmp" "$envtmp"' EXIT
if ! test -e "$key"; then
    openssl rand -hex 32 > "$tmp"
    ln "$tmp" "$key" || test -f "$key"
fi
test "$(wc -c < "$key")" -eq 65
grep -Eqx '[0-9a-f]{{64}}' "$key"
printf 'DSWT_VERSION=%s\\nDSWT_UID=%s\\nDSWT_GID=%s\\nWT_GTS_CHALLENGE_KEY=' {shlex.quote(version)} "$(id -u)" "$(id -g)" > "$envtmp"
cat "$key" >> "$envtmp"
printf 'DSWT_GAME_IPV4=%s\nDSWT_RETAIL_IPV4=%s\n' {shlex.quote(game)} {shlex.quote(retail)} >> "$envtmp"
mv "$envtmp" .env""")

    def sync(self, version):
        transport = " ".join(shlex.quote(part) for part in self.ssh)
        self.run(f"install -d -m 0700 {REMOTE}/tls {REMOTE}/secrets && install -d -m 0755 {REMOTE}/observability")
        rsync = ["rsync", "-rt", "--delete", "--chmod=D755,F644", "-e", transport]
        subprocess.run([*rsync, f"{ROOT}/deploy/observability/", f"{self.address}:{REMOTE}/observability/"], check=True)
        self.run(f"install -d -m 0755 {REMOTE}/postgres")
        subprocess.run([*rsync, f"{ROOT}/deploy/postgres/", f"{self.address}:{REMOTE}/postgres/"], check=True)
        subprocess.run(["rsync", "-t", "--chmod=F644", "-e", transport, f"{ROOT}/deploy/compose.yaml",
                        f"{self.address}:{REMOTE}/compose.yaml"], check=True)
        subprocess.run(["rsync", "-t", "--chmod=F755", "-e", transport, f"{ROOT}/src/server/wal-archive.sh",
                        f"{ROOT}/deploy/backup-uploader.sh", f"{ROOT}/deploy/rotate-archive.sh", f"{self.address}:{REMOTE}/"],
                       check=True)
        # Prune the local WAL archive between releases, not only when one deploys.
        self.run(f"(crontab -l 2>/dev/null | grep -v rotate-archive.sh; echo {shlex.quote(ROTATION)}) | crontab -")
        # Only the current key goes to the server, and an installed key is never overwritten.
        # Without a local copy, as in CI, the server must already hold it.
        tls = [LOCAL / "tls/current.key", LOCAL / "tls/current.pem"]
        if any(path.exists() for path in tls):
            if not all(path.exists() for path in tls):
                raise ValueError("tls/current.key and tls/current.pem go to the server together")
            subprocess.run(["rsync", "-t", "--ignore-existing", "--chmod=F600", "-e", transport,
                            *(str(path) for path in tls), f"{self.address}:{REMOTE}/tls/"], check=True)
        self.served_certificate()
        self.verify_retail_credentials()
        self.verify_retail_address()
        self.run(f"test -e {REMOTE}/secrets/grafana-admin-password || "
                 f"(umask 077; openssl rand -hex 32 > {REMOTE}/secrets/grafana-admin-password)")
        webhook = local_secret("DISCORD_WEBHOOK_URL")
        if webhook:
            self.install_secret("discord-webhook", webhook)
        elif self.run(f"test -s {REMOTE}/secrets/discord-webhook", check=False).returncode:
            raise ValueError("Set DISCORD_WEBHOOK_URL in the ignored .env: alerts have nowhere to go")
        user = local_secret("DISCORD_ALERT_USER_ID")
        if not (user and user.isdecimal()):
            raise ValueError("Set DISCORD_ALERT_USER_ID in the ignored .env to the Discord user alerts should ping")
        self.install_secret("alert-mention.tmpl",
                            f'{{{{ define "dswt.mention" }}}}{{{{ if eq .Status "firing" }}}}<@{user}>{{{{ end }}}}{{{{ end }}}}\n')
        password = local_secret("DSWT_BACKUP_PASSWORD")
        if not password:
            raise ValueError("Set DSWT_BACKUP_PASSWORD in the ignored .env, and keep a copy outside this machine")
        self.write_environment(version)
        for volume in VOLUMES:
            self.run(f"docker volume create dswt-{volume} >/dev/null")
        self.run(f"touch {REMOTE}/secrets/rclone.conf && chmod 0640 {REMOTE}/secrets/rclone.conf")
        # rclone keeps this password in its own encoding, which only rclone produces.
        obscured = subprocess.run([*self.ssh, self.address, f"cd {REMOTE} && docker compose -p dswt run -T --rm --no-deps "
                                   "--entrypoint rclone backup-uploader obscure -"],
                                  input=password, text=True, check=True, stdout=subprocess.PIPE).stdout.strip()
        self.install_secret("rclone.conf", rclone_config(obscured))

    def served_certificate(self):
        """The server's certificate, refused unless it carries the key the ROM pins."""
        served = self.run(f"cat {REMOTE}/tls/current.pem", capture=True, check=False)
        if served.returncode or "BEGIN CERTIFICATE" not in served.stdout:
            raise RuntimeError("The server has no TLS certificate. Deploy once from the machine holding tls/current.key")
        if certificate_pin(served.stdout) != self.profile["current_spki_sha256"]:
            raise RuntimeError("The server's certificate does not match the ROM profile")
        return served.stdout

    def pinned_certificate(self):
        """The certificate the public endpoint must present: the local copy, or else the verified served one."""
        if self.certificate is None:
            local = LOCAL / "tls/current.pem"
            self.certificate = local.read_text() if local.exists() else self.served_certificate()
        return self.certificate

    def prepare_database(self):
        """Serve as an unprivileged owner, and start the archive chain from a base backup."""
        if self.sql("SELECT count(*) FROM pg_roles WHERE rolname='dswt_service'") == "0":
            self.sql("CREATE ROLE dswt_service LOGIN NOSUPERUSER NOCREATEDB NOCREATEROLE")
        self.sql("ALTER DATABASE dswt OWNER TO dswt_service")
        self.sql("GRANT EXECUTE ON FUNCTION pg_switch_wal() TO dswt_service")
        archive = ("exec", "-T", "--user", "postgres", "database")
        if self.compose(*archive, "test", "-e", "/archive/chain.armed", check=False).returncode == 0:
            return
        self.compose(*archive, "/usr/local/bin/wal-archive.sh", "init", "/archive",
                     self.sql("SELECT system_identifier FROM pg_control_system()"),
                     self.sql("SELECT pg_walfile_name(pg_current_wal_insert_lsn())"))
        self.compose(*archive, "pg_basebackup", "-h", "/var/run/postgresql", "-U", ADMIN, "-D", "/archive/base",
                     "-X", "stream", "-c", "fast")
        self.compose(*archive, "/usr/local/bin/wal-archive.sh", "arm", "/archive")

    def backup(self):
        """Copy the database off the server before a migration can change it."""
        directory = LOCAL / "backups"
        directory.mkdir(mode=0o700, exist_ok=True)
        final = directory / f"dswt-{time.strftime('%Y%m%dT%H%M%SZ', time.gmtime())}.dump"
        partial = final.with_suffix(".partial")
        with partial.open("wb") as output:
            dump = subprocess.run([*self.ssh, self.address, f"cd {REMOTE} && docker compose -p dswt exec -T database "
                                   f"pg_dump -Fc -U {ADMIN} dswt"], stdout=output, check=False)
        with partial.open("rb") as written:
            if dump.returncode or written.read(5) != b"PGDMP":
                raise RuntimeError(f"The database backup failed, so nothing was migrated: {partial}")
        partial.rename(final)
        print(f"Saved database backup {final}")

    def tidy(self):
        """Run after a verified release: only then is the old archive chain safe to replace."""
        # The same script and lock as the scheduled pruning, so the two never rotate at once.
        self.run(f"{REMOTE}/rotate-archive.sh now")
        self.run("docker image prune --all --force >/dev/null")
        self.run("df -h / | tail -1")

    def start(self):
        self.compose("stop", *reversed(APPLICATIONS))
        # Recreated so the database mounts the wal-archive.sh and access rules just synced; a bind mount keeps the replaced file.
        self.compose("up", "-d", "--force-recreate", "--wait", "--wait-timeout", "120", "database")
        self.prepare_database()
        self.backup()
        self.compose("run", "--rm", "--no-deps", "migrate")
        self.compose("up", "-d", "--force-recreate", "--remove-orphans", *APPLICATIONS, "backup-uploader")
        # Trades now wait for R2. Before this, only local archiving was required.
        self.compose("exec", "-T", "--user", "postgres", "database", "touch", "/archive/offsite.required")

    def ready(self):
        """Ask the public endpoint for status over the only TLS suite the ROM offers."""
        wire = load_module("deploy_wire", ROOT / "src/shared/protocol/wire.py")
        context = ssl.create_default_context(cadata=self.pinned_certificate())
        context.minimum_version = context.maximum_version = ssl.TLSVersion.TLSv1_2
        context.set_ciphers("ECDHE-ECDSA-CHACHA20-POLY1305")
        request = wire.Request(wire.Operation.STATUS, os.urandom(16), b"\x02" * 16, b"\x03" * 32, 0, bytes(16))
        connection = http.client.HTTPSConnection(self.profile["hostname"], self.profile["port"], context=context, timeout=5)
        try:
            connection.request("POST", "/wt/v1", wire.encode_request(request),
                               {"Content-Type": "application/octet-stream", "Connection": "close"})
            response = connection.getresponse()
            reply = wire.decode_response(response.read(wire.MAX_PACKET + 1))
            if response.status != HTTPStatus.OK or reply.request_id != request.request_id or reply.result != wire.Result.UNAUTHENTICATED:
                raise ValueError("Unexpected reply from the trading endpoint")
        finally:
            connection.close()

    def wait_ready(self):
        deadline = time.monotonic() + 90
        while True:
            try:
                self.ready()
                return
            except (OSError, ValueError, http.client.HTTPException) as error:
                if time.monotonic() >= deadline:
                    raise RuntimeError(f"The public endpoint did not become ready: {error}") from error
                time.sleep(2)

    def verify(self):
        self.verify_retail_credentials()
        self.verify_retail_address()
        self.wait_ready()
        self.compose("exec", "-T", "backend", "/usr/local/bin/dswt-ledger", "verify")
        self.compose("ps", "--format", "table {{.Service}}\t{{.Status}}")
        print("Public endpoint and ledger verified")


def build_images(version):
    for image, (dockerfile, *target) in IMAGES.items():
        subprocess.run(["docker", "build", "-f", dockerfile, *target, "-t", f"{image}:{version}", "."], cwd=ROOT, check=True)


def published_digests():
    """The digests the publish job audited and pushed, if this deploy was given them."""
    digests = {image: os.environ.get(f"DSWT_{image.removeprefix('dswt-').upper().replace('-', '_')}_DIGEST", "").strip()
               for image in IMAGES}
    if not any(digests.values()):
        # A tag can be moved after the audit, so CI must name the exact images it publishes.
        if os.environ.get("GITHUB_ACTIONS") == "true":
            raise ValueError("CI deploys need the digests the publish job pushed")
        return None
    for image, digest in digests.items():
        if not re.fullmatch(r"sha256:[0-9a-f]{64}", digest):
            raise ValueError(f"No valid published digest for {image}")
    return digests


def pull_images(version):
    """Fetch the audited images. The login lasts for this call, and the server never holds one."""
    digests = published_digests()
    # CI passes its own read-only token; here, gh's login is used.
    token = os.environ.get("DSWT_REGISTRY_TOKEN") or subprocess.check_output(["gh", "auth", "token"], text=True).strip()
    host = subprocess.check_output(["docker", "context", "inspect", "--format", "{{.Endpoints.docker.Host}}"], text=True).strip()
    environment = {key: value for key, value in os.environ.items()
                   if not key.startswith("DOCKER_") and key != "DSWT_REGISTRY_TOKEN"}
    with tempfile.TemporaryDirectory(prefix="dswt-registry-") as config:
        docker = ["docker", "--config", config, "--host", host]
        user = os.environ.get("GITHUB_ACTOR", "token")
        subprocess.run([*docker, "login", "ghcr.io", "--username", user, "--password-stdin"], input=token, text=True,
                       env=environment, check=True, stdout=subprocess.DEVNULL)
        for image in IMAGES:
            published = f"{REGISTRY}/{image}@{digests[image]}" if digests else f"{REGISTRY}/{image}:{version}"
            if subprocess.run([*docker, "pull", "--quiet", published], env=environment, check=False).returncode:
                raise RuntimeError(f"No published {image} for {version}. Run the Publish service images workflow, "
                                   "deploy a commit it published, or pass --build")
            print(subprocess.check_output([*docker, "image", "inspect", "--format", "{{index .RepoDigests 0}}", published],
                                          text=True, env=environment).strip())
            subprocess.run([*docker, "tag", published, f"{image}:{version}"], env=environment, check=True)


def source_version():
    def git(*arguments):
        return subprocess.check_output(["git", "-C", str(ROOT), *arguments], text=True).strip()
    if git("status", "--porcelain"):
        raise ValueError("Deploy from a clean commit, so the running images trace back to it")
    return git("rev-parse", "--short=12", "HEAD")


def write_credentials(root, runner_temp):
    def secret(name):
        value = os.environ.get(name, "").strip()
        if not value:
            raise ValueError(f"The production environment has no {name}")
        return value

    # rclone's R2 secret is derived from DSWT_BACKUPS_KEY, so GitHub cannot know to hide it.
    print("::add-mask::" + hashlib.sha256(secret("DSWT_BACKUPS_KEY").encode()).hexdigest())
    key = secret("DSWT_SSH_KEY")
    for line in key.splitlines():
        if line.strip() and not line.startswith("-----"):
            print("::add-mask::" + line.strip())

    lines = []
    for name in ("DISCORD_WEBHOOK_URL", "DISCORD_ALERT_USER_ID", "DSWT_BACKUP_PASSWORD", "R2_ACCOUNT_ID",
                 "DSWT_BACKUPS_KEY", "DSWT_RETAIL_IPV4"):
        value = secret(name)
        if "\n" in value or "\r" in value:
            raise ValueError(f"{name} must be a single line")
        if name == "DSWT_RETAIL_IPV4":
            try:
                value = str(ipaddress.IPv4Address(value))
            except ipaddress.AddressValueError as error:
                raise ValueError("DSWT_RETAIL_IPV4 must be the floating IPv4 address") from error
        lines.append(f"{name}={value}\n")
    env = root / ".env"
    env.write_text("".join(lines))
    env.chmod(0o600)

    profile = secret("DSWT_CONNECTION_JSON")
    if not {"hostname", "ipv4", "port", "current_spki_sha256"} <= json.loads(profile).keys():
        raise ValueError("DSWT_CONNECTION_JSON is not a ROM profile")
    tls = root / "game/dswt-production/tls"
    tls.mkdir(mode=0o700, parents=True)
    (tls / "connection.json").write_text(profile + "\n")

    ssh = runner_temp / "dswt-deploy"
    ssh.mkdir(mode=0o700)
    (ssh / "id_ed25519").write_text(key + "\n")
    (ssh / "known_hosts").write_text(secret("DSWT_KNOWN_HOSTS") + "\n")
    for path in ssh.iterdir():
        path.chmod(0o600)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("write-credentials", "keys", "retail-keys", "deploy", "verify", "tidy",
                                           "restore-check", "terraform"))
    parser.add_argument("--server-key", type=Path, help="retail-keys: 1024-bit RSA key for the leaf certificate")
    parser.add_argument("--wii-key", type=Path, help="retail-keys: Wii NWC private key; sent only over SSH stdin")
    parser.add_argument("--wii-certificate", type=Path, help="retail-keys: certificate matching --wii-key")
    parser.add_argument("--hostname", help="keys: the public TLS hostname")
    parser.add_argument("--ipv4", help="keys: the server address built into the ROM")
    parser.add_argument("--ssh-key", type=Path, default=Path.home() / ".ssh/dswt")
    parser.add_argument("--known-hosts", type=Path, help="trust only the server keys in this file")
    parser.add_argument("--ssh-host", default=os.environ.get("DSWT_SSH_HOST"),
                        help="reach SSH at this address instead of the ROM's (default: $DSWT_SSH_HOST)")
    parser.add_argument("--build", action="store_true", help="deploy: build images here instead of pulling published ones")
    args, extra = parser.parse_known_args()
    if extra and args.action != "terraform":
        parser.error(f"unrecognized arguments: {' '.join(extra)}")
    os.umask(0o077)
    try:
        if args.action == "write-credentials":
            write_credentials(ROOT, Path(os.environ["RUNNER_TEMP"]))
            return 0
        if args.action == "terraform":
            return terraform(extra)
        if args.action == "keys":
            if not args.hostname or not args.ipv4:
                parser.error("keys needs --hostname and --ipv4")
            create_keys(args.hostname, args.ipv4)
            return 0
        if args.action == "restore-check":
            base, restored = restore_check()
            print(f"Restored from R2 using base {base}: {restored}")
            return 0
        target = Target(args.ssh_key, args.known_hosts, args.ssh_host)
        if args.action == "retail-keys":
            if not (args.server_key and args.wii_key and args.wii_certificate):
                parser.error("retail-keys needs --server-key, --wii-key and --wii-certificate")
            target.install_retail_credentials(args.server_key, args.wii_key, args.wii_certificate)
            return 0
        if args.action == "deploy":
            version = source_version()
            (build_images if args.build else pull_images)(version)
            target.load(f"{image}:{version}" for image in IMAGES)
            target.sync(version)
            target.start()
        target.verify()
        if args.action != "verify":
            target.tidy()
        return 0
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        print(f"Cannot complete {args.action}: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
