"""WFC configuration uses HTTP for NAS and retains Wonder Trade's transport."""
import hashlib
import hmac
import json
from pathlib import Path
import os
import random
import re
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from retail_port import nds, wfc, wfc_profile
from wfc_fixture import ARM9_AT, SYMBOLS, WT, cartridge


class WfcTests(unittest.TestCase):
    def test_all_families_keep_application_protocol_and_wonder_trade_bytes(self):
        for code in (b"ADAE", b"APAE", b"ADAK", b"APAK", b"CPUE", b"IPKE", b"IPGE", b"IRBO", b"IRAO", b"IREO", b"IRDO"):
            gen5 = code.startswith(b"IR")
            for domain in (b"dswt.sayarin.xyz", b"dswt.games"):
                with self.subTest(code=code, domain=domain):
                    original = cartridge(code)
                    out = wfc.configure(original, wfc_profile.Profile(domain), SYMBOLS)
                    self.assertEqual(len(out), len(original))
                    self.assertNotIn(b"nintendowifi.net", out)
                    self.assertEqual(out[ARM9_AT:ARM9_AT + len(WT)], WT)
                    for prefix in (b"http://conntest.", b"http://nas.", b"http://nas.test.", b"http://nas.dev.",
                                   b"%s.available.gs.", b"gpcm.gs.", b"gpsp.gs.", b"%s.master.gs.", b"%s.ms%d.gs.",
                                   b"natneg1.gs.", b"natneg2.gs."):
                        self.assertIn(prefix + domain, out)
                    self.assertEqual(out.count(b"http://nas." + domain + b"/ac\0"), 2)
                    self.assertEqual(b"natneg3.gs." + domain in out, gen5)
                    path = b"syachi2ds/web/" if gen5 else b"pokemondpds/"
                    self.assertIn(b"http://gamestats2.gs." + domain + b"/" + path + b"worldexchange/search.asp\0", out)
                    for login in (b"nas.", b"nas.test.", b"nas.dev."):
                        old = b"https://" + login + b"nintendowifi.net/ac"
                        offset = original.index(old)
                        expected = b"http://" + login + domain + b"/ac"
                        self.assertEqual(out[offset:offset + len(old) + 1], expected.ljust(len(old) + 1, b"\0"))
                    new_url = b"http://vld." + domain + b"/pokemon/validate"
                    self.assertEqual(out.count(new_url + b"\0"), 4 if gen5 else 0)
                    if gen5:
                        for match in re.finditer(rb"https?://pkvldt[^\0]+\0", original):
                            self.assertEqual(out[match.start():match.end()], new_url.ljust(len(match[0]), b"\0"))
                        self.assertIn(b"http://%s.comp.pubsvs.gs." + domain + b"/CompetitionService\0", out)
                        self.assertIn(b"https://%s.auth.pubsvs.gs." + domain + b"/AuthService\0", out)
                        key = out[ARM9_AT + 0x100:ARM9_AT + 0x140]
                        self.assertEqual(out[ARM9_AT + 0x1ec:ARM9_AT + 0x200].hex(),
                                         "0f931aa20e497a8c65981dda735cd4e8e30db291")
                        for i in (0, 1):
                            payload = out[slice(*nds.file_span(out, i))]
                            digest = hmac.new(key, payload, hashlib.sha1).digest()
                            at = ARM9_AT + 0x200 + i * len(digest)
                            self.assertEqual(out[at:at + len(digest)], digest)

    def test_retail_compressed_wifi_overlay_is_relocated_and_the_old_copy_removed(self):
        for code, gen5 in ((b"IPGD", False), (b"IRAO", True), (b"IRDO", True)):
            with self.subTest(code=code):
                data = bytearray(cartridge(code))
                if gen5:
                    data.extend(b"\xff" * (0x100000 - len(data)))
                    data[0x12], data[0x14] = 2, 3
                    struct.pack_into("<H", data, 0x92, 1)
                    struct.pack_into("<I", data, 0x210, 0x80200)
                    data[0x80000:0x80004] = b"TWL!"
                start, end = nds.file_span(data, 0)
                # Thirty final zeroes as three literals and two backward matches.
                block = bytes.fromhex("006000f000000018") + struct.pack("<II", 8 << 24 | 16, 14)
                encoded = data[start:end - 30] + block
                data[start:end] = encoded + bytes(end-start-len(encoded))
                fat, table = nds.u32(data, 0x48), nds.u32(data, 0x50)
                struct.pack_into("<I", data, fat + 4, start + len(encoded))
                struct.pack_into("<I", data, table + 28, (3 if gen5 else 1) << 24 | len(encoded))
                out = wfc.configure(data, wfc_profile.Profile(b"dswt.games"), SYMBOLS)
                new_start, new_end = nds.file_span(out, 0)
                self.assertGreater(new_start, end)
                self.assertEqual(new_end - new_start, 4096)
                self.assertEqual(out[start:start + len(encoded)], b"\xff" * len(encoded))
                self.assertFalse(nds.overlays(out)[0][-1])
                self.assertIn(b"http://nas.dswt.games/ac\0", out[new_start:new_end])
                self.assertEqual(out[ARM9_AT:ARM9_AT + len(WT)], WT)
                if gen5:
                    self.assertIn(b"http://vld.dswt.games/pokemon/validate\0", out[new_start:new_end])
                    self.assertEqual(out[0x80000:0x80004], b"TWL!")
                    self.assertEqual(nds.u32(out, table + 28), 2 << 24)
                    key = out[ARM9_AT + 0x100:ARM9_AT + 0x140]
                    self.assertEqual(out[ARM9_AT+0x200:ARM9_AT+0x214],
                                     hmac.digest(key, out[new_start:new_end], "sha1"))

    def test_configuration_selects_defaults_and_refuses_placeholder_releases(self):
        with patch.dict(os.environ, {}, clear=True):
            self.assertEqual(wfc_profile.configuration().domain, b"wfc.dswt.invalid")
            self.assertEqual(wfc_profile.configuration(release=True).domain, b"dswt.sayarin.xyz")
            os.environ["DSWT_WFC_RELEASE"] = "1"
            self.assertEqual(wfc_profile.configuration().domain, b"dswt.sayarin.xyz")
            for domain in ("wfc.dswt.invalid", "example.net", "dev.test"):
                os.environ["DSWT_WFC_DOMAIN"] = domain
                with self.assertRaisesRegex(ValueError, "placeholder"):
                    wfc_profile.configuration()
            for domain in ("a" * 17, "bad..name", "%s.net", "nintendowifi.net", "wrong-.net"):
                os.environ["DSWT_WFC_DOMAIN"] = domain
                with self.assertRaises(ValueError):
                    wfc_profile.configuration()

    def test_build_cli_reconfigures_the_same_link_and_preserves_output_on_failure(self):
        script = Path(__file__).resolve().parents[2] / "build/configure-wfc.py"
        with tempfile.TemporaryDirectory() as name:
            directory = Path(name)
            raw, final = directory / "linked.nds", directory / "game.nds"
            linked = cartridge(b"IREO")
            raw.write_bytes(linked)
            map_file = directory / "arm9.o.xMAP"
            map_file.write_text("".join(f"  {value:08X} 00000040 .data   {symbol} (fixture.o)\n"
                                        for symbol, value in SYMBOLS.items()))
            command = [sys.executable, str(script), str(raw), str(final), "--map", str(map_file)]
            for domain in ("wfc.dswt.invalid", "dswt.games"):
                env = dict(os.environ, DSWT_WFC_DOMAIN=domain, DSWT_WFC_RELEASE="0")
                subprocess.run(command, env=env, capture_output=True, check=True)
                self.assertIn(b"http://nas." + domain.encode() + b"/ac\0", final.read_bytes())
            previous = final.read_bytes()
            result = subprocess.run(command, env=dict(env, DSWT_WFC_RELEASE="1", DSWT_WFC_DOMAIN="wfc.dswt.invalid"), capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(b"placeholder", result.stderr)
            self.assertEqual(final.read_bytes(), previous)
            self.assertEqual(raw.read_bytes(), linked)

    def test_build_cli_selects_domain_from_the_compiled_connection_profile(self):
        root = Path(__file__).resolve().parents[3]
        scripts = root / "scripts/build"
        production = json.loads((root / "src/client/companion/production-connection-profile.json").read_text())
        private = dict(production, ipv4="192.168.1.3")
        reserved = dict(production, hostname="wt.Example.TEST")
        with tempfile.TemporaryDirectory() as directory:
            work = Path(directory)
            raw, final = work / "linked.nds", work / "configured.nds"
            profile, header = work / "endpoint.json", work / "connection.h"
            raw.write_bytes(cartridge(b"CPUE"))
            environment = {k: v for k, v in os.environ.items() if k not in ("DSWT_WFC_RELEASE", "DSWT_WFC_DOMAIN")}
            for endpoint, overrides, expected in (
                (production, {}, "dswt.sayarin.xyz"),
                (private, {}, "wfc.dswt.invalid"),
                (reserved, {}, "wfc.dswt.invalid"),
                (production, {"DSWT_WFC_RELEASE": "0"}, "wfc.dswt.invalid"),
                (private, {"DSWT_WFC_RELEASE": "1"}, "dswt.sayarin.xyz"),
                (production, {"DSWT_WFC_DOMAIN": "dswt.games"}, "dswt.games"),
                (private, {"DSWT_WFC_DOMAIN": "dswt.games"}, "dswt.games"),
            ):
                with self.subTest(host=endpoint["hostname"], ip=endpoint["ipv4"], overrides=overrides):
                    profile.write_text(json.dumps(endpoint))
                    subprocess.run([sys.executable, scripts / "configure-connection.py", profile, header], check=True)
                    result = subprocess.run([sys.executable, scripts / "configure-wfc.py", raw, final,
                                             "--connection-header", header], env=environment | overrides,
                                            capture_output=True, text=True)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertIn(f"http://nas.{expected}/ac\0".encode(), final.read_bytes())

    def test_random_out_of_range_pointers_and_sizes_fail_closed(self):
        rng = random.Random(950)
        source = cartridge(b"CPUE")
        profile = wfc_profile.Profile(b"dswt.games")
        for _ in range(64):
            at = rng.choice((0x20, 0x2c, 0x48, 0x4c, 0x50, 0x54, 0x4800))
            broken = bytearray(source)
            struct.pack_into("<I", broken, at, rng.randrange(0xf0000000, 1 << 32))
            with self.subTest(at=at), self.assertRaises(ValueError):
                wfc.configure(broken, profile)

    def test_damaged_images_fail_without_a_partial_configuration(self):
        rom = cartridge(b"ADAE")
        profile = wfc_profile.Profile(b"dswt.games")
        for at, data in ((0x54, b"\xff" * 4), (0x14, b"\xff"), (0x4800, b"\xff" * 4), (0x0c, b"UNK"),
                         (rom.index(b"%s.master.gs"), b"X" * 12)):
            with self.subTest(at=at):
                broken = bytearray(rom)
                broken[at:at + len(data)] = data
                with self.assertRaises(ValueError):
                    wfc.configure(broken, profile)
