#include "game/trade_theme.h"

#include <stdlib.h>
#include <string.h>
#include "game/nitrofs.h"

typedef struct ThemeFiles {
    const char *background, *window;
    unsigned tiles, map, colors, frame, frameColors;
} ThemeFiles;

static const ThemeFiles files[] = {
    [CP_FAMILY_DP] = {"graphic/worldtrade.narc", "graphic/winframe.narc", 14, 29, 4, 0, 24},
    [CP_FAMILY_PLATINUM] = {"graphic/worldtrade.narc", "graphic/pl_winframe.narc", 14, 29, 4, 0, 24},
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

/* The largest supported resource is the Sinnoh GTS sprite sheet (22 KiB). */
enum { RESOURCE_MAX = 24 * 1024 };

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

static int ReadTiles(ThemeScratch *scratch, const CpNarc *arc, unsigned index, unsigned *count)
{
    const uint8_t *data = scratch->data;
    unsigned end;
    if (Member(arc, index, "RGCN", "RAHC", scratch, &end) || end < 48 ||
        CpLe32(data + 28) != 3 || CpLe32(data + 44) != 24) return CP_ERR_FORMAT;
    unsigned bytes = CpLe32(data + 40);
    if (!bytes || bytes % 32 || bytes > end - 48) return CP_ERR_FORMAT;
    *count = bytes / 32;
    return CP_OK;
}

static int Tiles(ThemeScratch *scratch, const CpNarc *arc, unsigned index, uint8_t *out, unsigned capacity, unsigned *count)
{
    if (ReadTiles(scratch, arc, index, count)) return CP_ERR_FORMAT;
    unsigned bytes = *count * 32;
    unsigned used = bytes < capacity ? bytes : capacity;
    memcpy(out, scratch->data + 48, used);
    *count = used / 32;
    return CP_OK;
}

static int Palette(ThemeScratch *scratch, const CpNarc *arc, unsigned index, unsigned bank, uint16_t palette[16])
{
    const uint8_t *data = scratch->data;
    unsigned end;
    if (Member(arc, index, "RLCN", "TTLP", scratch, &end) || end < 72 ||
        CpLe32(data + 24) != 3 || CpLe32(data + 36) != 16 ||
        bank >= CpLe32(data + 32) / 32 || CpLe32(data + 32) > end - 40) return CP_ERR_FORMAT;
    for (unsigned i = 0; i < 16; ++i) palette[i] = CpLe16(data + 40 + bank * 32 + i * 2);
    return CP_OK;
}

static int ReadMap(ThemeScratch *scratch, const CpNarc *arc, unsigned index)
{
    const uint8_t *data = scratch->data;
    unsigned end;
    if (Member(arc, index, "RCSN", "NRCS", scratch, &end) || end < 36 ||
        CpLe16(data + 24) != 256 || CpLe16(data + 26) < 192 ||
        CpLe32(data + 32) < CP_THEME_MAP_SIZE * 2 || CpLe32(data + 32) > end - 36) return CP_ERR_FORMAT;
    return CP_OK;
}

static int MapRows(ThemeScratch *scratch, const CpNarc *arc, unsigned index, unsigned tiles,
                   unsigned bank, unsigned rows, uint16_t *map)
{
    if (ReadMap(scratch, arc, index)) return CP_ERR_FORMAT;
    const uint8_t *data = scratch->data;
    for (unsigned i = 0; i < rows * 32; ++i) {
        uint16_t entry = CpLe16(data + 36 + i * 2);
        if ((entry & 1023u) >= tiles || (entry >> 12) != bank) return CP_ERR_FORMAT;
        map[i] = entry & 0x0fffu;
    }
    return CP_OK;
}

/* Resolve NSCR flip flags as the sliced pieces may be repeated at different widths. */
static void MapTile(const uint8_t *tiles, unsigned entry, uint8_t *dest)
{
    const uint8_t *tile = tiles + (entry & 1023u) * 32;
    for (unsigned y = 0; y < 8; ++y) {
        for (unsigned x = 0; x < 4; ++x) {
            unsigned byte = tile[(entry & 0x800 ? 7 - y : y) * 4 + (entry & 0x400 ? 3 - x : x)];
            dest[y * 4 + x] = (uint8_t)(entry & 0x400 ? (byte >> 4) | (byte << 4) : byte);
        }
    }
}

static int SinnohChrome(ThemeScratch *scratch, const CpNarc *arc, CpFamily family, unsigned tiles, CpTradeTheme *out)
{
    static const unsigned menuX[] = {7, 8, 15, 23, 24};
    static const unsigned panelY[] = {1, 6, 12};
    const unsigned panelX[] = {family == CP_FAMILY_DP ? 1u : 0u, 10, family == CP_FAMILY_DP ? 30u : 31u};
    uint16_t panelEntries[9];
    unsigned count;
    if (ReadMap(scratch, arc, 30)) return CP_ERR_FORMAT;
    for (unsigned y = 0; y < CP_THEME_BUTTON_ROWS; ++y) {
        for (unsigned x = 0; x < CP_THEME_BUTTON_COLS; ++x) {
            unsigned entry = CpLe16(scratch->data + 36 + 2 * ((5 + y) * 32 + menuX[x]));
            if ((entry & 1023u) >= tiles || entry >> 12 != 1) return CP_ERR_FORMAT;
            MapTile(out->tiles, entry, out->button[0] + 32 * (y * CP_THEME_BUTTON_COLS + x));
        }
    }
    memcpy(out->button[1], out->button[0], sizeof(out->button[0]));
    if (Palette(scratch, arc, 4, 1, out->buttonPalette[0]) || ReadMap(scratch, arc, 25)) return CP_ERR_FORMAT;
    memcpy(out->buttonPalette[1], out->buttonPalette[0], sizeof(out->buttonPalette[0]));
    for (unsigned y = 0; y < 3; ++y) {
        for (unsigned x = 0; x < 3; ++x) {
            panelEntries[y * 3 + x] = CpLe16(scratch->data + 36 + 2 * (panelY[y] * 32 + panelX[x]));
        }
    }
    if (ReadTiles(scratch, arc, 17, &count)) return CP_ERR_FORMAT;
    for (unsigned i = 0; i < 9; ++i) {
        unsigned entry = panelEntries[i];
        if ((entry & 1023u) >= count || entry >> 12 != 2) return CP_ERR_FORMAT;
        MapTile(scratch->data + 48, entry, out->panel + 32 * i);
    }
    if (Palette(scratch, arc, 7, 2, out->panelPalette) ||
        Tiles(scratch, arc, 18, out->cursor, sizeof(out->cursor), &count) || count != 4 ||
        Palette(scratch, arc, 9, 0, out->cursorPalette)) return CP_ERR_FORMAT;
    out->hasCursor = 1;
    return CP_OK;
}

static int MenuChrome(ThemeScratch *scratch, const CpReader *reader, const CpNarc *background,
                      CpFamily family, unsigned tiles, CpTradeTheme *out)
{
    if (family == CP_FAMILY_DP || family == CP_FAMILY_PLATINUM)
        return SinnohChrome(scratch, background, family, tiles, out);

    int johto = family == CP_FAMILY_HGSS;
    const char *path = johto ? "a/1/6/5" : family == CP_FAMILY_BW ? "a/0/8/3" : "a/0/8/2";
    CpNarc menu;
    unsigned count;
    if (CpNarc_OpenPath(reader, path, &menu) || ReadTiles(scratch, &menu, johto ? 1 : 32, &count) ||
        count < (johto ? 24u : 9u)) return CP_ERR_FORMAT;
    const unsigned rows[CP_THEME_BUTTON_ROWS] = {0, 1, 1, johto ? 3u : 2u};
    static const unsigned columns[CP_THEME_BUTTON_COLS] = {0, 1, 1, 1, 2};
    for (unsigned state = 0; state < 2; ++state) {
        for (unsigned y = 0; y < CP_THEME_BUTTON_ROWS; ++y) {
            unsigned row = rows[y];
            for (unsigned x = 0; x < CP_THEME_BUTTON_COLS; ++x) {
                unsigned column = columns[x];
                unsigned source = (johto ? state * 12 : 0) + row * 3 + column;
                uint8_t *dest = out->button[state] + 32 * (CP_THEME_BUTTON_COLS * y + x);
                if (johto && row == 1 && column == 1) {
                    /* The field menu fills its text window over the center of the frame. */
                    memset(dest, state ? 0x66 : 0x33, 32);
                } else {
                    memcpy(dest, scratch->data + 48 + source * 32, 32);
                }
            }
        }
    }
    for (unsigned state = 0; state < 2; ++state) {
        if (Palette(scratch, &menu, johto ? 0 : 31, johto ? 0 : 1 - state, out->buttonPalette[state]))
            return CP_ERR_FORMAT;
    }
    memcpy(out->panel, out->frame, sizeof(out->panel));
    memcpy(out->panelPalette, out->framePalette, sizeof(out->panelPalette));
    if (!johto) {
        if (MapRows(scratch, background, 32, tiles, 1, CP_THEME_HEADER_ROWS, out->header) ||
            Palette(scratch, background, 3, 1, out->headerPalette)) return CP_ERR_FORMAT;
        out->headerRows = CP_THEME_HEADER_ROWS;
    }
    return CP_OK;
}

int CpTradeTheme_Load(const CpReader *reader, CpFamily family, CpTradeTheme *out)
{
    CpNarc background, window;
    unsigned tiles, frameTiles;
    out->family = CP_FAMILY_NONE;
    out->tileCount = out->headerRows = out->hasCursor = 0;
    if ((unsigned)family >= sizeof(files) / sizeof(*files) || !files[family].window) return CP_ERR_UNSUPPORTED;
    const ThemeFiles *art = &files[family];
    if (CpNarc_OpenPath(reader, art->background, &background) || CpNarc_OpenPath(reader, art->window, &window))
        return CP_ERR_FORMAT;
    ThemeScratch *scratch = malloc(sizeof(*scratch));
    if (!scratch) return CP_ERR_IO;
    int failed = Tiles(scratch, &background, art->tiles, out->tiles, sizeof(out->tiles), &tiles) ||
        MapRows(scratch, &background, art->map, tiles, 0, 24, out->backdrop) ||
        Palette(scratch, &background, art->colors, 0, out->backdropPalette) ||
        Tiles(scratch, &window, art->frame, out->frame, sizeof(out->frame), &frameTiles) || frameTiles != 9 ||
        Palette(scratch, &window, art->frameColors, 0, out->framePalette) ||
        MenuChrome(scratch, reader, &background, family, tiles, out);
    free(scratch);
    if (failed) return CP_ERR_FORMAT;
    out->family = family;
    out->tileCount = tiles;
    return CP_OK;
}
