"""Portable release bundle logic shared by the patcher CLI and the desktop app.

Standard library only, and no Docker: it identifies a cartridge dump, restores a
trimmed dump, selects exactly one manifest entry, applies and verifies its patch,
and writes the result to a new file without replacing anything.
"""

import hashlib
import json
import os
from pathlib import Path
import re
import tempfile
import struct
import sys

BLZ_FOOTER_BYTES = 8


sys.path.insert(0, str(Path(__file__).resolve().parent))
import bps

KIND = "dswt-bps-bundle"
SCHEMA_VERSION = 3
MAX_MANIFEST = 1024 * 1024
PATCH_NAME = re.compile(r"[a-z0-9][a-z0-9.-]{0,63}\.bps")
VARIANT = re.compile(r"[a-z0-9][a-z0-9-]{0,31}")
SHA256 = re.compile(r"[0-9a-f]{64}")
CRC32 = re.compile(r"[0-9a-f]{8}")
HEADER_SIZE = 0x200
GAME_CODE = slice(0x0C, 0x10)
ROM_VERSION = 0x1E
USED_SIZE = 0x80
# The header's device capacity: the cartridge holds 128 KiB << this value. It is
# per cartridge, not per game: the first Japanese Diamond and Pearl revisions are
# 128 MiB, later ones (Japanese Pearl Rev 6) and every other Diamond and Pearl 64 MiB;
# Black and White are 256 MiB, Black 2 and White 2 512 MiB.
CAPACITY = 0x14
# Supported Pokémon games by the first three letters of the header game code.
GAMES = {
    "ADA": "Pokémon Diamond",
    "APA": "Pokémon Pearl",
    "CPU": "Pokémon Platinum",
    "IPK": "Pokémon HeartGold",
    "IPG": "Pokémon SoulSilver",
    "IRB": "Pokémon Black",
    "IRA": "Pokémon White",
    "IRE": "Pokémon Black 2",
    "IRD": "Pokémon White 2",
}
# The last letter of the game code: region and language.
REGIONS = {
    "J": ("Japan", "Japanese"),
    "E": ("North America", "English"),
    "P": ("Europe", "English"),
    "F": ("France", "French"),
    "D": ("Germany", "German"),
    "I": ("Italy", "Italian"),
    "S": ("Spain", "Spanish"),
    "K": ("Korea", "Korean"),
    "O": ("USA and Europe", "English"),
}
# Retail cartridges by game code: (game, region, language).
CARTRIDGES = {prefix + letter: (game, *REGIONS[letter]) for prefix, game in GAMES.items() for letter in REGIONS}
GAME_NAMES = "Pokémon Diamond, Pearl, Platinum, HeartGold, SoulSilver, Black, White, Black 2 or White 2"
# European English cartridges that reuse the US game code, told apart by their
# header revision: Platinum reads CPUE revision 10, Diamond and Pearl revision 13,
# HeartGold and SoulSilver revision 10.
EUROPE_AS_US = {("CPUE", 10), ("ADAE", 13), ("APAE", 13), ("IPKE", 10), ("IPGE", 10)}
# Every patch applies to the ROM followed by its compressed ARM9 binary and
# overlays expanded in ROM order, so it copies unchanged code from the player's
# own ROM instead of carrying retail code, compressed or not. A game without
# compressed code (Platinum, Diamond, Pearl) adds nothing.
# The ARM9 binary ends with this marker and the offset of its module parameters.
NITRO_FOOTER = 0xDEC00621
# DSi-enhanced cartridges (Black, White, Black 2, White 2) have no such footer. Their
# module parameters are found by the two words that close them, 0x1C bytes in.
NITRO_PARAMS_MAGIC = struct.pack("<II", NITRO_FOOTER, 0x2106C0DE)
PARAMS_MAGIC_AT = 0x1C


class BundleError(ValueError):
    pass


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def crc32_hex(data):
    return f"{bps.crc32(data):08x}"


def cartridge(data):
    """Describe a supported Pokémon game's dump from its header, or return None for anything else.

    The size is None when the header declares a capacity no supported file can have."""
    if len(data) < HEADER_SIZE:
        return None
    try:
        code = bytes(data[GAME_CODE]).decode("ascii")
    except UnicodeDecodeError:
        return None
    if code not in CARTRIDGES:
        return None
    size = 0x20000 << data[CAPACITY]
    size = size if size <= bps.MAX_FILE else None
    game, region, language = CARTRIDGES[code]
    revision = data[ROM_VERSION]
    if (code, revision) in EUROPE_AS_US:
        region = "Europe"
    return {"game": game, "game_code": code, "region": region, "language": language,
            "revision": revision, "size": size}


