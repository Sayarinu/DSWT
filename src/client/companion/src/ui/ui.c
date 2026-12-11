#include "ui/ui.h"

#include <string.h>

#include "game/rom.h"
#include "wonder_trade/journal.h"
#include "wonder_trade/menu_input.h"
#include "wonder_trade/wire.h"

_Static_assert(CP_UI_MAX_ACTIONS == WT_MENU_MAX_ACTIONS, "the game's button count");

static int Pending(const CpUiModel *model)
{
    return model->tradePhase != WT_JOURNAL_IDLE;
}

static void Show(CpUi *ui, CpUiState state, int message)
{
    ui->state = state;
    ui->message = message;
    ui->cursor = 0;
    ui->touchBlocked = 1;
    ui->dirty = 1;
}

static void ShowMessage(CpUi *ui, int message, CpUiState back)
{
    ui->messageReturn = back;
    Show(ui, CP_UI_MESSAGE, message);
}

static int MenuMessage(const CpUiModel *model)
{
    if (model->serverTradeState == WT_TRADE_MATCHED) return Companion_Text_MatchReady;
    if (model->serverTradeState == WT_TRADE_QUEUED) return Companion_Text_AwaitingMatch;
    return Pending(model) ? WonderTrade_Text_Queued : WonderTrade_Text_Choose;
}

static void ShowSaves(CpUi *ui, CpUiModel *model)
{
    if (ui->listCursor < 0 || ui->listCursor >= (int)model->saveCount) ui->listCursor = 0;
    ui->sourceFocus = 0;
    ui->friendAction = ui->friendPicking = 0;
    ui->listTop = ui->listCursor >= CP_SOURCE_ROWS ? ui->listCursor - CP_SOURCE_ROWS + 1 : 0;
    Show(ui, CP_UI_SAVE_PICKER, model->saveCount ? Companion_Text_SourceMenuHint : Companion_Text_NoSaves);
}

static void ShowCustom(CpUi *ui, const CpUiModel *model)
{
    ui->allowCustom = model->customPreference == WT_CUSTOM_ON;
    Show(ui, CP_UI_CUSTOM, WonderTrade_Text_CustomExplanation);
}

static void FirstSettings(CpUi *ui, CpUiModel *model)
{
    if (model->storeCustom && model->customPreference == WT_CUSTOM_UNSET) ShowCustom(ui, model);
    else ShowSaves(ui, model);
}

void CpUi_Start(CpUi *ui, CpUiModel *model)
{
    memset(ui, 0, sizeof(*ui));
    ui->selectedSlot = -1;
    Show(ui, CP_UI_BOOT, WonderTrade_Text_CheckingSave);
    model->ops->scan(model->context);
}

static int IsWifi(CpUiState state)
{
    return state >= CP_UI_WIFI_LIST && state <= CP_UI_WIFI_FORGET_FAILED;
}

CompanionLanguage CpUi_Language(const CpUi *ui, const CpUiModel *model)
{
    (void)ui;
    return model->uiLanguage < Companion_Language_Count ? model->uiLanguage : Companion_Language_en_US;
}

int CpUi_HasWifi(const CpUiModel *model)
{
    return model->ops && model->ops->wifiScan && model->ops->wifiJoin && model->ops->wifiForget && model->ops->wifiLeave;
}

int CpUi_WifiReasonText(unsigned unsupported)
{
    switch (unsupported) {
    case CP_WIFI_SUPPORTED: return -1;
    case CP_WIFI_UNSUPPORTED_TKIP: return Companion_Text_WifiReasonTkip;
    case CP_WIFI_UNSUPPORTED_NEEDS_DSI: return Companion_Text_WifiReasonDsi;
    default: return Companion_Text_WifiReasonEnterprise;
    }
}

int CpUi_WifiFailureText(unsigned failure)
{
    switch (failure) {
    case CP_WIFI_FAILURE_NOT_FOUND: return Companion_Text_WifiNotFound;
    case CP_WIFI_FAILURE_REJECTED: return Companion_Text_WifiFailed;
    case CP_WIFI_FAILURE_NO_ADDRESS: return Companion_Text_WifiNoAddress;
    default: return Companion_Text_WifiTimedOut;
    }
}

static int RoomModeMatches(const CpUiModel *model)
{
    return model->room.allowCustom == (model->customPreference == WT_CUSTOM_ON);
}

int CpUi_Actions(const CpUi *ui, const CpUiModel *model, int labels[CP_UI_MAX_ACTIONS])
{
    switch (ui->state) {
    case CP_UI_WIFI_LIST: {
        int count = 0;
        if (model->wifi.count) labels[count++] = WonderTrade_Text_ConfirmAction;
        if (model->wifi.saved) labels[count++] = Companion_Text_WifiForget;
        labels[count++] = WonderTrade_Text_Back;
        return count;
    }
    case CP_UI_WIFI_JOINING:
        labels[0] = WonderTrade_Text_Cancel;
        return 1;
    case CP_UI_WIFI_JOINED:
        labels[0] = WonderTrade_Text_ConfirmAction;
        return 1;
    case CP_UI_WIFI_FAILED:
    case CP_UI_WIFI_FORGET_FAILED:
        labels[0] = WonderTrade_Text_Retry;
        labels[1] = WonderTrade_Text_Back;
        return 2;
    case CP_UI_WIFI_FORGET:
        labels[0] = WonderTrade_Text_ConfirmAction;
        labels[1] = WonderTrade_Text_Back;
        return 2;
    case CP_UI_MENU:
        if (model->serverTradeState == WT_TRADE_MATCHED) {
            labels[0] = Companion_Text_ReceivePokemon;
            labels[1] = Companion_Text_ChangeGame;
            return 2;
        }
        labels[0] = Pending(model) ? WonderTrade_Text_Collect : WonderTrade_Text_Trade;
        if (model->serverTradeState == WT_TRADE_QUEUED) labels[0] = Companion_Text_CheckStatus;
        labels[1] = Pending(model) ? WonderTrade_Text_CancelOffer : WonderTrade_Text_Info;
        labels[2] = Companion_Text_ChangeGame;
        if (!Pending(model) && model->friendTrade) { labels[3] = Companion_Text_FriendTrade; return 4; }
        return 3;
    case CP_UI_FRIEND: {
        int n = 0;
        if (!model->room.code[0]) {
            labels[n++] = Companion_Text_CreateCode;
            labels[n++] = Companion_Text_JoinCode;
        } else if (!RoomModeMatches(model)) {
            labels[n++] = WonderTrade_Text_CancelOffer;
        } else {
            if (model->room.paired && !model->room.slot) labels[n++] = Companion_Text_OfferFriend;
            if (model->room.slot && model->room.level) labels[n++] = WonderTrade_Text_ConfirmAction;
            if (model->room.level && model->received.summary.ready) labels[n++] = Companion_Text_Summary;
            labels[n++] = Companion_Text_CheckStatus;
            labels[n++] = WonderTrade_Text_CancelOffer;
        }
        if (n < CP_UI_MAX_ACTIONS) labels[n++] = WonderTrade_Text_Back;
        return n;
    }
    case CP_UI_CUSTOM:
        labels[0] = ui->allowCustom ? WonderTrade_Text_CustomOn : WonderTrade_Text_CustomOff;
        labels[1] = WonderTrade_Text_ConfirmAction;
        if (model->customPreference == WT_CUSTOM_UNSET) return 2;
        labels[2] = WonderTrade_Text_Back;
        return 3;
    case CP_UI_CONFIRM:
    case CP_UI_COLLECT_CONFIRM:
    case CP_UI_CANCEL_CONFIRM:
        labels[0] = WonderTrade_Text_ConfirmAction;
        labels[1] = WonderTrade_Text_Back;
        return 2;
    case CP_UI_ERROR: {
        int count = 0;
        labels[count++] = WonderTrade_Text_Retry;
        if (model->wifiError && CpUi_HasWifi(model)) labels[count++] = Companion_Text_WifiSettings;
        if (model->canLeave) labels[count++] = Companion_Text_ChangeGame;
        return count;
    }
    case CP_UI_RECEIVED:
        if (model->received.summary.ready) {
            labels[0] = Companion_Text_Summary;
            labels[1] = WonderTrade_Text_Back;
            return 2;
        }
        /* fall through */
    case CP_UI_MESSAGE:
        labels[0] = WonderTrade_Text_Back;
        return 1;
    case CP_UI_RECOVERY:
        labels[0] = WonderTrade_Text_RecoveryAction;
        return 1;
    case CP_UI_CONNECTING:
    case CP_UI_PINGING:
        if (!model->canLeave) return 0;
        labels[0] = WonderTrade_Text_Cancel;
        return 1;
    default:
        /* PICKER and WIFI_KEYBOARD draw their own panels and buttons. */
        return 0;
    }
}

