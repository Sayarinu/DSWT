"""Small synthetic load images, without cartridge or SDK material."""
import hashlib
import struct


ARM9, WIFI = 0x02004000, 0x02210000
ARM9_AT, OVERLAY_AT = 0x4000, 0x5000
FAT, TABLE = 0x4800, 0x4900
WT = (b"wt.dswt.games:443\0" + bytes.fromhex("01020304bb01")
      + hashlib.sha256(b"current pin").digest() + hashlib.sha256(b"next pin").digest() + b"/wt/v1\0")
SYMBOLS = {"fsi_def_digest_key": ARM9 + 0x100, "SDK_OVERLAY_DIGEST": ARM9 + 0x200,
           "SDK_OVERLAY_DIGEST_END": ARM9 + 0x228}


def cartridge(code):
    gen5 = code.startswith(b"IR")
    data = bytearray(b"\xff" * 0x20000)
    data[:OVERLAY_AT] = bytes(OVERLAY_AT)
    data[0x0c:0x10] = code
    struct.pack_into("<4I", data, 0x20, ARM9_AT, ARM9, ARM9, 0x400)
    struct.pack_into("<4I", data, 0x48, FAT, 16, TABLE, 64)
    data[ARM9_AT:ARM9_AT + len(WT)] = WT
    body = bytearray(4096)
    hosts = [b"http://conntest.nintendowifi.net/", b"https://nas.nintendowifi.net/ac",
             b"https://nas.test.nintendowifi.net/ac", b"https://nas.dev.nintendowifi.net/ac",
             b"https://nas.nintendowifi.net/ac", b"%s.available.gs.nintendowifi.net",
             b"gpcm.gs.nintendowifi.net", b"gpsp.gs.nintendowifi.net", b"%s.master.gs.nintendowifi.net",
             b"%s.ms%d.gs.nintendowifi.net", b"natneg1.gs.nintendowifi.net", b"natneg2.gs.nintendowifi.net"]
    if gen5:
        hosts.extend((b"natneg3.gs.nintendowifi.net", b"http://%s.comp.pubsvs.gs.nintendowifi.net/CompetitionService",
                      b"https://%s.auth.pubsvs.gs.nintendowifi.net/AuthService"))
        hosts.extend((b"https://pkvldtprod.nintendo.co.jp/pokemon/validate",
                      b"http://pkvldttest.nintendo.co.jp/pokemon/validate",
                      b"https://pkvldtdev.nintendo.co.jp/pokemon/validate"))
        # A second copy in a module with no nintendowifi.net strings.
        validation = hosts[-3] + b"\0"
        data[ARM9_AT + 0x280:ARM9_AT + 0x280 + len(validation)] = validation
    strings = b"\0".join(hosts) + b"\0"
    body[0x800:0x800 + len(strings)] = strings
    namespace = b"syachi2ds/web/" if gen5 else b"pokemondpds/"
    gts = b"http://gamestats2.gs.nintendowifi.net/" + namespace + b"worldexchange/search.asp\0"
    for oid, (at, image) in enumerate(((OVERLAY_AT, body), (OVERLAY_AT + len(body), gts))):
        data[at:at + len(image)] = image
        struct.pack_into("<8I", data, TABLE + oid * 32, oid, WIFI, len(image), 0, 0, 0, oid, (2 << 24) if gen5 else 0)
        struct.pack_into("<II", data, FAT + oid * 8, at, at + len(image))
    struct.pack_into("<I", data, 0x80, at + len(image))
    return bytes(data)
