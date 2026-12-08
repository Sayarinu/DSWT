#include "wonder_trade/wire_layout.h"
#include "wonder_trade/engine.h"
#include "wonder_trade/seed.h"
#include "journal_fixture.h"

#include <assert.h>
#include <stdio.h>
#include <psa/crypto.h>

typedef struct Fixture {
    unsigned char banks[2][4096], pokemon[136], delivered[136], checked[136];
    unsigned random, writes, failWrite, failStep, removed, received, restored, full, cannotHold, holdChecks, changed;
    unsigned reads, failRead, prepares;
    /* Nonzero: REMOVE answers this without removing (a stock game changed the offer). */
    int removeAnswer, verifyAnswer, history;
    unsigned char id;
    int rotateSeed;
    WtEngine engine;
} Fixture;

static int Hash(const unsigned char *bytes, size_t size, unsigned char digest[32])
{
    size_t length = 0;
    return psa_hash_compute(PSA_ALG_SHA_256, bytes, size, digest, 32, &length) == PSA_SUCCESS && length == 32 ? 0 : -1;
}

static void Put(unsigned char *bytes, uint64_t value, unsigned size)
{
    while (size--) { *bytes++ = (unsigned char)value; value >>= 8; }
}

static int Read(void *arg, int bank, unsigned char record[4096])
{
    Fixture *fixture = arg;
    if (++fixture->reads == fixture->failRead) return -1;
    memcpy(record, fixture->banks[bank], 4096); return 0;
}

static int Write(void *arg, int bank, const unsigned char record[4096])
{
    Fixture *fixture = arg;
    if (++fixture->writes == fixture->failWrite) return -1;
    memcpy(fixture->banks[bank], record, 4096); return 0;
}

static int Random(void *arg, unsigned char *bytes, size_t size)
{
    Fixture *fixture = arg;
    unsigned char input[8] = { 0 }, digest[32];
    if (fixture->random == UINT32_MAX) return -1;
    Put(input, ++fixture->random, 4); input[4] = fixture->id;
    if (fixture->rotateSeed) {
        unsigned char seed[32];
        memset(seed, fixture->random + 10, sizeof(seed));
        assert(WtSeed_Write(&fixture->engine.journal, seed, sizeof(seed)) == 32);
    }
    assert(size <= 32 && Hash(input, sizeof(input), digest) == 0);
    memcpy(bytes, digest, size); return 0;
}

static void Mirrored(Fixture *fixture, unsigned phase)
{
    WtJournalEntry entry;
    assert(memcmp(fixture->banks[0], fixture->banks[1], 4096) == 0);
    assert(WtJournal_Decode(fixture->banks[0], Hash, &entry) == 0 && entry.phase == phase);
}

/* A restore to the offer's own slot is in the journal, as a return without a
 * destination, before RESTORE writes it. */
static void RecordedInPlace(Fixture *fixture)
{
    WtJournalEntry entry;
    Mirrored(fixture, WT_JOURNAL_RESTORING);
    assert(WtJournal_Decode(fixture->banks[0], Hash, &entry) == 0);
    assert(entry.deliveryKind == WT_DELIVERY_RETURN && entry.destination.kind == 0);
    assert(memcmp(entry.incoming, entry.outgoing, 136) == 0);
}

static int Inventory(void *arg, enum WtInventoryStep step, WtJournalEntry *entry, unsigned slot)
{
    Fixture *fixture = arg;
    if ((unsigned)step + 1 == fixture->failStep) return -1;
    switch (step) {
    case WT_INVENTORY_PREPARE_REMOVE:
        assert(!fixture->removed && slot == 0);
        entry->source.kind = 1; entry->source.slot = 0; entry->source.length = 236;
        memset(entry->original, fixture->id, 236); memcpy(entry->outgoing, fixture->pokemon, 136);
        assert(Hash(entry->original, 236, entry->originalDigest) == 0);
        memset(entry->inventoryBefore, 1, 32); memset(entry->inventoryAfter, 2, 32);
        return 0;
    case WT_INVENTORY_REMOVE:
        Mirrored(fixture, WT_JOURNAL_ESCROW);
        /* The adapter always sees the escrow's true inventoryBefore. */
        assert(entry->inventoryBefore[0] == 1 && entry->inventoryBefore[31] == 1);
        assert(entry->inventoryAfter[0] == 2 && entry->inventoryAfter[31] == 2);
        if (fixture->removeAnswer) return fixture->removeAnswer;
        fixture->removed = 1; entry->globalCounter = entry->generalCounter = entry->boxCounter = 2;
        return 0;
    case WT_INVENTORY_VERIFY_REMOVED:
        if (fixture->verifyAnswer) return fixture->verifyAnswer;
        return fixture->removed ? 0 : -1;
    case WT_INVENTORY_PREPARE_RECEIVE:
        ++fixture->prepares;
        if (fixture->full) return (int)fixture->full;
        /* A delivery, or a returned offer the save no longer has room for in place. */
        assert(entry->phase == WT_JOURNAL_RECEIVED || entry->phase == WT_JOURNAL_RESTORING);
        Mirrored(fixture, entry->phase);
        entry->destination.kind = 1; entry->destination.slot = 1; entry->destination.length = 236;
        memset(entry->destinationBefore, 0, 236); memset(entry->destinationAfter, 3, 236);
        memcpy(entry->destinationAfter, entry->incoming, 136);
        assert(Hash(entry->incoming, 136, entry->appliedDigest) == 0);
        return 0;
    case WT_INVENTORY_RECEIVE:
        assert(entry->phase == WT_JOURNAL_APPLYING || entry->phase == WT_JOURNAL_RESTORING);
        Mirrored(fixture, entry->phase);
        if (!fixture->received) { fixture->received = 1; memcpy(fixture->delivered, entry->incoming, 136); }
        return 0;
    case WT_INVENTORY_VERIFY_RECEIVED: return fixture->received && memcmp(fixture->delivered, entry->incoming, 136) == 0 ? 0 : -1;
    case WT_INVENTORY_PREPARE_RESTORE: return fixture->changed ? 1 : 0;
#ifdef WT_ABANDON_UNSENT
    case WT_INVENTORY_HISTORY:
        Mirrored(fixture, WT_JOURNAL_ESCROW);
        assert(entry->inventoryBefore[0] == 1 && entry->inventoryBefore[31] == 1);
        return fixture->history;
#endif
    case WT_INVENTORY_RESTORE:
        assert(!fixture->changed);
        RecordedInPlace(fixture);
        fixture->removed = 0; fixture->restored = 1; return 0;
    }
    return -1;
}

static int CanHold(void *arg, const unsigned char pk4[136])
{
    Fixture *fixture = arg;
    ++fixture->holdChecks; memcpy(fixture->checked, pk4, 136);
    return !fixture->cannotHold;
}

static void Open(Fixture *fixture)
{
    WtJournalIO journal = { fixture, Read, Write, Hash };
    WtEngineIO io = { fixture, Random, Inventory, CanHold };
    assert(WtEngine_Open(&fixture->engine, journal, io) == 0);
}

static void Init(Fixture *fixture, unsigned char id, unsigned char species)
{
    WtJournalEntry entry;
    memset(fixture, 0, sizeof(*fixture)); fixture->id = id;
    WtTest_Pokemon(fixture->pokemon, species);
    assert(WtTest_JournalEntry(WT_JOURNAL_EMPTY, Hash, &entry) == 0);
    assert(WtJournal_Encode(&entry, Hash, fixture->banks[0]) == 0);
    memcpy(fixture->banks[1], fixture->banks[0], 4096); Open(fixture);
}

static size_t Header(Fixture *fixture, unsigned char packet[902], unsigned result, uint64_t counter, uint64_t highwater, size_t body)
{
    memset(packet, 0, 902); memcpy(packet, fixture->engine.frame, 5); /* A reply repeats its request's version. */
    packet[5] = fixture->engine.frame[5]; Put(packet + 6, body, 2);
    memcpy(packet + 8, fixture->engine.frame + 8, 16); Put(packet + 24, result, 2);
    Put(packet + 28, counter, 8); Put(packet + 36, highwater, 8);
    return body + 44;
}

static void Enroll(Fixture *fixture)
{
    unsigned char packet[902], pending[256];
    size_t size;
    assert(WtEngine_Enroll(&fixture->engine, 1) == 0);
    Mirrored(fixture, WT_JOURNAL_ENROLLING);
    memcpy(pending, fixture->engine.entry.request, 256);
    /* A lost enrollment response cannot generate replacement credentials. */
    WtEngine_Close(&fixture->engine); Open(fixture);
    assert(WtEngine_Enroll(&fixture->engine, 99) == 0);
    assert(memcmp(pending, fixture->engine.entry.request, 256) == 0);
    assert(WtEngine_Request(&fixture->engine, 0) == 0);
    size = Header(fixture, packet, WT_RESULT_OK, 1, 1, 16); memset(packet + 44, fixture->id, 16);
    assert(WtEngine_Reply(&fixture->engine, packet, size) == 0);
    assert(fixture->engine.entry.phase == WT_JOURNAL_IDLE && !fixture->engine.synchronized);
    assert(WtEngine_Deposit(&fixture->engine, 0) != 0);
    assert(WtEngine_Request(&fixture->engine, 0) == 0 && fixture->engine.frame[5] == WT_OP_RECONCILE);
    size = Header(fixture, packet, WT_RESULT_OK, 1, 1, 116);
    packet[44] = 1; Put(packet + 46, 1, 8); Put(packet + 54, 1, 8); packet[62] = WT_EVENT_ENROLLED;
    assert(WtEngine_Reply(&fixture->engine, packet, size) == 0 && fixture->engine.synchronized);
    Mirrored(fixture, WT_JOURNAL_IDLE);
}

static void Snapshot(Fixture *fixture, unsigned char *snapshot, unsigned state, unsigned kind, unsigned event, const unsigned char *incoming)
{
    memset(snapshot, 0, 138); memset(snapshot, fixture->id + 10, 16);
    snapshot[16] = (unsigned char)state; snapshot[17] = (unsigned char)kind;
    memset(snapshot + 18, fixture->id + 20, 16); assert(Hash(fixture->pokemon, 136, snapshot + 34) == 0);
    if (kind) {
        memset(snapshot + 66, fixture->id + 30, 16); assert(Hash(incoming, 136, snapshot + 82) == 0);
        memset(snapshot + 114, fixture->id + 40, 16);
        if (kind == WT_DELIVERY_RETURN) memcpy(snapshot + 66, snapshot + 18, 48);
    }
    Put(snapshot + 130, event, 8);
}