enum CpUiCard CpUi_Card(const CpUi *ui, const CpUiModel *model)
{
    switch (ui->state) {
    case CP_UI_SAVE_PICKER:
    case CP_UI_GAME_LIST:
        return model->saveCount ? CP_UI_CARD_SAVES : CP_UI_CARD_NONE;
    case CP_UI_PICKER:
        return ui->partyCursor < (int)model->partyCount ? CP_UI_CARD_PARTY : CP_UI_CARD_NONE;
    case CP_UI_CONFIRM:
        return ui->selectedSlot >= 0 && ui->selectedSlot < (int)model->partyCount ? CP_UI_CARD_PARTY : CP_UI_CARD_NONE;
    case CP_UI_FRIEND:
        return model->room.level ? CP_UI_CARD_RECEIVED : CP_UI_CARD_NONE;
    case CP_UI_RECEIVED:
        return CP_UI_CARD_RECEIVED;
    case CP_UI_ERROR:
    case CP_UI_RECOVERY:
    case CP_UI_WIFI_FAILED:
    case CP_UI_WIFI_FORGET_FAILED:
        return CP_UI_CARD_FULL_TEXT;
    case CP_UI_WIFI_LIST:
        return CP_UI_CARD_NETWORKS;
    case CP_UI_WIFI_KEYBOARD:
        return CP_UI_CARD_PASSWORD;
    case CP_UI_MESSAGE:
        return ui->message == WonderTrade_Text_Explanation ? CP_UI_CARD_FULL_TEXT : CP_UI_CARD_NONE;
    default:
        return CP_UI_CARD_NONE;
    }
}

int CpUi_Busy(const CpUi *ui)
{
    return ui->state == CP_UI_BOOT || ui->state == CP_UI_CONNECTING || ui->state == CP_UI_PINGING
        || ui->state == CP_UI_RESTART || ui->state == CP_UI_CLOSING || ui->state == CP_UI_WIFI_JOINING
        || (ui->state == CP_UI_WIFI_LIST && ui->wifiSearching);
}

int CpUi_IneligibleText(unsigned reason)
{
    switch (reason) {
    case CP_UI_ELIGIBLE: return -1;
    case CP_UI_INELIGIBLE_EGG: return Companion_Text_ReasonEgg;
    case CP_UI_INELIGIBLE_MAIL: return Companion_Text_ReasonMail;
    case CP_UI_INELIGIBLE_CAPSULE: return Companion_Text_ReasonCapsule;
    case CP_UI_INELIGIBLE_LAST_USABLE: return Companion_Text_ReasonLastUsable;
    case CP_UI_INELIGIBLE_DUPLICATE: return Companion_Text_ReasonDuplicate;
    default: return Companion_Text_ReasonOther;
    }
}

int CpUi_PickerTouch(int x, int y, unsigned partyCount)
{
    int column, row, slot;
    if (x >= CP_UI_PICKER_BACK_LEFT && x < CP_UI_PICKER_BACK_LEFT + CP_UI_PICKER_BACK_WIDTH
        && y >= CP_UI_PICKER_BACK_TOP && y < CP_UI_PICKER_BACK_TOP + CP_UI_PICKER_BACK_HEIGHT) return CP_UI_PICKER_BACK;
    if (x < CP_UI_PANEL_LEFT || y < CP_UI_PANEL_TOP) return -1;
    column = (x - CP_UI_PANEL_LEFT) / CP_UI_PANEL_STEP_X;
    row = (y - CP_UI_PANEL_TOP) / CP_UI_PANEL_STEP_Y;
    if (column > 1 || row > 2 || (x - CP_UI_PANEL_LEFT) % CP_UI_PANEL_STEP_X >= CP_UI_PANEL_WIDTH
        || (y - CP_UI_PANEL_TOP) % CP_UI_PANEL_STEP_Y >= CP_UI_PANEL_HEIGHT) return -1;
    slot = row * 2 + column;
    return slot < (int)partyCount ? slot : -1;
}

/* Says why the server refused or handed back the offer, when it said. */
static int RefusalText(unsigned refusal, int fallback)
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

static void Close(CpUi *ui, CpUiModel *model)
{
    if (!model->canLeave) return;
    model->ops->close(model->context);
    Show(ui, CP_UI_CLOSING, WonderTrade_Text_Disconnecting);
}

static void Connect(CpUi *ui, CpUiModel *model)
{
    model->ops->connect(model->context);
    Show(ui, CP_UI_CONNECTING, WonderTrade_Text_Connecting);
}

/* ---- Wi-Fi settings ---------------------------------------------------------- */

static void Back(CpUi *, CpUiModel *);

static unsigned NetworkProblem(const CpUiModel *model, int index)
{
    if (index < 0 || index >= (int)model->wifi.count) return CP_WIFI_SUPPORTED;
    return CpWifi_Unsupported(model->wifi.networks[index].security, model->wifi.wpa2);
}

/* The list's message: why the highlighted network cannot be joined, that no
 * saved network worked, that the search goes on, or what to do. */
