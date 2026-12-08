/* The companion UI's state machine against a fake model: every state's
 * buttons, and the flow application.c follows for each server outcome. */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "game/rom.h"
#include "ui/ui.h"
#include "ui/render.h"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "wonder_trade/menu_input.h"
#pragma GCC diagnostic pop
#include "wonder_trade/journal.h"
#include "wonder_trade/wire.h"

typedef struct Fake {
    CpUiModel model;
    int scans, loads, lastLoad, unloads, connects, trades, lastTrade, collects, lastCancel, closes, updates;
    /* Wi-Fi settings (LUNE-875). */
    int wifiScans, joins, forgets, leaves;
    unsigned lastSecurity;
    char lastSsid[CP_WIFI_SSID_MAX + 1], lastKey[CP_WIFI_KEY_MAX + 1];
} Fake;

static void Scan(void *c) { ((Fake *)c)->scans++; }
static void Load(void *c, unsigned i) { ((Fake *)c)->loads++; ((Fake *)c)->lastLoad = (int)i; }
static void Unload(void *c) { ((Fake *)c)->unloads++; }
static void Connect(void *c) { ((Fake *)c)->connects++; }
static void Trade(void *c, int slot) { ((Fake *)c)->trades++; ((Fake *)c)->lastTrade = slot; }
static void Collect(void *c, int cancel) { ((Fake *)c)->collects++; ((Fake *)c)->lastCancel = cancel; }
static void Close(void *c) { ((Fake *)c)->closes++; }
static void Update(void *c) { ((Fake *)c)->updates++; }
static const CpUiOps kOps = { Scan, Load, Unload, Connect, Trade, Collect, Close, Update, NULL, NULL, NULL, NULL };

static void WifiScan(void *c)
{
    Fake *fake = c;
    fake->wifiScans++;
    fake->model.wifi.state = CP_UI_NETWORK_SCANNING;
    fake->model.wifi.count = 0;
}
static void WifiJoin(void *c, const char *ssid, unsigned security, const char *key)
{
    Fake *fake = c;
    fake->joins++;
    fake->lastSecurity = security;
    snprintf(fake->lastSsid, sizeof(fake->lastSsid), "%s", ssid);
    snprintf(fake->lastKey, sizeof(fake->lastKey), "%s", key);
    fake->model.wifi.state = CP_UI_NETWORK_JOINING;
}
/* forgetFails: the card refuses the delete, as the model reports it. */
static int sForgetFails;
static void WifiForget(void *c)
{
    Fake *fake = c;
    fake->forgets++;
    fake->model.wifi.forgetFailed = sForgetFails;
    if (sForgetFails) fake->model.wifi.code = -29;
    else fake->model.wifi.saved = 0;
}
static void WifiLeave(void *c) { ((Fake *)c)->leaves++; ((Fake *)c)->model.wifi.state = CP_UI_NETWORK_IDLE; }
static const CpUiOps kWifiOps = { Scan, Load, Unload, Connect, Trade, Collect, Close, Update,
    WifiScan, WifiJoin, WifiForget, WifiLeave };
/* Reset gives the fake model Wi-Fi settings. */
static int sWithWifi;

static Fake sFake;
static CpUi sUi;
static const CpUiInput kNone;

static CpUiModel *Reset(void)
{
    memset(&sFake, 0, sizeof(sFake));
    sFake.model.ops = sWithWifi ? &kWifiOps : &kOps;
    sFake.model.context = &sFake;
    sFake.model.loadMessage = -1;
    sFake.model.canLeave = 1;
    sFake.model.tradePhase = WT_JOURNAL_IDLE;
    sFake.model.uiLanguage = Companion_Language_de_DE;
    sFake.model.wifi.wpa2 = 1;
    return &sFake.model;
}

static void Frame(void) { CpUi_Frame(&sUi, &sFake.model, &kNone); }

static void Press(unsigned keys)
{
    CpUiInput input = kNone;
    input.pressed = keys;
    CpUi_Frame(&sUi, &sFake.model, &input);
}

/* A tap: one release frame unblocks touch, then the press lands. */
static void Tap(int x, int y)
{
    CpUiInput input = kNone;
    CpUi_Frame(&sUi, &sFake.model, &input);
    input.touchPressed = input.touchHeld = 1;
    input.touchX = x;
    input.touchY = y;
    CpUi_Frame(&sUi, &sFake.model, &input);
}

#define Expect(state, message) ExpectAt(state, message, __LINE__)
static void ExpectAt(CpUiState state, int message, int line)
{
    if (sUi.state != state || sUi.message != message) {
        fprintf(stderr, "line %d: expected state %d message %d, got state %d message %d\n", line, state, message, sUi.state, sUi.message);
        assert(0);
    }
}

static void ExpectActions(int count, int a, int b, int c)
{
    int labels[CP_UI_MAX_ACTIONS] = { -1, -1, -1 }, expected[3] = { a, b, c }, i;
    assert(CpUi_Actions(&sUi, &sFake.model, labels) == count);
    for (i = 0; i < count; i++) assert(labels[i] == expected[i]);
}

static void AddSaves(unsigned count)
{
    unsigned i;
    sFake.model.saveCount = count;
    for (i = 0; i < count; i++) {
        snprintf(sFake.model.saves[i].name, CP_UI_SAVE_NAME_MAX, "save%u.sav", i);
        sFake.model.saves[i].version = CP_VERSION_PLATINUM;
        sFake.model.saves[i].language = CP_LANGUAGE_ENGLISH;
    }
}

static void AddParty(void)
{
    static const uint8_t reasons[] = { CP_UI_ELIGIBLE, CP_UI_ELIGIBLE, CP_UI_INELIGIBLE_EGG,
        CP_UI_INELIGIBLE_MAIL, CP_UI_INELIGIBLE_DUPLICATE, CP_UI_ELIGIBLE };
    unsigned i;
    sFake.model.partyCount = 6;
    for (i = 0; i < 6; i++) {
        sFake.model.party[i].species = (uint16_t)(387 + i);
        sFake.model.party[i].level = (uint8_t)(5 + i);
        sFake.model.party[i].ineligible = reasons[i];
    }
}

/* Boot, pick save 0 and connect: the UI stops in PINGING
 * after the resume request. */
static void EnterGameList(void)
{
    int loads = sFake.loads;
    Press(CP_UI_KEY_A);
    Expect(CP_UI_GAME_LIST, Companion_Text_SavePickerHint);
    assert(sFake.loads == loads);
}

static void ReachPinging(void)
{
    CpUiModel *model = Reset();
    CpUi_Start(&sUi, model);
    AddSaves(2);
    AddParty();
    Frame();
    EnterGameList();
    Press(CP_UI_KEY_A);
    sFake.model.gameVersion = CP_VERSION_PLATINUM;
    sFake.model.gameLanguage = CP_LANGUAGE_FRENCH;
    Frame();
    Expect(CP_UI_CONNECTING, WonderTrade_Text_Connecting);
    sFake.model.net = CP_UI_NET_READY;
    Frame();
    Expect(CP_UI_PINGING, WonderTrade_Text_Pinging);
    assert(sFake.trades == 1 && sFake.lastTrade == -1);
}

static void Respond(void)
{
    sFake.model.net = CP_UI_NET_RESPONSE;
    Frame();
}

static void ReachMenu(unsigned phase)
{
    ReachPinging();
    sFake.model.tradePhase = phase;
    Respond();
    Expect(CP_UI_MENU, phase == WT_JOURNAL_IDLE ? WonderTrade_Text_Choose : WonderTrade_Text_Queued);
    sFake.model.net = CP_UI_NET_BUSY;
}

