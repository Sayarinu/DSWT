#include "wonder_trade/platinum/application.h"

#include <nitro.h>
#include <string.h>
#include <mbedtls/platform_util.h>

#include "applications/party_menu/defs.h"
#include "applications/party_menu/main.h"
#include "cutscenes/trade_sequence/main.h"
#include "field/field_system.h"
#include "wonder_trade/boot.h"
#include "wonder_trade/network.h"
#include "wonder_trade/flash.h"
#include "wonder_trade/recovery.h"
#include "wonder_trade/platinum/game_save.h"
#include "wonder_trade/keyboard.h"
#include "wonder_trade/menu_input.h"

#include "constants/charcode.h"
#include "bag.h"
#include "bg_window.h"
#include "font.h"
#include "game_options.h"
#include "graphics.h"
#include "gx_layers.h"
#include "heap.h"
#include "mail.h"
#include "message.h"
#include "party.h"
#include "play_time_manager.h"
#include "pokemon.h"
#include "pokemon_sprite.h"
#include "render_window.h"
#include "save_player.h"
#include "screen_fade.h"
#include "sound.h"
#include "sound_playback.h"
#include "system.h"
#include "text.h"
#include "touch_pad.h"
#include "trainer_info.h"

#include "res/text/bank/wonder_trade.h"

enum WonderTradeAppState {
    WT_APP_BOOT,
    WT_APP_RECOVERY,
    WT_APP_CONNECTING,
    WT_APP_MENU,
    WT_APP_CUSTOM,
    WT_APP_FRIEND,
    WT_APP_CODE,
    WT_APP_PICKER_FADE,
    WT_APP_PICKER,
    WT_APP_TRADE_FADE,
    WT_APP_TRADE,
    WT_APP_CONFIRM,
    WT_APP_COLLECT_CONFIRM,
    WT_APP_CANCEL_CONFIRM,
    WT_APP_PINGING,
    WT_APP_MESSAGE,
    WT_APP_ERROR,
    WT_APP_RESTART,
    WT_APP_CLOSING,
};

#define WT_BOOT_STACK_SIZE 0x8000
typedef struct WonderTradeBootWorker {
    OSThread thread;
    WtFlashAccess flash;
    WtGame game;
    int result;
    unsigned char stack[WT_BOOT_STACK_SIZE + 8];
} WonderTradeBootWorker;

typedef struct WonderTradeApp {
    FieldSystem *fieldSystem;
    WonderTradeNetwork network;
    BOOL allowCustom;
    unsigned roomAction;
    WtFriendView room;
    uint64_t roomCounter;
    BOOL friendPicking;
    BOOL canReceivePreview;
    CpKeyboard keyboard;
    BgConfig *bgConfig;
    Window title, message, details, body, subTitle, preview;
    Window actions[WT_MENU_MAX_ACTIONS];
    PokemonSpriteTemplate previewTemplate;
    u16 buttonTilemap[32 * 24];
    BOOL previewLoaded;
    BOOL touchBlocked;
    MessageLoader *messages;
    ApplicationManager *picker;
    ApplicationManager *sequence;
    TradeAnimationTemplate tradeAnimation;
    TrainerInfo *partner;
    Party partySnapshot;
    PartyMenu partyMenu;
    int state;
    int statusMessage;
    int cursor;
    int selectedSlot;
    BOOL graphicsReady;
    WonderTradeBootWorker *boot;
    int bootFrames;
    WtGame game;
} WonderTradeApp;

static void WonderTrade_Draw(WonderTradeApp *app);

FS_EXTERN_OVERLAY(trade_sequence);

/* The game's own trade animation, as NPC trades and the GTS play it. */
static const ApplicationManagerTemplate sWonderTradeSequenceTemplate = {
    TradeSequence_Init, TradeSequence_Main, TradeSequence_Exit, FS_OVERLAY_ID(trade_sequence)
};

/* TradeSequence_Init creates two heaps of this size from HEAP_ID_APPLICATION. */
#define WT_TRADE_SEQUENCE_HEAP 98304

/* Members of NARC_INDEX_GRAPHIC__WORLDTRADE, the GTS screens Wonder Trade reuses. */
#define WT_GTS_PALETTE 7
#define WT_GTS_PALETTE_COUNT 3
#define WT_GTS_BACKDROP_TILES 14
#define WT_GTS_CARD_TILES 17
#define WT_GTS_CARD_MAP 25
#define WT_GTS_BACKDROP_MAP 29
#define WT_GTS_BUTTON_MAP 30
/* Background palette slots, 32 bytes each. The main screen's 0-2 hold the GTS palettes. */
#define WT_PALETTE_SIZE 32
#define WT_SUB_BACKDROP_PALETTE 0
#define WT_DISABLED_KEY_PALETTE 2
#define WT_BUTTON_PALETTE 1
#define WT_SELECTED_PALETTE 3
#define WT_PREVIEW_PALETTE 4
#define WT_TEXT_PALETTE 6
#define WT_FRAME_PALETTE 7
#define WT_MESSAGE_PALETTE 8
#define WT_BACKDROP_PALETTE 9
#define WT_SUB_TEXT_PALETTE 13
/* The listing card keeps rows 1-12 of its GTS map, moved down to row 3. */
#define WT_SCREEN_TILES_W 32
#define WT_SCREEN_TILES_H 24
#define WT_CARD_SOURCE_ROW 1
#define WT_CARD_ROW 3
#define WT_CARD_ROWS 12
/* Character tiles of the text windows. Tile 0 stays blank; each window's tiles
 * follow the previous one's (width x height), and the frames follow the preview. */
#define WT_BLANK_TILE_SIZE 32
#define WT_TITLE_TILE 1
#define WT_MESSAGE_WINDOW_TILE 61
#define WT_DETAILS_TILE (WT_MESSAGE_WINDOW_TILE + 27 * 6)
#define WT_BODY_TILE 413
#define WT_PREVIEW_TILE (WT_BODY_TILE + 28 * 16)
#define WT_FRAME_TILE (WT_PREVIEW_TILE + 10 * 10)
#define WT_MESSAGE_TILE 970
#define WT_SUB_TITLE_TILE 1
#define WT_PLATINUM_MENU_TOP 32
#define WT_ACTION_TILE 61
#define WT_ACTION_TILES ((WT_MENU_WIDTH / 8) * (WT_MENU_HEIGHT / 8))

static int WonderTrade_Actions(const WonderTradeApp *app, int labels[WT_MENU_MAX_ACTIONS])
{
    switch (app->state) {
    case WT_APP_FRIEND: {
        int n = 0;
        if (!app->room.code[0]) {
            labels[n++] = WonderTrade_Text_CreateCode;
            labels[n++] = WonderTrade_Text_JoinCode;
        } else {
            if (app->room.allowCustom == (app->network.customPreference == WT_CUSTOM_ON)) {
                if (app->room.paired && !app->room.slot) labels[n++] = WonderTrade_Text_OfferFriend;
                if (app->canReceivePreview && app->room.slot) labels[n++] = WonderTrade_Text_ConfirmAction;
                labels[n++] = WonderTrade_Text_CheckStatus;
            }
            labels[n++] = WonderTrade_Text_CancelOffer;
        }
        labels[n++] = WonderTrade_Text_Back;
        return n;
    }
    case WT_APP_MENU:
        labels[0] = app->network.tradePhase == WT_JOURNAL_IDLE ? WonderTrade_Text_Trade : WonderTrade_Text_Collect;
        labels[1] = app->network.tradePhase == WT_JOURNAL_IDLE ? WonderTrade_Text_Info : WonderTrade_Text_CancelOffer;
        labels[2] = app->network.tradePhase == WT_JOURNAL_IDLE && app->fieldSystem
            ? WonderTrade_Text_FriendTrade : WonderTrade_Text_CustomSettings;
        labels[3] = WonderTrade_Text_Exit;
        return 4;
    case WT_APP_CUSTOM:
        labels[0] = app->allowCustom ? WonderTrade_Text_CustomOn : WonderTrade_Text_CustomOff;
        labels[1] = WonderTrade_Text_ConfirmAction;
        labels[2] = WonderTrade_Text_Back;
        return 3;
    case WT_APP_CONFIRM:
    case WT_APP_COLLECT_CONFIRM:
    case WT_APP_CANCEL_CONFIRM:
        labels[0] = WonderTrade_Text_ConfirmAction;
        labels[1] = WonderTrade_Text_Back;
        return 2;
    case WT_APP_ERROR:
        labels[0] = WonderTrade_Text_Retry;
        if (!app->network.canLeave) return 1;
        labels[1] = WonderTrade_Text_Exit;
        return 2;
    case WT_APP_MESSAGE:
        if (app->statusMessage == WonderTrade_Text_Explanation) {
            labels[0] = WonderTrade_Text_CustomSettings;
            labels[1] = WonderTrade_Text_Back;
            return 2;
        }
        labels[0] = WonderTrade_Text_Back;
        return 1;
    case WT_APP_RECOVERY:
        labels[0] = WonderTrade_Text_RecoveryAction;
        return 1;
    case WT_APP_CONNECTING:
    case WT_APP_PINGING:
        if (!app->network.canLeave) return 0;
        labels[0] = WonderTrade_Text_Cancel;
        return 1;
    default:
        return 0;
    }
}

