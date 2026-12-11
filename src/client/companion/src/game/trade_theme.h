#ifndef COMPANION_GAME_TRADE_THEME_H
#define COMPANION_GAME_TRADE_THEME_H

#include "game/rom.h"

enum {
    CP_THEME_MAX_TILES = 256, CP_THEME_MAP_SIZE = 32 * 24,
    CP_THEME_BUTTON_COLS = 5, CP_THEME_BUTTON_ROWS = 4,
    CP_THEME_HEADER_ROWS = 4
};
typedef struct CpTradeTheme {
    uint16_t backdrop[CP_THEME_MAP_SIZE];
    uint16_t backdropPalette[16], framePalette[16];
    uint8_t tiles[CP_THEME_MAX_TILES * 32], frame[9 * 32];
    /* Button rows have a cap and an inner cap on each side of the repeating center. */
    uint8_t button[2][CP_THEME_BUTTON_ROWS * CP_THEME_BUTTON_COLS * 32];
    uint16_t buttonPalette[2][16];
    uint8_t panel[9 * 32], cursor[4 * 32];
    uint16_t panelPalette[16], cursorPalette[16];
    uint16_t header[32 * CP_THEME_HEADER_ROWS], headerPalette[16];
    CpFamily family;
    unsigned tileCount, headerRows, hasCursor;
} CpTradeTheme;

/* On failure tileCount is zero and the caller uses the Companion artwork. */
int CpTradeTheme_Load(const CpReader *, CpFamily, CpTradeTheme *);

#endif