static void TestBootAndSaves(void)
{
    CpUiModel *model = Reset();
    CpUi_Start(&sUi, model);
    assert(sFake.scans == 1);
    Expect(CP_UI_BOOT, WonderTrade_Text_CheckingSave);
    assert(CpUi_Busy(&sUi));
    ExpectActions(0, 0, 0, 0);
    model->busy = 1;
    Frame();
    Expect(CP_UI_BOOT, WonderTrade_Text_CheckingSave);
    model->busy = 0;
    Frame();
    Expect(CP_UI_SAVE_PICKER, Companion_Text_NoSaves);
    assert(CpUi_SourceLabel(model, 0) == WonderTrade_Text_Retry);
    assert(CpUi_Card(&sUi, model) == CP_UI_CARD_NONE);
    /* Retry looks again. */
    Press(CP_UI_KEY_A);
    assert(sFake.scans == 2);
    Expect(CP_UI_BOOT, WonderTrade_Text_CheckingSave);
    AddSaves(7);
    Frame();
    Expect(CP_UI_SAVE_PICKER, Companion_Text_SourceMenuHint);
    assert(CpUi_SourceRows(model) == 3);
    assert(CpUi_Card(&sUi, model) == CP_UI_CARD_SAVES);
    assert(CpUi_Language(&sUi, model) == Companion_Language_de_DE);
    /* Up and Down move through the list, wrapping and scrolling. */
    Press(CP_UI_KEY_UP);
    assert(CpUi_SourceLabel(model, sUi.sourceFocus) == WonderTrade_Text_Exit);
    Press(CP_UI_KEY_DOWN);
    assert(sUi.listCursor == 0 && sUi.listTop == 0);
    EnterGameList();
    Press(CP_UI_KEY_DOWN);
    Press(CP_UI_KEY_DOWN);
    /* A save that cannot be used says why and goes back to the list. */
    Press(CP_UI_KEY_A);
    assert(sFake.loads == 1 && sFake.lastLoad == 2);
    Expect(CP_UI_BOOT, WonderTrade_Text_CheckingSave);
    model->busy = 1;
    Frame();
    Expect(CP_UI_BOOT, WonderTrade_Text_CheckingSave);
    model->busy = 0;
    model->loadMessage = Companion_Text_MatchingRomMissing;
    Frame();
    Expect(CP_UI_MESSAGE, Companion_Text_MatchingRomMissing);
    assert(CpUi_Language(&sUi, model) == Companion_Language_de_DE);
    ExpectActions(1, WonderTrade_Text_Back, 0, 0);
    Press(CP_UI_KEY_B);
    assert(sFake.unloads == 1);
    Expect(CP_UI_SAVE_PICKER, Companion_Text_SourceMenuHint);
    assert(sUi.listCursor == 2);
    /* A usable save connects directly and keeps the chosen interface language. */
    model->loadMessage = -1;
    model->gameVersion = CP_VERSION_PLATINUM;
    model->gameLanguage = CP_LANGUAGE_JAPANESE;
    EnterGameList();
    Press(CP_UI_KEY_A);
    Frame();
    Expect(CP_UI_CONNECTING, WonderTrade_Text_Connecting);
    assert(CpUi_Language(&sUi, model) == Companion_Language_de_DE);
    Press(CP_UI_KEY_B);
    model->net = CP_UI_NET_CLOSED;
    Frame();
    Expect(CP_UI_SAVE_PICKER, Companion_Text_SourceMenuHint);
    Press(CP_UI_KEY_B);
    Expect(CP_UI_SAVE_PICKER, Companion_Text_SourceMenuHint);
    Tap(CP_SOURCE_LEFT + 4, CP_SOURCE_TOP + 4);
    Expect(CP_UI_GAME_LIST, Companion_Text_SavePickerHint);
    Tap(CP_GRID_LEFT + 4, CP_GAME_ACTION_Y + 4);
    Frame();
    Expect(CP_UI_CONNECTING, WonderTrade_Text_Connecting);
    Press(CP_UI_KEY_B);
    model->net = CP_UI_NET_CLOSED;
    Frame();
    Press(CP_UI_KEY_UP);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_EXIT, WonderTrade_Text_Disconnecting);
}

static void TestUpperGameList(void)
{
    CpUiModel *model = Reset();
    CpUi_Start(&sUi, model);
    AddSaves(7);
    Frame();
    EnterGameList();
    Tap(CP_GRID_LEFT + 4, CP_GAME_NAV_Y + 4);
    assert(sUi.listCursor == 6 && sUi.listTop == 3 && sFake.loads == 0);
    Tap(CP_GRID_LEFT + CP_GRID_STEP + 4, CP_GAME_NAV_Y + 4);
    assert(sUi.listCursor == 0 && sUi.listTop == 0);
    Press(CP_UI_KEY_DOWN);
    Tap(CP_GRID_LEFT + CP_GRID_STEP + 4, CP_GAME_ACTION_Y + 4);
    assert(sUi.state == CP_UI_SAVE_PICKER && sFake.loads == 0);
    EnterGameList();
    assert(sUi.listCursor == 1);
    model->saveCount = 1;
    Frame();
    assert(sUi.listCursor == 0);
    model->saveCount = 0;
    Frame();
    Expect(CP_UI_SAVE_PICKER, Companion_Text_NoSaves);
    assert(sFake.loads == 0);
}

static void TestLanguageGrid(void)
{
    CpUiModel *model = Reset();
    model->needsLanguage = 1;
    CpUi_Start(&sUi, model);
    Frame();
    Expect(CP_UI_LANGUAGE, Companion_Text_Language);
    Press(CP_UI_KEY_RIGHT);
    assert(sUi.languageCursor == 1);
    Press(CP_UI_KEY_UP);
    assert(sUi.languageCursor == 5);
    Press(CP_UI_KEY_DOWN);
    assert(sUi.languageCursor == 1);
    Tap(128, CP_SOURCE_TOP + 4);
    Tap(192, CP_SOURCE_TOP + 3 * CP_SOURCE_STEP + 4);
    Tap(192, CP_SOURCE_TOP + CP_SOURCE_HEIGHT + 2);
    assert(sUi.state == CP_UI_LANGUAGE && model->needsLanguage);
    Tap(192, CP_SOURCE_TOP + CP_SOURCE_STEP + 4);
    assert(sUi.state == CP_UI_SAVE_PICKER && model->uiLanguage == Companion_Language_it_IT);
}

static void TestTouchExitFromList(void)
{
    CpUiModel *model = Reset();
    CpUi_Start(&sUi, model);
    AddSaves(1);
    Frame();
    /* The first press after a screen opens is ignored until a release. */
    {
        CpUiInput input = kNone;
        input.touchPressed = input.touchHeld = 1;
        input.touchX = WT_MENU_LEFT + 4;
        input.touchY = CP_SOURCE_TOP + 2 * CP_SOURCE_STEP + 4;
        CpUi_Frame(&sUi, model, &input);
        Expect(CP_UI_SAVE_PICKER, Companion_Text_SourceMenuHint);
    }
    Tap(WT_MENU_LEFT + 4, CP_SOURCE_TOP + 2 * CP_SOURCE_STEP + 4);
    Expect(CP_UI_EXIT, WonderTrade_Text_Disconnecting);
    assert(sUi.sounds == 1);
}

