#ifndef WT_GEN5_FRIEND_MENU_H
#define WT_GEN5_FRIEND_MENU_H

/* Black/White and Black 2/White 2 share this flow. Their menus, party lists
 * and player records are provided by their respective game adapters. */
static void Show(WtApp *app, int state, int message);
static void Picker_Start(WtApp *app);

static int FriendActions(const WtApp *app, int labels[MAX_ACTIONS])
{
    int n = 0;
    if (!app->room.code[0]) {
        labels[n++] = WT_TEXT_CREATE_CODE;
        labels[n++] = WT_TEXT_JOIN_CODE;
    } else {
        if (app->room.allowCustom == (app->network.customPreference == WT_CUSTOM_ON)) {
            if (app->room.paired && !app->room.slot) labels[n++] = WT_TEXT_OFFER_FRIEND;
            if (app->room.slot && app->canReceivePreview) labels[n++] = WT_TEXT_CONFIRM_ACTION;
            labels[n++] = WT_TEXT_CHECK_STATUS;
        }
        labels[n++] = WT_TEXT_CANCEL_OFFER;
    }
    labels[n++] = WT_TEXT_BACK;
    return n;
}

static void ShowFriend(WtApp *app)
{
    int message = WT_TEXT_FRIEND_TRADE;
    app->friendPicking = FALSE;
    if (app->room.code[0]) {
        message = WT_TEXT_FRIEND_CODE;
        if (app->room.level) message = app->canReceivePreview ? WT_TEXT_PARTNER_OFFER : WT_TEXT_CANNOT_RECEIVE_OFFER;
        if (app->room.allowCustom != (app->network.customPreference == WT_CUSTOM_ON)) message = WT_TEXT_FRIEND_MODE;
    }
    Show(app, WT_APP_FRIEND, message);
}

static void FriendCommand(WtApp *app, unsigned action)
{
    WtNetworkFriend command = {0};
    command.action = action;
    if (action != WT_FRIEND_INSPECT && action != WT_FRIEND_RECOVER) command.counter = app->roomCounter;
    memcpy(command.code, action == WT_FRIEND_JOIN ? app->typedCode : app->room.code, sizeof(command.code));
    if (action == WT_FRIEND_CREATE || action == WT_FRIEND_JOIN) {
        u16 id;
        const u16 *name = RoomTrainer(app, &id);
        for (unsigned i = 0; i < WT_GAME_TRAINER_NAME_LENGTH && name[i] && name[i] != 0xffff; ++i) {
            command.trainer[2*i] = (u8)name[i];
            command.trainer[2*i+1] = (u8)(name[i] >> 8);
        }
        command.trainer[14] = (u8)id;
        command.trainer[15] = (u8)(id >> 8);
    } else if (action == WT_FRIEND_OFFER) {
        command.slot = (u8)app->selectedSlot;
        command.level = RoomLevel(app, app->selectedSlot);
    } else if (action == WT_NETWORK_CONFIRM_FRIEND) command.slot = app->room.slot - 1;
    app->roomAction = action;
    app->friendPicking = FALSE;
    if (WonderTradeNetwork_Friend(&app->network, &command)) Show(app, WT_APP_PINGING, WT_TEXT_PINGING);
    else {
        app->roomAction = 0;
        Show(app, WT_APP_ERROR, WT_TEXT_PING_ERROR);
    }
}

static void FriendSelect(WtApp *app, int choice)
{
    int labels[MAX_ACTIONS];
    if (choice < 0 || choice >= FriendActions(app, labels)) return;
    switch (labels[choice]) {
    case WT_TEXT_CREATE_CODE: FriendCommand(app, WT_FRIEND_CREATE); break;
    case WT_TEXT_JOIN_CODE:
        app->codeLength = 0;
        Show(app, WT_APP_CODE_GROUP, WT_TEXT_ENTER_CODE);
        break;
    case WT_TEXT_OFFER_FRIEND:
        if (Party(app)->count < 2) Show(app, WT_APP_MESSAGE, WT_TEXT_INELIGIBLE);
        else {
            app->friendPicking = TRUE;
            Picker_Start(app);
        }
        break;
    case WT_TEXT_CONFIRM_ACTION: FriendCommand(app, WT_NETWORK_CONFIRM_FRIEND); break;
    case WT_TEXT_CHECK_STATUS: FriendCommand(app, WT_FRIEND_INSPECT); break;
    case WT_TEXT_CANCEL_OFFER: FriendCommand(app, WT_FRIEND_CANCEL); break;
    case WT_TEXT_BACK: Show(app, WT_APP_MENU, WT_TEXT_CHOOSE); break;
    }
}

