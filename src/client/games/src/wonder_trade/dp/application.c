#include "wonder_trade/dp/application.h"

#include <nitro.h>
#include <string.h>
#include <mbedtls/platform_util.h>

#include "global.h"

#include "constants/charcode.h"
#include "constants/rgb.h"
#include "constants/sndseq.h"

#include "msgdata/msg.naix"
#include "msgdata/msg/narc_0624.h"

#include "bag.h"
#include "bg_window.h"
#include "PAD_pad.h"
#include "field_system.h"
#include "filesystem.h"
#include "font.h"
#include "game_init.h"
#include "gf_gfx_loader.h"
#include "gf_gfx_planes.h"
#include "heap.h"
#include "mail.h"
#include "main.h"
#include "msgdata.h"
#include "options.h"
#include "party.h"
#include "play_timer.h"
#include "player_data.h"
#include "poke_overlay.h"
#include "pokemon.h"
#include "render_window.h"
#include "save.h"
#include "string16.h"
#include "string_util.h"
#include "text.h"
#include "unk_020040F4.h"
#include "unk_020051F4.h"
#include "wonder_trade/boot.h"
#include "wonder_trade/flash.h"
#include "wonder_trade/dp/game_save.h"
#include "wonder_trade/keyboard.h"
#include "wonder_trade/menu_input.h"
#include "wonder_trade/network.h"
#include "wonder_trade/recovery.h"

/* asm/unk_0200E1D0_s.s; pokediamond declares these only where they are used.
 * sub_0200E3A0 sets a screen's master brightness to white (0x7FFF) or black. */
extern void sub_0200E3A0(PMLCDTarget screen, int color);
extern void BeginNormalPaletteFade(u32 pattern, u32 typeTop, u32 typeBottom, u16 colour, u32 duration, u32 framesPer, enum HeapID heapID);
extern BOOL IsPaletteFadeFinished(void);
/* src/unk_02006D98.c: undo a Pokémon picture's encryption, and paint
 * Spinda's spots on its first frame, as the battle and summary screens do. */
extern void sub_02008A74(u8 *pixels);
extern void sub_02008904(u8 *pixels, u32 personality, u32 bothFrames);
/* asm/unk_0206F3FC.s: the party screen, as the field's "choose a Pokémon"
 * script command (sub_020379F8) opens it. */
extern const struct OverlayManagerTemplate UNK_020F96DC;
/* arm9/overlays/81/asm/overlay_81.s: the trade animation's init, main and exit,
 * as the field's NPC trade template (UNK_020F7630, asm/unk_020606B0.s) lists them.
 * Wonder Trade keeps its own template: retail ports find these functions by their
 * code, while a copy of the game's template has nothing unique to match. */
extern BOOL ov81_02237E40(struct OverlayManager *manager, u32 *status);
extern BOOL ov81_02238064(struct OverlayManager *manager, u32 *status);
extern BOOL ov81_02238004(struct OverlayManager *manager, u32 *status);
FS_EXTERN_OVERLAY(OVERLAY_81);
static const struct OverlayManagerTemplate sWonderTradeSequence = {
    ov81_02237E40, ov81_02238064, ov81_02238004, FS_OVERLAY_ID(OVERLAY_81)
};

enum WonderTradeAppState {
    WT_APP_BOOT,
    WT_APP_RECOVERY,
    WT_APP_SAVE_FIRST,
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

/* The GTS reserves the same for itself and its Wi-Fi heap (overlay 80). */
#define WT_HEAP_SIZE 0x70000
#define WT_BOOT_STACK_SIZE 0x8000
#define WT_FONT_SYSTEM 0
#define WT_FONT_MESSAGE 1
/* A pressed button blinks this long before it acts, as touch menus do. */
#define WT_PRESS_FRAMES 8
/* graphic/worldtrade.narc, the GTS's own art (overlay 80 loads the same
 * members): its palettes, the striped backdrop and the listing card. */
#define WT_GTS_PALETTE 7
#define WT_GTS_BACKDROP_TILES 14
#define WT_GTS_CARD_TILES 17
#define WT_GTS_CARD_MAP 25
#define WT_GTS_BACKDROP_MAP 29
#define WT_GTS_BUTTON_MAP 30
/* Background tiles and palettes, as in Platinum's Wonder Trade screen. */
/* Character tiles of the text windows. Tile 0 stays blank; each window's tiles
 * follow the previous one's (width x height), and the frames follow the preview. */
#define WT_BLANK_TILE_SIZE 0x20
#define WT_TITLE_TILE 1
#define WT_MESSAGE_WINDOW_TILE 61
#define WT_DETAILS_TILE 223
#define WT_BODY_TILE 413
#define WT_PREVIEW_TILE (WT_BODY_TILE + 28 * 16)
#define WT_FRAME_TILE (WT_PREVIEW_TILE + 10 * 10)
#define WT_MESSAGE_TILE 970
#define WT_SUB_TITLE_TILE 1
#define WT_DP_MENU_TOP (WT_MENU_TOP - 8)
/* Symbols from the Diamond/Pearl character map. */
enum { WT_GLYPH_QUESTION = 0x1AC, WT_GLYPH_UNDERSCORE = 0x1E9, WT_GLYPH_WIDE_UNDERSCORE = 0x1EA };
#define WT_ACTION_TILE 61
#define WT_ACTION_TILES ((WT_MENU_WIDTH / 8) * (WT_MENU_HEIGHT / 8))
/* The listing card keeps rows 1-12 of its GTS map, moved down to row 4. */
#define WT_SCREEN_TILES_W 32
#define WT_SCREEN_TILES_H 24
#define WT_CARD_SOURCE_ROW 1
#define WT_CARD_ROW 4
#define WT_CARD_ROWS 12
#define WT_PALETTE_SIZE 32
#define WT_GTS_PALETTE_COUNT 3
#define WT_PREVIEW_PALETTE 4
#define WT_TEXT_PALETTE 6
#define WT_FRAME_PALETTE 7
#define WT_MESSAGE_PALETTE 8
#define WT_BACKDROP_PALETTE 9
#define WT_SUB_TEXT_PALETTE 13
#define WT_BUTTON_PALETTE 1
#define WT_SELECTED_PALETTE 3
#define WT_DISABLED_PALETTE 4
#define WT_COLOR_LIGHT MAKE_TEXT_COLOR(15, 2, 0)
#define WT_COLOR_DARK MAKE_TEXT_COLOR(1, 2, 15)
#define WT_COLOR_FAINT MAKE_TEXT_COLOR(2, 15, 15)
#define WT_COLOR_BUTTON MAKE_TEXT_COLOR(1, 2, 0)
/* Both screens fade to or from black over six frames, as the field does
 * around every start-menu application (ov05_021D7CA4). */
#define WT_FADE_BOTH_SCREENS 0
#define WT_FADE_OUT 0
#define WT_FADE_IN 1
#define WT_FADE_STEPS 6
/* The party screen's arguments (sub_0203797C), 0x40 bytes: "choose a
 * Pokémon" is type 0, mode 3, and leaves the chosen slot at 0x22. */
#define WT_PARTY_MODE_SELECT 3

typedef struct WonderTradePartyMenu {
    struct Party *party;
    Bag *bag;
    struct Mail *mailbox;
    struct Options *options;
    void *unused[3];
    FieldSystem *fieldSystem;
    u8 mode;
    u8 type;
    u8 selectedMonSlot;
    u8 rest[0x1D];
} WonderTradePartyMenu;
typedef char WonderTradePartyMenuSize[sizeof(WonderTradePartyMenu) == 0x40 ? 1 : -1];

/* The trade animation's arguments, 0x18 bytes, as the union room trade
 * (sub_020381FC) fills them. It only reads them, and both Pokémon. */
typedef struct WonderTradeSequence {
    struct BoxPokemon *sent, *received;
    PlayerProfile *partner;
    int background;
    int type;
    struct Options *options;
} WonderTradeSequence;
typedef char WonderTradeSequenceSize[sizeof(WonderTradeSequence) == 0x18 ? 1 : -1];
/* The Wi-Fi background and the full exchange, as a Wi-Fi union room trade shows. */
#define WT_TRADE_SEQUENCE_WIFI 3
#define WT_TRADE_SEQUENCE_EXCHANGE 1
/* Overlay 81's init creates heaps 0x39 and 0x3A of this size from HEAP_ID_MAIN. */
#define WT_TRADE_SEQUENCE_HEAP 0x18000
typedef char WonderTradeSequenceHeaps[HEAP_ID_57 == 0x39 && HEAP_ID_58 == 0x3A && HEAP_ID_MAIN == 3 ? 1 : -1];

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
    struct Window title, message, details, body, subTitle, preview;
    struct Window actions[WT_MENU_MAX_ACTIONS];
    struct SomeDrawPokemonStruct previewTemplate;
    u16 buttonTilemap[32 * 24];
    BOOL previewLoaded;
    int touchBlocked;
    int pressTimer;
    BOOL redraw;
    WaitingIcon *waitingIcon;
    struct MsgData *messages;
    struct OverlayManager *picker;
    struct OverlayManager *sequence;
    WonderTradeSequence tradeAnimation;
    PlayerProfile *partner;
    struct Party partySnapshot;
    WonderTradePartyMenu partyMenu;
    int state;
    int statusMessage;
    int cursor;
    int selectedSlot;
    BOOL graphicsReady;
    BOOL fadeInPending;
    BOOL fading;
    BOOL leaving;
    WonderTradeBootWorker *boot;
    int bootFrames;
    WtGame game;
} WonderTradeApp;