static int ListMessage(const CpUi *ui, const CpUiModel *model)
{
    int reason = CpUi_WifiReasonText(NetworkProblem(model, ui->wifiCursor));
    if (reason >= 0) return reason;
    if (ui->wifiFromFailure) return Companion_Text_WifiSavedFailed;
    if (!model->wifi.count) return Companion_Text_WifiScanning;
    return model->wifi.saved ? Companion_Text_WifiChooseSaved : Companion_Text_WifiChoose;
}

/* Keep the highlighted network a real one on a visible row. */
static int ClampNetworks(CpUi *ui, const CpUiModel *model)
{
    int count = (int)model->wifi.count, cursor = ui->wifiCursor, top = ui->wifiTop;
    if (cursor >= count) cursor = count - 1;
    if (cursor < 0) cursor = 0;
    if (top > cursor) top = cursor;
    if (cursor >= top + CP_UI_NETWORK_ROWS) top = cursor - CP_UI_NETWORK_ROWS + 1;
    if (top < 0) top = 0;
    if (cursor == ui->wifiCursor && top == ui->wifiTop) return 0;
    ui->wifiCursor = cursor;
    ui->wifiTop = top;
    return 1;
}

static void ShowNetworks(CpUi *ui, CpUiModel *model)
{
    ClampNetworks(ui, model);
    ui->wifiRevision = model->wifi.revision;
    ui->wifiSearching = !model->wifi.count;
    Show(ui, CP_UI_WIFI_LIST, ListMessage(ui, model));
}

/* Open the Wi-Fi settings; Back returns to `back`. */
static void EnterWifi(CpUi *ui, CpUiModel *model, CpUiState back, int fromFailure)
{
    ui->wifiReturn = back;
    ui->wifiFromFailure = fromFailure;
    ui->wifiCursor = ui->wifiTop = 0;
    CpKeyboard_Clear(&ui->keyboard);
    model->ops->wifiScan(model->context);
    ShowNetworks(ui, model);
}

/* Search again, after a join ended. */
static void Rescan(CpUi *ui, CpUiModel *model)
{
    model->ops->wifiScan(model->context);
    ShowNetworks(ui, model);
}

static void LeaveWifi(CpUi *ui, CpUiModel *model)
{
    CpKeyboard_Clear(&ui->keyboard);
    model->ops->wifiLeave(model->context);
    if (ui->wifiReturn == CP_UI_ERROR) Show(ui, CP_UI_ERROR, WonderTrade_Text_ConnectionError);
    else ShowSaves(ui, model);
}

static void Join(CpUi *ui, CpUiModel *model)
{
    if (!CpWifi_KeyValid(ui->wifiSecurity, ui->keyboard.text)) {
        /* Say what a key of this kind looks like; Connect stays put. */
        ui->message = ui->wifiSecurity == CP_WIFI_SECURITY_WEP ? Companion_Text_WifiKeyRuleWep : Companion_Text_WifiKeyRuleWpa;
        ui->dirty = 1;
        return;
    }
    model->ops->wifiJoin(model->context, ui->wifiSsid, ui->wifiSecurity, ui->keyboard.text);
    Show(ui, CP_UI_WIFI_JOINING, Companion_Text_WifiConnecting);
}

/* A network chosen from the list. */
static void PickNetwork(CpUi *ui, CpUiModel *model)
{
    const CpWifiNetwork *network;
    int reason;
    if (ui->wifiCursor < 0 || ui->wifiCursor >= (int)model->wifi.count) return;
    network = &model->wifi.networks[ui->wifiCursor];
    reason = CpUi_WifiReasonText(NetworkProblem(model, ui->wifiCursor));
    if (reason >= 0) {
        ShowMessage(ui, reason, CP_UI_WIFI_LIST);
        return;
    }
    memcpy(ui->wifiSsid, network->ssid, sizeof(ui->wifiSsid));
    ui->wifiSsid[CP_WIFI_SSID_MAX] = 0;
    ui->wifiSecurity = network->security;
    CpKeyboard_Reset(&ui->keyboard, network->security == CP_WIFI_SECURITY_WEP ? 26 : CP_WIFI_PASSPHRASE_MAX);
    if (network->security == CP_WIFI_SECURITY_OPEN) Join(ui, model);
    else Show(ui, CP_UI_WIFI_KEYBOARD, Companion_Text_WifiPassword);
}

static int JoinedMessage(const CpUi *ui, const CpUiModel *model)
{
    if (model->wifi.saveFailed) return Companion_Text_WifiJoinedUnsaved;
    return ui->wifiSecurity == CP_WIFI_SECURITY_OPEN ? Companion_Text_WifiJoinedOpen : Companion_Text_WifiJoinedSaved;
}

/* After joining: the session's connection goes on, or back to the saves. */
static void ContinueAfterJoin(CpUi *ui, CpUiModel *model)
{
    CpKeyboard_Clear(&ui->keyboard);
    model->ops->wifiLeave(model->context);
    if (ui->wifiReturn == CP_UI_ERROR) {
        model->ops->close(model->context);
        Show(ui, CP_UI_RESTART, WonderTrade_Text_Disconnecting);
    } else {
        ShowSaves(ui, model);
    }
}

static void ActivateWifi(CpUi *ui, CpUiModel *model, int label)
{
    switch (ui->state) {
    case CP_UI_WIFI_LIST:
        if (label == WonderTrade_Text_ConfirmAction) PickNetwork(ui, model);
        else if (label == Companion_Text_WifiForget) Show(ui, CP_UI_WIFI_FORGET, Companion_Text_WifiForgetConfirm);
        else LeaveWifi(ui, model);
        break;
    case CP_UI_WIFI_JOINING:
        Rescan(ui, model);
        break;
    case CP_UI_WIFI_JOINED:
        ContinueAfterJoin(ui, model);
        break;
    case CP_UI_WIFI_FAILED:
        if (label != WonderTrade_Text_Retry) Rescan(ui, model);
        else if (ui->wifiSecurity == CP_WIFI_SECURITY_OPEN) Join(ui, model);
        else Show(ui, CP_UI_WIFI_KEYBOARD, Companion_Text_WifiPassword);
        break;
    case CP_UI_WIFI_FORGET:
    case CP_UI_WIFI_FORGET_FAILED:
        if (label == WonderTrade_Text_ConfirmAction || label == WonderTrade_Text_Retry) {
            model->ops->wifiForget(model->context);
            /* The card kept wifi.cfg: say so, with its code, and offer Retry. */
            if (model->wifi.forgetFailed) {
                Show(ui, CP_UI_WIFI_FORGET_FAILED, Companion_Text_WifiForgetFailed);
                break;
            }
        }
        ShowNetworks(ui, model);
        break;
    default:
        break;
    }
}

static void ShowFriend(CpUi *ui, const CpUiModel *model)
{
    ui->friendPicking = 0;
    Show(ui, CP_UI_FRIEND, !model->room.code[0] ? Companion_Text_FriendTrade :
        !RoomModeMatches(model) ? Companion_Text_FriendMode :
        model->room.level ? (model->room.slot ? Companion_Text_PartnerOffer : Companion_Text_OfferFriend) : Companion_Text_ShareCode);
}

