import struct
import unittest

from wire import (FriendAction, Operation, Request, Response, Result, VERSION_FRIEND,
                  FRIEND_VIEW, decode_request, decode_response, encode_request, encode_response)


class FriendFrames(unittest.TestCase):
    code = b'019abcdeff'

    def request(self, action, tail, counter):
        return Request(Operation.FRIEND, b'i' * 16, b's' * 16, b'c' * 32, counter,
                       bytes([action]) + tail, VERSION_FRIEND)

    def test_commands_and_every_truncation(self):
        for action, tail, counter in [
            (FriendAction.CREATE, bytes(16) + b'\x01', 1),
            (FriendAction.JOIN, self.code + bytes(16) + b'\x00', 1),
            (FriendAction.OFFER, self.code + bytes([5, 100]) + bytes(136), 2),
            (FriendAction.INSPECT, self.code, 0),
            (FriendAction.CANCEL, self.code, 3),
            (FriendAction.RECOVER, b'', 0),
        ]:
            request = self.request(action, tail, counter)
            frame = encode_request(request)
            self.assertEqual(decode_request(frame), request)
            for i in range(len(frame)):
                with self.assertRaises(ValueError):
                    decode_request(frame[:i])
            with self.assertRaises(ValueError):
                encode_request(self.request(action, tail, 0 if counter else 1))
        for action, tail in [(1, bytes(16) + bytes([2])), (2, b'x' * 10 + bytes([1])),
                             (3, self.code + bytes([6, 1]) + bytes(136)),
                             (3, self.code + bytes([0, 101]) + bytes(136))]:
            with self.assertRaises(ValueError):
                encode_request(self.request(action, tail, 1))

    def test_confirm_and_partner_view(self):
        confirm = Request(Operation.SUBMIT, b'i'*16, b's'*16, b'c'*32, 1,
                          struct.pack('<Q136sB10s', 1, bytes(136), 1, self.code), VERSION_FRIEND)
        self.assertEqual(decode_request(encode_request(confirm)), confirm)
        for mode in (0, 1):
            view = FRIEND_VIEW.pack(self.code, 1, 6, 100, mode, bytes(136), bytes(range(16)))
            reply = Response(Operation.FRIEND, confirm.request_id, Result.OK, 3, 1, view, VERSION_FRIEND)
            packet = encode_response(reply)
            self.assertEqual(decode_response(packet), reply)
            unpaired = FRIEND_VIEW.pack(self.code, 0, 0, 0, mode, bytes(136), bytes(range(16)))
            with self.assertRaises(ValueError):
                encode_response(Response(Operation.FRIEND, confirm.request_id, Result.OK, 3, 1, unpaired, VERSION_FRIEND))
            for offset in (44, 54, 55, 56, 57):
                bad = bytearray(packet)
                bad[offset] = 255
                with self.assertRaises(ValueError):
                    decode_response(bad)
