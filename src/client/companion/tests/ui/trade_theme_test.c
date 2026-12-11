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

static void Draw(void)
{
    static CpUiDemo demo;
    CpUiDemo_Init(&demo, Companion_Language_en_US);
    CpUi ui = {.state = CP_UI_FRIEND, .message = Companion_Text_CreateCode};
    demo.model.tradeTheme = &theme;
    CpRender_Draw(&ui, &demo.model, &top, &bottom);
    assert(top.theme == &theme && bottom.theme == &theme && HasFrame(CP_TILE_GAME_FRAME, CP_PAL_GAME_FRAME));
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

static void CheckArchive(void)
{
    Bytes tiles = Resource("RGCN", "RAHC", 48 + 9 * 32);
    Set32(&tiles, 28, 3);
    Set32(&tiles, 40, 9 * 32);
    Set32(&tiles, 44, 24);
    tiles.data[48] = 0x43;
    Bytes colors = Resource("RLCN", "TTLP", 72);
    Set32(&colors, 24, 3);
    Set32(&colors, 32, 32);
    Set32(&colors, 36, 16);
    colors.data[42] = 17;
    Bytes map = Resource("RCSN", "NRCS", 36 + 2 * CP_THEME_MAP_SIZE);
    Set32(&map, 24, 256 | 192u << 16);
    Set32(&map, 32, 2 * CP_THEME_MAP_SIZE);
    Bytes background[30] = {[7] = colors, [14] = tiles, [29] = map};
    Bytes frame[25] = {[0] = tiles, [24] = colors};
    RomFile files[] = {
        {"graphic/worldtrade.narc", Narc(background, 30)},
        {"graphic/pl_winframe.narc", Narc(frame, 25)}
    };
    Bytes rom = Rom("CPUE", 0, files, 2);
    MemoryReader memory;
    MemoryReader_Init(&memory, &rom);
    assert(!CpTradeTheme_Load(&memory.reader, CP_FAMILY_PLATINUM, &theme));
    assert(theme.tileCount == 9 && theme.frame[0] == 0x43 && theme.backdropPalette[1] == 17);

    CpNarc archive;
    CpRomFile entry;
    assert(!CpNarc_OpenPath(&memory.reader, files[0].path, &archive));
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
    free(files[0].data.data);
    free(files[1].data.data);
    free(rom.data);
}

int main(int argc, char **argv)
{
    CheckArchive();
    Draw();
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
        printf("Family %d loaded %u backdrop tiles and nine frame tiles.\n", info.family, theme.tileCount);
        file.size = 20;
        assert(CpTradeTheme_Load(&file.reader, info.family, &theme) != CP_OK && !theme.tileCount);
        PosixReader_Close(&file);
    }
    return 0;
}
