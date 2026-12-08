import importlib.util
import json
from pathlib import Path
import struct
import sys
import re
import unittest


ROOT = Path(__file__).resolve().parents[5]
spec = importlib.util.spec_from_file_location("wire_reference", ROOT / "src/shared/protocol/wire.py")
wire = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = wire
spec.loader.exec_module(wire)


class WireTests(unittest.TestCase):
    def request(self, operation=wire.Operation.STATUS, **changes):
        payload = bytes(wire.REQUEST_SIZES.get(operation, 5))
        if operation == wire.Operation.RECONCILE:
            payload = struct.pack("<QB", 0, 8)
        values = dict(
            operation=operation, request_id=b"\x01" * 16,
            save_id=bytes(16) if operation == wire.Operation.ENROLL else b"\x02" * 16,
            credential=b"\x03" * 32,
            counter=1 if operation in (wire.Operation.SUBMIT, wire.Operation.CANCEL, wire.Operation.ACKNOWLEDGE) else 0,
            payload=payload,
        )
        values.update(changes)
        return wire.Request(**values)

    def test_fixed_status_vector_and_header_sizes(self):
        expected = bytes.fromhex(
            "5754445301031000" + "01" * 16 + "02" * 16 + "03" * 32
            + "00" * 8 + "00" * 16
        )
        self.assertEqual(wire.REQUEST.size, 80)
        self.assertEqual(wire.RESPONSE.size, 44)
        # Version 1 frames, as journals from earlier clients keep them, stay valid.
        self.assertEqual(wire.encode_request(self.request(version=1)), expected)
        self.assertEqual(wire.decode_request(expected), self.request(version=1))
        returns = expected[:4] + bytes([wire.VERSION_SERVER_RETURNS]) + expected[5:]
        self.assertEqual(wire.decode_request(returns), self.request(version=wire.VERSION_SERVER_RETURNS))
        current = expected[:4] + bytes([wire.VERSION_REFUSAL_REASON]) + expected[5:]
        self.assertEqual(wire.encode_request(self.request()), current)
        self.assertEqual(wire.decode_request(current), self.request())

    def test_custom_submit_has_an_explicit_boolean(self):
        body = struct.pack("<Q136sB", 1, bytes(136), 1)
        request = self.request(wire.Operation.SUBMIT, payload=body, version=wire.VERSION_CUSTOM)
        packet = wire.encode_request(request)
        self.assertEqual(len(packet), 225)
        self.assertEqual(wire.decode_request(packet), request)
        with self.assertRaises(ValueError):
            wire.decode_request(packet[:-1] + b"\x02")

    def test_all_operations_round_trip(self):
        for operation in wire.Operation:
            with self.subTest(operation=operation):
                request = (self.request(operation, version=wire.VERSION_FRIEND, payload=bytes([wire.FriendAction.RECOVER]))
                           if operation == wire.Operation.FRIEND else self.request(operation))
                self.assertEqual(wire.decode_request(wire.encode_request(request)), request)
                payload = bytes(wire.RESPONSE_SIZES.get(operation, 10))
                if operation == wire.Operation.FRIEND:
                    payload = bytes(wire.FRIEND_VIEW.size)
                response = wire.Response(operation, request.request_id, wire.Result.OK, 2, 1, payload, request.version)
                self.assertEqual(wire.decode_response(wire.encode_response(response)), response)

    def test_truncation_trailing_bytes_and_unknown_headers_fail_closed(self):
        packet = wire.encode_request(self.request())
        mutations = [packet[:i] for i in range(len(packet))]
        mutations += [packet + b"extra", bytes(wire.MAX_PACKET + 1)]
        for offset, value in ((0, 0), (4, 0), (4, 4), (5, 255), (6, 0)):
            changed = bytearray(packet)
            changed[offset] = value
            mutations.append(bytes(changed))
        for changed in mutations:
            with self.subTest(size=len(changed)):
                with self.assertRaises(ValueError):
                    wire.decode_request(changed)

    def test_identifier_padding_and_authentication_shape_are_rejected(self):
        for changes in (
            {"request_id": b"x" * 17}, {"request_id": bytes(16)},
            {"save_id": bytes(16)}, {"credential": bytes(32)},
            {"credential": b"x" * 33}, {"counter": 1},
        ):
            with self.subTest(changes=list(changes)):
                with self.assertRaises(ValueError):
                    wire.encode_request(self.request(**changes))
        for counter in (0, (1 << 64) - 1):
            with self.assertRaises(ValueError):
                wire.encode_request(self.request(wire.Operation.SUBMIT, counter=counter))
        with self.assertRaises(ValueError):
            wire.encode_request(self.request(wire.Operation.ENROLL, save_id=b"x" * 16))

    def test_game_variants(self):
        self.assertEqual(wire.game_family(1), 2)
        for family, versions in wire.GAME_FAMILIES.items():
            for version in versions:
                for language in wire.LANGUAGES:
                    for revision in (0, 1, 255):
                        build = family << 24 | version << 16 | language << 8 | revision
                        self.assertEqual(wire.game_family(build), family)
        # Black ENG, White 2 JPN Rev 1: Gen V uses the games' own version IDs too.
        self.assertEqual(wire.game_family(0x04150200), 4)
        self.assertEqual(wire.game_family(0x05160101), 5)
        for build in (0, 2, -1, 1 << 32, 0x000C0200, 0x040C0200, 0x020A0200, 0x020C0000, 0x020C0600, 0x020C0900,
                      0x04160200, 0x05140200, 0x04150600, 0x06150200, 0x01140200):
            with self.subTest(build=hex(build)):
                with self.assertRaises(ValueError):
                    wire.game_family(build)

    def test_generation_pools(self):
        self.assertEqual([wire.destination_bit(family) for family in wire.GAME_FAMILIES], [1, 2, 4, 8, 16])
        for family in (1, 2, 3):
            self.assertEqual(wire.generation_destinations(family), 7)
        for family in (4, 5):
            self.assertEqual(wire.generation_destinations(family), 24)

    def test_hint_and_page_bounds(self):
        for length in (0, 64):
            request = self.request(wire.Operation.ENROLL, payload=struct.pack("<IB", 1, length) + b"x" * length)
            self.assertEqual(wire.decode_request(wire.encode_request(request)), request)
        for payload in (bytes(4), struct.pack("<IB", 1, 65) + b"x" * 65, struct.pack("<IB", 1, 4)):
            with self.assertRaises(ValueError):
                wire.encode_request(self.request(wire.Operation.ENROLL, payload=payload))
        for limit in (0, 9):
            with self.assertRaises(ValueError):
                wire.encode_request(self.request(wire.Operation.RECONCILE, payload=struct.pack("<QB", 0, limit)))
        for count in (0, 8):
            payload = struct.pack("<BBQ", count, 0, count) + bytes(count * wire.EVENT_SIZE)
            response = wire.Response(wire.Operation.RECONCILE, b"x" * 16, wire.Result.OK, 1, count, payload)
            encoded = wire.encode_response(response)
            self.assertEqual(wire.decode_response(encoded), response)
            self.assertLessEqual(len(encoded), 902)
        for payload in (bytes(9), struct.pack("<BBQ", 9, 0, 9) + bytes(9 * wire.EVENT_SIZE), struct.pack("<BBQ", 0, 2, 0)):
            with self.assertRaises(ValueError):
                wire.encode_response(wire.Response(wire.Operation.RECONCILE, b"x" * 16, wire.Result.OK, 1, 0, payload))

    def test_error_replies_cannot_be_mistaken_for_success_payloads(self):
        for result in wire.Result:
            if result == wire.Result.OK:
                continue
            response = wire.Response(wire.Operation.SUBMIT, b"x" * 16, result, 0, 0, b"")
            self.assertEqual(wire.decode_response(wire.encode_response(response)), response)
            with self.assertRaises(ValueError):
                wire.encode_response(wire.Response(wire.Operation.SUBMIT, b"x" * 16, result, 0, 0, b"unexpected"))
        response = bytearray(wire.encode_response(wire.Response(wire.Operation.STATUS, b"x" * 16, wire.Result.OK, 1, 0, bytes(wire.SNAPSHOT_SIZE))))
        for offset, value in ((24, 0), (24, 255), (26, 1)):
            changed = bytearray(response)
            changed[offset] = value
            with self.assertRaises(ValueError):
                wire.decode_response(bytes(changed))

    def test_refusal_reason_rides_only_on_version_3_refusals_and_returns(self):
        def response(version=wire.VERSION_REFUSAL_REASON, operation=wire.Operation.SUBMIT,
                     result=wire.Result.ILLEGAL_POKEMON, refusal=wire.Refusal.NAME):
            return wire.Response(operation, b"x" * 16, result, 0, 0, b"", version, refusal)
        for refusal in set(wire.Refusal) - {wire.Refusal.UNKNOWN_SAVE}:
            packet = wire.encode_response(response(refusal=refusal))
            self.assertEqual(struct.unpack_from("<H", packet, 26)[0], refusal)
            self.assertEqual(wire.decode_response(packet).refusal, refusal)
        collected = wire.Response(wire.Operation.COLLECT, b"x" * 16, wire.Result.OK, 1, 1,
                                  bytes(wire.RESPONSE_SIZES[wire.Operation.COLLECT]), refusal=wire.Refusal.NAME)
        self.assertEqual(wire.decode_response(wire.encode_response(collected)), collected)
        for changes in ({"version": 1}, {"version": wire.VERSION_SERVER_RETURNS},
                        {"operation": wire.Operation.CANCEL}, {"result": wire.Result.CONFLICT},
                        {"operation": wire.Operation.COLLECT}):
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                wire.encode_response(response(**changes))
        packet = bytearray(wire.encode_response(response()))
        packet[26] = 7
        with self.assertRaises(ValueError):
            wire.decode_response(bytes(packet))

    def test_unknown_save_rides_only_on_version_3_unauthenticated_replies(self):
        for operation in (wire.Operation.STATUS, wire.Operation.SUBMIT, wire.Operation.RECONCILE):
            unknown = wire.Response(operation, b"x" * 16, wire.Result.UNAUTHENTICATED, 0, 0, b"",
                                    wire.VERSION_REFUSAL_REASON, wire.Refusal.UNKNOWN_SAVE)
            with self.subTest(operation=operation):
                self.assertEqual(wire.decode_response(wire.encode_response(unknown)), unknown)
        for changes in ({"version": 1}, {"version": wire.VERSION_SERVER_RETURNS},
                        {"result": wire.Result.ILLEGAL_POKEMON}, {"result": wire.Result.CONFLICT}):
            fields = dict(operation=wire.Operation.SUBMIT, request_id=b"x" * 16, result=wire.Result.UNAUTHENTICATED,
                          next_counter=0, event_highwater=0, payload=b"", version=wire.VERSION_REFUSAL_REASON,
                          refusal=wire.Refusal.UNKNOWN_SAVE) | changes
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                wire.encode_response(wire.Response(**fields))

    def test_debug_repr_does_not_expose_credentials_or_payloads(self):
        request = self.request(credential=b"private credential material!!!!!", payload=b"sensitive bytes!")
        self.assertNotIn("private credential", repr(request))
        self.assertNotIn("sensitive bytes", repr(request))
        self.assertNotIn("save_id=", repr(request))


