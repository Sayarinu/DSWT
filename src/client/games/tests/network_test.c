/* The patched games' Wonder Trade transport, network.c, run on the host with
 * the SDK, save, engine, TLS and HTTP layers replaced by fakes. Threads run to
 * completion when woken. Checks how many connections a session opens. */
#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include <dwc.h>
#include <nitroWiFi/socl.h>
#include <nitroWiFi/wcm.h>
#include <nnsys/fnd.h>
#include <mbedtls/platform.h>
#include <psa/crypto.h>

#include "wonder_trade/flash.h"
#include "wonder_trade/entropy_game.h"
#include "wonder_trade/game_adapter.h"
#include "wonder_trade/http.h"
#include "wonder_trade/network.h"
#include "wonder_trade/recovery.h"
#include "wonder_trade/seed.h"
#include "wonder_trade/tls.h"

struct WtGame { int unused; };
static int sRoomTest, sRoomEncoded, sDropRoomReply, sRoomProcessing, sPreviewSlot = -1, sDepositSlot = -1;
static WtWireRequest sRoomRequest;
static unsigned char sDepositCode[WT_WIRE_FRIEND_CODE_SIZE];
const WtGameConfig gWtGameConfig;

static OSTick sTick;
static OSThread sMainThread;
static int sDeferWake;
static OSThread *sDeferredThread;
static int sSocketsOpened, sSocketsClosed, sTlsOpened, sTlsClosed, sExchanges, sKeepAliveRequests;
static int sServerKeepsAlive = 1, sDropNextKeepAlive, sDropKeepAlives;
static unsigned char *sTlsState;

OSIntrMode OS_DisableInterrupts(void) { return 0; }
void OS_RestoreInterrupts(OSIntrMode mode) { (void)mode; }
OSTick OS_GetTick(void) { return ++sTick; }
void OS_Sleep(u32 milliseconds) { sTick += milliseconds * 1000u; }
void OS_CreateThread(OSThread *thread, void (*function)(void *), void *arg, void *stack, u32 size, u32 priority)
{
    (void)priority;
    memset(thread, 0, sizeof(*thread));
    thread->function = function; thread->arg = arg;
    thread->stackBottom = (u32)stack; thread->stackTop = thread->stackBottom - size;
}
void OS_WakeupThreadDirect(OSThread *thread)
{
    if (sDeferWake) {
        sDeferredThread = thread;
        return;
    }
    thread->function(thread->arg);
    thread->terminated = TRUE;
}
BOOL OS_IsThreadTerminated(OSThread *thread) { return thread->terminated; }
void OS_JoinThread(OSThread *thread) { (void)thread; }
u32 OS_GetThreadPriority(OSThread *thread) { (void)thread; return 16; }
OSThread *OS_GetCurrentThread(void) { return &sMainThread; }
int OS_GetStackStatus(OSThread *thread) { (void)thread; return OS_STACK_NO_ERROR; }

void *DWC_Alloc(DWCAllocType type, u32 size) { (void)type; return malloc(size); }
void DWC_Free(DWCAllocType type, void *pointer, u32 size) { (void)type; (void)size; free(pointer); }
void DWC_SetMemFunc(DWCAllocEx alloc, DWCFreeEx release) { (void)alloc; (void)release; }
void DWC_ClearError(void) {}
BOOL DWC_AC_Create(DWCACConfig *config) { (void)config; return TRUE; }
void DWC_AC_Process(void) {}
int DWC_AC_GetStatus(void) { return DWC_AC_STATE_COMPLETE; }
BOOL DWC_AC_Destroy(void) { return TRUE; }
int WCM_GetPhase(void) { return WCM_PHASE_DCF; }
int WCM_DisconnectAsync(void) { return WCM_RESULT_SUCCESS; }

int SOCL_TcpSocket(void) { return ++sSocketsOpened; }
void SOCL_SetNoBlock(int socket) { (void)socket; }
int SOCL_Connect(int socket, u16 port, u32 address) { (void)socket; (void)port; (void)address; return 0; }
int SOCL_WriteNoBlock(int socket, const void *bytes, int size, u16 port, u32 address)
{ (void)socket; (void)bytes; (void)port; (void)address; return size; }
int SOCL_ReadNoBlock(int socket, void *bytes, int size, u16 *port, u32 *address)
{ (void)socket; (void)bytes; (void)size; (void)port; (void)address; return SOCL_EWOULDBLOCK; }
int SOCL_Close(int socket) { (void)socket; ++sSocketsClosed; return 0; }
BOOL SOCL_IsClosed(int socket) { (void)socket; return TRUE; }
void SOCLi_TrashSocket(void) {}

