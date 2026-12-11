/* Walk the demo model's tour through the renderer: every state is reached
 * and drawn, text lands inside its windows, and nothing draws past the
 * buffers (the sanitizers watch). With a directory argument, each settled
 * screen pair is also written there as raw layers for ui_composite.py. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "ui/demo.h"
#include "ui/render.h"
#include "wonder_trade/journal.h"

static uint8_t sTopText[CP_CANVAS_BYTES], sBottomText[CP_CANVAS_BYTES];
static CpScreen sTop = { .text = { .tiles = sTopText } }, sBottom = { .text = { .tiles = sBottomText } };

static const char *kNames[CP_UI_STATE_COUNT] = {
    "BOOT", "SAVE_PICKER", "RECOVERY", "CONNECTING", "MENU", "PICKER", "CONFIRM",
    "COLLECT_CONFIRM", "CANCEL_CONFIRM", "PINGING", "RECEIVED", "MESSAGE", "ERROR", "RESTART", "CLOSING", "EXIT",
    "WIFI_LIST", "WIFI_KEYBOARD", "WIFI_JOINING", "WIFI_JOINED", "WIFI_FAILED", "WIFI_FORGET",
    "WIFI_FORGET_FAILED", "LANGUAGE", "SUMMARY", "GAME_LIST", "CUSTOM", "FRIEND", "FRIEND_CODE"
};

static void Dump(const char *directory, unsigned index, const CpUi *ui)
{
    char path[512];
    FILE *file;
    snprintf(path, sizeof(path), "%s/%03u-%s-%d.bin", directory, index, kNames[ui->state], ui->message);
    file = fopen(path, "wb");
    assert(file);
    fwrite(sTopText, 1, sizeof(sTopText), file);
    fwrite(sTop.map, 1, sizeof(sTop.map), file);
    fwrite(sBottomText, 1, sizeof(sBottomText), file);
    fwrite(sBottom.map, 1, sizeof(sBottom.map), file);
    fwrite(CpRender_Palettes, 1, sizeof(CpRender_Palettes), file);
    fclose(file);
}

/* Some text pixel inside the rectangle. */
static int Inked(const CpCanvas *canvas, int x, int y, int w, int h, uint8_t colour)
{
    int i, j;
    for (j = y; j < y + h; j++)
        for (i = x; i < x + w; i++)
            if (CpCanvas_Get(canvas, i, j) == colour) return 1;
    return 0;
}

static void CheckActionLayout(const CpUi *ui, const CpUiModel *model)
{
    int labels[CP_UI_MAX_ACTIONS], count = CpUi_Actions(ui, model, labels);
    int end = ui->state == CP_UI_MESSAGE && ui->message == WonderTrade_Text_Explanation ? 9 : 24;
    int previous = 3, seen = 0, smallest = end, largest = 0;
    if (!count) return;
    for (int y = 3; y <= end; ++y) {
        int x = 0;
        while (x < 32 && (sBottom.map[y * 32 + x] & 1023) != CP_TILE_BUTTON) ++x;
        if (x == 32 && y != end) continue;
        int gap = y - previous;
        assert(gap > 0);
        if (gap < smallest) smallest = gap;
        if (gap > largest) largest = gap;
        if (y == end) break;
        int right = x + 1;
        while (right < 32 && (sBottom.map[y * 32 + right] & 1023) == CP_TILE_BUTTON + 1) ++right;
        assert(x > 0 && right < 31 && seen < count);
        assert((sBottom.map[y * 32 + right] & 1023) == CP_TILE_BUTTON + 2);
        assert((sBottom.map[(y + 3) * 32 + x] & 1023) == CP_TILE_BUTTON + 6);
        int label = labels[seen++];
        const char *prefix = label == WonderTrade_Text_Back || label == WonderTrade_Text_Cancel ||
            label == Companion_Text_ChangeGame ? "B  " : ui->state == CP_UI_RECEIVED && label == Companion_Text_Summary ? "Y  " : "";
        for (unsigned lang = 0; lang < Companion_Language_Count; ++lang) {
            char text[128];
            snprintf(text, sizeof(text), "%s%s", prefix, Companion_Text[label][lang]);
            assert(CpText_Width(text) <= (right - x + 1) * 8 - 8);
        }
        previous = y + 4;
    }
    assert(seen == count && largest - smallest <= 1);
}

static int StoreCustom(void *context, int allow)
{
    (void)context;
    (void)allow;
    return 0;
}

static unsigned friendAction;
static void Friend(void *context, unsigned action, const unsigned char *code, int slot)
{
    (void)context;
    (void)code;
    (void)slot;
    friendAction = action;
}

