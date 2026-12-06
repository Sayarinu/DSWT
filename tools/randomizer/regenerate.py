#!/usr/bin/env python3
"""Move the randomizer's layout-specific data to a new build of the patched cartridges.

The randomizer edits code and tables by their offsets in the patched game, so its
offsets (gen4_offsets.ini and gen5_offsets.ini in dswt-fvx.patch), its code tweaks
(dswt/patches/*.ips and the asm they come from) and the list of patched cartridges
it opens (dswt/cartridges.txt) belong to one build. Run this for every release:

    python3 tools/randomizer/regenerate.py --previous OLD_DIR --current NEW_DIR

OLD_DIR holds the patched cartridges that the committed values describe (those
cartridges.txt lists, such as the previous release's patched dumps) and NEW_DIR
the release's patched cartridges, one per listed game code and revision. Each
value is found again in the new build by its surrounding bytes, with call and
pointer operands ignored; anything that cannot be placed exactly stops the run
and nothing is written.
"""

import argparse
import bisect
import hashlib
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import zipfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(ROOT / "scripts/port"))
sys.path.insert(0, str(ROOT / "tools/patcher-app"))
from retail_port import nds  # noqa: E402

PATCH = HERE / "patches/dswt-fvx.patch"
DSWT = HERE / "dswt"
CARTRIDGES = DSWT / "cartridges.txt"
ENTRIES = "romio/src/main/resources/com/uprfvx/romio/romentries/"
UPSTREAM_PATCHES = "romio/src/main/resources/com/uprfvx/romio/patches/"
INI_FILES = (ENTRIES + "gen4_offsets.ini", ENTRIES + "gen5_offsets.ini")

ARM9 = "arm9"
ITCM = 0x01FF8000
RAM_END = 0x02400000
BSS_REACH = 0x800  # how far below a RAM address a code literal may point and still name it
BSS_SPAN = 0x10000  # how far apart two literals around a RAM address may be and still measure its move
WINDOWS = (32, 64, 128, 256, 512, 1024)
MIN_ANCHOR = 8
AMBIGUOUS = 2  # matches that make a window useless
THUMB_CALL_HIGH = 0xF000  # first half of BL and BLX
THUMB_CALL_LOW = 0xE800  # second half of BLX; BL also has bit 12 set
THUMB_LDR_PC = 0x4800
ARM_LDR_PC = 0x059F0000
GEN4 = 4

# Keys whose values are offsets into a code module: ARM9, or the overlay a key names.
# HMMovesForgettableFunctionOffsets lists the battle overlay first, then ARM9.
GEN4_KEYS = {
    "HiddenItemTableOffset": ARM9, "MapTableARM9Offset": ARM9, "CatchingTutorialOpponentMonOffset": ARM9,
    "FossilTableOffset": "FossilTableOvlNumber", "RoamingPokemonFunctionStartOffset": ARM9,
    "ProgressiveShopSizeOffset": ARM9, "ProgressiveShopPointerOffset": ARM9, "SpecialShopsPointerOffset": ARM9,
    "TMMovesReusableFunctionOffset": ARM9, "TypeEffectivenessOffset": "BattleOvlNumber",
    "StarterPokemonOffset": "StarterPokemonOvlNumber",
}
GEN4_HM_OVERLAY = {"DP": 9, "Plat": 13, "HGSS": 8}
# Keys the randomizer reads for only some game types; elsewhere they are inherited and unused.
ONLY_FOR = {"RoamingPokemonFunctionStartOffset": {"DP"}, "ShopPointerTableOffset": {"BW1"},
            "ShopSizeTableOffset": {"BW1"}}
GEN5_KEYS = {
    "HMMovesForgettableFunctionOffset": ARM9, "MoveTutorDataOffset": "MoveTutorOvlNumber",
    "ShedinjaSpeciesOffset": ARM9, "ShopPointerTableOffset": "ShopItemOvlNumber",
    "ShopSizeTableOffset": "ShopItemOvlNumber", "TypeEffectivenessOffset": "BattleOvlNumber",
}
# Tweaks that patch a code module rather than a script or data file.
CODE_TWEAKS = {"FastestTextTweak": ARM9, "NewIndexToMusicTweak": ARM9, "NewRoamerSubroutineTweak": ARM9,
               "NewCatchingTutorialSubroutineTweak": ARM9, "ShedinjaEvolutionTweak": ARM9,
               "NewIndexToMusicOvlTweak": "overlay", "ShedinjaEvolutionOvlTweak": "overlay"}