static void WonderTrade_VBlank(void *arg)
{
    WonderTradeApp *app = arg;
    Bg_RunScheduledUpdates(app->bgConfig);
    OS_SetIrqCheckFlag(OS_IE_V_BLANK);
}

static void WonderTrade_InitGraphics(WonderTradeApp *app)
{
    static const u16 disabledKeyPalette[16] = {
        0, GX_RGB(12,12,12), GX_RGB(22,22,22), GX_RGB(26,26,26)
    };
    const GXBanks banks = {
        GX_VRAM_BG_128_A, GX_VRAM_BGEXTPLTT_NONE, GX_VRAM_SUB_BG_128_C, GX_VRAM_SUB_BGEXTPLTT_NONE, GX_VRAM_OBJ_64_E, GX_VRAM_OBJEXTPLTT_NONE, GX_VRAM_SUB_OBJ_16_I, GX_VRAM_SUB_OBJEXTPLTT_NONE, GX_VRAM_TEX_0_B, GX_VRAM_TEXPLTT_01_FG
    };
    const GraphicsModes modes = {
        GX_DISPMODE_GRAPHICS, GX_BGMODE_0, GX_BGMODE_0, GX_BG0_AS_2D
    };
    BgTemplate bg = {
        .bufferSize = 0x800, .screenSize = BG_SCREEN_SIZE_256x256,
        .colorMode = GX_BG_COLORMODE_16, .screenBase = GX_BG_SCRBASE_0xf800,
        .charBase = GX_BG_CHARBASE_0x00000, .bgExtPltt = GX_BG_EXTPLTT_01, .priority = 0
    };
    /* The original GTS menu tiles, with the trade screens' blue/cyan accents. */
    static const u16 backgroundPalette[16] = {
        0, GX_RGB(31,31,31), GX_RGB(9,18,27), GX_RGB(13,22,31),
        GX_RGB(14,26,29), GX_RGB(19,27,30), 0, GX_RGB(22,30,30),
        GX_RGB(27,31,31), GX_RGB(21,26,31), 0, 0, 0, 0, 0, 0
    };
    static const u16 buttonPalette[16] = {
        0, GX_RGB(25,30,31), 0, 0, 0, 0, 0, 0, 0,
        GX_RGB(19,27,30), GX_RGB(22,30,30), GX_RGB(9,18,27), 0, 0, 0, 0
    };
    static const u16 selectedPalette[16] = {
        0, GX_RGB(31,31,25), 0, 0, 0, 0, 0, 0, 0,
        GX_RGB(31,24,12), GX_RGB(31,28,18), GX_RGB(30,11,5), 0, 0, 0, 0
    };
    SaveData *save = app->fieldSystem ? app->fieldSystem->saveData : SaveData_Ptr();

    SetVBlankCallback(NULL, NULL);
    DisableHBlank();
    // Keep input polling from waiting on ARM7 while its Wi-Fi driver starts.
    InitializeTouchPad(4);
    GXLayers_DisableEngineALayers();
    GXLayers_DisableEngineBLayers();
    GX_SetVisiblePlane(0);
    GXS_SetVisiblePlane(0);
    GXLayers_SetBanks(&banks);
    SetAllGraphicsModes(&modes);
    G2_BlendNone();
    G2S_BlendNone();
    ResetVisibleHardwareWindows(DS_SCREEN_MAIN);
    ResetVisibleHardwareWindows(DS_SCREEN_SUB);
    Bg_InitFromTemplate(app->bgConfig, BG_LAYER_MAIN_0, &bg, BG_TYPE_STATIC);
    Bg_InitFromTemplate(app->bgConfig, BG_LAYER_SUB_0, &bg, BG_TYPE_STATIC);
    Bg_ClearTilesRange(BG_LAYER_MAIN_0, WT_BLANK_TILE_SIZE, 0, HEAP_ID_WONDER_TRADE);
    Bg_ClearTilesRange(BG_LAYER_SUB_0, WT_BLANK_TILE_SIZE, 0, HEAP_ID_WONDER_TRADE);
    Bg_ClearTilemap(app->bgConfig, BG_LAYER_MAIN_0);
    Bg_ClearTilemap(app->bgConfig, BG_LAYER_SUB_0);
    bg.screenBase = GX_BG_SCRBASE_0xf000;
    bg.charBase = GX_BG_CHARBASE_0x08000;
    bg.priority = 2;
    Bg_InitFromTemplate(app->bgConfig, BG_LAYER_SUB_1, &bg, BG_TYPE_STATIC);
    Bg_InitFromTemplate(app->bgConfig, BG_LAYER_MAIN_1, &bg, BG_TYPE_STATIC);
    bg.screenBase = GX_BG_SCRBASE_0xe800;
    bg.priority = 1;
    Bg_InitFromTemplate(app->bgConfig, BG_LAYER_SUB_2, &bg, BG_TYPE_STATIC);
    bg.charBase = GX_BG_CHARBASE_0x0c000;
    Bg_InitFromTemplate(app->bgConfig, BG_LAYER_MAIN_2, &bg, BG_TYPE_STATIC);

    Graphics_LoadTilesToBgLayer(NARC_INDEX_GRAPHIC__WORLDTRADE, WT_GTS_BACKDROP_TILES, app->bgConfig, BG_LAYER_MAIN_1, 0, 0, TRUE, HEAP_ID_WONDER_TRADE);
    Graphics_LoadTilemapToBgLayer(NARC_INDEX_GRAPHIC__WORLDTRADE, WT_GTS_BACKDROP_MAP, app->bgConfig, BG_LAYER_MAIN_1, 0, 0, TRUE, HEAP_ID_WONDER_TRADE);
    Bg_ChangeTilemapRectPalette(app->bgConfig, BG_LAYER_MAIN_1, 0, 0, WT_SCREEN_TILES_W, WT_SCREEN_TILES_H, WT_BACKDROP_PALETTE);
    Bg_ScheduleTilemapTransfer(app->bgConfig, BG_LAYER_MAIN_1);
    Graphics_LoadTilesToBgLayer(NARC_INDEX_GRAPHIC__WORLDTRADE, WT_GTS_CARD_TILES, app->bgConfig, BG_LAYER_MAIN_2, 0, 0, TRUE, HEAP_ID_WONDER_TRADE);
    Graphics_LoadTilemapToBgLayer(NARC_INDEX_GRAPHIC__WORLDTRADE, WT_GTS_CARD_MAP, app->bgConfig, BG_LAYER_MAIN_2, 0, 0, TRUE, HEAP_ID_WONDER_TRADE);
    /* Keep only the listing card, below the header and above the message frame. */
    u16 *listing = Bg_GetTilemapBuffer(app->bgConfig, BG_LAYER_MAIN_2);
    memmove(listing + WT_CARD_ROW * WT_SCREEN_TILES_W, listing + WT_CARD_SOURCE_ROW * WT_SCREEN_TILES_W,
        WT_CARD_ROWS * WT_SCREEN_TILES_W * sizeof(*listing));
    Bg_FillTilemapRect(app->bgConfig, BG_LAYER_MAIN_2, 0, 0, 0, WT_SCREEN_TILES_W, WT_CARD_ROW, 0);
    Bg_FillTilemapRect(app->bgConfig, BG_LAYER_MAIN_2, 0, 0, WT_CARD_ROW + WT_CARD_ROWS, WT_SCREEN_TILES_W,
        WT_SCREEN_TILES_H - WT_CARD_ROW - WT_CARD_ROWS, 0);
    Bg_ScheduleTilemapTransfer(app->bgConfig, BG_LAYER_MAIN_2);
    Graphics_LoadTilesToBgLayer(NARC_INDEX_GRAPHIC__WORLDTRADE, WT_GTS_BACKDROP_TILES, app->bgConfig, BG_LAYER_SUB_1, 0, 0, TRUE, HEAP_ID_WONDER_TRADE);
    Graphics_LoadTilemapToBgLayer(NARC_INDEX_GRAPHIC__WORLDTRADE, WT_GTS_BACKDROP_MAP, app->bgConfig, BG_LAYER_SUB_1, 0, 0, TRUE, HEAP_ID_WONDER_TRADE);
    Graphics_LoadTilemapToBgLayer(NARC_INDEX_GRAPHIC__WORLDTRADE, WT_GTS_BUTTON_MAP, app->bgConfig, BG_LAYER_SUB_2, 0, 0, TRUE, HEAP_ID_WONDER_TRADE);
    memcpy(app->buttonTilemap, Bg_GetTilemapBuffer(app->bgConfig, BG_LAYER_SUB_2), sizeof(app->buttonTilemap));
    /* The retail tilemap draws three buttons. Reuse one outline in row four. */
    for (int row = 0; row < WT_MENU_HEIGHT / 8; row++) {
        int previous = 32 * ((WT_MENU_TOP + 2 * WT_MENU_SPACING) / 8 + row) + WT_MENU_LEFT / 8;
        memcpy(app->buttonTilemap + previous + 32 * (WT_MENU_SPACING / 8),
            app->buttonTilemap + previous, (WT_MENU_WIDTH / 8) * sizeof(u16));
    }
    memmove(app->buttonTilemap, app->buttonTilemap + 32, sizeof(app->buttonTilemap) - 32 * sizeof(u16));
    memset(app->buttonTilemap + 23 * 32, 0, 32 * sizeof(u16));
    Graphics_LoadPalette(NARC_INDEX_GRAPHIC__WORLDTRADE, WT_GTS_PALETTE, PAL_LOAD_MAIN_BG, 0, WT_GTS_PALETTE_COUNT * WT_PALETTE_SIZE, HEAP_ID_WONDER_TRADE);
    Bg_LoadPalette(BG_LAYER_MAIN_1, backgroundPalette, sizeof(backgroundPalette), WT_BACKDROP_PALETTE * WT_PALETTE_SIZE);
    Bg_LoadPalette(BG_LAYER_SUB_1, backgroundPalette, sizeof(backgroundPalette), WT_SUB_BACKDROP_PALETTE * WT_PALETTE_SIZE);
    Bg_LoadPalette(BG_LAYER_SUB_2, buttonPalette, sizeof(buttonPalette), WT_BUTTON_PALETTE * WT_PALETTE_SIZE);
    Bg_LoadPalette(BG_LAYER_SUB_2, selectedPalette, sizeof(selectedPalette), WT_SELECTED_PALETTE * WT_PALETTE_SIZE);
    Bg_LoadPalette(BG_LAYER_SUB_0, disabledKeyPalette, sizeof(disabledKeyPalette), WT_DISABLED_KEY_PALETTE * WT_PALETTE_SIZE);
    Font_LoadScreenIndicatorsPalette(PAL_LOAD_MAIN_BG, WT_TEXT_PALETTE * WT_PALETTE_SIZE, HEAP_ID_WONDER_TRADE);
    Font_LoadScreenIndicatorsPalette(PAL_LOAD_SUB_BG, WT_SUB_TEXT_PALETTE * WT_PALETTE_SIZE, HEAP_ID_WONDER_TRADE);
    LoadStandardWindowGraphics(app->bgConfig, BG_LAYER_MAIN_0, WT_FRAME_TILE, WT_FRAME_PALETTE, STANDARD_WINDOW_SYSTEM, HEAP_ID_WONDER_TRADE);
    LoadMessageBoxGraphics(app->bgConfig, BG_LAYER_MAIN_0, WT_MESSAGE_TILE, WT_MESSAGE_PALETTE, Options_Frame(SaveData_GetOptions(save)), HEAP_ID_WONDER_TRADE);
    Window_Add(app->bgConfig, &app->title, BG_LAYER_MAIN_0, 2, 1, 28, 2, WT_TEXT_PALETTE, WT_TITLE_TILE);
    Window_Add(app->bgConfig, &app->message, BG_LAYER_MAIN_0, 2, 17, 27, 6, WT_TEXT_PALETTE, WT_MESSAGE_WINDOW_TILE);
    Window_Add(app->bgConfig, &app->details, BG_LAYER_MAIN_0, 2, 4, 18, 10, WT_TEXT_PALETTE, WT_DETAILS_TILE);
    Window_Add(app->bgConfig, &app->body, BG_LAYER_MAIN_0, 2, 5, 28, 16, WT_TEXT_PALETTE, WT_BODY_TILE);
    Window_Add(app->bgConfig, &app->subTitle, BG_LAYER_SUB_0, 2, 1, 28, 2, WT_SUB_TEXT_PALETTE, WT_SUB_TITLE_TILE);
    for (int i = 0; i < WT_MENU_MAX_ACTIONS; i++) {
        Window_Add(app->bgConfig, &app->actions[i], BG_LAYER_SUB_0,
            WT_MENU_LEFT / 8, (WT_PLATINUM_MENU_TOP + i * WT_MENU_SPACING) / 8,
            WT_MENU_WIDTH / 8, WT_MENU_HEIGHT / 8, WT_SUB_TEXT_PALETTE, WT_ACTION_TILE + i * WT_ACTION_TILES);
    }
    Window_Add(app->bgConfig, &app->preview, BG_LAYER_MAIN_0, 21, 4, 10, 10, WT_PREVIEW_PALETTE, WT_PREVIEW_TILE);
    app->previewLoaded = FALSE;
    app->graphicsReady = TRUE;
    app->touchBlocked = TRUE;
    WonderTrade_Draw(app);
    SetVBlankCallback(WonderTrade_VBlank, app);
    GXLayers_EngineAToggleLayers(GX_PLANEMASK_BG0 | GX_PLANEMASK_BG1, TRUE);
    GXLayers_EngineBToggleLayers(GX_PLANEMASK_BG0 | GX_PLANEMASK_BG1 | GX_PLANEMASK_BG2, TRUE);
    GXLayers_TurnBothDispOn();
    ResetScreenMasterBrightness(DS_SCREEN_MAIN);
    ResetScreenMasterBrightness(DS_SCREEN_SUB);
}