static void Submit(Fixture *fixture)
{
    unsigned char packet[902], pending[256];
    size_t size;
    assert(WtEngine_Deposit(&fixture->engine, 0) == 0);
    Mirrored(fixture, WT_JOURNAL_SUBMIT_READY); assert(fixture->removed);
    memcpy(pending, fixture->engine.entry.request, 256);
    assert(WtEngine_Request(&fixture->engine, 0) == 0);
    /* A committed Submit with a lost response must replay the identical frame. */
    WtEngine_Close(&fixture->engine); Open(fixture);
    assert(WtEngine_Request(&fixture->engine, 0) == 0 && memcmp(fixture->engine.frame, pending, 256) == 0);
    size = Header(fixture, packet, WT_RESULT_OK, 2, 2, 146); Put(packet + 44, 2, 8);
    Snapshot(fixture, packet + 52, WT_TRADE_QUEUED, WT_DELIVERY_NONE, 2, NULL);
    assert(WtEngine_Reply(&fixture->engine, packet, size) == 0);
    Mirrored(fixture, WT_JOURNAL_QUEUED); assert(fixture->engine.entry.nextCounter == 2);
    fixture->engine.synchronized = 1;
}

static void Collect(Fixture *fixture, const unsigned char incoming[136], unsigned kind, unsigned counter, unsigned ackEvent)
{
    unsigned char packet[902], pending[256];
    WtWireReply wire;
    size_t size;
    assert(WtEngine_Request(&fixture->engine, WT_OP_COLLECT) == 0 && fixture->engine.frame[5] == WT_OP_COLLECT);
    size = Header(fixture, packet, WT_RESULT_OK, counter, counter + 1, 274);
    Snapshot(fixture, packet + 44, kind == WT_DELIVERY_MATCH ? WT_TRADE_MATCHED : WT_TRADE_RETURN_READY, kind, 3, incoming);
    memcpy(packet + 182, incoming, 136);
    assert(WtWire_Decode(fixture->engine.frame, fixture->engine.frameSize, packet, size, Hash, &wire) == 0);
    assert(WtEngine_Reply(&fixture->engine, packet, size) == (fixture->full ? 1 : 0));
    if (fixture->full) {
        /* Only a resident with the delivery's identity reads as already held, not as full storage. */
        assert(fixture->engine.held == (fixture->full == WT_INVENTORY_HELD));
        assert(fixture->engine.entry.phase == WT_JOURNAL_RECEIVED && !fixture->received);
        assert(memcmp(fixture->engine.entry.incoming, incoming, 136) == 0);
        assert(memcmp(fixture->engine.entry.incomingDigest, wire.body.collection.snapshot.receivedDigest, 32) == 0);
        WtEngine_Close(&fixture->engine); Open(fixture);
        assert(fixture->engine.entry.phase == WT_JOURNAL_RECEIVED && !fixture->received);
        assert(memcmp(fixture->engine.entry.incoming, incoming, 136) == 0);
        fixture->full = 0;
    }
    assert(WtEngine_Request(&fixture->engine, 0) == 0 && fixture->engine.frame[5] == WT_OP_ACKNOWLEDGE);
    Mirrored(fixture, WT_JOURNAL_APPLIED); assert(fixture->received == 1 && !fixture->engine.held);
    /* A successful Collect can prepare the next mutation. Its wire result
     * remains OK while the engine starts fresh ACK recovery bookkeeping. */
    assert(wire.result == WT_RESULT_OK && fixture->engine.lastResult == 0);
    assert(fixture->engine.entry.request[5] == WT_OP_ACKNOWLEDGE);
    memcpy(pending, fixture->engine.entry.request, 256);
    WtEngine_Close(&fixture->engine); Open(fixture);
    assert(WtEngine_Request(&fixture->engine, 0) == 0 && memcmp(fixture->engine.frame, pending, 184) == 0);
    assert(fixture->received == 1);
    size = Header(fixture, packet, WT_RESULT_OK, counter + 1, ackEvent, 146); Put(packet + 44, ackEvent, 8);
    Snapshot(fixture, packet + 52, WT_TRADE_ACKNOWLEDGED, kind, ackEvent, incoming);
    assert(WtEngine_Reply(&fixture->engine, packet, size) == 0);
    Mirrored(fixture, WT_JOURNAL_IDLE); assert(fixture->engine.entry.nextCounter == counter + 1);
    assert(memcmp(fixture->delivered, incoming, 136) == 0);
}

static void PairAndReturn(void)
{
    Fixture a, b;
    unsigned char packet[902]; size_t size;
    Init(&a, 1, 25); Init(&b, 2, 2); a.rotateSeed = 1;
    Enroll(&a); Enroll(&b); Submit(&a); Submit(&b);
    a.full = WT_INVENTORY_HELD; b.full = 1; Collect(&a, b.pokemon, WT_DELIVERY_MATCH, 2, 4); Collect(&b, a.pokemon, WT_DELIVERY_MATCH, 2, 4);
    assert(a.received == 1 && b.received == 1 && memcmp(a.engine.entry.saveID, b.engine.entry.saveID, 16) != 0);
    Init(&a, 1, 25); Enroll(&a); Submit(&a);
    assert(WtEngine_Request(&a.engine, WT_OP_CANCEL) == 0);
    Mirrored(&a, WT_JOURNAL_QUEUED);
    size = Header(&a, packet, WT_RESULT_OK, 3, 3, 146); Put(packet + 44, 3, 8);
    Snapshot(&a, packet + 52, WT_TRADE_RETURN_READY, WT_DELIVERY_RETURN, 3, a.pokemon);
    assert(WtEngine_Reply(&a.engine, packet, size) == 0);
    /* A return is this save's own offer, so it is not checked against the game. */
    a.cannotHold = 1; a.holdChecks = 0;
    Collect(&a, a.pokemon, WT_DELIVERY_RETURN, 3, 4);
    assert(!a.holdChecks);
}

static void RefusedDelivery(void)
{
    Fixture fixture;
    unsigned char packet[902], incoming[136], before[2][4096];
    unsigned attempt;
    size_t size;
    WtTest_Pokemon(incoming, 2);
    Init(&fixture, 1, 25); Enroll(&fixture); Submit(&fixture);
    fixture.cannotHold = 1;
    for (attempt = 0; attempt < 2; ++attempt) {
        /* Collect replays the delivery; a refusal records, imports and acknowledges nothing. */
        assert(WtEngine_Request(&fixture.engine, WT_OP_COLLECT) == 0 && fixture.engine.frame[5] == WT_OP_COLLECT);
        size = Header(&fixture, packet, WT_RESULT_OK, 2, 3, 274);
        Snapshot(&fixture, packet + 44, WT_TRADE_MATCHED, WT_DELIVERY_MATCH, 3, incoming);
        memcpy(packet + 182, incoming, 136);
        memcpy(before, fixture.banks, sizeof(before));
        assert(WtEngine_Reply(&fixture.engine, packet, size) == 1 && fixture.engine.refused && !fixture.engine.blocked);
        assert(fixture.holdChecks == attempt + 1 && memcmp(fixture.checked, incoming, 136) == 0);
        assert(memcmp(before, fixture.banks, sizeof(before)) == 0 && !fixture.received && fixture.removed);
        assert(fixture.engine.entry.phase == WT_JOURNAL_QUEUED && !fixture.engine.frameSize);
        assert(WtEngine_Request(&fixture.engine, 0) == 0 && fixture.engine.frame[5] == WT_OP_STATUS);
        /* After a restart the save is still QUEUED with its offer escrowed. */
        WtEngine_Close(&fixture.engine); Open(&fixture);
        Mirrored(&fixture, WT_JOURNAL_QUEUED); assert(!fixture.received && fixture.removed);
        fixture.engine.synchronized = 1;
    }
    /* A build that can hold it collects the same pending delivery. */
    fixture.cannotHold = 0;
    Collect(&fixture, incoming, WT_DELIVERY_MATCH, 2, 4);
    assert(fixture.holdChecks == 3 && !fixture.engine.refused);
}

static void RejectionAndErrors(void)
{
    Fixture fixture;
    unsigned char packet[902], before[2][4096]; size_t size;
    Init(&fixture, 1, 25); Enroll(&fixture);
    assert(WtEngine_Deposit(&fixture.engine, 0) == 0 && WtEngine_Request(&fixture.engine, 0) == 0);
    size = Header(&fixture, packet, WT_RESULT_ILLEGAL_POKEMON, 2, 2, 0);
    memcpy(before, fixture.banks, sizeof(before));
    assert(WtEngine_Reply(&fixture.engine, packet, size) == 1 && fixture.removed && !fixture.restored);
    assert(memcmp(before, fixture.banks, sizeof(before)) == 0);
    assert(WtEngine_Request(&fixture.engine, WT_OP_RECONCILE) == 0 && fixture.engine.frame[5] == WT_OP_RECONCILE);
    size = Header(&fixture, packet, WT_RESULT_OK, 2, 2, 116);
    packet[44] = 1; Put(packet + 46, 2, 8); Put(packet + 54, 2, 8); packet[62] = WT_EVENT_REJECTED;
    memcpy(packet + 54 + 25, fixture.engine.entry.operation, 16);
    assert(Hash(fixture.pokemon, 136, packet + 54 + 57) == 0);
    assert(WtEngine_Reply(&fixture.engine, packet, size) == 0 && fixture.restored && !fixture.removed);
    Mirrored(&fixture, WT_JOURNAL_IDLE);
    Init(&fixture, 1, 25); Enroll(&fixture); Submit(&fixture);
    assert(WtEngine_Request(&fixture.engine, WT_OP_COLLECT) == 0 && fixture.engine.frame[5] == WT_OP_COLLECT);
    memcpy(before, fixture.banks, sizeof(before));
    size = Header(&fixture, packet, WT_RESULT_CONFLICT, 2, 2, 0);  /* No partner yet: nothing is imported. */
    assert(WtEngine_Reply(&fixture.engine, packet, size) == 1 && !fixture.engine.blocked && fixture.removed && !fixture.restored);
    assert(memcmp(before, fixture.banks, sizeof(before)) == 0 && fixture.engine.entry.phase == WT_JOURNAL_QUEUED);
    Init(&fixture, 1, 25); Enroll(&fixture); Submit(&fixture);
    assert(WtEngine_Request(&fixture.engine, WT_OP_STATUS) == 0);
    memcpy(before, fixture.banks, sizeof(before));
    size = Header(&fixture, packet, WT_RESULT_NOT_FOUND, 2, 2, 0);
    assert(WtEngine_Reply(&fixture.engine, packet, size) == 1 && fixture.removed && !fixture.restored);
    assert(memcmp(before, fixture.banks, sizeof(before)) == 0);
    fixture.engine.synchronized = 1;
    assert(WtEngine_Request(&fixture.engine, WT_OP_STATUS) == 0);
    size = Header(&fixture, packet, WT_RESULT_OK, 99, 3, 138);
    Snapshot(&fixture, packet + 44, WT_TRADE_MATCHED, WT_DELIVERY_MATCH, 3, fixture.pokemon);
    assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked && fixture.removed);
}

