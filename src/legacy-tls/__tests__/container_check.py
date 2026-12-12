import http.client
import http.server
import os
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import threading
import time
import unittest


NGINX = "/usr/local/sbin/nginx"
OPENSSL = os.environ["DSWT_LEGACY_OPENSSL"]
QUERY_MARKER = "retail_secret_query=do-not-log"
OPENSSL_ENV = {**os.environ, "HOME": "/tmp", "RANDFILE": "/tmp/openssl.rnd"}


class StubServer(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self):
        super().__init__(("127.0.0.1", 8081), StubHandler)
        self.records = []


class StubHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"

    def handle(self):
        self.proxy_line = self.rfile.readline(108)
        super().handle()

    def log_message(self, format, *args):
        pass

    def record(self, body=b""):
        self.server.records.append(
            {
                "proxy": self.proxy_line.decode("ascii").rstrip("\r\n"),
                "version": self.request_version,
                "host": self.headers.get("Host"),
                "underscore": self.headers.get("X_Retail_Test"),
                "path": self.path,
                "body": body,
            }
        )

    def reply(self):
        body = b"retail-ok\n"
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        self.record()
        self.reply()

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        self.record(self.rfile.read(length))
        self.reply()


class AdapterTest(unittest.TestCase):
    maxDiff = None

    def run_command(self, args, **kwargs):
        return subprocess.run(
            args,
            check=False,
            capture_output=True,
            timeout=15,
            env=OPENSSL_ENV,
            **kwargs,
        )

    def wait_for_listener(self, process, address, port):
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            self.assertIsNone(process.poll(), "listener exited before becoming ready")
            try:
                with socket.create_connection((address, port), timeout=0.2):
                    return
            except OSError:
                time.sleep(0.05)
        self.fail(f"listener {address}:{port} did not become ready")

    def generate_credentials(self, directory):
        config = Path(directory, "req.cnf")
        config.write_text(
            """[req]
prompt = no
distinguished_name = subject
x509_extensions = extensions

[subject]

[extensions]
basicConstraints = critical,CA:false
keyUsage = critical,digitalSignature,keyEncipherment
extendedKeyUsage = serverAuth
subjectAltName = DNS:retail.test
""",
            encoding="ascii",
        )
        key = Path(directory, "key.pem")
        chain = Path(directory, "chain.pem")
        result = self.run_command(
            [
                OPENSSL,
                "req",
                "-x509",
                "-newkey",
                "rsa:2048",
                "-sha256",
                "-nodes",
                "-days",
                "1",
                "-subj",
                "/CN=retail.test",
                "-config",
                str(config),
                "-keyout",
                str(key),
                "-out",
                str(chain),
            ]
        )
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
        return chain, key

    def install_credential(self, source, name, mode):
        destination = self.retail_dir / name
        shutil.copyfile(source, destination)
        destination.chmod(mode)

    def assert_config_rejected(self, expected_path):
        result = self.run_command([NGINX, "-t", "-c", str(self.config)])
        output = (result.stdout + result.stderr).decode(errors="replace")
        self.assertNotEqual(result.returncode, 0, output)
        self.assertIn(expected_path, output)

    def openssl_request(self, address, request):
        process = subprocess.Popen(
            [
                OPENSSL,
                "s_client",
                "-connect",
                f"{address}:8444",
                "-ssl3",
                "-cipher",
                "RC4-SHA:@SECLEVEL=0",
                "-ign_eof",
            ],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=OPENSSL_ENV,
        )
        try:
            stdout, stderr = process.communicate(request, timeout=20)
        except subprocess.TimeoutExpired:
            process.kill()
            stdout, stderr = process.communicate()
            self.fail((stdout + stderr).decode(errors="replace"))
        http_output = stdout.decode(errors="replace")
        output = (stdout + stderr).decode(errors="replace")
        self.assertEqual(process.returncode, 0, output)
        http_headers, http_body = http_output.split("\r\n\r\n", 1)
        self.assertIn(" 200 OK", http_headers)
        self.assertTrue(http_body.startswith("retail-ok\n"), http_output)
        self.assertRegex(output, r"Protocol\s+:\s+SSLv3")
        self.assertRegex(output, r"Cipher\s+:\s+RC4-SHA")

    def assert_tls_rejected(self, *options, address):
        result = self.run_command(
            [OPENSSL, "s_client", "-connect", f"{address}:8444", "-brief", *options],
            input=b"",
        )
        output = (result.stdout + result.stderr).decode(errors="replace")
        self.assertNotEqual(result.returncode, 0, output)
        self.assertNotIn("CONNECTION ESTABLISHED", output)

    def assert_control_handshake(self, expected_protocol, expected_cipher, *options):
        result = self.run_command(
            [OPENSSL, "s_client", "-connect", "127.0.0.1:9443", "-brief", *options],
            input=b"",
        )
        output = (result.stdout + result.stderr).decode(errors="replace")
        self.assertEqual(result.returncode, 0, output)
        self.assertIn(f"Protocol version: {expected_protocol}", output)
        self.assertIn(f"Ciphersuite: {expected_cipher}", output)

    def assert_proxy(self, record, address, listener_port, source_port=None):
        fields = record["proxy"].split()
        self.assertEqual(6, len(fields), record["proxy"])
        self.assertEqual(["PROXY", "TCP4"], fields[:2])
        self.assertEqual(address, fields[2])
        self.assertEqual(address, fields[3])
        self.assertGreater(int(fields[4]), 0)
        self.assertEqual(str(listener_port), fields[5])
        if source_port is not None:
            self.assertEqual(str(source_port), fields[4])

    def test_contract(self):
        self.assertNotEqual(os.getuid(), 0)
        version = self.run_command([OPENSSL, "version"])
        self.assertIn(b"OpenSSL 1.1.1w", version.stdout)
        address = "127.0.0.1"

        with tempfile.TemporaryDirectory(dir="/tmp") as temporary:
            production_config = Path("/etc/nginx/nginx.conf").read_text(encoding="utf-8")
            self.assertIn("ssl_certificate /run/dswt-retail/chain.pem;", production_config)
            self.assertIn("ssl_certificate_key /run/dswt-retail/key.pem;", production_config)
            self.retail_dir = Path(temporary, "retail")
            self.retail_dir.mkdir()
            self.config = Path(temporary, "nginx.conf")
            self.config.write_text(
                production_config.replace("/run/dswt-retail", str(self.retail_dir)),
                encoding="utf-8",
            )
            chain, key = self.generate_credentials(temporary)
            self.assert_config_rejected("chain.pem")
            self.install_credential(chain, "chain.pem", 0o444)
            self.assert_config_rejected("key.pem")
            (self.retail_dir / "chain.pem").unlink()
            self.install_credential(key, "key.pem", 0o400)
            self.assert_config_rejected("chain.pem")
            self.install_credential(chain, "chain.pem", 0o444)
            result = self.run_command([NGINX, "-t", "-c", str(self.config)])
            self.assertEqual(
                result.returncode,
                0,
                (result.stdout + result.stderr).decode(errors="replace"),
            )

            upstream = StubServer()
            upstream_thread = threading.Thread(target=upstream.serve_forever)
            upstream_thread.start()
            log = tempfile.TemporaryFile(dir="/tmp")
            nginx = subprocess.Popen([NGINX, "-c", str(self.config)], stdout=log, stderr=subprocess.STDOUT)
            try:
                self.wait_for_listener(nginx, "127.0.0.1", 8080)
                request = (
                    f"GET /ac?{QUERY_MARKER}&transport=ssl HTTP/1.0\r\n"
                    "Host: nas.nintendowifi.net\r\n"
                    "X_Retail_Test: ssl\r\n"
                    "Connection: close\r\n\r\n"
                ).encode("ascii")
                self.openssl_request(address, request)

                plain = http.client.HTTPConnection(address, 8080, timeout=10)
                plain.connect()
                source_port = plain.sock.getsockname()[1]
                plain.request(
                    "POST",
                    f"/ac?{QUERY_MARKER}&transport=plain",
                    body=b"action=plain",
                    headers={
                        "Host": "nas.nintendowifi.net",
                        "X_Retail_Test": "plain",
                        "Content-Type": "application/x-www-form-urlencoded",
                        "Connection": "close",
                    },
                )
                response = plain.getresponse()
                self.assertEqual(response.status, 200)
                self.assertEqual(response.read(), b"retail-ok\n")
                plain.close()

                self.assertEqual(len(upstream.records), 2, upstream.records)
                ssl_record, plain_record = upstream.records
                for record, transport in ((ssl_record, "ssl"), (plain_record, "plain")):
                    self.assertEqual(record["version"], "HTTP/1.0")
                    self.assertEqual(record["host"], "nas.nintendowifi.net")
                    self.assertEqual(record["underscore"], transport)
                    self.assertIn(QUERY_MARKER, record["path"])
                self.assertEqual(ssl_record["body"], b"")
                self.assertEqual(plain_record["body"], b"action=plain")
                self.assert_proxy(ssl_record, address, 8444)
                self.assert_proxy(plain_record, address, 8080, source_port)

                self.assert_tls_rejected(
                    "-ssl3",
                    "-cipher",
                    "DES-CBC3-SHA:@SECLEVEL=0",
                    address=address,
                )
                self.assert_tls_rejected(
                    "-tls1_2",
                    "-cipher",
                    "AES128-SHA:@SECLEVEL=0",
                    address=address,
                )
                self.assert_tls_rejected(
                    "-tls1_3",
                    "-ciphersuites",
                    "TLS_AES_128_GCM_SHA256",
                    address=address,
                )

                status = http.client.HTTPConnection("127.0.0.1", 9095, timeout=5)
                status.request("GET", "/stub_status")
                status_response = status.getresponse()
                self.assertEqual(status_response.status, 200)
                self.assertIn(b"Active connections", status_response.read())
                status.close()
                with self.assertRaises(OSError):
                    socket.create_connection(("127.0.0.2", 9095), timeout=1).close()
            finally:
                nginx.terminate()
                try:
                    nginx.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    nginx.kill()
                    nginx.wait(timeout=5)
                upstream.shutdown()
                upstream.server_close()
                upstream_thread.join(timeout=5)
                log.flush()
                log.seek(0)
                nginx_output = log.read().decode(errors="replace")
                log.close()
            self.assertNotIn(QUERY_MARKER, nginx_output)

            control_log = tempfile.TemporaryFile(dir="/tmp")
            control = subprocess.Popen(
                [
                    OPENSSL,
                    "s_server",
                    "-accept",
                    "127.0.0.1:9443",
                    "-cert",
                    str(self.retail_dir / "chain.pem"),
                    "-key",
                    str(self.retail_dir / "key.pem"),
                    "-cipher",
                    "DES-CBC3-SHA:AES128-SHA:@SECLEVEL=0",
                    "-www",
                    "-quiet",
                ],
                stdout=control_log,
                stderr=subprocess.STDOUT,
                env=OPENSSL_ENV,
            )
            try:
                self.wait_for_listener(control, "127.0.0.1", 9443)
                self.assert_control_handshake(
                    "SSLv3",
                    "DES-CBC3-SHA",
                    "-ssl3",
                    "-cipher",
                    "DES-CBC3-SHA:@SECLEVEL=0",
                )
                self.assert_control_handshake(
                    "TLSv1.2",
                    "AES128-SHA",
                    "-tls1_2",
                    "-cipher",
                    "AES128-SHA:@SECLEVEL=0",
                )
                self.assert_control_handshake(
                    "TLSv1.3",
                    "TLS_AES_128_GCM_SHA256",
                    "-tls1_3",
                    "-ciphersuites",
                    "TLS_AES_128_GCM_SHA256",
                )
            finally:
                control.terminate()
                try:
                    control.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    control.kill()
                    control.wait(timeout=5)
                control_log.close()


if __name__ == "__main__":
    unittest.main(verbosity=2)