static void WonderTrade_FreeGraphics(WonderTradeApp *app)
{
    if (!app->graphicsReady) return;
    SetVBlankCallback(NULL, NULL);
    DisableTouchPad();
    Window_Remove(&app->preview);
    Window_Remove(&app->title);
    Window_Remove(&app->message);
    Window_Remove(&app->details);
    Window_Remove(&app->body);
    Window_Remove(&app->subTitle);
    for (int i = 0; i < WT_MENU_MAX_ACTIONS; i++) Window_Remove(&app->actions[i]);
    for (int i = 0; i < 3; i++) {
        Bg_FreeTilemapBuffer(app->bgConfig, BG_LAYER_MAIN_0 + i);
        Bg_FreeTilemapBuffer(app->bgConfig, BG_LAYER_SUB_0 + i);
    }
    GXLayers_DisableEngineALayers();
    GXLayers_DisableEngineBLayers();
    app->graphicsReady = FALSE;
}

static void WonderTrade_Print(WonderTradeApp *app, Window *window, int message, int x, int y, u32 color)
{
    String *text = MessageLoader_GetNewString(app->messages, message);
    if (x < 0) x = (Window_GetWidth(window) * 8 - Font_CalcStringWidth(FONT_SYSTEM, text, 0)) / 2;
    Text_AddPrinterWithParamsAndColor(window, FONT_SYSTEM, text, x, y, TEXT_SPEED_NO_TRANSFER, color, NULL);
    String_Free(text);
}

static void WonderTrade_PrintColoredChars(Window *window, const charcode_t *chars, int x, int y, u32 color)
{
    String *text = String_Init(MON_NAME_LEN + TRAINER_NAME_LEN + 2, HEAP_ID_WONDER_TRADE);
    String_CopyChars(text, chars);
    Text_AddPrinterWithParamsAndColor(window, FONT_SYSTEM, text, x, y, TEXT_SPEED_NO_TRANSFER, color, NULL);
    String_Free(text);
}

static void WonderTrade_PrintChars(Window *window, const charcode_t *chars, int x, int y)
{
    WonderTrade_PrintColoredChars(window, chars, x, y, TEXT_COLOR(15, 2, 0));
}

static charcode_t HexGlyph(unsigned value)
{
    return value < 10 ? CHAR_0 + value : CHAR_a + value - 10;
}

static void DrawCode(Window *window, const unsigned char *code, int length)
{
    charcode_t chars[WT_WIRE_FRIEND_CODE_SIZE + 1];
    for (int i = 0; i < WT_WIRE_FRIEND_CODE_SIZE; ++i)
        chars[i] = i >= length ? CHAR_UNDERSCORE : HexGlyph(code[i] <= '9' ? code[i] - '0' : code[i] - 'a' + 10);
    chars[WT_WIRE_FRIEND_CODE_SIZE] = CHAR_EOS;
    WonderTrade_PrintColoredChars(window, chars, 4, 24, TEXT_COLOR(1, 2, 15));
}

static void WonderTrade_PrintNumber(Window *window, int value, int y)
{
    String *number = String_Init(12, HEAP_ID_WONDER_TRADE);
    String_FormatInt(number, value, 10, PADDING_MODE_NONE, CHARSET_MODE_EN);
    int x = Window_GetWidth(window) * 8 - Font_CalcStringWidth(FONT_SYSTEM, number, 0) - 8;
    Text_AddPrinterWithParamsAndColor(window, FONT_SYSTEM, number, x, y, TEXT_SPEED_NO_TRANSFER, TEXT_COLOR(1, 2, 15), NULL);
    String_Free(number);
}

/* A level on the Pokémon card, right-aligned at `right` like Diamond/Pearl and HeartGold/SoulSilver. */
static void WonderTrade_PrintLevel(Window *window, int value, int right, int y)
{
    String *number = String_Init(12, HEAP_ID_WONDER_TRADE);
    String_FormatInt(number, value, 3, PADDING_MODE_NONE, CHARSET_MODE_EN);
    int x = right - Font_CalcStringWidth(FONT_SYSTEM, number, 0);
    Text_AddPrinterWithParamsAndColor(window, FONT_SYSTEM, number, x, y, TEXT_SPEED_NO_TRANSFER, TEXT_COLOR(15, 2, 0), NULL);
    String_Free(number);
}

