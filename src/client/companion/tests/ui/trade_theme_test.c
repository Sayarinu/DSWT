#include "game/trade_theme.h"
#include "ui/demo.h"
#include "ui/render.h"
#include "../posix_reader.h"
#include "../synthetic_rom.h"
#include <assert.h>
#include <stdio.h>

static CpTradeTheme theme;
static uint8_t topText[CP_CANVAS_BYTES], bottomText[CP_CANVAS_BYTES];
static CpScreen top = {.text.tiles = topText}, bottom = {.text.tiles = bottomText};

static int HasFrame(unsigned base, unsigned bank)
{
    for (unsigned i = 0; i < CP_MAP_SIZE; ++i)
        if (top.map[i] == (uint16_t)(base | bank << 12)) return 1;
    return 0;
}

static void InterfaceFont(void)
{
    enum { LAST = 0x188 }; /* é in the Gen IV font. */
    Bytes glyphs = Filled(16 * LAST, 0x55);
    MemoryReader memory;
    MemoryReader_Init(&memory, &glyphs);
    CpFont font = {.file = {&memory.reader, 0, glyphs.size}, .glyphCount = LAST,
        .tilesWide = 1, .tilesHigh = 1, .maxWidth = 8, .maxHeight = 8};
    int fallback = CpText_Width("가");
    CpCanvas_InterfaceFont(&font);
    assert(CpText_Width("Aéあ") == 24);
    unsigned reads = memory.reads;
    assert(CpCanvas_Text(&top.text, 0, 0, "Aéあ", (CpInk){1, 0}) == 24);
    assert(CpCanvas_Get(&top.text, 8, 0) == 1 && memory.reads == reads);
    char wrapped[32];
    assert(CpText_Wrap(wrapped, sizeof(wrapped), "Aé あ", 16) == 2);
    assert(!strcmp(wrapped, "Aé\nあ") && CpText_Width("가") == fallback);
    CpCanvas_InterfaceFont(NULL);
    free(glyphs.data);
}

static void Draw(void)
{
    static CpUiDemo demo;
    CpUiDemo_Init(&demo, Companion_Language_en_US);
    CpUi ui = {.state = CP_UI_FRIEND, .message = Companion_Text_CreateCode};
    demo.model.tradeTheme = &theme;
    theme.headerRows = 4;
    theme.header[0] = 5;
    theme.panelPalette[1] = 0x1234;
    theme.buttonPalette[0][1] = 0x3456;
    uint16_t colors[16];
    CpRender_Palette(&theme, CP_PAL_GAME_PANEL, colors);
    assert(colors[1] == 0x1234);
    CpRender_Palette(&theme, CP_PAL_BUTTON, colors);
    assert(colors[1] == 0x3456);
    CpRender_Draw(&ui, &demo.model, &top, &bottom);
    assert(top.theme == &theme && bottom.theme == &theme && HasFrame(CP_TILE_GAME_FRAME, CP_PAL_GAME_FRAME));
    assert(top.map[0] == ((CP_TILE_GAME_BACKDROP + 5) | CP_PAL_GAME_HEADER << 12));
    assert(bottom.map[5 * 32 + 7] == ((CP_TILE_GAME_BUTTON + CP_THEME_BUTTON_COLS * CP_THEME_BUTTON_ROWS) | CP_PAL_SELECTED << 12));
    theme.hasCursor = 1;
    ui.state = CP_UI_FRIEND_CODE;
    CpKeyboard_Reset(&ui.keyboard, 10);
    ui.keyboard.cursor = 1;
    CpRender_Draw(&ui, &demo.model, &top, &bottom);
    assert(bottom.map[3 * 32 + 2] == ((CP_TILE_GAME_BUTTON + 2) | CP_PAL_BUTTON << 12));
    assert(CpCanvas_Get(&bottom.text, 4 * 8 + 1, 3 * 8 + 7) == CP_INK_CURSOR);
    ui.state = CP_UI_PICKER;
    demo.model.partyCount = 1;
    ui.partyCursor = 0;
    CpRender_Draw(&ui, &demo.model, &top, &bottom);
    assert(top.theme == &theme && HasFrame(CP_TILE_GAME_PANEL, CP_PAL_GAME_PANEL));
    ui.state = CP_UI_CONFIRM;
    ui.selectedSlot = 0;
    CpRender_Draw(&ui, &demo.model, &top, &bottom);
    assert(top.theme == &theme && HasFrame(CP_TILE_GAME_PANEL, CP_PAL_GAME_PANEL));
    ui.state = CP_UI_MENU;
    ui.message = Companion_Text_AwaitingMatch;
    CpRender_Draw(&ui, &demo.model, &top, &bottom);
    assert(top.theme == &theme && bottom.theme == &theme);
    ui.state = CP_UI_MESSAGE;
    ui.message = WonderTrade_Text_Waiting;
    ui.messageReturn = CP_UI_MENU;
    CpRender_Draw(&ui, &demo.model, &top, &bottom);
    assert(top.theme == &theme && bottom.theme == &theme);
    ui.messageReturn = CP_UI_WIFI_LIST;
    CpRender_Draw(&ui, &demo.model, &top, &bottom);
    assert(!top.theme && !bottom.theme);
    ui.state = CP_UI_MENU;
    demo.model.tradeTheme = NULL;
    CpRender_Draw(&ui, &demo.model, &top, &bottom);
    assert(!top.theme && !bottom.theme && HasFrame(CP_TILE_FRAME, CP_PAL_BACKDROP));
}