static void WonderTrade_Draw(WonderTradeApp *app);

static const struct GraphicsBanks sBanks = {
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

static const struct GraphicsModes sModes = {
    .dispMode = GX_DISPMODE_GRAPHICS,
    .bgMode = GX_BGMODE_0,
    .subMode = GX_BGMODE_0,
    ._2d3dMode = GX_BG0_AS_2D,
};

static void WonderTrade_InitBg(BgConfig *bgConfig, u8 layer, u8 screenBase, u8 charBase, u8 priority)
{
    const struct BgTemplate template = {
        .x = 0, .y = 0, .bufferSize = 0x800, .baseTile = 0,
        .size = GF_BG_SCR_SIZE_256x256, .colorMode = GX_BG_COLORMODE_16,
        .screenBase = screenBase, .charBase = charBase,
        .bgExtPltt = GX_BG_EXTPLTT_01, .priority = priority, .areaOver = GX_BG_AREAOVER_XLU,
        .dummy = 0, .mosaic = FALSE,
    };
    InitBgFromTemplate(bgConfig, layer, &template, GF_BG_TYPE_TEXT);
    BgClearTilemapBufferAndCommit(bgConfig, layer);
}

/* The GTS menu tiles, with the trade screens' blue and cyan accents. */
static const u16 sBackdropPalette[16] = {
    0, RGB(31, 31, 31), RGB(9, 18, 27), RGB(13, 22, 31),
    RGB(14, 26, 29), RGB(19, 27, 30), 0, RGB(22, 30, 30),
    RGB(27, 31, 31), RGB(21, 26, 31), 0, 0, 0, 0, 0, 0
};
static const u16 sButtonPalette[16] = {
    0, RGB(25, 30, 31), 0, 0, RGB(5, 6, 9), RGB(18, 20, 22), 0, 0, 0,
    RGB(19, 27, 30), RGB(22, 30, 30), RGB(9, 18, 27), 0, 0, 0, 0
};
static const u16 sSelectedPalette[16] = {
    0, RGB(31, 31, 25), 0, 0, RGB(5, 6, 9), RGB(25, 23, 18), 0, 0, 0,
    RGB(31, 24, 12), RGB(31, 28, 18), RGB(30, 11, 5), 0, 0, 0, 0
};

static const u16 sDisabledPalette[16] = {
    0, RGB(25, 25, 25), 0, 0, RGB(9, 9, 10), RGB(21, 21, 21), 0, 0, 0,
    0, 0, RGB(16, 16, 16), 0, 0, 0, 0
};

static struct Party *WonderTrade_Party(WonderTradeApp *app)
{
    return SaveArray_Party_Get(app->game.save);
}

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
    case WT_APP_SAVE_FIRST:
        labels[0] = WonderTrade_Text_Exit;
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
    DoScheduledBgGpuUpdates(app->bgConfig);
    OS_SetIrqCheckFlag(OS_IE_VBLANK);
}

/* The icon task restores the message box frame on its next run and then
 * frees itself (sub_0200DBFC); the screen is redrawn after that. */
static void WonderTrade_StopWaitingIcon(WonderTradeApp *app)
{
    if (app->waitingIcon == NULL) return;
    sub_0200DBFC(app->waitingIcon);
    app->waitingIcon = NULL;
    app->redraw = TRUE;
}

static void WonderTrade_Fade(WonderTradeApp *app, u32 type)
{
    if (type == WT_FADE_OUT) WonderTrade_StopWaitingIcon(app);
    BeginNormalPaletteFade(WT_FADE_BOTH_SCREENS, type, type, RGB_BLACK, WT_FADE_STEPS, 1, app->game.heapID);
    app->fading = TRUE;
}

static void WonderTrade_ClearTilemap(WonderTradeApp *app, u8 layer)
{
    memset(GetBgTilemapBuffer(app->bgConfig, layer), 0, 32 * 32 * sizeof(u16));
}

/* Every screen change happens behind black: the field has already faded out
 * before launching the application, and the boot check starts in black too. */
