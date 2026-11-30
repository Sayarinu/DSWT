"""Configure the game's WFC service names and plain HTTP NAS login."""

import hashlib
import hmac
import re
import struct

from . import bw, nds
from .wfc_profile import RESERVED, STOCK_DOMAIN, TEST_DOMAIN


GEN4 = {b"ADA", b"APA", b"CPU", b"IPK", b"IPG"}
GEN5 = {b"IRB", b"IRA", b"IRE", b"IRD"}
SERVICES = (b"conntest", b"available.gs", b"gpcm.gs", b"gpsp.gs", b"master.gs",
            b"ms%d.gs", b"natneg1.gs", b"natneg2.gs", b"gamestats2.gs")
NAS_URL = b"http://nas.%s/ac"
VALIDATION_URL = b"http://vld.%s/pokemon/validate"
VALIDATION_HOST = re.compile(rb"pkvldt(?:prod|test|dev)\.nintendo\.co\.jp", re.I)
STOCK_VALIDATION_URL = re.compile(rb"https?://" + VALIDATION_HOST.pattern + rb"/pokemon/validate(?=\x00)", re.I)
HTTPS_NAS = b"https://nas."
WORD = struct.Struct("<I")
GAME_FAMILY = slice(0x0c, 0x0f)
UNIT_CODE = 0x12
DSI_CAPABLE = 1 << 1
DEVICE_CAPACITY = 0x14
ARM9_OFFSET = 0x20
ARM9_SIZE = 0x2c
FAT_OFFSET = 0x48
OVERLAY_TABLE_OFFSET = 0x50
ROM_USED_SIZE = 0x80
DSI_AREA_START_BLOCK = 0x92
DSI_USED_SIZE = 0x210
MODULE_COMPRESSED_END = 0x14
OVERLAY_FILE_ID = 24
OVERLAY_FLAGS = 28
ARM9_FOOTER_SIZE = 12
HMAC_INNER_PAD = 0x36
HMAC_OUTER_PAD = 0x5c
MAX_STRING = 512
SCAN_CHUNK = 1024 * 1024
MAX_ROM = 512 * 1024 * 1024
MAX_MODULE = 16 * 1024 * 1024
MAX_CODE = 64 * 1024 * 1024
MIN_CAPACITY = 128 * 1024
OVERLAY_ENTRY, FAT_ENTRY, MAX_OVERLAYS = 32, 8, 1024
COMPRESSED = 1 << 24
STORED_SIZE = COMPRESSED - 1
DIGEST_SYMBOLS = ("fsi_def_digest_key", "SDK_OVERLAY_DIGEST", "SDK_OVERLAY_DIGEST_END")
# Include the SDK's test and development copies of the NAS URL, and the
# game-name/shard format strings. Match only WFC service labels.
SERVICE_LABEL = (rb"(?<![a-z0-9-])(?:nas(?:\.test|\.dev)?|conntest|dls1|(?:available|gpcm|gpsp|master|ms(?:%d|\d+)|"
                  rb"natneg[123]|gamestats2?|peerchat|sake|atlas|auth|(?:comp|auth)\.pubsvs)\.gs)\.")
HOST = re.compile(rb"(?P<ssl>https://(?=nas\.))?" + SERVICE_LABEL
                  + rb"(?P<suffix>" + re.escape(STOCK_DOMAIN) + rb")(?=[/:\x00])", re.I)
SERVICE_DOMAIN = re.compile(SERVICE_LABEL + rb"([a-z0-9.-]+)", re.I)
PLACEHOLDERS = tuple(b"." + s.encode() for s in RESERVED if s != STOCK_DOMAIN.decode())
STALE_NAS = re.compile(rb"nas(?:\.[a-z0-9-]{1,63}){0,8}\.nintendowifi\.net\b", re.I)


def rewrite_names(body, domain, gen5):
    if gen5:
        for match in STOCK_VALIDATION_URL.finditer(bytes(body)):
            body[match.start():match.end()] = (VALIDATION_URL % domain).ljust(len(match[0]), b"\0")
    for match in HOST.finditer(bytes(body)):
        start = match.start()
        end = body.find(b"\0", match.end(), match.end() + MAX_STRING)
        if end < 0:
            raise ValueError("Unterminated WFC hostname or URL")
        prefix = body[start:match.start("suffix")]
        if match["ssl"]:
            # The SDK selects port 80 and skips SSL solely from the URL scheme.
            prefix = b"http://" + body[match.end("ssl"):match.start("suffix")]
        value = prefix + domain + body[match.end():end]
        body[start:end] = value.ljust(end - start, b"\0")


