#include "wonder_trade/trade_variant.h"
#include "wonder_trade/journal_layout.h"
#include "wonder_trade/game_adapter.h"

#include <nitro.h>

#include "global.h"

#include "PAD_pad.h"

#include "constants/sndseq.h"

#include "bg_window.h"
#include "field_system.h"
#include "game_init.h"
#include "heap.h"
#include "main.h"
#include "party.h"
#include "player_avatar.h"
#include "start_menu.h"
#include "task.h"
#include "unk_0202E29C.h"
#include "unk_020051F4.h"
#include "wonder_trade/dp/application.h"
#include "wonder_trade/dp/game_save.h"

/* asm/unk_02088858.s: load and unload overlay 4, which holds the Wi-Fi
 * Connection libraries, exactly as the GTS (overlay 80) does. SOC, SSL and
 * WCM are in the static binary. */
extern void sub_02088858(void);
extern void sub_02088868(void);
/* src/unk_0202E29C.c: the game's wireless driver control, which the GTS
 * (overlay 80) and overlay 83 start before any Wi-Fi call. sub_0202E49C holds
 * sleep bit 4 and starts the ARM7 wireless driver (WVR_StartUpAsync into VRAM
 * bank D); sub_0202E4C8 reports it started; sub_0202E4F0 terminates it and
 * releases the sleep bit; sub_0202E4DC reports it is still running. Without
 * it, WM_Enable answers WM_ERRCODE_WM_DISABLE. */
extern void sub_0202E49C(void);
extern BOOL sub_0202E4C8(void);
extern BOOL sub_0202E4DC(void);
extern void sub_0202E4F0(void);
/* overlays/05/asm/ov05_021D74E0.s: start the field's fade to black (0) or
 * back in (1), as every start-menu action does before leaving the field. */
extern void ov05_021D7CA4(int direction);
/* asm/unk_02035068.s: whether the player is somewhere with a map name, not
 * in the Mystery Zone (Platinum's FieldSystem_IsInValidLocation). */
extern BOOL sub_02035068(FieldSystem *fieldSystem);
/* The field's save (Field_SaveGame, overlay 05) stores the map objects with this first. */
extern void FieldSystem_SyncMapObjectsToSave(FieldSystem *fieldSystem);
/* asm/unk_0201F06C.s: set a sprite's affine scale and overwrite mode. */
extern void sub_02020074(void *sprite, const VecFx32 *scale, int mode);

/* The sleep-disable bit the game's own save code holds while writing flash
 * (src/save.c: sub_02016444(1) and sub_02016454(1)). */
#define SLEEP_SAVE_DATA 1

/* Start-menu states (sub_020352E4 in asm/unk_02035068.s): wait for the fade,
 * then run the exit task; and reopen the menu once the field is back. The
 * Options action (sub_02036684) uses the same two. */
#define START_MENU_STATE_FADE_THEN_EXIT 2
#define START_MENU_STATE_REOPEN 12
/* Hidden-entry bits (sub_02035270 and friends in asm/unk_02035068.s): bit 1
 * is Pokémon; Wonder Trade takes bit 9, as in Platinum. */
#define START_MENU_HIDE_POKEDEX (1 << 0)
#define START_MENU_HIDE_POKEMON (1 << 1)
#define START_MENU_HIDE_WONDER_TRADE (1 << 9)
/* The menu window (sub_0203549C): BG 3, palette 12, its tiles ending where
 * the retail window's do. Platinum's Wonder Trade menu has the same layout:
 * four tiles wider for the label, and rows 20 pixels apart, not 24, once
 * eight entries would not fit. */
#define START_MENU_BG 3
#define START_MENU_X 16
#define START_MENU_Y 1
#define START_MENU_WIDTH 15
#define START_MENU_PALETTE 12
#define START_MENU_TILES_END 0x32D
#define START_MENU_FULL_ROWS 7
#define START_MENU_ROW_SPACING 24
#define START_MENU_COMPACT_ROW_SPACING 20
#define AFFINE_OVERWRITE_MODE_DOUBLE 2