static void WonderTrade_Preview(WonderTradeApp *app, PokemonSpriteTemplate *sprite)
{
    if (!app->previewLoaded || memcmp(sprite, &app->previewTemplate, sizeof(*sprite)) != 0) {
        NNSG2dCharacterData *data;
        void *resource = Graphics_GetCharData(sprite->narcID, sprite->character, FALSE, &data, HEAP_ID_WONDER_TRADE);
        u8 *source = data->pRawData;
        u8 *tiles = app->preview.pixels;
        PokemonSprite_Decrypt(source, sprite->narcID);
        if (sprite->spindaSpots) PokemonSprite_DrawSpindaSpots(source, sprite->personality, FALSE);
        /* Copy the first 80x80 frame from the two-frame bitmap into BG tiles. */
        for (int y = 0; y < 80; y++) {
            for (int x = 0; x < 10; x++) {
                memcpy(tiles + ((y / 8) * 10 + x) * 32 + (y % 8) * 4,
                    source + y * data->W * 4 + x * 4, 4);
            }
        }
        Heap_Free(resource);
        Graphics_LoadPalette(sprite->narcID, sprite->palette, PAL_LOAD_MAIN_BG, WT_PREVIEW_PALETTE * WT_PALETTE_SIZE, WT_PALETTE_SIZE, HEAP_ID_WONDER_TRADE);
        app->previewTemplate = *sprite;
        app->previewLoaded = TRUE;
    }
    Window_ScheduleCopyToVRAM(&app->preview);
}

static void WonderTrade_DrawPokemon(WonderTradeApp *app)
{
    PokemonSpriteTemplate sprite;
    charcode_t species[MON_NAME_LEN + 1];
    memset(&sprite, 0, sizeof(sprite));
    Window_FillTilemap(&app->details, 0);
    if (app->state == WT_APP_CONFIRM) {
        Pokemon *mon = Party_GetPokemonBySlotIndex(&app->partySnapshot, app->selectedSlot);
        charcode_t nickname[MON_NAME_LEN + 1];
        int id = Pokemon_GetValue(mon, MON_DATA_SPECIES, NULL);
        MessageLoader_GetSpeciesName(id, HEAP_ID_WONDER_TRADE, species);
        Pokemon_GetValue(mon, MON_DATA_NICKNAME, nickname);
        Pokemon_BuildSpriteTemplate(&sprite, mon, FACE_FRONT);
        WonderTrade_Preview(app, &sprite);
        WonderTrade_PrintChars(&app->details, species, 0, 16);
        WonderTrade_PrintChars(&app->details, nickname, 0, 32);
        WonderTrade_Print(app, &app->details, WonderTrade_Text_Level, 0, 64, TEXT_COLOR(15, 2, 0));
        WonderTrade_PrintLevel(&app->details, Pokemon_GetValue(mon, MON_DATA_LEVEL, NULL), 48, 64);
    } else if (app->state == WT_APP_FRIEND) {
        const WtFriendView *room = &app->room;
        BoxPokemon box;
        charcode_t trainer[TRAINER_NAME_LEN + 1];
        if (WtPokemon_Encode(room->pokemon, (unsigned char *)&box) == 0) {
            int id = BoxPokemon_GetValue(&box, MON_DATA_SPECIES, NULL);
            MessageLoader_GetSpeciesName(id, HEAP_ID_WONDER_TRADE, species);
            BuildPokemonSpriteTemplate(&sprite, id, BoxPokemon_GetGender(&box), FACE_FRONT,
                Pokemon_IsPersonalityShiny(BoxPokemon_GetValue(&box, MON_DATA_OT_ID, NULL),
                    BoxPokemon_GetValue(&box, MON_DATA_PERSONALITY, NULL)), BoxPokemon_GetForm(&box),
                BoxPokemon_GetValue(&box, MON_DATA_PERSONALITY, NULL));
            WonderTrade_Preview(app, &sprite);
            WonderTrade_PrintChars(&app->details, species, 0, 16);
        }
        for (int i = 0; i < TRAINER_NAME_LEN; ++i) {
            unsigned glyph = room->trainer[2 * i] | (room->trainer[2 * i + 1] << 8);
            if (!glyph) {
                trainer[i] = CHAR_EOS;
                break;
            }
            /* Ordinary and Korean character ranges in the Platinum message bank. */
            trainer[i] = glyph <= CHAR_WIDE_UNDERSCORE || (glyph >= 0x0401 && glyph <= 0x0d65)
                ? glyph : CHAR_QUESTION;
        }
        trainer[TRAINER_NAME_LEN] = CHAR_EOS;
        WonderTrade_PrintChars(&app->details, trainer, 0, 40);
        WonderTrade_Print(app, &app->details, WonderTrade_Text_Level, 0, 64, TEXT_COLOR(15, 2, 0));
        WonderTrade_PrintLevel(&app->details, room->level, 48, 64);
    } else {
        const WtReceivedPokemon *received = &app->network.received;
        MessageLoader_GetSpeciesName(received->species, HEAP_ID_WONDER_TRADE, species);
        BuildPokemonSpriteTemplate(&sprite, received->species, received->gender, FACE_FRONT,
            received->shiny, received->form, received->personality);
        WonderTrade_Preview(app, &sprite);
        WonderTrade_Print(app, &app->details, WonderTrade_Text_Received, 0, 0, TEXT_COLOR(15, 2, 0));
        WonderTrade_PrintChars(&app->details, species, 0, 16);
        if (received->hasNickname) WonderTrade_PrintChars(&app->details, received->nickname, 0, 32);
        WonderTrade_Print(app, &app->details, WonderTrade_Text_OriginalTrainer, 0, 64, TEXT_COLOR(15, 2, 0));
        WonderTrade_PrintChars(&app->details, received->originalTrainer, 40, 64);
    }
    Window_ScheduleCopyToVRAM(&app->details);
}

static charcode_t KeyGlyph(char ch)
{
    if (ch >= '0' && ch <= '9') return CHAR_0 + ch - '0';
    if (ch >= 'a' && ch <= 'z') return CHAR_a + ch - 'a';
    if (ch >= 'A' && ch <= 'Z') return CHAR_A + ch - 'A';
    switch (ch) {
    case '-': return CHAR_MINUS;
    case '_': return CHAR_UNDERSCORE;
    case '.': return CHAR_PERIOD;
    case '@': return CHAR_AT_SIGN;
    default: return CHAR_SPACE;
    }
}

/* The keyboard replaces the menu, so its labels can reuse the menu's character tiles. */
static void DrawKeyboard(WonderTradeApp *app, const CpKeyboard *previous)
{
    int tile = WT_ACTION_TILE;
    for (int i = 0; i < CP_KEY_COUNT; ++i) {
        CpKey key;
        Window window = {0};
        BOOL enabled = CpKeyboard_Enabled(&app->keyboard, i);
        BOOL selected = enabled && i == app->keyboard.cursor;
        int palette = enabled ? (selected ? WT_SELECTED_PALETTE : WT_BUTTON_PALETTE) : WT_DISABLED_KEY_PALETTE;
        int fill = enabled ? 1 : 3, edge = enabled ? 11 : 1;
        u32 color = TEXT_COLOR(edge, enabled ? 10 : 2, fill);
        CpKeyboard_Key(&app->keyboard, i, &key);
        int keyTile = tile;
        tile += key.w * key.h;
        if (previous && previous->layer == app->keyboard.layer
            && (previous->cursor == i) == (app->keyboard.cursor == i)
            && CpKeyboard_Enabled(previous, i) == enabled) continue;
        Window_Add(app->bgConfig, &window, BG_LAYER_SUB_0, key.x, key.y, key.w, key.h, palette, keyTile);
        Window_FillTilemap(&window, 0);
        Window_FillRectWithColor(&window, edge, 1, 1, key.w * 8 - 2, key.h * 8 - 2);
        Window_FillRectWithColor(&window, fill, 3, 3, key.w * 8 - 6, key.h * 8 - 6);
        if (key.kind == CP_KEY_CHARACTER) {
            charcode_t chars[] = {KeyGlyph(key.character), CHAR_EOS};
            WonderTrade_PrintColoredChars(&window, chars, key.w * 4 - 4, 4, color);
        } else if (key.kind == CP_KEY_SHIFT || key.kind == CP_KEY_SYMBOLS) {
            charcode_t chars[] = {CHAR_HASH, CHAR_PLUS, CHAR_EQUALS, CHAR_EOS};
            if (key.kind == CP_KEY_SHIFT) {
                int first = app->keyboard.layer == CP_KEYS_UPPER ? CHAR_a : CHAR_A;
                for (int j = 0; j < 3; ++j) chars[j] = first + j;
            }
            WonderTrade_PrintColoredChars(&window, chars, key.w * 4 - 10, 4, color);
        } else {
            int label;
            switch (key.kind) {
            case CP_KEY_SPACE: label = WonderTrade_Text_KeySpace; break;
            case CP_KEY_DELETE: label = WonderTrade_Text_KeyDelete; break;
            case CP_KEY_SHOW: label = WonderTrade_Text_KeyHide; break;
            case CP_KEY_JOIN: label = WonderTrade_Text_ConfirmAction; break;
            default: label = WonderTrade_Text_Back; break;
            }
            WonderTrade_Print(app, &window, label, -1, 4, color);
        }
        Window_ScheduleCopyToVRAM(&window);
        Window_Remove(&window);
    }
}