static void TestRecovery(void)
{
    CpUiModel *model = Reset();
    CpUi_Start(&sUi, model);
    AddSaves(1);
    Frame();
    EnterGameList();
    Press(CP_UI_KEY_A);
    model->recovery = 1;
    Frame();
    Expect(CP_UI_RECOVERY, WonderTrade_Text_RecoveryRequired);
    ExpectActions(1, WonderTrade_Text_RecoveryAction, 0, 0);
    assert(CpUi_Card(&sUi, model) == CP_UI_CARD_FULL_TEXT);
    Press(CP_UI_KEY_B | CP_UI_KEY_X);
    Expect(CP_UI_RECOVERY, WonderTrade_Text_RecoveryRequired);
    assert(sFake.connects == 0 && sFake.closes == 0);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_CONNECTING, WonderTrade_Text_Connecting);
    assert(sFake.connects == 1);
}

static void TestConnecting(void)
{
    ReachPinging();
    /* Connecting and pinging offer Cancel only while leaving is safe. */
    ExpectActions(1, WonderTrade_Text_Cancel, 0, 0);
    sFake.model.canLeave = 0;
    sUi.dirty = 0;
    Frame();
    assert(sUi.dirty);
    ExpectActions(0, 0, 0, 0);
    Press(CP_UI_KEY_B);
    Expect(CP_UI_PINGING, WonderTrade_Text_Pinging);
    assert(sFake.closes == 0);
    sFake.model.canLeave = 1;
    Press(CP_UI_KEY_B);
    Expect(CP_UI_CLOSING, WonderTrade_Text_Disconnecting);
    assert(sFake.closes == 1 && CpUi_Busy(&sUi));
    Frame();
    Expect(CP_UI_CLOSING, WonderTrade_Text_Disconnecting);
    sFake.model.net = CP_UI_NET_CLOSED;
    Frame();
    assert(sFake.unloads == 1);
    Expect(CP_UI_SAVE_PICKER, Companion_Text_SourceMenuHint);

    /* A failed connection says so, with Retry and (when allowed) Exit. */
    ReachPinging();
    sUi.state = CP_UI_CONNECTING;
    sFake.model.net = CP_UI_NET_ERROR;
    sFake.model.error = -12;
    Frame();
    Expect(CP_UI_ERROR, WonderTrade_Text_ConnectionError);
    ExpectActions(2, WonderTrade_Text_Retry, Companion_Text_ChangeGame, 0);
    assert(CpUi_Card(&sUi, &sFake.model) == CP_UI_CARD_FULL_TEXT);
    sFake.model.canLeave = 0;
    ExpectActions(1, WonderTrade_Text_Retry, 0, 0);
    Press(CP_UI_KEY_B);
    Expect(CP_UI_ERROR, WonderTrade_Text_ConnectionError);
    /* Retry closes the session and starts it again once closed. */
    Press(CP_UI_KEY_A);
    Expect(CP_UI_RESTART, WonderTrade_Text_Disconnecting);
    assert(sFake.closes == 1);
    Frame();
    Expect(CP_UI_RESTART, WonderTrade_Text_Disconnecting);
    sFake.model.net = CP_UI_NET_CLOSED;
    Frame();
    Expect(CP_UI_CONNECTING, WonderTrade_Text_Connecting);
    assert(sFake.connects == 2);

    /* A save the server has never seen says so, over the support code. */
    ReachPinging();
    sFake.model.net = CP_UI_NET_ERROR;
    sFake.model.error = -42;
    Frame();
    Expect(CP_UI_ERROR, WonderTrade_Text_UnknownSave);
    sFake.model.error = 0;
    Press(CP_UI_KEY_DOWN);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_CLOSING, WonderTrade_Text_Disconnecting);
    sFake.model.net = CP_UI_NET_CLOSED;
    Frame();

    /* Exit from an error ends the session. */
    ReachPinging();
    sFake.model.net = CP_UI_NET_ERROR;
    Frame();
    Expect(CP_UI_ERROR, WonderTrade_Text_PingError);
    Press(CP_UI_KEY_DOWN);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_CLOSING, WonderTrade_Text_Disconnecting);
}

typedef struct Outcome {
    const char *name;
    int completed, returned, rejected, waiting, superseded, needsEntropy, refused, hasReceived;
    unsigned refusal, phase;
    CpUiState state;
    int message;
    int held;
} Outcome;

static void TestOutcomes(void)
{
    static const Outcome outcomes[] = {
        { "completed", 1, 0, 0, 0, 0, 0, 0, 1, 0, WT_JOURNAL_IDLE, CP_UI_RECEIVED, WonderTrade_Text_Completed, 0 },
        { "completed, no card", 1, 0, 0, 0, 0, 0, 0, 0, 0, WT_JOURNAL_IDLE, CP_UI_MESSAGE, WonderTrade_Text_Completed, 0 },
        { "returned", 1, 1, 0, 0, 0, 0, 0, 0, 0, WT_JOURNAL_IDLE, CP_UI_MESSAGE, WonderTrade_Text_Returned, 0 },
        { "returned: egg", 1, 1, 0, 0, 0, 0, 0, 0, WT_REFUSAL_EGG, WT_JOURNAL_IDLE, CP_UI_MESSAGE, WonderTrade_Text_RefusedEgg, 0 },
        { "rejected", 0, 0, 1, 0, 0, 0, 0, 0, 0, WT_JOURNAL_IDLE, CP_UI_MESSAGE, WonderTrade_Text_Rejected, 0 },
        { "rejected: egg", 0, 0, 1, 0, 0, 0, 0, 0, WT_REFUSAL_EGG, WT_JOURNAL_IDLE, CP_UI_MESSAGE, WonderTrade_Text_RefusedEgg, 0 },
        { "rejected: mail", 0, 0, 1, 0, 0, 0, 0, 0, WT_REFUSAL_MAIL, WT_JOURNAL_IDLE, CP_UI_MESSAGE, WonderTrade_Text_RefusedMail, 0 },
        { "rejected: game", 0, 0, 1, 0, 0, 0, 0, 0, WT_REFUSAL_INCOMPATIBLE, WT_JOURNAL_IDLE, CP_UI_MESSAGE, WonderTrade_Text_RefusedGame, 0 },
        { "rejected: illegal", 0, 0, 1, 0, 0, 0, 0, 0, WT_REFUSAL_ILLEGAL, WT_JOURNAL_IDLE, CP_UI_MESSAGE, WonderTrade_Text_RefusedIllegal, 0 },
        { "rejected: name", 0, 0, 1, 0, 0, 0, 0, 0, WT_REFUSAL_NAME, WT_JOURNAL_IDLE, CP_UI_MESSAGE, WonderTrade_Text_RefusedName, 0 },
        { "superseded", 0, 0, 0, 0, 1, 0, 0, 0, 0, WT_JOURNAL_IDLE, CP_UI_MESSAGE, WonderTrade_Text_Superseded, 0 },
        /* A superseded copy still holding an offer reads like any other pending one. */
        { "superseded, pending", 0, 0, 0, 0, 1, 0, 0, 0, 0, WT_JOURNAL_QUEUED, CP_UI_MENU, WonderTrade_Text_Queued, 0 },
        { "waiting", 0, 0, 0, 1, 0, 0, 0, 0, 0, WT_JOURNAL_QUEUED, CP_UI_MESSAGE, WonderTrade_Text_Waiting, 0 },
        { "no room", 0, 0, 0, 0, 0, 0, 0, 0, 0, WT_JOURNAL_RECEIVED, CP_UI_MENU, WonderTrade_Text_NoRoom, 0 },
        { "no room to restore", 0, 0, 0, 0, 0, 0, 0, 0, 0, WT_JOURNAL_RESTORING, CP_UI_MENU, WonderTrade_Text_NoRoom, 0 },
        /* Room would not help: the save already has the Pokémon received. */
        { "already held", 0, 0, 0, 0, 0, 0, 0, 0, 0, WT_JOURNAL_RECEIVED, CP_UI_MENU, WonderTrade_Text_AlreadyHeld, 1 },
        { "keep playing", 0, 0, 0, 0, 0, 1, 0, 0, 0, WT_JOURNAL_IDLE, CP_UI_MESSAGE, Companion_Text_SeedGesture, 0 },
        { "keep playing wins", 1, 0, 0, 0, 0, 1, 0, 1, 0, WT_JOURNAL_IDLE, CP_UI_MESSAGE, Companion_Text_SeedGesture, 0 },
        { "cannot hold", 0, 0, 0, 0, 0, 0, 1, 0, 0, WT_JOURNAL_QUEUED, CP_UI_MESSAGE, WonderTrade_Text_CannotHold, 0 },
        { "nothing pending", 0, 0, 0, 0, 0, 0, 0, 0, 0, WT_JOURNAL_IDLE, CP_UI_MENU, WonderTrade_Text_Choose, 0 },
        { "still queued", 0, 0, 0, 0, 0, 0, 0, 0, 0, WT_JOURNAL_QUEUED, CP_UI_MENU, WonderTrade_Text_Queued, 0 },
    };
    size_t i;
    for (i = 0; i < sizeof(outcomes) / sizeof(*outcomes); i++) {
        const Outcome *o = &outcomes[i];
        CpUiModel *model;
        ReachPinging();
        model = &sFake.model;
        model->completed = o->completed; model->returned = o->returned; model->rejected = o->rejected;
        model->waiting = o->waiting; model->superseded = o->superseded; model->needsEntropy = o->needsEntropy;
        model->refused = o->refused; model->hasReceived = o->hasReceived; model->held = o->held;
        model->refusal = (unsigned char)o->refusal; model->tradePhase = o->phase;
        Respond();
        if (sUi.state != o->state || sUi.message != o->message) fprintf(stderr, "outcome %s\n", o->name);
        Expect(o->state, o->message);
        assert(sUi.selectedSlot == -1);
        if (o->state == CP_UI_RECEIVED) {
            assert(CpUi_Card(&sUi, model) == CP_UI_CARD_RECEIVED);
            ExpectActions(1, WonderTrade_Text_Back, 0, 0);
        }
        if (o->state == CP_UI_MESSAGE || o->state == CP_UI_RECEIVED) {
            model->net = CP_UI_NET_BUSY;
            Press(CP_UI_KEY_B);
            /* Needing entropy leaves Wonder Trade, like the game; others go to the menu. */
            if (o->needsEntropy) Expect(CP_UI_CLOSING, WonderTrade_Text_Disconnecting);
            else Expect(CP_UI_MENU, o->phase == WT_JOURNAL_IDLE ? WonderTrade_Text_Choose : WonderTrade_Text_Queued);
        }
    }
}

