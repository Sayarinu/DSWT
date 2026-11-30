"""Release policy for the WFC names and NAS transport in the finished cartridge."""
import hashlib
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve()
sys.path.insert(0, str(HERE.parents[1]))
sys.path.insert(0, str(HERE.parent))
sys.path.insert(0, str(HERE.parents[3] / "scripts/port/tests"))
import patcher
from support import PROFILE, arm9, blz, with_arm9
from wfc_fixture import ARM9_AT, WT, SYMBOLS, OVERLAY_AT, TABLE, WIFI, cartridge


class WfcAuditTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.profile = patcher.wfc_profile.Profile(b"dswt.games")
        cls.base = cartridge(b"CPUE")
        cls.target = patcher.wfc.configure(cls.base, cls.profile)

    def audit(self, target):
        patcher._check_wfc(target, self.profile)

    def test_finished_image_requires_rewritten_services_and_plain_http_login(self):
        self.audit(self.target)
        for position, replacement, error in (
                (0x7000, b"https://nas.dev.nintendowifi.net/ac", "stock WFC"),
                (0x7000, b"NAS.NINTENDOWIFI.NET", "stock WFC"),
                (0x7000, b"gpcm.gs.wfc.dswt.invalid", "placeholder"),
                (0x7000, b"http://nas.lab.test/ac", "placeholder"),
                (self.target.index(b"gpsp.gs.dswt.games"), b"disabled", "Missing WFC service"),
                (0x7000, b"HTTPS://NAS.dev.dswt.games/ac", "HTTPS NAS"),
                (ARM9_AT + 0x180, b"unlisted.NINTENDOWIFI.NET", "stock WFC"),
                (OVERLAY_AT, b"nintendowifi.net", "stock WFC"),
                (OVERLAY_AT, b"%s.auth.pubsvs.gs.nintendowifi.net", "stock WFC")):
            with self.subTest(position=position, replacement=replacement):
                broken = bytearray(self.target)
                broken[position:position + len(replacement)] = replacement
                with self.assertRaisesRegex(patcher.PatchError, error):
                    self.audit(broken)
        without_login = self.target.replace(b"http://nas.dswt.games/ac", b"http://nas.dswt.games/pr")
        with self.assertRaisesRegex(patcher.PatchError, "Missing plain HTTP NAS login"):
            self.audit(without_login)

    def test_gen5_release_requires_validation_url_and_rejects_any_stock_copy(self):
        for code in (b"IRBO", b"IRDO"):
            target = patcher.wfc.configure(cartridge(code), self.profile, SYMBOLS)
            self.audit(target)
            self.assertEqual(target[ARM9_AT:ARM9_AT + len(WT)], WT)
            with self.assertRaisesRegex(patcher.PatchError, "Gen V validation URL"):
                self.audit(target.replace(b"http://vld.", b"http://off."))
            with self.assertRaisesRegex(patcher.PatchError, "stock validation hostname"):
                self.audit(target + b"PKVLDTPROD.NINTENDO.CO.JP")

    def test_audits_the_expanded_arm9_of_a_compressed_target(self):
        for payload, error in ((b"valid compressed code", None),
                               (b"unknown.nintendowifi.net", "stock WFC"),
                               (b"pkvldtprod.nintendo.co.jp", "stock validation hostname"),
                               (b"https://nas.dswt.games/ac", "HTTPS NAS")):
            target = with_arm9(self.target, arm9(payload + bytes(128), 128), footer=False)
            if error:
                self.assertNotIn(payload, target)
                with self.assertRaisesRegex(patcher.PatchError, error):
                    self.audit(target)
            else:
                self.audit(target)

    def test_a_compressed_overlay_cannot_hide_a_leftover_login(self):
        target = bytearray(self.target)
        payload = b"https://nas.nintendowifi.net/ac\0" + bytes(128)
        encoded = blz(payload, 128)
        at = 0x7000
        target[at:at + len(encoded)] = encoded
        struct.pack_into("<I", target, 0x54, 96)
        struct.pack_into("<I", target, 0x4c, 24)
        struct.pack_into("<II", target, 0x4810, at, at + len(encoded))
        struct.pack_into("<8I", target, TABLE + 64, 2, WIFI, len(payload), 0, 0, 0, 2, 1 << 24 | len(encoded))
        self.assertNotIn(b"nas.nintendowifi.net", target)
        with self.assertRaisesRegex(patcher.PatchError, "stock WFC"):
            self.audit(target)


@unittest.skipUnless(os.environ.get("DSWT_FLIPS_PROVENANCE"), "requires prepared Flips")
class WfcReleaseTests(unittest.TestCase):
    def test_configured_target_roundtrips_through_release_creation(self):
        for code, title in (("CPUE", "Platinum"), ("IRBO", "Black"), ("IRDO", "White 2")):
            with self.subTest(code=code), tempfile.TemporaryDirectory(dir=HERE.parents[3] / "game") as name:
                self.release_roundtrip(Path(name), code, title)

    def release_roundtrip(self, root, code, title):
        (root / "game").mkdir()
        with patch.dict(os.environ):
            os.environ.pop("DSWT_WFC_DOMAIN", None)
            profile = patcher.wfc_profile.configuration(release=True)
            linked = cartridge(code.encode())
            base = bytearray(linked)
            base[ARM9_AT:ARM9_AT + len(WT)] = bytes(len(WT))
            target = patcher.wfc.configure(linked, profile, SYMBOLS)
            (root / "base.nds").write_bytes(base)
            (root / "target.nds").write_bytes(target)
            pins = dict(PROFILE, current_spki_sha256=hashlib.sha256(b"current pin").hexdigest(),
                        next_spki_sha256=hashlib.sha256(b"next pin").hexdigest())
            (root / "wt.json").write_text(json.dumps(pins))
            variant = dict(id="us-rev0", game="Pokémon " + title, name="USA", game_code=code, revision=0,
                           size=len(base), sha256=patcher.sha256(base), pristine_verified=True, planned_patch="dswt-us.bps")
            flips = patcher.Flips(json.loads(Path(os.environ["DSWT_FLIPS_PROVENANCE"]).read_text()))
            bundle = root / "game/bundle"
            manifest = patcher.create([(root / "base.nds", root / "target.nds")], root / "wt.json", bundle,
                                      "0.1", flips, {"dirty": False, "commit": "a" * 40,
                                      "upstream_repository": "fixture", "upstream_revision": "b" * 40},
                                      catalog={"variants": [variant]}, root=root)
            self.assertEqual(manifest["wfc_domain"], "dswt.sayarin.xyz")
            patcher.apply(bundle / "manifest.json", root / "base.nds", root / "reconstructed.nds")
            reconstructed = (root / "reconstructed.nds").read_bytes()
            self.assertEqual(reconstructed, target)
            self.assertEqual(reconstructed[ARM9_AT:ARM9_AT + len(WT)], WT)
            self.assertEqual(b"http://vld.dswt.sayarin.xyz/pokemon/validate\0" in reconstructed, code.startswith("IR"))
