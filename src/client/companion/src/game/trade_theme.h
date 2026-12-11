#ifndef COMPANION_GAME_TRADE_THEME_H
#define COMPANION_GAME_TRADE_THEME_H

#include "game/rom.h"

enum { CP_THEME_MAX_TILES = 256, CP_THEME_MAP_SIZE = 32 * 24 };
typedef struct CpTradeTheme {
    uint16_t backdrop[CP_THEME_MAP_SIZE];
    uint16_t backdropPalette[16], framePalette[16];
    uint8_t tiles[CP_THEME_MAX_TILES * 32], frame[9 * 32];
    unsigned tileCount;
} CpTradeTheme;

/* On failure tileCount is zero and the caller uses the Companion artwork. */
int CpTradeTheme_Load(const CpReader *, CpFamily, CpTradeTheme *);

#endif