static void TestMenu(void)
{
    /* Nothing pending: Wonder Trade, Info, Exit. */
    ReachMenu(WT_JOURNAL_IDLE);
    ExpectActions(3, WonderTrade_Text_Trade, WonderTrade_Text_Info, Companion_Text_ChangeGame);
    assert(!CpUi_Busy(&sUi));
    Press(CP_UI_KEY_DOWN);
    assert(sUi.cursor == 1);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_MESSAGE, WonderTrade_Text_Explanation);
    assert(CpUi_Card(&sUi, &sFake.model) == CP_UI_CARD_FULL_TEXT);
    /* X from a menu message leaves Wonder Trade. */
    Press(CP_UI_KEY_X);
    Expect(CP_UI_CLOSING, WonderTrade_Text_Disconnecting);

    ReachMenu(WT_JOURNAL_IDLE);
    Press(CP_UI_KEY_UP);
    assert(sUi.cursor == 2);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_CLOSING, WonderTrade_Text_Disconnecting);

    ReachPinging();
    sFake.model.tradePhase = WT_JOURNAL_QUEUED;
    sFake.model.serverTradeState = WT_TRADE_QUEUED;
    Respond();
    Expect(CP_UI_MENU, Companion_Text_AwaitingMatch);
    ExpectActions(3, Companion_Text_CheckStatus, WonderTrade_Text_CancelOffer, Companion_Text_ChangeGame);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_PINGING, WonderTrade_Text_Pinging);
    assert(sFake.trades == 2 && sFake.lastTrade == -1 && !sFake.collects);
    sFake.model.serverTradeState = WT_TRADE_MATCHED;
    Respond();
    Expect(CP_UI_MENU, Companion_Text_MatchReady);
    ExpectActions(2, Companion_Text_ReceivePokemon, Companion_Text_ChangeGame, 0);
    Tap(WT_MENU_LEFT + 10, WT_MENU_TOP + 10);
    Expect(CP_UI_PINGING, WonderTrade_Text_Pinging);
    assert(sFake.collects == 1 && !sFake.lastCancel);

    /* Recovery can still collect when the last visit had no status snapshot. */
    ReachMenu(WT_JOURNAL_QUEUED);
    ExpectActions(3, WonderTrade_Text_Collect, WonderTrade_Text_CancelOffer, Companion_Text_ChangeGame);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_COLLECT_CONFIRM, WonderTrade_Text_ConfirmCollect);
    ExpectActions(2, WonderTrade_Text_ConfirmAction, WonderTrade_Text_Back, 0);
    Press(CP_UI_KEY_B);
    Expect(CP_UI_MENU, WonderTrade_Text_Queued);
    Press(CP_UI_KEY_A);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_PINGING, WonderTrade_Text_Pinging);
    assert(sFake.collects == 1 && sFake.lastCancel == 0);

    ReachMenu(WT_JOURNAL_QUEUED);
    Tap(WT_MENU_LEFT + 10, WT_MENU_TOP + WT_MENU_SPACING + 10);
    Expect(CP_UI_CANCEL_CONFIRM, WonderTrade_Text_ConfirmCancel);
    ExpectActions(2, WonderTrade_Text_ConfirmAction, WonderTrade_Text_Back, 0);
    /* Touching the second button is Back. */
    Tap(WT_MENU_LEFT + 10, WT_MENU_TOP + WT_MENU_SPACING + 10);
    Expect(CP_UI_MENU, WonderTrade_Text_Queued);
    Tap(WT_MENU_LEFT + 10, WT_MENU_TOP + WT_MENU_SPACING + 10);
    Tap(WT_MENU_LEFT + 10, WT_MENU_TOP + 10);
    Expect(CP_UI_PINGING, WonderTrade_Text_Pinging);
    assert(sFake.collects == 1 && sFake.lastCancel == 1);
    /* Touches between buttons do nothing. */
    ReachMenu(WT_JOURNAL_QUEUED);
    Tap(WT_MENU_LEFT + 10, WT_MENU_TOP + WT_MENU_HEIGHT + 2);
    Tap(WT_MENU_LEFT - 2, WT_MENU_TOP + 10);
    Expect(CP_UI_MENU, WonderTrade_Text_Queued);
}

/* Info keeps both the game's explanation and the repair-only backup warning,
 * in the save's language, without adding an enrollment acknowledgement. */