static void CheckButtonLabel(int x, int y, int w, int h, unsigned faceBank, unsigned inkBank, unsigned ink)
{
    unsigned center = (unsigned)((y + h / 2) / 8 * 32 + (x + w / 2) / 8);
    assert((bottom.map[center] >> 12) == faceBank);
    assert((bottom.textMap[center] >> 12) == inkBank);
    for (int py = y; py < y + h; ++py)
        for (int px = x; px < x + w; ++px)
            if (CpCanvas_Get(&bottom.text, px, py) == ink) return;
    assert(0 && "expected button label ink");
}

static void CheckButtonContrast(void)
{
    static CpUiDemo demo;
    CpUiDemo_Init(&demo, Companion_Language_en_US);
    CpUi ui = {.state = CP_UI_MENU};
    demo.model.tradeTheme = &theme;
    theme.family = CP_FAMILY_HGSS;
    theme.tileCount = 1;
    memset(theme.button, 0x33, sizeof(theme.button));
    theme.buttonPalette[0][3] = 0x6f37; /* Pale teal face, white ink. */
    theme.buttonPalette[1][3] = 0x3bff; /* Pale yellow face, white ink. */
    theme.buttonPalette[0][1] = theme.buttonPalette[1][4] = 0x7fff;
    CpRender_Draw(&ui, &demo.model, &top, &bottom);
    CheckButtonLabel(80, 48, 96, 16, CP_PAL_SELECTED, CP_PAL_TEXT, CP_INK_DARK);
    CheckButtonLabel(80, 88, 96, 16, CP_PAL_BUTTON, CP_PAL_TEXT, CP_INK_DARK);

    theme.buttonPalette[1][3] = 0;
    CpRender_Draw(&ui, &demo.model, &top, &bottom);
    CheckButtonLabel(80, 48, 96, 16, CP_PAL_SELECTED, CP_PAL_SELECTED, 4);

    ui.state = CP_UI_FRIEND_CODE;
    CpKeyboard_Reset(&ui.keyboard, 10);
    ui.keyboard.hex = 1;
    CpRender_Draw(&ui, &demo.model, &top, &bottom);
    for (int i = 0; i < CP_KEY_COUNT; ++i) {
        CpKey key;
        CpKeyboard_Key(&ui.keyboard, i, &key);
        if (key.kind == CP_KEY_JOIN) {
            CheckButtonLabel(key.x * 8, key.y * 8, key.w * 8, key.h * 8, CP_PAL_DISABLED, CP_PAL_TEXT, CP_INK_DARK);
            return;
        }
    }
    assert(0 && "expected Confirm key");
}

static Bytes Resource(const char *kind, const char *block, unsigned size)
{
    Bytes data = Filled(size, 0);
    memcpy(data.data, kind, 4);
    Set32(&data, 8, size);
    data.data[12] = 16;
    memcpy(data.data + 16, block, 4);
    Set32(&data, 20, size - 16);
    return data;
}

static Bytes TileResource(unsigned count)
{
    Bytes tiles = Resource("RGCN", "RAHC", 48 + count * 32);
    Set32(&tiles, 28, 3);
    Set32(&tiles, 40, count * 32);
    Set32(&tiles, 44, 24);
    for (unsigned i = 0; i < count; ++i) tiles.data[48 + i * 32] = (uint8_t)(i + 1);
    return tiles;
}

static Bytes ColorResource(void)
{
    Bytes colors = Resource("RLCN", "TTLP", 40 + 3 * 32);
    Set32(&colors, 24, 3);
    Set32(&colors, 32, 3 * 32);
    Set32(&colors, 36, 16);
    colors.data[42] = 17;
    colors.data[42 + 32] = 29;
    colors.data[42 + 64] = 41;
    return colors;
}

