"""Reference v1 envelope codec for conformance tests and integration clients.

This does not provide a transport, authentication service or legality verdict.
"""

from dataclasses import dataclass, field
from enum import IntEnum
import struct


class Operation(IntEnum):
    ENROLL = 1
    SUBMIT = 2
    STATUS = 3
    CANCEL = 4
    COLLECT = 5
    ACKNOWLEDGE = 6
    RECONCILE = 7


class Result(IntEnum):
    OK = 1
    PROCESSING = 2
    INVALID_REQUEST = 3
    UNAUTHENTICATED = 4
    CONFLICT = 5
    NOT_FOUND = 6
    CAPACITY = 7
    ILLEGAL_POKEMON = 8
    COUNTER_MISMATCH = 9
    CURSOR_AHEAD = 10
    UNAVAILABLE = 11


# Version 2 is version 1 plus server returns: a CANCELLED event without an
# operation hands back an offer the server refused. Version 3 adds the refusal
# reason in the reply header's refusal field: an ILLEGAL_POKEMON reply to Submit,
# or the Collect of an offer the server handed back, says why. Every other reply
# has zero there. A reply repeats its request's version.
VERSION_SERVER_RETURNS = 2
VERSION_REFUSAL_REASON = 3
VERSION_CUSTOM = 4
VERSIONS = (1, VERSION_SERVER_RETURNS, VERSION_REFUSAL_REASON, VERSION_CUSTOM)


class Refusal(IntEnum):
    """Why an offer was refused, as the player is told. Zero means not given."""
    NONE = 0
    EGG = 1
    MAIL = 2
    INCOMPATIBLE = 3
    ILLEGAL = 4
    NAME = 5

REQUEST = struct.Struct("<4sBBH16s16s32sQ")
RESPONSE = struct.Struct("<4sBBH16sHHQQ")
MAX_PACKET = 4096
SNAPSHOT_SIZE = struct.calcsize("<16sBB16s32s16s32s16sQ")
EVENT_SIZE = 106
REQUEST_SIZES = {
    Operation.SUBMIT: 176, Operation.STATUS: 16, Operation.CANCEL: 16,
    Operation.COLLECT: 16, Operation.ACKNOWLEDGE: 104, Operation.RECONCILE: 9,
}
RESPONSE_SIZES = {
    Operation.ENROLL: 16, Operation.SUBMIT: 8 + SNAPSHOT_SIZE, Operation.STATUS: SNAPSHOT_SIZE,
    Operation.CANCEL: 8 + SNAPSHOT_SIZE, Operation.COLLECT: SNAPSHOT_SIZE + 136,
    Operation.ACKNOWLEDGE: 8 + SNAPSHOT_SIZE,
}


LEGACY_PLATINUM = 1
# Version IDs per family: DP, Platinum, HGSS (Gen IV); Black/White, Black 2/White 2 (Gen V).
GAME_FAMILIES = {1: (10, 11), 2: (12,), 3: (7, 8), 4: (20, 21), 5: (22, 23)}
GEN_V_FAMILIES = (4, 5)
LANGUAGES = (1, 2, 3, 4, 5, 7, 8)


def game_family(build):
    """Return the trade family of an enrollment build code; see "Game variants"."""
    if build == LEGACY_PLATINUM:
        return 2
    family, version, language = build >> 24, build >> 16 & 0xFF, build >> 8 & 0xFF
    if not 0 <= build < 1 << 32 or version not in GAME_FAMILIES.get(family, ()) or language not in LANGUAGES:
        raise ValueError("Unknown game variant")
    return family


def destination_bit(family):
    """Return a family's destination bit: the matcher pairs offers by these."""
    return 1 << family - 1


def generation_destinations(family):
    """Return the destination bits an offer by this family's owner may carry."""
    return sum(destination_bit(other) for other in GAME_FAMILIES
               if (other in GEN_V_FAMILIES) == (family in GEN_V_FAMILIES))


@dataclass(frozen=True)
class Request:
    operation: Operation
    request_id: bytes
    save_id: bytes = field(repr=False)
    credential: bytes = field(repr=False)
    counter: int
    payload: bytes = field(repr=False)
    version: int = VERSION_REFUSAL_REASON