static void TestBackupWarningOnInfo(void)
{
    static const uint8_t languages[] = { CP_LANGUAGE_ENGLISH, CP_LANGUAGE_FRENCH, CP_LANGUAGE_GERMAN,
        CP_LANGUAGE_ITALIAN, CP_LANGUAGE_SPANISH, CP_LANGUAGE_JAPANESE, CP_LANGUAGE_KOREAN };
    static uint8_t topText[CP_CANVAS_BYTES], bottomText[CP_CANVAS_BYTES], expected[CP_CANVAS_BYTES];
    CpScreen top = { .text = { .tiles = topText } }, bottom = { .text = { .tiles = bottomText } };
    CpCanvas warning = { .tiles = expected };
    unsigned language;
    int x, y;
    for (language = 0; language < Companion_Language_Count; ++language) {
        char wrapped[CP_RENDER_MESSAGE_MAX];
        ReachMenu(WT_JOURNAL_IDLE);
        sFake.model.gameLanguage = languages[(language + 1) % Companion_Language_Count];
        sFake.model.uiLanguage = (CompanionLanguage)language;
        Press(CP_UI_KEY_DOWN);
        Press(CP_UI_KEY_A);
        Expect(CP_UI_MESSAGE, WonderTrade_Text_Explanation);
        assert(CpText_Wrap(wrapped, sizeof(wrapped),
            Companion_Text[Companion_Text_BackupWarning][language], 216) <= 6);
        memset(expected, 0, sizeof(expected));
        CpCanvas_Text(&warning, 20, 80, wrapped, (CpInk){ CP_INK_DARK, CP_INK_SHADOW });
        CpRender_Draw(&sUi, &sFake.model, &top, &bottom);
        for (y = 80; y < 184; ++y)
            for (x = 16; x < 240; ++x) {
                uint8_t ink = CpCanvas_Get(&warning, x, y);
                if (ink) assert(CpCanvas_Get(&bottom.text, x, y) == ink);
            }
        ExpectActions(1, WonderTrade_Text_Back, -1, -1);
        Press(CP_UI_KEY_B);
        Expect(CP_UI_MENU, WonderTrade_Text_Choose);
    }
    puts("PASS UI: Info shows the complete backup warning in every language and Back returns to the menu");
}

static void TestPicker(void)
{
    ReachMenu(WT_JOURNAL_IDLE);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_PICKER, WonderTrade_Text_Choose);
    ExpectActions(0, 0, 0, 0);
    assert(sUi.partyCursor == 0 && CpUi_Card(&sUi, &sFake.model) == CP_UI_CARD_PARTY);
    sFake.model.party[0].summary.ready = 1;
    Press(CP_UI_KEY_Y);
    Expect(CP_UI_SUMMARY, Companion_Text_Summary);
    Press(CP_UI_KEY_A);
    assert(!sUi.summaryMoves);
    Press(CP_UI_KEY_R);
    assert(sUi.summaryMoves);
    Press(CP_UI_KEY_L);
    assert(!sUi.summaryMoves);
    Press(CP_UI_KEY_B);
    Expect(CP_UI_PICKER, WonderTrade_Text_Choose);
    Tap(70, 172);
    assert(sUi.state == CP_UI_SUMMARY && !sUi.summaryMoves);
    Tap(32, CP_SUMMARY_NAV_Y + 4);
    assert(!sUi.summaryMoves && sUi.state == CP_UI_SUMMARY);
    Tap(192, CP_SUMMARY_NAV_Y + 4);
    assert(sUi.state == CP_UI_PICKER);
    Press(CP_UI_KEY_RIGHT);
    assert(sUi.partyCursor == 1);
    Press(CP_UI_KEY_DOWN);
    assert(sUi.partyCursor == 3);
    Press(CP_UI_KEY_DOWN);
    assert(sUi.partyCursor == 5);
    Press(CP_UI_KEY_DOWN);
    assert(sUi.partyCursor == CP_UI_PICKER_BACK);
    assert(CpUi_Card(&sUi, &sFake.model) == CP_UI_CARD_NONE);
    Press(CP_UI_KEY_RIGHT);
    assert(sUi.partyCursor == 0);
    Press(CP_UI_KEY_LEFT);
    assert(sUi.partyCursor == CP_UI_PICKER_BACK);
    Press(CP_UI_KEY_UP);
    assert(sUi.partyCursor == 5);
    /* An Egg cannot be offered; neither can a duplicate. */
    sUi.partyCursor = 2;
    Press(CP_UI_KEY_A);
    Expect(CP_UI_MESSAGE, WonderTrade_Text_Ineligible);
    Press(CP_UI_KEY_B);
    Expect(CP_UI_PICKER, WonderTrade_Text_Choose);
    assert(sUi.partyCursor == 2);
    sUi.partyCursor = 4;
    Press(CP_UI_KEY_A);
    Expect(CP_UI_MESSAGE, WonderTrade_Text_Duplicate);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_PICKER, WonderTrade_Text_Choose);
    /* Touch a panel: slot 1 is the right-hand top one. */
    Tap(CP_UI_PANEL_LEFT + CP_UI_PANEL_STEP_X + 5, CP_UI_PANEL_TOP + 5);
    assert(sUi.partyCursor == 1 && sUi.state == CP_UI_PICKER);
    Tap(CP_UI_PANEL_LEFT + CP_UI_PANEL_STEP_X + 5, CP_UI_PANEL_TOP + 5);
    Expect(CP_UI_CONFIRM, WonderTrade_Text_Confirm);
    assert(sUi.selectedSlot == 1 && CpUi_Card(&sUi, &sFake.model) == CP_UI_CARD_PARTY);
    ExpectActions(2, WonderTrade_Text_ConfirmAction, WonderTrade_Text_Back, 0);
    Press(CP_UI_KEY_B);
    Expect(CP_UI_PICKER, WonderTrade_Text_Choose);
    assert(sUi.selectedSlot == -1);
    sUi.partyCursor = 5;
    Press(CP_UI_KEY_A);
    Expect(CP_UI_CONFIRM, WonderTrade_Text_Confirm);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_PINGING, WonderTrade_Text_Pinging);
    assert(sFake.trades == 2 && sFake.lastTrade == 5);
    /* The picker's Back button and B go back to the menu. */
    ReachMenu(WT_JOURNAL_IDLE);
    Press(CP_UI_KEY_A);
    Tap(CP_UI_PICKER_BACK_LEFT + 2, CP_UI_PICKER_BACK_TOP + 2);
    Expect(CP_UI_MENU, WonderTrade_Text_Choose);
    Press(CP_UI_KEY_A);
    Press(CP_UI_KEY_B);
    Expect(CP_UI_MENU, WonderTrade_Text_Choose);
}

static void TestPickerTouch(void)
{
    int slot;
    for (slot = 0; slot < 6; slot++) {
        int x = CP_UI_PANEL_LEFT + (slot % 2) * CP_UI_PANEL_STEP_X, y = CP_UI_PANEL_TOP + (slot / 2) * CP_UI_PANEL_STEP_Y;
        assert(CpUi_PickerTouch(x, y, 6) == slot);
        assert(CpUi_PickerTouch(x + CP_UI_PANEL_WIDTH - 1, y + CP_UI_PANEL_HEIGHT - 1, 6) == slot);
        assert(CpUi_PickerTouch(x, y, (unsigned)slot) == -1);
    }
    assert(CpUi_PickerTouch(CP_UI_PANEL_LEFT + CP_UI_PANEL_WIDTH, CP_UI_PANEL_TOP, 6) == -1);
    assert(CpUi_PickerTouch(CP_UI_PANEL_LEFT - 1, CP_UI_PANEL_TOP, 6) == -1);
    assert(CpUi_PickerTouch(CP_UI_PICKER_BACK_LEFT, CP_UI_PICKER_BACK_TOP, 0) == CP_UI_PICKER_BACK);
    assert(CpUi_PickerTouch(CP_UI_PICKER_BACK_LEFT - 1, CP_UI_PICKER_BACK_TOP, 0) == -1);
}

