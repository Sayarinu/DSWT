#ifndef WONDER_TRADE_NETWORK_H
#define WONDER_TRADE_NETWORK_H

#include <nitro.h>
#include <nnsys/fnd.h>

#include "wonder_trade/game_adapter.h"
#include "wonder_trade/wire.h"

enum WonderTradeNetworkState {
    WT_NET_STARTING,
    WT_NET_CONNECTING,
    WT_NET_READY,
    WT_NET_CUSTOM,
    WT_NET_PINGING,
    WT_NET_ACKNOWLEDGED,
    WT_NET_EXCHANGING,
    WT_NET_RESPONSE,
    WT_NET_ERROR,
    WT_NET_CLOSING,
    WT_NET_CLOSED,
};

/* Support code for an older copy of a save that another copy has traded past
 * (WtEngine.rolledBack). Outside the seed and journal codes, -30 to -40. */
#define WT_NET_ERROR_ROLLED_BACK (-41)
/* Support code for a save the server has never seen (WtEngine.unknownSave):
 * registered with another Wonder Trade server, or lost by this one. */
#define WT_NET_ERROR_UNKNOWN_SAVE (-42)

typedef struct WonderTradeNetwork {
    int state;
    int error;
    OSTick deadline;
    OSTick lastUpdate;
    u32 handshakeMs;
    u32 tlsPeakBytes;
    u32 stackBytes;
    u32 maxFrameMs;
    WtGame *game;
    void *transport;
    /* The last action's transport, kept between actions while its connection stays open. */
    void *idle;
    void *heapBuffer;
    NNSFndHeapHandle heap;
    BOOL wirelessStarted;
    BOOL accessPointStarted;
    BOOL driverStopping;
    BOOL requestStarted;
    BOOL timedOut;
    BOOL visitSupported;
    WtWireReply reply;
    unsigned tradePhase;
    unsigned char customPreference;
    BOOL canLeave;
    BOOL completed, returned, rejected, waiting, superseded, needsEntropy, hasReceived, refused;
    /* The collected delivery stays RECEIVED because the save already holds a
     * Pokémon with its identity (WtEngine held), not for want of room. */
    BOOL held;
    /* Why the offer was refused or handed back (enum WtWireRefusal), if the server said. */
    unsigned char refusal;
    WtReceivedPokemon received;
} WonderTradeNetwork;

/* The game context must outlive the network, through WT_NET_CLOSED. */
void WonderTradeNetwork_Start(WonderTradeNetwork *network, WtGame *game);
void WonderTradeNetwork_Update(WonderTradeNetwork *network);
void WonderTradeNetwork_Ping(WonderTradeNetwork *network);
/* Copy an exact frame into owned worker storage. TRUE means a job started;
 * WT_NET_RESPONSE exposes a validated envelope, whose result may be non-OK.
 * The caller must first prove/persist the request's journal transition. This
 * transport does not authorize transfers or retire/rebuild pending packets. */
BOOL WonderTradeNetwork_Exchange(WonderTradeNetwork *network, const unsigned char *frame, size_t size);
/* A negative slot resumes/reconciles; a nonnegative slot confirms a deposit. */
BOOL WonderTradeNetwork_Trade(WonderTradeNetwork *, int slot);
BOOL WonderTradeNetwork_Collect(WonderTradeNetwork *, BOOL cancel);
BOOL WonderTradeNetwork_SetCustom(WonderTradeNetwork *, BOOL allow);
/* Room commands share the save reconciliation worker. Confirmation binds
 * the existing journaled deposit to the reviewed room. */
typedef struct WtNetworkFriend {
    unsigned action;
    uint64_t counter;
    unsigned char code[WT_WIRE_FRIEND_CODE_SIZE], trainer[WT_WIRE_FRIEND_TRAINER_SIZE];
    unsigned char slot, level;
} WtNetworkFriend;
enum { WT_NETWORK_CONFIRM_FRIEND = WT_FRIEND_RECOVER + 1 };
BOOL WonderTradeNetwork_Friend(WonderTradeNetwork *, const WtNetworkFriend *);
void WonderTradeNetwork_Close(WonderTradeNetwork *network);

#endif