static void WonderTrade_Draw(WonderTradeApp *app)
{
    int labels[WT_MENU_MAX_ACTIONS];
    int count = WonderTrade_Actions(app, labels);
    BOOL preview = (app->state == WT_APP_CONFIRM && app->selectedSlot >= 0
        && app->selectedSlot < Party_GetCurrentCount(&app->partySnapshot))
        || (app->state == WT_APP_FRIEND && app->canReceivePreview)
        || (app->state == WT_APP_MESSAGE && app->statusMessage == WonderTrade_Text_Completed && app->network.hasReceived);
    BOOL fullText = app->state == WT_APP_ERROR || app->state == WT_APP_RECOVERY
        || app->statusMessage == WonderTrade_Text_Explanation || app->statusMessage == WonderTrade_Text_Diagnostics;
    Bg_ClearTilemap(app->bgConfig, BG_LAYER_MAIN_0);
    Bg_ClearTilemap(app->bgConfig, BG_LAYER_SUB_0);
    GXLayers_EngineAToggleLayers(GX_PLANEMASK_BG2, preview);
    Window_FillTilemap(&app->title, 0);
    WonderTrade_Print(app, &app->title, WonderTrade_Text_Title, 0, 2, TEXT_COLOR(15, 2, 0));
    Window_ScheduleCopyToVRAM(&app->title);
    if (preview) WonderTrade_DrawPokemon(app);
    if (fullText) {
        Window_FillTilemap(&app->body, 15);
        Window_DrawStandardFrame(&app->body, TRUE, WT_FRAME_TILE, WT_FRAME_PALETTE);
        WonderTrade_Print(app, &app->body, app->statusMessage, 4, 0, TEXT_COLOR(1, 2, 15));
        if (app->state == WT_APP_ERROR) {
            /* Under up to five lines of explanation, as in Diamond/Pearl. */
            WonderTrade_Print(app, &app->body, WonderTrade_Text_ErrorCode, 4, 112, TEXT_COLOR(1, 2, 15));
            WonderTrade_PrintNumber(&app->body, app->network.error, 112);
        } else if (app->statusMessage == WonderTrade_Text_Diagnostics) {
            const int names[] = { WonderTrade_Text_ConnectMs, WonderTrade_Text_TlsBytes, WonderTrade_Text_StackBytes, WonderTrade_Text_FrameMs };
            const u32 values[] = { app->network.handshakeMs, app->network.tlsPeakBytes, app->network.stackBytes, app->network.maxFrameMs };
            for (int i = 0; i < 4; i++) {
                WonderTrade_Print(app, &app->body, names[i], 4, 32 + i * 20, TEXT_COLOR(1, 2, 15));
                WonderTrade_PrintNumber(&app->body, values[i], 32 + i * 20);
            }
        }
        Window_ScheduleCopyToVRAM(&app->body);
    } else {
        Window_SetYPos(&app->message, preview ? 17 : 9);
        Window_FillTilemap(&app->message, 15);
        Window_DrawMessageBoxWithScrollCursor(&app->message, TRUE, WT_MESSAGE_TILE, WT_MESSAGE_PALETTE);
        WonderTrade_Print(app, &app->message, app->statusMessage, 0, 0, TEXT_COLOR(1, 2, 15));
        if (app->state == WT_APP_CODE)
            DrawCode(&app->message, (const unsigned char *)app->keyboard.text, app->keyboard.length);
        else if (app->state == WT_APP_FRIEND && app->room.code[0] && !app->room.level)
            DrawCode(&app->message, app->room.code, WT_WIRE_FRIEND_CODE_SIZE);
        Window_ScheduleCopyToVRAM(&app->message);
    }
    if (app->state == WT_APP_CODE) {
        Bg_ClearTilemap(app->bgConfig, BG_LAYER_SUB_2);
        DrawKeyboard(app, NULL);
        Bg_ScheduleTilemapTransfer(app->bgConfig, BG_LAYER_MAIN_0);
        Bg_ScheduleTilemapTransfer(app->bgConfig, BG_LAYER_SUB_2);
        return;
    }
    Window_FillTilemap(&app->subTitle, 0);
    WonderTrade_Print(app, &app->subTitle, WonderTrade_Text_Title, 0, 2, TEXT_COLOR(15, 2, 0));
    Window_ScheduleCopyToVRAM(&app->subTitle);
    if (app->cursor >= count) app->cursor = 0;
    Bg_LoadTilemapBuffer(app->bgConfig, BG_LAYER_SUB_2, app->buttonTilemap, sizeof(app->buttonTilemap));
    for (int i = 0; i < WT_MENU_MAX_ACTIONS; i++) {
        int y = (WT_PLATINUM_MENU_TOP + i * WT_MENU_SPACING) / 8;
        if (i >= count) {
            Bg_FillTilemapRect(app->bgConfig, BG_LAYER_SUB_2, 0, WT_MENU_LEFT / 8, y, WT_MENU_WIDTH / 8, WT_MENU_HEIGHT / 8, 0);
            continue;
        }
        Bg_ChangeTilemapRectPalette(app->bgConfig, BG_LAYER_SUB_2, WT_MENU_LEFT / 8, y,
            WT_MENU_WIDTH / 8, WT_MENU_HEIGHT / 8, i == app->cursor ? WT_SELECTED_PALETTE : WT_BUTTON_PALETTE);
        Window_FillTilemap(&app->actions[i], 0);
        WonderTrade_Print(app, &app->actions[i], labels[i], -1, 8, TEXT_COLOR(1, 2, 0));
        Window_ScheduleCopyToVRAM(&app->actions[i]);
    }
    Bg_ScheduleTilemapTransfer(app->bgConfig, BG_LAYER_MAIN_0);
    Bg_ScheduleTilemapTransfer(app->bgConfig, BG_LAYER_SUB_0);
    Bg_ScheduleTilemapTransfer(app->bgConfig, BG_LAYER_SUB_2);
}

/* Says why the server refused or handed back the offer, when it said. */
static int WonderTrade_RefusalText(unsigned refusal, int fallback)
{
    switch (refusal) {
    case WT_REFUSAL_EGG: return WonderTrade_Text_RefusedEgg;
    case WT_REFUSAL_MAIL: return WonderTrade_Text_RefusedMail;
    case WT_REFUSAL_INCOMPATIBLE: return WonderTrade_Text_RefusedGame;
    case WT_REFUSAL_ILLEGAL: return WonderTrade_Text_RefusedIllegal;
    case WT_REFUSAL_NAME: return WonderTrade_Text_RefusedName;
    default: return fallback;
    }
}

static void WonderTrade_Show(WonderTradeApp *app, int state, int message)
{
    if (state == WT_APP_MENU) app->friendPicking = FALSE;
    if (state == WT_APP_MENU && app->network.customPreference == WT_CUSTOM_UNSET) {
        app->allowCustom = FALSE;
        state = WT_APP_CUSTOM;
        message = WonderTrade_Text_CustomExplanation;
    }
    app->state = state;
    app->statusMessage = message;
    app->cursor = 0;
    app->touchBlocked = TRUE;
    WonderTrade_Draw(app);
}

static void ShowRoom(WonderTradeApp *app)
{
    int text = WonderTrade_Text_FriendTrade;
    app->friendPicking = FALSE;
    if (app->room.code[0]) {
        text = WonderTrade_Text_FriendCode;
        if (app->room.level) text = app->canReceivePreview ? WonderTrade_Text_PartnerOffer : WonderTrade_Text_CannotHold;
        if (app->room.allowCustom != (app->network.customPreference == WT_CUSTOM_ON)) text = WonderTrade_Text_FriendMode;
    }
    WonderTrade_Show(app, WT_APP_FRIEND, text);
}

static void RoomCommand(WonderTradeApp *app, unsigned action)
{
    WtNetworkFriend command = {0};
    command.action = action;
    if (action != WT_FRIEND_INSPECT && action != WT_FRIEND_RECOVER) command.counter = app->roomCounter;
    memcpy(command.code, action == WT_FRIEND_JOIN ? (const unsigned char *)app->keyboard.text : app->room.code, sizeof(command.code));
    if (action == WT_FRIEND_CREATE || action == WT_FRIEND_JOIN) {
        TrainerInfo *player = SaveData_GetTrainerInfo(app->fieldSystem->saveData);
        for (int i = 0; i < TRAINER_NAME_LEN && player->name[i] != CHAR_EOS; ++i) {
            command.trainer[2 * i] = (u8)player->name[i];
            command.trainer[2 * i + 1] = (u8)(player->name[i] >> 8);
        }
        command.trainer[14] = (u8)player->id;
        command.trainer[15] = (u8)(player->id >> 8);
    } else if (action == WT_FRIEND_OFFER) {
        command.slot = app->selectedSlot;
        command.level = Pokemon_GetValue(Party_GetPokemonBySlotIndex(&app->partySnapshot, app->selectedSlot), MON_DATA_LEVEL, NULL);
    } else if (action == WT_NETWORK_CONFIRM_FRIEND) {
        command.slot = app->room.slot - 1;
    }
    app->friendPicking = FALSE;
    app->roomAction = action;
    if (WonderTradeNetwork_Friend(&app->network, &command))
        WonderTrade_Show(app, WT_APP_PINGING, WonderTrade_Text_Pinging);
    else {
        app->roomAction = 0;
        WonderTrade_Show(app, WT_APP_ERROR, WonderTrade_Text_PingError);
    }
}