static void FailedPersistence(void)
{
    Fixture fixture;
    unsigned failure;
    for (failure = 1; failure <= 4; ++failure) {
        Init(&fixture, 1, 25); Enroll(&fixture);
        fixture.failWrite = fixture.writes + failure;
        assert(WtEngine_Deposit(&fixture.engine, 0) != 0 && fixture.engine.blocked);
        assert(WtEngine_Request(&fixture.engine, 0) != 0 && fixture.engine.frameSize == 0);
        fixture.failWrite = 0;
        WtEngine_Close(&fixture.engine); Open(&fixture);
        if (fixture.engine.entry.phase == WT_JOURNAL_IDLE) assert(!fixture.removed);
        else assert(WtEngine_Request(&fixture.engine, 0) == 0 && fixture.removed);
    }
    Init(&fixture, 1, 25); fixture.random = UINT32_MAX;
    assert(WtEngine_Enroll(&fixture.engine, 1) != 0 && fixture.engine.blocked);
    Mirrored(&fixture, WT_JOURNAL_EMPTY);
    Init(&fixture, 1, 25); Enroll(&fixture); fixture.failStep = WT_INVENTORY_REMOVE + 1;
    assert(WtEngine_Deposit(&fixture.engine, 0) != 0 && !fixture.removed);
    Mirrored(&fixture, WT_JOURNAL_ESCROW);
    fixture.failStep = 0; WtEngine_Close(&fixture.engine); Open(&fixture);
    assert(WtEngine_Request(&fixture.engine, 0) == 0 && fixture.removed);
}

static void DeliveryPersistence(void)
{
    Fixture fixture;
    unsigned char packet[902], incoming[136];
    unsigned failure;
    size_t size;
    WtTest_Pokemon(incoming, 2);
    for (failure = 1; failure <= 6; ++failure) {
        Init(&fixture, 1, 25); Enroll(&fixture); Submit(&fixture);
        assert(WtEngine_Request(&fixture.engine, WT_OP_COLLECT) == 0);
        size = Header(&fixture, packet, WT_RESULT_OK, 2, 3, 274);
        Snapshot(&fixture, packet + 44, WT_TRADE_MATCHED, WT_DELIVERY_MATCH, 3, incoming);
        memcpy(packet + 182, incoming, 136);
        fixture.failWrite = fixture.writes + failure;
        assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked);
        assert(!fixture.engine.frameSize && fixture.received <= 1);
        fixture.failWrite = 0; WtEngine_Close(&fixture.engine); Open(&fixture);
        if (fixture.engine.entry.phase == WT_JOURNAL_QUEUED) {
            fixture.engine.synchronized = 1;
            assert(WtEngine_Request(&fixture.engine, WT_OP_COLLECT) == 0);
            size = Header(&fixture, packet, WT_RESULT_OK, 2, 3, 274);
            Snapshot(&fixture, packet + 44, WT_TRADE_MATCHED, WT_DELIVERY_MATCH, 3, incoming);
            memcpy(packet + 182, incoming, 136);
            assert(WtEngine_Reply(&fixture.engine, packet, size) == 0);
        }
        assert(WtEngine_Request(&fixture.engine, 0) == 0 && fixture.engine.frame[5] == WT_OP_ACKNOWLEDGE);
        assert(fixture.received == 1 && memcmp(fixture.delivered, incoming, 136) == 0);
        Mirrored(&fixture, WT_JOURNAL_APPLIED);
    }
}

static void RejectedCancel(void)
{
    Fixture fixture;
    unsigned char packet[902], incoming[136], digest[32];
    unsigned char *event;
    size_t size;
    Init(&fixture, 1, 25); Enroll(&fixture); Submit(&fixture);
    WtTest_Pokemon(incoming, 2); assert(Hash(incoming, 136, digest) == 0);
    assert(WtEngine_Request(&fixture.engine, WT_OP_CANCEL) == 0);
    size = Header(&fixture, packet, WT_RESULT_CONFLICT, 3, 4, 0);
    assert(WtEngine_Reply(&fixture.engine, packet, size) == 1 && fixture.removed);
    assert(WtEngine_Request(&fixture.engine, WT_OP_RECONCILE) == 0 && fixture.engine.frame[5] == WT_OP_RECONCILE);
    size = Header(&fixture, packet, WT_RESULT_OK, 3, 4, 222);
    packet[44] = 2; Put(packet + 46, 4, 8);
    event = packet + 54; Put(event, 3, 8); event[8] = WT_EVENT_MATCHED;
    memcpy(event + 9, fixture.engine.entry.trade, 16); memset(event + 41, 31, 16);
    memcpy(event + 57, digest, 32); memset(event + 89, 41, 16); event[105] = WT_TRADE_MATCHED;
    event += 106; Put(event, 4, 8); event[8] = WT_EVENT_REJECTED;
    memcpy(event + 9, fixture.engine.entry.trade, 16); memcpy(event + 25, fixture.engine.entry.operation, 16);
    event[105] = WT_TRADE_MATCHED;
    assert(WtEngine_Reply(&fixture.engine, packet, size) == 0);
    assert(fixture.engine.entry.phase == WT_JOURNAL_QUEUED && !fixture.engine.entry.requestLength
        && fixture.engine.entry.nextCounter == 3 && !fixture.restored);
    assert(memcmp(fixture.engine.entry.incomingDigest, digest, 32) == 0);
    Mirrored(&fixture, WT_JOURNAL_QUEUED);
    assert(WtEngine_Request(&fixture.engine, WT_OP_CANCEL) != 0 && !fixture.engine.blocked && !fixture.engine.frameSize);
    /* Receipt and digest remain bound even across a process restart. */
    WtEngine_Close(&fixture.engine); Open(&fixture); fixture.engine.synchronized = 1;
    assert(WtEngine_Request(&fixture.engine, WT_OP_STATUS) == 0 && fixture.engine.frame[5] == WT_OP_STATUS);
    size = Header(&fixture, packet, WT_RESULT_OK, 3, 4, 138);
    Snapshot(&fixture, packet + 44, WT_TRADE_MATCHED, WT_DELIVERY_MATCH, 3, incoming);
    packet[44 + 114] ^= 1;
    assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked && !fixture.received);
}

static void MatchedCancelRace(void)
{
    Fixture fixture;
    unsigned char packet[902], incoming[136], digest[32];
    unsigned char *event;
    size_t size;
    Init(&fixture, 1, 25); Enroll(&fixture); Submit(&fixture);
    WtTest_Pokemon(incoming, 2); assert(Hash(incoming, 136, digest) == 0);
    assert(WtEngine_Request(&fixture.engine, WT_OP_CANCEL) == 0);
    size = Header(&fixture, packet, WT_RESULT_CONFLICT, 3, 4, 0);
    assert(WtEngine_Reply(&fixture.engine, packet, size) == 1 && fixture.removed && !fixture.restored);
    assert(WtEngine_Request(&fixture.engine, WT_OP_RECONCILE) == 0);
    size = Header(&fixture, packet, WT_RESULT_OK, 3, 4, 222);
    packet[44] = 2; Put(packet + 46, 4, 8);
    event = packet + 54; Put(event, 3, 8); event[8] = WT_EVENT_MATCHED;
    memcpy(event + 9, fixture.engine.entry.trade, 16); memset(event + 41, 31, 16);
    memcpy(event + 57, digest, 32); memset(event + 89, 41, 16); event[105] = WT_TRADE_MATCHED;
    event += 106; Put(event, 4, 8); event[8] = WT_EVENT_REJECTED;
    memcpy(event + 9, fixture.engine.entry.trade, 16); memcpy(event + 25, fixture.engine.entry.operation, 16);
    event[105] = WT_TRADE_MATCHED;
    assert(WtEngine_Reply(&fixture.engine, packet, size) == 0 && fixture.engine.synchronized);
    assert(fixture.engine.entry.phase == WT_JOURNAL_QUEUED && fixture.engine.entry.deliveryKind == WT_DELIVERY_MATCH);
    assert(memcmp(fixture.engine.entry.receipt, packet + 54 + 89, 16) == 0);
    assert(memcmp(fixture.engine.entry.incomingDigest, digest, 32) == 0);
    assert(fixture.removed && !fixture.restored && !fixture.received);
    Collect(&fixture, incoming, WT_DELIVERY_MATCH, 3, 5);
    assert(fixture.engine.entry.phase == WT_JOURNAL_IDLE && fixture.removed && !fixture.restored);
    assert(fixture.received && memcmp(fixture.delivered, incoming, 136) == 0);
}

/* The server hands back an offer its name screening refused: a CANCELLED event
 * without an operation, which used none of this save's counters. */
