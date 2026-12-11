#include "wonder_trade/network.h"

#include <dwc.h>
#include <nitroWiFi/socl.h>
#include <nitroWiFi/wcm.h>
#include <stddef.h>
#include <string.h>
#include <mbedtls/memory_buffer_alloc.h>
#include <mbedtls/platform.h>
#include <mbedtls/platform_util.h>
#include <psa/crypto.h>

#include "wonder_trade/http.h"
#include "wonder_trade/flash.h"
#include "wonder_trade/seed.h"
#include "wonder_trade/entropy.h"
#include "wonder_trade/entropy_game.h"
#include "wonder_trade/game_adapter.h"
#include "wonder_trade/recovery.h"
#include "wonder_trade/tls.h"
#include "wonder_trade_config.h"

/* The trade animation images are the journal's whole Pokémon images. */
typedef char WtImageSizeCheck[sizeof(((WtJournalEntry *)0)->original) == WT_GAME_IMAGE_SIZE
    && sizeof(((WtJournalEntry *)0)->destinationAfter) == WT_GAME_IMAGE_SIZE ? 1 : -1];

#ifndef WT_DWC_SKIP_NET_CHECK
#define WT_DWC_SKIP_NET_CHECK(config) ((config).option.skipNetCheck = TRUE)
#endif

#define WT_ACK "DSWT_ACK_V1\n"
enum { WT_NETWORK_READ_CUSTOM = 8, WT_NETWORK_CUSTOM_OFF, WT_NETWORK_CUSTOM_ON, WT_NETWORK_RELEASE };
#define WT_NETWORK_HEAP_SIZE 0x20000
#define WT_STACK_SIZE 0x8000
/* The SDK's guard words at both ends of a thread stack: the top one and the
 * bottom one, which TwlSDK keeps 8 bytes before the bottom. */
#ifndef WT_STACK_GUARD_BYTES
#define WT_STACK_GUARD_BYTES (2 * sizeof(u32))
#endif

enum WonderTradeTransportPhase {
    WT_TRANSPORT_CONNECTING,
    WT_TRANSPORT_REQUEST,
    WT_TRANSPORT_SAVING,
    WT_TRANSPORT_DRAINING,
};

/* An open keep-alive connection outlives its action: the fields before thread
 * stay with it, and the rest is cleared for the next action. */
typedef struct WonderTradeTransport {
    WtTls tls;
    unsigned char arena[WT_TLS_HEAP_SIZE];
    int socket;
    BOOL tlsOpened;
    OSThread thread;
    WtSeed seed;
    WtEngine engine;
    WtGame *game;
    BOOL trading;
    int slot;
    unsigned action;
    WtNetworkFriend roomCommand;
    BOOL completed, returned, rejected, waiting, superseded, needsEntropy, hasReceived, refused, held;
    unsigned char refusal; /* Why the server refused or returned the offer, if it said. */
    WtReceivedPokemon received;
    unsigned tradePhase;
    unsigned char customPreference;
    BOOL canLeave;
    WtFlashAccess flash;
    WtHttpExchange http;
    WtWireReply reply;
    unsigned char request[WT_WIRE_REQUEST_MAX];
    size_t requestSize;
    unsigned char stack[WT_STACK_SIZE + 8];
    volatile BOOL cancel;
    volatile int phase;
    BOOL visitSupported, keep;
    volatile int result;
    u32 handshakeMs;
    u32 peakBytes;
    OSTick deadline;
    OSTick lastProgress;
} WonderTradeTransport;

static NNSFndHeapHandle sNetworkHeap;
static WonderTradeTransport *sTransport;

static void *WonderTradeNetwork_Alloc(DWCAllocType type, u32 size, int alignment)
{
    OSIntrMode interrupts = OS_DisableInterrupts();
    void *pointer = NNS_FndAllocFromExpHeapEx(sNetworkHeap, size, alignment);
    OS_RestoreInterrupts(interrupts);
    return pointer;
}

static void WonderTradeNetwork_Free(DWCAllocType type, void *pointer, u32 size)
{
    if (pointer != NULL) {
        OSIntrMode interrupts = OS_DisableInterrupts();
        NNS_FndFreeToExpHeap(sNetworkHeap, pointer);
        OS_RestoreInterrupts(interrupts);
    }
}

static void *WonderTradeNetwork_AccessPointAlloc(u32 type, s32 size)
{
    return DWC_Alloc((DWCAllocType)type, size);
}

static void WonderTradeNetwork_AccessPointFree(u32 type, void *pointer, s32 size)
{
    DWC_Free((DWCAllocType)type, pointer, size);
}

static int WonderTradeNetwork_ReadSeed(unsigned char *seed, size_t size)
{
    int result = WtSeed_Read(sTransport->trading ? &sTransport->engine.journal : &sTransport->seed, seed, size);
    if (result > 0 && WonderTradeEntropy_Mix(seed, size) != 0) return -1;
    return result;
}

static int WonderTradeNetwork_WriteSeed(unsigned char *seed, size_t size)
{
    return WtSeed_Write(sTransport->trading ? &sTransport->engine.journal : &sTransport->seed, seed, size);
}