static void WonderTrade_Close(WonderTradeApp *app)
{
    if (!app->network.canLeave) return;
    WonderTradeNetwork_Close(&app->network);
    WonderTrade_Show(app, WT_APP_CLOSING, WonderTrade_Text_Disconnecting);
}

static void WonderTrade_StartPicker(WonderTradeApp *app)
{
    // A selection-only snapshot also isolates the party app's form bookkeeping.
    Party_Copy(SaveData_GetParty(app->fieldSystem->saveData), &app->partySnapshot);
    memset(&app->partyMenu, 0, sizeof(app->partyMenu));
    app->partyMenu.party = &app->partySnapshot;
    app->partyMenu.bag = SaveData_GetBag(app->fieldSystem->saveData);
    app->partyMenu.mailbox = SaveData_GetMailbox(app->fieldSystem->saveData);
    app->partyMenu.options = SaveData_GetOptions(app->fieldSystem->saveData);
    app->partyMenu.type = PARTY_MENU_TYPE_BASIC;
    app->partyMenu.mode = PARTY_MENU_MODE_SELECT_NO_PROMPT;
    app->partyMenu.fieldSystem = app->fieldSystem;
    app->selectedSlot = -1;
    app->state = WT_APP_PICKER_FADE;
    StartScreenFade(FADE_BOTH_SCREENS, FADE_TYPE_BRIGHTNESS_OUT, FADE_TYPE_BRIGHTNESS_OUT, COLOR_BLACK, 6, 1, HEAP_ID_WONDER_TRADE);
}

static void WonderTrade_FinishPicker(WonderTradeApp *app)
{
    int slot = app->partyMenu.selectedMonSlot;
    app->state = WT_APP_MENU;
    app->statusMessage = WonderTrade_Text_Choose;
    app->cursor = 0;
    WonderTrade_InitGraphics(app);

    if (slot < 0 || slot >= Party_GetCurrentCount(&app->partySnapshot)) {
        if (app->friendPicking) ShowRoom(app);
        return;
    }

    if (!WtGameSave_Eligible(app->fieldSystem->saveData, slot)) {
        WonderTrade_Show(app, WT_APP_MESSAGE, WonderTrade_Text_Ineligible);
        return;
    }

    if (!WtGameSave_Unique(app->fieldSystem->saveData, slot, HEAP_ID_WONDER_TRADE)) {
        WonderTrade_Show(app, WT_APP_MESSAGE, WonderTrade_Text_Duplicate);
        return;
    }

    app->selectedSlot = slot;
    WonderTrade_Show(app, WT_APP_CONFIRM, app->friendPicking ? WonderTrade_Text_FriendPreview : WonderTrade_Text_Confirm);
}

/* Play the trade animation before a received Pokémon's card. FALSE leaves the
 * card to show alone: the images are missing or the animation has no memory. */
static BOOL WonderTrade_StartSequence(WonderTradeApp *app)
{
    WtReceivedPokemon *received = &app->network.received;
    BoxPokemon *sent = (BoxPokemon *)received->sent, *image = (BoxPokemon *)received->image;
    BOOL room;
    if (!app->fieldSystem || !app->network.hasReceived
        || BoxPokemon_GetValue(sent, MON_DATA_SPECIES, NULL) == 0
        || BoxPokemon_GetValue(image, MON_DATA_SPECIES, NULL) == 0) return FALSE;
    /* Release builds compile out the heap asserts, so a failed probe changes nothing. */
    if (!Heap_Create(HEAP_ID_APPLICATION, HEAP_ID_TRADE_SEQUENCE, WT_TRADE_SEQUENCE_HEAP)) return FALSE;
    room = Heap_Create(HEAP_ID_APPLICATION, HEAP_ID_TRADE_SEQUENCE_PHASE, WT_TRADE_SEQUENCE_HEAP);
    if (room) Heap_Destroy(HEAP_ID_TRADE_SEQUENCE_PHASE);
    Heap_Destroy(HEAP_ID_TRADE_SEQUENCE);
    if (!room) return FALSE;
    /* The original trainer is the partner the animation names. */
    app->partner = TrainerInfo_New(HEAP_ID_WONDER_TRADE);
    TrainerInfo_SetName(app->partner, received->originalTrainer);
    TrainerInfo_SetGender(app->partner, received->originalTrainerGender);
    app->tradeAnimation.sendingPokemon = sent;
    app->tradeAnimation.receivingPokemon = image;
    app->tradeAnimation.otherTrainer = app->partner;
    app->tradeAnimation.background = TRADE_BACKGROUND_WIFI;
    app->tradeAnimation.tradeType = TRADE_TYPE_NORMAL;
    app->tradeAnimation.options = SaveData_GetOptions(app->fieldSystem->saveData);
    app->state = WT_APP_TRADE_FADE;
    StartScreenFade(FADE_BOTH_SCREENS, FADE_TYPE_BRIGHTNESS_OUT, FADE_TYPE_BRIGHTNESS_OUT, COLOR_BLACK, 6, 1, HEAP_ID_WONDER_TRADE);
    return TRUE;
}

static void WonderTrade_FinishSequence(WonderTradeApp *app)
{
    Heap_Free(app->partner);
    app->partner = NULL;
    memset(&app->tradeAnimation, 0, sizeof(app->tradeAnimation));
    mbedtls_platform_zeroize(app->network.received.sent, sizeof(app->network.received.sent));
    mbedtls_platform_zeroize(app->network.received.image, sizeof(app->network.received.image));
    app->state = WT_APP_MESSAGE;
    app->statusMessage = WonderTrade_Text_Completed;
    app->cursor = 0;
    WonderTrade_InitGraphics(app);
    Sound_SetSceneAndPlayBGM(SOUND_SCENE_23, SEQ_BLD_BLD_GTC_sseq, 1);
}

static WonderTradeApp *WonderTrade_Create(ApplicationManager *appMan, FieldSystem *fieldSystem, int state, int message, BOOL visible)
{
    Heap_Create(HEAP_ID_APPLICATION, HEAP_ID_WONDER_TRADE, 0x80000);
    WonderTradeApp *app = ApplicationManager_NewData(appMan, sizeof(WonderTradeApp), HEAP_ID_WONDER_TRADE);
    memset(app, 0, sizeof(*app));
    app->fieldSystem = fieldSystem;
    app->game.save = SaveData_Ptr(); app->game.heapID = HEAP_ID_WONDER_TRADE;
    PlayTime_FlagNotStarted();
    app->selectedSlot = -1;
    app->messages = MessageLoader_Init(MSG_LOADER_PRELOAD_ENTIRE_BANK, NARC_INDEX_MSGDATA__PL_MSG, TEXT_BANK_WONDER_TRADE, HEAP_ID_WONDER_TRADE);
    app->bgConfig = BgConfig_New(HEAP_ID_WONDER_TRADE);
    app->state = state;
    app->statusMessage = message;
    if (visible) WonderTrade_InitGraphics(app);
    return app;
}

static BOOL WonderTrade_Init(ApplicationManager *appMan, int *state)
{
    WonderTradeApp *app = WonderTrade_Create(appMan, ApplicationManager_Args(appMan), WT_APP_CONNECTING, WonderTrade_Text_Connecting, TRUE);
    /* The GTS menu's theme and scene; the field map restores its own music on return. */
    Sound_SetSceneAndPlayBGM(SOUND_SCENE_23, SEQ_BLD_BLD_GTC_sseq, 1);
    WonderTradeNetwork_Start(&app->network, &app->game);
    WonderTrade_Draw(app);
    return TRUE;
}

static void WonderTrade_BootWorker(void *arg)
{
    WonderTradeBootWorker *worker = arg;
    WtJournalIO io = { &worker->flash, WtFlash_ReadBank, WtFlash_WriteBank, WtFlash_Hash };
    worker->game.save = SaveData_Ptr(); worker->game.heapID = HEAP_ID_WONDER_TRADE;
    worker->result = WtBoot_Check(&worker->game, io);
}

static BOOL WonderTrade_BootInit(ApplicationManager *appMan, int *state)
{
    WonderTradeApp *app;
    WonderTradeBootWorker *worker;
    void *stackTop;
    WtRecovery_Begin();
    /* A normal boot shows nothing: a screen opens only for recovery or a long check. */
    app = WonderTrade_Create(appMan, NULL, WT_APP_BOOT, WonderTrade_Text_CheckingSave, FALSE);
    worker = Heap_Alloc(HEAP_ID_WONDER_TRADE, sizeof(*worker));
    memset(worker, 0, sizeof(*worker)); app->boot = worker;
    stackTop = (void *)(((u32)worker->stack + WT_BOOT_STACK_SIZE) & ~7);
    OS_CreateThread(&worker->thread, WonderTrade_BootWorker, worker, stackTop,
        WT_BOOT_STACK_SIZE - 8, OS_GetThreadPriority(OS_GetCurrentThread()) + 1);
    memset((void *)(worker->thread.stackTop + sizeof(u32)), 0xa5,
        worker->thread.stackBottom - worker->thread.stackTop - 2 * sizeof(u32));
    OS_WakeupThreadDirect(&worker->thread);
    return TRUE;
}

