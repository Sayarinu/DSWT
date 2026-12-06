import random
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import regenerate  # noqa: E402

RAM = 0x02000000
ITCM_SIZE = 0x40
BSS = 0x02180000


def bl(at, target):
    return regenerate.encode_thumb_call(at, target, False)


def arm9(code, bss=BSS):
    """An ARM9 image: code, a literal to a BSS variable, module parameters, ITCM, then the autoload list."""
    static = bytearray(code) + struct.pack("<I", bss)
    params = len(static)
    static += bytes(36)
    autoload = len(static)
    image = static + bytes(range(ITCM_SIZE))
    table = len(image)
    image += struct.pack("<III", regenerate.ITCM, ITCM_SIZE, 0)
    struct.pack_into("<III", image, params, RAM + table, RAM + table + 12, RAM + autoload)
    struct.pack_into("<II", image, params + 0x1C, 0xDEC00621, 0x2106C0DE)
    return bytes(image)


def rom(image):
    data = bytearray(0x4000)
    struct.pack_into("<4I", data, 0x20, len(data), RAM, RAM, len(image))
    return bytes(data + image)


def build(gap, seed=1):
    """Code with a function at 0x100 that calls one at 0x180, with gap bytes inserted before both."""
    rng = random.Random(seed)
    code = bytearray(rng.randbytes(0x200))
    for at in range(0, len(code), 4):  # keep random words from looking like pointers or calls
        code[at + 3] &= 0x7F
        code[at + 1] &= 0x7F
    code[0x100:0x104] = bl(RAM + 0x100, RAM + 0x180)
    code = code[:0x80] + bytes(range(0x30, 0x30 + gap)) + code[0x80:]
    code[0x100 + gap:0x104 + gap] = bl(RAM + 0x100 + gap, RAM + 0x180 + gap)
    return code


class RelocationTests(unittest.TestCase):
    def setUp(self):
        self.old, self.new = build(0), build(0x24)
        self.layout = regenerate.Layout(rom(arm9(self.old)), rom(arm9(self.new, BSS + 0x20)), extension=0x10)

    def test_offsets_follow_their_surrounding_bytes_past_changed_calls(self):
        self.assertEqual(self.layout.offset("arm9", 0x10), 0x10)
        self.assertEqual(self.layout.offset("arm9", 0x102), 0x126)
        self.assertEqual(self.layout.offset("arm9", 0x1F0), 0x214)

    def test_addresses_cover_code_itcm_the_extension_and_bss(self):
        self.assertEqual(self.layout.address("arm9", RAM + 0x181), RAM + 0x1A5)
        self.assertEqual(self.layout.address("arm9", regenerate.ITCM + 4), regenerate.ITCM + 4)
        self.assertEqual(self.layout.address("arm9", regenerate.ITCM + ITCM_SIZE + 8), regenerate.ITCM + ITCM_SIZE + 8)
        self.assertEqual(self.layout.address("arm9", BSS + 0x10), BSS + 0x30)
        self.assertEqual(self.layout.offset("arm9", len(arm9(self.old)) - 12 + 2),
                         len(arm9(self.new, BSS + 0x20)) - 12 + 2)

    def test_ips_records_move_with_their_calls_and_literals(self):
        payload = bl(RAM + 0x140, RAM + 0x180) + b"\x01\x48\x00\x00" + struct.pack("<II", 0, BSS + 4)
        ips = regenerate.ips_bytes([(0x140, payload, None), (0x1F0, None, b"\0\4\xAA")], b"")
        moved, _ = regenerate.ips_records(regenerate.relocate_ips(self.layout, "arm9", ips))
        (offset, data, _), (run_offset, _, run) = moved
        self.assertEqual((offset, run_offset, run), (0x164, 0x214, b"\0\4\xAA"))
        self.assertEqual(data[:4], bl(RAM + 0x164, RAM + 0x1A4))
        self.assertEqual(struct.unpack_from("<I", data, 12)[0], BSS + 0x24)

    def test_asm_addresses_move_like_the_bytes(self):
        text = "    .open \"a.bin\", 0x02000000\nHOOK equ 0x02000140 ; 0x02000140 stays in comments\n    ldr r0,=#0x02180004\n"
        self.assertEqual(regenerate.relocate_asm(self.layout, "arm9", text),
                         "    .open \"a.bin\", 0x02000000\nHOOK equ 0x02000164 ; 0x02000140 stays in comments\n"
                         "    ldr r0,=#0x02180024\n")

    def test_asm_addresses_move_with_the_module_their_open_block_patches(self):
        class Shifts:
            itcm_size = {"old": 0, "new": 0}

            def address(self, module, value):
                return value + {"arm9": 0x100, 36: 0x10}[module]

        text = ("    .open \"w2_ovl36\", \"w2_ovl36_fix\", 0x021A9700\nHOOK equ 0x021F089E\n    .close\n"
                "    .open \"w2.bin\", \"w2_fix.bin\", 0x02004000\nSUB equ 0x020C6840\n")
        self.assertEqual(regenerate.relocate_asm(Shifts(), "arm9", text),
                         "    .open \"w2_ovl36\", \"w2_ovl36_fix\", 0x021A9700\nHOOK equ 0x021F08AE\n    .close\n"
                         "    .open \"w2.bin\", \"w2_fix.bin\", 0x02004000\nSUB equ 0x020C6940\n")

    def test_unplaceable_offsets_stop_the_run(self):
        layout = regenerate.Layout(rom(arm9(self.old)), rom(arm9(build(0x24, seed=2))))
        with self.assertRaises(regenerate.RegenerateError):
            layout.offset("arm9", 0x102)