static Bytes MapResource(unsigned bank)
{
    Bytes map = Resource("RCSN", "NRCS", 36 + 2 * CP_THEME_MAP_SIZE);
    Set32(&map, 24, 256 | 192u << 16);
    Set32(&map, 32, 2 * CP_THEME_MAP_SIZE);
    for (unsigned i = 0; i < CP_THEME_MAP_SIZE; ++i) map.data[37 + 2 * i] = (uint8_t)(bank << 4);
    return map;
}

static void CheckArchive(void)
{
    Bytes tiles = TileResource(9), colors = ColorResource(), map = MapResource(0);
    tiles.data[48] = 0x43;
    Bytes buttonMap = MapResource(1), panelMap = MapResource(2);
    /* Use both flip flags on the first cap, whose last byte is asymmetric. */
    buttonMap.data[37 + 2 * (5 * 32 + 7)] |= 0x0c;
    tiles.data[48 + 31] = 0xab;
    Bytes background[31] = {
        [4] = colors, [7] = colors, [9] = colors, [14] = tiles, [17] = tiles, [18] = tiles,
        [25] = panelMap, [29] = map, [30] = buttonMap
    };
    Bytes frame[25] = {[0] = tiles, [24] = colors};
    RomFile files[] = {
        {"graphic/worldtrade.narc", Narc(background, 31)},
        {"graphic/pl_winframe.narc", Narc(frame, 25)}
    };
    Bytes rom = Rom("CPUE", 0, files, 2);
    MemoryReader memory;
    MemoryReader_Init(&memory, &rom);
    assert(!CpTradeTheme_Load(&memory.reader, CP_FAMILY_PLATINUM, &theme));
    assert(theme.tileCount == 9 && theme.frame[0] == 0x43 && theme.backdropPalette[1] == 17);

    assert(theme.family == CP_FAMILY_PLATINUM && theme.hasCursor && !theme.headerRows);
    assert(theme.button[0][0] == 0xba && theme.button[1][0] == 0xba && theme.buttonPalette[1][1] == 29);
    assert(theme.panel[0] == 0x43 && theme.panelPalette[1] == 41);
    assert(theme.cursor[0] == 0x43 && theme.cursorPalette[1] == 17);

    CpNarc archive;
    CpRomFile entry;
    assert(!CpNarc_OpenPath(&memory.reader, files[0].path, &archive));
    assert(!CpNarc_Member(&archive, 30, &entry));
    unsigned cap = entry.offset + 36 + 2 * (5 * 32 + 7);
    rom.data[cap] = 9;
    assert(CpTradeTheme_Load(&memory.reader, CP_FAMILY_PLATINUM, &theme) != CP_OK && !theme.tileCount);
    rom.data[cap] = 0;
    assert(!CpNarc_Member(&archive, 4, &entry));
    Set32(&rom, entry.offset + 32, 32);
    assert(CpTradeTheme_Load(&memory.reader, CP_FAMILY_PLATINUM, &theme) != CP_OK && !theme.tileCount);
    Set32(&rom, entry.offset + 32, 3 * 32);
    assert(!CpNarc_Member(&archive, 29, &entry));
    rom.data[entry.offset + 36] = 9;
    assert(CpTradeTheme_Load(&memory.reader, CP_FAMILY_PLATINUM, &theme) != CP_OK && !theme.tileCount);
    rom.data[entry.offset + 36] = 0;
    assert(!CpNarc_Member(&archive, 14, &entry));
    Set32(&rom, entry.offset, 0x5010);
    rom.data[entry.offset + 4] = 0x80;
    assert(CpTradeTheme_Load(&memory.reader, CP_FAMILY_PLATINUM, &theme) != CP_OK && !theme.tileCount);
    free(tiles.data);
    free(colors.data);
    free(map.data);
    free(buttonMap.data);
    free(panelMap.data);
    free(files[0].data.data);
    free(files[1].data.data);
    free(rom.data);
}