NNSFndHeapHandle NNS_FndCreateExpHeap(void *start, u32 size) { (void)size; return start; }
void NNS_FndDestroyExpHeap(NNSFndHeapHandle heap) { (void)heap; }
void *NNS_FndAllocFromExpHeapEx(NNSFndHeapHandle heap, u32 size, int alignment) { (void)heap; (void)alignment; return malloc(size); }
void NNS_FndFreeToExpHeap(NNSFndHeapHandle heap, void *pointer) { (void)heap; free(pointer); }

void *WtGame_Alloc(WtGame *game, size_t size) { (void)game; return malloc(size); }
void WtGame_Free(WtGame *game, void *pointer) { (void)game; free(pointer); }
void WtGame_WirelessStart(void) {}
int WtGame_WirelessReady(void) { return 1; }
void WtGame_WirelessShutdown(void) {}
int WtGame_WirelessActive(void) { return 0; }
void WtGame_WirelessRelease(void) {}
uint32_t WtGame_EnrollVariant(void) { return 0; }
int WtGame_Inventory(void *game, enum WtInventoryStep step, WtJournalEntry *entry, unsigned slot)
{
    (void)game;
    if (sRoomTest) {
        assert(step == WT_INVENTORY_PREPARE_REMOVE);
        sPreviewSlot = slot;
        entry->outgoing[0] = 0x5a;
    }
    return 0;
}
int WtGame_Checkpoint(WtGame *game) { (void)game; return 0; }
int WtGame_CanLeave(WtGame *game, const WtJournalEntry *entry) { (void)game; (void)entry; return 1; }
int WtGame_CanHold(void *game, const unsigned char pokemon[WT_POKEMON_SIZE]) { (void)game; (void)pokemon; return 1; }
int WtGame_Received(const WtJournalEntry *entry, WtReceivedPokemon *received) { (void)entry; (void)received; return -1; }

int WtRecovery_CanWrite(void) { return 1; }
void WtRecovery_Block(void) {}
void WtRecovery_Allow(unsigned phase) { (void)phase; }
int WtRecovery_Check(WtJournalIO io) { (void)io; return 0; }
int WonderTradeEntropy_Seed(unsigned char seed[32]) { memset(seed, 7, 32); return 0; }
int WonderTradeEntropy_Mix(unsigned char *seed, size_t size) { (void)seed; (void)size; return 0; }
int WtFlash_ReadBank(void *flash, int bank, unsigned char record[WT_JOURNAL_RECORD_SIZE])
{ (void)flash; (void)bank; (void)record; return 0; }
int WtFlash_WriteBank(void *flash, int bank, const unsigned char record[WT_JOURNAL_RECORD_SIZE])
{ (void)flash; (void)bank; (void)record; return 0; }
int WtFlash_Hash(const unsigned char *bytes, size_t size, unsigned char digest[32])
{ (void)bytes; (void)size; memset(digest, 0, 32); return 0; }

int WtSeed_Open(WtSeed *store, void *arg, WtSeedReadBank read, WtSeedWriteBank write)
{ (void)store; (void)arg; (void)read; (void)write; return 0; }
int WtSeed_OpenRecovery(WtSeed *store, void *arg, WtSeedReadBank read, WtSeedWriteBank write)
{ (void)store; (void)arg; (void)read; (void)write; return 0; }
int WtSeed_RequestMatches(WtSeed *store, const unsigned char *frame, size_t size) { (void)store; (void)frame; (void)size; return 1; }
int WtSeed_Read(WtSeed *store, unsigned char *seed, size_t size) { (void)store; memset(seed, 3, size); return (int)size; }
int WtSeed_Write(WtSeed *store, const unsigned char *seed, size_t size) { (void)store; (void)seed; return (int)size; }
int WtJournal_Open(WtJournal *journal, WtJournalIO io) { (void)journal; (void)io; return 0; }
int WtJournal_Initialize(WtJournal *journal, WtJournalIO io, const unsigned char *seed) { (void)journal; (void)io; (void)seed; return 0; }
int WtJournal_Read(const WtJournal *journal, WtJournalEntry *entry)
{
    (void)journal;
    memset(entry, 0, sizeof(*entry));
    entry->phase = WT_JOURNAL_IDLE;
    entry->customPreference = WT_CUSTOM_OFF;
    return 0;
}
void WtJournal_Close(WtJournal *journal) { (void)journal; }