def check_stale(view, release, *, code=False):
    # Overlap covers a whole DNS name across scan chunks.
    for offset in range(0, len(view), SCAN_CHUNK):
        chunk = view[max(0, offset - MAX_STRING):offset + SCAN_CHUNK].lower()
        if b"pkvldt" in chunk and VALIDATION_HOST.search(chunk):
            raise ValueError("Target contains a stock validation hostname")
        if STOCK_DOMAIN in chunk and (code or STALE_NAS.search(chunk) or HOST.search(chunk)):
            raise ValueError("Target contains a stock WFC hostname")
        if HTTPS_NAS in chunk:
            raise ValueError("Target contains an HTTPS NAS URL")
        if release and (TEST_DOMAIN.encode() in chunk or
                        any(suffix in chunk for suffix in PLACEHOLDERS) and
                        any((b"." + m[1]).endswith(PLACEHOLDERS) for m in SERVICE_DOMAIN.finditer(chunk))):
            raise ValueError("Target contains a placeholder WFC hostname")


def verify(rom, profile, release):
    family = bytes(rom[GAME_FAMILY])
    if family not in GEN4 and family not in GEN5:
        raise ValueError("Unknown WFC cartridge family")
    services = SERVICES + ((b"natneg3.gs",) if family in GEN5 else ())
    missing = {s: re.compile(rb"(?<![a-z0-9-])" + re.escape(s + b"." + profile.domain) + rb"(?=[/:\x00])")
               for s in services}
    nas_login = NAS_URL % profile.domain + b"\0"
    validation = VALIDATION_URL % profile.domain + b"\0"
    found_validation = family in GEN4
    found_login = False
    check_stale(rom, release)
    for _, body, _, _ in modules(rom):
        check_stale(body, release, code=True)
        missing = {s: pattern for s, pattern in missing.items() if not pattern.search(body)}
        found_validation = found_validation or validation in body
        found_login = found_login or nas_login in body
    if missing:
        raise ValueError(f"Missing WFC service names: {sorted(missing)}")
    if not found_validation:
        raise ValueError("Missing plain HTTP Gen V validation URL")
    if not found_login:
        raise ValueError("Missing plain HTTP NAS login URL")


def modules(rom, for_build=False):
    """Yield the ARM9 and overlay load images, with their storage and table locations."""
    if not nds.FILE_ALIGN <= len(rom) <= MAX_ROM:
        raise ValueError("Invalid WFC ROM size")
    capacity = MIN_CAPACITY << rom[DEVICE_CAPACITY]
    if not len(rom) <= capacity <= MAX_ROM or nds.u32(rom, ROM_USED_SIZE) > len(rom):
        raise ValueError("Invalid WFC cartridge capacity")
    if rom[UNIT_CODE] & DSI_CAPABLE:
        first_dsi_byte = nds.u16(rom, DSI_AREA_START_BLOCK) * bw.TWL_ALIGN
        if len(rom) < DSI_USED_SIZE + WORD.size or not first_dsi_byte <= nds.u32(rom, DSI_USED_SIZE) <= len(rom):
            raise ValueError("Invalid WFC DSi area")
    start, _, ram, size = struct.unpack_from("<4I", rom, ARM9_OFFSET)
    if start < nds.FILE_ALIGN or not 0 < size <= MAX_MODULE or start + size > len(rom):
        raise ValueError("Invalid ARM9 image")
    arm9 = rom[start:start + size]
    try:
        params = nds.module_params(arm9)
    except nds.RomError:
        params = None
    compressed_end = nds.u32(arm9, params + MODULE_COMPRESSED_END) if params is not None else 0
    if compressed_end:
        end = compressed_end - ram
        if for_build:
            raise ValueError("Expected the modified build's uncompressed ARM9")
        if not nds.BLZ_FOOTER_BYTES <= end <= len(arm9) or size + nds.u32(arm9, end - WORD.size) > MAX_MODULE:
            raise ValueError("Invalid compressed ARM9 span")
        arm9 = nds.blz_decode(arm9[:end]) + arm9[end:]
    yield ram, arm9, start, None
    fat, fat_size, table, table_size = struct.unpack_from("<4I", rom, FAT_OFFSET)
    if (fat + fat_size > len(rom) or table + table_size > len(rom) or table_size % OVERLAY_ENTRY
            or table_size > MAX_OVERLAYS * OVERLAY_ENTRY):
        raise ValueError("Invalid WFC overlay table")
    total_size = size
    for entry in range(table, table + table_size, OVERLAY_ENTRY):
        _, ram, size, _, _, _, fid, flags = struct.unpack_from("<8I", rom, entry)
        total_size += size
        if (fid + 1) * FAT_ENTRY > fat_size or size > MAX_MODULE or total_size > MAX_CODE or ram + size > 1 << 32:
            raise ValueError("Invalid WFC overlay")
        start, end = nds.file_span(rom, fid)
        if not 0 <= start <= end <= len(rom):
            raise ValueError("Invalid WFC overlay file span")
        stored = flags & STORED_SIZE if flags & COMPRESSED else size
        if stored > end - start or stored > MAX_MODULE:
            raise ValueError("Invalid WFC overlay stored size")
        body = rom[start:start + stored]
        if flags & COMPRESSED:
            if len(body) < nds.BLZ_FOOTER_BYTES or len(body) + nds.u32(body, len(body) - WORD.size) != size:
                raise ValueError("Invalid WFC compressed overlay size")
            body = nds.blz_decode(body)
        yield ram, body, start, entry