static void CheckMenuArchive(CpFamily family)
{
    int johto = family == CP_FAMILY_HGSS;
    Bytes tiles = TileResource(24), colors = ColorResource(), map = MapResource(0), header = MapResource(1);
    header.data[36] = 5;
    header.data[37] |= 4; /* A horizontally flipped tile in palette bank 1. */
    Bytes background[33] = {0}, frame[26] = {0}, menu[33] = {0};
    background[johto ? 12 : 13] = tiles;
    background[johto ? 13 : 3] = colors;
    background[johto ? 14 : 31] = map;
    background[32] = header;
    frame[johto ? 0 : family == CP_FAMILY_BW ? 9 : 8] = tiles;
    frame[johto ? 25 : 3] = colors;
    menu[johto ? 1 : 32] = tiles;
    menu[johto ? 0 : 31] = colors;
    RomFile files[] = {
        {johto ? "a/0/2/1" : family == CP_FAMILY_BW ? "a/0/9/6" : "a/0/9/5", Narc(background, 33)},
        {johto ? "a/0/3/8" : "a/0/0/5", Narc(frame, 26)},
        {johto ? "a/1/6/5" : family == CP_FAMILY_BW ? "a/0/8/3" : "a/0/8/2", Narc(menu, 33)}
    };
    Bytes rom = Rom(johto ? "IPKE" : family == CP_FAMILY_BW ? "IRBE" : "IREE", 0, files, 3);
    MemoryReader memory;
    MemoryReader_Init(&memory, &rom);
    assert(CpTradeTheme_Load(&memory.reader, family, &theme) == CP_OK);
    assert(theme.family == family && !theme.hasCursor && theme.button[0][0] == 1);
    assert(theme.button[0][32] == 2 && theme.button[0][4 * 32] == 3 && theme.button[0][5 * 32] == 4);
    if (johto) {
        assert(theme.button[1][0] == 13 && !theme.headerRows);
        assert(theme.button[0][6 * 32] == 0x33 && theme.button[1][6 * 32] == 0x66);
    } else {
        assert(theme.headerRows == 4 && theme.header[0] == 0x405 && theme.headerPalette[1] == 29);
        assert(theme.buttonPalette[0][1] == 29 && theme.buttonPalette[1][1] == 17);
        assert(theme.button[0][6 * 32] == 5 && theme.button[0][11 * 32] == 5);
    }
    CpNarc archive;
    CpRomFile entry;
    assert(!CpNarc_OpenPath(&memory.reader, files[2].path, &archive));
    assert(!CpNarc_Member(&archive, johto ? 1 : 32, &entry));
    Set32(&rom, entry.offset + 40, 8 * 32);
    assert(CpTradeTheme_Load(&memory.reader, family, &theme) != CP_OK && !theme.tileCount);
    free(tiles.data);
    free(colors.data);
    free(map.data);
    free(header.data);
    for (unsigned i = 0; i < 3; ++i) free(files[i].data.data);
    free(rom.data);
}

int main(int argc, char **argv)
{
    InterfaceFont();
    CheckArchive();
    CheckMenuArchive(CP_FAMILY_HGSS);
    CheckMenuArchive(CP_FAMILY_BW);
    CheckMenuArchive(CP_FAMILY_B2W2);
    Draw();
    CheckButtonContrast();
    for (int i = 1; i < argc; ++i) {
        PosixReader file;
        CpRomInfo info;
        assert(PosixReader_Open(&file, argv[i]) == 0);
        assert(CpRom_Identify(&file.reader, &info) == CP_OK);
        assert(CpTradeTheme_Load(&file.reader, info.family, &theme) == CP_OK);
        assert(theme.tileCount && theme.tileCount <= CP_THEME_MAX_TILES);
        unsigned varied = 0;
        for (unsigned cell = 0; cell < CP_THEME_MAP_SIZE; ++cell) {
            assert((theme.backdrop[cell] & 1023u) < theme.tileCount);
            varied += theme.backdrop[cell] != theme.backdrop[0];
        }
        assert(varied);
        assert(theme.family == info.family);
        unsigned sinnoh = info.family == CP_FAMILY_DP || info.family == CP_FAMILY_PLATINUM;
        assert(theme.hasCursor == sinnoh);
        assert(theme.headerRows == (info.family >= CP_FAMILY_BW ? CP_THEME_HEADER_ROWS : 0));
        assert(memcmp(theme.button[0], theme.button[0] + 32 * (CP_THEME_BUTTON_COLS + 2), 32));
        if (sinnoh) {
            assert(memcmp(theme.cursor, theme.cursor + 32, 32));
        } else {
            assert(memcmp(theme.button[0], theme.button[1], sizeof(theme.button[0])) ||
                   memcmp(theme.buttonPalette[0], theme.buttonPalette[1], sizeof(theme.buttonPalette[0])));
        }
        printf("%.4s loaded %u backdrop tiles, window, panel, buttons and %s.\n", info.gameCode, theme.tileCount,
               sinnoh ? "selection cursor" : theme.headerRows ? "title bar" : "selected button frame");
        file.size = 20;
        assert(CpTradeTheme_Load(&file.reader, info.family, &theme) != CP_OK && !theme.tileCount);
        PosixReader_Close(&file);
    }
    return 0;
}