static BOOL WonderTradeNetwork_Continue(WonderTradeTransport *transport)
{
    OSTick now = OS_GetTick();
    return !transport->cancel && now < transport->deadline
        && now - transport->lastProgress < OS_SecondsToTicks(5);
}

static int WonderTradeNetwork_Send(void *arg, const unsigned char *buffer, size_t size)
{
    WonderTradeTransport *transport = arg;
    int result;
    if (!WonderTradeNetwork_Continue(transport)) {
        return MBEDTLS_ERR_SSL_TIMEOUT;
    }
    result = SOCL_WriteNoBlock(transport->socket, buffer, size, 0, 0);
    if (result == SOCL_EWOULDBLOCK || result == SOCL_EINPROGRESS) {
        return MBEDTLS_ERR_SSL_WANT_WRITE;
    }
    if (result > 0) {
        transport->lastProgress = OS_GetTick();
    }
    return result < 0 ? MBEDTLS_ERR_SSL_INTERNAL_ERROR : result;
}

static int WonderTradeNetwork_Receive(void *arg, unsigned char *buffer, size_t size)
{
    WonderTradeTransport *transport = arg;
    int result;
    if (!WonderTradeNetwork_Continue(transport)) {
        return MBEDTLS_ERR_SSL_TIMEOUT;
    }
    result = SOCL_ReadNoBlock(transport->socket, buffer, size, NULL, NULL);
    if (result == SOCL_EWOULDBLOCK || result == SOCL_EINPROGRESS) {
        return MBEDTLS_ERR_SSL_WANT_READ;
    }
    if (result > 0) {
        transport->lastProgress = OS_GetTick();
    }
    return result < 0 ? MBEDTLS_ERR_SSL_INTERNAL_ERROR : result;
}

static BOOL WonderTradeNetwork_Wait(WonderTradeTransport *transport, int result)
{
    if ((result != MBEDTLS_ERR_SSL_WANT_READ && result != MBEDTLS_ERR_SSL_WANT_WRITE)
        || !WonderTradeNetwork_Continue(transport)) {
        return FALSE;
    }
    OS_Sleep(1);
    return TRUE;
}

static int WonderTradeNetwork_WriteHttp(void *arg, const unsigned char *bytes, size_t size)
{
    return WtTls_Write(&((WonderTradeTransport *)arg)->tls, bytes, size);
}

static int WonderTradeNetwork_ReadHttp(void *arg, unsigned char *bytes, size_t size)
{
    return WtTls_Read(&((WonderTradeTransport *)arg)->tls, bytes, size);
}

static int WonderTradeNetwork_WaitHttp(void *arg, int result)
{
    return WonderTradeNetwork_Wait(arg, result);
}

static int WonderTradeNetwork_Random(void *arg, unsigned char *bytes, size_t size)
{
    (void)arg;
    return psa_generate_random(bytes, size) == PSA_SUCCESS ? 0 : -1;
}

static int WonderTradeNetwork_Inventory(void *arg, enum WtInventoryStep step, WtJournalEntry *entry, unsigned slot)
{
    WonderTradeTransport *transport = arg;
    int phase = transport->phase;
    int result;
    transport->phase = WT_TRANSPORT_SAVING;
    result = WtGame_Inventory(transport->game, step, entry, slot);
    transport->phase = phase;
    return result;
}

static int WonderTradeNetwork_CanHold(void *arg, const unsigned char pokemon[WT_POKEMON_SIZE])
{
    WonderTradeTransport *transport = arg;
    return WtGame_CanHold(transport->game, pokemon);
}

static void WonderTradeNetwork_DrainSocket(WonderTradeTransport *transport)
{
    if (transport->socket > 0) {
        SOCL_Close(transport->socket);
        while (!SOCL_IsClosed(transport->socket)) {
            SOCLi_TrashSocket(); OS_Sleep(1);
        }
        transport->socket = -1;
    }
}

static void WonderTradeNetwork_CloseConnection(WonderTradeTransport *transport)
{
    if (transport->tlsOpened) {
        WtTls_Close(&transport->tls);
        transport->tlsOpened = FALSE;
    }
    WonderTradeNetwork_DrainSocket(transport);
}

static int WonderTradeNetwork_OpenConnection(WonderTradeTransport *transport)
{
    static const unsigned char pins[2][32] = WONDER_TRADE_PINS;
    int result;
    OSTick start = OS_GetTick();
    transport->deadline = start + OS_SecondsToTicks(30);
    transport->lastProgress = start;
    transport->phase = WT_TRANSPORT_CONNECTING;
    transport->socket = SOCL_TcpSocket();
    if (transport->socket <= 0) return -11;
    SOCL_SetNoBlock(transport->socket);
    do {
        result = SOCL_Connect(transport->socket, WONDER_TRADE_PORT, WONDER_TRADE_IPV4);
        if (result != SOCL_EINPROGRESS && result != SOCL_EALREADY) break;
        OS_Sleep(1);
    } while (!transport->cancel && OS_GetTick() < transport->deadline);
    if (result != 0 || transport->cancel) return transport->cancel ? -15 : result;
    transport->tlsOpened = TRUE;
    result = WtTls_Open(&transport->tls, WONDER_TRADE_HOSTNAME, pins, transport,
        WonderTradeNetwork_Send, WonderTradeNetwork_Receive);
    transport->lastProgress = OS_GetTick();
    if (result != 0) return result;
    do { result = WtTls_Handshake(&transport->tls); } while (WonderTradeNetwork_Wait(transport, result));
    if (result != 0 || !WonderTradeNetwork_Continue(transport)) {
        return result == 0 ? MBEDTLS_ERR_SSL_TIMEOUT : result;
    }
    transport->handshakeMs = OS_TicksToMilliSeconds(OS_GetTick() - start);
    return 0;
}

