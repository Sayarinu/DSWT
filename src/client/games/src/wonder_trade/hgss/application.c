#include "wonder_trade/hgss/application.h"

#include <nitro.h>
#include <string.h>
#include <mbedtls/platform_util.h>

#include "global.h"

#include "constants/charcode.h"
#include "constants/pokemon.h"
#include "constants/sndseq.h"
#include "constants/species.h"

#include "data/sbox_gra.naix"
#include "graphic/plist_gra.naix"
#include "msgdata/msg.naix"
#include "msgdata/msg/msg_0829.h"

#include "bag.h"
#include "bg_window.h"
#include "field_system.h"
#include "font.h"
#include "gf_gfx_loader.h"
#include "gf_gfx_planes.h"
#include "heap.h"
#include "mail.h"
#include "menu_input_state.h"
#include "msgdata.h"
#include "overlay_71.h"
#include "options.h"
#include "party.h"
#include "party_menu.h"
#include "player_data.h"
#include "pm_string.h"
#include "pokemon.h"
#include "pokepic.h"
#include "render_window.h"
#include "save_arrays.h"
#include "screen_fade.h"
#include "sound_02004A44.h"
#include "string_util.h"
#include "system.h"
#include "text.h"
#include "trade_anim.h"
#include "unk_02005D10.h"
#include "unk_020210A0.h"
#include "unk_02018380.h"
#include "wonder_trade/boot.h"
#include "wonder_trade/flash.h"
#include "wonder_trade/hgss/game_save.h"
#include "wonder_trade/keyboard.h"
#include "wonder_trade/menu_input.h"
#include "wonder_trade/network.h"
#include "wonder_trade/pokemon_codec.h"
#include "wonder_trade/recovery.h"

/* The same screens, actions and flow as Platinum's Wonder Trade, drawn with
 * HeartGold and SoulSilver's own parts: the party screen's background, the
 * player's message box frame, the standard window frame, the touch-screen
 * buttons, the wait icon and the party menu itself. */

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
    WT_APP_SAVE_FIRST,
};

#define WT_HEAP_SIZE 0x80000

FS_EXTERN_OVERLAY(OVY_71);

/* The game's own trade animation, as NPC, link and GTS trades play it. */
static const OverlayManagerTemplate sWonderTradeSequenceTemplate = {
    TradeSequence_Init, TradeSequence_Main, TradeSequence_Exit, FS_OVERLAY_ID(OVY_71)
};

/* TradeSequence_Init creates HEAP_ID_56 and HEAP_ID_57 of this size from HEAP_ID_3. */
#define WT_TRADE_SEQUENCE_HEAP 0x18000
/* Its Wi-Fi background and the full exchange, as GTS trades show. */
#define WT_TRADE_SEQUENCE_WIFI 3
#define WT_TRADE_SEQUENCE_EXCHANGE 1
#define WT_BOOT_STACK_SIZE 0x8000
#define WT_FADE_FRAMES 6
#define WT_PRESS_FRAMES 8

/* Main BG0 and BG1 share one character block. Tiles: */
#define WT_TITLE_TILE 1        /* 28x2 */
#define WT_MESSAGE_TILE 57     /* 23x4 */
#define WT_DETAILS_TILE 219    /* 16x10 */
#define WT_BODY_TILE 399       /* 26x16; the card shares it, never shown together */
#define WT_PREVIEW_TILE 847    /* 10x10 */
#define WT_FRAME_TILE 985      /* standard window frame, 9 tiles */
#define WT_MESSAGE_FRAME_TILE 994 /* message box frame and cursor, 30 tiles */
/* Main palettes. */
#define WT_PAL_BACKGROUND 0
#define WT_PAL_FONT 1
#define WT_PAL_FRAME 2
#define WT_PAL_MESSAGE_FRAME 3
#define WT_PAL_PREVIEW 4
/* Sub BG0 tiles and palettes. */
#define WT_SUB_TITLE_TILE 1    /* 28x2 */
#define WT_HGSS_MENU_TOP (WT_MENU_TOP - 8)
#define WT_BUTTON_TILE 57      /* 16x2 each */
#define WT_SBOX_TILE 0x300
#define WT_PAL_SBOX 2
#define WT_DISABLED_KEY_PALETTE 3

#define WT_COLOR_TEXT MAKE_TEXT_COLOR(1, 2, 15)
#define WT_COLOR_TITLE MAKE_TEXT_COLOR(1, 2, 0)
#define WT_COLOR_PANEL MAKE_TEXT_COLOR(1, 2, 0)
#define WT_COLOR_CODE MAKE_TEXT_COLOR(2, 15, 15)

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
    Window title, message, details, body, card, preview, subTitle;
    Window buttons[WT_MENU_MAX_ACTIONS];
    MsgData *messages;
    WaitingIcon *waitingIcon;
    PokepicTemplate previewTemplate;
    BOOL previewLoaded;
    OverlayManager *picker;
    PartyMenuArgs *partyMenu;
    OverlayManager *sequence;
    TRADE_ANIM_WORK tradeAnimation;
    PlayerProfile *partner;
    Party *partySnapshot;
    int state;
    int statusMessage;
    int cursor;
    int selectedSlot;
    int pressTimer;
    BOOL touchBlocked;
    BOOL touchInput;
    BOOL graphicsReady;
    BOOL redraw;
    BOOL leaving;
    WonderTradeBootWorker *boot;
    int bootFrames;
    WtGame game;
} WonderTradeApp;

static void WonderTrade_Draw(WonderTradeApp *app);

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
    case WT_APP_SAVE_FIRST:
        labels[0] = WonderTrade_Text_Exit;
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

static SaveData *WonderTrade_Save(WonderTradeApp *app)
{
    return app->game.save;
}

static Party *WonderTrade_Party(WonderTradeApp *app)
{
    return SaveArray_Party_Get(WonderTrade_Save(app));
}

static void WonderTrade_VBlank(void *arg)
{
    WonderTradeApp *app = arg;
    DoScheduledBgGpuUpdates(app->bgConfig);
    OS_SetIrqCheckFlag(OS_IE_V_BLANK);
}

static void WonderTrade_InitBg(BgConfig *bgConfig, u8 layer, u8 screenBase, u8 charBase, u8 priority)
{
    BgTemplate template = {
        .x = 0, .y = 0, .bufferSize = 0x800, .baseTile = 0,
        .size = GF_BG_SCR_SIZE_256x256, .colorMode = GX_BG_COLORMODE_16,
        .screenBase = screenBase, .charBase = charBase,
        .bgExtPltt = GX_BG_EXTPLTT_01, .priority = priority, .areaOver = GX_BG_AREAOVER_XLU,
        .dummy = 0, .mosaic = FALSE,
    };
    InitBgFromTemplate(bgConfig, layer, &template, GF_BG_TYPE_TEXT);
    BgClearTilemapBufferAndCommit(bgConfig, layer);
}

/* The party screen's backdrop: a Poké Ball on soft teal. */
static void WonderTrade_LoadBackdrop(WonderTradeApp *app, GFBgLayer layer, enum GFPalLoadLocation palettes)
{
    GfGfxLoader_LoadCharData(NARC_graphic_plist_gra, NARC_plist_gra_plist_gra_00000012_NCGR, app->bgConfig, layer, 0, 0, FALSE, HEAP_ID_WONDER_TRADE);
    GfGfxLoader_LoadScrnData(NARC_graphic_plist_gra, NARC_plist_gra_plist_gra_00000014_NSCR, app->bgConfig, layer, 0, 0, FALSE, HEAP_ID_WONDER_TRADE);
    GfGfxLoader_GXLoadPal(NARC_graphic_plist_gra, NARC_plist_gra_plist_gra_00000013_NCLR, palettes, GF_PAL_SLOT_0_OFFSET, 0x20, HEAP_ID_WONDER_TRADE);
}