HEX = re.compile(r"0x[0-9A-Fa-f]+")


class RegenerateError(ValueError):
    pass


def u16(data, at):
    return struct.unpack_from("<H", data, at)[0]


def u32(data, at):
    return struct.unpack_from("<I", data, at)[0]


def thumb_call(data, at, address):
    """(target, exchanges) of the Thumb BL or BLX at data[at], or None."""
    if at + 4 > len(data):
        return None
    high, low = u16(data, at), u16(data, at + 2)
    if high & 0xF800 != THUMB_CALL_HIGH or low & THUMB_CALL_LOW != THUMB_CALL_LOW:
        return None
    offset = (high & 0x7FF) << 12 | (low & 0x7FF) << 1
    if offset & 0x400000:
        offset -= 0x800000
    exchanges = low & 0xF800 == THUMB_CALL_LOW
    target = address + 4 + offset
    return (target & ~3 if exchanges else target), exchanges


def encode_thumb_call(address, target, exchanges):
    offset = target - ((address + 4) & ~3 if exchanges else address + 4)
    if not -(1 << 22) <= offset < (1 << 22) or offset % (4 if exchanges else 2):
        raise RegenerateError(f"A call from {address:#x} cannot reach {target:#x}")
    return struct.pack("<HH", THUMB_CALL_HIGH | (offset >> 12 & 0x7FF),
                       (THUMB_CALL_LOW if exchanges else 0xF800) | (offset >> 1 & 0x7FF))


class Module:
    """One loaded code module: its RAM address and bytes, with call and pointer operands masked."""

    def __init__(self, ram, data):
        self.ram, self.data = ram, bytes(data)
        mask = bytearray(len(data))
        for at in range(0, len(data) - 3, 2):
            if thumb_call(data, at, 0):
                mask[at:at + 4] = b"\1\1\1\1"
        for at in range(0, len(data) - 3, 4):
            if ITCM <= u32(data, at) < RAM_END:
                mask[at:at + 4] = b"\1\1\1\1"
        self.mask = bytes(mask)
        self._words = None

    def words(self):
        """Sorted (value, offset) of every aligned word that points into ARM9 RAM."""
        if self._words is None:
            self._words = sorted((u32(self.data, at), at) for at in range(0, len(self.data) - 3, 4)
                                 if ITCM <= u32(self.data, at) < RAM_END)
        return self._words


def _runs(mask, start, stop):
    """Unmasked (start, stop) runs inside [start, stop)."""
    runs, at = [], start
    while at < stop:
        while at < stop and mask[at]:
            at += 1
        begin = at
        while at < stop and not mask[at]:
            at += 1
        if at > begin:
            runs.append((begin, at))
    return runs