static void FriendCommand(CpUi *ui, CpUiModel *model, unsigned action, const unsigned char *code, int slot)
{
    ui->friendAction = action;
    model->friendTrade(model->context, action, code, slot);
    Show(ui, CP_UI_PINGING, WonderTrade_Text_Pinging);
}

static void PressKey(CpUi *ui, CpUiModel *model, int index)
{
    if (!CpKeyboard_Enabled(&ui->keyboard, index)) return;
    enum CpKeyKind kind = CpKeyboard_Press(&ui->keyboard, index);
    ui->keyboard.cursor = CpKeyboard_Move(&ui->keyboard, index, 0, 0);
    ui->sounds++;
    ui->dirty = 1;
    if (ui->state == CP_UI_FRIEND_CODE) {
        if (kind == CP_KEY_BACK) ShowFriend(ui, model);
        if (kind == CP_KEY_JOIN && ui->keyboard.length == sizeof(model->room.code)
            && strspn(ui->keyboard.text, "0123456789abcdef") == ui->keyboard.length)
            FriendCommand(ui, model, WT_FRIEND_JOIN, (const unsigned char *)ui->keyboard.text, -1);
        return;
    }
    if (kind == CP_KEY_JOIN) Join(ui, model);
    else if (kind == CP_KEY_BACK) Back(ui, model);
    else ui->message = Companion_Text_WifiPassword;
}

static void KeyboardInput(CpUi *ui, CpUiModel *model, const CpUiInput *input)
{
    int touched = -1, dx = 0, dy = 0;
    if (!input->touchHeld) ui->touchBlocked = 0;
    else if (!ui->touchBlocked && input->touchPressed) touched = CpKeyboard_Touch(&ui->keyboard, input->touchX, input->touchY);
    if (touched >= 0) {
        PressKey(ui, model, touched);
        return;
    }
    if (input->pressed & CP_UI_KEY_B) {
        /* B deletes, as on the console's own keyboards; on an empty password
         * it goes back to the list. */
        if (ui->keyboard.length) {
            CpKeyboard_Backspace(&ui->keyboard);
            ui->keyboard.cursor = CpKeyboard_Move(&ui->keyboard, ui->keyboard.cursor, 0, 0);
            if (ui->state != CP_UI_FRIEND_CODE) ui->message = Companion_Text_WifiPassword;
            ui->sounds++;
            ui->dirty = 1;
        } else {
            Back(ui, model);
        }
        return;
    }
    if (input->pressed & CP_UI_KEY_A) {
        PressKey(ui, model, ui->keyboard.cursor);
        return;
    }
    if (input->pressed & CP_UI_KEY_LEFT) dx = -1;
    else if (input->pressed & CP_UI_KEY_RIGHT) dx = 1;
    else if (input->pressed & CP_UI_KEY_UP) dy = -1;
    else if (input->pressed & CP_UI_KEY_DOWN) dy = 1;
    if (!dx && !dy) return;
    ui->keyboard.cursor = CpKeyboard_Move(&ui->keyboard, ui->keyboard.cursor, dx, dy);
    ui->sounds++;
    ui->dirty = 1;
}

static int Preview(const CpUi *ui, const CpUiModel *model)
{
    const CpUiSave *source = &model->saves[ui->listCursor];
    return source->gameCard && !source->writableCard;
}

static void PartySummary(CpUi *ui)
{
    ui->summaryReturn = CP_UI_PICKER;
    ui->summaryMoves = 0;
    Show(ui, CP_UI_SUMMARY, Companion_Text_Summary);
}

static void Back(CpUi *ui, CpUiModel *model)
{
    switch (ui->state) {
    case CP_UI_FRIEND_CODE:
        ShowFriend(ui, model);
        break;
    case CP_UI_FRIEND:
        Show(ui, CP_UI_MENU, MenuMessage(model));
        break;
    case CP_UI_WIFI_LIST:
        LeaveWifi(ui, model);
        break;
    case CP_UI_WIFI_KEYBOARD:
        CpKeyboard_Clear(&ui->keyboard);
        ShowNetworks(ui, model);
        break;
    case CP_UI_WIFI_FORGET:
    case CP_UI_WIFI_FORGET_FAILED:
        ShowNetworks(ui, model);
        break;
    case CP_UI_WIFI_JOINING:
    case CP_UI_WIFI_FAILED:
        Rescan(ui, model);
        break;
    case CP_UI_WIFI_JOINED:
        ContinueAfterJoin(ui, model);
        break;
    case CP_UI_CUSTOM:
        if (model->customPreference != WT_CUSTOM_UNSET) ShowSaves(ui, model);
        break;
    case CP_UI_SAVE_PICKER:
        break;
    case CP_UI_SUMMARY:
        if (ui->summaryReturn == CP_UI_FRIEND) ShowFriend(ui, model);
        else if (ui->summaryReturn == CP_UI_RECEIVED) Show(ui, CP_UI_RECEIVED, WonderTrade_Text_Completed);
        else Show(ui, CP_UI_PICKER, Preview(ui, model) ? Companion_Text_GameCardParty :
            ui->friendPicking ? Companion_Text_OfferFriend : WonderTrade_Text_Choose);
        break;
    case CP_UI_RECOVERY:
        /* The game offers only "Connect and retry" here. */
        break;
    case CP_UI_PICKER:
        if (ui->friendPicking) { ShowFriend(ui, model); break; }
        if (Preview(ui, model)) {
            model->ops->unload(model->context);
            ShowSaves(ui, model);
        } else Show(ui, CP_UI_MENU, WonderTrade_Text_Choose);
        break;
    case CP_UI_CONFIRM:
        ui->selectedSlot = -1;
        Show(ui, CP_UI_PICKER, ui->friendPicking ? Companion_Text_OfferFriend : WonderTrade_Text_Choose);
        break;
    case CP_UI_COLLECT_CONFIRM:
    case CP_UI_CANCEL_CONFIRM:
        Show(ui, CP_UI_MENU, MenuMessage(model));
        break;
    case CP_UI_MESSAGE:
    case CP_UI_RECEIVED:
        if (ui->state == CP_UI_MESSAGE && ui->messageReturn == CP_UI_WIFI_LIST) {
            ShowNetworks(ui, model);
        } else if (ui->state == CP_UI_MESSAGE && ui->messageReturn == CP_UI_SAVE_PICKER) {
            model->ops->unload(model->context);
            ShowSaves(ui, model);
        } else if (ui->state == CP_UI_MESSAGE && ui->messageReturn == CP_UI_GAME_LIST) {
            Show(ui, CP_UI_GAME_LIST, Companion_Text_SavePickerHint);
        } else if (ui->state == CP_UI_MESSAGE && ui->messageReturn == CP_UI_PICKER) {
            Show(ui, CP_UI_PICKER, ui->friendPicking ? Companion_Text_OfferFriend : WonderTrade_Text_Choose);
        } else if (!model->needsEntropy) {
            Show(ui, CP_UI_MENU, MenuMessage(model));
        } else {
            Close(ui, model);
        }
        break;
    default:
        Close(ui, model);
        break;
    }
}