/* Family 1 (Diamond and Pearl), the game's version ID (10 Diamond, 11 Pearl),
 * English (2) and revision 5 (wiki Protocol, "Game variants"). Enrollment
 * takes the revision from the running cartridge (WtGame_EnrollVariant). */
#ifndef WT_VARIANT /* A retail port sets its own language. */
#if defined(PEARL)
#define WT_VARIANT WT_VARIANT_CODE(WT_TRADE_FAMILY_DP, WT_VERSION_PEARL, WT_LANGUAGE_ENGLISH, 5)
#else
#define WT_VARIANT WT_VARIANT_CODE(WT_TRADE_FAMILY_DP, WT_VERSION_DIAMOND, WT_LANGUAGE_ENGLISH, 5)
#endif
#endif

/* Diamond and Pearl never use the 64 KiB flash sectors at WT_GEN4_BANK_A and WT_GEN4_BANK_B
 * (src/client/core/save-layouts/save-layout-dp.json). SaveDetectFlash in src/save.c accepts a
 * 4 Mbit or 2 Mbit flash; only the 4 Mbit one has room for the journal. The
 * DMA channel (2) and power mode (1) are those the GTS starts Wi-Fi with
 * (ov80_02236870 calling ov04_021DDEE0). */
const WtGameConfig gWtGameConfig = {
    { WT_GEN4_BANK_A, WT_GEN4_BANK_B },
    2, 1,
    { CARD_BACKUP_TYPE_FLASH_4MBITS, CARD_BACKUP_TYPE_FLASH_4MBITS },
    WT_VARIANT,
    WT_SAVE_MAGIC,
};

/* The European English cartridge runs the same code as the US one, so the
 * revision comes from the running cartridge's header (offset 0x1E). */
uint32_t WtGame_EnrollVariant(void)
{
    return (gWtGameConfig.enrollVariant & ~0xFFu) | *(const u8 *)(HW_ROM_HEADER_BUF + 0x1E);
}

void *WtGame_Alloc(WtGame *game, size_t size)
{
    return Heap_Alloc(game->heapID, size);
}

void WtGame_Free(WtGame *game, void *pointer)
{
    (void)game;
    Heap_Free(pointer);
}

void WtGame_WirelessStart(void)
{
    sub_02088858();
    sub_0202E49C();
}

int WtGame_WirelessReady(void)
{
    return sub_0202E4C8();
}

void WtGame_WirelessShutdown(void)
{
    sub_0202E4F0();
}

int WtGame_WirelessActive(void)
{
    return sub_0202E4DC();
}

void WtGame_WirelessRelease(void)
{
    sub_02088868();
}

void WtGame_HoldAwake(int hold)
{
    /* The mask is shared with the main thread; update it atomically. */
    OSIntrMode interrupts = OS_DisableInterrupts();
    if (hold) sub_02016444(SLEEP_SAVE_DATA);
    else sub_02016454(SLEEP_SAVE_DATA);
    OS_RestoreInterrupts(interrupts);
}

void WtGame_SampleInput(WtEntropySample *sample)
{
    /* gSystem.unk2C counts main-loop frames (src/main.c). */
    sample->frame = gSystem.unk2C; sample->keys = gSystem.heldKeysRaw;
    sample->x = gSystem.touchX; sample->y = gSystem.touchY; sample->touching = gSystem.touchHeld;
}

static BOOL WonderTrade_StartMenuReturn(TaskManager *taskManager)
{
    FieldSystem *fieldSystem = TaskManager_GetFieldSystem(taskManager);
    StartMenuTaskData *startMenu = TaskManager_GetEnvironment(taskManager);
    FieldSystem_LoadFieldOverlay(fieldSystem);
    startMenu->state = START_MENU_STATE_REOPEN;
    return FALSE;
}

/* sub_020373D4 starts an application while the field is suspended; the
 * start menu's own actions launch theirs the same way. */
static BOOL WonderTrade_StartMenuLaunch(TaskManager *taskManager)
{
    FieldSystem *fieldSystem = TaskManager_GetFieldSystem(taskManager);
    StartMenuTaskData *startMenu = TaskManager_GetEnvironment(taskManager);
    sub_020373D4(fieldSystem, (struct OverlayManagerTemplate *)&gWonderTradeAppTemplate, fieldSystem);
    startMenu->exitTaskFunc = WonderTrade_StartMenuReturn;
    return FALSE;
}