static void WonderTrade_InitGraphics(WonderTradeApp *app)
{
    struct Options *options = Save_PlayerData_GetOptionsAddr(app->game.save);
    u16 *card;
    int i;
    sub_0200E3A0(PM_LCD_TOP, RGB_BLACK);
    sub_0200E3A0(PM_LCD_BOTTOM, RGB_BLACK);
    Main_SetVBlankIntrCB(NULL, NULL);
    Main_SetHBlankIntrCB(NULL, NULL);
    GfGfx_DisableEngineAPlanes();
    GfGfx_DisableEngineBPlanes();
    GX_SetVisiblePlane(0);
    GXS_SetVisiblePlane(0);
    gSystem.screensFlipped = FALSE;
    GfGfx_SwapDisplay();
    G2_BlendNone();
    G2S_BlendNone();
    GX_SetVisibleWnd(GX_WNDMASK_NONE);
    GXS_SetVisibleWnd(0);
    GfGfx_SetBanks(&sBanks);
    SetBothScreensModesAndDisable(&sModes);
    /* BG 0 holds the windows and BG 1 the GTS backdrop; BG 2 is the listing
     * card on the top screen and, sharing BG 1's tiles, the touch buttons on
     * the bottom one. */
    for (i = 0; i < 2; i++) {
        u8 base = i ? GF_BG_LYR_SUB_0 : GF_BG_LYR_MAIN_0;
        WonderTrade_InitBg(app->bgConfig, base, GX_BG_SCRBASE_0xf800, GX_BG_CHARBASE_0x00000, 0);
        WonderTrade_InitBg(app->bgConfig, (u8)(base + 1), GX_BG_SCRBASE_0xf000, GX_BG_CHARBASE_0x08000, 2);
        WonderTrade_InitBg(app->bgConfig, (u8)(base + 2), GX_BG_SCRBASE_0xe800, i ? GX_BG_CHARBASE_0x08000 : GX_BG_CHARBASE_0x0c000, 1);
        BG_ClearCharDataRange(base, WT_BLANK_TILE_SIZE, 0, app->game.heapID);
        GfGfxLoader_LoadCharData(NARC_GRAPHIC_WORLDTRADE, WT_GTS_BACKDROP_TILES, app->bgConfig, base + 1, 0, 0, TRUE, app->game.heapID);
        GfGfxLoader_LoadScrnData(NARC_GRAPHIC_WORLDTRADE, WT_GTS_BACKDROP_MAP, app->bgConfig, base + 1, 0, 0, TRUE, app->game.heapID);
    }

    BgTilemapRectChangePalette(app->bgConfig, GF_BG_LYR_MAIN_1, 0, 0, WT_SCREEN_TILES_W, WT_SCREEN_TILES_H, WT_BACKDROP_PALETTE);
    ScheduleBgTilemapBufferTransfer(app->bgConfig, GF_BG_LYR_MAIN_1);
    GfGfxLoader_LoadCharData(NARC_GRAPHIC_WORLDTRADE, WT_GTS_CARD_TILES, app->bgConfig, GF_BG_LYR_MAIN_2, 0, 0, TRUE, app->game.heapID);
    GfGfxLoader_LoadScrnData(NARC_GRAPHIC_WORLDTRADE, WT_GTS_CARD_MAP, app->bgConfig, GF_BG_LYR_MAIN_2, 0, 0, TRUE, app->game.heapID);
    /* Keep only the listing card, a tile clear of the header bar and above the message box. */
    card = GetBgTilemapBuffer(app->bgConfig, GF_BG_LYR_MAIN_2);
    memmove(card + WT_CARD_ROW * WT_SCREEN_TILES_W, card + WT_CARD_SOURCE_ROW * WT_SCREEN_TILES_W,
        WT_CARD_ROWS * WT_SCREEN_TILES_W * sizeof(*card));
    FillBgTilemapRect(app->bgConfig, GF_BG_LYR_MAIN_2, 0, 0, 0, WT_SCREEN_TILES_W, WT_CARD_ROW, 0);
    FillBgTilemapRect(app->bgConfig, GF_BG_LYR_MAIN_2, 0, 0, WT_CARD_ROW + WT_CARD_ROWS, WT_SCREEN_TILES_W,
        WT_SCREEN_TILES_H - WT_CARD_ROW - WT_CARD_ROWS, 0);
    ScheduleBgTilemapBufferTransfer(app->bgConfig, GF_BG_LYR_MAIN_2);
    GfGfxLoader_LoadScrnData(NARC_GRAPHIC_WORLDTRADE, WT_GTS_BUTTON_MAP, app->bgConfig, GF_BG_LYR_SUB_2, 0, 0, TRUE, app->game.heapID);
    memcpy(app->buttonTilemap, GetBgTilemapBuffer(app->bgConfig, GF_BG_LYR_SUB_2), sizeof(app->buttonTilemap));
    /* The retail tilemap draws three buttons. Reuse one outline in row four. */
    for (int row = 0; row < WT_MENU_HEIGHT / 8; row++) {
        int previous = 32 * ((WT_MENU_TOP + 2 * WT_MENU_SPACING) / 8 + row) + WT_MENU_LEFT / 8;
        memcpy(app->buttonTilemap + previous + 32 * (WT_MENU_SPACING / 8),
            app->buttonTilemap + previous, (WT_MENU_WIDTH / 8) * sizeof(u16));
    }

    memmove(app->buttonTilemap, app->buttonTilemap + WT_SCREEN_TILES_W, sizeof(app->buttonTilemap) - WT_SCREEN_TILES_W * sizeof(u16));
    memset(app->buttonTilemap + (WT_SCREEN_TILES_H - 1) * WT_SCREEN_TILES_W, 0, WT_SCREEN_TILES_W * sizeof(u16));

    GfGfxLoader_GXLoadPal(NARC_GRAPHIC_WORLDTRADE, WT_GTS_PALETTE, GF_PAL_LOCATION_MAIN_BG, GF_PAL_SLOT_0_OFFSET, WT_GTS_PALETTE_COUNT * WT_PALETTE_SIZE, app->game.heapID);
    BG_LoadPlttData(GF_PAL_LOCATION_MAIN_BG, (void *)sBackdropPalette, sizeof(sBackdropPalette), (enum GFPalSlotOffset)(WT_BACKDROP_PALETTE * WT_PALETTE_SIZE));
    BG_LoadPlttData(GF_PAL_LOCATION_SUB_BG, (void *)sBackdropPalette, sizeof(sBackdropPalette), GF_PAL_SLOT_0_OFFSET);
    BG_LoadPlttData(GF_PAL_LOCATION_SUB_BG, (void *)sButtonPalette, sizeof(sButtonPalette), (enum GFPalSlotOffset)(WT_BUTTON_PALETTE * WT_PALETTE_SIZE));
    BG_LoadPlttData(GF_PAL_LOCATION_SUB_BG, (void *)sSelectedPalette, sizeof(sSelectedPalette), (enum GFPalSlotOffset)(WT_SELECTED_PALETTE * WT_PALETTE_SIZE));
    BG_LoadPlttData(GF_PAL_LOCATION_SUB_BG, (void *)sDisabledPalette, sizeof(sDisabledPalette), (enum GFPalSlotOffset)(WT_DISABLED_PALETTE * WT_PALETTE_SIZE));
    LoadFontPal1(GF_PAL_LOCATION_MAIN_BG, (enum GFPalSlotOffset)(WT_TEXT_PALETTE * WT_PALETTE_SIZE), app->game.heapID);
    LoadFontPal1(GF_PAL_LOCATION_SUB_BG, (enum GFPalSlotOffset)(WT_SUB_TEXT_PALETTE * WT_PALETTE_SIZE), app->game.heapID);
    /* The game's own window and, in the player's chosen frame, message box. */
    LoadUserFrameGfx1(app->bgConfig, GF_BG_LYR_MAIN_0, WT_FRAME_TILE, WT_FRAME_PALETTE, 0, app->game.heapID);
    sub_0200CD68(app->bgConfig, GF_BG_LYR_MAIN_0, WT_MESSAGE_TILE, WT_MESSAGE_PALETTE, (u8)Options_GetFrame(options), app->game.heapID);

    AddWindowParameterized(app->bgConfig, &app->title, GF_BG_LYR_MAIN_0, 2, 1, 28, 2, WT_TEXT_PALETTE, WT_TITLE_TILE);
    /* The field's message box (text_02054590.c), 4 tiles high, narrowed to
     * line up with the listing card and raised clear of the bottom bar. */
    AddWindowParameterized(app->bgConfig, &app->message, GF_BG_LYR_MAIN_0, 3, 18, 25, 4, WT_TEXT_PALETTE, WT_MESSAGE_WINDOW_TILE);
    AddWindowParameterized(app->bgConfig, &app->details, GF_BG_LYR_MAIN_0, 2, 5, 18, 10, WT_TEXT_PALETTE, WT_DETAILS_TILE);
    AddWindowParameterized(app->bgConfig, &app->body, GF_BG_LYR_MAIN_0, 2, 5, 28, 16, WT_TEXT_PALETTE, WT_BODY_TILE);
    AddWindowParameterized(app->bgConfig, &app->subTitle, GF_BG_LYR_SUB_0, 2, 1, 28, 2, WT_SUB_TEXT_PALETTE, WT_SUB_TITLE_TILE);
    for (i = 0; i < WT_MENU_MAX_ACTIONS; i++) {
        AddWindowParameterized(app->bgConfig, &app->actions[i], GF_BG_LYR_SUB_0,
            WT_MENU_LEFT / 8, (u8)((WT_DP_MENU_TOP + i * WT_MENU_SPACING) / 8),
            WT_MENU_WIDTH / 8, WT_MENU_HEIGHT / 8, WT_SUB_TEXT_PALETTE, (u16)(WT_ACTION_TILE + i * WT_ACTION_TILES));
    }
    AddWindowParameterized(app->bgConfig, &app->preview, GF_BG_LYR_MAIN_0, 21, 5, 10, 10, WT_PREVIEW_PALETTE, WT_PREVIEW_TILE);
    app->previewLoaded = FALSE;
    app->graphicsReady = TRUE;
    app->touchBlocked = TRUE;
    app->pressTimer = 0;
    WonderTrade_Draw(app);
    Main_SetVBlankIntrCB(WonderTrade_VBlank, app);
    GfGfx_EngineATogglePlanes(GX_PLANEMASK_BG0 | GX_PLANEMASK_BG1, GX_PLANE_TOGGLE_ON);
    GfGfx_EngineBTogglePlanes(GX_PLANEMASK_BG0 | GX_PLANEMASK_BG1 | GX_PLANEMASK_BG2, GX_PLANE_TOGGLE_ON);
    GfGfx_BothDispOn();
    /* The fade in starts once the next VBlank has uploaded the tilemaps. */
    app->fadeInPending = TRUE;
}