static BOOL WonderTrade_BootPoll(WonderTradeApp *app)
{
    WonderTradeBootWorker *worker = app->boot;
    const unsigned char *stack;
    u32 size, unused;
    if (!OS_IsThreadTerminated(&worker->thread)) {
        /* Usually this finishes unseen; only a slow check opens the screen early. */
        if (!app->graphicsReady && ++app->bootFrames == WT_BOOT_SILENT_FRAMES) WonderTrade_InitGraphics(app);
        return FALSE;
    }
    OS_JoinThread(&worker->thread);
    stack = (const unsigned char *)(worker->thread.stackTop + sizeof(u32));
    size = worker->thread.stackBottom - worker->thread.stackTop - 2 * sizeof(u32);
    for (unused = 0; unused < size && stack[unused] == 0xa5; unused++) { (void)0; }
    if (unused < 256 || OS_GetStackStatus(&worker->thread) != OS_STACK_NO_ERROR || worker->result != 0) WtRecovery_Block();
    mbedtls_platform_zeroize(worker, sizeof(*worker));
    Heap_Free(worker); app->boot = NULL;
    if (WtRecovery_CanWrite()) return TRUE;
    app->state = WT_APP_RECOVERY;
    app->statusMessage = WonderTrade_Text_RecoveryRequired;
    if (app->graphicsReady) WonderTrade_Draw(app);
    else WonderTrade_InitGraphics(app);
    return FALSE;
}

static void WonderTrade_Back(WonderTradeApp *app)
{
    if (app->state == WT_APP_CUSTOM && app->network.customPreference != WT_CUSTOM_UNSET) {
        WonderTrade_Show(app, WT_APP_MENU, app->network.tradePhase == WT_JOURNAL_IDLE ? WonderTrade_Text_Choose : WonderTrade_Text_Queued);
        return;
    }
    if (app->state == WT_APP_CODE || (app->state == WT_APP_CONFIRM && app->friendPicking)) {
        ShowRoom(app);
    } else if (app->state == WT_APP_FRIEND) {
        WonderTrade_Show(app, WT_APP_MENU, WonderTrade_Text_Choose);
    } else if (app->state == WT_APP_CONFIRM) {
        app->selectedSlot = -1;
        WonderTrade_Show(app, WT_APP_MENU, WonderTrade_Text_Choose);
    } else if (app->state == WT_APP_COLLECT_CONFIRM || app->state == WT_APP_CANCEL_CONFIRM) {
        WonderTrade_Show(app, WT_APP_MENU, WonderTrade_Text_Queued);
    } else if (app->state == WT_APP_MESSAGE && !app->network.needsEntropy) {
        WonderTrade_Show(app, WT_APP_MENU, app->network.tradePhase == WT_JOURNAL_IDLE ? WonderTrade_Text_Choose : WonderTrade_Text_Queued);
    } else {
        WonderTrade_Close(app);
    }
}

static void WonderTrade_Activate(WonderTradeApp *app, int choice)
{
    switch (app->state) {
    case WT_APP_FRIEND: {
        int labels[WT_MENU_MAX_ACTIONS];
        WonderTrade_Actions(app, labels);
        switch (labels[choice]) {
        case WonderTrade_Text_CreateCode: RoomCommand(app, WT_FRIEND_CREATE); break;
        case WonderTrade_Text_JoinCode:
            CpKeyboard_Reset(&app->keyboard, WT_WIRE_FRIEND_CODE_SIZE);
            app->keyboard.hex = TRUE;
            app->keyboard.shown = TRUE;
            WonderTrade_Show(app, WT_APP_CODE, WonderTrade_Text_FriendCodeInput);
            break;
        case WonderTrade_Text_OfferFriend:
            app->friendPicking = TRUE;
            WonderTrade_StartPicker(app);
            break;
        case WonderTrade_Text_ConfirmAction:
            RoomCommand(app, WT_NETWORK_CONFIRM_FRIEND);
            break;
        case WonderTrade_Text_CheckStatus: RoomCommand(app, WT_FRIEND_INSPECT); break;
        case WonderTrade_Text_CancelOffer: RoomCommand(app, WT_FRIEND_CANCEL); break;
        default: WonderTrade_Back(app); break;
        }
        break;
    }
    case WT_APP_RECOVERY:
        WonderTradeNetwork_Start(&app->network, &app->game);
        WonderTrade_Show(app, WT_APP_CONNECTING, WonderTrade_Text_Connecting);
        break;
    case WT_APP_CONNECTING:
    case WT_APP_PINGING:
        WonderTrade_Close(app);
        break;
    case WT_APP_CONFIRM:
    case WT_APP_COLLECT_CONFIRM:
    case WT_APP_CANCEL_CONFIRM:
        if (choice == 1) {
            WonderTrade_Back(app);
        } else if (app->state == WT_APP_CONFIRM && app->friendPicking) {
            RoomCommand(app, WT_FRIEND_OFFER);
        } else {
            if (app->state == WT_APP_CONFIRM) WonderTradeNetwork_Trade(&app->network, app->selectedSlot);
            else WonderTradeNetwork_Collect(&app->network, app->state == WT_APP_CANCEL_CONFIRM);
            WonderTrade_Show(app, WT_APP_PINGING, WonderTrade_Text_Pinging);
        }
        break;
    case WT_APP_MESSAGE:
        if (app->statusMessage == WonderTrade_Text_Explanation && choice == 0) {
            app->allowCustom = app->network.customPreference == WT_CUSTOM_ON;
            WonderTrade_Show(app, WT_APP_CUSTOM, WonderTrade_Text_CustomExplanation);
        } else WonderTrade_Back(app);
        break;
    case WT_APP_ERROR:
        if (choice == 0) {
            WonderTradeNetwork_Close(&app->network);
            WonderTrade_Show(app, WT_APP_RESTART, WonderTrade_Text_Disconnecting);
        } else WonderTrade_Close(app);
        break;
    case WT_APP_CUSTOM:
        if (choice == 0) {
            app->allowCustom = !app->allowCustom;
            WonderTrade_Show(app, WT_APP_CUSTOM, WonderTrade_Text_CustomExplanation);
        } else if (choice == 1) {
            WonderTradeNetwork_SetCustom(&app->network, app->allowCustom);
            WonderTrade_Show(app, app->network.wirelessStarted ? WT_APP_PINGING : WT_APP_CONNECTING, WonderTrade_Text_CheckingSave);
        } else WonderTrade_Back(app);
        break;
    case WT_APP_MENU:
        if (choice == 0) {
            if (app->network.tradePhase == WT_JOURNAL_IDLE && app->fieldSystem) WonderTrade_StartPicker(app);
            else WonderTrade_Show(app, WT_APP_COLLECT_CONFIRM, WonderTrade_Text_ConfirmCollect);
        } else if (choice == 1) {
            /* Holding Select keeps the hardware-validation numbers available. */
            if (app->network.tradePhase == WT_JOURNAL_IDLE) WonderTrade_Show(app, WT_APP_MESSAGE,
                JOY_HELD(PAD_BUTTON_SELECT) ? WonderTrade_Text_Diagnostics : WonderTrade_Text_Explanation);
            else WonderTrade_Show(app, WT_APP_CANCEL_CONFIRM, WonderTrade_Text_ConfirmCancel);
        } else if (choice == 2 && app->network.tradePhase == WT_JOURNAL_IDLE && app->fieldSystem) {
            RoomCommand(app, WT_FRIEND_RECOVER);
        } else if (choice == 2) {
            app->allowCustom = app->network.customPreference == WT_CUSTOM_ON;
            WonderTrade_Show(app, WT_APP_CUSTOM, WonderTrade_Text_CustomExplanation);
        } else WonderTrade_Close(app);
        break;
    }
}

static void KeyboardInput(WonderTradeApp *app)
{
    CpKeyboard *keyboard = &app->keyboard;
    CpKeyboard previous = *keyboard;
    u32 keys = gSystem.pressedKeys;
    int index = -1;
    if (!gSystem.touchHeld) app->touchBlocked = FALSE;
    else if (!app->touchBlocked && gSystem.touchPressed)
        index = CpKeyboard_Touch(keyboard, gSystem.touchX, gSystem.touchY);
    if (index < 0) {
        if ((keys & PAD_BUTTON_X) || ((keys & PAD_BUTTON_B) && !keyboard->length)) {
            ShowRoom(app);
            return;
        }
        if (keys & PAD_BUTTON_B) index = CP_KEY_INDEX_DELETE;
        else if (keys & PAD_BUTTON_A) index = keyboard->cursor;
    }
    if (index >= 0 && CpKeyboard_Enabled(keyboard, index)) {
        enum CpKeyKind action = CpKeyboard_Press(keyboard, index);
        if (action == CP_KEY_JOIN) {
            RoomCommand(app, WT_FRIEND_JOIN);
            return;
        }
        if (action == CP_KEY_BACK) {
            ShowRoom(app);
            return;
        }
        keyboard->cursor = CpKeyboard_Move(keyboard, (keys & PAD_BUTTON_B) ? keyboard->cursor : index, 0, 0);
    } else {
        int dx = (keys & PAD_KEY_LEFT) ? -1 : (keys & PAD_KEY_RIGHT) ? 1 : 0;
        int dy = (keys & PAD_KEY_UP) ? -1 : (keys & PAD_KEY_DOWN) ? 1 : 0;
        if (!dx && !dy) return;
        keyboard->cursor = CpKeyboard_Move(keyboard, keyboard->cursor, dx, dy);
    }
    if (keyboard->length != previous.length) {
        Window_FillRectWithColor(&app->message, 15, 4, 24, 100, 16);
        DrawCode(&app->message, (const unsigned char *)keyboard->text, keyboard->length);
        Window_ScheduleCopyToVRAM(&app->message);
    }
    DrawKeyboard(app, &previous);
}