static int WonderTradeNetwork_OneExchange(WonderTradeTransport *transport)
{
    WtHttpIO io = { transport, WonderTradeNetwork_WriteHttp, WonderTradeNetwork_ReadHttp, WonderTradeNetwork_WaitHttp };
    int result;
    BOOL replayed = FALSE;
    for (;;) {
        BOOL requestedVisit = transport->trading && transport->visitSupported;
        if (!transport->tlsOpened) {
            result = WonderTradeNetwork_OpenConnection(transport);
            if (result != 0) goto done;
        }
        transport->lastProgress = OS_GetTick();
        transport->deadline = transport->lastProgress + OS_SecondsToTicks(15);
        transport->phase = WT_TRANSPORT_REQUEST;
        if (WtHttp_ExchangeVisit(&transport->http, io, WONDER_TRADE_AUTHORITY,
                transport->requestSize ? transport->request : NULL, transport->requestSize, requestedVisit) == 0) break;
        WonderTradeNetwork_CloseConnection(transport);
        /* A gateway closes a kept connection once it has been idle too long.
         * Replay these exact bytes once, on a fresh authenticated connection
         * that asks to stay open; a close-only gateway's reply closes it. */
        if (!requestedVisit || replayed || transport->cancel) { result = -12; goto done; }
        replayed = TRUE;
    }
    if (transport->requestSize) {
        result = WtWire_Decode(transport->request, transport->requestSize,
            transport->http.body, transport->http.bodySize, WtFlash_Hash, &transport->reply) == 0 ? 0 : -18;
        if (result == 0 && transport->trading) {
            if (transport->request[WT_WIRE_REQUEST_OPERATION] != WT_OP_FRIEND)
                result = WtEngine_Reply(&transport->engine, transport->http.body, transport->http.bodySize);
            if (result >= 0) transport->visitSupported = transport->http.response.visitSupported;
        }
    } else {
        result = transport->http.bodySize == sizeof(WT_ACK) - 1
            && memcmp(transport->http.body, WT_ACK, sizeof(WT_ACK) - 1) == 0 ? 0 : -14;
    }
done:
    if (result < 0 || !transport->visitSupported || !transport->http.response.keepAlive)
        WonderTradeNetwork_CloseConnection(transport);
    mbedtls_platform_zeroize(transport->request, sizeof(transport->request));
    mbedtls_platform_zeroize(&transport->http, sizeof(transport->http));
    return result;
}

static int WonderTradeNetwork_PrepareJournal(WonderTradeTransport *transport, WtJournalIO journal)
{
    unsigned char seed[32];
    int entropy, result = WtJournal_Open(&transport->seed, journal);
    if (result == WT_JOURNAL_ERROR_UNKNOWN && !transport->flash.error) {
        entropy = WonderTradeEntropy_Seed(seed);
        if (entropy < 0) result = -1;
        else result = WtJournal_Initialize(&transport->seed, journal, entropy == WT_ENTROPY_WAIT ? NULL : seed);
        mbedtls_platform_zeroize(seed, sizeof(seed));
    }
    WtJournal_Close(&transport->seed);
    return result;
}

static int WonderTradeNetwork_RoomCommand(WonderTradeTransport *transport)
{
    WtEngine *engine = &transport->engine;
    const WtNetworkFriend *friend = &transport->roomCommand;
    WtWireRequest command;
    unsigned char frame[WT_WIRE_REQUEST_MAX];
    size_t size;
    int result;
    memset(&command, 0, sizeof(command));
    command.operation = WT_OP_FRIEND;
    command.counter = friend->counter;
    command.body.room.action = friend->action;
    memcpy(command.body.room.code, friend->code, sizeof(command.body.room.code));
    if (friend->action == WT_FRIEND_CREATE || friend->action == WT_FRIEND_JOIN) {
        command.body.room.allowCustom = engine->depositAllowCustom;
        memcpy(command.body.room.trainer, friend->trainer, sizeof(command.body.room.trainer));
    }
    if (friend->action == WT_FRIEND_OFFER) {
        WtJournalEntry preview = {0};
        if (WonderTradeNetwork_Inventory(transport, WT_INVENTORY_PREPARE_REMOVE, &preview, friend->slot) != 0)
            return -32;
        command.body.room.slot = friend->slot;
        command.body.room.level = friend->level;
        memcpy(command.body.room.pokemon, preview.outgoing, sizeof(command.body.room.pokemon));
    }
    if (WonderTradeNetwork_Random(transport, command.requestID, sizeof(command.requestID)) != 0) return -31;
    memcpy(command.saveID, engine->entry.saveID, sizeof(command.saveID));
    memcpy(command.credential, engine->entry.credential, sizeof(command.credential));
    result = WtWire_Encode(&command, WtFlash_Hash, frame, sizeof(frame), &size);
    mbedtls_platform_zeroize(&command, sizeof(command));
    if (result != 0) return -18;
    for (unsigned attempt = 0; !transport->cancel; ++attempt) {
        memcpy(transport->request, frame, size);
        transport->requestSize = size;
        result = WonderTradeNetwork_OneExchange(transport);
        if (result < 0 || transport->reply.result != WT_RESULT_PROCESSING) break;
        if (attempt == WT_ENGINE_PROCESSING_RETRIES) {
            result = -100 - WT_RESULT_PROCESSING;
            break;
        }
        transport->phase = WT_TRANSPORT_SAVING;
        for (unsigned tick = 0; tick < WT_ENGINE_PROCESSING_WAIT_MS / 50 && !transport->cancel; ++tick) OS_Sleep(50);
    }
    mbedtls_platform_zeroize(frame, sizeof(frame));
    return transport->cancel ? -15 : result;
}