static void ServerReturn(void)
{
    Fixture fixture;
    unsigned char packet[902], digest[32];
    unsigned char *event;
    size_t size;
    unsigned attempt;
    Init(&fixture, 1, 25); Enroll(&fixture); Submit(&fixture);
    assert(Hash(fixture.pokemon, 136, digest) == 0);
    for (attempt = 0; attempt < 2; ++attempt) {
        assert(WtEngine_Request(&fixture.engine, WT_OP_RECONCILE) == 0);
        size = Header(&fixture, packet, WT_RESULT_OK, 2, 3, 116);
        packet[44] = 1; Put(packet + 46, 3, 8);
        event = packet + 54; Put(event, 3, 8); event[8] = WT_EVENT_CANCELLED;
        memcpy(event + 9, fixture.engine.entry.trade, 16); memset(event + 41, 31, 16);
        memcpy(event + 57, digest, 32); memset(event + 89, 41, 16); event[105] = WT_TRADE_RETURN_READY;
        /* Only this save's own Pokémon can come back. */
        if (attempt == 0) {
            event[57] ^= 1;
            assert(WtEngine_Reply(&fixture.engine, packet, size) != 0);
            assert(fixture.engine.entry.phase == WT_JOURNAL_QUEUED && !fixture.engine.entry.deliveryKind);
            WtEngine_Close(&fixture.engine); Open(&fixture);
            continue;
        }
        assert(WtEngine_Reply(&fixture.engine, packet, size) == 0 && fixture.engine.synchronized);
    }
    assert(fixture.engine.entry.phase == WT_JOURNAL_QUEUED && fixture.engine.entry.deliveryKind == WT_DELIVERY_RETURN);
    assert(fixture.engine.entry.nextCounter == 2 && memcmp(fixture.engine.entry.receipt, packet + 54 + 89, 16) == 0);
    fixture.cannotHold = 1; fixture.holdChecks = 0;
    Collect(&fixture, fixture.pokemon, WT_DELIVERY_RETURN, 2, 4);
    assert(!fixture.holdChecks && fixture.engine.entry.phase == WT_JOURNAL_IDLE);
}

static void LoadedStateAndMismatch(void)
{
    Fixture fixture;
    WtJournalEntry entry;
    WtJournalIO journal = { &fixture, Read, Write, Hash };
    WtEngineIO io = { &fixture, Random, Inventory, CanHold };
    unsigned phase, code;
    /* A deposit must keep its Submit. APPLIED may lack its ACK, which is
     * prepared on the next visit (LocalSettlement). */
    const unsigned phases[] = { WT_JOURNAL_ESCROW, WT_JOURNAL_SUBMIT_READY };
    unsigned char packet[902]; size_t size;
    for (phase = 0; phase < sizeof(phases) / sizeof(*phases); ++phase) {
        Init(&fixture, 1, 25);
        assert(WtTest_JournalEntry(phases[phase], Hash, &entry) == 0);
        memset(entry.request, 0, sizeof(entry.request)); entry.requestLength = 0;
        assert(WtJournal_Encode(&entry, Hash, fixture.banks[0]) == 0);
        memcpy(fixture.banks[1], fixture.banks[0], 4096);
        fixture.writes = 0;
        assert(WtEngine_Open(&fixture.engine, journal, io) != 0);
        assert(!fixture.writes && !fixture.removed && !fixture.received);
    }
    Init(&fixture, 1, 25);
    assert(WtTest_JournalEntry(WT_JOURNAL_ESCROW, Hash, &entry) == 0);
    entry.outgoing[4] = 1; memcpy(entry.request + 88, entry.outgoing, 136);
    assert(Hash(entry.outgoing, 136, entry.request + 224) == 0);
    assert(WtJournal_Encode(&entry, Hash, fixture.banks[0]) == 0);
    memcpy(fixture.banks[1], fixture.banks[0], 4096); fixture.writes = 0;
    assert(WtEngine_Open(&fixture.engine, journal, io) != 0 && !fixture.writes && !fixture.removed);
    for (code = WT_RESULT_COUNTER_MISMATCH; code <= WT_RESULT_CURSOR_AHEAD; ++code) {
        Init(&fixture, 1, 25); Enroll(&fixture);
        assert(WtEngine_Request(&fixture.engine, WT_OP_RECONCILE) == 0);
        size = Header(&fixture, packet, code, 1, 1, 0);
        assert(WtEngine_Reply(&fixture.engine, packet, size) != 0);
        assert(WtEngine_Deposit(&fixture.engine, 0) != 0 && !fixture.removed);
    }
    Init(&fixture, 1, 25); Enroll(&fixture);
    assert(WtEngine_Request(&fixture.engine, WT_OP_RECONCILE) == 0);
    size = Header(&fixture, packet, WT_RESULT_UNAVAILABLE, 0, 0, 0);
    assert(WtEngine_Reply(&fixture.engine, packet, size) == 1 && !fixture.engine.synchronized);
    assert(WtEngine_Deposit(&fixture.engine, 0) != 0 && !fixture.removed);
}

static void DeliveryKindBinding(void)
{
    Fixture fixture;
    WtJournalEntry known;
    unsigned char packet[902]; size_t size;
    Init(&fixture, 1, 25); Enroll(&fixture); Submit(&fixture);
    assert(WtEngine_Request(&fixture.engine, WT_OP_COLLECT) == 0);
    size = Header(&fixture, packet, WT_RESULT_OK, 2, 3, 274);
    Snapshot(&fixture, packet + 44, WT_TRADE_MATCHED, WT_DELIVERY_MATCH, 3, fixture.pokemon);
    memcpy(packet + 182, fixture.pokemon, 136);
    assert(WtEngine_Reply(&fixture.engine, packet, size) == 0 && WtEngine_Request(&fixture.engine, 0) == 0);
    size = Header(&fixture, packet, WT_RESULT_OK, 3, 4, 146); Put(packet + 44, 4, 8);
    Snapshot(&fixture, packet + 52, WT_TRADE_ACKNOWLEDGED, WT_DELIVERY_RETURN, 4, fixture.pokemon);
    assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked && fixture.received == 1);
    Init(&fixture, 1, 25); Enroll(&fixture); Submit(&fixture);
    assert(WtEngine_Request(&fixture.engine, WT_OP_CANCEL) == 0);
    size = Header(&fixture, packet, WT_RESULT_OK, 3, 3, 146); Put(packet + 44, 3, 8);
    Snapshot(&fixture, packet + 52, WT_TRADE_RETURN_READY, WT_DELIVERY_RETURN, 3, fixture.pokemon);
    assert(WtEngine_Reply(&fixture.engine, packet, size) == 0 && fixture.engine.entry.deliveryKind == WT_DELIVERY_RETURN);
    assert(WtEngine_Request(&fixture.engine, WT_OP_COLLECT) == 0);
    size = Header(&fixture, packet, WT_RESULT_OK, 3, 3, 274);
    Snapshot(&fixture, packet + 44, WT_TRADE_MATCHED, WT_DELIVERY_MATCH, 3, fixture.pokemon);
    memcpy(packet + 182, fixture.pokemon, 136);
    assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked && !fixture.received);
    Init(&fixture, 1, 25); Enroll(&fixture); Submit(&fixture);
    assert(WtEngine_Request(&fixture.engine, WT_OP_CANCEL) == 0);
    known = fixture.engine.entry; known.generation++;
    known.deliveryKind = WT_DELIVERY_MATCH; memset(known.receipt, 41, 16);
    assert(Hash(fixture.pokemon, 136, known.incomingDigest) == 0);
    assert(WtJournal_Commit(&fixture.engine.journal, &known) == 0);
    WtEngine_Close(&fixture.engine); Open(&fixture);
    assert(WtEngine_Request(&fixture.engine, 0) == 0 && fixture.engine.frame[5] == WT_OP_CANCEL);
    size = Header(&fixture, packet, WT_RESULT_OK, 3, 3, 146); Put(packet + 44, 3, 8);
    Snapshot(&fixture, packet + 52, WT_TRADE_RETURN_READY, WT_DELIVERY_RETURN, 3, fixture.pokemon);
    assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked && !fixture.restored);
}

static void EnrollmentAndRetirementFaults(void)
{
    Fixture fixture;
    unsigned char packet[902], incoming[136];
    unsigned stage, failure;
    size_t size;
    WtTest_Pokemon(incoming, 2);
    for (stage = 0; stage < 4; ++stage) for (failure = 1; failure <= (stage == 2 ? 4U : 2U); ++failure) {
        Init(&fixture, 1, 25);
        if (stage == 0) {
            fixture.failWrite = fixture.writes + failure;
            assert(WtEngine_Enroll(&fixture.engine, 1) != 0);
        } else if (stage == 1) {
            assert(WtEngine_Enroll(&fixture.engine, 1) == 0 && WtEngine_Request(&fixture.engine, 0) == 0);
            size = Header(&fixture, packet, WT_RESULT_OK, 1, 1, 16); memset(packet + 44, 1, 16);
            fixture.failWrite = fixture.writes + failure;
            assert(WtEngine_Reply(&fixture.engine, packet, size) != 0);
        } else {
            Enroll(&fixture);
            if (stage == 2) {
                assert(WtEngine_Deposit(&fixture.engine, 0) == 0 && WtEngine_Request(&fixture.engine, 0) == 0);
                size = Header(&fixture, packet, WT_RESULT_ILLEGAL_POKEMON, 2, 2, 0);
                assert(WtEngine_Reply(&fixture.engine, packet, size) == 1);
                assert(WtEngine_Request(&fixture.engine, WT_OP_RECONCILE) == 0);
                size = Header(&fixture, packet, WT_RESULT_OK, 2, 2, 116);
                packet[44] = 1; Put(packet + 46, 2, 8); Put(packet + 54, 2, 8); packet[62] = WT_EVENT_REJECTED;
                memcpy(packet + 79, fixture.engine.entry.operation, 16); assert(Hash(fixture.pokemon, 136, packet + 111) == 0);
            } else {
                Submit(&fixture); assert(WtEngine_Request(&fixture.engine, WT_OP_COLLECT) == 0);
                size = Header(&fixture, packet, WT_RESULT_OK, 2, 3, 274);
                Snapshot(&fixture, packet + 44, WT_TRADE_MATCHED, WT_DELIVERY_MATCH, 3, incoming); memcpy(packet + 182, incoming, 136);
                assert(WtEngine_Reply(&fixture.engine, packet, size) == 0 && WtEngine_Request(&fixture.engine, 0) == 0);
                size = Header(&fixture, packet, WT_RESULT_OK, 3, 4, 146); Put(packet + 44, 4, 8);
                Snapshot(&fixture, packet + 52, WT_TRADE_ACKNOWLEDGED, WT_DELIVERY_MATCH, 4, incoming);
            }
            fixture.failWrite = fixture.writes + failure;
            assert(WtEngine_Reply(&fixture.engine, packet, size) != 0);
        }
        assert(fixture.engine.blocked && !fixture.engine.frameSize);
        fixture.failWrite = 0; WtEngine_Close(&fixture.engine); Open(&fixture);
        if (stage == 0) assert(fixture.engine.entry.phase == WT_JOURNAL_EMPTY || fixture.engine.entry.phase == WT_JOURNAL_ENROLLING);
        if (stage == 1) assert(fixture.engine.entry.phase == WT_JOURNAL_ENROLLING || fixture.engine.entry.phase == WT_JOURNAL_IDLE);
        if (stage == 2) {
            assert(fixture.engine.entry.phase == WT_JOURNAL_SUBMIT_READY || fixture.engine.entry.phase == WT_JOURNAL_RESTORING || fixture.engine.entry.phase == WT_JOURNAL_IDLE);
            if (fixture.engine.entry.phase == WT_JOURNAL_RESTORING) assert(WtEngine_Request(&fixture.engine, 0) == 0 && fixture.restored);
        }
        if (stage == 3) assert(fixture.received == 1 && (fixture.engine.entry.phase == WT_JOURNAL_APPLIED || fixture.engine.entry.phase == WT_JOURNAL_IDLE));
    }
}