static void WonderTrade_HandleInput(WonderTradeApp *app)
{
    int labels[WT_MENU_MAX_ACTIONS];
    int count = WonderTrade_Actions(app, labels);
    if (app->state == WT_APP_CODE) {
        KeyboardInput(app);
        return;
    }
    int touched = WtMenu_Touch(&app->touchBlocked, gSystem.touchPressed, gSystem.touchHeld,
        gSystem.touchX, gSystem.touchY + WT_MENU_TOP - WT_PLATINUM_MENU_TOP, count);
    if (app->state != WT_APP_RECOVERY && JOY_NEW(PAD_BUTTON_B | PAD_BUTTON_X)) {
        if (app->state == WT_APP_MESSAGE && JOY_NEW(PAD_BUTTON_X)) WonderTrade_Close(app);
        else WonderTrade_Back(app);
        return;
    }
    if (!count) return;
    if (touched >= 0) {
        Sound_PlayEffect(SE_CONFIRM_sseq_3);
        app->cursor = touched;
        WonderTrade_Activate(app, touched);
    } else if (JOY_NEW(PAD_KEY_UP | PAD_KEY_DOWN)) {
        app->cursor = (app->cursor + (JOY_NEW(PAD_KEY_UP) ? count - 1 : 1)) % count;
        Sound_PlayEffect(SE_CONFIRM_sseq_3);
        WonderTrade_Draw(app);
    } else if (JOY_NEW(PAD_BUTTON_A)) {
        Sound_PlayEffect(SE_CONFIRM_sseq_3);
        WonderTrade_Activate(app, app->cursor);
    }
}

static BOOL WonderTrade_Main(ApplicationManager *appMan, int *state)
{
    WonderTradeApp *app = ApplicationManager_Data(appMan);
    if (app->state == WT_APP_BOOT) return WonderTrade_BootPoll(app);
    if (app->state == WT_APP_RECOVERY) {
        WonderTrade_HandleInput(app);
        return FALSE;
    }
    BOOL couldLeave = app->network.canLeave;
    WonderTradeNetwork_Update(&app->network);
    if (app->graphicsReady && couldLeave != app->network.canLeave) WonderTrade_Draw(app);

    if (app->state == WT_APP_PICKER_FADE) {
        if (IsScreenFadeDone()) {
            WonderTrade_FreeGraphics(app);
            app->picker = ApplicationManager_New(&gPokemonPartyAppTemplate,
                &app->partyMenu,
                HEAP_ID_WONDER_TRADE);
            app->state = WT_APP_PICKER;
        }
        return FALSE;
    }
    if (app->state == WT_APP_PICKER) {
        if (ApplicationManager_Exec(app->picker)) {
            ApplicationManager_Free(app->picker);
            app->picker = NULL;
            WonderTrade_FinishPicker(app);
        }
        return FALSE;
    }
    if (app->state == WT_APP_TRADE_FADE) {
        if (IsScreenFadeDone()) {
            WonderTrade_FreeGraphics(app);
            app->sequence = ApplicationManager_New(&sWonderTradeSequenceTemplate,
                &app->tradeAnimation, HEAP_ID_WONDER_TRADE);
            app->state = WT_APP_TRADE;
        }
        return FALSE;
    }
    if (app->state == WT_APP_TRADE) {
        if (ApplicationManager_Exec(app->sequence)) {
            ApplicationManager_Free(app->sequence);
            app->sequence = NULL;
            WonderTrade_FinishSequence(app);
        }
        return FALSE;
    }
    if (app->state == WT_APP_CLOSING) {
        return app->network.state == WT_NET_CLOSED;
    }
    if (app->state == WT_APP_RESTART) {
        if (app->network.state == WT_NET_CLOSED) {
            WonderTradeNetwork_Start(&app->network, &app->game);
            WonderTrade_Show(app, WT_APP_CONNECTING, WonderTrade_Text_Connecting);
        }
        return FALSE;
    }

    if (app->state == WT_APP_CONNECTING || app->state == WT_APP_PINGING) {
        WonderTrade_HandleInput(app);
        if (app->state == WT_APP_CLOSING) return FALSE;
        if (app->network.state == WT_NET_ERROR) {
            app->roomAction = 0;
            app->friendPicking = FALSE;
            WonderTrade_Show(app, WT_APP_ERROR, app->network.error == WT_NET_ERROR_UNKNOWN_SAVE ? WonderTrade_Text_UnknownSave
                : app->state == WT_APP_CONNECTING ? WonderTrade_Text_ConnectionError : WonderTrade_Text_PingError);
        } else if (app->network.state == WT_NET_CUSTOM) {
            app->allowCustom = FALSE;
            WonderTrade_Show(app, WT_APP_CUSTOM, WonderTrade_Text_CustomExplanation);
        } else if (app->state == WT_APP_CONNECTING && app->network.state == WT_NET_READY) {
            WonderTradeNetwork_Trade(&app->network, -1);
            WonderTrade_Show(app, WT_APP_PINGING, WonderTrade_Text_Pinging);
        } else if (app->network.state == WT_NET_RESPONSE) {
            unsigned roomAction = app->roomAction;
            app->roomAction = 0;
            app->selectedSlot = -1;
            if (roomAction && app->network.reply.operation == WT_OP_FRIEND) {
                const WtWireReply *reply = &app->network.reply;
                if (reply->result == WT_RESULT_OK) {
                    app->roomCounter = reply->nextCounter;
                    app->room = reply->body.room;
                    app->canReceivePreview = app->room.level && WtGame_CanHold(&app->game, app->room.pokemon);
                    ShowRoom(app);
                } else {
                    int text = reply->result == WT_RESULT_NOT_FOUND ? WonderTrade_Text_CheckFriendCode
                        : reply->result == WT_RESULT_ILLEGAL_POKEMON ? WonderTrade_Text_Rejected : WonderTrade_Text_PingError;
                    WonderTrade_Show(app, WT_APP_MESSAGE, text);
                }
            } else if (app->network.needsEntropy) WonderTrade_Show(app, WT_APP_MESSAGE, WonderTrade_Text_KeepPlaying);
            else if (!app->fieldSystem && app->network.canLeave) WonderTrade_Close(app);
            else if (app->network.completed && app->network.returned)
                WonderTrade_Show(app, WT_APP_MESSAGE, WonderTrade_RefusalText(app->network.refusal, WonderTrade_Text_Returned));
            else if (app->network.completed) {
                if (!WonderTrade_StartSequence(app)) WonderTrade_Show(app, WT_APP_MESSAGE, WonderTrade_Text_Completed);
            }
            else if (app->network.rejected)
                WonderTrade_Show(app, WT_APP_MESSAGE, WonderTrade_RefusalText(app->network.refusal, WonderTrade_Text_Rejected));
            else if (app->network.superseded && app->network.tradePhase == WT_JOURNAL_IDLE) WonderTrade_Show(app, WT_APP_MESSAGE, WonderTrade_Text_Superseded);
            else if (app->network.refused) WonderTrade_Show(app, WT_APP_MESSAGE, WonderTrade_Text_CannotHold);
            else if (app->network.waiting) WonderTrade_Show(app, WT_APP_MESSAGE, WonderTrade_Text_Waiting);
            else if (app->network.held) WonderTrade_Show(app, WT_APP_MENU, WonderTrade_Text_AlreadyHeld);
            else if (app->network.tradePhase == WT_JOURNAL_RECEIVED || app->network.tradePhase == WT_JOURNAL_RESTORING)
                WonderTrade_Show(app, WT_APP_MENU, WonderTrade_Text_NoRoom);
            else WonderTrade_Show(app, WT_APP_MENU, app->network.tradePhase == WT_JOURNAL_IDLE ? WonderTrade_Text_Choose : WonderTrade_Text_Queued);
        }
        return FALSE;
    }

    WonderTrade_HandleInput(app);
    return FALSE;
}

static BOOL WonderTrade_Exit(ApplicationManager *appMan, int *state)
{
    WonderTradeApp *app = ApplicationManager_Data(appMan);
    mbedtls_platform_zeroize(&app->network.received, sizeof(app->network.received));
    if (app->fieldSystem) PlayTime_Start(SaveData_GetPlayTime(app->fieldSystem->saveData));
    WonderTrade_FreeGraphics(app);
    Heap_Free(app->bgConfig);
    MessageLoader_Free(app->messages);
    ApplicationManager_FreeData(appMan);
    Heap_Destroy(HEAP_ID_WONDER_TRADE);
    return TRUE;
}

const ApplicationManagerTemplate gWonderTradeAppTemplate = {
    WonderTrade_Init, WonderTrade_Main, WonderTrade_Exit, FS_OVERLAY_ID_NONE
};

const ApplicationManagerTemplate gWonderTradeBootAppTemplate = {
    WonderTrade_BootInit, WonderTrade_Main, WonderTrade_Exit, FS_OVERLAY_ID_NONE
};