int WtEngine_Open(WtEngine *engine, WtJournalIO journal, WtEngineIO io)
{ memset(engine, 0, sizeof(*engine)); (void)journal; engine->io = io; return 0; }
void WtEngine_Close(WtEngine *engine) { (void)engine; }
int WtEngine_Enroll(WtEngine *engine, uint32_t build) { (void)engine; (void)build; return 0; }
int WtEngine_Deposit(WtEngine *engine, unsigned slot)
{
    sDepositSlot = slot;
    memcpy(sDepositCode, engine->friendCode, sizeof(sDepositCode));
    return 0;
}
int WtEngine_SetCustomPreference(WtEngine *engine, enum WtCustomPreference preference) { (void)engine; (void)preference; return 0; }
/* Set to make the next trade action find a collected delivery the save
 * already holds, as Resume reports it: RECEIVED, held, nothing to send. */
static int sHeldDelivery;

/* A room visit reconciles the save before doing any room work. */
int WtEngine_Request(WtEngine *engine, unsigned operation)
{
    (void)operation;
    if (sHeldDelivery) {
        engine->entry.phase = WT_JOURNAL_RECEIVED;
        engine->held = 1;
        return 1;
    }
    memset(engine->frame, 0, sizeof(engine->frame));
    engine->frame[5] = sRoomTest && !engine->synchronized ? WT_OP_RECONCILE : WT_OP_STATUS;
    engine->frameSize = 32;
    return 0;
}
/* Set to make the next reply say the server has no such save, as WtEngine_Reply
 * reports it: blocked, with nothing written. */
static int sUnknownSave;
int WtEngine_Reply(WtEngine *engine, const unsigned char *body, size_t size)
{
    (void)body; (void)size;
    if (!sUnknownSave) {
        if (sRoomTest) {
            assert(engine->frame[5] == WT_OP_RECONCILE || engine->frame[5] == WT_OP_STATUS);
            engine->synchronized = 1;
        }
        return 0;
    }
    engine->blocked = 1;
    engine->unknownSave = 1;
    return -1;
}
int WtWire_Encode(const WtWireRequest *request, WtWireHash hash, unsigned char *bytes, size_t capacity, size_t *size)
{
    (void)hash;
    assert(request->operation == WT_OP_FRIEND && capacity >= WT_WIRE_REQUEST_HEADER_SIZE);
    sRoomRequest = *request;
    ++sRoomEncoded;
    *size = WT_WIRE_REQUEST_HEADER_SIZE;
    memset(bytes, 0, *size);
    bytes[WT_WIRE_REQUEST_OPERATION] = request->operation;
    memcpy(bytes + WT_WIRE_REQUEST_ID, request->requestID, sizeof(request->requestID));
    return 0;
}

int WtWire_CheckRequest(const unsigned char *frame, size_t size, WtWireHash hash) { (void)frame; (void)size; (void)hash; return 0; }
int WtWire_Decode(const unsigned char *request, size_t requestSize, const unsigned char *packet, size_t packetSize,
    WtWireHash hash, WtWireReply *reply)
{
    (void)request; (void)requestSize; (void)packet; (void)packetSize; (void)hash;
    memset(reply, 0, sizeof(*reply));
    reply->result = WT_RESULT_OK;
    reply->operation = request[WT_WIRE_REQUEST_OPERATION];
    if (reply->operation == WT_OP_FRIEND) {
        if (sRoomProcessing) {
            --sRoomProcessing;
            reply->result = WT_RESULT_PROCESSING;
            return 0;
        }
        memcpy(reply->body.room.code, "123456789a", WT_WIRE_FRIEND_CODE_SIZE);
        reply->nextCounter = 8;
    }
    return 0;
}

/* The fake session keeps state in the TLS allocator's arena, as Mbed TLS does,
 * so a reset arena or freed PSA under an open connection shows up. */