def configure(rom, profile, digest_symbols=None):
    family = bytes(rom[GAME_FAMILY])
    out, expanded = bytearray(rom), {}
    for _, image, start, entry in modules(rom, for_build=True):
        lower = image.lower()
        if STOCK_DOMAIN not in lower and (family not in GEN5 or b"pkvldt" not in lower):
            continue
        body = bytearray(image)
        rewrite_names(body, profile.domain, family in GEN5)
        if body == image:
            continue
        if entry is None or not nds.u32(rom, entry + OVERLAY_FLAGS) & COMPRESSED:
            out[start:start + len(body)] = body
        else:
            fid = nds.u32(rom, entry + OVERLAY_FILE_ID)
            _, end = nds.file_span(rom, fid)
            # relayout appends the expanded file. Remove the superseded copy.
            out[start:end] = b"\xff" * (end - start)
            flags = nds.u32(rom, entry + OVERLAY_FLAGS)
            struct.pack_into("<I", out, entry + OVERLAY_FLAGS, flags & ~(COMPRESSED | STORED_SIZE))
            expanded[fid] = body + rom[start + (flags & STORED_SIZE):end]
    if expanded:
        start, size = nds.u32(out, ARM9_OFFSET), nds.u32(out, ARM9_SIZE)
        if family in GEN5:
            out = bytearray(bw.relayout(out, out[start:start + size], expanded))
        else:
            out = bytearray(nds.relayout(out, out[start:start + size + ARM9_FOOTER_SIZE], expanded))
    if family in GEN5:
        refresh_overlay_digests(out, digest_symbols)
    verify(out, profile, profile.release)
    return out


def overlay_table_digest(key, table):
    # The SDK masks the file-ID word in each 32-byte half of every SHA-1
    # block, including the HMAC pads. The SHA-1 length fits in its low word.
    def masked_hash(pad, message):
        data = bytearray(byte ^ pad for byte in key) + message
        for at in range(OVERLAY_FILE_ID, len(data) - WORD.size + 1, OVERLAY_ENTRY):
            data[at:at + WORD.size] = bytes(WORD.size)
        return hashlib.sha1(data).digest()

    return masked_hash(HMAC_OUTER_PAD, masked_hash(HMAC_INNER_PAD, table))


def refresh_overlay_digests(rom, symbols):
    """Gen V verifies the stored overlay bytes on non-cartridge boot paths."""
    if symbols is None:
        raise ValueError("Need the linked ARM9 symbols for Gen V overlay digests")
    start, _, ram, size = struct.unpack_from("<4I", rom, ARM9_OFFSET)
    key_at, table, end = (symbols[name] - ram for name in DIGEST_SYMBOLS)
    # DSWT's public build constant for the SDK's overlay consistency check.
    key = hashlib.sha512(b"DSWT overlay digests v1").digest()
    digest_size = hashlib.sha1().digest_size
    if not (0 <= key_at <= size - len(key) and 2 * digest_size <= table < end <= size):
        raise ValueError("Overlay digest symbols outside ARM9")
    if any(rom[start + table - 2 * digest_size:start + table - digest_size]):
        raise ValueError("Unrecognized Gen V overlay digest header")
    rows = nds.overlays(rom)
    if (end - table != len(rows) * digest_size
            or {row[0] for row in rows} != set(range(len(rows)))):
        raise ValueError("Overlay digest table disagrees with cartridge overlay IDs")
    if not (key_at + len(key) <= table - 2 * digest_size or end <= key_at):
        raise ValueError("Overlapping Gen V overlay digest symbols")
    rom[start + key_at:start + key_at + len(key)] = key
    headers, length = struct.unpack_from("<2I", rom, OVERLAY_TABLE_OFFSET)
    rom[start + table - digest_size:start + table] = overlay_table_digest(key, rom[headers:headers + length])
    for index, (oid, _, size, _, fid, compressed) in enumerate(rows):
        lo, _ = nds.file_span(rom, fid)
        entry = headers + index * OVERLAY_ENTRY
        stored = nds.u32(rom, entry + OVERLAY_FLAGS) & STORED_SIZE if compressed else size
        at = start + table + oid * digest_size
        rom[at:at + digest_size] = hmac.digest(key, memoryview(rom)[lo:lo + stored], "sha1")