static void Pick(CpUi *ui, CpUiModel *model, int slot)
{
    const CpUiPokemon *mon;
    if (slot == CP_UI_PICKER_BACK) {
        Back(ui, model);
        return;
    }
    if (slot < 0 || slot >= (int)model->partyCount) return;
    mon = &model->party[slot];
    if (Preview(ui, model)) {
        if (mon->summary.ready) PartySummary(ui);
        return;
    }
    if (mon->ineligible == CP_UI_INELIGIBLE_DUPLICATE) {
        ShowMessage(ui, WonderTrade_Text_Duplicate, CP_UI_PICKER);
    } else if (mon->ineligible != CP_UI_ELIGIBLE) {
        ShowMessage(ui, WonderTrade_Text_Ineligible, CP_UI_PICKER);
    } else {
        ui->selectedSlot = slot;
        Show(ui, CP_UI_CONFIRM, ui->friendPicking ? Companion_Text_StageFriend : WonderTrade_Text_Confirm);
    }
}

static void Activate(CpUi *ui, CpUiModel *model, int choice)
{
    int labels[CP_UI_MAX_ACTIONS], count = CpUi_Actions(ui, model, labels);
    int label = choice >= 0 && choice < count ? labels[choice] : -1;
    if (IsWifi(ui->state)) {
        ActivateWifi(ui, model, label);
        return;
    }
    switch (ui->state) {
    case CP_UI_FRIEND:
        if (label == Companion_Text_CreateCode) FriendCommand(ui, model, WT_FRIEND_CREATE, NULL, -1);
        else if (label == Companion_Text_JoinCode) {
            CpKeyboard_Reset(&ui->keyboard, sizeof(model->room.code));
            ui->keyboard.hex = 1;
            ui->keyboard.shown = 1;
            Show(ui, CP_UI_FRIEND_CODE, Companion_Text_EnterCode);
        } else if (label == Companion_Text_OfferFriend) {
            ui->friendPicking = 1;
            ui->partyCursor = 0;
            Show(ui, CP_UI_PICKER, Companion_Text_OfferFriend);
        } else if (label == WonderTrade_Text_ConfirmAction)
            FriendCommand(ui, model, CP_FRIEND_CONFIRM, model->room.code, model->room.slot - 1);
        else if (label == Companion_Text_Summary) {
            ui->summaryReturn = CP_UI_FRIEND;
            ui->summaryMoves = 0;
            Show(ui, CP_UI_SUMMARY, Companion_Text_Summary);
        } else if (label == Companion_Text_CheckStatus) FriendCommand(ui, model, WT_FRIEND_INSPECT, model->room.code, -1);
        else if (label == WonderTrade_Text_CancelOffer) FriendCommand(ui, model, WT_FRIEND_CANCEL, model->room.code, -1);
        else Back(ui, model);
        break;
    case CP_UI_CUSTOM:
        if (choice == 0) {
            ui->allowCustom = !ui->allowCustom;
            ui->dirty = 1;
        } else if (choice == 1) {
            if (model->storeCustom(model->context, ui->allowCustom))
                ShowMessage(ui, Companion_Text_PreferenceFailed, CP_UI_SAVE_PICKER);
            else {
                model->customPreference = ui->allowCustom ? WT_CUSTOM_ON : WT_CUSTOM_OFF;
                ShowSaves(ui, model);
            }
        } else Back(ui, model);
        break;
    case CP_UI_RECOVERY:
        Connect(ui, model);
        break;
    case CP_UI_CONNECTING:
    case CP_UI_PINGING:
        Close(ui, model);
        break;
    case CP_UI_CONFIRM:
    case CP_UI_COLLECT_CONFIRM:
    case CP_UI_CANCEL_CONFIRM:
        if (choice == 1) {
            Back(ui, model);
        } else {
            if (ui->state == CP_UI_CONFIRM && ui->friendPicking) {
                FriendCommand(ui, model, WT_FRIEND_OFFER, model->room.code, ui->selectedSlot);
                break;
            }
            if (ui->state == CP_UI_CONFIRM) model->ops->trade(model->context, ui->selectedSlot);
            else model->ops->collect(model->context, ui->state == CP_UI_CANCEL_CONFIRM);
            Show(ui, CP_UI_PINGING, WonderTrade_Text_Pinging);
        }
        break;
    case CP_UI_RECEIVED:
        if (label == Companion_Text_Summary) {
            ui->summaryReturn = CP_UI_RECEIVED;
            ui->summaryMoves = 0;
            Show(ui, CP_UI_SUMMARY, Companion_Text_Summary);
            break;
        }
        /* fall through */
    case CP_UI_MESSAGE:
        Back(ui, model);
        break;
    case CP_UI_ERROR:
        if (label == WonderTrade_Text_Retry) {
            model->ops->close(model->context);
            Show(ui, CP_UI_RESTART, WonderTrade_Text_Disconnecting);
        } else if (label == Companion_Text_WifiSettings) {
            EnterWifi(ui, model, CP_UI_ERROR, 0);
        } else {
            Close(ui, model);
        }
        break;
    case CP_UI_MENU:
        if (label == Companion_Text_FriendTrade) FriendCommand(ui, model, WT_FRIEND_RECOVER, NULL, -1);
        else if (label == Companion_Text_CheckStatus || label == Companion_Text_ReceivePokemon) {
            if (label == Companion_Text_CheckStatus) model->ops->trade(model->context, -1);
            else model->ops->collect(model->context, 0);
            Show(ui, CP_UI_PINGING, WonderTrade_Text_Pinging);
        } else if (label == Companion_Text_ChangeGame) {
            Close(ui, model);
        } else if (choice == 0) {
            if (!Pending(model)) {
                ui->friendPicking = 0;
                ui->partyCursor = 0;
                Show(ui, CP_UI_PICKER, ui->friendPicking ? Companion_Text_OfferFriend : WonderTrade_Text_Choose);
            } else {
                Show(ui, CP_UI_COLLECT_CONFIRM, WonderTrade_Text_ConfirmCollect);
            }
        } else if (label == WonderTrade_Text_Info) {
            ShowMessage(ui, WonderTrade_Text_Explanation, CP_UI_MENU);
        } else if (label == WonderTrade_Text_CancelOffer) {
            Show(ui, CP_UI_CANCEL_CONFIRM, WonderTrade_Text_ConfirmCancel);
        }
        break;
    default:
        break;
    }
}