class SaveLayoutTests(unittest.TestCase):
    LAYOUTS = (("src/client/core/save-layouts/save-layout.json", "src/client/games/upstream.json"),
               ("src/client/core/save-layouts/save-layout-hgss.json", "src/client/games/upstream-pokeheartgold.json"),
               ("src/client/core/save-layouts/save-layout-dp.json", "src/client/games/upstream-pokediamond.json"))

    def test_journal_erase_sectors_do_not_overlap_any_retail_block(self):
        for path, pin in self.LAYOUTS:
            with self.subTest(layout=path):
                self.check_layout(json.loads((ROOT / path).read_text()),
                                  json.loads((ROOT / pin).read_text()))

    def test_journal_codec_names_every_record_section(self):
        source = (ROOT / "src/client/core/include/wonder_trade/journal_layout.h").read_text()
        layout = json.loads((ROOT / "src/client/core/save-layouts/save-layout.json").read_text())
        body = re.search(r"enum \{\n(    WT_REC_.*?)\n\};", source, re.S).group(1)
        offsets = {name: int(value) for name, value in re.findall(r"(WT_REC_\w+) = (\d+)", body)}
        values = list(offsets.values())
        self.assertEqual(values, sorted(values))
        self.assertEqual(len(set(values)), len(values))
        self.assertLess(values[-1], layout["record_size"])
        named = {"header": "WT_REC_FORMAT", "identity": "WT_REC_SAVE_ID", "progress": "WT_REC_NEXT_COUNTER",
                 "transaction": "WT_REC_OPERATION", "pokemon_images": "WT_REC_ORIGINAL",
                 "transport_private_state": "WT_REC_ENTROPY_FORMAT", "pending_request": "WT_REC_PENDING_REQUEST",
                 "reserved_zero": "WT_REC_RESERVED", "sha256": "WT_REC_DIGEST", "commit_tag": "WT_REC_COMMIT"}
        for section in layout["record_sections"]:
            with self.subTest(section=section["name"]):
                self.assertEqual(offsets[named[section["name"]]], section["offset"])
        # No numeric record offset is left outside the named layout.
        code = (ROOT / "src/client/core/src/wonder_trade/journal.c").read_text()
        self.assertFalse(re.findall(r"\b(?:record|partial|complete) \+ \d", code))

    def test_flash_addresses_and_sizes_match_each_game(self):
        header = (ROOT / "src/client/core/include/wonder_trade/journal_layout.h").read_text()
        constants = {name: int(value, 0) for name, value in
                     re.findall(r"^#define (WT_\w+) (0x[0-9A-F]+|[0-9]+)$", header, re.M)}
        for suffix, family in (("", "GEN4"), ("-dp", "GEN4"), ("-hgss", "GEN4"),
                               ("-bw", "BW"), ("-b2w2", "B2W2")):
            layout = json.loads((ROOT / f"src/client/core/save-layouts/save-layout{suffix}.json").read_text())
            with self.subTest(layout=suffix):
                self.assertEqual([constants[f"WT_{family}_BANK_{bank}"] for bank in "AB"], layout["journal_banks"])
                self.assertEqual(constants["WT_JOURNAL_RECORD_SIZE"], layout["record_size"])
                commit, = (section for section in layout["record_sections"] if section["name"] == "commit_tag")
                self.assertEqual(constants["WT_JOURNAL_COMMIT_SIZE"], commit["size"])

    def test_games_share_one_journal_record_format(self):
        platinum, *others = (json.loads((ROOT / path).read_text()) for path, _ in self.LAYOUTS)
        targets = set(platinum["verified_targets"])
        for other in others:
            for key in ("version", "flash_size", "half_size", "journal_banks", "bank_reserved_size",
                        "record_size", "record_sections"):
                self.assertEqual(platinum[key], other[key], key)
            self.assertFalse(targets & set(other["verified_targets"]))
            targets |= set(other["verified_targets"])

    def test_hgss_layout_matches_the_pinned_decompilation(self):
        """Values derived from pokeheartgold's save.c/save_arrays.c and the linked size functions."""
        layout = json.loads((ROOT / "src/client/core/save-layouts/save-layout-hgss.json").read_text())
        regions = {region["name"]: (region["offset"], region["size"]) for region in layout["retail_regions_per_half"]}
        # Two slots: general then PC boxes, each with a 16-byte footer, aligned to 0x100.
        self.assertEqual(regions["general"], (0, 0xF628))
        self.assertEqual(regions["boxes"], (0xF700, 18 * 0x1000 + 0x2FC + 4 + 16))
        # Extra chunks start at SAVE_PAGE_MAX (35) + {0, 3, 4, 6, 8, 10} sectors with a 16-byte footer;
        # the mirror copy is 64 sectors (one half) later.
        self.assertEqual([offset for offset, _ in list(regions.values())[2:]],
                         [(35 + n) * 0x1000 for n in (0, 3, 4, 6, 8, 10)])
        self.assertEqual(regions["hall_of_fame"][1], 30 * (6 * 0x3C + 4) + 8 + 16)
        self.assertEqual(regions["frontier"][1], 0xBA0 + 16)
        self.assertEqual(max(offset + size for offset, size in regions.values()), 0x2ED60)
        self.assertEqual(layout["block_footer"]["size"], struct.calcsize(layout["block_footer"]["format"]))

    def test_dp_layout_matches_the_pinned_decompilation(self):
        """Values derived from pokediamond's save.c/save_arrays.c and the linked size functions."""
        layout = json.loads((ROOT / "src/client/core/save-layouts/save-layout-dp.json").read_text())
        regions = {region["name"]: (region["offset"], region["size"]) for region in layout["retail_regions_per_half"]}
        # The 36 size functions of UNK_020EE700, identical in the Diamond and Pearl ARM9s.
        sizes = [0x5C, 0x2C, 0x590, 0x774, 0x3AC, 0xE8, 0xA0, 0x13C, 0x1E0, 0x880, 0x74C, 0x1400,
                 0x9B4, 0x20, 0x834, 0x460, 0x320, 0x108, 0x460, 0x620, 0x14C, 0x170, 0x3EC, 0xD00,
                 0xE, 0x114, 0xF4, 0xB88, 0xEA0, 0x7C0, 0xFF8, 0x1354, 0x688, 0x28, 0x8, 0x121C8]
        # SaveArray_sizeof always adds 1..4 bytes; each slot ends with a 20-byte footer.
        padded = [size + 4 - size % 4 for size in sizes]
        self.assertEqual(regions["general"], (0, sum(padded[:35]) + 20))
        self.assertEqual(regions["boxes"], (sum(padded[:35]) + 20, padded[35] + 20))
        # Both slots are packed without alignment and fit SAVE_PAGE_MAX (32) sectors.
        self.assertLessEqual(sum(regions["boxes"]), 32 * 0x1000)
        # Extra chunks UNK_020EE6E0: Hall of Fame at sector 32 and the 0x1354-byte
        # chunk at sector 35, each with a 16-byte footer; mirrors are 64 sectors later.
        self.assertEqual(regions["hall_of_fame"], (32 * 0x1000, 0x2AB0 + 16))
        self.assertEqual(regions["extra_chunk_1"], (35 * 0x1000, 0x1354 + 16))
        self.assertEqual(max(offset + size for offset, size in regions.values()), 0x24364)

    def check_layout(self, layout, pin):
        self.assertEqual(layout["upstream_revision"], pin["revision"])
        self.assertEqual(layout["block_footer"]["size"], struct.calcsize(layout["block_footer"]["format"]))
        ranges = []
        for half in (0, layout["half_size"]):
            for region in layout["retail_regions_per_half"]:
                ranges.append((half + region["offset"], half + region["offset"] + region["size"], region["name"]))
        for bank in layout["journal_banks"]:
            self.assertEqual(bank % layout["bank_reserved_size"], 0)
            ranges.append((bank, bank + layout["bank_reserved_size"], "journal"))
        ranges.sort()
        for start, end, _ in ranges:
            self.assertTrue(0 <= start < end <= layout["flash_size"])
        for previous, current in zip(ranges, ranges[1:]):
            self.assertLessEqual(previous[1], current[0], (previous, current))
        sections = layout["record_sections"]
        end = 0
        for section in sections:
            self.assertEqual(section["offset"], end)
            self.assertGreater(section["size"], 0)
            end += section["size"]
        self.assertEqual(end, layout["record_size"])
        self.assertLessEqual(end, layout["bank_reserved_size"])
        sizes = {section["name"]: section["size"] for section in sections}
        self.assertGreaterEqual(sizes["pokemon_images"], 3 * 236 + 2 * 136)
        self.assertGreaterEqual(sizes["identity"], 16 + 32 + 16)
        self.assertGreaterEqual(sizes["pending_request"], 8 + wire.REQUEST.size + max(wire.REQUEST_SIZES.values()))