static void ReadbackAndInventoryFaults(void)
{
    Fixture fixture;
    unsigned failure;
    unsigned char packet[902], incoming[136]; size_t size;
    WtTest_Pokemon(incoming, 2);
    for (failure = 1; failure <= 4; ++failure) {
        Init(&fixture, 1, 25); Enroll(&fixture);
        fixture.failRead = fixture.reads + failure;
        assert(WtEngine_Deposit(&fixture.engine, 0) != 0 && fixture.engine.blocked && !fixture.removed);
        fixture.failRead = 0; WtEngine_Close(&fixture.engine); Open(&fixture);
        assert(fixture.engine.entry.phase == WT_JOURNAL_IDLE || fixture.engine.entry.phase == WT_JOURNAL_ESCROW);
    }
    for (failure = WT_INVENTORY_REMOVE; failure <= WT_INVENTORY_VERIFY_RECEIVED; ++failure) {
        Init(&fixture, 1, 25); Enroll(&fixture);
        if (failure <= WT_INVENTORY_VERIFY_REMOVED) {
            fixture.failStep = failure + 1;
            assert(WtEngine_Deposit(&fixture.engine, 0) != 0 && fixture.engine.blocked);
        } else {
            Submit(&fixture); assert(WtEngine_Request(&fixture.engine, WT_OP_COLLECT) == 0);
            size = Header(&fixture, packet, WT_RESULT_OK, 2, 3, 274);
            Snapshot(&fixture, packet + 44, WT_TRADE_MATCHED, WT_DELIVERY_MATCH, 3, incoming); memcpy(packet + 182, incoming, 136);
            fixture.failStep = failure + 1;
            assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked);
        }
        assert(!fixture.engine.frameSize);
        fixture.failStep = 0; WtEngine_Close(&fixture.engine); Open(&fixture);
        assert(WtEngine_Request(&fixture.engine, 0) == 0);
    }
    Init(&fixture, 1, 25); Enroll(&fixture);
    assert(WtEngine_Deposit(&fixture.engine, 0) == 0 && WtEngine_Request(&fixture.engine, 0) == 0);
    size = Header(&fixture, packet, WT_RESULT_ILLEGAL_POKEMON, 2, 2, 0);
    assert(WtEngine_Reply(&fixture.engine, packet, size) == 1 && WtEngine_Request(&fixture.engine, WT_OP_RECONCILE) == 0);
    size = Header(&fixture, packet, WT_RESULT_OK, 2, 2, 116);
    packet[44] = 1; Put(packet + 46, 2, 8); Put(packet + 54, 2, 8); packet[62] = WT_EVENT_REJECTED;
    memcpy(packet + 79, fixture.engine.entry.operation, 16); assert(Hash(fixture.pokemon, 136, packet + 111) == 0);
    fixture.failStep = WT_INVENTORY_RESTORE + 1;
    assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && !fixture.restored && fixture.removed);
    Mirrored(&fixture, WT_JOURNAL_RESTORING);
    fixture.failStep = 0; WtEngine_Close(&fixture.engine); Open(&fixture);
    assert(WtEngine_Request(&fixture.engine, 0) == 0 && fixture.restored && !fixture.removed);
}

static void SupersededSubmit(void)
{
    Fixture fixture;
    unsigned char packet[902], before[2][4096], *event = packet + 54, foreign[106];
    size_t size;
    unsigned variant;
    for (variant = 0; variant < 6; ++variant) {
        Init(&fixture, 1, 25); Enroll(&fixture);
        assert(WtEngine_Deposit(&fixture.engine, 0) == 0 && WtEngine_Request(&fixture.engine, 0) == 0);
        memcpy(before, fixture.banks, sizeof(before));
        /* Another copy used counter 1: the server is ahead of this retained Submit. */
        size = Header(&fixture, packet, WT_RESULT_COUNTER_MISMATCH, variant == 3 ? 1 : 2, variant == 5 ? 1 : 2, 0);
        if (variant == 3 || variant == 5) {  /* Server not ahead, or no newer durable event. */
            assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked && !fixture.restored);
            continue;
        }
        assert(WtEngine_Reply(&fixture.engine, packet, size) == 1 && !fixture.engine.blocked && fixture.removed);
        assert(memcmp(before, fixture.banks, sizeof(before)) == 0);
        assert(WtEngine_Request(&fixture.engine, WT_OP_RECONCILE) == 0 && fixture.engine.frame[5] == WT_OP_RECONCILE);
        size = Header(&fixture, packet, WT_RESULT_OK, 2, 2, 116);
        packet[44] = 1; Put(packet + 46, 2, 8); Put(event, 2, 8);
        memset(event + 9, 0x11, 16); memset(event + 41, 0x22, 16); memset(event + 57, 0x33, 32);
        if (variant == 2) { event[8] = WT_EVENT_MATCHED; event[105] = WT_TRADE_MATCHED; memset(event + 89, 0x44, 16); }
        else if (variant == 4) {  /* Another copy's rejected Submit also used the counter. */
            memset(event + 9, 0, 16); memset(event + 41, 0, 16); memset(event + 25, 0x55, 16);
            event[8] = WT_EVENT_REJECTED; event[105] = WT_TRADE_NONE;
        } else {
            event[8] = WT_EVENT_SUBMITTED; event[105] = WT_TRADE_QUEUED;
            if (variant == 1) memcpy(event + 25, fixture.engine.entry.operation, 16);
            else memset(event + 25, 0x55, 16);
        }
        if (variant && variant != 4) {
            assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked && !fixture.restored);
            assert(memcmp(before, fixture.banks, sizeof(before)) == 0);
            continue;
        }
        memcpy(foreign, event, sizeof(foreign));
        assert(WtEngine_Reply(&fixture.engine, packet, size) == 0 && fixture.restored && !fixture.removed);
        Mirrored(&fixture, WT_JOURNAL_IDLE);
        /* The restored copy keeps its own counter and cursor, so it stays fenced. */
        assert(fixture.engine.entry.nextCounter == 2 && fixture.engine.entry.lastOperationCounter == 1
               && fixture.engine.entry.eventCursor == 1 && !fixture.engine.synchronized);
        assert(WtEngine_Deposit(&fixture.engine, 0) != 0 && !fixture.removed);
        assert(WtEngine_Request(&fixture.engine, WT_OP_RECONCILE) == 0);
        size = Header(&fixture, packet, WT_RESULT_OK, 2, 2, 116);
        packet[44] = 1; Put(packet + 46, 2, 8); memcpy(event, foreign, sizeof(foreign));
        {   /* The same foreign event decodes but keeps this restored copy fenced. */
            WtWireReply wire;
            assert(WtWire_Decode(fixture.engine.frame, fixture.engine.frameSize, packet, size, Hash, &wire) == 0);
        }
        assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked && !fixture.removed);
        assert(fixture.engine.rolledBack && fixture.engine.entry.phase == WT_JOURNAL_IDLE);
    }
}

/* One reconcile page event for a trade this save's journal never made. */
static size_t ForeignPage(Fixture *fixture, unsigned char packet[902], uint64_t counter, uint64_t sequence)
{
    unsigned char *event = packet + 54;
    size_t size = Header(fixture, packet, WT_RESULT_OK, counter, sequence, 116);
    packet[44] = 1; Put(packet + 46, sequence, 8); Put(event, sequence, 8);
    event[8] = WT_EVENT_SUBMITTED; event[105] = WT_TRADE_QUEUED;
    memset(event + 9, 0x77, 16); memset(event + 25, 0x55, 16); memset(event + 41, 0x22, 16); memset(event + 57, 0x33, 32);
    return size;
}

/* An older copy of a save, restored after a newer copy traded: the server's
 * authenticated answer shows history this journal never made. It blocks, says
 * why, and writes nothing, so the copy may leave but never trade again. */