static int WonderTradeNetwork_RunTrade(WonderTradeTransport *transport)
{
    WtJournalIO journal = { &transport->flash, WtFlash_ReadBank, WtFlash_WriteBank, WtFlash_Hash };
    WtEngineIO inventory = { transport, WonderTradeNetwork_Random, WonderTradeNetwork_Inventory, WonderTradeNetwork_CanHold };
    WtEngine *engine = &transport->engine;
    unsigned count, operation, wireResult, processing = 0, tick;
    int result = -1;
    int prepared;
    if (transport->action == WT_NETWORK_READ_CUSTOM) {
        transport->canLeave = WtRecovery_CanWrite();
        if (WtJournal_Open(&transport->seed, journal) == 0 && WtJournal_Read(&transport->seed, &engine->entry) == 0) {
            transport->tradePhase = engine->entry.phase;
            transport->customPreference = engine->entry.customPreference;
        }
        return 0;
    }
    prepared = WonderTradeNetwork_PrepareJournal(transport, journal);
    if (prepared == WT_JOURNAL_NEEDS_SEED) {
        /* Only fresh proof of two unused banks reaches this local wait state. */
        transport->needsEntropy = TRUE; transport->canLeave = TRUE;
        return 0;
    }
    if (prepared != 0 || WtEngine_Open(engine, journal, inventory) != 0) {
        /* Re-read both banks: only verified pre-enrollment data may leave. */
        transport->canLeave = WtRecovery_Check(journal) == 0;
        return -30;
    }
    WtRecovery_Block();
    engine->depositAllowCustom = engine->entry.customPreference == WT_CUSTOM_ON;
    if (transport->action == WT_NETWORK_CUSTOM_OFF || transport->action == WT_NETWORK_CUSTOM_ON) {
        transport->phase = WT_TRANSPORT_SAVING;
        result = WtEngine_SetCustomPreference(engine,
            transport->action == WT_NETWORK_CUSTOM_ON ? WT_CUSTOM_ON : WT_CUSTOM_OFF);
        goto finished;
    }
    for (count = 0; count < 24 && !transport->cancel; ++count) {
        /* TLS teardown releases PSA; initialize it before the next nonce.
         * Its NV-seed update uses this same active engine journal handle. */
        if (psa_crypto_init() != PSA_SUCCESS) { result = -31; break; }
        if (WtJournal_Read(&engine->journal, &engine->entry) != 0) { result = -30; break; }
        if (engine->entry.phase == WT_JOURNAL_EMPTY && WtEngine_Enroll(engine, WtGame_EnrollVariant()) != 0) { result = -30; break; }
        /* A restored superseded copy stays fenced behind the other copy's history. */
        if (transport->superseded && engine->entry.phase == WT_JOURNAL_IDLE) { result = 0; break; }
        if (engine->entry.phase == WT_JOURNAL_IDLE && engine->synchronized) {
            if (transport->roomCommand.action && transport->roomCommand.action != WT_NETWORK_CONFIRM_FRIEND) {
                result = WonderTradeNetwork_RoomCommand(transport);
                break;
            }
            if (transport->slot < 0) { result = 0; break; }
            if (transport->roomCommand.action)
                memcpy(engine->friendCode, transport->roomCommand.code, sizeof(engine->friendCode));
            transport->phase = WT_TRANSPORT_SAVING;
            result = WtGame_Checkpoint(transport->game);
            transport->phase = WT_TRANSPORT_CONNECTING;
            if (transport->cancel) { result = -15; break; }
            /* A failed save checkpoint reports its step as -32xx for support. */
            if (result != 0) { result = -3200 + (result < -99 ? -99 : result); break; }
            if (WtEngine_Deposit(engine, transport->slot) != 0) { result = -32; break; }
            transport->slot = -1;
        }
        operation = transport->action;
        if (engine->entry.deliveryKind == WT_DELIVERY_RETURN) operation = WT_OP_COLLECT;
        if (engine->lastResult == WT_RESULT_ILLEGAL_POKEMON
            || (engine->entry.phase == WT_JOURNAL_SUBMIT_READY && engine->lastResult == WT_RESULT_COUNTER_MISMATCH)
            || (engine->entry.requestLength && engine->entry.request[5] == WT_OP_CANCEL
                && (engine->lastResult == WT_RESULT_CONFLICT || engine->lastResult == WT_RESULT_NOT_FOUND))) operation = WT_OP_RECONCILE;
        if (operation == WT_OP_CANCEL && engine->entry.deliveryKind == WT_DELIVERY_MATCH) operation = WT_OP_COLLECT;
        result = WtEngine_Request(engine, operation);
        if (result != 0) { result = result < 0 ? -30 : 0; break; }
        transport->requestSize = engine->frameSize;
        memcpy(transport->request, engine->frame, engine->frameSize);
        operation = transport->request[5];
        if (operation == WT_OP_ACKNOWLEDGE) {
            transport->returned = engine->entry.deliveryKind == WT_DELIVERY_RETURN;
            /* The ACK retires this journal entry, so read what was saved first. */
            transport->hasReceived = WtGame_Received(&engine->entry, &transport->received) == 0;
            if (transport->hasReceived) {
                memcpy(transport->received.sent, engine->entry.original, sizeof(transport->received.sent));
                memcpy(transport->received.image, engine->entry.destinationAfter, sizeof(transport->received.image));
            }
        }
        result = WonderTradeNetwork_OneExchange(transport);
        if (result < 0) break;
        /* Nothing was recorded; the trade stays QUEUED for a later Collect. */
        if (engine->refused) { transport->refused = TRUE; result = 0; break; }
        wireResult = transport->reply.result;
        if (wireResult == WT_RESULT_PROCESSING && processing < WT_ENGINE_PROCESSING_RETRIES) {
            /* The server keeps this request's outcome until its backup covers it. Nothing
             * changed here, so resending the saved request cannot add an operation. */
            ++processing; --count;
            /* This phase also refreshes the main thread's deadline, as a save does. */
            transport->phase = WT_TRANSPORT_SAVING;
            for (tick = 0; tick < WT_ENGINE_PROCESSING_WAIT_MS / 50 && !transport->cancel; ++tick) OS_Sleep(50);
            transport->phase = WT_TRANSPORT_CONNECTING;
            continue;
        }
        if (wireResult == WT_RESULT_ILLEGAL_POKEMON) transport->rejected = TRUE;
        if (transport->reply.refusal) transport->refusal = transport->reply.refusal;
        if (operation == WT_OP_SUBMIT && wireResult == WT_RESULT_COUNTER_MISMATCH && !engine->blocked) {
            transport->superseded = TRUE; continue;
        }
        if (operation == WT_OP_ACKNOWLEDGE && wireResult == WT_RESULT_OK) {
            transport->completed = TRUE;
            /* Finish here: a failure on any follow-up must not hide what was just received. */
            if (transport->slot < 0 && engine->entry.phase == WT_JOURNAL_IDLE) { result = 0; break; }
        }
        /* Collect reports CONFLICT only while the offer is still queued; the journal stays QUEUED. */
        if (operation == WT_OP_COLLECT && wireResult == WT_RESULT_CONFLICT) { transport->waiting = TRUE; result = 0; break; }
        if (wireResult != WT_RESULT_OK && wireResult != WT_RESULT_ILLEGAL_POKEMON
            && !(operation == WT_OP_CANCEL && (wireResult == WT_RESULT_CONFLICT || wireResult == WT_RESULT_NOT_FOUND))) {
            result = -100 - wireResult; break;
        }
        if (operation == WT_OP_STATUS) { result = 0; break; }
    }
    if (count == 24) result = -33;
    /* An older copy of this save: the server has history this journal never
     * made, so it may never trade again. Nothing was written, so it may leave
     * on the same proof as an ordinary visit. */
finished:
    if (engine->rolledBack) result = WT_NET_ERROR_ROLLED_BACK;
    /* The server has never seen this save: registered with another server. */
    if (engine->unknownSave) result = WT_NET_ERROR_UNKNOWN_SAVE;
    transport->tradePhase = engine->entry.phase;
    transport->held = engine->held && engine->entry.phase == WT_JOURNAL_RECEIVED;
    transport->customPreference = engine->entry.customPreference;
    transport->phase = WT_TRANSPORT_SAVING;
    transport->canLeave = (!engine->blocked || engine->rolledBack || engine->unknownSave)
        && WtGame_CanLeave(transport->game, &engine->entry);
    /* The main thread also checks the worker stack before opening gameplay. */
    WtRecovery_Block();
    return result;
}