/* Retail applications build their screens hidden, then fade in (options_app.c). */
static void WonderTrade_InitGraphics(WonderTradeApp *app)
{
    static const GraphicsBanks banks = {
        .bg = GX_VRAM_BG_128_A,
        .bgextpltt = GX_VRAM_BGEXTPLTT_NONE,
        .subbg = GX_VRAM_SUB_BG_128_C,
        .subbgextpltt = GX_VRAM_SUB_BGEXTPLTT_NONE,
        .obj = GX_VRAM_OBJ_NONE,
        .objextpltt = GX_VRAM_OBJEXTPLTT_NONE,
        .subobj = GX_VRAM_SUB_OBJ_NONE,
        .subobjextpltt = GX_VRAM_SUB_OBJEXTPLTT_NONE,
        .tex = GX_VRAM_TEX_NONE,
        .texpltt = GX_VRAM_TEXPLTT_NONE,
    };
    static const GraphicsModes modes = {
        .dispMode = GX_DISPMODE_GRAPHICS,
        .bgMode = GX_BGMODE_0,
        .subMode = GX_BGMODE_0,
        ._2d3dMode = GX_BG0_AS_2D,
    };
    static const u16 disabledKeyPalette[16] = {
        0, GX_RGB(12,12,12), GX_RGB(22,22,22), GX_RGB(26,26,26)
    };
    void *sbox;
    NNSG2dPaletteData *sboxPalette;
    int i;

    sub_0200FBF4(PM_LCD_TOP, RGB_BLACK);
    sub_0200FBF4(PM_LCD_BOTTOM, RGB_BLACK);
    Main_SetVBlankIntrCB(NULL, NULL);
    HBlankInterruptDisable();
    GfGfx_DisableEngineAPlanes();
    GfGfx_DisableEngineBPlanes();
    GX_SetVisiblePlane(0);
    GXS_SetVisiblePlane(0);
    GfGfx_SetBanks(&banks);
    GX_SetDispSelect(GX_DISP_SELECT_MAIN_SUB);
    G2_BlendNone();
    G2S_BlendNone();
    ResetVisibleHardwareWindows(PM_LCD_TOP);
    ResetVisibleHardwareWindows(PM_LCD_BOTTOM);
    EnableTouchPad();
    InitializeTouchPad(4);
    FontID_Alloc(FONT_UNK_4, HEAP_ID_WONDER_TRADE);
    SetBothScreensModesAndDisable(&modes);

    WonderTrade_InitBg(app->bgConfig, GF_BG_LYR_MAIN_0, GX_BG_SCRBASE_0x0000, GX_BG_CHARBASE_0x04000, 0);
    WonderTrade_InitBg(app->bgConfig, GF_BG_LYR_MAIN_1, GX_BG_SCRBASE_0x0800, GX_BG_CHARBASE_0x04000, 1);
    WonderTrade_InitBg(app->bgConfig, GF_BG_LYR_MAIN_3, GX_BG_SCRBASE_0x1000, GX_BG_CHARBASE_0x0c000, 3);
    WonderTrade_InitBg(app->bgConfig, GF_BG_LYR_SUB_0, GX_BG_SCRBASE_0x0000, GX_BG_CHARBASE_0x04000, 0);
    WonderTrade_InitBg(app->bgConfig, GF_BG_LYR_SUB_3, GX_BG_SCRBASE_0x1000, GX_BG_CHARBASE_0x0c000, 3);
    BG_ClearCharDataRange(GF_BG_LYR_MAIN_0, 0x20, 0, HEAP_ID_WONDER_TRADE);
    BG_ClearCharDataRange(GF_BG_LYR_SUB_0, 0x20, 0, HEAP_ID_WONDER_TRADE);

    WonderTrade_LoadBackdrop(app, GF_BG_LYR_MAIN_3, GF_PAL_LOCATION_MAIN_BG);
    WonderTrade_LoadBackdrop(app, GF_BG_LYR_SUB_3, GF_PAL_LOCATION_SUB_BG);
    LoadFontPal0(GF_PAL_LOCATION_MAIN_BG, GF_PAL_SLOT_1_OFFSET, HEAP_ID_WONDER_TRADE);
    LoadFontPal0(GF_PAL_LOCATION_SUB_BG, GF_PAL_SLOT_1_OFFSET, HEAP_ID_WONDER_TRADE);
    BG_LoadPlttData(GF_PAL_LOCATION_SUB_BG, disabledKeyPalette, sizeof(disabledKeyPalette), WT_DISABLED_KEY_PALETTE * 0x20);
    LoadUserFrameGfx1(app->bgConfig, GF_BG_LYR_MAIN_0, WT_FRAME_TILE, WT_PAL_FRAME, 0, HEAP_ID_WONDER_TRADE);
    LoadUserFrameGfx2(app->bgConfig, GF_BG_LYR_MAIN_0, WT_MESSAGE_FRAME_TILE, WT_PAL_MESSAGE_FRAME,
        Options_GetFrame(Save_PlayerData_GetOptionsAddr(WonderTrade_Save(app))), HEAP_ID_WONDER_TRADE);
    /* The touch-screen buttons of HeartGold and SoulSilver's field menus. */
    sbox = GfGfxLoader_LoadFromNarc(NARC_data_sbox_gra, sbox_gra_NCGR, FALSE, HEAP_ID_WONDER_TRADE, FALSE);
    {
        NNSG2dCharacterData *chars;
        NNS_G2dGetUnpackedBGCharacterData(sbox, &chars);
        BG_LoadCharTilesData(app->bgConfig, GF_BG_LYR_SUB_0, chars->pRawData, chars->szByte, WT_SBOX_TILE);
    }
    Heap_Free(sbox);
    sbox = GfGfxLoader_LoadFromNarc(NARC_data_sbox_gra, sbox_gra_NCLR, FALSE, HEAP_ID_WONDER_TRADE, FALSE);
    NNS_G2dGetUnpackedPaletteData(sbox, &sboxPalette);
    BG_LoadPlttData(GF_PAL_LOCATION_SUB_BG, sboxPalette->pRawData, 0x20, WT_PAL_SBOX * 0x20);
    Heap_Free(sbox);

    /* Every frame sits inside the backdrop's light panel, tiles 2 to 29: the
     * title one tile in from its edge, the field's message box (dialog_box.c)
     * at its own height but narrowed to the panel. */
    AddWindowParameterized(app->bgConfig, &app->title, GF_BG_LYR_MAIN_0, 3, 2, 28, 2, WT_PAL_FONT, WT_TITLE_TILE);
    AddWindowParameterized(app->bgConfig, &app->message, GF_BG_LYR_MAIN_0, 4, 19, 23, 4, WT_PAL_FONT, WT_MESSAGE_TILE);
    AddWindowParameterized(app->bgConfig, &app->details, GF_BG_LYR_MAIN_0, 3, 5, 16, 10, WT_PAL_FONT, WT_DETAILS_TILE);
    AddWindowParameterized(app->bgConfig, &app->body, GF_BG_LYR_MAIN_0, 3, 5, 26, 16, WT_PAL_FONT, WT_BODY_TILE);
    AddWindowParameterized(app->bgConfig, &app->card, GF_BG_LYR_MAIN_1, 3, 5, 26, 10, WT_PAL_FONT, WT_BODY_TILE);
    AddWindowParameterized(app->bgConfig, &app->preview, GF_BG_LYR_MAIN_0, 19, 5, 10, 10, WT_PAL_PREVIEW, WT_PREVIEW_TILE);
    AddWindowParameterized(app->bgConfig, &app->subTitle, GF_BG_LYR_SUB_0, 3, 2, 28, 2, WT_PAL_FONT, WT_SUB_TITLE_TILE);
    for (i = 0; i < WT_MENU_MAX_ACTIONS; i++) {
        AddWindowParameterized(app->bgConfig, &app->buttons[i], GF_BG_LYR_SUB_0,
            WT_MENU_LEFT / 8 + 1, (WT_HGSS_MENU_TOP + i * WT_MENU_SPACING) / 8 + 1,
            WT_MENU_WIDTH / 8 - 2, WT_MENU_HEIGHT / 8 - 2, WT_PAL_SBOX, WT_BUTTON_TILE + i * 32);
    }
    app->previewLoaded = FALSE;
    app->graphicsReady = TRUE;
    app->touchBlocked = TRUE;
    app->pressTimer = 0;
    WonderTrade_Draw(app);
    Main_SetVBlankIntrCB(WonderTrade_VBlank, app);
    GfGfx_EngineATogglePlanes(GX_PLANEMASK_BG0 | GX_PLANEMASK_BG1 | GX_PLANEMASK_BG3, GF_PLANE_TOGGLE_ON);
    GfGfx_EngineBTogglePlanes(GX_PLANEMASK_BG0 | GX_PLANEMASK_BG3, GF_PLANE_TOGGLE_ON);
    GfGfx_BothDispOn();
    BeginNormalPaletteFade(FADE_BOTH_SCREENS, FADE_TYPE_BRIGHTNESS_IN, FADE_TYPE_BRIGHTNESS_IN, RGB_BLACK, WT_FADE_FRAMES, 1, HEAP_ID_WONDER_TRADE);
}