class GenVSaveLayoutTests(unittest.TestCase):
    """Black/White and Black 2/White 2: the journal shares the musical distribution area."""

    LAYOUTS = ("src/client/core/save-layouts/save-layout-bw.json", "src/client/core/save-layouts/save-layout-b2w2.json")

    @staticmethod
    def used(block_size, blocks=1, end=None):
        """Bytes a save reads and writes: each block 4-aligned, with its 4-byte footer, padded to 0x100,
        then the CRC table (padded to 4) and the 16-byte save footer (savedata.c SaveData_BuildTable)."""
        if end is None:
            size = (block_size + 3) // 4 * 4 + 4
            end = blocks * (size + -size % 0x100)
        return end + (blocks + blocks % 2) * 2 + 16

    def load(self, path):
        return json.loads((ROOT / path).read_text())

    def test_layouts_match_the_save_tables(self):
        """Offsets from pokebw2's save_table.c and aletheia's _MainSaveDesc/_ExtraSaveDescs (0x0209D938);
        used sizes from the linked size functions."""
        regions = {r["name"]: (r["offset"], r["size"], r["used"])
                   for r in self.load("src/client/core/save-layouts/save-layout-b2w2.json")["retail_regions"]}
        self.assertEqual(regions["main"], (0, 0x26000, self.used(0, 73, 0x25F00)))
        self.assertEqual(regions["main_backup"], (0x26000, 0x26000, self.used(0, 73, 0x25F00)))
        self.assertEqual(regions["musical_distribution"], (0x55800, 0x18000, self.used(0x17C00)))
        self.assertEqual(regions["battle_video_3"], (0x50E00, 0x1A00, self.used(0x18A4)))
        self.assertEqual(regions["hall_of_fame_backup"], (0x75800, 0x1800, self.used(0x155C)))
        self.assertEqual(regions["extra_block_20"], (0x7DC00, 0x400, self.used(0xC8)))
        self.assertEqual(regions["dream_radar"][:2], (0x7F000, 0x98))
        regions = {r["name"]: (r["offset"], r["size"], r["used"])
                   for r in self.load("src/client/core/save-layouts/save-layout-bw.json")["retail_regions"]}
        self.assertEqual(regions["main"], (0, 0x24000, self.used(0, 69, 0x23F00)))
        self.assertEqual(regions["battle_video_0"][:2], (0x48000, 0x2000))
        self.assertEqual(regions["battle_video_0_backup"][:2], (0x4A000, 0x2000))
        self.assertEqual(regions["musical_distribution"][:2], (0x56000, 0x20000))
        self.assertEqual(regions["save_outside"][:2], (0x7F800, 0x800))

    def test_journal_and_persistence_page_avoid_every_other_save_area(self):
        platinum = self.load("src/client/core/save-layouts/save-layout.json")
        for path in self.LAYOUTS:
            with self.subTest(layout=path):
                layout = self.load(path)
                for key in ("version", "record_size", "record_sections"):
                    self.assertEqual(layout[key], platinum[key], key)
                regions = sorted((r["offset"], r["offset"] + r["size"], r) for r in layout["retail_regions"])
                for start, end, region in regions:
                    self.assertTrue(0 <= start < end <= layout["flash_size"], region)
                    self.assertLessEqual(region["used"], region["size"], region)
                for previous, current in zip(regions, regions[1:]):
                    self.assertLessEqual(previous[1], current[0], (previous[2], current[2]))
                host = next(r for r in layout["retail_regions"] if r["name"] == layout["journal_host_region"])
                banks = layout["journal_banks"]
                size = layout["bank_reserved_size"]
                self.assertEqual((len(banks), size, layout["record_size"]), (2, 4096, 4096))
                self.assertEqual(banks[1], banks[0] + size)
                for bank in banks:
                    self.assertEqual(bank % 0x1000, 0)
                    self.assertTrue(host["offset"] <= bank and bank + size <= host["offset"] + host["size"])
                page = (layout["persistence_address"], layout["persistence_address"] + layout["persistence_size"])
                self.assertEqual(layout["persistence_size"], 32)
                for start, end, region in regions:
                    if region is not host:
                        for bank in banks:
                            self.assertFalse(bank < end and start < bank + size, region)
                    self.assertFalse(page[0] < start + region["used"] and start < page[1], region)
                for write in layout["delete_save_writes"]:
                    for start, end in [(bank, bank + size) for bank in banks] + [page]:
                        self.assertFalse(start < write["offset"] + write["size"] and write["offset"] < end, write)

    def test_bw_journal_bank_replaces_the_musical_footer_with_reserved_zero_bytes(self):
        layout = self.load("src/client/core/save-layouts/save-layout-bw.json")
        host = next(r for r in layout["retail_regions"] if r["name"] == "musical_distribution")
        footer = host["offset"] + host["used"] - layout["save_footer"]["size"]
        bank = next(b for b in layout["journal_banks"] if b <= footer < b + layout["bank_reserved_size"])
        reserved = next(s for s in layout["record_sections"] if s["name"] == "reserved_zero")
        self.assertTrue(reserved["offset"] <= footer - bank
                        and footer - bank + layout["save_footer"]["size"] <= reserved["offset"] + reserved["size"])

    def test_client_family_constants_match_the_layouts(self):
        """wonder_trade/game_family.h and persistence.h take their save values from the layout files."""
        persistence = (ROOT / "src/client/core/include/wonder_trade/persistence.h").read_text()
        family = (ROOT / "src/client/core/include/wonder_trade/game_family.h").read_text()
        for path, name in (("src/client/core/save-layouts/save-layout-bw.json", "BW"), ("src/client/core/save-layouts/save-layout-b2w2.json", "B2W2")):
            with self.subTest(layout=path):
                layout = self.load(path)
                address = re.search(rf"#define WT_PERSISTENCE_ADDRESS_{name} (0x[0-9A-F]+)", persistence).group(1)
                self.assertEqual(int(address, 16), layout["persistence_address"])
        gen5 = family[family.index("WT_FAMILY_BW || WT_GAME_FAMILY == WT_FAMILY_B2W2"):family.index("#else")]
        for layout in (self.load(path) for path in self.LAYOUTS):
            self.assertEqual(int(re.search(r"WT_GAME_SAVE_MAGIC (0x[0-9a-fA-F]+)", gen5).group(1), 16),
                             layout["footer_magic"]["international"])
            self.assertEqual(int(re.search(r"WT_GAME_BANK_RESERVED_SIZE (0x[0-9a-fA-F]+)", gen5).group(1), 16),
                             layout["bank_reserved_size"])
        gen4 = family[family.index("WT_GAME_FAMILY == WT_FAMILY_GEN4"):family.index("#elif")]
        for path in ("src/client/core/save-layouts/save-layout.json", "src/client/core/save-layouts/save-layout-hgss.json", "src/client/core/save-layouts/save-layout-dp.json"):
            layout = self.load(path)
            self.assertEqual(int(re.search(r"WT_GAME_SAVE_MAGIC (0x[0-9a-fA-F]+)", gen4).group(1), 16),
                             layout["footer_magic"]["international"])
            self.assertEqual(int(re.search(r"WT_GAME_BANK_RESERVED_SIZE (0x[0-9a-fA-F]+)", gen4).group(1), 16),
                             layout["bank_reserved_size"])

    def test_upstream_pin_matches_when_present(self):
        for path in self.LAYOUTS:
            with self.subTest(layout=path):
                layout = self.load(path)
                pin = ROOT / layout["upstream_pin"]
                if not pin.exists():
                    self.skipTest(f"{path} upstream pin not merged yet")
                self.assertEqual(json.loads(pin.read_text())["revision"], layout["upstream_revision"])


if __name__ == "__main__":
    unittest.main()