def locate(old, new, offset, limit=None):
    """Where offset in the old module lies in the new one, by its unique surrounding bytes."""
    if old.data == new.data:
        return offset
    limit = len(old.data) if limit is None else limit
    for size in WINDOWS:
        for start in (offset - size // 2, offset, offset - size + 4):
            start = max(0, min(start, limit - size))
            stop = min(limit, start + size)
            if not start <= offset < stop:
                continue
            runs = _runs(old.mask, start, stop)
            if not runs:
                continue
            anchor = max(runs, key=lambda run: run[1] - run[0])
            if anchor[1] - anchor[0] < MIN_ANCHOR:
                continue
            needle = old.data[anchor[0]:anchor[1]]
            hits, at = set(), new.data.find(needle)
            while at >= 0 and len(hits) < AMBIGUOUS:
                base = at - (anchor[0] - start)
                if (base - start) % 2 == 0 and base >= 0 and base + (stop - start) <= len(new.data) and all(
                        old.data[a:b] == new.data[base + a - start:base + b - start] for a, b in runs):
                    hits.add(base)
                at = new.data.find(needle, at + 1)
            if len(hits) == 1:
                return offset + hits.pop() - start
    raise RegenerateError(f"Cannot find offset {offset:#x} of the module at {old.ram:#x} in the new build")


class Layout:
    """How one cartridge's code moved between two builds."""

    def __init__(self, old_rom, new_rom, extension=0):
        self.old = {key: Module(*value) for key, value in nds.modules(old_rom).items()}
        self.new = {key: Module(*value) for key, value in nds.modules(new_rom).items()}
        self.extension = extension
        self.tweaks = []  # (module, old IPS, new IPS) in the order the randomizer applies them
        self.static_end = {}
        self.itcm_size = {}
        for name, build in (("old", self.old), ("new", self.new)):
            ram, arm9 = build[ARM9].ram, build[ARM9].data
            params = nds.module_params(arm9)
            table, autoload = u32(arm9, params) - ram, u32(arm9, params + 8) - ram
            destination, size = u32(arm9, table), u32(arm9, table + 4)
            if destination != ITCM:
                raise RegenerateError("The first ARM9 autoload is not ITCM")
            self.static_end[name], self.itcm_size[name] = autoload, size

    def _itcm_end(self, name):
        return self.static_end[name] + self.itcm_size[name]

    def unchanged(self, module):
        return self.old[module].data == self.new[module].data and (
            module != ARM9 or self.itcm_size["old"] == self.itcm_size["new"])

    def offset(self, module, offset):
        """Move an offset into an ARM9 or overlay image."""
        if self.unchanged(module):
            return offset
        if module != ARM9:
            return locate(self.old[module], self.new[module], offset)
        old_end = self._itcm_end("old")
        if old_end <= offset < old_end + self.extension:  # the randomizer's ARM9 extension
            return offset - old_end + self._itcm_end("new")
        if offset == self.static_end["old"]:
            return self.static_end["new"]
        if offset < self.static_end["old"]:
            return locate(self.old[ARM9], self.new[ARM9], offset, self.static_end["old"])
        if offset < old_end:
            moved = locate(self.old[ARM9], self.new[ARM9], offset)
            if not self.static_end["new"] <= moved < self._itcm_end("new"):
                raise RegenerateError(f"ITCM offset {offset:#x} left ITCM")
            return moved
        raise RegenerateError(f"ARM9 offset {offset:#x} is past the code the randomizer edits")

    def address(self, module, address):
        """Move a RAM address that code in a module refers to."""
        thumb, address = address & 1, address & ~1
        if self.unchanged(module) and self.unchanged(ARM9):
            return address | thumb
        if module != ARM9:
            old = self.old[module]
            if old.ram <= address < old.ram + len(old.data):
                return self.new[module].ram + self.offset(module, address - old.ram) | thumb
        ram = self.old[ARM9].ram
        if ITCM <= address < ram:
            inside = address - ITCM
            if inside < self.itcm_size["old"]:
                moved = self.offset(ARM9, self.static_end["old"] + inside) - self.static_end["new"]
            elif inside < self.itcm_size["old"] + self.extension:
                moved = inside - self.itcm_size["old"] + self.itcm_size["new"]
            else:
                raise RegenerateError(f"ITCM address {address:#x} is past the randomizer's extension")
            return ITCM + moved | thumb
        if ram <= address <= ram + self.static_end["old"]:
            return self.new[ARM9].ram + self.offset(ARM9, address - ram) | thumb
        if address < RAM_END:
            return self._bss(address) | thumb
        raise RegenerateError(f"Address {address:#x} is outside ARM9 RAM")

    def _shift(self, value):
        """How far the RAM address one code literal value holds moved, or None if its uses disagree."""
        old, new = self.old[ARM9], self.new[ARM9]
        words = old.words()
        moved = set()
        for _, at in words[bisect.bisect_left(words, (value, 0)):bisect.bisect_right(words, (value, len(old.data)))]:
            if at >= self.static_end["old"]:
                continue
            try:
                there = locate(old, new, at, self.static_end["old"])
            except RegenerateError:
                continue
            moved.add(u32(new.data, there) - value)
        return moved.pop() if len(moved) == 1 else None

    def _bss(self, address):
        """Move a RAM address outside the static code by the code literals that point near it.

        A literal at or just below the address names the same object; otherwise the nearest
        placeable literals on both sides must agree on how far that part of RAM moved."""
        words = self.old[ARM9].words()
        values = sorted({value for value, _ in words if abs(value - address) <= BSS_SPAN})
        below = [(value, self._shift(value)) for value in reversed(values) if value <= address]
        above = [(value, self._shift(value)) for value in values if value > address]
        below = next(((value, shift) for value, shift in below if shift is not None), None)
        above = next(((value, shift) for value, shift in above if shift is not None), None)
        if below and address - below[0] <= BSS_REACH:
            return address + below[1]
        if below and above and below[1] == above[1]:
            return address + below[1]
        raise RegenerateError(f"Cannot tell where RAM address {address:#x} moved")

    def tweaked(self, name):
        """The ARM9 image as the randomizer edits it: extended, with the code tweaks applied."""
        image = bytearray(self.__dict__[name][ARM9].data)
        end = self._itcm_end(name)
        image[end:end] = bytes(self.extension)
        for module, old, new in self.tweaks:
            if module == ARM9:
                apply_ips(image, old if name == "old" else new)
        return bytes(image)

    def prefix(self, pattern):
        """The bytes that now begin where a search pattern first matched, or None if it never did."""
        images = {ARM9: (self.tweaked("old"), self.tweaked("new"))}
        images.update((key, (self.old[key].data, self.new[key].data)) for key in self.old if key != ARM9)
        for key, (old, new) in images.items():
            at = old.find(pattern)
            if at < 0:
                continue
            moved = self.offset(key, at)
            found = new[moved:moved + len(pattern)]
            if new.find(found) != moved:
                raise RegenerateError(f"Pattern {pattern.hex().upper()} no longer finds its place first")
            return found
        return None


def ips_records(data):
    if data[:5] != b"PATCH":
        raise RegenerateError("Not an IPS patch")
    records, at = [], 5
    while data[at:at + 3] != b"EOF":
        offset, size = int.from_bytes(data[at:at + 3], "big"), int.from_bytes(data[at + 3:at + 5], "big")
        at += 5
        if size:
            records.append((offset, data[at:at + size], None))
            at += size
        else:
            records.append((offset, None, data[at:at + 3]))
            at += 3
    return records, data[at + 3:]


def apply_ips(image, data):
    records, _ = ips_records(data)
    for offset, payload, run in records:
        payload = payload if payload is not None else run[2:] * int.from_bytes(run[:2], "big")
        if offset + len(payload) > len(image):
            image.extend(bytes(offset + len(payload) - len(image)))
        image[offset:offset + len(payload)] = payload


def ips_bytes(records, tail):
    out = bytearray(b"PATCH")
    for offset, payload, run in records:
        if not 0 <= offset < 1 << 24:
            raise RegenerateError(f"IPS offset {offset:#x} does not fit")
        out += offset.to_bytes(3, "big")
        out += len(payload).to_bytes(2, "big") + payload if payload is not None else b"\0\0" + run
    return bytes(out + b"EOF" + tail)


def _literals(payload, address):
    """Offsets in a payload of words its Thumb or ARM PC-relative loads read."""
    found = set()
    for at in range(0, len(payload) - 1, 2):
        half = u16(payload, at)
        if half & 0xF800 == THUMB_LDR_PC:  # ldr rN, [pc, #imm]
            found.add(((address + at + 4) & ~3) + (half & 0xFF) * 4 - address)
    for at in range(0, len(payload) - 3, 4):
        word = u32(payload, at)
        if word & 0x0FFF0000 == ARM_LDR_PC and (address + at) % 4 == 0:
            found.add(address + at + 8 + (word & 0xFFF) - address)
    return {at for at in found if 0 <= at <= len(payload) - 4 and (address + at) % 4 == 0}


def _ram(layout, module, offset, name):
    """The RAM address that runs the byte at an image offset."""
    if module != ARM9:
        return layout.__dict__[name][module].ram + offset
    if offset < layout.static_end[name]:
        return layout.__dict__[name][ARM9].ram + offset
    return ITCM + offset - layout.static_end[name]


def relocate_ips(layout, module, data):
    """Move an IPS tweak's records and the calls and literals in its code."""
    records, tail = ips_records(data)
    moved = []
    for offset, payload, run in records:
        new_offset = layout.offset(module, offset)
        if payload is None:
            moved.append((new_offset, None, run))
            continue
        old_at, new_at = _ram(layout, module, offset, "old"), _ram(layout, module, new_offset, "new")
        out = bytearray(payload)
        literals = _literals(payload, old_at)
        skip = set()
        for at in sorted(literals):
            skip.update(range(at, at + 4))
            value = u32(payload, at)
            if ITCM <= value & ~1 < RAM_END:
                struct.pack_into("<I", out, at, layout.address(module, value))
        for at in range((old_at & 1), len(payload) - 3, 2):
            if skip & {at, at + 2}:
                continue
            call = thumb_call(payload, at, old_at + at)
            if call:
                target, exchanges = call
                out[at:at + 4] = encode_thumb_call(new_at + at, layout.address(module, target), exchanges)
                skip.update(range(at, at + 4))
        moved.append((new_offset, bytes(out), None))
    return ips_bytes(moved, tail)


def relocate_asm(layout, module, text):
    """Move the addresses an asm source names, as relocate_ips moves its bytes.

    Each .open block patches its own file, so an overlay's block moves with that overlay."""
    default = module

    def replace(match):
        value = int(match.group(0), 16)
        if not ITCM <= value < RAM_END:
            return match.group(0)
        moved = layout.address(module, value)
        if moved == value:
            return match.group(0)
        digits = len(match.group(0)) - 2
        text = f"{moved:0{digits}X}" if match.group(0)[2:].isupper() or match.group(0)[2:].isdigit() else f"{moved:0{digits}x}"
        return "0x" + text

    lines = []
    for line in text.splitlines(keepends=True):
        code, sep, comment = line.partition(";")
        if re.match(r"\s*ITCM_OLD_SIZE\s+equ\s", code):
            size = int(HEX.search(code).group(0), 16) + layout.itcm_size["new"] - layout.itcm_size["old"]
            code = HEX.sub(f"0x{size:X}", code, count=1)
        elif code.lstrip().startswith(".open"):
            overlay = re.search(r'_ovl(\d+)"', code)
            module = int(overlay.group(1)) if overlay else default
        else:
            code = HEX.sub(replace, code)
        lines.append(code + sep + comment)
    return "".join(lines)


# -- gen4_offsets.ini and gen5_offsets.ini ------------------------------------

class Ini:
    """The sections of an offsets file, keeping every line so it can be written back unchanged."""

    def __init__(self, text, by_code):
        self.lines = text.splitlines(keepends=True)
        self.by_code = by_code
        self.sections = []  # (name, first line, end line)
        for number, line in enumerate(self.lines):
            if line.startswith("["):
                if self.sections:
                    self.sections[-1][2] = number
                self.sections.append([line.strip()[1:-1], number + 1, len(self.lines)])

    def own(self, section, key):
        """Line numbers of a section's own lines for a key."""
        _, first, end = section
        return [n for n in range(first, end) if self.lines[n].split("=", 1)[0].strip() == key]

    def raw(self, section, key):
        lines = self.own(section, key)
        return self.lines[lines[-1]].split("=", 1)[1].split("//")[0].strip() if lines else None

    def parent(self, section):
        source = self.raw(section, "CopyFrom")
        if source is None:
            return None
        index = self.sections.index(section)
        for other in self.sections[:index]:
            name = self.raw(other, "Game") if self.by_code else other[0]
            if name is not None and name.lower() == source.lower():
                return other
        raise RegenerateError(f"{section[0]} copies from unknown {source}")

    def value(self, section, key):
        """A key's value with CopyFrom inheritance, and the section that sets it."""
        while section is not None:
            raw = self.raw(section, key)
            if raw is not None:
                return raw, section
            section = self.parent(section)
        return None, None

    def roamers(self, section):
        while section is not None:
            lines = self.own(section, "RoamingPokemon{}")
            if lines:
                return lines, section
            if self.raw(section, "CopyRoamingPokemon") != "1":
                return [], None
            section = self.parent(section)
        return [], None

    def text(self):
        return "".join(self.lines)


def _hex(value, original):
    return original if int(original, 16) == value else f"0x{value:x}"


def _module(ini, section, kind):
    if kind == ARM9:
        return ARM9
    number, _ = ini.value(section, kind)
    return ARM9 if number is None else int(number, 0)


def _relocate_list(text, move):
    items = [item.strip() for item in text.strip()[1:-1].split(",")]
    moved = [_hex(move(index, int(item, 16)), item) for index, item in enumerate(items)]
    return text if moved == items else "[" + ", ".join(moved) + "]"


def regenerate_ini(ini, layouts, gen):
    """Rewrite each listed cartridge's code offsets; add an own line where inheritance would now be wrong."""
    keys = GEN4_KEYS if gen == GEN4 else GEN5_KEYS
    planned = {}  # (section name, key) -> new raw value
    own_roamers = {}  # section end -> roaming Pokémon lines it now needs of its own
    original = list(ini.lines)
    for section in ini.sections:
        layout = layouts.get(cartridge(ini, section))
        if layout is None:
            continue
        rom_type = ini.value(section, "Type")[0]
        wanted = {}
        for key, kind in keys.items():
            raw, _ = ini.value(section, key)
            if raw is None or int(raw, 0) == 0:
                continue
            if rom_type not in ONLY_FOR.get(key, {rom_type}):
                wanted[key] = raw  # unused here: keep the value even when the section it copies from moves
                continue
            wanted[key] = _hex(layout.offset(_module(ini, section, kind), int(raw, 16)), raw)
        if gen == GEN4:
            raw, _ = ini.value(section, "HMMovesForgettableFunctionOffsets")
            if raw:
                wanted["HMMovesForgettableFunctionOffsets"] = _relocate_list(
                    raw, lambda index, value: layout.offset(GEN4_HM_OVERLAY[rom_type] if index == 0 else ARM9, value))
        for key in sorted({line.split("=", 1)[0].strip() for line in ini.lines if line.split("=", 1)[0].strip().endswith("Prefix")}):
            raw, _ = ini.value(section, key)
            if raw:
                found = layout.prefix(bytes.fromhex(raw))
                if found is not None and found != bytes.fromhex(raw):
                    wanted[key] = found.hex().upper()
        for key, value in wanted.items():
            planned[(section[0], key)] = value
        roamers, owner = ini.roamers(section)
        if roamers:
            moved = [_relocate_roamer(original[n], layout) for n in roamers]
            if owner is not section and moved != [ini.lines[n] for n in roamers]:
                # Ini.roamers follows only a section's own CopyRoamingPokemon=1: turn it off and
                # list this cartridge's roamers itself.
                ini.lines[ini.own(section, "CopyRoamingPokemon")[-1]] = "CopyRoamingPokemon=0\n"
                own_roamers[section[2]] = moved
            if owner is section:
                for n, line in zip(roamers, moved):
                    ini.lines[n] = line
    _apply(ini, planned, own_roamers)


def _relocate_roamer(line, layout):
    def entries(match):
        return match.group(1) + _relocate_list(
            match.group(2), lambda index, value: layout.offset(ARM9, value)) if ":" not in match.group(2) else match.group(0)
    return re.sub(r"((?:Species|Level)=)(\[[^\]]*\])", entries, line)


def _apply(ini, planned, additions=None):
    """Write planned values, in file order so a child sees its parent's new value."""
    additions = {end: list(lines) for end, lines in (additions or {}).items()}
    for section in ini.sections:
        for (name, key), value in planned.items():
            if name != section[0]:
                continue
            own = ini.own(section, key)
            if own:
                line = ini.lines[own[-1]]
                head, rest = line.split("=", 1)
                comment = rest[len(rest.split("//")[0].rstrip()):] if "//" in rest else rest[len(rest.rstrip()):]
                ini.lines[own[-1]] = f"{head}={value}{comment}"
            elif ini.value(section, key)[0] != value:
                additions.setdefault(section[2], []).append(f"{key}={value}\n")
    for end in sorted(additions, reverse=True):
        at = end
        while at > 0 and not ini.lines[at - 1].strip():
            at -= 1
        ini.lines[at:at] = additions[end]
    ini.__init__(ini.text(), ini.by_code)


# -- dswt-fvx.patch -----------------------------------------------------------

def split_patch(text):
    """{path: file diff} in order."""
    parts = re.split(r"(?m)^(?=diff --git )", text)
    files = {}
    for part in parts:
        if part:
            files[re.match(r"diff --git a/(\S+)", part).group(1)] = part
    return files


def apply_file_diff(original, diff, path):
    with tempfile.TemporaryDirectory() as temp:
        target = Path(temp) / path
        target.parent.mkdir(parents=True)
        target.write_bytes(original)
        result = subprocess.run(["git", "apply", "--no-index", "--whitespace=nowarn"], input=diff.encode(), cwd=temp,
                                capture_output=True, env={**os.environ, "GIT_CEILING_DIRECTORIES": temp})
        if result.returncode:
            raise RegenerateError(f"dswt-fvx.patch no longer applies to {path}: {result.stderr.decode().strip()}")
        return target.read_bytes()


def file_diff(original, changed, path):
    with tempfile.TemporaryDirectory() as temp:
        (Path(temp) / "a").write_bytes(original)
        (Path(temp) / "b").write_bytes(changed)
        result = subprocess.run(["git", "diff", "--no-index", "--full-index", "a", "b"], cwd=temp, capture_output=True)
    lines = result.stdout.decode().splitlines(keepends=True)
    index = next(line for line in lines if line.startswith("index "))
    old, new = index.split()[1].split("..")
    return (f"diff --git a/{path} b/{path}\nindex {old[:7]}..{new[:7]} 100644\n--- a/{path}\n+++ b/{path}\n"
            + "".join(lines[4:]))


def upstream_files(source):
    """Read the pinned FVX source's offsets files and IPS tweaks."""
    import build_randomizer
    with tempfile.TemporaryDirectory() as temp:
        if source is None:
            source = Path(temp) / "fvx-source.zip"
            import urllib.request
            urllib.request.urlretrieve(
                f"https://codeload.github.com/upr-fvx/universal-pokemon-randomizer-fvx/zip/{build_randomizer.REVISION}", source)
        data = Path(source).read_bytes()
    if hashlib.sha256(data).hexdigest() != build_randomizer.SOURCE_SHA256:
        raise RegenerateError("FVX source checksum mismatch")
    prefix = f"universal-pokemon-randomizer-fvx-{build_randomizer.REVISION}/"
    with zipfile.ZipFile(__import__("io").BytesIO(data)) as archive:
        return {name[len(prefix):]: archive.read(name) for name in archive.namelist()
                if name.startswith(prefix) and (name.endswith(".ini") and ENTRIES in name or
                                                 name.endswith(".ips") and UPSTREAM_PATCHES in name)}


# -- cartridges ---------------------------------------------------------------

def header(rom):
    return rom[12:16].decode("ascii", "replace"), rom[30]


def scan(directories):
    """{sha256: (path, header)} of every .nds file under the directories."""
    found = {}
    for directory in directories:
        for path in sorted(Path(directory).rglob("*.nds")):
            digest = hashlib.sha256()
            with path.open("rb") as stream:
                first = stream.read(1 << 22)
                chunk = first
                while chunk:
                    digest.update(chunk)
                    chunk = stream.read(1 << 22)
            found[digest.hexdigest()] = (path, header(first))
    return found


def pair(listed, previous, current):
    """{(game code, revision): (previous path, current path, current sha256)} for every listed cartridge."""
    pairs = {}
    for line in listed:
        code, revision, digest = line.split()
        if digest not in previous:
            raise RegenerateError(f"No previous patched {code} revision {revision} matches cartridges.txt")
        matches = [(sha, path) for sha, (path, found) in current.items() if found == (code, int(revision))]
        if len(matches) != 1:
            raise RegenerateError(f"Need exactly one current patched {code} revision {revision}, found {len(matches)}")
        pairs[(code, int(revision))] = (previous[digest][0], matches[0][1], matches[0][0])
    return pairs


def cartridge(ini, section):
    version = ini.raw(section, "Version")
    return ini.raw(section, "Game"), int(version, 0) if version else None


def extension_sizes(inis, cartridges):
    """{cartridge: bytes the randomizer adds to its ARM9 for tweaks and moved data}."""
    sizes = {}
    for ini in inis:
        for section in ini.sections:
            key = cartridge(ini, section)
            if key in cartridges:
                sizes[key] = max(sizes.get(key, 0), sum(int(ini.value(section, name)[0] or "0", 0) for name in
                                                         ("Arm9PatchExtensionSize", "Arm9RepointExtensionSize")))
    return sizes


def read_asm(name):
    path = DSWT / "asm" / f"{name}.asm"
    return path.read_text() if path.exists() else None


def relocate_tweaks(inis, layouts, read, read_asm=read_asm, warn=print):
    """Move every code tweak a listed cartridge uses: ({name: IPS}, {name: asm}).

    A tweak is written for the layout of the section that names it. When sections that name
    the same tweak now need different code, each later one gets its own copy, named after its
    game code and revision, and its line is changed to name it. Cartridges that only inherit
    a tweak share that result; where it does not fit them it was already wrong for them, so
    they get a warning instead of their own copy."""
    tweaks, asm, inherited = {}, {}, {}
    for ini in inis:
        for section in ini.sections:
            layout = layouts.get(cartridge(ini, section))
            if layout is None:
                continue
            for tweak, kind in CODE_TWEAKS.items():
                name, _ = ini.value(section, tweak)
                if not name:
                    continue
                module = ARM9 if kind == ARM9 else int(re.search(r"_ovl(\d+)_", name).group(1))
                data = read(name)
                names = ini.own(section, tweak)
                try:
                    moved = relocate_ips(layout, module, data)
                except RegenerateError as error:
                    if names:
                        raise RegenerateError(f"{section[0]}, {name}: {error}") from None
                    warn(f"{section[0]} inherits {name}, which does not fit it: {error}")
                    continue
                layout.tweaks.append((module, data, moved))
                if not names:
                    inherited.setdefault(name, []).append((section[0], moved))
                    continue
                source = name
                if tweaks.setdefault(name, moved) != moved:
                    code, revision = cartridge(ini, section)
                    name = f"{source}_{code.lower()}{revision}"
                    if tweaks.setdefault(name, moved) != moved:
                        raise RegenerateError(f"{section[0]} names {name}, which now needs different code")
                    line = names[-1]
                    ini.lines[line] = ini.lines[line].replace(source, name, 1)
                    warn(f"{section[0]} now needs its own {name}")
                text = read_asm(source)
                if text is not None:
                    try:
                        asm[name] = relocate_asm(layout, module, text)
                    except RegenerateError as error:
                        raise RegenerateError(f"{section[0]}, {name}.asm: {error}") from None
    for name, uses in inherited.items():
        if name not in tweaks:
            raise RegenerateError(f"No listed cartridge names {name}, so its layout is unknown")
        for section, moved in uses:
            if moved != tweaks[name]:
                warn(f"{section} inherits {name}, which does not fit it")
    return tweaks, asm


def regenerate(previous_dirs, current_dirs, source=None, log=print):
    listed = CARTRIDGES.read_text().splitlines()
    pairs = pair(listed, scan(previous_dirs), scan(current_dirs))
    patch_text = PATCH.read_text()
    files = split_patch(patch_text)
    upstream = upstream_files(source)
    inis = {}
    for path in INI_FILES:
        text = apply_file_diff(upstream[path], files[path], path).decode()
        inis[path] = Ini(text, by_code=path.endswith("gen5_offsets.ini"))
    extensions = extension_sizes(inis.values(), pairs)
    layouts = {}
    for key, (old, new, _) in pairs.items():
        log(f"Comparing {key[0]} revision {key[1]}")
        layouts[key] = Layout(old.read_bytes(), new.read_bytes(), extensions.get(key, 0))

    def read(name):
        own = DSWT / "patches" / f"{name}.ips"
        return own.read_bytes() if own.exists() else upstream[f"{UPSTREAM_PATCHES}{name}.ips"]

    tweaks, asm = relocate_tweaks(inis.values(), layouts, read, warn=log)
    for path, ini in inis.items():
        regenerate_ini(ini, layouts, 4 if "gen4" in path else 5)

    writes = {}
    for name, data in tweaks.items():
        own = DSWT / "patches" / f"{name}.ips"
        original = own.read_bytes() if own.exists() else upstream.get(f"{UPSTREAM_PATCHES}{name}.ips")
        if data != original:
            writes[own] = data
    for name, text in asm.items():
        writes[DSWT / "asm" / f"{name}.asm"] = text.encode()
    for path in writes:
        path.parent.mkdir(parents=True, exist_ok=True)
    for path, ini in inis.items():
        files[path] = file_diff(upstream[path], ini.text().encode(), path)
    writes[PATCH] = "".join(files.values()).encode()
    writes[CARTRIDGES] = "".join(f"{code} {revision} {pairs[(code, int(revision))][2]}\n"
                                 for code, revision, _ in (line.split() for line in listed)).encode()
    changed = []
    for path, data in writes.items():
        if not path.exists() or path.read_bytes() != data:
            path.write_bytes(data)
            changed.append(path.relative_to(ROOT).as_posix())
    return changed


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--previous", action="append", required=True, type=Path,
                        help="a folder holding the patched cartridges cartridges.txt lists")
    parser.add_argument("--current", action="append", required=True, type=Path,
                        help="a folder holding this release's patched cartridges")
    parser.add_argument("--source", type=Path, help="the pinned FVX source archive, instead of downloading it")
    args = parser.parse_args(argv)
    try:
        changed = regenerate(args.previous, args.current, args.source, log=lambda text: print(text, file=sys.stderr))
    except (OSError, RegenerateError, nds.RomError) as error:
        print(f"regenerate failed: {error}", file=sys.stderr)
        return 1
    print("\n".join(changed) if changed else "Already up to date")
    return 0


if __name__ == "__main__":
    sys.exit(main())