static void WonderTrade_FreeGraphics(WonderTradeApp *app)
{
    int i;
    if (!app->graphicsReady) return;
    Main_SetVBlankIntrCB(NULL, NULL);
    Main_SetHBlankIntrCB(NULL, NULL);
    RemoveWindow(&app->preview);
    RemoveWindow(&app->title);
    RemoveWindow(&app->message);
    RemoveWindow(&app->details);
    RemoveWindow(&app->body);
    RemoveWindow(&app->subTitle);
    for (i = 0; i < WT_MENU_MAX_ACTIONS; i++) RemoveWindow(&app->actions[i]);
    for (i = 0; i < 3; i++) {
        FreeBgTilemapBuffer(app->bgConfig, (u8)(GF_BG_LYR_MAIN_0 + i));
        FreeBgTilemapBuffer(app->bgConfig, (u8)(GF_BG_LYR_SUB_0 + i));
    }
    GfGfx_DisableEngineAPlanes();
    GfGfx_DisableEngineBPlanes();
    app->graphicsReady = FALSE;
    app->redraw = FALSE;
}

static void WonderTrade_PrintString(struct Window *window, u8 font, struct String *text, int x, int y, u32 color)
{
    /* A negative x centres the text in the window. */
    if (x < 0) x = (int)sub_02002F40(font, text, 0, GetWindowWidth(window) * 8);
    AddTextPrinterParameterized2(window, font, text, (u32)x, (u32)y, TEXT_SPEED_NOTRANSFER, color, NULL);
}

static void WonderTrade_Print(WonderTradeApp *app, struct Window *window, u8 font, int message, int x, int y, u32 color)
{
    struct String *text = NewString_ReadMsgData(app->messages, message);
    WonderTrade_PrintString(window, font, text, x, y, color);
    String_Delete(text);
}

static void WonderTrade_PrintColoredChars(WonderTradeApp *app, struct Window *window, const u16 *chars, int x, int y, u32 color)
{
    struct String *text = String_New(POKEMON_NAME_LENGTH + PLAYER_NAME_LENGTH + 2, app->game.heapID);
    CopyU16ArrayToString(text, (u16 *)chars);
    WonderTrade_PrintString(window, WT_FONT_SYSTEM, text, x, y, color);
    String_Delete(text);
}

static void WonderTrade_PrintChars(WonderTradeApp *app, struct Window *window, const u16 *chars, int x, int y)
{
    WonderTrade_PrintColoredChars(app, window, chars, x, y, WT_COLOR_LIGHT);
}

static u16 HexGlyph(unsigned value)
{
    return value < 10 ? CHAR_0 + value : CHAR_a + value - 10;
}

static void DrawCode(WonderTradeApp *app, const unsigned char *code, int length)
{
    u16 chars[WT_WIRE_FRIEND_CODE_SIZE + 1];
    for (int i = 0; i < WT_WIRE_FRIEND_CODE_SIZE; ++i)
        chars[i] = i >= length ? WT_GLYPH_UNDERSCORE : HexGlyph(code[i] <= '9' ? code[i] - '0' : code[i] - 'a' + 10);
    chars[WT_WIRE_FRIEND_CODE_SIZE] = EOS;
    WonderTrade_PrintColoredChars(app, &app->message, chars, 4, 16, WT_COLOR_DARK);
}

/* Right-aligned, as the summary and Trainer Card screens set out figures. */
static void WonderTrade_PrintNumber(WonderTradeApp *app, struct Window *window, int value, int right, int y, u32 color)
{
    struct String *number = String_New(12, app->game.heapID);
    int x;
    String16_FormatInteger(number, value, 10, PRINTING_MODE_LEFT_ALIGN, TRUE);
    /* Right-align at `right`, never past the window's own edge. */
    if (right > GetWindowWidth(window) * 8 - 8) right = GetWindowWidth(window) * 8 - 8;
    x = right - (int)sub_02002E14(WT_FONT_SYSTEM, number, 0);
    WonderTrade_PrintString(window, WT_FONT_SYSTEM, number, x, y, color);
    String_Delete(number);
}

/* The Pokémon's front picture as a 10x10-tile window over the card's frame. */
static void WonderTrade_Preview(WonderTradeApp *app, struct SomeDrawPokemonStruct *sprite)
{
    if (!app->previewLoaded || memcmp(sprite, &app->previewTemplate, sizeof(*sprite)) != 0) {
        NNSG2dCharacterData *data;
        void *resource = GfGfxLoader_GetCharData((NarcId)sprite->unk0, sprite->unk2, FALSE, &data, app->game.heapID);
        u8 *source = data->pRawData;
        u8 *tiles = app->preview.pixelBuffer;
        int x, y;
        sub_02008A74(source);
        if (sprite->unk6) sub_02008904(source, sprite->unkC, FALSE);
        /* Copy the first 80x80 frame from the two-frame bitmap into BG tiles. */
        for (y = 0; y < 80; y++) {
            for (x = 0; x < 10; x++) {
                memcpy(tiles + ((y / 8) * 10 + x) * 32 + (y % 8) * 4,
                    source + y * data->W * 4 + x * 4, 4);
            }
        }
        Heap_Free(resource);
        GfGfxLoader_GXLoadPal((NarcId)sprite->unk0, sprite->unk4, GF_PAL_LOCATION_MAIN_BG,
            (enum GFPalSlotOffset)(WT_PREVIEW_PALETTE * WT_PALETTE_SIZE), WT_PALETTE_SIZE, app->game.heapID);
        app->previewTemplate = *sprite;
        app->previewLoaded = TRUE;
    }
    ScheduleWindowCopyToVram(&app->preview);
}