static void TestTextIds(void)
{
    unsigned reason, language;
    int id;
    assert(CpUi_IneligibleText(CP_UI_ELIGIBLE) == -1);
    for (reason = CP_UI_INELIGIBLE_EGG; reason <= CP_UI_INELIGIBLE_OTHER + 1; reason++) {
        id = CpUi_IneligibleText(reason);
        assert(id >= 0 && id < Companion_Text_Count);
        for (language = 0; language < Companion_Language_Count; language++) assert(Companion_Text[id][language][0]);
    }
}

/* The highlighted save is always one of the visible rows and a real save. */
static void ExpectVisibleSave(void)
{
    assert(sUi.listCursor >= 0 && sUi.listCursor < (int)sFake.model.saveCount);
    assert(sUi.listTop >= 0 && sUi.listTop <= sUi.listCursor && sUi.listCursor < sUi.listTop + CP_SOURCE_ROWS);
}

static void TestSaveCursorSurvivesThePicker(void)
{
    CpUiModel *model = Reset();
    CpUi_Start(&sUi, model);
    AddSaves(7);
    AddParty();
    Frame();
    EnterGameList();
    Press(CP_UI_KEY_A);
    Frame();
    model->net = CP_UI_NET_READY;
    Frame();
    model->net = CP_UI_NET_RESPONSE;
    Frame();
    Expect(CP_UI_MENU, WonderTrade_Text_Choose);
    model->net = CP_UI_NET_BUSY;
    /* In the party list, Up from the first slot reaches Back (cursor 6). */
    Press(CP_UI_KEY_A);
    Press(CP_UI_KEY_UP);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_MENU, WonderTrade_Text_Choose);
    Press(CP_UI_KEY_UP);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_CLOSING, WonderTrade_Text_Disconnecting);
    model->net = CP_UI_NET_CLOSED;
    Frame();
    Expect(CP_UI_SAVE_PICKER, Companion_Text_SourceMenuHint);
    ExpectVisibleSave();
    assert(sUi.listCursor == 0);
    EnterGameList();
    Press(CP_UI_KEY_A);
    assert(sFake.lastLoad == 0);

    /* A list that shrinks while a save is open keeps the cursor on it. */
    model->busy = 0;
    model->loadMessage = Companion_Text_SaveInGameFirst;
    Frame();
    Press(CP_UI_KEY_B);
    EnterGameList();
    for (int i = 0; i < 5; ++i) Press(CP_UI_KEY_DOWN);
    assert(sUi.listCursor == 5 && sUi.listTop == 6 - CP_SOURCE_ROWS);
    Press(CP_UI_KEY_A);
    Frame();
    Expect(CP_UI_MESSAGE, Companion_Text_SaveInGameFirst);
    model->saveCount = 4;
    Press(CP_UI_KEY_B);
    Expect(CP_UI_SAVE_PICKER, Companion_Text_SourceMenuHint);
    ExpectVisibleSave();
}

/* ---- Wi-Fi settings (LUNE-875) --------------------------------------------- */

static void TapButton(int index)
{
    Tap(WT_MENU_LEFT + 8, WT_MENU_TOP + index * WT_MENU_SPACING + 8);
}

static void TapKey(int index)
{
    CpKey key;
    CpKeyboard_Key(NULL, index, &key);
    Tap(key.x * 8 + key.w * 4, key.y * 8 + key.h * 4);
}

/* Type ASCII on the keyboard with the stylus, switching layers as needed. */
static void Type(const char *text)
{
    for (; *text; ++text) {
        int layer, index = -1;
        for (layer = 0; layer < 3 && index < 0; ++layer) {
            int i;
            while (sUi.keyboard.layer != layer) TapKey(sUi.keyboard.layer == CP_KEYS_SYMBOLS || layer == CP_KEYS_SYMBOLS
                ? CP_KEY_INDEX_SYMBOLS : CP_KEY_INDEX_SHIFT);
            for (i = 0; i < CP_KEY_CHARACTERS; ++i) {
                CpKey key;
                CpKeyboard_Key(&sUi.keyboard, i, &key);
                if (key.character == *text) { index = i; break; }
            }
        }
        if (*text == ' ') index = CP_KEY_INDEX_SPACE;
        assert(index >= 0);
        TapKey(index);
    }
    while (sUi.keyboard.layer != CP_KEYS_LOWER)
        TapKey(sUi.keyboard.layer == CP_KEYS_SYMBOLS ? CP_KEY_INDEX_SYMBOLS : CP_KEY_INDEX_SHIFT);
}

static void AddNetworks(void)
{
    static const struct { const char *ssid; uint8_t security, bars; } networks[] = {
        { "Home", CP_WIFI_SECURITY_WPA2, 3 }, { "Guest", CP_WIFI_SECURITY_OPEN, 2 },
        { "Old", CP_WIFI_SECURITY_WPA, 2 }, { "Campus", CP_WIFI_SECURITY_ENTERPRISE, 1 },
        { "Retro", CP_WIFI_SECURITY_WEP, 3 }, { "Far", CP_WIFI_SECURITY_WPA2, 0 },
        { "Further", CP_WIFI_SECURITY_WPA2, 0 },
    };
    unsigned i;
    for (i = 0; i < sizeof(networks) / sizeof(*networks); i++) {
        snprintf(sFake.model.wifi.networks[i].ssid, sizeof(sFake.model.wifi.networks[i].ssid), "%s", networks[i].ssid);
        sFake.model.wifi.networks[i].security = networks[i].security;
        sFake.model.wifi.networks[i].bars = networks[i].bars;
    }
    sFake.model.wifi.count = i;
    sFake.model.wifi.revision++;
}