static void WonderTradeNetwork_Worker(void *arg)
{
    WonderTradeTransport *transport = arg;
    size_t blocks, peak;
    int result = -1;
    sTransport = transport;
    /* A kept connection's session, and PSA's keys for it, live in this arena. */
    if (!transport->tlsOpened) mbedtls_memory_buffer_alloc_init(transport->arena, sizeof(transport->arena));
    mbedtls_platform_set_nv_seed(WonderTradeNetwork_ReadSeed, WonderTradeNetwork_WriteSeed);
    if (transport->action == WT_NETWORK_RELEASE) {
        result = 0;
    } else if (transport->trading) {
        result = WonderTradeNetwork_RunTrade(transport);
    } else {
        if (transport->requestSize && WtWire_CheckRequest(transport->request, transport->requestSize, WtFlash_Hash) != 0) result = -18;
        else {
            result = transport->requestSize
                ? WtSeed_OpenRecovery(&transport->seed, &transport->flash, WtFlash_ReadBank, WtFlash_WriteBank)
                : WtSeed_Open(&transport->seed, &transport->flash, WtFlash_ReadBank, WtFlash_WriteBank);
            if (result == 0 && transport->requestSize && !WtSeed_RequestMatches(&transport->seed, transport->request, transport->requestSize)) result = -18;
            if (result == 0 && !transport->cancel) result = WonderTradeNetwork_OneExchange(transport);
        }
    }
    transport->result = transport->flash.error ? transport->flash.error : result;
    transport->phase = WT_TRANSPORT_DRAINING;
    mbedtls_memory_buffer_alloc_max_get(&peak, &blocks); transport->peakBytes = peak;
    /* The exchange left the connection open only if the gateway keeps it alive. */
    transport->keep = transport->tlsOpened && transport->result == 0 && !transport->cancel
        && transport->action != WT_NETWORK_RELEASE;
    if (!transport->keep) {
        WonderTradeNetwork_CloseConnection(transport);
        mbedtls_psa_crypto_free();
        mbedtls_memory_buffer_alloc_free();
        mbedtls_platform_zeroize(transport->arena, sizeof(transport->arena));
    }
    WtEngine_Close(&transport->engine);
    mbedtls_platform_zeroize(&transport->seed, sizeof(transport->seed));
    if (transport->cancel) transport->result = -15;
    sTransport = NULL;
}