int main(int argc, char **argv)
{
    static CpUiDemo demo;
    CpUi ui;
    CpUiInput input;
    int seen[CP_UI_STATE_COUNT] = { 0 }, state, drawn = 0;
    unsigned frame = 0, dumps = 0, lastStep = 0;
    CpUiDemo_Init(&demo, Companion_Language_en_US);
    CpUi_Start(&ui, &demo.model);
    while (CpUiDemo_Tour(&demo, &input)) {
        CpUi_Frame(&ui, &demo.model, &input);
        seen[ui.state] = 1;
        if (ui.dirty) {
            CpRender_Draw(&ui, &demo.model, &sTop, &sBottom);
            CheckActionLayout(&ui, &demo.model);
            ui.dirty = 0;
            drawn++;
            /* Every screen has its title and some message text. */
            assert(Inked(&sTop.text, 16, 8, 224, 16, CP_INK_TITLE));
            assert(!memcmp(sTop.map, sBottom.map, 3 * 32 * sizeof(sTop.map[0])));
            assert(!memcmp(sTop.textMap, sBottom.textMap, 3 * 32 * sizeof(sTop.textMap[0])));
            assert(!memcmp(sTopText, sBottomText, 3 * 32 * 32));
            assert(Inked(&sTop.text, 0, 24, 256, 168, CP_INK_DARK));
            if (ui.state == CP_UI_MENU) assert(Inked(&sBottom.text, 56, 40, 144, 112, CP_INK_DARK));
        }
        /* The last frame of each tour step: the screens have settled. */
        if (argc > 1 && demo.step != lastStep) Dump(argv[1], dumps++, &ui);
        lastStep = demo.step;
        frame++;
        assert(frame < 100000);
    }
    demo.model.storeCustom = StoreCustom;
    demo.model.customPreference = WT_CUSTOM_UNSET;
    demo.model.needsLanguage = 0;
    demo.model.busy = 0;
    CpUi_Start(&ui, &demo.model);
    demo.model.busy = 0;
    memset(&input, 0, sizeof(input));
    CpUi_Frame(&ui, &demo.model, &input);
    assert(ui.state == CP_UI_CUSTOM);
    CpRender_Draw(&ui, &demo.model, &sTop, &sBottom);
    assert(Inked(&sTop.text, 0, 24, 256, 168, CP_INK_DARK));
    assert(Inked(&sBottom.text, 56, 40, 144, 112, CP_INK_DARK));
    if (argc > 1) Dump(argv[1], dumps++, &ui);
    seen[ui.state] = 1;
    demo.model.friendTrade = Friend;
    demo.model.tradePhase = WT_JOURNAL_IDLE;
    demo.model.serverTradeState = WT_TRADE_NONE;
    ui.state = CP_UI_MENU;
    ui.cursor = 0;
    input.pressed = CP_UI_KEY_DOWN;
    for (int i = 1; i <= 3; ++i) {
        CpUi_Frame(&ui, &demo.model, &input);
        assert(ui.cursor == i);
    }
    CpRender_Draw(&ui, &demo.model, &sTop, &sBottom);
    CheckActionLayout(&ui, &demo.model);
    if (argc > 1) Dump(argv[1], dumps++, &ui);
    input = (CpUiInput){0};
    CpUi_Frame(&ui, &demo.model, &input);
    input = (CpUiInput){ .touchHeld = 1, .touchPressed = 1, .touchX = 128, .touchY = 184 };
    CpUi_Frame(&ui, &demo.model, &input);
    assert(ui.state == CP_UI_MENU && !friendAction);
    input.touchY = 183;
    CpUi_Frame(&ui, &demo.model, &input);
    assert(friendAction == WT_FRIEND_RECOVER && ui.state == CP_UI_PINGING);
    demo.model.net = CP_UI_NET_RESPONSE;
    input = (CpUiInput){0};
    CpUi_Frame(&ui, &demo.model, &input);
    assert(ui.state == CP_UI_FRIEND);
    seen[ui.state] = 1;
    CpRender_Draw(&ui, &demo.model, &sTop, &sBottom);
    CheckActionLayout(&ui, &demo.model);
    if (argc > 1) Dump(argv[1], dumps++, &ui);
    ui.cursor = 1;
    input.pressed = CP_UI_KEY_A;
    CpUi_Frame(&ui, &demo.model, &input);
    assert(ui.state == CP_UI_FRIEND_CODE);
    seen[ui.state] = 1;
    CpRender_Draw(&ui, &demo.model, &sTop, &sBottom);
    if (argc > 1) Dump(argv[1], dumps++, &ui);
    for (unsigned i = 0; i < WT_WIRE_FRIEND_CODE_SIZE; ++i) {
        input.pressed = CP_UI_KEY_A;
        CpUi_Frame(&ui, &demo.model, &input);
        if (i + 1 < WT_WIRE_FRIEND_CODE_SIZE) {
            input.pressed = CP_UI_KEY_RIGHT;
            CpUi_Frame(&ui, &demo.model, &input);
        }
    }
    assert(!strcmp(ui.keyboard.text, "0123012301") && ui.keyboard.cursor == CP_HEX_CONFIRM);
    CpRender_Draw(&ui, &demo.model, &sTop, &sBottom);
    if (argc > 1) Dump(argv[1], dumps++, &ui);
    input.pressed = CP_UI_KEY_A;
    CpUi_Frame(&ui, &demo.model, &input);
    assert(friendAction == WT_FRIEND_JOIN);
    memcpy(demo.model.room.code, "0123012301", WT_WIRE_FRIEND_CODE_SIZE);
    demo.model.room.paired = 1;
    uint16_t trainerName[8];
    CpGameText_FromAscii(trainerName, 8, "DAWN");
    for (unsigned i = 0; i < 4; ++i) {
        demo.model.room.trainer[2*i] = (unsigned char)trainerName[i];
        demo.model.room.trainer[2*i+1] = (unsigned char)(trainerName[i] >> 8);
    }
    demo.model.room.trainer[14] = 0x39;
    demo.model.room.trainer[15] = 0x30;
    demo.model.net = CP_UI_NET_RESPONSE;
    input.pressed = 0;
    CpUi_Frame(&ui, &demo.model, &input);
    assert(ui.state == CP_UI_FRIEND && ui.message == Companion_Text_ShareCode);
    CpRender_Draw(&ui, &demo.model, &sTop, &sBottom);
    if (argc > 1) Dump(argv[1], dumps++, &ui);
    input.pressed = CP_UI_KEY_A;
    CpUi_Frame(&ui, &demo.model, &input);
    assert(ui.state == CP_UI_PICKER);
    CpUi_Frame(&ui, &demo.model, &input);
    assert(ui.state == CP_UI_CONFIRM);
    CpUi_Frame(&ui, &demo.model, &input);
    assert(friendAction == WT_FRIEND_OFFER);
    CpUiSummary *summary = &demo.model.received.summary;
    *summary = (CpUiSummary){ .ready = 1, .hp = 55, .stats = {55, 30, 24, 25, 30, 17},
        .iv = {10, 10, 10, 10, 10, 10} };
    CpGameText_FromAscii(summary->nature, CP_SUMMARY_NAME, "Hardy");
    CpGameText_FromAscii(summary->ability, CP_SUMMARY_NAME, "Keen Eye");
    CpGameText_FromAscii(summary->item, CP_UI_ITEM_NAME_MAX, "Oran Berry");
    demo.model.room.slot = 1;
    demo.model.room.level = demo.model.received.summary.level = 25;
    demo.model.net = CP_UI_NET_RESPONSE;
    input.pressed = 0;
    CpUi_Frame(&ui, &demo.model, &input);
    assert(ui.state == CP_UI_FRIEND && ui.message == Companion_Text_PartnerOffer);
    CpRender_Draw(&ui, &demo.model, &sTop, &sBottom);
    if (argc > 1) Dump(argv[1], dumps++, &ui);
    input.pressed = CP_UI_KEY_A;
    CpUi_Frame(&ui, &demo.model, &input);
    assert(friendAction == CP_FRIEND_CONFIRM);
    ui.state = CP_UI_FRIEND;
    ui.cursor = 1;
    CpUi_Frame(&ui, &demo.model, &input);
    assert(ui.state == CP_UI_SUMMARY && ui.summaryReturn == CP_UI_FRIEND);
    CpRender_Draw(&ui, &demo.model, &sTop, &sBottom);
    if (argc > 1) Dump(argv[1], dumps++, &ui);
    demo.model.room.allowCustom = 1;
    input.pressed = CP_UI_KEY_B;
    CpUi_Frame(&ui, &demo.model, &input);
    assert(ui.state == CP_UI_FRIEND && ui.message == Companion_Text_FriendMode);
    int actions[CP_UI_MAX_ACTIONS];
    assert(CpUi_Actions(&ui, &demo.model, actions) == 2 && actions[0] == WonderTrade_Text_CancelOffer);
    for (state = 0; state < CP_UI_STATE_COUNT; state++) {
        if (state == CP_UI_EXIT) continue;
        if (!seen[state]) fprintf(stderr, "never reached %s\n", kNames[state]);
        assert(seen[state]);
    }
    printf("ui_render_test: %d draws over %u frames, every state reached\n", drawn, frame);
    return 0;
}