static void WonderTrade_StopWaitingIcon(WonderTradeApp *app)
{
    if (app->waitingIcon == NULL) return;
    /* It restores the frame at the next VBlank, so redraw after that. */
    sub_0200F450(app->waitingIcon);
    app->waitingIcon = NULL;
    app->redraw = TRUE;
}

/* Called with both screens faded to black; leaves them black for the next
 * application, as retail applications do. */
static void WonderTrade_FreeGraphics(WonderTradeApp *app)
{
    int i;
    if (!app->graphicsReady) return;
    Main_SetVBlankIntrCB(NULL, NULL);
    HBlankInterruptDisable();
    GfGfx_DisableEngineAPlanes();
    GfGfx_DisableEngineBPlanes();
    GX_SetVisiblePlane(0);
    GXS_SetVisiblePlane(0);
    RemoveWindow(&app->title);
    RemoveWindow(&app->message);
    RemoveWindow(&app->details);
    RemoveWindow(&app->body);
    RemoveWindow(&app->card);
    RemoveWindow(&app->preview);
    RemoveWindow(&app->subTitle);
    for (i = 0; i < WT_MENU_MAX_ACTIONS; i++) RemoveWindow(&app->buttons[i]);
    FreeBgTilemapBuffer(app->bgConfig, GF_BG_LYR_MAIN_0);
    FreeBgTilemapBuffer(app->bgConfig, GF_BG_LYR_MAIN_1);
    FreeBgTilemapBuffer(app->bgConfig, GF_BG_LYR_MAIN_3);
    FreeBgTilemapBuffer(app->bgConfig, GF_BG_LYR_SUB_0);
    FreeBgTilemapBuffer(app->bgConfig, GF_BG_LYR_SUB_3);
    FontID_Release(FONT_UNK_4);
    DisableTouchPad();
    app->graphicsReady = FALSE;
}

static BOOL WonderTrade_FadeOut(WonderTradeApp *app)
{
    if (!app->graphicsReady) return FALSE;
    if (app->waitingIcon != NULL) {
        sub_0200F450(app->waitingIcon);
        app->waitingIcon = NULL;
    }
    BeginNormalPaletteFade(FADE_BOTH_SCREENS, FADE_TYPE_BRIGHTNESS_OUT, FADE_TYPE_BRIGHTNESS_OUT, RGB_BLACK, WT_FADE_FRAMES, 1, HEAP_ID_WONDER_TRADE);
    return TRUE;
}

/* Leave through a fade to black; the field fades back in from black. */
static BOOL WonderTrade_Leave(WonderTradeApp *app)
{
    if (!app->leaving) {
        app->leaving = TRUE;
        if (!WonderTrade_FadeOut(app)) return TRUE;
    }
    return IsPaletteFadeFinished();
}

static void WonderTrade_Print(WonderTradeApp *app, Window *window, enum Font font, int message, int x, int y, u32 color)
{
    String *text = NewString_ReadMsgData(app->messages, message);
    if (x < 0) x = (GetWindowWidth(window) * 8 - FontID_String_GetWidth(font, text, 0)) / 2;
    AddTextPrinterParameterizedWithColor(window, font, text, x, y, TEXT_SPEED_NOTRANSFER, color, NULL);
    String_Delete(text);
}

static void PrintChars(Window *window, const u16 *chars, enum Font font, int x, int y, u32 color)
{
    String *text = String_New(POKEMON_NAME_LENGTH + PLAYER_NAME_LENGTH + 2, HEAP_ID_WONDER_TRADE);
    CopyU16ArrayToString(text, chars);
    AddTextPrinterParameterizedWithColor(window, font, text, x, y, TEXT_SPEED_NOTRANSFER, color, NULL);
    String_Delete(text);
}

static u16 HexGlyph(unsigned value)
{
    return value < 10 ? CHAR_0 + value : CHAR_a + value - 10;
}

static void DrawCode(Window *window, const unsigned char *code, int length)
{
    u16 chars[WT_WIRE_FRIEND_CODE_SIZE + 1];
    for (int i = 0; i < WT_WIRE_FRIEND_CODE_SIZE; ++i)
        chars[i] = i >= length ? CHAR_UNDERSCORE : HexGlyph(code[i] <= '9' ? code[i] - '0' : code[i] - 'a' + 10);
    chars[WT_WIRE_FRIEND_CODE_SIZE] = EOS;
    PrintChars(window, chars, FONT_MESSAGE, 4, 16, WT_COLOR_TEXT);
}

/* Right-aligned, like the game's own stat columns. */
static void WonderTrade_PrintNumber(Window *window, int value, int x, int y, u32 color)
{
    String *number = String_New(12, HEAP_ID_WONDER_TRADE);
    String16_FormatInteger(number, value, 10, PRINTING_MODE_LEFT_ALIGN, TRUE);
    AddTextPrinterParameterizedWithColor(window, FONT_SYSTEM, number,
        x - FontID_String_GetWidth(FONT_SYSTEM, number, 0), y, TEXT_SPEED_NOTRANSFER, color, NULL);
    String_Delete(number);
}

