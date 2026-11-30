import json
import os
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import bundle
from support import (BASES, TARGETS, USED, arm9, assemble, blz, literal_patch, rom, target_copy, with_arm9,
                     with_overlay)
from test_patcher import Fixture


class BundleTests(Fixture):
    def setUp(self):
        super().setUp()
        self.create()
        self.bundle = self.root / "game/bundle"
        self.manifest_path = self.bundle / "manifest.json"
        self.manifest = bundle.load_manifest(self.manifest_path.read_bytes())
        self.out = self.root / "out"
        self.out.mkdir()

    def patch(self, data, name="input.nds", output=None):
        source = self.write(name, data)
        return bundle.patch_file(self.bundle, source, output or self.out / "wt.nds")

    def assert_refused(self, data, message, **arguments):
        with self.assertRaisesRegex(bundle.BundleError, message):
            self.patch(data, **arguments)
        self.assertEqual([path.name for path in self.out.iterdir()], [])

    def rewrite(self, change):
        manifest = json.loads(self.manifest_path.read_text())
        change(manifest)
        self.manifest_path.unlink()
        self.manifest_path.write_text(json.dumps(manifest))

    def test_patches_full_and_trimmed_dumps(self):
        for name, data in (("full", BASES["us-rev1"]), ("trimmed", BASES["us-rev1"][:USED]),
                           ("partly trimmed", BASES["us-rev1"][:USED + 7])):
            with self.subTest(name):
                entry, output = self.patch(data)
                self.assertEqual(entry["variant"], "us-rev1")
                self.assertEqual(output.read_bytes(), TARGETS["us-rev1"])
                self.assertEqual([path.name for path in self.out.iterdir()], ["wt.nds"])
                output.unlink()

    def test_expanded_code_view_follows_the_rom(self):
        code = bytes(range(64)) + bytes(40)
        compressed = blz(code, 40)
        base = with_overlay(rom(1, "view"), compressed)
        self.assertEqual(bundle.source_view(base), base + code)
        self.assertEqual(bundle.source_view(BASES["us-rev1"]), BASES["us-rev1"])  # nothing compressed
        damaged = bytearray(base)
        end = 0x400 + len(compressed)
        damaged[end - 8:end - 4] = (0x08FFFFFF).to_bytes(4, "little")
        with self.assertRaisesRegex(bundle.BundleError, "malformed compressed code"):
            bundle.source_view(bytes(damaged))

    def test_footerless_arm9_expands_like_the_footer_layout(self):
        # Gen IV ends the ARM9 binary with a footer naming its module parameters; the
        # DSi-enhanced Gen V cartridges have none, so the parameters are found by their magic.
        code = bytes(range(64)) + bytes(40)
        binary = arm9(code, 40)
        expanded = binary[:0x24] + code
        for footer in (True, False):
            with self.subTest(footer=footer):
                base = with_arm9(rom(1, "arm9"), binary, footer)
                self.assertEqual(bundle.compressed_code(base, "ROM"), [("ARM9", binary, expanded)])
                self.assertEqual(bundle.source_view(base), base + expanded)
        # Stored uncompressed (as the Black and White ports write it), or without parameters: nothing to expand.
        self.assertEqual(bundle.compressed_code(with_arm9(rom(1, "arm9"), arm9(code, 40, compressed=False), False), "ROM"), [])
        self.assertEqual(bundle.compressed_code(with_arm9(rom(1, "arm9"), bytes(128), False), "ROM"), [])

    def test_footerless_arm9_needs_one_aligned_magic(self):
        binary = arm9(bytes(range(64)) + bytes(40), 40)
        binary += bytes(-len(binary) % 4)
        magic = bundle.NITRO_PARAMS_MAGIC
        unaligned = with_arm9(rom(1, "arm9"), binary + bytes(0x1D) + magic + bytes(3), False)
        self.assertEqual([name for name, _, _ in bundle.compressed_code(unaligned, "ROM")], ["ARM9"])
        twice = with_arm9(rom(1, "arm9"), binary + bytes(0x1C) + magic, False)
        with self.assertRaisesRegex(bundle.BundleError, "malformed compressed code"):
            bundle.compressed_code(twice, "ROM")

    def test_default_output_is_beside_the_input(self):
        source = self.write("Platinum.nds", BASES["us-rev0"])
        entry, output = bundle.patch_file(self.bundle, source)
        self.assertEqual(output, self.inputs / "Platinum (Wonder Trade).nds")
        self.assertEqual(output.read_bytes(), TARGETS["us-rev0"])
        self.assertEqual(source.read_bytes(), BASES["us-rev0"])

    def test_concurrent_numbered_saves_fill_first_gap(self):
        from concurrent.futures import ThreadPoolExecutor
        name = self.root / "Platinum.nds"
        name.write_bytes(b"original")
        name.with_name("Platinum (2).nds").write_bytes(b"existing")
        with ThreadPoolExecutor(max_workers=2) as pool:
            saves = list(pool.map(lambda data: bundle.write_new(name, data, numbered=True), [b"a", b"b"]))
        self.assertEqual({p.name for p in saves}, {"Platinum (1).nds", "Platinum (3).nds"})
        self.assertEqual([p.read_bytes() for p in saves], [b"a", b"b"])
        self.assertEqual(name.read_bytes(), b"original")
        self.assertEqual(name.with_name("Platinum (2).nds").read_bytes(), b"existing")

    def test_explains_unsupported_inputs(self):
        cases = {
            "already patched": (TARGETS["us-rev1"], "already has DSWT 0.1.0"),
            "trimmed patched": (TARGETS["us-rev1"][:USED], "already has DSWT"),
            "other game": (rom(1, "x", code="AMHE"), "not a Pokémon Diamond, Pearl, Platinum, HeartGold, SoulSilver, Black, White, Black 2 or White 2 ROM"),
            "short file": (b"NDS", "not a Pokémon Diamond, Pearl, Platinum, HeartGold, SoulSilver, Black, White, Black 2 or White 2 ROM"),
            "diamond": (rom(5, "d", code="ADAE"), r"Pokémon Diamond \(North America, English, Rev 5\) is not supported yet"),
            "pearl": (rom(5, "p", code="APAP"), r"Pokémon Pearl \(Europe, English, Rev 5\) is not supported yet"),
            "heartgold": (rom(0, "h", code="IPKE")[:USED], r"Pokémon HeartGold \(North America, English, Rev 0\) is not"),
            "soulsilver": (rom(0, "s", code="IPGJ"), r"Pokémon SoulSilver \(Japan, Japanese, Rev 0\) is not supported"),
            "french": (rom(0, "fr", code="CPUF"), r"France, French, Rev 0\) is not supported yet. "
                       "Supported: Pokémon Platinum us-rev0, Pokémon Platinum us-rev1"),
            "japanese rev 1": (rom(1, "jp", code="CPUJ"), "Japan, Japanese, Rev 1"),
            "modified": (BASES["us-rev1"][:-1] + b"\0", "modified, encrypted or damaged"),
            "trimmed too far": (BASES["us-rev1"][:USED - 1], "modified, encrypted or damaged"),
            "oversized": (BASES["us-rev1"] + b"\xff", "unexpected size"),
        }
        for name, (data, message) in cases.items():
            with self.subTest(name):
                self.assert_refused(data, message)

    def test_rejects_changed_patches(self):
        path = self.bundle / "dswt-us-rev1.bps"
        original = path.read_bytes()

        def replace(data, rehash):
            path.unlink()
            path.write_bytes(data)
            if rehash:
                digest = bundle.sha256(data)
                self.rewrite(lambda m: [e["patch"].update(sha256=digest, size=len(data))
                                        for e in m["entries"] if e["variant"] == "us-rev1"])
        corrupt = original[:40] + bytes([original[40] ^ 0xFF]) + original[41:]
        for name, data, rehash, message in (
                ("digest", corrupt, False, "does not match the manifest"),
                ("crc", corrupt, True, "Patch failed"),
                ("invalid action", assemble(BASES["us-rev1"], TARGETS["us-rev1"], [target_copy(4096, 0)]), True, "Patch failed"),
                ("wrong target", literal_patch(BASES["us-rev1"], TARGETS["us-rev0"]), True, "failed verification")):
            with self.subTest(name):
                replace(data, rehash)
                self.assert_refused(BASES["us-rev1"], message)
        replace(original, True)
        self.patch(BASES["us-rev1"])

    def test_rejects_malformed_manifests(self):
        cases = {
            "traversal": lambda m: m["entries"][1]["patch"].update(file="../dswt-us-rev1.bps"),
            "duplicate input": lambda m: m["entries"][0].update(input=m["entries"][1]["input"]),
            "duplicate file": lambda m: m["entries"][0]["patch"].update(file=m["entries"][1]["patch"]["file"]),
            "output is input": lambda m: m["entries"][0]["output"].update(sha256=m["entries"][1]["input"]["sha256"]),
            "old private schema": lambda m: m.update(schema_version=1, kind="dswt-private-bps-bundle"),
            "size type": lambda m: m["entries"][1]["output"].update(size="4096"),
            "game code": lambda m: m["entries"][1].update(game_code="XXXX"),
            "revision type": lambda m: m["entries"][1].update(revision="1"),
            "variant": lambda m: m["entries"][1].update(variant="../x"),
            "no entries": lambda m: m.update(entries=[]),
        }
        original = self.manifest_path.read_text()
        for name, change in cases.items():
            with self.subTest(name):
                self.rewrite(change)
                with self.assertRaisesRegex(bundle.BundleError, "Malformed manifest"):
                    self.patch(BASES["us-rev1"])
                self.manifest_path.unlink()
                self.manifest_path.write_text(original)
        for data in (b"not json", b" " * (bundle.MAX_MANIFEST + 1)):
            self.manifest_path.unlink()
            self.manifest_path.write_bytes(data)
            with self.assertRaises(bundle.BundleError):
                self.patch(BASES["us-rev1"])
        self.manifest_path.unlink()
        self.manifest_path.symlink_to(self.profile)
        self.assert_refused(BASES["us-rev1"], "regular file")

    def test_never_replaces_or_leaves_partial_files(self):
        target = self.out / "wt.nds"
        for kind in ("file", "symlink", "dangling"):
            with self.subTest(kind):
                if kind == "file":
                    target.write_bytes(b"keep")
                else:
                    target.symlink_to(self.pairs[1][0] if kind == "symlink" else self.out / "missing")
                with self.assertRaisesRegex(bundle.BundleError, "already exists"):
                    self.patch(BASES["us-rev1"])
                self.assertEqual([path.name for path in self.out.iterdir()], ["wt.nds"])
                self.assertEqual(self.pairs[1][0].read_bytes(), BASES["us-rev1"])
                target.unlink()
        with self.assertRaisesRegex(bundle.BundleError, "already exists"):
            self.patch(BASES["us-rev1"], output=self.pairs[1][0])
        self.assertEqual(self.pairs[1][0].read_bytes(), BASES["us-rev1"])

        def appear(source, destination):
            Path(destination).write_bytes(b"other writer")
            raise FileExistsError(destination)
        with patch.object(os, "link", appear), self.assertRaisesRegex(bundle.BundleError, "appeared"):
            self.patch(BASES["us-rev1"])
        self.assertEqual([path.name for path in self.out.iterdir()], ["wt.nds"])
        self.assertEqual(target.read_bytes(), b"other writer")
        target.unlink()
        with patch.object(os, "link", side_effect=PermissionError), self.assertRaisesRegex(bundle.BundleError, "local disk"):
            self.patch(BASES["us-rev1"])
        self.assertEqual(list(self.out.iterdir()), [])
        with patch.object(bundle.bps, "apply", side_effect=KeyboardInterrupt), self.assertRaises(KeyboardInterrupt):
            self.patch(BASES["us-rev1"])
        self.assertEqual(list(self.out.iterdir()), [])

    def test_identifies_every_retail_cartridge(self):
        self.assertEqual(sorted(bundle.CARTRIDGES), sorted(
            prefix + letter for prefix in ("ADA", "APA", "CPU", "IPK", "IPG", "IRB", "IRA", "IRE", "IRD") for letter in "JEPFDISKO"))
        self.assertEqual(bundle.cartridge(rom(1, "k", code="CPUK", capacity=10)),
                         {"game": "Pokémon Platinum", "game_code": "CPUK", "region": "Korea", "language": "Korean",
                          "revision": 1, "size": 128 * 1024 * 1024})
        for code, game, size in (("ADAE", "Pokémon Diamond", 64), ("APAE", "Pokémon Pearl", 64),
                                 ("CPUE", "Pokémon Platinum", 128), ("IPKE", "Pokémon HeartGold", 128),
                                 ("IPGE", "Pokémon SoulSilver", 128)):
            with self.subTest(code):
                info = bundle.cartridge(rom(5, code, code=code, capacity=size.bit_length() + 2))
                self.assertEqual((info["game"], info["size"], info["region"]), (game, size * 1024 * 1024, "North America"))
                self.assertEqual(bundle.describe(info), f"{game} (North America, English, Rev 5)")
                self.assertEqual(bundle.title({"game_code": code, "name": "USA Rev 5"}), f"{game} USA Rev 5")
        # The size is the cartridge's own: Japanese Diamond and Pearl are 128 MiB.
        for code, capacity, size in (("ADAJ", 10, 128), ("APAJ", 10, 128), ("ADAK", 9, 64), ("CPUE", 0, 1 / 8)):
            with self.subTest(code):
                self.assertEqual(bundle.cartridge(rom(0, code, code=code, capacity=capacity))["size"], size * 1024 * 1024)
        self.assertEqual(bundle.cartridge(rom(0, "big", code="IREO", capacity=12))["size"], 512 * 1024 * 1024)
        self.assertIsNone(bundle.cartridge(rom(0, "bigger", code="IRDO", capacity=13))["size"])
        europe = bundle.cartridge(rom(10, "eu", code="CPUE"))
        self.assertEqual(bundle.describe(europe), "Pokémon Platinum (Europe, English, Rev 10)")
        self.assertIsNone(bundle.cartridge(b"\xff" * 0x200))
        self.assertIsNone(bundle.cartridge(rom(0, "b", code="AMHE")))
        self.assertEqual(bundle.cartridge(rom(0, "bw", code="IRBO", capacity=11))["size"], 256 * 1024 * 1024)

    def test_accepts_manifest_entries_for_every_game(self):
        self.rewrite(lambda m: m["entries"][0].update(game_code="IPGE"))
        self.assertEqual(self.patch(BASES["us-rev1"])[0]["variant"], "us-rev1")

if __name__ == "__main__":
    unittest.main()