static void CodeDigit(WtApp *app, int choice)
{
    static const char digits[] = "0123456789abcdef";
    if ((unsigned)choice >= 4 || app->codeLength >= sizeof(app->typedCode)) return;
    app->typedCode[app->codeLength++] = (u8)digits[4 * app->codeGroup + (unsigned)choice];
    if (app->codeLength == sizeof(app->typedCode)) Show(app, WT_APP_JOIN_CONFIRM, WT_TEXT_REVIEW_CODE);
    else Show(app, WT_APP_CODE_GROUP, WT_TEXT_ENTER_CODE);
}

static u16 DisplayUnit(const u8 *source)
{
    unsigned unit = source[0] | ((unsigned)source[1] << 8);
    if (!unit || unit == 0xffff) return 0;
    return unit >= 32 && unit < 0xd800 ? (u16)unit : '?';
}

static void DrawFriend(WtApp *app, int y)
{
    u16 line[16];
    const u8 *code = app->state == WT_APP_FRIEND ? app->room.code : app->typedCode;
    unsigned length = app->state == WT_APP_FRIEND ? sizeof(app->room.code) : app->codeLength;
    if (app->state != WT_APP_FRIEND || code[0]) {
        for (unsigned i = 0; i < WT_WIRE_FRIEND_CODE_SIZE; ++i)
            line[i] = i < length ? code[i] : '_';
        line[WT_WIRE_FRIEND_CODE_SIZE] = 0;
        Screen_Print(app, line, WT_WIRE_FRIEND_CODE_SIZE, 0, y);
        y += WT_GEN5_LINE_HEIGHT;
    }
    if (app->state != WT_APP_FRIEND || !app->room.paired) return;
    for (unsigned i = 0; i < WT_GAME_TRAINER_NAME_LENGTH; ++i) line[i] = DisplayUnit(app->room.trainer + 2*i);
    Screen_Print(app, line, WT_GAME_TRAINER_NAME_LENGTH, 0, y);
    if (!app->room.level) return;
    y += WT_GEN5_LINE_HEIGHT;
    /* PK5's canonical block C starts with the eleven UTF-16 nickname units.
     * Include the National Dex number to identify nicknamed offers. */
    for (unsigned i = 0; i < WT_GAME_NAME_LENGTH; ++i) line[i] = DisplayUnit(app->room.pokemon + 0x48 + 2*i);
    Screen_Print(app, line, WT_GAME_NAME_LENGTH, 0, y);
    Screen_Print(app, gWtText[WT_TEXT_DEX], 8, 0, y + WT_GEN5_LINE_HEIGHT);
    Number(line, app->room.pokemon[8] | ((unsigned)app->room.pokemon[9] << 8));
    Screen_Print(app, line, 5, 36, y + WT_GEN5_LINE_HEIGHT);
    Screen_Print(app, gWtText[WT_TEXT_LEVEL], 8, 100, y + WT_GEN5_LINE_HEIGHT);
    Number(line, app->room.level);
    Screen_Print(app, line, 3, 128, y + WT_GEN5_LINE_HEIGHT);
}

static BOOL FriendResponse(WtApp *app)
{
    const WtWireReply *reply = &app->network.reply;
    unsigned action = app->roomAction;
    app->roomAction = 0;
    if (!action || reply->operation != WT_OP_FRIEND) return FALSE;
    if (reply->result == WT_RESULT_OK) {
        app->roomCounter = reply->nextCounter;
        app->room = reply->body.room;
        app->canReceivePreview = app->room.level && WtGame_CanHold(&app->game, app->room.pokemon);
        ShowFriend(app);
    } else {
        int message = reply->result == WT_RESULT_NOT_FOUND ? WT_TEXT_CHECK_FRIEND_CODE :
            reply->result == WT_RESULT_ILLEGAL_POKEMON ? WT_TEXT_REJECTED : WT_TEXT_PING_ERROR;
        Show(app, WT_APP_MESSAGE, message);
    }
    return TRUE;
}