def describe(info):
    return f"{info['game']} ({info['region']}, {info['language']}, Rev {info['revision']})"


def title(entry):
    """Name a manifest entry with its game, such as "Pokémon HeartGold USA Rev 0"."""
    return f"{GAMES[entry['game_code'][:3]]} {entry['name']}"


# Erased flash, added a block at a time so padding a dump makes no ROM-sized temporary.
ERASED = b"\xff" * (1024 * 1024)


def _padding(data, size):
    """Return how many erased-flash bytes bring a dump to size, or None if padding cannot."""
    if len(data) == size:
        return 0
    if len(data) > size or len(data) < HEADER_SIZE:
        return None
    used = int.from_bytes(data[USED_SIZE:USED_SIZE + 4], "little")
    return size - len(data) if used and len(data) >= used else None


def restore(data, size):
    """Pad a trimmed dump, a bytearray, back to the cartridge size in place with the erased-flash value it held."""
    if _padding(data, size):
        for start in range(len(data), size, len(ERASED)):
            data += ERASED[:size - start]
    return data


def _require(condition, message):
    if not condition:
        raise BundleError(f"Malformed manifest: {message}")


def _blz_expand(data, label):
    """Expand one backward-LZ (BLZ) compressed binary, as the DS loader does."""
    if len(data) < BLZ_FOOTER_BYTES:
        raise BundleError(f"{label} has malformed compressed code")
    end, extra = struct.unpack_from("<II", data, len(data) - 8)
    header, compressed = end >> 24, end & 0xFFFFFF
    if header < BLZ_FOOTER_BYTES or header > compressed or compressed > len(data):
        raise BundleError(f"{label} has malformed compressed code")
    out = bytearray(data) + bytearray(extra)
    source, target, stop = len(data) - header, len(out), len(data) - compressed
    while target > stop:
        if source <= stop:
            raise BundleError(f"{label} has malformed compressed code")
        source -= 1
        flags = data[source]
        for _ in range(8):
            if target <= stop:
                break
            if flags & 0x80:
                source -= 2
                token = data[source + 1] << 8 | data[source] if source >= stop else 0
                length, distance = (token >> 12) + 3, (token & 0xFFF) + 3
                if source < stop or length > target - stop or target - 1 + distance >= len(out):
                    raise BundleError(f"{label} has malformed compressed code")
                for _ in range(length):
                    target -= 1
                    out[target] = out[target + distance]
            else:
                source -= 1
                if source < stop:
                    raise BundleError(f"{label} has malformed compressed code")
                target -= 1
                out[target] = data[source]
            flags = flags << 1 & 0xFF
    return bytes(out)


def _arm9_params(rom, offset, size, label):
    """Offset of the ARM9 module parameters within the ARM9 binary, or None if it has none.

    The footer after the binary gives it; without a footer, the parameters' closing magic
    must appear exactly once, word-aligned, inside the binary."""
    if offset + size + 8 <= len(rom):
        if struct.unpack_from("<I", rom, offset + size)[0] == NITRO_FOOTER:
            return struct.unpack_from("<I", rom, offset + size + 4)[0]
    stop = min(offset + size, len(rom))
    found, at = [], rom.find(NITRO_PARAMS_MAGIC, offset, stop)
    while at >= 0:
        if (at - offset) % 4 == 0 and at - offset >= PARAMS_MAGIC_AT:
            found.append(at - offset - PARAMS_MAGIC_AT)
        at = rom.find(NITRO_PARAMS_MAGIC, at + 1, stop)
    if len(found) > 1:
        raise BundleError(f"{label} has malformed compressed code")
    return found[0] if found else None