static void TestWifiFromTheSaveList(void)
{
    CpUiModel *model;
    unsigned i;
    sWithWifi = 1;
    model = Reset();
    model->wifi.wpa2 = 1;
    CpUi_Start(&sUi, model);
    Frame();
    /* Both save lists offer the settings between their two buttons. */
    Expect(CP_UI_SAVE_PICKER, Companion_Text_NoSaves);
    assert(CpUi_SourceRows(model) == 4);
    Press(CP_UI_KEY_A);
    AddSaves(2);
    Frame();
    assert(CpUi_SourceRows(model) == 4);
    /* Exit is still Exit, now the third button. */
    Tap(CP_SOURCE_LEFT + 4, CP_SOURCE_TOP + 3 * CP_SOURCE_STEP + 4);
    Expect(CP_UI_EXIT, WonderTrade_Text_Disconnecting);

    model = Reset();
    model->wifi.wpa2 = 1;
    CpUi_Start(&sUi, model);
    AddSaves(2);
    Frame();
    Tap(CP_SOURCE_LEFT + 4, CP_SOURCE_TOP + 2 * CP_SOURCE_STEP + 4);
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiScanning);
    assert(sFake.wifiScans == 1 && CpUi_Busy(&sUi) && CpUi_Card(&sUi, model) == CP_UI_CARD_NETWORKS);
    assert(CpUi_Language(&sUi, model) == Companion_Language_de_DE);
    ExpectActions(1, WonderTrade_Text_Back, 0, 0);
    /* Networks arrive while the list is shown. */
    sUi.dirty = 0;
    AddNetworks();
    Frame();
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiChoose);
    assert(sUi.dirty && !CpUi_Busy(&sUi));
    ExpectActions(2, WonderTrade_Text_ConfirmAction, WonderTrade_Text_Back, 0);

    /* Networks that cannot be joined say why, on the list and when chosen. */
    Press(CP_UI_KEY_DOWN);
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiChoose);
    Press(CP_UI_KEY_DOWN);
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiReasonTkip);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_MESSAGE, Companion_Text_WifiReasonTkip);
    assert(CpUi_Language(&sUi, model) == Companion_Language_de_DE);
    Press(CP_UI_KEY_B);
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiReasonTkip);
    assert(sUi.wifiCursor == 2 && sFake.joins == 0);
    Press(CP_UI_KEY_DOWN);
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiReasonEnterprise);
    /* The list scrolls to keep the highlight visible, and wraps. */
    for (i = 0; i < 4; i++) Press(CP_UI_KEY_DOWN);
    assert(sUi.wifiCursor == 0 && sUi.wifiTop == 0);
    Press(CP_UI_KEY_UP);
    assert(sUi.wifiCursor == 6 && sUi.wifiTop == 6 - CP_UI_NETWORK_ROWS + 1);
    Press(CP_UI_KEY_DOWN);
    /* In DS mode WPA2 needs DSi mode. */
    model->wifi.wpa2 = 0;
    Frame();
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiReasonDsi);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_MESSAGE, Companion_Text_WifiReasonDsi);
    Press(CP_UI_KEY_A);
    model->wifi.wpa2 = 1;
    Frame();
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiChoose);

    /* An open network is joined at once, without a password. */
    Press(CP_UI_KEY_DOWN);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_WIFI_JOINING, Companion_Text_WifiConnecting);
    assert(sFake.joins == 1 && !strcmp(sFake.lastSsid, "Guest") && sFake.lastSecurity == CP_WIFI_SECURITY_OPEN
        && sFake.lastKey[0] == 0 && CpUi_Busy(&sUi));
    ExpectActions(1, WonderTrade_Text_Cancel, 0, 0);
    Frame();
    Expect(CP_UI_WIFI_JOINING, Companion_Text_WifiConnecting);
    model->wifi.state = CP_UI_NETWORK_JOINED;
    model->wifi.saved = 1;
    snprintf(model->wifi.savedSsid, sizeof(model->wifi.savedSsid), "Guest");
    Frame();
    Expect(CP_UI_WIFI_JOINED, Companion_Text_WifiJoinedOpen);
    ExpectActions(1, WonderTrade_Text_ConfirmAction, 0, 0);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_SAVE_PICKER, Companion_Text_SourceMenuHint);
    assert(sFake.leaves == 1);

    /* A WPA2 network: the password keyboard. */
    Tap(CP_SOURCE_LEFT + 4, CP_SOURCE_TOP + 2 * CP_SOURCE_STEP + 4);
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiScanning);
    assert(sFake.wifiScans == 2 && sUi.wifiCursor == 0);
    AddNetworks();
    Frame();
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiChooseSaved);
    ExpectActions(3, WonderTrade_Text_ConfirmAction, Companion_Text_WifiForget, WonderTrade_Text_Back);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_WIFI_KEYBOARD, Companion_Text_WifiPassword);
    assert(CpUi_Card(&sUi, model) == CP_UI_CARD_PASSWORD && !strcmp(sUi.wifiSsid, "Home"));
    /* At most a 63-character passphrase: no raw 64-hex-digit key. */
    assert(sUi.keyboard.max == CP_WIFI_PASSPHRASE_MAX);
    ExpectActions(0, 0, 0, 0);
    Type("Ab~ 1");
    assert(!strcmp(sUi.keyboard.text, "Ab~ 1") && !sUi.keyboard.shown);
    /* Too short: Connect says what a WPA2 password looks like. */
    TapKey(CP_KEY_INDEX_JOIN);
    Expect(CP_UI_WIFI_KEYBOARD, Companion_Text_WifiKeyRuleWpa);
    assert(sFake.joins == 1);
    /* Typing again brings the prompt back; B deletes. */
    Type("234x");
    Expect(CP_UI_WIFI_KEYBOARD, Companion_Text_WifiPassword);
    Press(CP_UI_KEY_B);
    assert(!strcmp(sUi.keyboard.text, "Ab~ 1234"));
    TapKey(CP_KEY_INDEX_SHOW);
    assert(sUi.keyboard.shown);
    /* The D-pad reaches Connect and A presses it. */
    sUi.keyboard.cursor = CP_KEY_INDEX_SHIFT;
    Press(CP_UI_KEY_DOWN);
    assert(sUi.keyboard.cursor == CP_KEY_INDEX_JOIN);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_WIFI_JOINING, Companion_Text_WifiConnecting);
    assert(sFake.joins == 2 && !strcmp(sFake.lastSsid, "Home") && !strcmp(sFake.lastKey, "Ab~ 1234")
        && sFake.lastSecurity == CP_WIFI_SECURITY_WPA2);

    /* A wrong password: why, with the code; Retry keeps the text. */
    model->wifi.state = CP_UI_NETWORK_FAILED;
    model->wifi.failure = CP_WIFI_FAILURE_REJECTED;
    model->wifi.code = -26;
    Frame();
    Expect(CP_UI_WIFI_FAILED, Companion_Text_WifiFailed);
    assert(CpUi_Card(&sUi, model) == CP_UI_CARD_FULL_TEXT);
    ExpectActions(2, WonderTrade_Text_Retry, WonderTrade_Text_Back, 0);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_WIFI_KEYBOARD, Companion_Text_WifiPassword);
    assert(!strcmp(sUi.keyboard.text, "Ab~ 1234"));
    /* Cancel while joining searches again. */
    TapKey(CP_KEY_INDEX_JOIN);
    Expect(CP_UI_WIFI_JOINING, Companion_Text_WifiConnecting);
    Press(CP_UI_KEY_B);
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiScanning);
    assert(sFake.wifiScans == 3);
    /* Failed, then Back: the list again. */
    AddNetworks();
    Frame();
    Press(CP_UI_KEY_A);
    TapKey(CP_KEY_INDEX_BACK);
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiChooseSaved);
    for (i = 0; i < sizeof(sUi.keyboard.text); i++) assert(sUi.keyboard.text[i] == 0);
    Press(CP_UI_KEY_A);
    Press(CP_UI_KEY_B); /* B on an empty password goes back too */
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiChooseSaved);

    /* Forget the stored network: Right reaches the button. */
    Press(CP_UI_KEY_RIGHT);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_WIFI_FORGET, Companion_Text_WifiForgetConfirm);
    ExpectActions(2, WonderTrade_Text_ConfirmAction, WonderTrade_Text_Back, 0);
    Press(CP_UI_KEY_B);
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiChooseSaved);
    assert(sFake.forgets == 0);
    /* A card that refuses the delete: the network stays, with a code and Retry. */
    sForgetFails = 1;
    Press(CP_UI_KEY_RIGHT);
    Press(CP_UI_KEY_A);
    Press(CP_UI_KEY_A);
    assert(sFake.forgets == 1);
    Expect(CP_UI_WIFI_FORGET_FAILED, Companion_Text_WifiForgetFailed);
    assert(CpUi_Card(&sUi, model) == CP_UI_CARD_FULL_TEXT && model->wifi.saved);
    ExpectActions(2, WonderTrade_Text_Retry, WonderTrade_Text_Back, 0);
    Press(CP_UI_KEY_A);
    assert(sFake.forgets == 2);
    Expect(CP_UI_WIFI_FORGET_FAILED, Companion_Text_WifiForgetFailed);
    Press(CP_UI_KEY_B);
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiChooseSaved);
    ExpectActions(3, WonderTrade_Text_ConfirmAction, Companion_Text_WifiForget, WonderTrade_Text_Back);
    /* Retry once the card allows it. */
    Press(CP_UI_KEY_RIGHT);
    Press(CP_UI_KEY_A);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_WIFI_FORGET_FAILED, Companion_Text_WifiForgetFailed);
    sForgetFails = 0;
    Press(CP_UI_KEY_A);
    assert(sFake.forgets == 4);
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiChoose);
    ExpectActions(2, WonderTrade_Text_ConfirmAction, WonderTrade_Text_Back, 0);

    /* Back leaves for the save list and joins automatically again. */
    Press(CP_UI_KEY_B);
    Expect(CP_UI_SAVE_PICKER, Companion_Text_SourceMenuHint);
    assert(sFake.leaves == 2);

    /* Failures each have their own words. */
    assert(CpUi_WifiFailureText(CP_WIFI_FAILURE_NOT_FOUND) == Companion_Text_WifiNotFound);
    assert(CpUi_WifiFailureText(CP_WIFI_FAILURE_REJECTED) == Companion_Text_WifiFailed);
    assert(CpUi_WifiFailureText(CP_WIFI_FAILURE_NO_ADDRESS) == Companion_Text_WifiNoAddress);
    assert(CpUi_WifiFailureText(CP_WIFI_FAILURE_TIMEOUT) == Companion_Text_WifiTimedOut);
    assert(CpUi_WifiReasonText(CP_WIFI_SUPPORTED) == -1);
    sWithWifi = 0;
}