/* The first 80x80 frame of the front picture, copied into a BG window. */
static void WonderTrade_Preview(WonderTradeApp *app, const PokepicTemplate *sprite, BOOL spindaSpots)
{
    if (!app->previewLoaded || memcmp(sprite, &app->previewTemplate, sizeof(*sprite)) != 0) {
        NNSG2dCharacterData *data;
        void *resource = GfGfxLoader_GetCharData((NarcId)sprite->narcID, sprite->charDataID, FALSE, &data, HEAP_ID_WONDER_TRADE);
        u8 *source = data->pRawData;
        u8 *tiles = app->preview.pixelBuffer;
        int x, y;
        UnscanPokepic(source, (NarcId)sprite->narcID);
        if (spindaSpots) RawChardata_PlaceSpindaSpots(source, sprite->personality, FALSE);
        for (y = 0; y < 80; y++) {
            for (x = 0; x < 10; x++) {
                memcpy(tiles + ((y / 8) * 10 + x) * 32 + (y % 8) * 4, source + y * data->W * 4 + x * 4, 4);
            }
        }
        Heap_Free(resource);
        GfGfxLoader_GXLoadPal((NarcId)sprite->narcID, sprite->palDataID, GF_PAL_LOCATION_MAIN_BG,
            (enum GFPalSlotOffset)(WT_PAL_PREVIEW * 0x20), 0x20, HEAP_ID_WONDER_TRADE);
        app->previewTemplate = *sprite;
        app->previewLoaded = TRUE;
    }
    PutWindowTilemap(&app->preview);
    ScheduleWindowCopyToVram(&app->preview);
}

static void WonderTrade_DrawPokemon(WonderTradeApp *app)
{
    PokepicTemplate sprite;
    String *species;
    memset(&sprite, 0, sizeof(sprite));
    FillWindowPixelBuffer(&app->card, 15);
    DrawFrameAndWindow1(&app->card, TRUE, WT_FRAME_TILE, WT_PAL_FRAME);
    ScheduleWindowCopyToVram(&app->card);
    FillWindowPixelBuffer(&app->details, 0);
    if (app->state == WT_APP_CONFIRM) {
        Pokemon *mon = Party_GetMonByIndex(app->partySnapshot, app->selectedSlot);
        u16 nickname[POKEMON_NAME_LENGTH + 1];
        BOOL egg = GetMonData(mon, MON_DATA_IS_EGG, NULL);
        u16 id = GetMonData(mon, MON_DATA_SPECIES, NULL);
        GetPokemonSpriteCharAndPlttNarcIds(&sprite, mon, MON_PIC_FACING_FRONT);
        WonderTrade_Preview(app, &sprite, !egg && id == SPECIES_SPINDA);
        species = GetSpeciesName(id, HEAP_ID_WONDER_TRADE);
        AddTextPrinterParameterizedWithColor(&app->details, FONT_SYSTEM, species, 0, 16, TEXT_SPEED_NOTRANSFER, WT_COLOR_PANEL, NULL);
        String_Delete(species);
        GetMonData(mon, MON_DATA_NICKNAME, nickname);
        PrintChars(&app->details, nickname, FONT_SYSTEM, 0, 32, WT_COLOR_PANEL);
        if (!egg) {
            WonderTrade_Print(app, &app->details, FONT_SYSTEM, WonderTrade_Text_Level, 0, 64, WT_COLOR_PANEL);
            WonderTrade_PrintNumber(&app->details, GetMonData(mon, MON_DATA_LEVEL, NULL), 48, 64, WT_COLOR_PANEL);
        }
    } else if (app->state == WT_APP_FRIEND) {
        BoxPokemon box;
        u16 trainer[PLAYER_NAME_LENGTH + 1];
        if (WtPokemon_Encode(app->room.pokemon, (unsigned char *)&box) == 0) {
            u16 id = GetBoxMonData(&box, MON_DATA_SPECIES, NULL);
            GetMonSpriteCharAndPlttNarcIdsEx(&sprite, id, GetBoxMonGender(&box), MON_PIC_FACING_FRONT,
                BoxMonIsShiny(&box), GetBoxMonData(&box, MON_DATA_FORM, NULL), GetBoxMonData(&box, MON_DATA_PERSONALITY, NULL));
            WonderTrade_Preview(app, &sprite, id == SPECIES_SPINDA);
            species = GetSpeciesName(id, HEAP_ID_WONDER_TRADE);
            AddTextPrinterParameterizedWithColor(&app->details, FONT_SYSTEM, species, 0, 16, TEXT_SPEED_NOTRANSFER, WT_COLOR_PANEL, NULL);
            String_Delete(species);
        }
        for (int i = 0; i < PLAYER_NAME_LENGTH; ++i) {
            unsigned glyph = app->room.trainer[2 * i] | (app->room.trainer[2 * i + 1] << 8);
            if (!glyph) {
                trainer[i] = EOS;
                break;
            }
            trainer[i] = glyph <= CHAR_UNDERSCORE2 || (glyph >= 0x0401 && glyph <= 0x0d65) ? glyph : CHAR_QMARK;
        }
        trainer[PLAYER_NAME_LENGTH] = EOS;
        PrintChars(&app->details, trainer, FONT_SYSTEM, 0, 40, WT_COLOR_PANEL);
        WonderTrade_Print(app, &app->details, FONT_SYSTEM, WonderTrade_Text_Level, 0, 64, WT_COLOR_PANEL);
        WonderTrade_PrintNumber(&app->details, app->room.level, 48, 64, WT_COLOR_PANEL);
    } else {
        const WtReceivedPokemon *received = &app->network.received;
        GetMonSpriteCharAndPlttNarcIdsEx(&sprite, received->species, received->gender, MON_PIC_FACING_FRONT,
            received->shiny, received->form, received->personality);
        WonderTrade_Preview(app, &sprite, received->species == SPECIES_SPINDA);
        WonderTrade_Print(app, &app->details, FONT_SYSTEM, WonderTrade_Text_Received, 0, 0, WT_COLOR_PANEL);
        species = GetSpeciesName(received->species, HEAP_ID_WONDER_TRADE);
        AddTextPrinterParameterizedWithColor(&app->details, FONT_SYSTEM, species, 0, 16, TEXT_SPEED_NOTRANSFER, WT_COLOR_PANEL, NULL);
        String_Delete(species);
        if (received->hasNickname) PrintChars(&app->details, received->nickname, FONT_SYSTEM, 0, 32, WT_COLOR_PANEL);
        WonderTrade_Print(app, &app->details, FONT_SYSTEM, WonderTrade_Text_OriginalTrainer, 0, 64, WT_COLOR_PANEL);
        PrintChars(&app->details, received->originalTrainer, FONT_SYSTEM, 40, 64, WT_COLOR_PANEL);
    }
    PutWindowTilemap(&app->details);
    ScheduleWindowCopyToVram(&app->details);
}