def compressed_code(rom, label):
    """Return [(name, compressed bytes, expanded bytes)] for the ARM9 binary and each compressed overlay."""
    modules = []
    try:
        offset, _, ram, size = struct.unpack_from("<IIII", rom, 0x20)
        params = _arm9_params(rom, offset, size, label)
        if params is not None:
            end = struct.unpack_from("<I", rom, offset + params + 0x14)[0] if params + 0x18 <= size else 0
            if end:
                if not 0 < end - ram <= size:
                    raise BundleError(f"{label} has malformed compressed code")
                code = rom[offset:offset + end - ram]
                modules.append(("ARM9", code, _blz_expand(code, label)))
        fat, fat_size, table, table_size = struct.unpack_from("<IIII", rom, 0x48)
        for entry in range(table, table + table_size - 31, 32):
            overlay = struct.unpack_from("<I", rom, entry)[0]
            file_id, flags = struct.unpack_from("<II", rom, entry + 24)
            if flags >> 24 & 1:
                if file_id * 8 + 8 > fat_size:
                    raise BundleError(f"{label} has malformed compressed code")
                start, stop = struct.unpack_from("<II", rom, fat + file_id * 8)
                if not start <= stop <= len(rom):
                    raise BundleError(f"{label} has malformed compressed code")
                code = rom[start:stop]
                modules.append((f"overlay {overlay}", code, _blz_expand(code, label)))
    except struct.error:
        raise BundleError(f"{label} has malformed compressed code") from None
    return modules


def source_view(rom, label="ROM"):
    """Return the bytes a patch applies to: the ROM followed by its expanded code.

    A bytearray ROM is extended in place, so a large ROM is not held twice."""
    code = b"".join(expanded for _, _, expanded in compressed_code(rom, label))
    if isinstance(rom, bytearray):
        rom += code
        return rom
    return rom + code


def load_manifest(data):
    """Parse and validate a release manifest; every later check relies on these shapes."""
    if len(data) > MAX_MANIFEST:
        raise BundleError("Malformed manifest: too large")
    try:
        manifest = json.loads(data)
    except ValueError:
        raise BundleError("Malformed manifest: not JSON") from None
    _require(isinstance(manifest, dict) and manifest.get("schema_version") == SCHEMA_VERSION
             and manifest.get("kind") == KIND, "unsupported schema")
    _require(isinstance(manifest.get("version"), str) and manifest["version"], "missing version")
    entries = manifest.get("entries")
    _require(isinstance(entries, list) and entries, "no entries")
    seen = {"variant": set(), "file": set(), "input": set(), "output": set()}
    for entry in entries:
        _require(isinstance(entry, dict) and isinstance(entry.get("variant"), str)
                 and VARIANT.fullmatch(entry["variant"]) and isinstance(entry.get("name"), str), "invalid entry")
        _require(entry.get("game_code") in CARTRIDGES and type(entry.get("revision")) is int, "invalid cartridge")
        for part, limit in (("input", bps.MAX_FILE), ("patch", bps.MAX_PATCH), ("output", bps.MAX_FILE)):
            value = entry.get(part)
            _require(isinstance(value, dict) and type(value.get("size")) is int and 0 < value["size"] <= limit
                     and isinstance(value.get("sha256"), str) and SHA256.fullmatch(value["sha256"])
                     and isinstance(value.get("crc32"), str) and CRC32.fullmatch(value["crc32"]), f"invalid {part}")
        filename = entry["patch"].get("file")
        _require(isinstance(filename, str) and PATCH_NAME.fullmatch(filename), "unsafe patch filename")
        for key, value in (("variant", entry["variant"]), ("file", filename),
                           ("input", entry["input"]["sha256"]), ("output", entry["output"]["sha256"])):
            _require(value not in seen[key], f"duplicate {key}")
            seen[key].add(value)
    _require(not seen["input"] & seen["output"], "an output is also an input")
    return manifest


def select(manifest, data, *, allow_patched=False):
    """Find an exact release digest and restore trimmed bytes in place."""
    entries = manifest["entries"]
    original = hashlib.sha256(data)
    digests = {len(data): original.hexdigest()}

    def matches(record):
        size = record["size"]
        if size not in digests:
            padding = _padding(data, size)
            digests[size] = None
            if padding is not None:
                digest = original.copy()
                for start in range(0, padding, len(ERASED)):
                    digest.update(ERASED[:padding - start])
                digests[size] = digest.hexdigest()
        return digests[size] == record["sha256"]

    for kind in ("input", "output"):
        for entry in entries:
            if matches(entry[kind]):
                if kind == "output" and not allow_patched:
                    raise BundleError(f"This ROM already has DSWT {manifest['version']} applied.")
                return entry, restore(data, entry[kind]["size"])
    info = cartridge(data)
    if info is None:
        raise BundleError("Choose a supported Pokémon DS cartridge dump.")
    supported = [entry for entry in entries if entry["game_code"] == info["game_code"]
                 and entry["revision"] == info["revision"]]
    if not supported:
        raise BundleError(f"{describe(info)} is not supported yet. Choose another dump.")
    if len(data) < HEADER_SIZE + 1 or len(data) > supported[0]["input"]["size"]:
        raise BundleError(f"{describe(info)} has an unexpected size; use a clean, decrypted dump.")
    raise BundleError(f"{describe(info)} was recognised, but this dump is modified, encrypted or damaged. "
                      "Use a clean dump of your own cartridge.")