static BOOL WonderTradeNetwork_FinishWorker(WonderTradeNetwork *network)
{
    WonderTradeTransport *transport = network->transport;
    const unsigned char *stack;
    u32 size;
    u32 unused;
    if (transport == NULL) {
        return TRUE;
    }
    if (!OS_IsThreadTerminated(&transport->thread)) {
        return FALSE;
    }
    OS_JoinThread(&transport->thread);
    network->error = transport->result;
    if (network->timedOut) {
        network->error = -6;
    } else if (transport->cancel) {
        network->error = -15;
    }
    network->handshakeMs = transport->handshakeMs;
    network->visitSupported = transport->visitSupported;
    network->tlsPeakBytes = transport->peakBytes;
    stack = (const unsigned char *)(transport->thread.stackTop + sizeof(u32));
    size = transport->thread.stackBottom - transport->thread.stackTop - WT_STACK_GUARD_BYTES;
    for (unused = 0; unused < size && stack[unused] == 0xa5; unused++) {
        (void)0;
    }
    network->stackBytes = size - unused;
    if (unused < 256 || OS_GetStackStatus(&transport->thread) != OS_STACK_NO_ERROR) {
        network->error = -16;
        transport->canLeave = FALSE;
    }
    if (transport->trading) {
        network->tradePhase = transport->tradePhase; network->canLeave = transport->canLeave;
        network->customPreference = transport->customPreference;
        network->completed = transport->completed; network->returned = transport->returned; network->rejected = transport->rejected;
        network->waiting = transport->waiting; network->superseded = transport->superseded;
        network->refused = transport->refused; network->refusal = transport->refusal; network->held = transport->held;
        network->needsEntropy = transport->needsEntropy;
        network->hasReceived = transport->hasReceived; network->received = transport->received;
        if (network->canLeave) WtRecovery_Allow(network->tradePhase);
        else WtRecovery_Block();
    }
    if (network->error == 0 && transport->requestSize) network->reply = transport->reply;
    network->transport = NULL;
    if (transport->keep) {
        mbedtls_platform_zeroize(&transport->thread, sizeof(*transport) - offsetof(WonderTradeTransport, thread));
        network->idle = transport;
        return TRUE;
    }
    mbedtls_platform_zeroize(transport, sizeof(*transport));
    WtGame_Free(network->game, transport);
    return TRUE;
}

static void WonderTradeNetwork_StartWorker(WonderTradeNetwork *network, WonderTradeTransport *transport)
{
    void *stackTop = (void *)(((u32)transport->stack + WT_STACK_SIZE) & ~7);
    network->transport = transport;
    OS_CreateThread(&transport->thread, WonderTradeNetwork_Worker, transport,
        stackTop, WT_STACK_SIZE - 8, OS_GetThreadPriority(OS_GetCurrentThread()) + 1);
    /* Creation clears the interior and writes SDK guards; preserve those guards. */
    memset((void *)(transport->thread.stackTop + sizeof(u32)), 0xa5,
        transport->thread.stackBottom - transport->thread.stackTop - WT_STACK_GUARD_BYTES);
    OS_WakeupThreadDirect(&transport->thread);
}

/* Closes a kept connection on a worker: closing a socket waits on the SDK. */
static void WonderTradeNetwork_Release(WonderTradeNetwork *network)
{
    WonderTradeTransport *transport = network->idle;
    network->idle = NULL;
    transport->action = WT_NETWORK_RELEASE;
    WonderTradeNetwork_StartWorker(network, transport);
}

static void WonderTradeNetwork_Disconnect(WonderTradeNetwork *network)
{
    if (network->accessPointStarted && WCM_GetPhase() == WCM_PHASE_DCF) {
        int result = WCM_DisconnectAsync();
        /* REJECT leaves DCF intact: retry on the next frame, without blocking. */
        if (result == WCM_RESULT_FAILURE || result == WCM_RESULT_FATAL_ERROR) {
            network->error = -17;
        }
    }
}