int WtTls_Open(WtTls *tls, const char *hostname, const unsigned char pins[2][32],
    void *bio, mbedtls_ssl_send_t *send, mbedtls_ssl_recv_t *receive)
{
    (void)tls; (void)hostname; (void)pins; (void)bio; (void)send; (void)receive;
    assert(sTlsState == NULL);
    assert(psa_crypto_init() == PSA_SUCCESS);
    sTlsState = mbedtls_calloc(1, 512);
    assert(sTlsState != NULL);
    memset(sTlsState, 0x5c, 512);
    ++sTlsOpened;
    return 0;
}
int WtTls_Handshake(WtTls *tls) { (void)tls; return 0; }
int WtTls_Write(WtTls *tls, const unsigned char *data, size_t size) { (void)tls; (void)data; return (int)size; }
int WtTls_Read(WtTls *tls, unsigned char *data, size_t size) { (void)tls; (void)data; (void)size; return 0; }
void WtTls_Close(WtTls *tls)
{
    assert(sTlsState != NULL);
    mbedtls_free(sTlsState);
    sTlsState = NULL;
    mbedtls_psa_crypto_free();
    memset(tls, 0, sizeof(*tls));
    ++sTlsClosed;
}

static void AssertSessionIntact(void)
{
    unsigned char random[8];
    assert(sTlsState != NULL);
    for (int i = 0; i < 512; ++i) assert(sTlsState[i] == 0x5c);
    assert(psa_generate_random(random, sizeof(random)) == PSA_SUCCESS);
}

/* A server that has closed an idle connection fails the next keep-alive request. */
int WtHttp_ExchangeVisit(WtHttpExchange *exchange, WtHttpIO io, const char *authority,
    const unsigned char *request, size_t requestSize, int keepAlive)
{
    (void)io; (void)authority; (void)request;
    AssertSessionIntact();
    ++sExchanges;
    if (keepAlive) ++sKeepAliveRequests;
    memset(exchange, 0, sizeof(*exchange));
    if (sDropRoomReply && request && request[WT_WIRE_REQUEST_OPERATION] == WT_OP_FRIEND) {
        sDropRoomReply = 0;
        return -1;
    }
    if (keepAlive && sDropNextKeepAlive) {
        sDropNextKeepAlive = 0;
        return -1;
    }
    if (sDropKeepAlives) {
        --sDropKeepAlives;
        return -1;
    }
    exchange->response.keepAlive = keepAlive && requestSize && sServerKeepsAlive;
    exchange->response.visitSupported = sServerKeepsAlive;
    exchange->bodySize = 16;
    return 0;
}

static void Settle(WonderTradeNetwork *network, int state)
{
    for (int frame = 0; frame < 100 && network->state != state; ++frame) WonderTradeNetwork_Update(network);
    assert(network->state == state);
}

static void Trade(WonderTradeNetwork *network)
{
    assert(WonderTradeNetwork_Trade(network, -1));
    Settle(network, WT_NET_RESPONSE);
    assert(network->error == 0);
}

static void Connect(WonderTradeNetwork *network, WtGame *game)
{
    sSocketsOpened = sSocketsClosed = sTlsOpened = sTlsClosed = sExchanges = sKeepAliveRequests = 0;
    WonderTradeNetwork_Start(network, game);
    Settle(network, WT_NET_READY);
}

static void Disconnect(WonderTradeNetwork *network)
{
    WonderTradeNetwork_Close(network);
    Settle(network, WT_NET_CLOSED);
    assert(sTlsState == NULL);
    assert(sTlsClosed == sTlsOpened);
    assert(sSocketsClosed == sSocketsOpened);
}

/* Separate trade actions in one visit share one authenticated connection. */
static void TestActionsShareOneConnection(WtGame *game)
{
    WonderTradeNetwork network;
    Connect(&network, game);
    Trade(&network);
    Trade(&network);
    Trade(&network);
    assert(sExchanges == 3);
    assert(sTlsOpened == 1 && sSocketsOpened == 1);
    Disconnect(&network);
}

/* A connection the server dropped while idle is replaced: the same request is
 * sent again once on a new connection, which the later actions keep using. */
static void TestDroppedConnectionReconnects(WtGame *game)
{
    WonderTradeNetwork network;
    Connect(&network, game);
    Trade(&network);
    sDropNextKeepAlive = 1;
    Trade(&network);
    assert(sExchanges == 3 && sKeepAliveRequests == 3);
    assert(sTlsOpened == 2 && sSocketsOpened == 2);
    assert(sTlsState != NULL);
    Trade(&network);
    Trade(&network);
    assert(sTlsOpened == 2 && sSocketsOpened == 2);
    Disconnect(&network);
}