/* No saved network worked while connecting: the settings open by themselves,
 * in the game's language; Back shows the error, which offers them again. */
static void TestWifiAfterAFailedConnection(void)
{
    CpUiModel *model;
    sWithWifi = 1;
    model = Reset();
    CpUi_Start(&sUi, model);
    AddSaves(2);
    Frame();
    EnterGameList();
    Press(CP_UI_KEY_A);
    model->gameVersion = CP_VERSION_PLATINUM;
    model->gameLanguage = CP_LANGUAGE_JAPANESE;
    Frame();
    Expect(CP_UI_CONNECTING, WonderTrade_Text_Connecting);
    model->net = CP_UI_NET_ERROR;
    model->error = -20;
    model->wifiError = 1;
    Frame();
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiSavedFailed);
    assert(sFake.wifiScans == 1 && CpUi_Language(&sUi, model) == Companion_Language_de_DE);
    AddNetworks();
    Frame();
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiSavedFailed);
    Press(CP_UI_KEY_DOWN);
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiChoose);
    Press(CP_UI_KEY_B);
    Expect(CP_UI_ERROR, WonderTrade_Text_ConnectionError);
    assert(sFake.leaves == 1);
    ExpectActions(3, WonderTrade_Text_Retry, Companion_Text_WifiSettings, Companion_Text_ChangeGame);
    model->canLeave = 0;
    ExpectActions(2, WonderTrade_Text_Retry, Companion_Text_WifiSettings, 0);
    TapButton(1);
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiScanning);
    AddNetworks();
    Frame();
    /* Join the open network; then the session connects again. */
    Press(CP_UI_KEY_DOWN);
    Press(CP_UI_KEY_A);
    model->wifi.state = CP_UI_NETWORK_JOINED;
    Frame();
    Expect(CP_UI_WIFI_JOINED, Companion_Text_WifiJoinedOpen);
    Press(CP_UI_KEY_A);
    Expect(CP_UI_RESTART, WonderTrade_Text_Disconnecting);
    assert(sFake.closes == 1 && sFake.leaves == 2);
    model->net = CP_UI_NET_CLOSED;
    Frame();
    Expect(CP_UI_CONNECTING, WonderTrade_Text_Connecting);
    assert(sFake.connects == 2);
    /* A store that failed says so. */
    model->net = CP_UI_NET_ERROR;
    model->wifiError = 1;
    Frame();
    Expect(CP_UI_WIFI_LIST, Companion_Text_WifiSavedFailed);
    AddNetworks();
    Frame();
    Press(CP_UI_KEY_DOWN);
    Press(CP_UI_KEY_A);
    model->wifi.state = CP_UI_NETWORK_JOINED;
    model->wifi.saveFailed = 1;
    Frame();
    Expect(CP_UI_WIFI_JOINED, Companion_Text_WifiJoinedUnsaved);

    /* Any other connection error is the error screen, as before. */
    model = Reset();
    CpUi_Start(&sUi, model);
    AddSaves(1);
    Frame();
    EnterGameList();
    Press(CP_UI_KEY_A);
    Frame();
    model->net = CP_UI_NET_ERROR;
    model->error = -21;
    Frame();
    Expect(CP_UI_ERROR, WonderTrade_Text_ConnectionError);
    ExpectActions(2, WonderTrade_Text_Retry, Companion_Text_ChangeGame, 0);
    sWithWifi = 0;
}

static int sStoredCustom;
static int StoreCustom(void *context, int allow)
{
    assert(context == &sFake);
    sStoredCustom = allow;
    return 0;
}

static void TestCustomPreference(void)
{
    sWithWifi = 1;
    CpUiModel *model = Reset();
    model->storeCustom = StoreCustom;
    CpUi_Start(&sUi, model);
    Frame();
    Expect(CP_UI_CUSTOM, WonderTrade_Text_CustomExplanation);
    ExpectActions(2, WonderTrade_Text_CustomOff, WonderTrade_Text_ConfirmAction, 0);
    Press(CP_UI_KEY_B);
    Expect(CP_UI_CUSTOM, WonderTrade_Text_CustomExplanation);
    Press(CP_UI_KEY_A);
    ExpectActions(2, WonderTrade_Text_CustomOn, WonderTrade_Text_ConfirmAction, 0);
    Press(CP_UI_KEY_DOWN);
    Press(CP_UI_KEY_A);
    assert(sStoredCustom == 1 && model->customPreference == WT_CUSTOM_ON);
    assert(CpUi_SourceRows(model) == 5);
    Tap(CP_SOURCE_LEFT + 2, CP_SOURCE_TOP + 3 * CP_SOURCE_COMPACT_STEP + 2);
    Expect(CP_UI_CUSTOM, WonderTrade_Text_CustomExplanation);
    ExpectActions(3, WonderTrade_Text_CustomOn, WonderTrade_Text_ConfirmAction, WonderTrade_Text_Back);
    Press(CP_UI_KEY_A);
    Press(CP_UI_KEY_DOWN);
    Press(CP_UI_KEY_A);
    assert(sStoredCustom == 0 && model->customPreference == WT_CUSTOM_OFF);
    sWithWifi = 0;
}

int main(void)
{
    TestSaveCursorSurvivesThePicker();
    TestBootAndSaves();
    TestLanguageGrid();
    TestCustomPreference();
    TestUpperGameList();
    TestTouchExitFromList();
    TestRecovery();
    TestConnecting();
    TestOutcomes();
    TestMenu();
    TestBackupWarningOnInfo();
    TestPicker();
    TestPickerTouch();
    TestTextIds();
    TestWifiFromTheSaveList();
    TestWifiAfterAFailedConnection();
    puts("ui_state_test: ok");
    return 0;
}