static void WonderTrade_DrawPokemon(WonderTradeApp *app)
{
    struct SomeDrawPokemonStruct sprite;
    struct String *species;
    memset(&sprite, 0, sizeof(sprite));
    FillWindowPixelBuffer(&app->details, 0);
    if (app->state == WT_APP_CONFIRM) {
        struct Pokemon *mon = Party_GetMonByIndex(&app->partySnapshot, app->selectedSlot);
        u16 nickname[POKEMON_NAME_LENGTH + 1];
        species = GetSpeciesName((u16)GetMonData(mon, MON_DATA_SPECIES, NULL), app->game.heapID);
        GetMonData(mon, MON_DATA_NICKNAME, nickname);
        sub_02068B68(&sprite, mon, 2);
        WonderTrade_Preview(app, &sprite);
        WonderTrade_PrintString(&app->details, WT_FONT_SYSTEM, species, 0, 16, WT_COLOR_LIGHT);
        WonderTrade_PrintChars(app, &app->details, nickname, 0, 32);
        WonderTrade_Print(app, &app->details, WT_FONT_SYSTEM, WonderTrade_Text_Level, 0, 64, WT_COLOR_LIGHT);
        WonderTrade_PrintNumber(app, &app->details, (int)GetMonData(mon, MON_DATA_LEVEL, NULL), 48, 64, WT_COLOR_LIGHT);
    } else if (app->state == WT_APP_FRIEND) {
        const WtFriendView *room = &app->room;
        struct BoxPokemon box;
        u16 trainer[PLAYER_NAME_LENGTH + 1];
        if (WtPokemon_Encode(room->pokemon, (unsigned char *)&box)) return;
        u16 id = (u16)GetBoxMonData(&box, MON_DATA_SPECIES, NULL);
        species = GetSpeciesName(id, app->game.heapID);
        sub_02068B70(&sprite, &box, 2);
        WonderTrade_Preview(app, &sprite);
        WonderTrade_PrintString(&app->details, WT_FONT_SYSTEM, species, 0, 16, WT_COLOR_LIGHT);
        for (int i = 0; i < PLAYER_NAME_LENGTH; ++i) {
            unsigned glyph = room->trainer[2 * i] | (room->trainer[2 * i + 1] << 8);
            if (!glyph) {
                trainer[i] = EOS;
                break;
            }
            trainer[i] = glyph <= WT_GLYPH_WIDE_UNDERSCORE || (glyph >= 0x0401 && glyph <= 0x0d65)
                ? glyph : WT_GLYPH_QUESTION;
        }
        trainer[PLAYER_NAME_LENGTH] = EOS;
        WonderTrade_PrintChars(app, &app->details, trainer, 0, 40);
        WonderTrade_Print(app, &app->details, WT_FONT_SYSTEM, WonderTrade_Text_Level, 0, 64, WT_COLOR_LIGHT);
        WonderTrade_PrintNumber(app, &app->details, room->level, 48, 64, WT_COLOR_LIGHT);
    } else {
        const WtReceivedPokemon *received = &app->network.received;
        species = GetSpeciesName(received->species, app->game.heapID);
        sub_02068C00(&sprite, received->species, received->gender, 2, received->shiny, received->form, received->personality);
        WonderTrade_Preview(app, &sprite);
        WonderTrade_Print(app, &app->details, WT_FONT_SYSTEM, WonderTrade_Text_Received, 0, 0, WT_COLOR_LIGHT);
        WonderTrade_PrintString(&app->details, WT_FONT_SYSTEM, species, 0, 16, WT_COLOR_LIGHT);
        if (received->hasNickname) WonderTrade_PrintChars(app, &app->details, received->nickname, 0, 32);
        WonderTrade_Print(app, &app->details, WT_FONT_SYSTEM, WonderTrade_Text_OriginalTrainer, 0, 64, WT_COLOR_LIGHT);
        WonderTrade_PrintChars(app, &app->details, received->originalTrainer, 40, 64);
    }
    String_Delete(species);
    ScheduleWindowCopyToVram(&app->details);
}

static u16 KeyGlyph(char letter)
{
    if (letter >= '0' && letter <= '9') return CHAR_0 + letter - '0';
    if (letter >= 'a' && letter <= 'z') return CHAR_a + letter - 'a';
    if (letter >= 'A' && letter <= 'Z') return CHAR_A + letter - 'A';
    switch (letter) {
    case '-': return CHAR_HYPHEN;
    case '.': return 0x1AE;
    case '@': return 0x1D0;
    case '#': return 0x1C0;
    case '+': return 0x1BD;
    case '=': return 0x1C1;
    case '_': return WT_GLYPH_UNDERSCORE;
    default: return CHAR_SPACE;
    }
}

static struct String *KeyLabel(WonderTradeApp *app, const CpKey *key)
{
    const char character[] = { key->character, 0 };
    const char *label = character;
    switch (key->kind) {
    case CP_KEY_CHARACTER: break;
    case CP_KEY_SHIFT: label = app->keyboard.layer == CP_KEYS_UPPER ? "abc" : "ABC"; break;
    case CP_KEY_SYMBOLS: label = "#+="; break;
    case CP_KEY_SPACE: return NewString_ReadMsgData(app->messages, WonderTrade_Text_KeySpace);
    case CP_KEY_DELETE: return NewString_ReadMsgData(app->messages, WonderTrade_Text_KeyDelete);
    case CP_KEY_SHOW: return NewString_ReadMsgData(app->messages, WonderTrade_Text_KeyHide);
    case CP_KEY_JOIN: return NewString_ReadMsgData(app->messages, WonderTrade_Text_ConfirmAction);
    default: return NewString_ReadMsgData(app->messages, WonderTrade_Text_Back);
    }
    u16 glyphs[4];
    unsigned i = 0;
    for (; label[i]; ++i) glyphs[i] = KeyGlyph(label[i]);
    glyphs[i] = EOS;
    struct String *text = String_New(4, app->game.heapID);
    CopyU16ArrayToString(text, glyphs);
    return text;
}

/* Keys reuse the action windows' character tiles while the menu is hidden. */
static void DrawKeyboard(WonderTradeApp *app, const CpKeyboard *previous)
{
    int tile = WT_ACTION_TILE;
    for (int i = 0; i < CP_KEY_COUNT; ++i) {
        CpKey key;
        CpKeyboard_Key(&app->keyboard, i, &key);
        int enabled = CpKeyboard_Enabled(&app->keyboard, i);
        int selected = i == app->keyboard.cursor;
        int keyTile = tile;
        tile += key.w * key.h;
        if (previous && previous->layer == app->keyboard.layer
            && (previous->cursor == i) == selected && CpKeyboard_Enabled(previous, i) == enabled) continue;

        int palette = !enabled ? WT_DISABLED_PALETTE : selected ? WT_SELECTED_PALETTE : WT_BUTTON_PALETTE;
        struct Window window = {0};
        AddWindowParameterized(app->bgConfig, &window, GF_BG_LYR_SUB_0, key.x, key.y, key.w, key.h, palette, keyTile);
        if (!window.pixelBuffer) continue;
        FillWindowPixelBuffer(&window, 0);
        FillWindowPixelRect(&window, 11, 1, 1, key.w * 8 - 2, key.h * 8 - 2);
        FillWindowPixelRect(&window, 1, 3, 3, key.w * 8 - 6, key.h * 8 - 6);
        struct String *label = KeyLabel(app, &key);
        int width = (int)sub_02002E14(WT_FONT_SYSTEM, label, 0);
        while (width > key.w * 8 - 6 && label->size) {
            label->data[--label->size] = EOS;
            width = (int)sub_02002E14(WT_FONT_SYSTEM, label, 0);
        }
        WonderTrade_PrintString(&window, WT_FONT_SYSTEM, label, (key.w * 8 - width) / 2, 4, MAKE_TEXT_COLOR(4, 5, 1));
        String_Delete(label);
        ScheduleWindowCopyToVram(&window);
        RemoveWindow(&window);
    }
}