static int Actions(const WtApp *app, int labels[MAX_ACTIONS])
{
    switch (app->state) {
    case WT_APP_FRIEND: return FriendActions(app, labels);
    case WT_APP_CODE_GROUP: case WT_APP_CODE_DIGIT: {
        int first = app->state == WT_APP_CODE_GROUP ? WT_TEXT_GROUP_0 : WT_TEXT_DIGIT_0 + app->codeGroup * 4;
        for (int i = 0; i < 4; ++i) labels[i] = first + i;
        return 4;
    }
    case WT_APP_OPTIONS:
        labels[0] = WT_TEXT_INFO;
        labels[1] = WT_TEXT_CUSTOM_SETTINGS;
        labels[2] = WT_TEXT_BACK;
        return 3;
    case WT_APP_MENU:
        labels[0] = app->network.tradePhase == WT_JOURNAL_IDLE ? WT_TEXT_TRADE : WT_TEXT_COLLECT;
        labels[1] = app->network.tradePhase == WT_JOURNAL_IDLE ? WT_TEXT_INFO : WT_TEXT_CANCEL_OFFER;
        labels[2] = WT_TEXT_CUSTOM_SETTINGS;
        if (app->gameData && app->network.tradePhase == WT_JOURNAL_IDLE) {
            labels[1] = WT_TEXT_FRIEND_TRADE;
            labels[2] = WT_TEXT_OPTIONS;
        }
        labels[3] = WT_TEXT_EXIT;
        return 4;
    case WT_APP_CUSTOM:
        labels[0] = app->allowCustom ? WT_TEXT_CUSTOM_ON : WT_TEXT_CUSTOM_OFF;
        labels[1] = WT_TEXT_CONFIRM_ACTION;
        labels[2] = WT_TEXT_BACK;
        return 3;
    case WT_APP_JOIN_CONFIRM: case WT_APP_CONFIRM: case WT_APP_COLLECT_CONFIRM: case WT_APP_CANCEL_CONFIRM:
        labels[0] = WT_TEXT_CONFIRM_ACTION;
        labels[1] = WT_TEXT_BACK;
        return 2;
    case WT_APP_ERROR:
        labels[0] = WT_TEXT_RETRY;
        if (!app->network.canLeave) return 1;
        labels[1] = WT_TEXT_EXIT;
        return 2;
    case WT_APP_MESSAGE: case WT_APP_RECEIVED:
        labels[0] = WT_TEXT_BACK;
        return 1;
    case WT_APP_RECOVERY:
        labels[0] = WT_TEXT_RECOVERY_ACTION;
        return 1;
    case WT_APP_CONNECTING: case WT_APP_PINGING:
        if (!app->network.canLeave || app->boot) return 0;
        labels[0] = WT_TEXT_CANCEL;
        return 1;
    default:
        return 0;
    }
}

static BOOL FriendBack(WtApp *app)
{
    if (app->state == WT_APP_CODE_DIGIT) {
        Show(app, WT_APP_CODE_GROUP, WT_TEXT_ENTER_CODE);
        return TRUE;
    }
    if (app->state == WT_APP_JOIN_CONFIRM || (app->state == WT_APP_CODE_GROUP && app->codeLength)) {
        --app->codeLength;
        Show(app, WT_APP_CODE_GROUP, WT_TEXT_ENTER_CODE);
        return TRUE;
    }
    if (app->state == WT_APP_CODE_GROUP || (app->state == WT_APP_CONFIRM && app->friendPicking)) {
        ShowFriend(app);
        return TRUE;
    }
    if (app->state == WT_APP_OPTIONS || app->state == WT_APP_FRIEND) {
        Show(app, WT_APP_MENU, WT_TEXT_CHOOSE);
        return TRUE;
    }
    return FALSE;
}

static BOOL FriendActivate(WtApp *app, int choice)
{
    switch (app->state) {
    case WT_APP_FRIEND: FriendSelect(app, choice); break;
    case WT_APP_CODE_GROUP:
        if ((unsigned)choice < 4) {
            app->codeGroup = (unsigned)choice;
            Show(app, WT_APP_CODE_DIGIT, WT_TEXT_ENTER_CODE);
        }
        break;
    case WT_APP_CODE_DIGIT: CodeDigit(app, choice); break;
    case WT_APP_JOIN_CONFIRM:
        if (choice == 0) FriendCommand(app, WT_FRIEND_JOIN);
        else FriendBack(app);
        break;
    case WT_APP_OPTIONS:
        if (choice == 0) Show(app, WT_APP_MESSAGE, WT_TEXT_EXPLANATION);
        else if (choice == 1) {
            app->allowCustom = app->network.customPreference == WT_CUSTOM_ON;
            Show(app, WT_APP_CUSTOM, WT_TEXT_CUSTOM_EXPLANATION);
        } else FriendBack(app);
        break;
    default: return FALSE;
    }
    return TRUE;
}
#endif