/* The game's WT_NET_RESPONSE handling (application.c 815-840). */
static void Respond(CpUi *ui, CpUiModel *model)
{
    ui->selectedSlot = -1;
    if (model->needsEntropy) ShowMessage(ui, Companion_Text_SeedGesture, CP_UI_MENU);
    else if (model->completed && model->returned)
        ShowMessage(ui, RefusalText(model->refusal, WonderTrade_Text_Returned), CP_UI_MENU);
    else if (model->completed) {
        /* The companion has no trade animation: the card shows at once. */
        if (model->hasReceived) Show(ui, CP_UI_RECEIVED, WonderTrade_Text_Completed);
        else ShowMessage(ui, WonderTrade_Text_Completed, CP_UI_MENU);
    } else if (model->rejected)
        ShowMessage(ui, RefusalText(model->refusal, WonderTrade_Text_Rejected), CP_UI_MENU);
    else if (model->superseded && !Pending(model)) ShowMessage(ui, WonderTrade_Text_Superseded, CP_UI_MENU);
    else if (model->refused) ShowMessage(ui, WonderTrade_Text_CannotHold, CP_UI_MENU);
    else if (model->waiting) ShowMessage(ui, WonderTrade_Text_Waiting, CP_UI_MENU);
    else if (model->held) Show(ui, CP_UI_MENU, WonderTrade_Text_AlreadyHeld);
    else if (model->tradePhase == WT_JOURNAL_RECEIVED || model->tradePhase == WT_JOURNAL_RESTORING)
        Show(ui, CP_UI_MENU, WonderTrade_Text_NoRoom);
    else Show(ui, CP_UI_MENU, MenuMessage(model));
}

int CpUi_SourceRows(const CpUiModel *model)
{
    return 3 + CpUi_HasWifi(model) + (model->storeCustom != NULL);
}

int CpUi_SourceLabel(const CpUiModel *model, int index)
{
    if (!index) return model->saveCount ? Companion_Text_SavePickerTitle : WonderTrade_Text_Retry;
    if (index == 1) return Companion_Text_Language;
    if (index + 1 == CpUi_SourceRows(model)) return WonderTrade_Text_Exit;
    if (index == 2 && CpUi_HasWifi(model)) return Companion_Text_WifiSettings;
    return WonderTrade_Text_CustomSettings;
}

static int GridColumn(int x)
{
    if (x < CP_GRID_LEFT) return -1;
    int offset = x - CP_GRID_LEFT;
    return offset < 2 * CP_GRID_STEP && offset % CP_GRID_STEP < CP_GRID_WIDTH ? offset / CP_GRID_STEP : -1;
}

static void SourceInput(CpUi *ui, CpUiModel *model, const CpUiInput *input)
{
    int choosing = ui->state == CP_UI_LANGUAGE;
    int count = choosing ? Companion_Language_Count : CpUi_SourceRows(model);
    int *focus = choosing ? &ui->languageCursor : &ui->sourceFocus;
    int activate = input->pressed & CP_UI_KEY_A;
    if (!input->touchHeld) ui->touchBlocked = 0;
    if (input->pressed & (CP_UI_KEY_B | CP_UI_KEY_X)) {
        if (choosing && !model->needsLanguage) ShowSaves(ui, model);
        return;
    }
    if (!ui->touchBlocked && input->touchPressed) {
        int dy = input->touchY - CP_SOURCE_TOP;
        int compact = !choosing && count > CP_SOURCE_ROWS;
        int step = compact ? CP_SOURCE_COMPACT_STEP : CP_SOURCE_STEP;
        int height = compact ? CP_SOURCE_COMPACT_HEIGHT : CP_SOURCE_HEIGHT;
        if (dy < 0 || dy % step >= height) return;
        int row = dy / step;
        if (choosing) {
            int col = GridColumn(input->touchX);
            if (col < 0 || 2 * row + col >= count) return;
            *focus = 2 * row + col;
            activate = 1;
        } else if (input->touchX >= CP_SOURCE_LEFT && input->touchX < CP_SOURCE_LEFT + CP_SOURCE_WIDTH) {
            if (row >= count) return;
            *focus = row;
            activate = 1;
        } else return;
    } else if (choosing && (input->pressed & (CP_UI_KEY_LEFT | CP_UI_KEY_RIGHT))) {
        if ((*focus ^ 1) < count) *focus ^= 1;
    } else if (input->pressed & (CP_UI_KEY_UP | CP_UI_KEY_DOWN)) {
        int direction = input->pressed & CP_UI_KEY_UP ? -1 : 1;
        if (choosing) {
            int col = *focus % 2, rows = (count + 1 - col) / 2;
            *focus = 2 * ((*focus / 2 + rows + direction) % rows) + col;
        } else *focus = (*focus + count + direction) % count;
    } else if (!activate) return;
    ui->dirty = 1;
    ui->sounds++;
    if (!activate) return;
    if (choosing) {
        model->uiLanguage = (CompanionLanguage)*focus;
        model->needsLanguage = 0;
        if (model->storeLanguage && model->storeLanguage(model->context, model->uiLanguage))
            ShowMessage(ui, Companion_Text_PreferenceFailed, CP_UI_SAVE_PICKER);
        else FirstSettings(ui, model);
        return;
    }
    int label = CpUi_SourceLabel(model, *focus);
    if (label == Companion_Text_Language) {
        ui->languageCursor = model->uiLanguage;
        Show(ui, CP_UI_LANGUAGE, Companion_Text_Language);
    } else if (label == WonderTrade_Text_CustomSettings) ShowCustom(ui, model);
    else if (label == WonderTrade_Text_Exit) Show(ui, CP_UI_EXIT, WonderTrade_Text_Disconnecting);
    else if (label == Companion_Text_WifiSettings) EnterWifi(ui, model, CP_UI_SAVE_PICKER, 0);
    else if (model->saveCount) Show(ui, CP_UI_GAME_LIST, Companion_Text_SavePickerHint);
    else {
        ui->loading = 0;
        model->ops->scan(model->context);
        Show(ui, CP_UI_BOOT, WonderTrade_Text_CheckingSave);
    }
}

int CpUi_HasPalPad(const CpUi *ui, const CpUiModel *model)
{
    if (!model->readPalPad || (unsigned)ui->listCursor >= model->saveCount) return 0;
    const CpUiSave *save = &model->saves[ui->listCursor];
    return save->status == CP_UI_SAVE_READY && save->version == CP_VERSION_PLATINUM;
}

