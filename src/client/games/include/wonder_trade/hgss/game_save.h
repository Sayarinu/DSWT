#ifndef WONDER_TRADE_HGSS_GAME_SAVE_H
#define WONDER_TRADE_HGSS_GAME_SAVE_H

#include "global.h"

#include "constants/heap.h"

#include "save.h"
#include "wonder_trade/game_adapter.h"

/* HeartGold and SoulSilver's game context for the shared core. */
struct WtGame {
    SaveData *save;
    enum HeapID heapID;
};

/* Nonzero when the running game's save layout is the one recorded in
 * src/client/core/save-layouts/save-layout-hgss.json, with every retail block and extra chunk
 * ending before the first journal bank. Anything else is never written. */
int WtGameSave_LayoutKnown(const SaveData *);
/* FALSE until the player has saved this game once. A deposit first writes
 * both halves of an existing save, so the screen asks for a save before it
 * connects. */
BOOL WtGameSave_Written(const SaveData *);
int WtGameSave_Eligible(SaveData *, unsigned slot);
/* FALSE when the deposit's uniqueness check would refuse: a Pokémon with the
 * same identity (personality and original trainer ID) would remain, or another
 * Pokémon cannot be read (wonder_trade/delivery.h). */
BOOL WtGameSave_Unique(SaveData *, unsigned slot, enum HeapID);

#endif
