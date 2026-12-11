#include "game/trade_theme.h"

#include <stdlib.h>
#include <string.h>
#include "game/nitrofs.h"

typedef struct ThemeFiles {
    const char *background, *window;
    unsigned tiles, map, colors, frame, frameColors;
} ThemeFiles;

static const ThemeFiles files[] = {
    [CP_FAMILY_DP] = {"graphic/worldtrade.narc", "graphic/winframe.narc", 14, 29, 7, 0, 24},
    [CP_FAMILY_PLATINUM] = {"graphic/worldtrade.narc", "graphic/pl_winframe.narc", 14, 29, 7, 0, 24},
    [CP_FAMILY_HGSS] = {"a/0/2/1", "a/0/3/8", 12, 14, 13, 0, 25},
    [CP_FAMILY_BW] = {"a/0/9/6", "a/0/0/5", 13, 31, 3, 9, 3},
    [CP_FAMILY_B2W2] = {"a/0/9/5", "a/0/0/5", 13, 31, 3, 8, 3},
};

static int Unpack10(const uint8_t *src, unsigned size, uint8_t *dst, unsigned limit)
{
    unsigned in = 4, out = 0;
    while (out < limit && in < size) {
        unsigned flags = src[in++];
        for (unsigned bit = 128; bit && out < limit; bit >>= 1) {
            if (in >= size) return CP_ERR_FORMAT;
            unsigned byte = src[in++];
            if (!(flags & bit)) {
                dst[out++] = (uint8_t)byte;
                continue;
            }
            if (in >= size) return CP_ERR_FORMAT;
            unsigned count = (byte >> 4) + 3, distance = ((byte & 15) << 8) + src[in++] + 1;
            if (distance > out || count > limit - out) return CP_ERR_FORMAT;
            for (unsigned i = 0; i < count; ++i, ++out) dst[out] = dst[out - distance];
        }
    }
    return out == limit ? CP_OK : CP_ERR_FORMAT;
}

enum { RESOURCE_MAX = CP_THEME_MAX_TILES * 32 + 128 };

typedef struct ThemeScratch {
    uint8_t data[RESOURCE_MAX], packed[RESOURCE_MAX];
} ThemeScratch;

static int Member(const CpNarc *arc, unsigned index, const char *magic, const char *block,
                  ThemeScratch *scratch, unsigned *blockEnd)
{
    CpRomFile member;
    uint8_t header[4], *data = scratch->data;
    if (CpNarc_Member(arc, index, &member) || CpRomFile_Read(&member, 0, header, 4)) return CP_ERR_IO;
    unsigned size = member.size;
    if (header[0] == 0x10) {
        uint8_t *packed = scratch->packed;
        size = CpLe32(header) >> 8;
        if (size > RESOURCE_MAX || member.size > RESOURCE_MAX ||
            CpRomFile_Read(&member, 0, packed, member.size) || Unpack10(packed, member.size, data, size))
            return CP_ERR_FORMAT;
    } else if (size > RESOURCE_MAX || CpRomFile_Read(&member, 0, data, size)) return CP_ERR_IO;
    if (size < 24 || memcmp(data, magic, 4) || CpLe32(data + 8) != size || CpLe16(data + 12) != 16 ||
        memcmp(data + 16, block, 4)) return CP_ERR_FORMAT;
    unsigned blockSize = CpLe32(data + 20);
    if (blockSize < 8 || blockSize > size - 16) return CP_ERR_FORMAT;
    *blockEnd = 16 + blockSize;
    return CP_OK;
}

static int Tiles(ThemeScratch *scratch, const CpNarc *arc, unsigned index, uint8_t *out, unsigned capacity, unsigned *count)
{
    const uint8_t *data = scratch->data;
    unsigned end;
    if (Member(arc, index, "RGCN", "RAHC", scratch, &end) || end < 48 ||
        CpLe32(data + 28) != 3 || CpLe32(data + 44) != 24) return CP_ERR_FORMAT;
    unsigned bytes = CpLe32(data + 40);
    if (!bytes || bytes % 32 || bytes > end - 48) return CP_ERR_FORMAT;
    unsigned used = bytes < capacity ? bytes : capacity;
    memcpy(out, data + 48, used);
    *count = used / 32;
    return CP_OK;
}

static int Palette(ThemeScratch *scratch, const CpNarc *arc, unsigned index, uint16_t palette[16])
{
    const uint8_t *data = scratch->data;
    unsigned end;
    if (Member(arc, index, "RLCN", "TTLP", scratch, &end) || end < 72 ||
        CpLe32(data + 24) != 3 || CpLe32(data + 36) != 16 ||
        CpLe32(data + 32) < 32 || CpLe32(data + 32) > end - 40) return CP_ERR_FORMAT;
    for (unsigned i = 0; i < 16; ++i) palette[i] = CpLe16(data + 40 + i * 2);
    return CP_OK;
}

static int Backdrop(ThemeScratch *scratch, const CpNarc *arc, unsigned index, unsigned tiles, uint16_t *map)
{
    const uint8_t *data = scratch->data;
    unsigned end;
    if (Member(arc, index, "RCSN", "NRCS", scratch, &end) || end < 36 ||
        CpLe16(data + 24) != 256 || CpLe16(data + 26) < 192 ||
        CpLe32(data + 32) < CP_THEME_MAP_SIZE * 2 || CpLe32(data + 32) > end - 36) return CP_ERR_FORMAT;
    for (unsigned i = 0; i < CP_THEME_MAP_SIZE; ++i) {
        uint16_t entry = CpLe16(data + 36 + i * 2);
        if ((entry & 1023u) >= tiles || entry >> 12) return CP_ERR_FORMAT;
        map[i] = entry;
    }
    return CP_OK;
}

int CpTradeTheme_Load(const CpReader *reader, CpFamily family, CpTradeTheme *out)
{
    CpNarc background, window;
    unsigned tiles, frameTiles;
    out->tileCount = 0;
    if ((unsigned)family >= sizeof(files) / sizeof(*files) || !files[family].window) return CP_ERR_UNSUPPORTED;
    const ThemeFiles *art = &files[family];
    if (CpNarc_OpenPath(reader, art->background, &background) || CpNarc_OpenPath(reader, art->window, &window))
        return CP_ERR_FORMAT;
    ThemeScratch *scratch = malloc(sizeof(*scratch));
    if (!scratch) return CP_ERR_IO;
    int failed = Tiles(scratch, &background, art->tiles, out->tiles, sizeof(out->tiles), &tiles) ||
        Backdrop(scratch, &background, art->map, tiles, out->backdrop) ||
        Palette(scratch, &background, art->colors, out->backdropPalette) ||
        Tiles(scratch, &window, art->frame, out->frame, sizeof(out->frame), &frameTiles) || frameTiles != 9 ||
        Palette(scratch, &window, art->frameColors, out->framePalette);
    free(scratch);
    if (failed) return CP_ERR_FORMAT;
    out->tileCount = tiles;
    return CP_OK;
}
