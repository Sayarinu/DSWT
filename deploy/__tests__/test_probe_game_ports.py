"""Reject incorrect or truncated replies and UDP endpoints changed in transit."""

import socket
import struct
import unittest
from unittest import mock

from deploy import probe_game_ports as probe


class ProbeTests(unittest.TestCase):
    def test_source_check_compares_both_udp_address_and_port(self):
        sock = mock.Mock()
        sock.getsockname.return_value = ("192.0.2.5", 49001)
        for ip, port in (("192.0.2.5", 49002), ("192.0.2.6", 49001)):
            packed = struct.pack("!4sH", socket.inet_aton(ip), port)
            with self.subTest(ip=ip, port=port):
                self.assertIn(f"service saw {ip}:{port}", probe.observed(sock, packed, False))
                with self.assertRaisesRegex(ValueError, "client bound"):
                    probe.observed(sock, packed, True)

    def test_qr2_rejects_wrong_or_truncated_replies(self):
        ok = bytes.fromhex("fe fd 09 00 00 00 00")
        for replies, reason in (([ok[:-1]], "availability"), ([ok, b""], "challenge"),
                                ([ok, b"\xfe\xfd\x01bad!" + b"A" * 30 + b"\0"], "challenge")):
            sock = mock.Mock()
            sock.recv.side_effect = replies
            with self.subTest(reason=reason), mock.patch.object(probe.secrets, "token_bytes", return_value=b"test"):
                with self.assertRaisesRegex(ValueError, reason):
                    probe.qr2(sock, True)

    def test_natneg_checks_cookie_and_address_reply(self):
        prefix = probe.NAT_MAGIC + b"\x02\x01"
        for replies, reason in (([prefix + b"bad!" + bytes(9)], "INIT ack"),
                                ([prefix + b"test" + bytes(9), bytes(20)], "address reply")):
            sock = mock.Mock()
            sock.recv.side_effect = replies
            with self.subTest(reason=reason), mock.patch.object(probe.secrets, "token_bytes", return_value=b"test"):
                with self.assertRaisesRegex(ValueError, reason):
                    probe.natneg(sock, True)

    def test_conntest_requires_success_and_exact_body(self):
        for status, body in ((404, b"OK\n"), (200, b"OK\n!")):
            with self.subTest(status=status, body=body), mock.patch.object(probe.http.client, "HTTPConnection") as http:
                response = http.return_value.getresponse.return_value
                response.status = status
                response.read.return_value = body
                with self.assertRaisesRegex(ValueError, "HTTP 200"):
                    probe.conntest("192.0.2.1", 80, "example.test")
                http.return_value.request.assert_called_once_with("GET", "/", headers={"Host": "conntest.example.test"})
                http.return_value.close.assert_called_once()