static void RolledBackCopy(void)
{
    Fixture fixture;
    unsigned char packet[902], old[2][4096];
    size_t size;
    /* An idle copy saved before the newer copy's offer used counter 1. */
    Init(&fixture, 1, 25); Enroll(&fixture);
    memcpy(old, fixture.banks, sizeof(old));
    Submit(&fixture);
    memcpy(fixture.banks, old, sizeof(old)); fixture.removed = 0;
    WtEngine_Close(&fixture.engine); Open(&fixture);
    assert(WtEngine_Request(&fixture.engine, 0) == 0 && fixture.engine.frame[5] == WT_OP_RECONCILE);
    size = ForeignPage(&fixture, packet, 2, 2);
    assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked && fixture.engine.rolledBack);
    assert(memcmp(old, fixture.banks, sizeof(old)) == 0 && !fixture.removed);
    assert(WtEngine_Deposit(&fixture.engine, 0) != 0 && WtEngine_Request(&fixture.engine, 0) != 0);
    /* Every later visit finds the same history: the copy stays fenced. */
    WtEngine_Close(&fixture.engine); Open(&fixture);
    assert(!fixture.engine.rolledBack && WtEngine_Request(&fixture.engine, 0) == 0);
    size = ForeignPage(&fixture, packet, 2, 2);
    assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.rolledBack);

    /* A queued copy whose Cancel finds the server past every counter it could use. */
    Init(&fixture, 1, 25); Enroll(&fixture); Submit(&fixture);
    memcpy(old, fixture.banks, sizeof(old));
    assert(WtEngine_Request(&fixture.engine, WT_OP_CANCEL) == 0);
    size = Header(&fixture, packet, WT_RESULT_COUNTER_MISMATCH, 4, 4, 0);
    assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked && fixture.engine.rolledBack);
    Mirrored(&fixture, WT_JOURNAL_QUEUED);
    /* At its own Cancel's counter the server is not provably ahead: an ordinary block. */
    memcpy(fixture.banks, old, sizeof(old)); WtEngine_Close(&fixture.engine); Open(&fixture);
    fixture.engine.synchronized = 1;
    assert(WtEngine_Request(&fixture.engine, WT_OP_CANCEL) == 0);
    size = Header(&fixture, packet, WT_RESULT_COUNTER_MISMATCH, 3, 3, 0);
    assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked && !fixture.engine.rolledBack);

    /* A failed local write is never read as a rolled-back copy. */
    Init(&fixture, 1, 25); Enroll(&fixture);
    WtEngine_Close(&fixture.engine); Open(&fixture);
    assert(WtEngine_Request(&fixture.engine, 0) == 0);
    size = Header(&fixture, packet, WT_RESULT_OK, 1, 1, 10); Put(packet + 46, 1, 8);
    fixture.failWrite = fixture.writes + 1;
    assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked && !fixture.engine.rolledBack);
    /* Nor is a server behind this save. */
    Init(&fixture, 1, 25); Enroll(&fixture); Submit(&fixture);
    assert(WtEngine_Request(&fixture.engine, WT_OP_CANCEL) == 0);
    size = Header(&fixture, packet, WT_RESULT_COUNTER_MISMATCH, 1, 1, 0);
    assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked && !fixture.engine.rolledBack);
}

/* A save the server has never seen, such as one registered with another
 * server: it blocks, says why, and writes nothing. A wrong credential for a
 * save the server knows is an ordinary block. */
static void UnknownSave(void)
{
    Fixture fixture;
    unsigned char packet[902], before[2][4096];
    size_t size;
    unsigned refusal;
    for (refusal = WT_REFUSAL_NONE; refusal <= WT_REFUSAL_UNKNOWN_SAVE; refusal += WT_REFUSAL_UNKNOWN_SAVE) {
        Init(&fixture, 1, 25); Enroll(&fixture);
        WtEngine_Close(&fixture.engine); Open(&fixture);
        memcpy(before, fixture.banks, sizeof(before));
        assert(WtEngine_Request(&fixture.engine, 0) == 0 && fixture.engine.frame[5] == WT_OP_RECONCILE);
        size = Header(&fixture, packet, WT_RESULT_UNAUTHENTICATED, 0, 0, 0); packet[26] = (unsigned char)refusal;
        assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked && !fixture.engine.rolledBack);
        assert(fixture.engine.unknownSave == (refusal == WT_REFUSAL_UNKNOWN_SAVE));
        assert(memcmp(before, fixture.banks, sizeof(before)) == 0 && !fixture.removed);
        /* Every later visit starts without it. */
        WtEngine_Close(&fixture.engine); Open(&fixture);
        assert(!fixture.engine.unknownSave);
    }
}

/* Rejected Submit for a deposited offer: an ILLEGAL reply, then the
 * reconcile page whose REJECTED event proves it may be restored. */
static int Reject(Fixture *fixture)
{
    unsigned char packet[902]; size_t size;
    assert(WtEngine_Deposit(&fixture->engine, 0) == 0 && WtEngine_Request(&fixture->engine, 0) == 0);
    size = Header(fixture, packet, WT_RESULT_ILLEGAL_POKEMON, 2, 2, 0);
    assert(WtEngine_Reply(&fixture->engine, packet, size) == 1);
    assert(WtEngine_Request(&fixture->engine, WT_OP_RECONCILE) == 0);
    size = Header(fixture, packet, WT_RESULT_OK, 2, 2, 116);
    packet[44] = 1; Put(packet + 46, 2, 8); Put(packet + 54, 2, 8); packet[62] = WT_EVENT_REJECTED;
    memcpy(packet + 54 + 25, fixture->engine.entry.operation, 16);
    assert(Hash(fixture->pokemon, 136, packet + 54 + 57) == 0);
    return WtEngine_Reply(&fixture->engine, packet, size);
}

static void LocalSettlement(void)
{
    Fixture fixture;
    unsigned char packet[902], incoming[136], pending[256]; size_t size;
    uint64_t counter;
    /* Boot finishes a removal interrupted before SUBMIT_READY; the retained
     * Submit is sent unchanged on the next visit. */
    Init(&fixture, 1, 25); Enroll(&fixture); counter = fixture.engine.entry.nextCounter;
    fixture.failStep = WT_INVENTORY_VERIFY_REMOVED + 1;
    assert(WtEngine_Deposit(&fixture.engine, 0) != 0 && fixture.removed);
    Mirrored(&fixture, WT_JOURNAL_ESCROW); memcpy(pending, fixture.engine.entry.request, 256);
    fixture.failStep = 0; fixture.random = UINT32_MAX; WtEngine_Close(&fixture.engine); Open(&fixture);
    assert(WtEngine_Settle(&fixture.engine) == 0 && fixture.removed && !fixture.restored);
    Mirrored(&fixture, WT_JOURNAL_SUBMIT_READY);
    assert(fixture.engine.entry.nextCounter == counter && memcmp(fixture.engine.entry.request, pending, 256) == 0);
    fixture.random = 100; WtEngine_Close(&fixture.engine); Open(&fixture);
    assert(WtEngine_Request(&fixture.engine, 0) == 0 && memcmp(fixture.engine.frame, pending, 256) == 0);
    /* Nothing local is left once the offer is queued. */
    Init(&fixture, 1, 25); Enroll(&fixture); Submit(&fixture); fixture.random = UINT32_MAX;
    WtEngine_Close(&fixture.engine); Open(&fixture);
    assert(WtEngine_Settle(&fixture.engine) == 0 && fixture.removed && !fixture.restored);
    Mirrored(&fixture, WT_JOURNAL_QUEUED);

    /* A rejected offer returns to the first free slot once the save has changed since. */
    Init(&fixture, 1, 25); Enroll(&fixture); fixture.changed = 1;
    assert(Reject(&fixture) == 0 && fixture.received && !fixture.restored);
    assert(memcmp(fixture.delivered, fixture.pokemon, 136) == 0);
    Mirrored(&fixture, WT_JOURNAL_IDLE);
    /* With no room it stays in the journal, and the next boot returns it. */
    Init(&fixture, 1, 25); Enroll(&fixture); fixture.changed = 1; fixture.full = 1;
    assert(Reject(&fixture) == 1 && !fixture.received);
    Mirrored(&fixture, WT_JOURNAL_RESTORING);
    fixture.full = 0; fixture.random = UINT32_MAX; WtEngine_Close(&fixture.engine); Open(&fixture);
    assert(WtEngine_Settle(&fixture.engine) == 0 && fixture.received);
    assert(memcmp(fixture.delivered, fixture.pokemon, 136) == 0);
    Mirrored(&fixture, WT_JOURNAL_IDLE);

    /* Boot finishes a delivery interrupted while applying; its ACK waits for the next visit. */
    Init(&fixture, 1, 25); Enroll(&fixture); Submit(&fixture); WtTest_Pokemon(incoming, 2);
    assert(WtEngine_Request(&fixture.engine, WT_OP_COLLECT) == 0);
    size = Header(&fixture, packet, WT_RESULT_OK, 2, 3, 274);
    Snapshot(&fixture, packet + 44, WT_TRADE_MATCHED, WT_DELIVERY_MATCH, 3, incoming);
    memcpy(packet + 182, incoming, 136);
    fixture.failStep = WT_INVENTORY_RECEIVE + 1;
    assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && !fixture.received);
    Mirrored(&fixture, WT_JOURNAL_APPLYING);
    fixture.failStep = 0; fixture.random = UINT32_MAX; WtEngine_Close(&fixture.engine); Open(&fixture);
    assert(WtEngine_Settle(&fixture.engine) == 0 && fixture.received);
    Mirrored(&fixture, WT_JOURNAL_APPLIED); assert(fixture.engine.entry.requestLength == 0);
    fixture.random = 100; WtEngine_Close(&fixture.engine); Open(&fixture);
    assert(WtEngine_Request(&fixture.engine, 0) == 0 && fixture.engine.frame[5] == WT_OP_ACKNOWLEDGE);
    Mirrored(&fixture, WT_JOURNAL_APPLIED); assert(fixture.engine.entry.request[5] == WT_OP_ACKNOWLEDGE);
}

/* A restore in place is recorded first. Cut short, the next boot finishes it
 * in place while the save is the escrow's; after another game saved over it,
 * RECEIVE settles it without preparing a second delivery. */
static void InPlaceRestoreRecorded(void)
{
    Fixture fixture;
    unsigned changed, writes;
    for (changed = 0; changed < 2; ++changed) {
        Init(&fixture, 1, 25); Enroll(&fixture);
        fixture.failStep = WT_INVENTORY_RESTORE + 1;
        assert(Reject(&fixture) != 0 && !fixture.restored && !fixture.received);
        RecordedInPlace(&fixture);
        fixture.failStep = 0; fixture.changed = changed; fixture.random = UINT32_MAX;
        WtEngine_Close(&fixture.engine); Open(&fixture);
        writes = fixture.writes;
        assert(WtEngine_Settle(&fixture.engine) == 0 && fixture.prepares == 0);
        assert(changed ? fixture.received && !fixture.restored : fixture.restored && !fixture.received);
        /* Only IDLE is committed: the return was already recorded. */
        assert(fixture.writes == writes + 2);
        Mirrored(&fixture, WT_JOURNAL_IDLE);
        WtEngine_Close(&fixture.engine);
    }
}