static void UpdateKeyboard(WonderTradeApp *app, const CpKeyboard *previous)
{
    if (previous->length != app->keyboard.length) {
        FillWindowPixelRect(&app->message, 15, 0, 16, GetWindowWidth(&app->message) * 8, 16);
        DrawCode(app, (const unsigned char *)app->keyboard.text, (int)app->keyboard.length);
        ScheduleWindowCopyToVram(&app->message);
    }
    DrawKeyboard(app, previous);
}

/* The GTS's touch buttons; the chosen one is lit, and blinks when pressed. */
static void WonderTrade_DrawButtons(WonderTradeApp *app)
{
    int labels[WT_MENU_MAX_ACTIONS];
    int i, count = WonderTrade_Actions(app, labels);
    if (app->cursor >= count) app->cursor = 0;
    memcpy(GetBgTilemapBuffer(app->bgConfig, GF_BG_LYR_SUB_2), app->buttonTilemap, sizeof(app->buttonTilemap));
    for (i = 0; i < WT_MENU_MAX_ACTIONS; i++) {
        u8 y = (u8)((WT_DP_MENU_TOP + i * WT_MENU_SPACING) / 8);
        BOOL lit = i == app->cursor && (app->pressTimer == 0 || (app->pressTimer / 2) % 2 == 0);
        if (i >= count) {
            FillBgTilemapRect(app->bgConfig, GF_BG_LYR_SUB_2, 0, WT_MENU_LEFT / 8, y, WT_MENU_WIDTH / 8, WT_MENU_HEIGHT / 8, 0);
        } else {
            BgTilemapRectChangePalette(app->bgConfig, GF_BG_LYR_SUB_2, WT_MENU_LEFT / 8, y,
                WT_MENU_WIDTH / 8, WT_MENU_HEIGHT / 8, lit ? WT_SELECTED_PALETTE : WT_BUTTON_PALETTE);
        }
    }
    ScheduleBgTilemapBufferTransfer(app->bgConfig, GF_BG_LYR_SUB_2);
}

static BOOL WonderTrade_Waiting(const WonderTradeApp *app)
{
    return app->state == WT_APP_BOOT || app->state == WT_APP_CONNECTING || app->state == WT_APP_PINGING
        || app->state == WT_APP_RESTART || app->state == WT_APP_CLOSING;
}

static void WonderTrade_Draw(WonderTradeApp *app)
{
    int labels[WT_MENU_MAX_ACTIONS];
    int i, count;
    BOOL preview, fullText;
    if (!app->graphicsReady) return;
    if (app->waitingIcon != NULL) {
        /* Draw once the icon has put the message box frame back. */
        WonderTrade_StopWaitingIcon(app);
        return;
    }
    app->redraw = FALSE;
    count = WonderTrade_Actions(app, labels);
    preview = (app->state == WT_APP_CONFIRM && app->selectedSlot >= 0
        && app->selectedSlot < Party_GetCount(&app->partySnapshot))
        || (app->state == WT_APP_FRIEND && app->canReceivePreview)
        || (app->state == WT_APP_MESSAGE && app->statusMessage == WonderTrade_Text_Completed && app->network.hasReceived);
    fullText = app->state == WT_APP_ERROR || app->state == WT_APP_RECOVERY
        || app->statusMessage == WonderTrade_Text_Explanation || app->statusMessage == WonderTrade_Text_Diagnostics
        || app->statusMessage == WonderTrade_Text_Ineligible;
    WonderTrade_ClearTilemap(app, GF_BG_LYR_MAIN_0);
    WonderTrade_ClearTilemap(app, GF_BG_LYR_SUB_0);
    GfGfx_EngineATogglePlanes(GX_PLANEMASK_BG2, preview ? GX_PLANE_TOGGLE_ON : GX_PLANE_TOGGLE_OFF);
    FillWindowPixelBuffer(&app->title, 0);
    WonderTrade_Print(app, &app->title, WT_FONT_SYSTEM, WonderTrade_Text_Title, 0, 2, WT_COLOR_LIGHT);
    ScheduleWindowCopyToVram(&app->title);
    if (preview) WonderTrade_DrawPokemon(app);
    if (fullText) {
        FillWindowPixelBuffer(&app->body, 15);
        DrawFrameAndWindow1(&app->body, TRUE, WT_FRAME_TILE, WT_FRAME_PALETTE);
        WonderTrade_Print(app, &app->body, WT_FONT_SYSTEM, app->statusMessage, 4, 0, WT_COLOR_DARK);
        if (app->state == WT_APP_ERROR) {
            /* For support only: small and quiet, under the explanation. */
            WonderTrade_Print(app, &app->body, WT_FONT_SYSTEM, WonderTrade_Text_ErrorCode, 4, 112, WT_COLOR_FAINT);
            WonderTrade_PrintNumber(app, &app->body, app->network.error, 28 * 8 - 8, 112, WT_COLOR_FAINT);
        } else if (app->statusMessage == WonderTrade_Text_Diagnostics) {
            static const int names[] = { WonderTrade_Text_ConnectMs, WonderTrade_Text_TlsBytes, WonderTrade_Text_StackBytes, WonderTrade_Text_FrameMs };
            const u32 values[] = { app->network.handshakeMs, app->network.tlsPeakBytes, app->network.stackBytes, app->network.maxFrameMs };
            for (i = 0; i < 4; i++) {
                WonderTrade_Print(app, &app->body, WT_FONT_SYSTEM, names[i], 4, 32 + i * 20, WT_COLOR_DARK);
                WonderTrade_PrintNumber(app, &app->body, (int)values[i], 28 * 8 - 8, 32 + i * 20, WT_COLOR_DARK);
            }
        }
        ScheduleWindowCopyToVram(&app->body);
    } else {
        /* The player's own message box and message font, where conversations show them. */
        FillWindowPixelBuffer(&app->message, 15);
        DrawFrameAndWindow2(&app->message, TRUE, WT_MESSAGE_TILE, WT_MESSAGE_PALETTE);
        WonderTrade_Print(app, &app->message, WT_FONT_MESSAGE, app->statusMessage, 0, 0, WT_COLOR_DARK);
        if (app->state == WT_APP_CODE)
            DrawCode(app, (const unsigned char *)app->keyboard.text, (int)app->keyboard.length);
        else if (app->state == WT_APP_FRIEND && app->room.code[0] && !app->room.level)
            DrawCode(app, app->room.code, WT_WIRE_FRIEND_CODE_SIZE);
        ScheduleWindowCopyToVram(&app->message);
        /* The game's spinning wait icon, as while it saves (scrcmd.c). */
        if (WonderTrade_Waiting(app)) app->waitingIcon = WaitingIcon_New(&app->message, WT_MESSAGE_TILE);
    }
    FillWindowPixelBuffer(&app->subTitle, 0);
    WonderTrade_Print(app, &app->subTitle, WT_FONT_SYSTEM, WonderTrade_Text_Title, 0, 2, WT_COLOR_LIGHT);
    ScheduleWindowCopyToVram(&app->subTitle);
    if (app->state == WT_APP_CODE) {
        WonderTrade_ClearTilemap(app, GF_BG_LYR_SUB_2);
        ScheduleBgTilemapBufferTransfer(app->bgConfig, GF_BG_LYR_SUB_2);
        DrawKeyboard(app, NULL);
    } else {
        for (i = 0; i < count; i++) {
            FillWindowPixelBuffer(&app->actions[i], 0);
            WonderTrade_Print(app, &app->actions[i], WT_FONT_SYSTEM, labels[i], -1, 8, WT_COLOR_BUTTON);
            ScheduleWindowCopyToVram(&app->actions[i]);
        }
        WonderTrade_DrawButtons(app);
    }
    ScheduleBgTilemapBufferTransfer(app->bgConfig, GF_BG_LYR_MAIN_0);
    ScheduleBgTilemapBufferTransfer(app->bgConfig, GF_BG_LYR_SUB_0);
}