static void WonderTrade_DrawButton(WonderTradeApp *app, int i, int label, BOOL selected)
{
    /* sbox_gra: top edge 0-2, sides 3-5, bottom edge 9-11; +12 is highlighted. */
    int tile = WT_SBOX_TILE + (selected ? 12 : 0);
    int x = WT_MENU_LEFT / 8, y = (WT_HGSS_MENU_TOP + i * WT_MENU_SPACING) / 8;
    int w = WT_MENU_WIDTH / 8 - 2, h = WT_MENU_HEIGHT / 8 - 2;
    FillBgTilemapRect(app->bgConfig, GF_BG_LYR_SUB_0, tile, x, y, 1, 1, WT_PAL_SBOX);
    FillBgTilemapRect(app->bgConfig, GF_BG_LYR_SUB_0, tile + 1, x + 1, y, w, 1, WT_PAL_SBOX);
    FillBgTilemapRect(app->bgConfig, GF_BG_LYR_SUB_0, tile + 2, x + w + 1, y, 1, 1, WT_PAL_SBOX);
    FillBgTilemapRect(app->bgConfig, GF_BG_LYR_SUB_0, tile + 3, x, y + 1, 1, h, WT_PAL_SBOX);
    FillBgTilemapRect(app->bgConfig, GF_BG_LYR_SUB_0, tile + 5, x + w + 1, y + 1, 1, h, WT_PAL_SBOX);
    FillBgTilemapRect(app->bgConfig, GF_BG_LYR_SUB_0, tile + 9, x, y + h + 1, 1, 1, WT_PAL_SBOX);
    FillBgTilemapRect(app->bgConfig, GF_BG_LYR_SUB_0, tile + 10, x + 1, y + h + 1, w, 1, WT_PAL_SBOX);
    FillBgTilemapRect(app->bgConfig, GF_BG_LYR_SUB_0, tile + 11, x + w + 1, y + h + 1, 1, 1, WT_PAL_SBOX);
    FillWindowPixelBuffer(&app->buttons[i], selected ? 6 : 3);
    u32 color = selected ? MAKE_TEXT_COLOR(4, 5, 6) : MAKE_TEXT_COLOR(1, 2, 3);
    WonderTrade_Print(app, &app->buttons[i], FONT_UNK_4, label, -1, 0, color);
    PutWindowTilemap(&app->buttons[i]);
    ScheduleWindowCopyToVram(&app->buttons[i]);
}

static u16 KeyGlyph(char ch)
{
    if (ch >= '0' && ch <= '9') return CHAR_0 + ch - '0';
    if (ch >= 'a' && ch <= 'z') return CHAR_a + ch - 'a';
    if (ch >= 'A' && ch <= 'Z') return CHAR_A + ch - 'A';
    switch (ch) {
    case '-': return CHAR_HYPHEN;
    case '_': return CHAR_UNDERSCORE;
    case '.': return CHAR_PERIOD;
    case '@': return CHAR_AT;
    default: return CHAR_SPACE;
    }
}

/* The keyboard replaces the menu, so its labels can reuse the menu's character tiles. */
static void DrawKeyboard(WonderTradeApp *app, const CpKeyboard *previous)
{
    int tile = WT_BUTTON_TILE;
    for (int i = 0; i < CP_KEY_COUNT; ++i) {
        CpKey key;
        Window window = {0};
        BOOL enabled = CpKeyboard_Enabled(&app->keyboard, i);
        BOOL selected = enabled && i == app->keyboard.cursor;
        int palette = enabled ? WT_PAL_SBOX : WT_DISABLED_KEY_PALETTE;
        int fill = selected ? 6 : 3;
        int edge = selected ? 4 : 1;
        u32 color = MAKE_TEXT_COLOR(edge, selected ? 5 : 2, fill);
        CpKeyboard_Key(&app->keyboard, i, &key);
        int keyTile = tile;
        tile += key.w * key.h;
        if (previous && previous->layer == app->keyboard.layer
            && (previous->cursor == i) == (app->keyboard.cursor == i)
            && CpKeyboard_Enabled(previous, i) == enabled) continue;
        AddWindowParameterized(app->bgConfig, &window, GF_BG_LYR_SUB_0, key.x, key.y, key.w, key.h, palette, keyTile);
        FillWindowPixelBuffer(&window, 0);
        FillWindowPixelRect(&window, edge, 1, 1, key.w * 8 - 2, key.h * 8 - 2);
        FillWindowPixelRect(&window, fill, 3, 3, key.w * 8 - 6, key.h * 8 - 6);
        if (key.kind == CP_KEY_CHARACTER) {
            u16 chars[] = {KeyGlyph(key.character), EOS};
            PrintChars(&window, chars, FONT_UNK_4, key.w * 4 - 4, 4, color);
        } else if (key.kind == CP_KEY_SHIFT || key.kind == CP_KEY_SYMBOLS) {
            u16 chars[] = {CHAR_HASH, CHAR_PLUS, CHAR_EQUALS, EOS};
            if (key.kind == CP_KEY_SHIFT) {
                int first = app->keyboard.layer == CP_KEYS_UPPER ? CHAR_a : CHAR_A;
                for (int j = 0; j < 3; ++j) chars[j] = first + j;
            }
            PrintChars(&window, chars, FONT_UNK_4, key.w * 4 - 10, 4, color);
        } else {
            int label;
            switch (key.kind) {
            case CP_KEY_SPACE: label = WonderTrade_Text_KeySpace; break;
            case CP_KEY_DELETE: label = WonderTrade_Text_KeyDelete; break;
            case CP_KEY_SHOW: label = WonderTrade_Text_KeyHide; break;
            case CP_KEY_JOIN: label = WonderTrade_Text_ConfirmAction; break;
            default: label = WonderTrade_Text_Back; break;
            }
            WonderTrade_Print(app, &window, FONT_UNK_4, label, -1, 4, color);
        }
        ScheduleWindowCopyToVram(&window);
        RemoveWindow(&window);
    }
}

static void WonderTrade_DrawButtons(WonderTradeApp *app)
{
    int labels[WT_MENU_MAX_ACTIONS] = {0};
    int i, count = WonderTrade_Actions(app, labels);
    if (app->cursor >= count) app->cursor = 0;
    FillBgTilemapRect(app->bgConfig, GF_BG_LYR_SUB_0, 0, 0, WT_HGSS_MENU_TOP / 8, 32, 24 - WT_HGSS_MENU_TOP / 8, 0);
    for (i = 0; i < count; i++) {
        /* A pressed button blinks, as in the game's own touch menus. */
        BOOL lit = i == app->cursor && (app->pressTimer == 0 || (app->pressTimer / 2) % 2 == 0);
        WonderTrade_DrawButton(app, i, labels[i], lit);
    }
    ScheduleBgTilemapBufferTransfer(app->bgConfig, GF_BG_LYR_SUB_0);
}

static BOOL WonderTrade_Waiting(const WonderTradeApp *app)
{
    return app->state == WT_APP_BOOT || app->state == WT_APP_CONNECTING || app->state == WT_APP_PINGING
        || app->state == WT_APP_RESTART || app->state == WT_APP_CLOSING;
}