#ifdef WT_ABANDON_UNSENT
/* The fence's own REJECTED event, as the server records a Cancel of a trade
 * this save does not hold: no trade, no digest, state NONE. */
static size_t FencePage(Fixture *fixture, unsigned char packet[902], const unsigned char operation[16])
{
    unsigned char *event = packet + 54;
    size_t size = Header(fixture, packet, WT_RESULT_OK, 2, 2, 116);
    packet[44] = 1; Put(packet + 46, 2, 8); Put(event, 2, 8);
    event[8] = WT_EVENT_REJECTED; event[105] = WT_TRADE_NONE;
    memcpy(event + 25, operation, 16);
    return size;
}
#endif

#ifdef WT_ABANDON_UNSENT
/* The escrow as a game or an older companion deposits it: a request ID
 * without the companion's mark, and inventoryBefore stored as it is. */
static void Unmark(Fixture *fixture)
{
    WtJournalEntry entry;
    unsigned bank;
    assert(WtJournal_Decode(fixture->banks[0], Hash, &entry) == 0 && entry.phase == WT_JOURNAL_ESCROW);
    assert(WtEngine_EscrowInventories(&entry, Hash, entry.inventoryBefore, entry.inventoryAfter) == 1);
    entry.operation[9] ^= 0x5A; entry.request[8 + 9] ^= 0x5A;
    assert(WtEngine_EscrowInventories(&entry, Hash, entry.inventoryBefore, entry.inventoryAfter) == 0);
    for (bank = 0; bank < 2; ++bank) assert(WtJournal_Encode(&entry, Hash, fixture->banks[bank]) == 0);
    WtEngine_Close(&fixture->engine); Open(fixture);
}
#endif

/* An escrow cut before its removal, after which the unmodified game changed
 * the offer where it is (REMOVE answers KEPT): the server never saw it. */
static void KeptEscrow(Fixture *fixture, int answer)
{
    Init(fixture, 1, 25); Enroll(fixture);
    fixture->failStep = WT_INVENTORY_REMOVE + 1;
    assert(WtEngine_Deposit(&fixture->engine, 0) != 0 && fixture->engine.blocked && !fixture->removed);
    Mirrored(fixture, WT_JOURNAL_ESCROW);
    fixture->failStep = 0;
    /* KEPT: the save's history proves the offer left before any removal. */
#ifdef WT_ABANDON_UNSENT
    fixture->history = answer == WT_INVENTORY_KEPT ? WT_HISTORY_LEFT : WT_HISTORY_UNCHANGED;
#endif
    fixture->removeAnswer = answer;
    WtEngine_Close(&fixture->engine); Open(fixture);
}

/* LUNE-902 (built twice: the games' engine, and the DS Companion's with
 * WT_ABANDON_UNSENT): an escrow whose Submit was never sent, and whose
 * Pokémon a stock game changed in place, is abandoned by fencing its counter
 * with a counted Cancel of a trade nobody holds. Only NOT_FOUND at the next
 * counter (the server recorded the Cancel at the Submit's counter) abandons
 * it; the save is never touched and the Submit never leaves. */
static void UnsentEscrow(void)
{
    Fixture fixture;
    unsigned char before[2][4096];
    unsigned variant;
#ifdef WT_ABANDON_UNSENT
    unsigned char packet[902], pending[256], fence[256], operation[16];
    size_t size;
    unsigned writes;
    const int answers[] = { -1, 1, 3, -2 };
    const unsigned refusals[] = { WT_RESULT_COUNTER_MISMATCH, WT_RESULT_OK, WT_RESULT_CONFLICT, WT_RESULT_NOT_FOUND,
                                  WT_RESULT_INVALID_REQUEST };
#else
    /* The games: KEPT is a failure like any other. */
    const int answers[] = { -1, 1, 3, -2, WT_INVENTORY_KEPT };
#endif

    /* Only KEPT changes anything: every other REMOVE failure blocks as before. */
    for (variant = 0; variant < sizeof(answers) / sizeof(*answers); ++variant) {
        KeptEscrow(&fixture, answers[variant]);
        memcpy(before, fixture.banks, sizeof(before));
        assert(WtEngine_Settle(&fixture.engine) == -1 && fixture.engine.blocked);
        WtEngine_Close(&fixture.engine); Open(&fixture);
        assert(WtEngine_Request(&fixture.engine, 0) == -1 && fixture.engine.blocked && !fixture.engine.frameSize);
        assert(memcmp(before, fixture.banks, sizeof(before)) == 0 && !fixture.removed);
    }
#ifdef WT_ABANDON_UNSENT
    /* The companion's escrow stores inventoryBefore masked (the games' REMOVE
     * cannot match it) and the true hash once the removal is proven. */
    KeptEscrow(&fixture, WT_INVENTORY_KEPT);
    {
        WtJournalEntry stored;
        unsigned char truth[32], after[32];
        memset(truth, 1, 32); memset(after, 2, 32);
        assert(WtJournal_Decode(fixture.banks[0], Hash, &stored) == 0 && memcmp(stored.inventoryBefore, truth, 32) != 0);
        assert(memcmp(stored.inventoryAfter, after, 32) != 0);
        assert(WtEngine_EscrowInventories(&stored, Hash, stored.inventoryBefore, stored.inventoryAfter) == 1);
        assert(memcmp(stored.inventoryBefore, truth, 32) == 0 && memcmp(stored.inventoryAfter, after, 32) == 0);
        Init(&fixture, 1, 25); Enroll(&fixture);
        assert(WtEngine_Deposit(&fixture.engine, 0) == 0);
        assert(WtJournal_Decode(fixture.banks[0], Hash, &stored) == 0 && stored.phase == WT_JOURNAL_SUBMIT_READY);
        assert(memcmp(stored.inventoryBefore, truth, 32) == 0 && memcmp(stored.inventoryAfter, after, 32) == 0);
    }
    /* The history decides. Unproved (or anything unknown): blocked, nothing
     * written. Unchanged: REMOVE as before. Descended from the removal, or
     * exactly the recorded removal: removed, verified as it is, REMOVE never
     * run. Left through play: abandoned (the KEPT path below). */
    {
        const int unproved[] = { WT_HISTORY_UNPROVEN, 4, -7 }, removed[] = { WT_HISTORY_REMOVED, WT_HISTORY_AFTER };
        unsigned k;
        for (k = 0; k < 3; ++k) {
            KeptEscrow(&fixture, 0);
            fixture.history = unproved[k];
            memcpy(before, fixture.banks, sizeof(before));
            assert(WtEngine_Settle(&fixture.engine) == -1 && fixture.engine.blocked);
            assert(memcmp(before, fixture.banks, sizeof(before)) == 0 && !fixture.removed);
        }
        KeptEscrow(&fixture, 0);
        assert(WtEngine_Settle(&fixture.engine) == 0 && fixture.removed);
        Mirrored(&fixture, WT_JOURNAL_SUBMIT_READY);
        for (k = 0; k < 2; ++k) {
            KeptEscrow(&fixture, -1); /* REMOVE must not run */
            fixture.history = removed[k]; fixture.removed = 1;
            assert(WtEngine_Settle(&fixture.engine) == 0 && !fixture.engine.blocked);
            Mirrored(&fixture, WT_JOURNAL_SUBMIT_READY);
            /* Not removed after all (an exact copy is back): verification refuses it. */
            KeptEscrow(&fixture, -1);
            fixture.history = removed[k];
            memcpy(before, fixture.banks, sizeof(before));
            assert(WtEngine_Settle(&fixture.engine) == -1 && fixture.engine.blocked);
            assert(memcmp(before, fixture.banks, sizeof(before)) == 0);
        }
    }

    /* Unmarked (a game's or an older companion's escrow, whose removal may not
     * have moved the counter): never abandoned. Exactly the recorded removal
     * is taken as removed, as before; left through play it now blocks rather
     * than send what the player no longer has. */
    KeptEscrow(&fixture, -1);
    Unmark(&fixture);
    fixture.history = WT_HISTORY_AFTER; fixture.removed = 1;
    assert(WtEngine_Settle(&fixture.engine) == 0 && !fixture.engine.blocked);
    Mirrored(&fixture, WT_JOURNAL_SUBMIT_READY);
    KeptEscrow(&fixture, WT_INVENTORY_KEPT);
    Unmark(&fixture);
    memcpy(before, fixture.banks, sizeof(before));
    assert(WtEngine_Settle(&fixture.engine) == -1 && fixture.engine.blocked);
    WtEngine_Close(&fixture.engine); Open(&fixture);
    assert(WtEngine_Request(&fixture.engine, 0) == -1 && fixture.engine.blocked && !fixture.engine.frameSize);
    assert(memcmp(before, fixture.banks, sizeof(before)) == 0 && !fixture.removed);

    /* Boot leaves it for the next visit, which records the fence, then sends it. */
    KeptEscrow(&fixture, WT_INVENTORY_KEPT);
    memcpy(before, fixture.banks, sizeof(before)); memcpy(pending, fixture.engine.entry.request, 256);
    writes = fixture.writes;
    assert(WtEngine_Settle(&fixture.engine) == WT_INVENTORY_KEPT && !fixture.engine.blocked);
    assert(fixture.writes == writes && memcmp(before, fixture.banks, sizeof(before)) == 0);
    assert(WtEngine_Request(&fixture.engine, 0) == 0 && fixture.engine.frame[5] == WT_OP_CANCEL);
    Mirrored(&fixture, WT_JOURNAL_ESCROW);
    assert(fixture.writes == writes + 2 && fixture.engine.entry.request[5] == WT_OP_CANCEL);
    assert(memcmp(fixture.engine.frame, fixture.engine.entry.request, fixture.engine.frameSize) == 0);
    /* At the Submit's counter, with the Cancel as the escrow's operation and a trade nobody holds. */
    assert(memcmp(fixture.engine.frame + 72, pending + 72, 8) == 0 && fixture.engine.entry.operationCounter == 1);
    assert(memcmp(fixture.engine.frame + 8, fixture.engine.entry.operation, 16) == 0);
    assert(memcmp(fixture.engine.frame + 80, pending + 80, 16) != 0);
    memcpy(fence, fixture.engine.frame, 256); memcpy(operation, fixture.engine.entry.operation, 16);
    /* Once recorded, the escrow is abandoned whatever the save holds: REMOVE is never asked again. */
    fixture.removeAnswer = -1; fixture.history = -1;
    WtEngine_Close(&fixture.engine); Open(&fixture);
    assert(WtEngine_Settle(&fixture.engine) == WT_INVENTORY_KEPT && !fixture.engine.blocked);
    /* A lost reply resends the same Cancel; a transient error retries it. */
    assert(WtEngine_Request(&fixture.engine, 0) == 0 && memcmp(fixture.engine.frame, fence, fixture.engine.frameSize) == 0);
    size = Header(&fixture, packet, WT_RESULT_PROCESSING, 0, 0, 0);
    assert(WtEngine_Reply(&fixture.engine, packet, size) == 1 && fixture.engine.entry.phase == WT_JOURNAL_ESCROW);
    assert(WtEngine_Request(&fixture.engine, 0) == 0 && memcmp(fixture.engine.frame, fence, fixture.engine.frameSize) == 0);
    size = Header(&fixture, packet, WT_RESULT_NOT_FOUND, 2, 2, 0);
    assert(WtEngine_Reply(&fixture.engine, packet, size) == 0 && !fixture.engine.synchronized);
    Mirrored(&fixture, WT_JOURNAL_IDLE);
    assert(!fixture.removed && fixture.engine.entry.nextCounter == 2 && fixture.engine.entry.lastOperationCounter == 1);
    assert(memcmp(fixture.engine.entry.lastOperation, operation, 16) == 0 && !fixture.engine.entry.requestLength);
    /* The next Reconcile reads the fence's own event, and the save trades again at the next counter. */
    assert(WtEngine_Request(&fixture.engine, 0) == 0 && fixture.engine.frame[5] == WT_OP_RECONCILE);
    size = FencePage(&fixture, packet, operation);
    assert(WtEngine_Reply(&fixture.engine, packet, size) == 0 && fixture.engine.synchronized);
    assert(fixture.engine.entry.eventCursor == 2 && !fixture.engine.rolledBack);
    fixture.removeAnswer = 0; fixture.history = 0;
    assert(WtEngine_Deposit(&fixture.engine, 0) == 0 && fixture.removed);
    assert(WtEngine_Request(&fixture.engine, 0) == 0 && fixture.engine.frame[5] == WT_OP_SUBMIT);
    assert(fixture.engine.frame[72] == 2);

    /* Cut while the fence or the abandonment is recorded, before either bank
     * or between them: the next visit resumes from what reached the card. */
    for (variant = 1; variant <= 4; ++variant) {
        KeptEscrow(&fixture, WT_INVENTORY_KEPT);
        if (variant <= 2) {
            fixture.failWrite = fixture.writes + variant;
            assert(WtEngine_Request(&fixture.engine, 0) != 0 && fixture.engine.blocked && !fixture.engine.frameSize);
        } else {
            assert(WtEngine_Request(&fixture.engine, 0) == 0);
            size = Header(&fixture, packet, WT_RESULT_NOT_FOUND, 2, 2, 0);
            fixture.failWrite = fixture.writes + variant - 2;
            assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked);
        }
        fixture.failWrite = 0; WtEngine_Close(&fixture.engine); Open(&fixture);
        Mirrored(&fixture, fixture.engine.entry.phase);
        assert(fixture.engine.entry.phase == (variant == 4 ? WT_JOURNAL_IDLE : WT_JOURNAL_ESCROW));
        assert(fixture.engine.entry.requestLength || variant == 4);
        assert(variant == 4 || fixture.engine.entry.request[5] == (variant == 1 ? WT_OP_SUBMIT : WT_OP_CANCEL));
        if (variant < 4) {
            assert(WtEngine_Request(&fixture.engine, 0) == 0 && fixture.engine.frame[5] == WT_OP_CANCEL);
            size = Header(&fixture, packet, WT_RESULT_NOT_FOUND, 2, 2, 0);
            assert(WtEngine_Reply(&fixture.engine, packet, size) == 0);
        }
        Mirrored(&fixture, WT_JOURNAL_IDLE); assert(!fixture.removed && fixture.engine.entry.nextCounter == 2);
    }

    /* Another copy used the counter first (perhaps for this very Submit), or
     * any other answer: never abandoned, the save untouched. */
    for (variant = 0; variant < sizeof(refusals) / sizeof(*refusals); ++variant) {
        KeptEscrow(&fixture, WT_INVENTORY_KEPT);
        assert(WtEngine_Request(&fixture.engine, 0) == 0);
        memcpy(before, fixture.banks, sizeof(before));
        /* NOT_FOUND here comes at the wrong counter: not this Cancel's record. */
        size = Header(&fixture, packet, refusals[variant], refusals[variant] == WT_RESULT_NOT_FOUND ? 3 : 2, 2, 0);
        if (refusals[variant] == WT_RESULT_OK) {
            size = Header(&fixture, packet, WT_RESULT_OK, 2, 2, 146); Put(packet + 44, 2, 8);
            Snapshot(&fixture, packet + 52, WT_TRADE_RETURN_READY, WT_DELIVERY_RETURN, 2, fixture.pokemon);
            memcpy(packet + 52, fixture.engine.frame + 80, 16);
        }
        assert(WtEngine_Reply(&fixture.engine, packet, size) != 0 && fixture.engine.blocked);
        assert(fixture.engine.entry.phase == WT_JOURNAL_ESCROW && !fixture.removed);
        assert(memcmp(before, fixture.banks, sizeof(before)) == 0);
        WtEngine_Close(&fixture.engine); Open(&fixture);
        assert(fixture.engine.entry.phase == WT_JOURNAL_ESCROW && fixture.engine.entry.request[5] == WT_OP_CANCEL);
    }

    /* Once the removal is proven and the Submit may have left, nothing abandons it. */
    Init(&fixture, 1, 25); Enroll(&fixture);
    assert(WtEngine_Deposit(&fixture.engine, 0) == 0);
    Mirrored(&fixture, WT_JOURNAL_SUBMIT_READY);
    memcpy(before, fixture.banks, sizeof(before));
    fixture.removeAnswer = fixture.verifyAnswer = WT_INVENTORY_KEPT;
    WtEngine_Close(&fixture.engine); Open(&fixture);
    assert(WtEngine_Settle(&fixture.engine) == 0);
    assert(WtEngine_Request(&fixture.engine, 0) == -1 && fixture.engine.blocked && !fixture.engine.frameSize);
    assert(memcmp(before, fixture.banks, sizeof(before)) == 0);