/* A replay that fails too is an error: the request is not sent a third time. */
static void TestReplayIsSentOnce(WtGame *game)
{
    WonderTradeNetwork network;
    Connect(&network, game);
    Trade(&network);
    sDropKeepAlives = 2;
    assert(WonderTradeNetwork_Trade(&network, -1));
    Settle(&network, WT_NET_ERROR);
    assert(sExchanges == 3);
    sDropKeepAlives = 0;
    Disconnect(&network);
}

/* A close-only server still gets one connection per request, none left open. */
static void TestCloseOnlyServer(WtGame *game)
{
    WonderTradeNetwork network;
    sServerKeepsAlive = 0;
    Connect(&network, game);
    Trade(&network);
    assert(sTlsState == NULL);
    Trade(&network);
    assert(sTlsState == NULL);
    assert(sTlsOpened == 2);
    Disconnect(&network);
    sServerKeepsAlive = 1;
}

/* A delivery kept because the save already holds its Pokémon reaches the
 * screen as held, apart from full storage; the next action clears it. */
static void TestHeldDeliveryIsReported(WtGame *game)
{
    WonderTradeNetwork network;
    Connect(&network, game);
    sHeldDelivery = 1;
    Trade(&network);
    assert(network.held && network.tradePhase == WT_JOURNAL_RECEIVED && !network.refused);
    sHeldDelivery = 0;
    Trade(&network);
    assert(!network.held);
    Disconnect(&network);
}

/* A save the server has never seen gets its own support code, and the player
 * may leave: nothing was written. */
static void TestUnknownSaveIsReported(WtGame *game)
{
    WonderTradeNetwork network;
    Connect(&network, game);
    sUnknownSave = 1;
    assert(WonderTradeNetwork_Trade(&network, -1));
    Settle(&network, WT_NET_ERROR);
    assert(network.error == WT_NET_ERROR_UNKNOWN_SAVE && network.canLeave);
    sUnknownSave = 0;
    Disconnect(&network);
}

static void TestFriendRoom(WtGame *game)
{
    WonderTradeNetwork network;
    WtNetworkFriend command = { .action = WT_FRIEND_CREATE, .counter = 7 };
    sRoomTest = 1;
    Connect(&network, game);
    sDropRoomReply = 1;
    sRoomProcessing = 1;
    sDeferWake = 1;
    assert(WonderTradeNetwork_Friend(&network, &command));
    command.counter = 999;
    command.action = WT_FRIEND_CANCEL;
    sDeferWake = 0;
    OS_WakeupThreadDirect(sDeferredThread);
    Settle(&network, WT_NET_RESPONSE);
    assert(sRoomEncoded == 1 && sExchanges == 4 && sDepositSlot == -1);
    assert(sRoomRequest.body.room.action == WT_FRIEND_CREATE && sRoomRequest.counter == 7);
    assert(network.reply.operation == WT_OP_FRIEND && network.reply.nextCounter == 8);
    memcpy(command.code, network.reply.body.room.code, sizeof(command.code));
    command.action = WT_FRIEND_OFFER;
    command.counter = network.reply.nextCounter;
    command.slot = 2;
    command.level = 48;
    assert(WonderTradeNetwork_Friend(&network, &command));
    Settle(&network, WT_NET_RESPONSE);
    assert(sPreviewSlot == 2 && sDepositSlot == -1 && sRoomRequest.counter == 8);
    assert(sRoomRequest.body.room.pokemon[0] == 0x5a && sRoomRequest.body.room.level == 48);
    assert(sRoomRequest.body.room.slot == 2 && !memcmp(sRoomRequest.body.room.code, "123456789a", sizeof(command.code)));
    command.action = WT_NETWORK_CONFIRM_FRIEND;
    memset(command.code, 0, sizeof(command.code));
    assert(!WonderTradeNetwork_Friend(&network, &command));
    memcpy(command.code, network.reply.body.room.code, sizeof(command.code));
    assert(WonderTradeNetwork_Friend(&network, &command));
    Settle(&network, WT_NET_RESPONSE);
    assert(sDepositSlot == 2 && !memcmp(sDepositCode, "123456789a", sizeof(sDepositCode)));
    Disconnect(&network);
    sRoomTest = 0;
}

int main(void)
{
    WtGame game;
    TestActionsShareOneConnection(&game);
    TestDroppedConnectionReconnects(&game);
    TestReplayIsSentOnce(&game);
    TestCloseOnlyServer(&game);
    TestHeldDeliveryIsReported(&game);
    TestUnknownSaveIsReported(&game);
    TestFriendRoom(&game);
    return 0;
}