static void WonderTrade_Draw(WonderTradeApp *app)
{
    BOOL preview, fullText;
    if (!app->graphicsReady) return;
    if (app->waitingIcon != NULL) {
        WonderTrade_StopWaitingIcon(app);
        return;
    }
    app->redraw = FALSE;
    preview = (app->state == WT_APP_CONFIRM && app->selectedSlot >= 0
        && app->selectedSlot < Party_GetCount(app->partySnapshot))
        || (app->state == WT_APP_FRIEND && app->canReceivePreview)
        || (app->state == WT_APP_MESSAGE && app->statusMessage == WonderTrade_Text_Completed && app->network.hasReceived);
    fullText = app->state == WT_APP_ERROR || app->state == WT_APP_RECOVERY
        || app->statusMessage == WonderTrade_Text_Explanation || app->statusMessage == WonderTrade_Text_Diagnostics
        || app->statusMessage == WonderTrade_Text_Ineligible || app->statusMessage == WonderTrade_Text_CheckFriendCode;
    FillBgTilemapRect(app->bgConfig, GF_BG_LYR_MAIN_0, 0, 0, 0, 32, 32, 0);
    FillBgTilemapRect(app->bgConfig, GF_BG_LYR_MAIN_1, 0, 0, 0, 32, 32, 0);
    FillBgTilemapRect(app->bgConfig, GF_BG_LYR_SUB_0, 0, 0, 0, 32, 32, 0);

    FillWindowPixelBuffer(&app->title, 0);
    WonderTrade_Print(app, &app->title, FONT_SYSTEM, WonderTrade_Text_Title, 0, 0, WT_COLOR_TITLE);
    PutWindowTilemap(&app->title);
    ScheduleWindowCopyToVram(&app->title);
    if (preview) WonderTrade_DrawPokemon(app);
    if (fullText) {
        FillWindowPixelBuffer(&app->body, 15);
        DrawFrameAndWindow1(&app->body, TRUE, WT_FRAME_TILE, WT_PAL_FRAME);
        WonderTrade_Print(app, &app->body, FONT_SYSTEM, app->statusMessage, 4, 0, WT_COLOR_TEXT);
        if (app->state == WT_APP_ERROR) {
            /* For support only: small and quiet, under the explanation. */
            WonderTrade_Print(app, &app->body, FONT_SYSTEM, WonderTrade_Text_ErrorCode, 4, 112, WT_COLOR_CODE);
            WonderTrade_PrintNumber(&app->body, app->network.error, 26 * 8 - 8, 112, WT_COLOR_CODE);
        } else if (app->statusMessage == WonderTrade_Text_Diagnostics) {
            static const int names[] = { WonderTrade_Text_ConnectMs, WonderTrade_Text_TlsBytes, WonderTrade_Text_StackBytes, WonderTrade_Text_FrameMs };
            const u32 values[] = { app->network.handshakeMs, app->network.tlsPeakBytes, app->network.stackBytes, app->network.maxFrameMs };
            int i;
            for (i = 0; i < 4; i++) {
                WonderTrade_Print(app, &app->body, FONT_SYSTEM, names[i], 4, 32 + i * 20, WT_COLOR_TEXT);
                WonderTrade_PrintNumber(&app->body, values[i], 26 * 8 - 8, 32 + i * 20, WT_COLOR_TEXT);
            }
        }
        ScheduleWindowCopyToVram(&app->body);
    } else {
        /* The player's own message box, where conversations show it. */
        FillWindowPixelBuffer(&app->message, 15);
        DrawFrameAndWindow2(&app->message, TRUE, WT_MESSAGE_FRAME_TILE, WT_PAL_MESSAGE_FRAME);
        WonderTrade_Print(app, &app->message, FONT_MESSAGE, app->statusMessage, 0, 0, WT_COLOR_TEXT);
        if (app->state == WT_APP_CODE)
            DrawCode(&app->message, (const unsigned char *)app->keyboard.text, app->keyboard.length);
        else if (app->state == WT_APP_FRIEND && app->room.code[0] && !app->room.level)
            DrawCode(&app->message, app->room.code, WT_WIRE_FRIEND_CODE_SIZE);
        ScheduleWindowCopyToVram(&app->message);
        if (WonderTrade_Waiting(app)) app->waitingIcon = WaitingIcon_New(&app->message, WT_MESSAGE_FRAME_TILE);
    }

    if (app->state == WT_APP_CODE) {
        DrawKeyboard(app, NULL);
    } else {
        FillWindowPixelBuffer(&app->subTitle, 0);
        WonderTrade_Print(app, &app->subTitle, FONT_SYSTEM, WonderTrade_Text_Title, 0, 0, WT_COLOR_TITLE);
        PutWindowTilemap(&app->subTitle);
        ScheduleWindowCopyToVram(&app->subTitle);
        WonderTrade_DrawButtons(app);
    }
    ScheduleBgTilemapBufferTransfer(app->bgConfig, GF_BG_LYR_MAIN_0);
    ScheduleBgTilemapBufferTransfer(app->bgConfig, GF_BG_LYR_MAIN_1);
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
    app->pressTimer = 0;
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
        PlayerProfile *player = Save_PlayerData_GetProfile(WonderTrade_Save(app));
        const u16 *name = PlayerProfile_GetNamePtr(player);
        u16 trainerID = PlayerProfile_GetTrainerID_VisibleHalf(player);
        for (int i = 0; i < PLAYER_NAME_LENGTH && name[i] != EOS; ++i) {
            command.trainer[2 * i] = (u8)name[i];
            command.trainer[2 * i + 1] = (u8)(name[i] >> 8);
        }
        command.trainer[14] = (u8)trainerID;
        command.trainer[15] = (u8)(trainerID >> 8);
    } else if (action == WT_FRIEND_OFFER) {
        command.slot = app->selectedSlot;
        command.level = GetMonData(Party_GetMonByIndex(app->partySnapshot, app->selectedSlot), MON_DATA_LEVEL, NULL);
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

/* The game's own party menu picks the Pokémon, as for an in-game trade. */
static void WonderTrade_StartPicker(WonderTradeApp *app)
{
    /* A selection-only snapshot also isolates the party menu's bookkeeping. */
    Party_Copy(WonderTrade_Party(app), app->partySnapshot);
    memset(app->partyMenu, 0, sizeof(*app->partyMenu));
    app->partyMenu->party = app->partySnapshot;
    app->partyMenu->bag = Save_Bag_Get(WonderTrade_Save(app));
    app->partyMenu->mailbox = Save_Mailbox_Get(WonderTrade_Save(app));
    app->partyMenu->options = Save_PlayerData_GetOptionsAddr(WonderTrade_Save(app));
    app->partyMenu->context = PARTY_MENU_CONTEXT_SELECT_MON_NO_PROMPT;
    app->partyMenu->fieldSystem = app->fieldSystem;
    app->partyMenu->menuInputStatePtr = &app->fieldSystem->menuInputState;
    app->selectedSlot = -1;
    app->state = WT_APP_PICKER_FADE;
    WonderTrade_FadeOut(app);
}

static void WonderTrade_FinishPicker(WonderTradeApp *app)
{
    int slot = app->partyMenu->partySlot;
    app->state = WT_APP_MENU;
    app->statusMessage = WonderTrade_Text_Choose;
    app->cursor = 0;
    WonderTrade_InitGraphics(app);
    if (slot < 0 || slot >= Party_GetCount(app->partySnapshot)) {
        if (app->friendPicking) ShowRoom(app);
        return;
    }
    if (!WtGameSave_Eligible(WonderTrade_Save(app), slot)) {
        WonderTrade_Show(app, WT_APP_MESSAGE, WonderTrade_Text_Ineligible);
    } else if (!WtGameSave_Unique(WonderTrade_Save(app), slot, HEAP_ID_WONDER_TRADE)) {
        WonderTrade_Show(app, WT_APP_MESSAGE, WonderTrade_Text_Duplicate);
    } else {
        app->selectedSlot = slot;
        WonderTrade_Show(app, WT_APP_CONFIRM, app->friendPicking ? WonderTrade_Text_FriendPreview : WonderTrade_Text_Confirm);
    }
}

/* Play the trade animation before a received Pokémon's card. FALSE leaves the
 * card to show alone: the images are missing or the animation has no memory. */
static BOOL WonderTrade_StartSequence(WonderTradeApp *app)
{
    WtReceivedPokemon *received = &app->network.received;
    BoxPokemon *sent = (BoxPokemon *)received->sent, *image = (BoxPokemon *)received->image;
    BOOL room;
    if (!app->fieldSystem || !app->network.hasReceived || !app->graphicsReady
        || GetBoxMonData(sent, MON_DATA_SPECIES, NULL) == 0
        || GetBoxMonData(image, MON_DATA_SPECIES, NULL) == 0) return FALSE;
    /* Release builds compile out the heap asserts, so a failed probe changes nothing. */
    if (!Heap_Create(HEAP_ID_3, HEAP_ID_56, WT_TRADE_SEQUENCE_HEAP)) return FALSE;
    room = Heap_Create(HEAP_ID_3, HEAP_ID_57, WT_TRADE_SEQUENCE_HEAP);
    if (room) Heap_Destroy(HEAP_ID_57);
    Heap_Destroy(HEAP_ID_56);
    if (!room) return FALSE;
    /* The original trainer is the partner the animation names. */
    app->partner = PlayerProfile_New(HEAP_ID_WONDER_TRADE);
    Save_Profile_PlayerName_Set(app->partner, received->originalTrainer);
    PlayerProfile_SetTrainerGender(app->partner, received->originalTrainerGender);
    app->tradeAnimation.my_boxmon = sent;
    app->tradeAnimation.trade_boxmon = image;
    app->tradeAnimation.trade_profile = app->partner;
    app->tradeAnimation.time_of_day = WT_TRADE_SEQUENCE_WIFI;
    app->tradeAnimation.is_ingame = WT_TRADE_SEQUENCE_EXCHANGE;
    app->tradeAnimation.options = Save_PlayerData_GetOptionsAddr(WonderTrade_Save(app));
    app->state = WT_APP_TRADE_FADE;
    WonderTrade_FadeOut(app);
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
    Sound_SetSceneAndPlayBGM(10, SEQ_GS_BLD_GTC, 1);
}

static WonderTradeApp *WonderTrade_Create(OverlayManager *man, FieldSystem *fieldSystem, int state, int message, BOOL visible)
{
    WonderTradeApp *app;
    Heap_Create(HEAP_ID_3, HEAP_ID_WONDER_TRADE, WT_HEAP_SIZE);
    app = OverlayManager_CreateAndGetData(man, sizeof(WonderTradeApp), HEAP_ID_WONDER_TRADE);
    memset(app, 0, sizeof(*app));
    app->fieldSystem = fieldSystem;
    app->game.save = SaveData_Get(); app->game.heapID = HEAP_ID_WONDER_TRADE;
    /* The main loop adds play time to the save every second (sub_020183B0);
     * pause it, as Platinum does, so the save stays still while Wonder Trade
     * hashes, verifies and saves it. */
    sub_02018380();
    app->selectedSlot = -1;
    app->messages = NewMsgDataFromNarc(MSGDATA_LOAD_DIRECT, NARC_msgdata_msg, msg_0829, HEAP_ID_WONDER_TRADE);
    app->bgConfig = BgConfig_Alloc(HEAP_ID_WONDER_TRADE);
    app->partySnapshot = Heap_Alloc(HEAP_ID_WONDER_TRADE, SaveArray_Party_sizeof());
    Party_InitWithMaxSize(app->partySnapshot, PARTY_SIZE);
    app->partyMenu = Heap_Alloc(HEAP_ID_WONDER_TRADE, sizeof(*app->partyMenu));
    app->state = state;
    app->statusMessage = message;
    if (visible) WonderTrade_InitGraphics(app);
    return app;
}

BOOL WonderTradeApp_Init(OverlayManager *man, int *state)
{
    FieldSystem *fieldSystem = OverlayManager_GetArgs(man);
    SaveData *save = SaveData_Get();
    WonderTradeApp *app;
    (void)state;
    /* The Global Terminal's theme. Scene 10 keeps the field sound effects, and
     * the field map restores its own music on return. */
    if (fieldSystem != NULL) Sound_SetSceneAndPlayBGM(10, SEQ_GS_BLD_GTC, 1);
    /* A deposit first writes both copies of an existing save; refuse a game
     * that was never saved before connecting, rather than fail later. */
    if (fieldSystem != NULL && !WtGameSave_Written(save)) {
        WonderTrade_Create(man, fieldSystem, WT_APP_SAVE_FIRST, WonderTrade_Text_SaveFirst, TRUE);
        return TRUE;
    }
    app = WonderTrade_Create(man, fieldSystem, WT_APP_CONNECTING, WonderTrade_Text_Connecting, TRUE);
    WonderTradeNetwork_Start(&app->network, &app->game);
    WonderTrade_Draw(app);
    return TRUE;
}

static void WonderTrade_BootWorker(void *arg)
{
    WonderTradeBootWorker *worker = arg;
    WtJournalIO io = { &worker->flash, WtFlash_ReadBank, WtFlash_WriteBank, WtFlash_Hash };
    worker->game.save = SaveData_Get(); worker->game.heapID = HEAP_ID_WONDER_TRADE;
    /* An unrecorded save layout never reaches the journal or a retail write. */
    worker->result = WtGameSave_LayoutKnown(worker->game.save) ? WtBoot_Check(&worker->game, io) : -1;
}

BOOL WonderTradeApp_BootInit(OverlayManager *man, int *state)
{
    WonderTradeApp *app;
    WonderTradeBootWorker *worker;
    void *stackTop;
    (void)state;
    WtRecovery_Begin();
    /* A normal boot shows nothing: a screen opens only for recovery or a long check. */
    app = WonderTrade_Create(man, NULL, WT_APP_BOOT, WonderTrade_Text_CheckingSave, FALSE);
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
    if (worker == NULL) return WonderTrade_Leave(app);
    if (!OS_IsThreadTerminated(&worker->thread)) {
        /* Usually this finishes unseen; only a slow check opens the screen early. */
        if (!app->graphicsReady && ++app->bootFrames == WT_BOOT_SILENT_FRAMES) WonderTrade_InitGraphics(app);
        else if (app->redraw) WonderTrade_Draw(app);
        return FALSE;
    }
    OS_JoinThread(&worker->thread);
    stack = (const unsigned char *)(worker->thread.stackTop + sizeof(u32));
    size = worker->thread.stackBottom - worker->thread.stackTop - 2 * sizeof(u32);
    for (unused = 0; unused < size && stack[unused] == 0xa5; unused++) { (void)0; }
    if (unused < 256 || OS_GetStackStatus(&worker->thread) != OS_STACK_NO_ERROR || worker->result != 0) WtRecovery_Block();
    mbedtls_platform_zeroize(worker, sizeof(*worker));
    Heap_Free(worker); app->boot = NULL;
    if (WtRecovery_CanWrite()) return WonderTrade_Leave(app);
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
    } else if (app->state == WT_APP_SAVE_FIRST) {
        WonderTrade_Leave(app);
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
    case WT_APP_SAVE_FIRST:
        WonderTrade_Back(app);
        break;
    case WT_APP_ERROR:
        if (choice == 0) {
            WonderTradeNetwork_Close(&app->network);
            WonderTrade_Show(app, WT_APP_RESTART, WonderTrade_Text_Disconnecting);
        } else {
            WonderTrade_Close(app);
        }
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
                (gSystem.heldKeys & PAD_BUTTON_SELECT) ? WonderTrade_Text_Diagnostics : WonderTrade_Text_Explanation);
            else WonderTrade_Show(app, WT_APP_CANCEL_CONFIRM, WonderTrade_Text_ConfirmCancel);
        } else if (choice == 2 && app->network.tradePhase == WT_JOURNAL_IDLE && app->fieldSystem) {
            RoomCommand(app, WT_FRIEND_RECOVER);
        } else if (choice == 2) {
            app->allowCustom = app->network.customPreference == WT_CUSTOM_ON;
            WonderTrade_Show(app, WT_APP_CUSTOM, WonderTrade_Text_CustomExplanation);
        } else {
            WonderTrade_Close(app);
        }
        break;
    }
}

