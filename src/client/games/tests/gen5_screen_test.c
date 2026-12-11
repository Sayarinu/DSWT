#include "wonder_trade/gen5_screen.h"
#include "wonder_trade/keyboard.h"
#include "../src/wonder_trade/bw2/text.h"

#include <assert.h>

/* Every Generation V screen fits: the windows inside the upper screen, the
 * party and Back on the lower one, and each text in the message window with
 * the lines the screen adds to it. */
int main(void)
{
    static const int labels[] = {
        WT_TEXT_TRADE, WT_TEXT_INFO, WT_TEXT_EXIT, WT_TEXT_RETRY, WT_TEXT_BACK, WT_TEXT_CANCEL, WT_TEXT_COLLECT,
        WT_TEXT_CANCEL_OFFER, WT_TEXT_CONFIRM_ACTION, WT_TEXT_RECOVERY_ACTION,
        WT_TEXT_FRIEND_TRADE, WT_TEXT_CREATE_CODE, WT_TEXT_JOIN_CODE, WT_TEXT_OFFER_FRIEND,
        WT_TEXT_CHECK_STATUS, WT_TEXT_OPTIONS,
    };
    assert(WT_GEN5_TITLE_Y + WT_GEN5_TITLE_HEIGHT <= WT_GEN5_BAR_ROWS);
    assert(WT_GEN5_TITLE_X + WT_GEN5_TITLE_WIDTH <= WT_GEN5_SCREEN_COLUMNS);
    assert(WT_GEN5_MESSAGE_Y - 1 >= WT_GEN5_BAR_ROWS);
    assert(WT_GEN5_MESSAGE_Y + WT_GEN5_MESSAGE_HEIGHT + 1 <= WT_GEN5_SCREEN_ROWS);
    assert(WT_GEN5_MESSAGE_X >= 1 && WT_GEN5_MESSAGE_X + WT_GEN5_MESSAGE_WIDTH + 1 <= WT_GEN5_SCREEN_COLUMNS);
    assert(WT_GEN5_MESSAGE_LINES == 6);
    assert(WT_GEN5_BUTTON_X + WT_GEN5_BUTTON_WIDTH <= WT_GEN5_SCREEN_COLUMNS);
    assert(WT_GEN5_MAX_BUTTONS >= 3);
    for (int count = 1; count <= WT_GEN5_MAX_BUTTONS; ++count) {
        assert(WtGen5_ButtonTop(count) >= 0);
        assert(WtGen5_ButtonTop(count) + count * WT_GEN5_BUTTON_HEIGHT <= WT_GEN5_SCREEN_ROWS);
    }
    assert(WtGen5_ButtonTop(3) == 7 && WtGen5_ButtonTop(1) == 10);

    for (int text = 0; text < WT_TEXT_COUNT; ++text) {
        assert(WtGen5_TextLines(gWtText[text]) >= 1);
        assert(WtGen5_TextLines(gWtText[text]) <= WT_GEN5_MESSAGE_LINES);
    }
    /* The received Pokémon's name and trainer, and the support code, take a line each. */
    assert(WtGen5_TextLines(gWtText[WT_TEXT_COMPLETED]) + 2 <= WT_GEN5_MESSAGE_LINES);
    assert(WtGen5_TextLines(gWtText[WT_TEXT_CONNECTION_ERROR]) + 1 <= WT_GEN5_MESSAGE_LINES);
    assert(WtGen5_TextLines(gWtText[WT_TEXT_PING_ERROR]) + 1 <= WT_GEN5_MESSAGE_LINES);
    /* A room adds the code, trainer, nickname, and species/level rows. */
    assert(WtGen5_TextLines(gWtText[WT_TEXT_PARTNER_OFFER]) + 4 <= WT_GEN5_MESSAGE_LINES);
    assert(WtGen5_TextLines(gWtText[WT_TEXT_CANNOT_RECEIVE_OFFER]) + 4 <= WT_GEN5_MESSAGE_LINES);
    assert(WtGen5_TextLines(gWtText[WT_TEXT_FRIEND_MODE]) + 4 <= WT_GEN5_MESSAGE_LINES);
    CpKeyboard keyboard;
    CpKeyboard_Reset(&keyboard, 10);
    keyboard.hex = 1;
    unsigned digits = 0;
    for (int index = 0; index < CP_KEY_COUNT; ++index) {
        CpKey key;
        CpKeyboard_Key(&keyboard, index, &key);
        assert(key.x + key.w <= WT_GEN5_SCREEN_COLUMNS);
        assert(key.y + key.h <= WT_GEN5_SCREEN_ROWS);
        int touched = CpKeyboard_Touch(&keyboard, key.x * 8 + key.w * 4, key.y * 8 + key.h * 4);
        assert(touched == (CpKeyboard_Enabled(&keyboard, index) ? index : -1));
        if (key.kind == CP_KEY_CHARACTER && touched == index) {
            int digit = key.character <= '9' ? key.character - '0' : key.character - 'a' + 10;
            assert(digit >= 0 && digit < 16);
            digits |= 1u << digit;
        }
    }
    assert(digits == 0xffff);
    assert(WtGen5_TextLines(gWtText[WT_TEXT_ENTER_CODE]) + 1 <= WT_GEN5_MESSAGE_LINES);
    /* A button holds one line of up to 23 characters. */
    for (unsigned i = 0; i < sizeof(labels) / sizeof(labels[0]); ++i) {
        int length = 0;
        assert(WtGen5_TextLines(gWtText[labels[i]]) == 1);
        while (gWtText[labels[i]][length]) length++;
        assert(length <= 23);
    }
    return 0;
}