#endif
}

static void ConsentSurvivesPreferenceChange(void)
{
    Fixture fixture;
    unsigned char pending[WT_JOURNAL_FRAME_MAX];
    Init(&fixture, 1, 25);
    Mirrored(&fixture, WT_JOURNAL_EMPTY);
    assert(fixture.engine.entry.customPreference == WT_CUSTOM_UNSET);
    assert(WtEngine_SetCustomPreference(&fixture.engine, WT_CUSTOM_ON) == 0);
    assert(fixture.banks[0][4] == 2);
    WtEngine_Close(&fixture.engine);
    Open(&fixture);
    assert(fixture.engine.entry.customPreference == WT_CUSTOM_ON);
    Enroll(&fixture);
    assert(fixture.engine.entry.customPreference == WT_CUSTOM_ON);
    fixture.engine.depositAllowCustom = 1;
    assert(WtEngine_Deposit(&fixture.engine, 0) == 0);
    memcpy(pending, fixture.engine.entry.request, sizeof(pending));
    assert(pending[4] == WT_WIRE_VERSION_CUSTOM && pending[224] == 1);
    WtEngine_Close(&fixture.engine);
    Open(&fixture);
    assert(fixture.engine.entry.customPreference == WT_CUSTOM_ON);
    assert(WtEngine_SetCustomPreference(&fixture.engine, WT_CUSTOM_OFF) == 0);
    assert(WtEngine_Request(&fixture.engine, 0) == 0 && fixture.engine.frameSize == 225);
    assert(memcmp(pending, fixture.engine.frame, fixture.engine.frameSize) == 0);
    puts("PASS custom Submit keeps its original consent after a restart and settings change");
}

int main(void)
{
    Fixture friend;
    unsigned char frame[WT_WIRE_REQUEST_MAX];
    Init(&friend, 1, 25);
    Enroll(&friend);
    memcpy(friend.engine.friendCode, "123456789a", sizeof(friend.engine.friendCode));
    friend.engine.depositAllowCustom = 1;
    assert(WtEngine_Deposit(&friend.engine, 0) == 0);
    size_t size = friend.engine.entry.requestLength;
    assert(size == WT_WIRE_REQUEST_HEADER_SIZE + WT_WIRE_SUBMIT_FRIEND_SIZE);
    memcpy(frame, friend.engine.entry.request, size);
    assert(frame[4] == WT_WIRE_VERSION_FRIEND);
    assert(!memcmp(frame + size - WT_WIRE_FRIEND_CODE_SIZE, friend.engine.friendCode, WT_WIRE_FRIEND_CODE_SIZE));
    WtEngine_Close(&friend.engine);
    Open(&friend);
    assert(WtEngine_Request(&friend.engine, 0) == 0);
    assert(friend.engine.frameSize == size && !memcmp(friend.engine.frame, frame, size));
    WtEngine_Close(&friend.engine);
    ConsentSurvivesPreferenceChange();
    InPlaceRestoreRecorded();
    PairAndReturn(); RefusedDelivery(); RejectionAndErrors(); SupersededSubmit(); FailedPersistence(); DeliveryPersistence();
    RejectedCancel(); MatchedCancelRace(); ServerReturn(); LoadedStateAndMismatch(); EnrollmentAndRetirementFaults(); ReadbackAndInventoryFaults();
    DeliveryKindBinding(); LocalSettlement(); RolledBackCopy(); UnknownSave(); UnsentEscrow();
    puts("Recoverable engine: paired delivery, match-cancel race, return, server return, refused delivery, rejection, retries, full-storage restart, stale context, failed persistence, boot settlement, rolled-back copies and unsent escrows passed");
    return 0;
}