static void KeyboardInput(WonderTradeApp *app)
{
    CpKeyboard *keyboard = &app->keyboard;
    CpKeyboard previous = *keyboard;
    u32 keys = gSystem.newKeys;
    int index = -1;
    if (!gSystem.touchHeld) app->touchBlocked = FALSE;
    else if (!app->touchBlocked && gSystem.touchNew)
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
        FillWindowPixelRect(&app->message, 15, 4, 16, 100, 16);
        DrawCode(&app->message, (const unsigned char *)keyboard->text, keyboard->length);
        ScheduleWindowCopyToVram(&app->message);
    }
    DrawKeyboard(app, &previous);
}

static void WonderTrade_HandleInput(WonderTradeApp *app)
{
    int labels[WT_MENU_MAX_ACTIONS];
    int count = WonderTrade_Actions(app, labels);
    int touched;
    u32 keys = gSystem.newKeys;
    if (app->pressTimer > 0) {
        /* Let the pressed button blink, then act on it. */
        if (--app->pressTimer > 0) {
            WonderTrade_DrawButtons(app);
            return;
        }
        if (app->fieldSystem) MenuInputStateMgr_SetState(&app->fieldSystem->menuInputState,
            app->touchInput ? MENU_INPUT_STATE_TOUCH : MENU_INPUT_STATE_BUTTONS);
        WonderTrade_Activate(app, app->cursor);
        return;
    }
    if (app->state == WT_APP_CODE) {
        KeyboardInput(app);
        return;
    }
    touched = WtMenu_Touch(&app->touchBlocked, gSystem.touchNew, gSystem.touchHeld,
        gSystem.touchX, gSystem.touchY + WT_MENU_TOP - WT_HGSS_MENU_TOP, count);
    if (app->state != WT_APP_RECOVERY && (keys & (PAD_BUTTON_B | PAD_BUTTON_X))) {
        PlaySE(SEQ_SE_DP_SELECT);
        if (app->state == WT_APP_MESSAGE && (keys & PAD_BUTTON_X)) WonderTrade_Close(app);
        else WonderTrade_Back(app);
        return;
    }
    if (!count) return;
    if (touched >= 0 || (keys & PAD_BUTTON_A)) {
        PlaySE(SEQ_SE_DP_SELECT);
        if (touched >= 0) app->cursor = touched;
        app->touchInput = touched >= 0;
        app->pressTimer = WT_PRESS_FRAMES;
        WonderTrade_DrawButtons(app);
    } else if (keys & (PAD_KEY_UP | PAD_KEY_DOWN)) {
        app->cursor = (app->cursor + ((keys & PAD_KEY_UP) ? count - 1 : 1)) % count;
        PlaySE(SEQ_SE_DP_SELECT);
        WonderTrade_DrawButtons(app);
    }
}