@dataclass(frozen=True)
class Response:
    operation: Operation
    request_id: bytes
    result: Result
    next_counter: int
    event_highwater: int
    payload: bytes = field(repr=False)
    version: int = VERSION_REFUSAL_REASON
    refusal: Refusal = Refusal.NONE


def _header(packet, header):
    if not header.size <= len(packet) <= MAX_PACKET:
        raise ValueError("Invalid packet size")
    values = header.unpack_from(packet)
    if values[0] != b"WTDS" or values[1] not in VERSIONS:
        raise ValueError("Unsupported magic or version")
    if values[3] != len(packet) - header.size:
        raise ValueError("Payload length mismatch")
    return values, packet[header.size:]


def decode_request(packet):
    values, payload = _header(packet, REQUEST)
    _, version, opcode, _, request_id, save_id, credential, counter = values
    operation = Operation(opcode)
    if not any(request_id) or not any(credential):
        raise ValueError("Missing request ID or credential")
    if (operation == Operation.ENROLL) != (not any(save_id)):
        raise ValueError("Invalid save identity")
    mutates = operation in (Operation.SUBMIT, Operation.CANCEL, Operation.ACKNOWLEDGE)
    if mutates != (counter != 0) or counter == (1 << 64) - 1:
        raise ValueError("Invalid mutation counter")
    if version == VERSION_CUSTOM:
        if operation != Operation.SUBMIT or len(payload) != 145 or payload[144] > 1:
            raise ValueError("Invalid custom submission")
    elif operation == Operation.ENROLL:
        if not 5 <= len(payload) <= 69 or payload[4] != len(payload) - 5:
            raise ValueError("Invalid enrollment hints")
    elif len(payload) != REQUEST_SIZES[operation]:
        raise ValueError("Invalid operation payload size")
    if operation == Operation.RECONCILE and not 1 <= payload[8] <= 8:
        raise ValueError("Invalid reconciliation limit")
    return Request(operation, request_id, save_id, credential, counter, payload, version)


def encode_request(request):
    for value, size in ((request.request_id, 16), (request.save_id, 16), (request.credential, 32)):
        if len(value) != size:
            raise ValueError("Invalid identifier or credential length")
    packet = REQUEST.pack(
        b"WTDS", request.version, request.operation, len(request.payload), request.request_id,
        request.save_id, request.credential, request.counter,
    ) + request.payload
    decode_request(packet)
    return packet


def decode_response(packet):
    values, payload = _header(packet, RESPONSE)
    _, version, opcode, _, request_id, result, refusal, counter, highwater = values
    operation, result = Operation(opcode), Result(result)
    if not any(request_id):
        raise ValueError("Invalid response header")
    explains = ((operation == Operation.SUBMIT and result == Result.ILLEGAL_POKEMON)
                or (operation == Operation.COLLECT and result == Result.OK))
    if refusal and (version < VERSION_REFUSAL_REASON or not explains):
        raise ValueError("Invalid response header")
    refusal = Refusal(refusal)
    if result != Result.OK:
        if payload:
            raise ValueError("Only successful responses have a payload")
    elif operation == Operation.RECONCILE:
        if len(payload) < 10:
            raise ValueError("Truncated reconciliation page")
        count, has_more = payload[:2]
        if count > 8 or has_more > 1 or len(payload) != 10 + count * EVENT_SIZE:
            raise ValueError("Invalid reconciliation page size")
    elif len(payload) != RESPONSE_SIZES[operation]:
        raise ValueError("Invalid response payload size")
    return Response(operation, request_id, result, counter, highwater, payload, version, refusal)


def encode_response(response):
    if len(response.request_id) != 16:
        raise ValueError("Invalid request ID length")
    packet = RESPONSE.pack(
        b"WTDS", response.version, response.operation, len(response.payload), response.request_id,
        response.result, response.refusal, response.next_counter, response.event_highwater,
    ) + response.payload
    decode_response(packet)
    return packet
