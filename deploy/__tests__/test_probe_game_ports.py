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

    def test_dns_requires_the_expected_authoritative_answer_without_recursion(self):
        udp = mock.MagicMock()
        udp.__enter__.return_value = udp
        with mock.patch.object(probe.socket, "socket", return_value=udp), \
                mock.patch.object(probe.secrets, "token_bytes", return_value=b"id"):
            def send(query):
                answer = b"\xc0\x0c" + struct.pack("!HHIH", 1, 1, 60, 4) + socket.inet_aton("192.0.2.20")
                udp.recv.return_value = query[:2] + struct.pack("!HHHHH", 0x8500, 1, 1, 0, 0) + query[12:] + answer
            udp.send.side_effect = send
            self.assertEqual(probe.dns_exchange("192.0.2.20", 53, "nas.nintendowifi.net", False), "192.0.2.20")
            udp.send.side_effect = lambda query: setattr(
                udp, "recv", mock.Mock(return_value=query[:2] + struct.pack("!HHHHH", 0x8580, 1, 0, 0, 0) + query[12:]))
            with self.assertRaisesRegex(ValueError, "recursion"):
                probe.dns_exchange("192.0.2.20", 53, "example.invalid", False)

    def test_dns_probe_covers_nas_negative_names_and_transport(self):
        with mock.patch.object(probe, "dns_exchange", return_value="192.0.2.20") as exchange:
            self.assertIn("NXDOMAIN/REFUSED", probe.dns_probe("192.0.2.20", 53, "192.0.2.20", True))
        self.assertEqual([call.args[2] for call in exchange.call_args_list],
                         ["nas.nintendowifi.net", "absent.nintendowifi.net", "example.invalid"])
        self.assertTrue(all(call.args[3] for call in exchange.call_args_list))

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