static void WonderTradeNetwork_StartWireless(WonderTradeNetwork *network)
{
    WtGame *game = network->game;
    network->wirelessStarted = TRUE;
    network->heapBuffer = WtGame_Alloc(game, WT_NETWORK_HEAP_SIZE + 32);
    network->heap = NNS_FndCreateExpHeap((void *)(((u32)network->heapBuffer + 31) & ~31), WT_NETWORK_HEAP_SIZE);
    sNetworkHeap = network->heap;
    WtGame_WirelessStart();
    network->state = WT_NET_STARTING;
    network->deadline = OS_GetTick() + OS_SecondsToTicks(30);
}

static BOOL WonderTradeNetwork_BeginRequest(WonderTradeNetwork *network, const unsigned char *frame, size_t size, BOOL trading, int slot, unsigned action, const WtNetworkFriend *friend)
{
    WonderTradeTransport *transport;
    mbedtls_platform_zeroize(&network->reply, sizeof(network->reply));
    /* A rejected call must not orphan or replace an already running worker. */
    if (network->transport != NULL || network->state == WT_NET_CLOSING || network->state == WT_NET_CLOSED) return FALSE;
    if ((action < WT_NETWORK_READ_CUSTOM && (!network->accessPointStarted || WCM_GetPhase() != WCM_PHASE_DCF))
        || ((frame == NULL) != (size == 0)) || size > WT_WIRE_REQUEST_MAX) {
        network->error = -2;
        network->state = WT_NET_ERROR;
        return FALSE;
    }
    transport = network->idle;
    network->idle = NULL;
    if (transport == NULL) {
        transport = WtGame_Alloc(network->game, sizeof(*transport));
        if (transport == NULL) {
            network->error = -1;
            network->state = WT_NET_ERROR;
            return FALSE;
        }
        memset(transport, 0, sizeof(*transport));
        transport->socket = -1;
    }
    transport->requestSize = size;
    transport->trading = trading; transport->game = network->game;
    transport->visitSupported = network->visitSupported;
    transport->slot = slot;
    transport->action = action;
    if (friend) transport->roomCommand = *friend;
    if (trading) network->canLeave = FALSE;
    if (size) memcpy(transport->request, frame, size);
    network->error = 0;
    network->lastUpdate = OS_GetTick();
    network->deadline = network->lastUpdate + OS_SecondsToTicks(trading ? 180 : 30);
    network->requestStarted = FALSE;
    network->timedOut = FALSE;
    network->needsEntropy = FALSE;
    network->maxFrameMs = 0;
    network->state = size || trading ? WT_NET_EXCHANGING : WT_NET_PINGING;
    WonderTradeNetwork_StartWorker(network, transport);
    return TRUE;
}

void WonderTradeNetwork_Start(WonderTradeNetwork *network, WtGame *game)
{
    memset(network, 0, sizeof(*network));
    network->game = game;
    /* Ask to keep the first connection open; a gateway that refuses gets the
     * same request again on a new connection in close mode. */
    network->visitSupported = TRUE;
    network->canLeave = WtRecovery_CanWrite();
    WonderTradeNetwork_BeginRequest(network, NULL, 0, TRUE, -1, WT_NETWORK_READ_CUSTOM, NULL);
}

void WonderTradeNetwork_Ping(WonderTradeNetwork *network)
{
    WonderTradeNetwork_BeginRequest(network, NULL, 0, FALSE, -1, 0, NULL);
}

BOOL WonderTradeNetwork_Exchange(WonderTradeNetwork *network, const unsigned char *frame, size_t size)
{
    if (!frame || size == 0) {
        mbedtls_platform_zeroize(&network->reply, sizeof(network->reply));
        return FALSE;
    }
    return WonderTradeNetwork_BeginRequest(network, frame, size, FALSE, -1, 0, NULL);
}

BOOL WonderTradeNetwork_Trade(WonderTradeNetwork *network, int slot)
{
    return WonderTradeNetwork_BeginRequest(network, NULL, 0, TRUE, slot, 0, NULL);
}

BOOL WonderTradeNetwork_Friend(WonderTradeNetwork *network, const WtNetworkFriend *friend)
{
    if (!friend || friend->action < WT_FRIEND_CREATE || friend->action > WT_NETWORK_CONFIRM_FRIEND) return FALSE;
    if (friend->action == WT_NETWORK_CONFIRM_FRIEND) {
        if (friend->slot >= 6) return FALSE;
        for (unsigned i = 0; i < sizeof(friend->code); ++i) {
            unsigned c = friend->code[i];
            if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'f')) return FALSE;
        }
    }
    return WonderTradeNetwork_BeginRequest(network, NULL, 0, TRUE,
        friend->action == WT_NETWORK_CONFIRM_FRIEND ? friend->slot : -1, 0, friend);
}

BOOL WonderTradeNetwork_SetCustom(WonderTradeNetwork *network, BOOL allow)
{
    return WonderTradeNetwork_BeginRequest(network, NULL, 0, TRUE, -1,
        allow ? WT_NETWORK_CUSTOM_ON : WT_NETWORK_CUSTOM_OFF, NULL);
}