INI = """[Diamond (U)]
Game=ADAE
Type=DP
Version=5
HiddenItemTableOffset=0x102
RoamingPokemonFunctionStartOffset=0x120
HMMovesForgettableFunctionOffsets=[0x0, 0x10]
RoamingPokemon{}={Species=[0x1F0], Level=[0x1F2], Script=[344:0x1A]} // Mesprit

[Diamond (E)]
Game=ADAE
Type=DP
Version=13
CopyFrom=Diamond (U)
CopyRoamingPokemon=1

[Platinum (U)]
Game=CPUE
Type=Plat
Version=0
CopyFrom=Diamond (U)
HMMovesForgettableFunctionOffsets=[0x0, 0x10]
"""


class IniTests(unittest.TestCase):
    def test_moves_listed_values_and_pins_what_others_inherit(self):
        old = rom(arm9(build(0)))
        moved = regenerate.Layout(old, rom(arm9(build(0x24))))
        same = regenerate.Layout(old, old)
        ini = regenerate.Ini(INI, by_code=False)
        with patch.object(regenerate, "GEN4_HM_OVERLAY", {"DP": "arm9", "Plat": "arm9"}):
            regenerate.regenerate_ini(ini, {("ADAE", 5): moved, ("CPUE", 0): same}, 4)
        text = ini.text()
        self.assertIn("HiddenItemTableOffset=0x126\nRoamingPokemonFunctionStartOffset=0x144\n", text)
        self.assertIn("RoamingPokemon{}={Species=[0x214], Level=[0x216], Script=[344:0x1A]} // Mesprit", text)
        platinum = text[text.index("[Platinum (U)]"):]
        # Platinum did not move: it gets its own value instead of Diamond's new one,
        # and keeps the Diamond-only roamer offset it inherits unused.
        self.assertIn("HiddenItemTableOffset=0x102\n", platinum)
        self.assertIn("RoamingPokemonFunctionStartOffset=0x120\n", platinum)
        self.assertNotIn("Version=13\nCopyFrom=Diamond (U)\nCopyRoamingPokemon=1\nHidden", text)

    def test_a_cartridge_whose_roamers_moved_differently_lists_its_own(self):
        old = rom(arm9(build(0)))
        layouts = {("ADAE", 5): regenerate.Layout(old, rom(arm9(build(0x24)))),
                   ("ADAE", 13): regenerate.Layout(old, old)}
        ini = regenerate.Ini(INI, by_code=False)
        with patch.object(regenerate, "GEN4_HM_OVERLAY", {"DP": "arm9"}):
            regenerate.regenerate_ini(ini, layouts, 4)
        europe = ini.text()[ini.text().index("[Diamond (E)]"):ini.text().index("[Platinum (U)]")]
        self.assertIn("CopyRoamingPokemon=0\n", europe)
        self.assertIn("RoamingPokemon{}={Species=[0x1F0], Level=[0x1F2], Script=[344:0x1A]} // Mesprit\n", europe)


class TweakTests(unittest.TestCase):
    def test_a_section_whose_layout_now_differs_gets_its_own_copy(self):
        old = rom(arm9(build(0)))
        ini = regenerate.Ini("[Platinum (U)]\nGame=CPUE\nVersion=1\nFastestTextTweak=text/fast\n\n"
                             "[Platinum (E)]\nGame=CPUE\nVersion=10\nFastestTextTweak=text/fast\n", by_code=False)
        layouts = {("CPUE", 1): regenerate.Layout(old, rom(arm9(build(0x24)))), ("CPUE", 10): regenerate.Layout(old, old)}
        ips = regenerate.ips_bytes([(0x140, b"\0\0", None)], b"")
        tweaks, _ = regenerate.relocate_tweaks([ini], layouts, lambda name: ips, lambda name: None, warn=lambda text: None)
        self.assertEqual(regenerate.ips_records(tweaks["text/fast"])[0][0][0], 0x164)
        self.assertEqual(tweaks["text/fast_cpue10"], ips)
        self.assertIn("Version=10\nFastestTextTweak=text/fast_cpue10\n", ini.text())


class CartridgeTests(unittest.TestCase):
    def test_pairs_each_listed_cartridge_with_one_current_build(self):
        with tempfile.TemporaryDirectory() as temp:
            previous, current = Path(temp, "previous"), Path(temp, "current")
            previous.mkdir(), current.mkdir()
            old = bytearray(0x200)
            old[12:16], old[30] = b"CPUE", 1
            (previous / "a.nds").write_bytes(old)
            new = bytes(old[:0x100]) + b"\1" * 0x100
            (current / "b.nds").write_bytes(new)
            listed = [f"CPUE 1 {regenerate.hashlib.sha256(old).hexdigest()}"]
            pairs = regenerate.pair(listed, regenerate.scan([previous]), regenerate.scan([current]))
            self.assertEqual(pairs[("CPUE", 1)][2], regenerate.hashlib.sha256(new).hexdigest())
            with self.assertRaisesRegex(regenerate.RegenerateError, "No previous patched CPUE"):
                regenerate.pair([f"CPUE 1 {'0' * 64}"], regenerate.scan([previous]), regenerate.scan([current]))
            (current / "c.nds").write_bytes(new + b"\0")
            with self.assertRaisesRegex(regenerate.RegenerateError, "exactly one current patched CPUE"):
                regenerate.pair(listed, regenerate.scan([previous]), regenerate.scan([current]))


if __name__ == "__main__":
    unittest.main()
