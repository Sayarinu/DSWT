"""Check the randomizer's cartridge list, and drive the headless engine when a built jar and DSWT ROMs are available.

DSWT_TEST_RANDOMIZER names a built dswt-fvx.jar. DSWT_TEST_ROMS names a folder of
DSWT-patched cartridges (*.nds) from the release the jar is built for. Tests that need
them skip when either is missing, so CI runs only the checks that need no ROM.
"""
import hashlib
import os
from pathlib import Path
import shutil
import sys
import tempfile
import unittest
import zipfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path[:0] = [str(ROOT / "tools/patcher-app"), str(ROOT / "tools/bps-patch")]
import bundle  # noqa: E402

CARTRIDGES = HERE.parent / "dswt/cartridges.txt"
# Sinnoh first: Diamond, Pearl and Platinum failed to export in LUNE-1033.
FAMILIES = {"ADA": "Diamond/Pearl", "APA": "Diamond/Pearl", "CPU": "Platinum",
            "IPK": "HeartGold/SoulSilver", "IPG": "HeartGold/SoulSilver",
            "IRB": "Black/White", "IRA": "Black/White", "IRE": "Black 2/White 2", "IRD": "Black 2/White 2"}
ORDER = list(dict.fromkeys(FAMILIES.values()))
COMBINED = ("spRandomCompletelyRadioButton", "wpRandomizeWildPokemonCheckBox",
            "tpRegularTrainersCheckBox", "tpImportantTrainersCheckBox", "tpBossTrainersCheckBox")
SEED = 16180339


class CartridgeListTests(unittest.TestCase):
    def test_every_line_names_one_cartridge_revision_and_output_hash(self):
        lines = CARTRIDGES.read_text(encoding="ascii").splitlines()
        self.assertTrue(lines)
        for line in lines:
            self.assertRegex(line, r"^[A-Z0-9]{4} \d{1,3} [0-9a-f]{64}$")
            self.assertIn(line[:3], FAMILIES, line)
        self.assertEqual(len(lines), len(set(lines)))
        self.assertEqual(len({line.rsplit(" ", 1)[1] for line in lines}), len(lines), "an output hash repeats")


def fixtures():
    jar, roms = os.environ.get("DSWT_TEST_RANDOMIZER"), os.environ.get("DSWT_TEST_ROMS")
    if not (jar and roms and shutil.which("java")):
        return None, []
    found = []
    for path in sorted(Path(roms).glob("*.nds")):
        data = path.read_bytes()
        header = bundle.cartridge(data)
        if header and header["game_code"][:3] in FAMILIES:
            found.append((FAMILIES[header["game_code"][:3]], path, header, data))
    found.sort(key=lambda item: (ORDER.index(item[0]), item[1].name))
    return Path(jar), found


def profile(rom):
    family, path, header, data = rom
    return f"{header['game_code']} {header['revision']} {hashlib.sha256(data).hexdigest()}"


JAR, ROMS = fixtures()


@unittest.skipUnless(JAR and ROMS, "set DSWT_TEST_RANDOMIZER to a built jar and DSWT_TEST_ROMS to DSWT-patched ROMs")
class EngineTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        from editor_session import EditorSession
        cls.EditorSession = EditorSession
        with zipfile.ZipFile(JAR) as engine:
            cls.supported = set(engine.read("cartridges.txt").decode("ascii").splitlines())
        cls.ready = [rom for rom in ROMS if profile(rom) in cls.supported]
        cls.home = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.home.cleanup)
        cls.previous_home = os.environ.get("HOME")
        os.environ["HOME"] = cls.home.name  # the session keeps its settings under ~/.dswt
        cls.addClassCleanup(cls.restore_home)

    @classmethod
    def restore_home(cls):
        if cls.previous_home is None:
            os.environ.pop("HOME", None)
        else:
            os.environ["HOME"] = cls.previous_home

    def setUp(self):
        if self.id().endswith("test_every_fixture_has_a_profile_in_the_engine"):
            return
        if not self.ready:
            self.skipTest("no fixture ROM is listed in this engine's cartridges.txt")

    def session(self, header, data):
        session = self.EditorSession("java", JAR, {"game_code": header["game_code"], "revision": header["revision"]}, data)
        self.addCleanup(session.close)
        return session

    def export(self, header, data, keys=(), seed=SEED):
        session = self.session(header, data)
        for key in keys:
            session.request("set", key, 1)
        with tempfile.TemporaryDirectory() as work:
            output, check = session.export(Path(work) / "out.nds", seed)
            exported = output.read_bytes()
        self.assertRegex(check, r"^[0-9a-f]{8}$")
        result = bundle.cartridge(exported)
        self.assertEqual((result["game_code"], result["revision"]), (header["game_code"], header["revision"]))
        self.assertNotEqual(exported, data)
        return exported

    def test_every_fixture_has_a_profile_in_the_engine(self):
        for rom in ROMS:
            with self.subTest(rom[1].name):
                self.assertTrue(profile(rom) in self.supported, f"{rom[1].name} ({profile(rom)}) is not in this "
                                "engine's cartridges.txt, so the randomizer profile does not match these patched ROMs")

    def test_saved_settings_load_back(self):
        family, path, header, data = self.ready[0]
        with tempfile.TemporaryDirectory() as work:
            settings = Path(work) / "combined.rnqs"
            first = self.session(header, data)
            for key in COMBINED:
                first.request("set", key, 1)
            first.settings_file(settings, load=False)
            second = self.session(header, data)
            self.assertNotEqual(second.controls[COMBINED[0]].value, "1")
            second.settings_file(settings, load=True)
            second.request("state")
            self.assertEqual({key: second.controls[key].value for key in COMBINED}, dict.fromkeys(COMBINED, "1"))

    def test_damaged_settings_are_refused(self):
        family, path, header, data = self.ready[0]
        with tempfile.TemporaryDirectory() as work:
            settings = Path(work) / "damaged.rnqs"
            settings.write_bytes(b"not a settings file")
            with self.assertRaises(ValueError):
                self.session(header, data).settings_file(settings, load=True)

    def test_each_cartridge_exports_with_default_and_combined_settings(self):
        for family, path, header, data in self.ready:
            for label, keys in (("default", ()), ("combined", COMBINED)):
                with self.subTest(family=family, rom=path.name, settings=label):
                    self.export(header, data, keys)

    def test_same_seed_gives_identical_cartridges(self):
        firsts = {}
        for family, path, header, data in self.ready:
            firsts.setdefault(family, (path, header, data))
        for family, (path, header, data) in firsts.items():
            with self.subTest(family=family, rom=path.name):
                first = self.export(header, data, COMBINED)
                self.assertEqual(hashlib.sha256(self.export(header, data, COMBINED)).hexdigest(),
                                 hashlib.sha256(first).hexdigest())
                self.assertNotEqual(self.export(header, data, COMBINED, seed=SEED + 1), first)


if __name__ == "__main__":
    unittest.main()