/* Entry 9's action in the menu's action table, run like Options. */
BOOL WonderTrade_StartMenuSelect(TaskManager *taskManager)
{
    FieldSystem *fieldSystem = TaskManager_GetFieldSystem(taskManager);
    StartMenuTaskData *startMenu = TaskManager_GetEnvironment(taskManager);
    /* Wonder Trade saves the game, so store the map objects and position as
     * Field_SaveGame does, while the field is still running. */
    FieldSystem_SyncMapObjectsToSave(fieldSystem);
    fieldSystem->location->x = PlayerAvatar_GetXCoord(fieldSystem->playerAvatar);
    fieldSystem->location->y = PlayerAvatar_GetZCoord(fieldSystem->playerAvatar);
    fieldSystem->location->warpId = (u32)-1;
    fieldSystem->location->direction = PlayerAvatar_GetFacingDirection(fieldSystem->playerAvatar);
    ov05_021D7CA4(0);
    startMenu->exitTaskFunc = WonderTrade_StartMenuLaunch;
    startMenu->state = START_MENU_STATE_FADE_THEN_EXIT;
    return TRUE;
}

/* Called first by the menu's input handler (sub_020358E4): Select opens
 * Wonder Trade too, a fallback for the entry, refused wherever the entry is
 * hidden. Nonzero when it did; the handler then returns at once, as after
 * any menu action. */
BOOL WonderTrade_StartMenuInput(TaskManager *taskManager)
{
    StartMenuTaskData *startMenu = TaskManager_GetEnvironment(taskManager);
    if (!(gSystem.newKeys & PAD_BUTTON_SELECT) || (startMenu->hiddenEntries & START_MENU_HIDE_WONDER_TRADE)) return FALSE;
    PlaySE(SEQ_SE_DP_SELECT);
    return WonderTrade_StartMenuSelect(taskManager);
}

/* The normal menu's hidden entries: Wonder Trade goes with the Pokémon entry
 * (no starter yet, Amity Square) and the Pokédex entry (no Pokédex yet), and
 * needs a party, no wireless session and a named place. Every other menu (Safari Zone, Pal Park, Union Room,
 * Colosseum) hides it outright. */
u32 WonderTrade_StartMenuHidden(FieldSystem *fieldSystem, u32 hidden)
{
    if ((hidden & (START_MENU_HIDE_POKEDEX | START_MENU_HIDE_POKEMON))
        || Party_GetCount(SaveArray_Party_Get(fieldSystem->saveData)) == 0
        || sub_0202EDF8() || !sub_02035068(fieldSystem)) {
        hidden |= START_MENU_HIDE_WONDER_TRADE;
    }
    return hidden;
}

void WonderTrade_StartMenuAddWindow(FieldSystem *fieldSystem, StartMenuTaskData *startMenu, u32 count)
{
    u32 height;
    startMenu->rowSpacing = count > START_MENU_FULL_ROWS ? START_MENU_COMPACT_ROW_SPACING : START_MENU_ROW_SPACING;
    height = (count * startMenu->rowSpacing + 7) / 8;
    AddWindowParameterized(fieldSystem->bgConfig, &startMenu->window, START_MENU_BG, START_MENU_X, START_MENU_Y,
        START_MENU_WIDTH, (u8)height, START_MENU_PALETTE, (u16)(START_MENU_TILES_END - START_MENU_WIDTH * height));
}

/* The cursor frame is 96 pixels wide, 8 more than the retail window's inside,
 * and fits 24-pixel rows. */
void WonderTrade_StartMenuScaleCursor(StartMenuTaskData *startMenu)
{
    VecFx32 scale;
    scale.x = FX32_ONE * (START_MENU_WIDTH * 8 + 8) / 96;
    scale.y = FX32_ONE * startMenu->rowSpacing / START_MENU_ROW_SPACING;
    scale.z = FX32_ONE;
    sub_02020074(*startMenu->sprites[0], &scale, AFFINE_OVERWRITE_MODE_DOUBLE);
}
