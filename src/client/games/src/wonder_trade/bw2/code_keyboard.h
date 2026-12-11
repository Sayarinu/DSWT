#ifndef WT_GEN5_CODE_KEYBOARD_H
#define WT_GEN5_CODE_KEYBOARD_H

/* Both games draw the shared keyboard with their own font on the lower
 * screen's button layer. Palette 13 is free on that screen. */
#define WT_KEY_RGB(r, g, b) ((u16)((r) | ((g) << 5) | ((b) << 10)))

enum { KEY_PALETTE = 13, KEY_TEXT = 1, KEY_SHADOW, KEY_EDGE, KEY_FACE,
       KEY_DISABLED_EDGE, KEY_DISABLED_FACE, KEY_DISABLED_TEXT, KEY_FOCUS, KEY_FOCUS_FACE };

static void KeyboardClose(WtApp *app)
{
    if (!app->keyboardWindow) return;
    KeyClearMap(app->keyboardWindow);
    KeyFlushMap();
    KeyFree(app->keyboardWindow);
    app->keyboardWindow = NULL;
}

static void KeyboardDraw(WtApp *app)
{
    static const u16 palette[] = {
        0, WT_KEY_RGB(31, 31, 31), WT_KEY_RGB(3, 5, 8), WT_KEY_RGB(13, 23, 30), WT_KEY_RGB(5, 10, 16),
        WT_KEY_RGB(11, 12, 13), WT_KEY_RGB(7, 8, 9), WT_KEY_RGB(19, 20, 21), WT_KEY_RGB(31, 26, 8), WT_KEY_RGB(9, 16, 21)
    };
    static const int labels[] = { WT_TEXT_SHIFT, WT_TEXT_SYMBOLS, WT_TEXT_SPACE, WT_TEXT_DELETE,
                                  WT_TEXT_SHOW, WT_TEXT_CONFIRM_ACTION, WT_TEXT_BACK };
    if (!app->keyboardWindow) {
        volatile u16 *subPalette = (volatile u16 *)0x05000400;
        for (unsigned i = 0; i < sizeof(palette) / sizeof(*palette); ++i) {
            subPalette[KEY_PALETTE * 16 + i] = palette[i];
        }
        app->keyboardWindow = KeyCreateWindow(BG_BUTTONS, 0, 0, 32, 24, KEY_PALETTE, TRUE);
    }
    KeyFill(KeyBitmap(app->keyboardWindow), 0);
    for (int i = 0; i < CP_KEY_COUNT; ++i) {
        CpKey key;
        CpKeyboard_Key(&app->keyboard, i, &key);
        int x = key.x * 8, y = key.y * 8, w = key.w * 8, h = key.h * 8;
        int enabled = CpKeyboard_Enabled(&app->keyboard, i);
        int focus = enabled && app->keyboard.cursor == i;
        int face = !enabled ? KEY_DISABLED_FACE : focus ? KEY_FOCUS_FACE : KEY_FACE;
        int edge = !enabled ? KEY_DISABLED_EDGE : focus ? KEY_FOCUS : KEY_EDGE;
        u16 glyph[2] = { (u16)key.character, 0 };
        const u16 *label = key.kind == CP_KEY_CHARACTER ? glyph : gWtText[labels[key.kind - CP_KEY_SHIFT]];
        if (key.kind == CP_KEY_SHIFT && app->keyboard.layer == CP_KEYS_UPPER) label = gWtText[WT_TEXT_LOWER];
        KeyRect(KeyBitmap(app->keyboardWindow), x + 1, y + 1, w - 2, h - 2, edge);
        KeyRect(KeyBitmap(app->keyboardWindow), x + 2, y + 2, w - 4, h - 4, face);
        if (Screen_Line(app, label, 16)) {
            int width = (int)KeyWidth(app->line, app->font, 0);
            KeyLabel(KeyBitmap(app->keyboardWindow), x + (w - width) / 2, y + (h - WT_GEN5_LINE_HEIGHT) / 2,
                     app->line, app->font, KeyColor(enabled ? KEY_TEXT : KEY_DISABLED_TEXT, KEY_SHADOW, face));
        }
    }
    KeyTransfer(app->keyboardWindow);
}

static void KeyboardInput(WtApp *app, u32 keys)
{
    CpKeyboard *keyboard = &app->keyboard;
    u32 x, y;
    int selected;
    if (KeyTouch(&x, &y)) selected = CpKeyboard_Touch(keyboard, (int)x, (int)y);
    else if (keys & PAD_BUTTON_B) selected = keyboard->length ? CP_KEY_INDEX_DELETE : CP_KEY_INDEX_BACK;
    else if (keys & PAD_BUTTON_X) selected = CP_KEY_INDEX_BACK;
    else if (keys & PAD_BUTTON_A) selected = keyboard->cursor;
    else {
        int dx = !!(keys & PAD_KEY_RIGHT) - !!(keys & PAD_KEY_LEFT);
        int dy = !!(keys & PAD_KEY_DOWN) - !!(keys & PAD_KEY_UP);
        if (dx || dy) {
            keyboard->cursor = CpKeyboard_Move(keyboard, keyboard->cursor, dx, dy);
            KeyboardDraw(app);
        }
        return;
    }
    if (selected < 0 || !CpKeyboard_Enabled(keyboard, selected)) return;
    enum CpKeyKind kind = CpKeyboard_Press(keyboard, selected);
    keyboard->cursor = CpKeyboard_Move(keyboard, selected, 0, 0);
    if (kind == CP_KEY_JOIN) Show(app, WT_APP_JOIN_CONFIRM, WT_TEXT_REVIEW_CODE);
    else if (kind == CP_KEY_BACK) ShowFriend(app);
    else Show(app, WT_APP_CODE_ENTRY, WT_TEXT_ENTER_CODE);
}

#endif