def patch_rom(entry, source, patch):
    """Apply one entry's patch and verify every recorded digest of the patch and output.

    A bytearray source is extended in place with its expanded code, so only it and the
    target are ever ROM-sized."""
    if len(patch) != entry["patch"]["size"] or sha256(patch) != entry["patch"]["sha256"]:
        raise BundleError("The patch file does not match the manifest; download the release again.")
    if crc32_hex(source) != entry["input"]["crc32"]:
        raise BundleError("Input CRC32 does not match the manifest")
    try:
        target = bps.apply(source_view(source), patch)
    except bps.BPSError as error:
        raise BundleError(f"Patch failed: {error}") from None
    if (len(target) != entry["output"]["size"] or crc32_hex(target) != entry["output"]["crc32"]
            or sha256(target) != entry["output"]["sha256"]):
        raise BundleError("Patched output failed verification; nothing was written.")
    return target


def read_file(path, limit, label):
    """Read a regular file into one bytearray of its exact size."""
    path = Path(path)
    if path.is_symlink() or not path.is_file():
        raise BundleError(f"{label} must be a regular file")
    with path.open("rb") as handle:
        size = os.fstat(handle.fileno()).st_size
        if size > limit:
            raise BundleError(f"{label} is too large")
        data = bytearray(size)
        if handle.readinto(data) != size or handle.read(1):
            raise BundleError(f"{label} changed while it was read")
    return data


def write_new(path, data, *, numbered=False):
    """Publish a complete file atomically, retrying occupied names when requested."""
    path = Path(path)
    if path.name in ("", ".", ".."):
        raise BundleError("Choose a file name")
    if not numbered and os.path.lexists(path):
        raise BundleError(f"{path} already exists; choose a new file name")
    parent = path.parent.resolve(strict=True)
    candidate = path
    number = 0
    handle = tempfile.NamedTemporaryFile(dir=parent, suffix=".partial", delete=False)
    temporary = Path(handle.name)
    try:
        with handle:
            handle.write(data)
            handle.flush()
            os.fsync(handle.fileno())
        while True:
            try:
                if os.name == "nt":
                    os.rename(temporary, parent / candidate.name)
                else:
                    os.link(temporary, parent / candidate.name)
                break
            except FileExistsError:
                if not numbered:
                    raise BundleError(f"{candidate} appeared while patching; it was preserved") from None
                number += 1
                candidate = path.with_name(f"{path.stem} ({number}){path.suffix}")
            except OSError as error:
                raise BundleError("This folder cannot create files safely; choose a folder on a local disk") from error
    finally:
        temporary.unlink(missing_ok=True)
    if os.name != "nt":
        fd = os.open(parent, os.O_RDONLY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
    return candidate


def default_output(input_path):
    input_path = Path(input_path)
    return input_path.with_name(f"{input_path.stem} (Wonder Trade).nds")


def prepare_rom(bundle_dir, input_path, *, allow_patched=False):
    """Return verified Wonder Trade bytes for a release source or an accepted release output."""
    bundle_dir = Path(bundle_dir)
    manifest = load_manifest(read_file(bundle_dir / "manifest.json", MAX_MANIFEST, "Manifest"))
    entry, source = select(manifest, read_file(input_path, bps.MAX_FILE, "ROM"), allow_patched=allow_patched)
    if allow_patched and sha256(source) == entry["output"]["sha256"]:
        return entry, source
    patch = read_file(bundle_dir / entry["patch"]["file"], bps.MAX_PATCH, "Patch")
    return entry, patch_rom(entry, source, patch)


def patch_file(bundle_dir, input_path, output_path=None, *, numbered=False, allow_patched=False):
    """Patch one dump with a release bundle directory; return (entry, output path)."""
    entry, target = prepare_rom(bundle_dir, input_path, allow_patched=allow_patched)
    output_path = Path(output_path) if output_path else default_output(input_path)
    return entry, write_new(output_path, target, numbered=numbered)