BOOL WonderTradeApp_Main(OverlayManager *man, int *state)
{
    WonderTradeApp *app = OverlayManager_GetData(man);
    BOOL couldLeave;
    (void)state;
    if (app->state == WT_APP_BOOT) return WonderTrade_BootPoll(app);
    if (app->leaving) return WonderTrade_Leave(app);
    if (app->redraw) WonderTrade_Draw(app);
    if (app->state == WT_APP_SAVE_FIRST) {
        if (IsPaletteFadeFinished()) WonderTrade_HandleInput(app);
        return FALSE;
    }
    if (app->state == WT_APP_RECOVERY) {
        if (IsPaletteFadeFinished()) WonderTrade_HandleInput(app);
        return FALSE;
    }
    couldLeave = app->network.canLeave;
    WonderTradeNetwork_Update(&app->network);
    if (app->graphicsReady && couldLeave != app->network.canLeave) WonderTrade_Draw(app);

    if (app->state == WT_APP_PICKER_FADE) {
        if (IsPaletteFadeFinished()) {
            WonderTrade_FreeGraphics(app);
            app->picker = OverlayManager_New(&gOverlayTemplate_PartyMenu, app->partyMenu, HEAP_ID_WONDER_TRADE);
            app->state = WT_APP_PICKER;
        }
        return FALSE;
    }
    if (app->state == WT_APP_PICKER) {
        if (OverlayManager_Run(app->picker)) {
            OverlayManager_Delete(app->picker);
            app->picker = NULL;
            WonderTrade_FinishPicker(app);
        }
        return FALSE;
    }
    if (app->state == WT_APP_TRADE_FADE) {
        if (IsPaletteFadeFinished()) {
            WonderTrade_FreeGraphics(app);
            app->sequence = OverlayManager_New(&sWonderTradeSequenceTemplate, &app->tradeAnimation, HEAP_ID_WONDER_TRADE);
            app->state = WT_APP_TRADE;
        }
        return FALSE;
    }
    if (app->state == WT_APP_TRADE) {
        if (OverlayManager_Run(app->sequence)) {
            OverlayManager_Delete(app->sequence);
            app->sequence = NULL;
            WonderTrade_FinishSequence(app);
        }
        return FALSE;
    }
    if (app->state == WT_APP_CLOSING) {
        if (app->network.state == WT_NET_CLOSED) return WonderTrade_Leave(app);
        return FALSE;
    }
    if (!IsPaletteFadeFinished()) return FALSE;
    if (app->state == WT_APP_RESTART) {
        if (app->network.state == WT_NET_CLOSED) {
            WonderTradeNetwork_Start(&app->network, &app->game);
            WonderTrade_Show(app, WT_APP_CONNECTING, WonderTrade_Text_Connecting);
        }
        return FALSE;
    }
    if (app->state == WT_APP_CONNECTING || app->state == WT_APP_PINGING) {
        WonderTrade_HandleInput(app);
        if (app->state == WT_APP_CLOSING || app->pressTimer > 0) return FALSE;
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
            else if (app->network.refused) WonderTrade_Show(app, WT_APP_MESSAGE, WonderTrade_Text_CannotHold);
            else if (app->network.superseded && app->network.tradePhase == WT_JOURNAL_IDLE) WonderTrade_Show(app, WT_APP_MESSAGE, WonderTrade_Text_Superseded);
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

BOOL WonderTradeApp_Exit(OverlayManager *man, int *state)
{
    WonderTradeApp *app = OverlayManager_GetData(man);
    (void)state;
    mbedtls_platform_zeroize(&app->network.received, sizeof(app->network.received));
    if (app->fieldSystem) sub_0201838C(Save_PlayerData_GetIGTAddr(app->game.save));
    WonderTrade_FreeGraphics(app);
    Heap_Free(app->partyMenu);
    Heap_Free(app->partySnapshot);
    Heap_Free(app->bgConfig);
    DestroyMsgData(app->messages);
    OverlayManager_FreeData(man);
    Heap_Destroy(HEAP_ID_WONDER_TRADE);
    return TRUE;
}