BOOL WonderTradeNetwork_Collect(WonderTradeNetwork *network, BOOL cancel)
{
    return WonderTradeNetwork_BeginRequest(network, NULL, 0, TRUE, -1, cancel ? WT_OP_CANCEL : WT_OP_COLLECT, NULL);
}

void WonderTradeNetwork_Close(WonderTradeNetwork *network)
{
    WonderTradeTransport *transport = network->transport;
    mbedtls_platform_zeroize(&network->reply, sizeof(network->reply));
    if (transport != NULL) {
        transport->cancel = TRUE;
    }
    network->state = WT_NET_CLOSING;
}

void WonderTradeNetwork_Update(WonderTradeNetwork *network)
{
    if (network->state == WT_NET_CLOSED) {
        return;
    }
    if (network->state == WT_NET_CLOSING) {
        /* Dropping our AP aborts long SDK ARP/TCP retries; retain all owned memory. */
        WonderTradeNetwork_Disconnect(network);
        if (!WonderTradeNetwork_FinishWorker(network)) {
            return;
        }
        if (network->idle != NULL) {
            WonderTradeNetwork_Release(network);
            return;
        }
        if (!network->wirelessStarted) {
            network->state = WT_NET_CLOSED;
            return;
        }
        if (network->accessPointStarted) {
            if (!DWC_AC_Destroy()) {
                return;
            }
            network->accessPointStarted = FALSE;
        }
        if (!network->driverStopping) {
            if (!WtGame_WirelessReady()) {
                return;
            }
            WtGame_WirelessShutdown();
            network->driverStopping = TRUE;
        }
        if (WtGame_WirelessActive()) {
            return;
        }
        DWC_ClearError();
        DWC_SetMemFunc(NULL, NULL);
        NNS_FndDestroyExpHeap(network->heap);
        WtGame_Free(network->game, network->heapBuffer);
        sNetworkHeap = NULL;
        WtGame_WirelessRelease();
        network->state = WT_NET_CLOSED;
        return;
    }
    if (network->state == WT_NET_STARTING && WtGame_WirelessReady()) {
        DWCACConfig config;
        DWC_SetMemFunc(WonderTradeNetwork_Alloc, WonderTradeNetwork_Free);
        DWC_ClearError();
        memset(&config, 0, sizeof(config));
        config.alloc = WonderTradeNetwork_AccessPointAlloc;
        config.free = WonderTradeNetwork_AccessPointFree;
        config.dmaNo = gWtGameConfig.wifiDma;
        config.powerMode = gWtGameConfig.wifiPowerMode;
        WT_DWC_SKIP_NET_CHECK(config);
        if (!DWC_AC_Create(&config)) {
            network->error = -3;
            network->state = WT_NET_ERROR;
            return;
        }
        network->accessPointStarted = TRUE;
        network->state = WT_NET_CONNECTING;
    }
    if (network->state == WT_NET_CONNECTING) {
        DWC_AC_Process();
        int status = DWC_AC_GetStatus();
        if (status == DWC_AC_STATE_COMPLETE) {
            network->state = WT_NET_READY;
        } else if (status < 0) {
            network->error = status;
            network->state = WT_NET_ERROR;
        }
    }
    if (network->state == WT_NET_PINGING || network->state == WT_NET_EXCHANGING) {
        WonderTradeTransport *transport = network->transport;
        BOOL exchanging = transport->trading || transport->requestSize != 0;
        unsigned action = transport->action;
        OSTick now = OS_GetTick();
        u32 elapsed = OS_TicksToMilliSeconds(now - network->lastUpdate);
        if (elapsed > network->maxFrameMs) {
            network->maxFrameMs = elapsed;
        }
        network->lastUpdate = now;
        if (transport->trading && transport->phase == WT_TRANSPORT_SAVING) {
            network->deadline = now + OS_SecondsToTicks(180);
        }
        if (!transport->trading && transport->phase == WT_TRANSPORT_REQUEST && !network->requestStarted) {
            network->requestStarted = TRUE;
            network->deadline = now + OS_SecondsToTicks(15);
        }
        if (now >= network->deadline) {
            network->timedOut = TRUE;
            transport->cancel = TRUE;
        }
        if (transport->cancel || (transport->phase == WT_TRANSPORT_DRAINING && transport->result != 0)) {
            WonderTradeNetwork_Disconnect(network);
        }
        if (WonderTradeNetwork_FinishWorker(network)) {
            if (network->error != 0) network->state = WT_NET_ERROR;
            else if (action == WT_NETWORK_READ_CUSTOM && network->canLeave && network->customPreference == WT_CUSTOM_UNSET)
                network->state = WT_NET_CUSTOM;
            else if (!network->wirelessStarted && !network->needsEntropy && action >= WT_NETWORK_READ_CUSTOM)
                WonderTradeNetwork_StartWireless(network);
            else network->state = exchanging ? WT_NET_RESPONSE : WT_NET_ACKNOWLEDGED;
        }
    }
    if ((network->state == WT_NET_STARTING || network->state == WT_NET_CONNECTING)
        && OS_GetTick() >= network->deadline) {
        network->error = -6;
        network->state = WT_NET_ERROR;
    }
}