static void GameListInput(CpUi *ui, CpUiModel *model, const CpUiInput *input)
{
    int count = (int)model->saveCount;
    unsigned keys = input->pressed;
    if (!input->touchHeld) ui->touchBlocked = 0;
    if (input->touchPressed && !ui->touchBlocked) {
        int col = GridColumn(input->touchX);
        if (col < 0) return;
        if (input->touchY >= CP_GAME_NAV_Y && input->touchY < CP_GAME_NAV_Y + CP_SOURCE_HEIGHT)
            keys = col ? CP_UI_KEY_DOWN : CP_UI_KEY_UP;
        else if (input->touchY >= CP_GAME_ACTION_Y && input->touchY < CP_GAME_ACTION_Y + CP_SOURCE_HEIGHT)
            keys = col ? CP_UI_KEY_B : CP_UI_KEY_A;
        else if (col == 0 && input->touchY >= CP_GAME_PAL_PAD_Y && input->touchY < CP_GAME_PAL_PAD_Y + 24)
            keys = CP_UI_KEY_Y;
    }
    if (!count || (keys & (CP_UI_KEY_B | CP_UI_KEY_X))) {
        ShowSaves(ui, model);
        return;
    }
    if (ui->listCursor >= count) {
        ui->listCursor = count - 1;
        ui->listTop = count > CP_SOURCE_ROWS ? count - CP_SOURCE_ROWS : 0;
        ui->dirty = 1;
    }
    if ((keys & CP_UI_KEY_Y) && CpUi_HasPalPad(ui, model)) {
        ui->sounds++;
        ui->loading = CP_UI_LOAD_PAL_PAD;
        model->readPalPad(model->context, (unsigned)ui->listCursor);
        Show(ui, CP_UI_BOOT, WonderTrade_Text_CheckingSave);
    } else if (keys & CP_UI_KEY_A) {
        ui->sounds++;
        ui->loading = CP_UI_LOAD_TRADE;
        model->ops->load(model->context, (unsigned)ui->listCursor);
        Show(ui, CP_UI_BOOT, WonderTrade_Text_CheckingSave);
    } else if (keys & (CP_UI_KEY_UP | CP_UI_KEY_DOWN)) {
        int step = (keys & CP_UI_KEY_UP) ? -1 : 1;
        ui->listCursor = (ui->listCursor + count + step) % count;
        if (ui->listCursor < ui->listTop) ui->listTop = ui->listCursor;
        if (ui->listCursor >= ui->listTop + CP_SOURCE_ROWS) ui->listTop = ui->listCursor - CP_SOURCE_ROWS + 1;
        ui->sounds++;
        ui->dirty = 1;
    }
}

int CpUi_SummaryHasMoves(const CpUi *ui, const CpUiModel *model)
{
    return !((ui->summaryReturn == CP_UI_RECEIVED || ui->summaryReturn == CP_UI_FRIEND) ? model->received.summary.statsOnly :
        model->party[ui->partyCursor].summary.statsOnly);
}

static void SummaryInput(CpUi *ui, CpUiModel *model, const CpUiInput *input)
{
    if (!input->touchHeld) ui->touchBlocked = 0;
    if ((input->pressed & (CP_UI_KEY_B | CP_UI_KEY_X)) ||
        (input->touchPressed && !ui->touchBlocked &&
         input->touchY >= CP_SUMMARY_NAV_Y && input->touchY < CP_SUMMARY_NAV_Y + 32 &&
         input->touchX >= CP_UI_PICKER_BACK_LEFT && input->touchX < CP_UI_PICKER_BACK_LEFT + CP_UI_PICKER_BACK_WIDTH)) {
        Back(ui, model);
    } else if (CpUi_SummaryHasMoves(ui, model) && (input->pressed & (CP_UI_KEY_L | CP_UI_KEY_R))) {
        int moves = !!(input->pressed & CP_UI_KEY_R);
        if (moves != ui->summaryMoves) {
            ui->summaryMoves = moves;
            ui->dirty = 1;
            ui->sounds++;
        }
    }
}

static void PickerInput(CpUi *ui, CpUiModel *model, const CpUiInput *input)
{
    int count = (int)model->partyCount, touched = -1, step = 0;
    if (!input->touchHeld) ui->touchBlocked = 0;
    else if (!ui->touchBlocked && input->touchPressed) touched = CpUi_PickerTouch(input->touchX, input->touchY, model->partyCount);
    if (ui->partyCursor < count && model->party[ui->partyCursor].summary.ready &&
        ((input->pressed & CP_UI_KEY_Y) || (!ui->touchBlocked && input->touchPressed &&
          input->touchY >= 160 && input->touchY < 184 && input->touchX >= 8 && input->touchX < 144))) {
        PartySummary(ui);
        return;
    }
    if (touched >= 0 && touched != CP_UI_PICKER_BACK && touched != ui->partyCursor) {
        ui->partyCursor = touched;
        ui->dirty = 1;
        return;
    }
    if (touched >= 0) {
        ui->sounds++;
        ui->partyCursor = touched;
        Pick(ui, model, touched);
        return;
    }
    if (input->pressed & (CP_UI_KEY_B | CP_UI_KEY_X)) {
        Back(ui, model);
        return;
    }
    if (input->pressed & CP_UI_KEY_A) {
        ui->sounds++;
        Pick(ui, model, ui->partyCursor);
        return;
    }
    if (input->pressed & CP_UI_KEY_LEFT) step = -1;
    else if (input->pressed & CP_UI_KEY_RIGHT) step = 1;
    else if (input->pressed & CP_UI_KEY_UP) step = -2;
    else if (input->pressed & CP_UI_KEY_DOWN) step = 2;
    if (!step) return;
    /* The party slots and Back, in reading order. */
    if (ui->partyCursor == CP_UI_PICKER_BACK) ui->partyCursor = step < 0 ? count - 1 : 0;
    else if (ui->partyCursor + step >= count || ui->partyCursor + step < 0) ui->partyCursor = CP_UI_PICKER_BACK;
    else ui->partyCursor += step;
    if (ui->partyCursor < 0) ui->partyCursor = CP_UI_PICKER_BACK;
    ui->sounds++;
    ui->dirty = 1;
}