/* Like every retail application, fade both screens to black before ending,
 * so the next one (the field, or the title screen at boot) loads unseen. */
static BOOL WonderTrade_Leave(WonderTradeApp *app)
{
    if (!app->graphicsReady) return TRUE;
    app->leaving = TRUE;
    WonderTrade_Fade(app, WT_FADE_OUT);
    return FALSE;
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
        PlayerProfile *player = Save_PlayerData_GetProfile(app->game.save);
        for (int i = 0; i < PLAYER_NAME_LENGTH && player->playerName[i] != EOS; ++i) {
            command.trainer[2 * i] = (u8)player->playerName[i];
            command.trainer[2 * i + 1] = (u8)(player->playerName[i] >> 8);
        }
        command.trainer[14] = (u8)player->playerId;
        command.trainer[15] = (u8)(player->playerId >> 8);
    } else if (action == WT_FRIEND_OFFER) {
        command.slot = app->selectedSlot;
        command.level = GetMonData(Party_GetMonByIndex(&app->partySnapshot, app->selectedSlot), MON_DATA_LEVEL, NULL);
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

/* The game's own party screen picks the Pokémon, faded in and out like any
 * other; it runs on a copy, so nothing it does reaches the save. */
static void WonderTrade_StartPicker(WonderTradeApp *app)
{
    SaveData *save = app->game.save;
    CopyParty(WonderTrade_Party(app), &app->partySnapshot);
    memset(&app->partyMenu, 0, sizeof(app->partyMenu));
    app->partyMenu.party = &app->partySnapshot;
    app->partyMenu.bag = Save_Bag_Get(save);
    app->partyMenu.mailbox = Save_Mailbox_Get(save);
    app->partyMenu.options = Save_PlayerData_GetOptionsAddr(save);
    app->partyMenu.fieldSystem = app->fieldSystem;
    app->partyMenu.mode = WT_PARTY_MODE_SELECT;
    app->selectedSlot = -1;
    app->state = WT_APP_PICKER_FADE;
    WonderTrade_Fade(app, WT_FADE_OUT);
}

static void WonderTrade_FinishPicker(WonderTradeApp *app)
{
    int slot = app->partyMenu.selectedMonSlot;
    app->state = WT_APP_MENU;
    app->statusMessage = WonderTrade_Text_Choose;
    app->cursor = 0;
    WonderTrade_InitGraphics(app);

    if (slot < 0 || slot >= Party_GetCount(&app->partySnapshot)) {
        if (app->friendPicking) ShowRoom(app);
        return;
    }
    if (!WtGameSave_Eligible(app->game.save, (unsigned)slot)) {
        WonderTrade_Show(app, WT_APP_MESSAGE, WonderTrade_Text_Ineligible);
    } else if (!WtGameSave_Unique(app->game.save, (unsigned)slot, app->game.heapID)) {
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
    struct BoxPokemon *sent = (struct BoxPokemon *)received->sent, *image = (struct BoxPokemon *)received->image;
    BOOL room;
    if (!app->fieldSystem || !app->network.hasReceived
        || GetBoxMonData(sent, MON_DATA_SPECIES, NULL) == 0
        || GetBoxMonData(image, MON_DATA_SPECIES, NULL) == 0) return FALSE;
    /* A failed probe changes nothing: the heap asserts reset only during the
     * game's own link play, which Wonder Trade never starts. */
    if (!Heap_Create(HEAP_ID_MAIN, HEAP_ID_57, WT_TRADE_SEQUENCE_HEAP)) return FALSE;
    room = Heap_Create(HEAP_ID_MAIN, HEAP_ID_58, WT_TRADE_SEQUENCE_HEAP);
    if (room) Heap_Destroy(HEAP_ID_58);
    Heap_Destroy(HEAP_ID_57);
    if (!room) return FALSE;
    /* The original trainer is the partner the animation names. */
    app->partner = PlayerProfile_New(HEAP_ID_WONDER_TRADE);
    CopyU16StringArray(PlayerProfile_GetNamePtr(app->partner), received->originalTrainer);
    PlayerProfile_SetTrainerGender(app->partner, received->originalTrainerGender);
    app->tradeAnimation.sent = sent;
    app->tradeAnimation.received = image;
    app->tradeAnimation.partner = app->partner;
    app->tradeAnimation.background = WT_TRADE_SEQUENCE_WIFI;
    app->tradeAnimation.type = WT_TRADE_SEQUENCE_EXCHANGE;
    app->tradeAnimation.options = Save_PlayerData_GetOptionsAddr(app->game.save);
    app->state = WT_APP_TRADE_FADE;
    WonderTrade_Fade(app, WT_FADE_OUT);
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
    sub_0200433C(10, SEQ_BLD_BLD_GTC, 1);
}

static WonderTradeApp *WonderTrade_Create(struct OverlayManager *man, FieldSystem *fieldSystem, int state, int message, BOOL visible)
{
    WonderTradeApp *app;
    Heap_Create(HEAP_ID_MAIN, HEAP_ID_WONDER_TRADE, WT_HEAP_SIZE);
    app = OverlayManager_CreateAndGetData(man, sizeof(WonderTradeApp), HEAP_ID_WONDER_TRADE);
    memset(app, 0, sizeof(*app));
    app->fieldSystem = fieldSystem;
    app->game.save = sub_020225F8(); app->game.heapID = HEAP_ID_WONDER_TRADE;
    /* The main loop adds play time to the save every second (PlayTimerUpdate);
     * pause it, as Platinum does, so the save stays still while Wonder Trade
     * hashes, verifies and saves it. */
    PlayTimerInit();
    app->selectedSlot = -1;
    app->messages = NewMsgDataFromNarc(MSGDATA_LOAD_DIRECT, NARC_MSGDATA_MSG, NARC_msg_narc_0624_bin, HEAP_ID_WONDER_TRADE);
    app->bgConfig = BgConfig_Alloc(HEAP_ID_WONDER_TRADE);
    app->state = state;
    app->statusMessage = message;
    if (visible) WonderTrade_InitGraphics(app);
    return app;
}

static BOOL WonderTrade_Init(struct OverlayManager *man, u32 *state)
{
    /* sub_020373D4 passes the launcher's argument, here the field system. */
    FieldSystem *fieldSystem = (FieldSystem *)OverlayManager_GetField18(man);
    /* Nothing can be traded or recovered until the adventure is on flash. */
    BOOL saved = WtGameSave_Written(sub_020225F8());
    WonderTradeApp *app = WonderTrade_Create(man, fieldSystem, saved ? WT_APP_CONNECTING : WT_APP_SAVE_FIRST,
        saved ? WonderTrade_Text_Connecting : WonderTrade_Text_SaveFirst, TRUE);
    (void)state;
    /* The GTS theme. Scene 10 (Platinum's GTS scene is missing here) keeps the
     * field sound effects, and the field map restores its own music on return. */
    if (fieldSystem != NULL) sub_0200433C(10, SEQ_BLD_BLD_GTC, 1);
    if (saved) WonderTradeNetwork_Start(&app->network, &app->game);
    WonderTrade_Draw(app);
    return TRUE;
}

static void WonderTrade_BootWorker(void *arg)
{
    WonderTradeBootWorker *worker = arg;
    WtJournalIO io = { &worker->flash, WtFlash_ReadBank, WtFlash_WriteBank, WtFlash_Hash };
    worker->game.save = sub_020225F8(); worker->game.heapID = HEAP_ID_WONDER_TRADE;
    /* An unrecorded save layout never reaches the journal or a retail write. */
    worker->result = WtGameSave_LayoutKnown(worker->game.save) ? WtBoot_Check(&worker->game, io) : -1;
}

static BOOL WonderTrade_BootInit(struct OverlayManager *man, u32 *state)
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
    if (app->state == WT_APP_SAVE_FIRST) {
        WonderTrade_Leave(app);
    } else if (app->state == WT_APP_CODE || (app->state == WT_APP_CONFIRM && app->friendPicking)) {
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
            app->keyboard.hex = 1;
            app->keyboard.shown = 1;
            WonderTrade_Show(app, WT_APP_CODE, WonderTrade_Text_JoinCode);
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

static void WonderTrade_HandleInput(WonderTradeApp *app)
{
    int labels[WT_MENU_MAX_ACTIONS];
    int count = WonderTrade_Actions(app, labels);
    int touched;
    if (app->pressTimer > 0) {
        /* Let the pressed button blink, then act on it. */
        if (--app->pressTimer > 0) WonderTrade_DrawButtons(app);
        else WonderTrade_Activate(app, app->cursor);
        return;
    }
    if (app->state == WT_APP_CODE) {
        CpKeyboard *keyboard = &app->keyboard;
        CpKeyboard previous = *keyboard;
        int key = -1;
        if (!gSystem.touchHeld) app->touchBlocked = FALSE;
        else if (!app->touchBlocked && gSystem.touchNew)
            key = CpKeyboard_Touch(keyboard, gSystem.touchX, gSystem.touchY);
        if (key < 0 && (gSystem.newKeys & PAD_BUTTON_B))
            key = keyboard->length ? CP_KEY_INDEX_DELETE : CP_KEY_INDEX_BACK;
        if (key < 0 && (gSystem.newKeys & PAD_BUTTON_X)) key = CP_KEY_INDEX_BACK;
        if (key < 0 && (gSystem.newKeys & PAD_BUTTON_A)) key = keyboard->cursor;
        if (key >= 0 && CpKeyboard_Enabled(keyboard, key)) {
            enum CpKeyKind action = CpKeyboard_Press(keyboard, key);
            PlaySE(SEQ_SE_DP_SELECT);
            if (action == CP_KEY_BACK) ShowRoom(app);
            else if (action == CP_KEY_JOIN) RoomCommand(app, WT_FRIEND_JOIN);
            else {
                keyboard->cursor = CpKeyboard_Move(keyboard, key, 0, 0);
                UpdateKeyboard(app, &previous);
            }
        } else if (gSystem.newKeys & (PAD_KEY_UP | PAD_KEY_DOWN | PAD_KEY_LEFT | PAD_KEY_RIGHT)) {
            int dx = (gSystem.newKeys & PAD_KEY_LEFT) ? -1 : (gSystem.newKeys & PAD_KEY_RIGHT) ? 1 : 0;
            int dy = (gSystem.newKeys & PAD_KEY_UP) ? -1 : (gSystem.newKeys & PAD_KEY_DOWN) ? 1 : 0;
            keyboard->cursor = CpKeyboard_Move(keyboard, keyboard->cursor, dx, dy);
            PlaySE(SEQ_SE_DP_SELECT);
            UpdateKeyboard(app, &previous);
        }
        return;
    }
    touched = WtMenu_Touch(&app->touchBlocked, gSystem.touchNew, gSystem.touchHeld,
        gSystem.touchX, gSystem.touchY + WT_MENU_TOP - WT_DP_MENU_TOP, count);
    if (app->state != WT_APP_RECOVERY && (gSystem.newKeys & (PAD_BUTTON_B | PAD_BUTTON_X))) {
        PlaySE(SEQ_SE_DP_SELECT);
        if (app->state == WT_APP_MESSAGE && (gSystem.newKeys & PAD_BUTTON_X)) WonderTrade_Close(app);
        else WonderTrade_Back(app);
        return;
    }
    if (!count) return;
    if (touched >= 0 || (gSystem.newKeys & PAD_BUTTON_A)) {
        PlaySE(SEQ_SE_DP_SELECT);
        if (touched >= 0) app->cursor = touched;
        app->pressTimer = WT_PRESS_FRAMES;
        WonderTrade_DrawButtons(app);
    } else if (gSystem.newKeys & (PAD_KEY_UP | PAD_KEY_DOWN)) {
        app->cursor = (app->cursor + ((gSystem.newKeys & PAD_KEY_UP) ? count - 1 : 1)) % count;
        PlaySE(SEQ_SE_DP_SELECT);
        WonderTrade_DrawButtons(app);
    }
}

static BOOL WonderTrade_Main(struct OverlayManager *man, u32 *state)
{
    WonderTradeApp *app = OverlayManager_GetData(man);
    BOOL couldLeave;
    (void)state;
    if (app->fadeInPending) {
        app->fadeInPending = FALSE;
        WonderTrade_Fade(app, WT_FADE_IN);
        return FALSE;
    }
    if (app->fading) {
        if (!IsPaletteFadeFinished()) return FALSE;
        app->fading = FALSE;
        if (app->leaving) return TRUE;
    }
    if (app->redraw && app->state != WT_APP_PICKER_FADE && app->state != WT_APP_TRADE_FADE) WonderTrade_Draw(app);
    if (app->state == WT_APP_BOOT) return WonderTrade_BootPoll(app);
    if (app->state == WT_APP_RECOVERY || app->state == WT_APP_SAVE_FIRST) {
        WonderTrade_HandleInput(app);
        return FALSE;
    }
    couldLeave = app->network.canLeave;
    WonderTradeNetwork_Update(&app->network);
    if (couldLeave != app->network.canLeave) WonderTrade_Draw(app);

    if (app->state == WT_APP_PICKER_FADE) {
        /* The fade out has finished; the party screen sets up its own. */
        WonderTrade_FreeGraphics(app);
        app->picker = OverlayManager_New(&UNK_020F96DC, (s32 *)&app->partyMenu, HEAP_ID_WONDER_TRADE);
        app->state = WT_APP_PICKER;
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
        /* The fade out has finished; the animation sets up its own screens. */
        WonderTrade_FreeGraphics(app);
        app->sequence = OverlayManager_New(&sWonderTradeSequence, (s32 *)&app->tradeAnimation, HEAP_ID_WONDER_TRADE);
        app->state = WT_APP_TRADE;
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
        return app->network.state == WT_NET_CLOSED && WonderTrade_Leave(app);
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

static BOOL WonderTrade_Exit(struct OverlayManager *man, u32 *state)
{
    WonderTradeApp *app = OverlayManager_GetData(man);
    mbedtls_platform_zeroize(&app->network.received, sizeof(app->network.received));
    if (app->fieldSystem) PlayTimerStart(Save_PlayerData_GetIGTAddr(app->game.save));
    (void)state;
    WonderTrade_FreeGraphics(app);
    Heap_Free(app->bgConfig);
    DestroyMsgData(app->messages);
    OverlayManager_FreeData(man);
    Heap_Destroy(HEAP_ID_WONDER_TRADE);
    return TRUE;
}

const struct OverlayManagerTemplate gWonderTradeAppTemplate = {
    WonderTrade_Init, WonderTrade_Main, WonderTrade_Exit, SDK_OVERLAY_INVALID_ID
};

const struct OverlayManagerTemplate gWonderTradeBootAppTemplate = {
    WonderTrade_BootInit, WonderTrade_Main, WonderTrade_Exit, SDK_OVERLAY_INVALID_ID
};