static void HandleInput(CpUi *ui, CpUiModel *model, const CpUiInput *input)
{
    int labels[CP_UI_MAX_ACTIONS];
    int count, touched;
    if (ui->state == CP_UI_GAME_LIST) {
        GameListInput(ui, model, input);
        return;
    }
    if (ui->state == CP_UI_SUMMARY) {
        SummaryInput(ui, model, input);
        return;
    }
    if (ui->state == CP_UI_SAVE_PICKER || ui->state == CP_UI_LANGUAGE) {
        SourceInput(ui, model, input);
        return;
    }
    if (ui->state == CP_UI_PICKER) {
        PickerInput(ui, model, input);
        return;
    }
    if (ui->state == CP_UI_WIFI_KEYBOARD || ui->state == CP_UI_FRIEND_CODE) {
        KeyboardInput(ui, model, input);
        return;
    }
    if (ui->state == CP_UI_RECEIVED && model->received.summary.ready && (input->pressed & CP_UI_KEY_Y)) {
        Activate(ui, model, 0);
        return;
    }
    count = CpUi_Actions(ui, model, labels);
    touched = WtMenu_Touch(&ui->touchBlocked, input->touchPressed, input->touchHeld,
        input->touchX, input->touchY, count);
    if (ui->state != CP_UI_RECOVERY && (input->pressed & (CP_UI_KEY_B | CP_UI_KEY_X))) {
        if (ui->state == CP_UI_MESSAGE && (input->pressed & CP_UI_KEY_X) && ui->messageReturn == CP_UI_MENU) Close(ui, model);
        else Back(ui, model);
        return;
    }
    if (!count) return;
    if (touched >= 0) {
        ui->sounds++;
        ui->cursor = touched;
        Activate(ui, model, touched);
    } else if (ui->state == CP_UI_WIFI_LIST && model->wifi.count && (input->pressed & (CP_UI_KEY_UP | CP_UI_KEY_DOWN))) {
        /* Up and Down choose a network, Left and Right a button. */
        int networks = (int)model->wifi.count;
        ui->wifiCursor = (ui->wifiCursor + ((input->pressed & CP_UI_KEY_UP) ? networks - 1 : 1)) % networks;
        ui->wifiFromFailure = 0;
        ClampNetworks(ui, model);
        ui->message = ListMessage(ui, model);
        ui->sounds++;
        ui->dirty = 1;
    } else if (ui->state == CP_UI_WIFI_LIST && (input->pressed & (CP_UI_KEY_LEFT | CP_UI_KEY_RIGHT))) {
        ui->cursor = (ui->cursor + ((input->pressed & CP_UI_KEY_LEFT) ? count - 1 : 1)) % count;
        ui->sounds++;
        ui->dirty = 1;
    } else if (input->pressed & (CP_UI_KEY_UP | CP_UI_KEY_DOWN)) {
        ui->cursor = (ui->cursor + ((input->pressed & CP_UI_KEY_UP) ? count - 1 : 1)) % count;
        ui->sounds++;
        ui->dirty = 1;
    } else if (input->pressed & CP_UI_KEY_A) {
        ui->sounds++;
        Activate(ui, model, ui->cursor);
    }
}

void CpUi_Frame(CpUi *ui, CpUiModel *model, const CpUiInput *input)
{
    int labels[CP_UI_MAX_ACTIONS];
    model->ops->update(model->context);
    /* Cancel and Exit come and go with canLeave. */
    if (ui->shownCanLeave != model->canLeave) {
        ui->shownCanLeave = model->canLeave;
        ui->dirty = 1;
    }

    switch (ui->state) {
    case CP_UI_BOOT:
        if (model->busy) return;
        if (!ui->loading) {
            if (model->needsLanguage) Show(ui, CP_UI_LANGUAGE, Companion_Text_Language);
            else FirstSettings(ui, model);
        } else if (ui->loading == CP_UI_LOAD_PAL_PAD) {
            ui->loading = 0;
            ShowMessage(ui, model->loadMessage, CP_UI_GAME_LIST);
        } else {
            ui->loading = 0;
            if (model->loadMessage >= 0) ShowMessage(ui, model->loadMessage, CP_UI_SAVE_PICKER);
            else if (Preview(ui, model)) {
                ui->friendPicking = 0;
                ui->partyCursor = 0;
                Show(ui, CP_UI_PICKER, Companion_Text_GameCardParty);
            }
            else if (model->recovery) Show(ui, CP_UI_RECOVERY, WonderTrade_Text_RecoveryRequired);
            else Connect(ui, model);
        }
        return;
    case CP_UI_EXIT:
        return;
    case CP_UI_SAVE_PICKER:
        if (ui->sourceFocus >= CpUi_SourceRows(model)) ShowSaves(ui, model);
        break;
    case CP_UI_WIFI_LIST: {
        /* The list grows and its signals change as the search goes on. */
        int message;
        if (ClampNetworks(ui, model)) ui->dirty = 1;
        if (ui->wifiRevision != model->wifi.revision) {
            ui->wifiRevision = model->wifi.revision;
            ui->dirty = 1;
        }
        if (ui->wifiSearching != !model->wifi.count) {
            ui->wifiSearching = !model->wifi.count;
            ui->dirty = 1;
        }
        message = ListMessage(ui, model);
        if (message != ui->message) {
            ui->message = message;
            ui->dirty = 1;
        }
        break;
    }
    case CP_UI_WIFI_JOINING:
        if (model->wifi.state == CP_UI_NETWORK_JOINED) {
            Show(ui, CP_UI_WIFI_JOINED, JoinedMessage(ui, model));
            return;
        }
        if (model->wifi.state == CP_UI_NETWORK_FAILED) {
            Show(ui, CP_UI_WIFI_FAILED, CpUi_WifiFailureText(model->wifi.failure));
            return;
        }
        break;
    case CP_UI_CLOSING:
        if (model->net == CP_UI_NET_CLOSED) {
            model->ops->unload(model->context);
            ShowSaves(ui, model);
        }
        return;
    case CP_UI_RESTART:
        if (model->net == CP_UI_NET_CLOSED) Connect(ui, model);
        return;
    case CP_UI_CONNECTING:
    case CP_UI_PINGING:
        HandleInput(ui, model, input);
        if (ui->state == CP_UI_CLOSING) return;
        if (model->net == CP_UI_NET_ERROR && ui->state == CP_UI_CONNECTING && model->wifiError && CpUi_HasWifi(model)) {
            /* No saved network worked: choose one. Back shows the error. */
            EnterWifi(ui, model, CP_UI_ERROR, 1);
        } else if (model->net == CP_UI_NET_ERROR && ui->friendAction && ui->friendAction != CP_FRIEND_CONFIRM) {
            int message = WonderTrade_Text_PingError;
            if (model->error == -100 - WT_RESULT_NOT_FOUND)
                message = ui->friendAction == WT_FRIEND_JOIN ? Companion_Text_CheckCodeMode : Companion_Text_CodeExpired;
            else if (model->error == -100 - WT_RESULT_ILLEGAL_POKEMON) message = WonderTrade_Text_Rejected;
            ui->friendAction = ui->friendPicking = 0;
            if (model->canLeave) ShowMessage(ui, message, CP_UI_MENU);
            else Show(ui, CP_UI_ERROR, message);
        } else if (model->net == CP_UI_NET_ERROR) {
            ui->friendAction = ui->friendPicking = 0;
            Show(ui, CP_UI_ERROR, model->error == -42 ? WonderTrade_Text_UnknownSave
                : ui->state == CP_UI_CONNECTING ? WonderTrade_Text_ConnectionError : WonderTrade_Text_PingError);
        } else if (ui->state == CP_UI_CONNECTING && model->net == CP_UI_NET_READY) {
            model->ops->trade(model->context, -1);
            Show(ui, CP_UI_PINGING, WonderTrade_Text_Pinging);
        } else if (ui->state == CP_UI_PINGING && model->net == CP_UI_NET_RESPONSE) {
            if (ui->friendAction && ui->friendAction != CP_FRIEND_CONFIRM && !Pending(model)) ShowFriend(ui, model);
            else Respond(ui, model);
            ui->friendAction = ui->friendPicking = 0;
        }
        return;
    default:
        break;
    }
    HandleInput(ui, model, input);
    if (ui->cursor >= CpUi_Actions(ui, model, labels)) ui->cursor = 0;
}
