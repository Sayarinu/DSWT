#include "app/model.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/stat.h>
#include <string.h>

#include "adapter/gen5.h"
#include "adapter/gen5_receive.h"
#include "game/twilight.h"
#include "adapter/holdable.h"
#include "core/journal_family.h"
#include "platform/wifi_status.h"
#include "save/journal_save.h"
#include "wonder_trade/boot.h"
#include "wonder_trade/pokemon_codec.h"
#include "wonder_trade/recovery.h"

enum { JOB_NONE, JOB_SCAN, JOB_LOAD, JOB_VISIT, JOB_PAL_PAD };

/* Offsets in a canonical (decrypted, unshuffled) Generation IV Pokémon. */
enum {
    PK_PID = 0x00, PK_SPECIES = 0x08, PK_ITEM = 0x0A, PK_OT_ID = 0x0C, PK_IVS = 0x38,
    PK_FLAGS = 0x40, PK_NICKNAME = 0x48, PK_EXTENSION_SIZE = 100,
    EXT_LEVEL = 4, EXT_CAPSULE = 5, EXT_HP = 6
};

CpSaveImage gCpAppImage;

/* The engine's random source has no argument of its own. */
static CpApp *sApp;

static void Log(CpApp *app, const char *format, ...)
{
    char line[160];
    va_list arguments;
    if (!app->platform->log) return;
    va_start(arguments, format);
    vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    app->platform->log(app->platform->arg, line);
}

static unsigned Read16(const unsigned char *p) { return p[0] | ((unsigned)p[1] << 8); }
static uint32_t Read32(const unsigned char *p) { return Read16(p) | ((uint32_t)Read16(p + 2) << 16); }

static const char *Basename(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int SameFolded(const char *a, const char *b)
{
    for (; *a && *b; ++a, ++b)
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    return *a == *b;
}

static int EndsWithSav(const char *name)
{
    size_t length = strlen(name);
    return length > 4 && name[length - 4] == '.' && tolower((unsigned char)name[length - 3]) == 's'
        && tolower((unsigned char)name[length - 2]) == 'a' && tolower((unsigned char)name[length - 1]) == 'v';
}

/* ---- The save file as save/file.h's CpFile ---------------------------------- */

/* Every read of the save goes to what the card holds (readDurable: raw
 * sectors on the DS), never a cache: CpSaveImage_Verify after a retail write,
 * the adapter's checks and the backup's source must see the card itself.
 * Raw reads are slow per call, so whole windows are read at once and later
 * reads served from the window until the next write or sync, which cannot
 * change the card in between. */
enum { WINDOW_SIZE = 0x8000 };
static struct {
    unsigned char bytes[WINDOW_SIZE];
    uint32_t start;
    int valid;
} sWindow;

static void Invalidate(void) { sWindow.valid = 0; }

static int FileRead(void *context, uint32_t offset, void *data, size_t size)
{
    const CpPlatformFile *file = &((CpApp *)context)->platformFile;
    unsigned char *out = data;
    if (!file->readDurable) return file->readAt(file->arg, offset, data, size) == 0 ? 0 : -1;
    if (offset > CP_SAVE_SIZE || size > CP_SAVE_SIZE - offset) return -1;
    while (size) {
        uint32_t start = offset - offset % WINDOW_SIZE, within = offset - start;
        size_t count = WINDOW_SIZE - within < size ? WINDOW_SIZE - within : size;
        if (!sWindow.valid || sWindow.start != start) {
            Invalidate();
            if (file->readDurable(file->arg, start, sWindow.bytes, WINDOW_SIZE) != 0) return -1;
            sWindow.start = start;
            sWindow.valid = 1;
        }
        memcpy(out, sWindow.bytes + within, count);
        out += count; offset += (uint32_t)count; size -= count;
    }
    return 0;
}

static int FileWrite(void *context, uint32_t offset, const void *data, size_t size)
{
    const CpPlatformFile *file = &((CpApp *)context)->platformFile;
    Invalidate();
    return file->writeAt && file->writeAt(file->arg, offset, data, size) == 0 ? 0 : -1;
}

static int FileSync(void *context)
{
    const CpPlatformFile *file = &((CpApp *)context)->platformFile;
    Invalidate();
    return file->sync && file->sync(file->arg) == 0 ? 0 : -1;
}

static int FileSize(void *context, uint64_t *size)
{
    const CpPlatformFile *file = &((CpApp *)context)->platformFile;
    uint32_t length = 0;
    if (file->size(file->arg, &length) != 0) return -1;
    *size = length;
    return 0;
}

/* The journal writes the same file: its writes and syncs drop the window too. */
static int JournalWrite(void *arg, uint32_t offset, const void *data, size_t size)
{
    (void)arg;
    Invalidate();
    return sApp->platformFile.writeAt(sApp->platformFile.arg, offset, data, size);
}

static int JournalSync(void *arg)
{
    (void)arg;
    Invalidate();
    return sApp->platformFile.sync(sApp->platformFile.arg);
}

/* The paired game's journal area, and its family's journal (core/journal_family.h). */
static const CpJournalArea *JournalArea(const CpApp *app)
{
    return CpSaveJournal_Area(CpApp_Layout(app->game.rom.family));
}

static WtJournalIO JournalIO(CpApp *app)
{
    app->journalFile = app->platformFile;
    if (app->platformFile.writeAt) app->journalFile.writeAt = JournalWrite;
    if (app->platformFile.sync) app->journalFile.sync = JournalSync;
    app->store.file = &app->journalFile;
    app->store.hold = app->platform->hold;
    app->store.error = 0;
    app->store.area = JournalArea(app);
    WtJournalIO io = CpJournal_IO(&app->store, CpSaveJournal_Hash);
    if (app->saveOpen && app->model.saves[app->index].gameCard) io.write = CpJournal_WriteCardBank;
    return io;
}

/* ---- Scan ------------------------------------------------------------------- */

typedef struct ScanState {
    CpApp *app;
    const char *directory;
    char subdirectories[CP_UI_SAVES_MAX][CP_PATH_MAX];
    unsigned subdirectoryCount;
    int twilight, location;
} ScanState;

static ScanState sScan;

/* out = a + b + c; zero when it does not fit. */
static int Join(char out[CP_PATH_MAX], const char *a, const char *b, const char *c)
{
    size_t lengthA = strlen(a), lengthB = strlen(b), lengthC = strlen(c);
    if (lengthA + lengthB + lengthC >= CP_PATH_MAX) return 0;
    memcpy(out, a, lengthA);
    memcpy(out + lengthA, b, lengthB);
    memcpy(out + lengthA + lengthB, c, lengthC + 1);
    return 1;
}

static void AddSave(CpApp *app, const char *path, const char *rom)
{
    char candidates[CP_PAIR_CANDIDATES][CP_PATH_MAX];
    unsigned index = app->result.saveCount;
    if (index >= CP_UI_SAVES_MAX) return;
    CpAppSave *save = &app->saves[index];
    CpUiSave *shown = &app->result.saves[index];
    CpReader reader;
    size_t count, i;
    int opened = 0;
    if (strlen(path) >= sizeof(save->path)) return;
    memset(save, 0, sizeof(*save));
    memset(shown, 0, sizeof(*shown));
    strcpy(save->path, path);
    {
        const char *base = Basename(rom ? rom : path);
        size_t length = strlen(base) - (rom ? 4 : 0);
        if (length >= sizeof(shown->name)) length = sizeof(shown->name) - 1;
        memcpy(shown->name, base, length);
        shown->name[length] = 0;
    }
    shown->status = CP_UI_SAVE_NO_ROM;
    if (rom) {
        strcpy(candidates[0], rom);
        count = 1;
    } else count = CpPair_RomCandidates(path, candidates);
    for (i = 0; i < count && !opened; ++i) {
        if (app->platform->openRom(app->platform->arg, CP_APP_ROM_SCAN, candidates[i], &reader) != 0) continue;
        opened = 1;
        strcpy(save->rom, candidates[i]);
        if (CpRom_Identify(&reader, &save->info) == CP_OK) {
            shown->version = save->info.version;
            shown->language = save->info.language;
            shown->status = CpApp_Layout(save->info.family) ? CP_UI_SAVE_READY : CP_UI_SAVE_UNSUPPORTED;
        } else {
            shown->status = CP_UI_SAVE_UNSUPPORTED;
        }
        app->platform->closeRom(app->platform->arg, CP_APP_ROM_SCAN);
    }
    if (rom && shown->status != CP_UI_SAVE_READY) return;
    Log(app, "scan: %s rom=%s status=%u\n", path, opened ? save->rom : "-", shown->status);
    app->result.saveCount = index + 1;
}

static void ScanEntry(void *context, const char *name, int directory, uint32_t size)
{
    ScanState *scan = context;
    char path[CP_PATH_MAX];
    if (name[0] == '.' || !Join(path, scan->directory, name, directory ? "/" : "")) return;
    if (directory) {
        if (scan->subdirectoryCount < CP_UI_SAVES_MAX && !SameFolded(name, "saves"))
            strcpy(scan->subdirectories[scan->subdirectoryCount++], path);
    } else if (scan->twilight) {
        const char *ext = strrchr(name, '.');
        struct stat info;
        char save[CP_PATH_MAX];
        if (ext && SameFolded(ext, ".nds")
            && CpTwilight_SavePath(scan->app->platform->root, scan->directory, name, scan->location, save)
            && stat(save, &info) == 0 && S_ISREG(info.st_mode) && info.st_size == CP_SAVE_SIZE)
            AddSave(scan->app, save, path);
    } else if (EndsWithSav(name) && size == CP_SAVE_SIZE) {
        AddSave(scan->app, path, NULL);
    }
}

static void ScanDirectory(ScanState *scan, const char *directory)
{
    scan->directory = directory;
    (void)scan->app->platform->list(scan->app->platform->arg, directory, ScanEntry, scan);
}

/* TWiLight Menu++ keeps X.sav in roms/nds/saves/ beside roms/nds/X.nds, or
 * next to the ROM; the companion also looks in its own _nds/dswt/. ROMs one
 * folder down (roms/nds/<folder>/) are searched the same way. */
static int ScanJob(void *arg)
{
    ScanState *scan = &sScan;
    CpApp *app = arg;
    char roms[CP_PATH_MAX], path[CP_PATH_MAX], own[CP_PATH_MAX];
    unsigned i, subdirectories;
    memset(scan, 0, sizeof(*scan));
    scan->app = app;
    app->result.saveCount = 0;
    if (app->platform->gameCard) {
        CpAppSave *card = &app->saves[0];
        memset(card, 0, sizeof(*card));
        int status = app->platform->gameCard(app->platform->arg, &card->info, NULL);
        if (status == CP_OK || status == CP_ERR_IO) {
            app->result.saves[0] = (CpUiSave){ .status = CP_UI_SAVE_READY, .gameCard = 1,
                .version = card->info.version, .language = card->info.language };
            app->result.saveCount = 1;
        }
    }
    if (!Join(roms, app->platform->root, "roms/nds/", "")) return -1;
    struct stat info;
    if (Join(path, app->platform->root, "_nds/TWiLightMenu", "") && stat(path, &info) == 0 && S_ISDIR(info.st_mode)) {
        scan->twilight = 1;
        if (!Join(path, app->platform->root, CP_TWL_SETTINGS, "")) return -1;
        scan->location = CpTwilight_Setting(path, "SRLOADER", "SAVE_LOCATION", CP_TWL_SAVES_FOLDER);
    }
    if (!scan->twilight && Join(path, roms, "saves/", "")) ScanDirectory(scan, path);
    scan->subdirectoryCount = 0;
    ScanDirectory(scan, roms);
    subdirectories = scan->subdirectoryCount;
    for (i = 0; i < subdirectories; ++i) {
        char folder[CP_PATH_MAX];
        strcpy(folder, scan->subdirectories[i]);
        if (!scan->twilight && Join(path, folder, "saves/", "")) ScanDirectory(scan, path);
        ScanDirectory(scan, folder);
        scan->subdirectoryCount = subdirectories;
    }
    scan->twilight = 0; /* Explicit standalone save/ROM pairs. */
    if (Join(own, app->platform->root, "_nds/dswt/", "")) ScanDirectory(scan, own);
    Log(app, "scan: %u saves\n", app->result.saveCount);
    return 0;
}

/* ---- The party, as the screens show it ----------------------------------- */

static void Crypt(unsigned char *bytes, size_t size, uint32_t seed)
{
    size_t i;
    for (i = 0; i + 1 < size; i += 2) {
        seed = seed * UINT32_C(1103515245) + 24691;
        bytes[i] ^= (unsigned char)(seed >> 16);
        bytes[i + 1] ^= (unsigned char)(seed >> 24);
    }
}

static void Empty(uint16_t *text) { text[0] = CP_CHAR_EOS; }

static void ItemName(const CpApp *app, unsigned item, uint16_t out[CP_UI_ITEM_NAME_MAX])
{
    Empty(out);
    if (!item) return;
    /* A name too long for the card leaves the held-item mark alone. */
    if (CpGame_ItemName(&app->game, (uint16_t)item, out, CP_UI_ITEM_NAME_MAX, NULL) != CP_OK) Empty(out);
}

/* Why the adapter refuses a slot, in the order the game's checks run. */
static unsigned Reason(const unsigned char *party, unsigned count, unsigned slot, const unsigned char canonical[WT_POKEMON_SIZE],
    const unsigned char extension[PK_EXTENSION_SIZE])
{
    unsigned item = Read16(canonical + PK_ITEM), usable = 0, i;
    if ((Read32(canonical + PK_IVS) >> 30) & 1) return CP_UI_INELIGIBLE_EGG;
    if (item >= CP_ADAPTER_FIRST_MAIL && item <= CP_ADAPTER_LAST_MAIL) return CP_UI_INELIGIBLE_MAIL;
    if (extension[EXT_CAPSULE]) return CP_UI_INELIGIBLE_CAPSULE;
    for (i = 0; i < count; ++i) {
        const unsigned char *image = party + 8 + i * CP_SAVE_PARTY_STRIDE;
        unsigned char other[WT_POKEMON_SIZE], ext[PK_EXTENSION_SIZE];
        if (i == slot || WtPokemon_Decode(image, other) != 0) continue;
        memcpy(ext, image + WT_POKEMON_SIZE, sizeof(ext));
        Crypt(ext, sizeof(ext), Read32(image));
        if (!((Read32(other + PK_IVS) >> 30) & 1) && Read16(ext + EXT_HP)) ++usable;
    }
    return usable ? CP_UI_INELIGIBLE_OTHER : CP_UI_INELIGIBLE_LAST_USABLE;
}

static void CopyName(uint16_t out[CP_UI_NAME_MAX], const unsigned char *name)
{
    unsigned i;
    for (i = 0; i + 1 < CP_UI_NAME_MAX; ++i) {
        out[i] = (uint16_t)Read16(name + 2 * i);
        if (out[i] == CP_CHAR_EOS) return;
    }
    out[i] = CP_CHAR_EOS;
}

/* Generation V's refusals, as the screens name them. */
static unsigned Gen5Reason(unsigned slot)
{
    switch (CpGen5_Reason(&gCpAppImage, slot)) {
    case CP_GEN5_EGG: return CP_UI_INELIGIBLE_EGG;
    case CP_GEN5_MAIL: return CP_UI_INELIGIBLE_MAIL;
    case CP_GEN5_LAST_USABLE: return CP_UI_INELIGIBLE_LAST_USABLE;
    default: return CP_UI_INELIGIBLE_OTHER;
    }
}

/* Bank numbers in the selected game's own message archive (international, Japanese, Korean). */
static void Summary(const CpGame *game, const unsigned char *box, const unsigned char *ext, CpUiSummary *out)
{
    static const struct { CpMessageBank nature, ability, move; } banks[] = {
        [CP_FAMILY_DP] = {{190,189,189},{552,544,546},{588,575,577}},
        [CP_FAMILY_PLATINUM] = {{202,201,201},{610,604,605},{647,636,637}},
        [CP_FAMILY_HGSS] = {{34,33,33},{720,711,715},{750,739,743}},
        [CP_FAMILY_BW] = {{24,24,24},{182,182,182},{203,203,203}},
        [CP_FAMILY_B2W2] = {{27,27,27},{374,374,374},{403,403,403}}
    };
    if (Read32(box + PK_IVS) & (1u << 30)) return;
    out->hp = Read16(ext + EXT_HP);
    out->level = ext[EXT_LEVEL];
    uint32_t ivs = Read32(box + PK_IVS);
    for (unsigned i = 0; i < 6; ++i) {
        out->stats[i] = Read16(ext + 8 + 2 * i);
        out->iv[i] = (ivs >> (5 * i)) & 31;
        out->ev[i] = box[0x18 + i];
    }
    out->ready = 1;
    if (!game->table) { out->statsOnly = 1; return; }
    unsigned family = game->rom.family;
    unsigned nature = game->table->gen5PersonalSize ? box[0x41] : Read32(box) % 25;
    out->nature[0] = out->ability[0] = out->item[0] = CP_CHAR_EOS;
    CpGame_Message(game, CpGame_Bank(game, &banks[family].nature), nature, out->nature, CP_SUMMARY_NAME, NULL);
    CpGame_Message(game, CpGame_Bank(game, &banks[family].ability), box[0x15], out->ability, CP_SUMMARY_NAME, NULL);
    if (Read16(box + PK_ITEM)) CpGame_ItemName(game, Read16(box + PK_ITEM), out->item, CP_UI_ITEM_NAME_MAX, NULL);
    for (unsigned i = 0; i < 4; ++i) {
        unsigned move = Read16(box + 0x28 + i * 2);
        out->moves[i][0] = CP_CHAR_EOS;
        if (!move) continue;
        CpGame_Message(game, CpGame_Bank(game, &banks[family].move), move, out->moves[i], CP_SUMMARY_NAME, NULL);
        uint8_t base;
        if (CpGame_MovePp(game, move, &base) == CP_OK) {
            unsigned ups = box[0x34 + i];
            out->maxPp[i] = base + base * (ups > 3 ? 3 : ups) / 5;
        }
        out->pp[i] = box[0x30 + i];
    }
}

static int IsShiny(const unsigned char *box)
{
    uint32_t value = Read32(box + PK_PID) ^ Read32(box + PK_OT_ID);
    return ((value & 0xFFFF) ^ (value >> 16)) < 8;
}

static unsigned FillParty(CpApp *app, CpUiPokemon party[CP_UI_PARTY_MAX])
{
    int gen5 = CpGen5_Is(&gCpAppImage);
    unsigned char *general = !gCpAppImage.loaded ? NULL
        : CpSaveImage_Block(&gCpAppImage, gen5 ? gCpAppImage.layout->gen5->partyBlock : 0);
    const unsigned char *list;
    /* A Generation V party Pokémon is 220 bytes; the fields read here are the
     * same in PK4 and PK5, and so is the start of the battle stats. */
    unsigned count, slot, portraits = 0, stride = gen5 ? 220 : CP_SAVE_PARTY_STRIDE;
    memset(party, 0, CP_UI_PARTY_MAX * sizeof(*party));
    if (!general) return 0;
    list = gen5 ? general : general + gCpAppImage.layout->partyOffset;
    count = Read32(list + 4);
    if (Read32(list) != CP_SAVE_PARTY_CAPACITY || count > CP_SAVE_PARTY_CAPACITY) return 0;
    if (count && !app->loaded) CpPartyIcons_Open(&app->icons, &app->game);
    for (slot = 0; slot < count; ++slot) {
        const unsigned char *image = list + 8 + slot * stride;
        unsigned char canonical[WT_POKEMON_SIZE], extension[PK_EXTENSION_SIZE];
        CpUiPokemon *mon = &party[slot];
        Empty(mon->speciesName); Empty(mon->nickname); Empty(mon->itemName);
        if (WtPokemon_Decode(image, canonical) != 0) { mon->ineligible = CP_UI_INELIGIBLE_OTHER; continue; }
        memcpy(extension, image + WT_POKEMON_SIZE, gen5 ? 84 : sizeof(extension));
        Crypt(extension, gen5 ? 84 : sizeof(extension), Read32(image));
        mon->species = (uint16_t)Read16(canonical + PK_SPECIES);
        mon->heldItem = (uint16_t)Read16(canonical + PK_ITEM);
        mon->level = extension[EXT_LEVEL];
        mon->isEgg = (Read32(canonical + PK_IVS) >> 30) & 1;
        mon->gender = (canonical[PK_FLAGS] & 4) ? CP_UI_GENDERLESS : (canonical[PK_FLAGS] & 2) ? CP_UI_FEMALE : CP_UI_MALE;
        mon->shiny = IsShiny(canonical);
        CopyName(mon->nickname, canonical + PK_NICKNAME);
        mon->form = canonical[PK_FLAGS] >> 3;
        const CpUiPokemon *old = &app->model.party[slot];
        if (app->loaded && old->portrait.ready && mon->species == old->species && mon->form == old->form &&
            mon->gender == old->gender && mon->shiny == old->shiny && mon->isEgg == old->isEgg) {
            mon->portrait = old->portrait;
            mon->icon = old->icon;
        } else if (app->game.table) {
            CpPartyIcon_Load(&app->icons, &app->game, mon->species, mon->form, mon->gender == CP_UI_FEMALE, mon->isEgg, &mon->icon);
            CpPortrait_Load(&app->game, mon->species, mon->form, mon->gender == CP_UI_FEMALE,
                            mon->shiny, mon->isEgg, &mon->portrait);
        }
        if (mon->portrait.ready) ++portraits;
        Summary(&app->game, canonical, extension, &mon->summary);
        if (!app->game.table || mon->isEgg || CpGame_SpeciesName(&app->game, mon->species, mon->speciesName, CP_UI_NAME_MAX, NULL) != CP_OK)
            memcpy(mon->speciesName, mon->nickname, sizeof(mon->speciesName));
        if (app->game.table) ItemName(app, mon->heldItem, mon->itemName);
        if (app->model.saves[app->index].gameCard && !app->saveOpen) continue;
        if (!CpAdapter_Eligible(&gCpAppImage, slot))
            mon->ineligible = (uint8_t)(gen5 ? Gen5Reason(slot) : Reason(list, count, slot, canonical, extension));
        else mon->ineligible = CpAdapter_Unique(&gCpAppImage, slot) ? CP_UI_ELIGIBLE : CP_UI_INELIGIBLE_DUPLICATE;
        memset(canonical, 0, sizeof(canonical));
    }
    Log(app, "party: %u of %u sprites ready\n", portraits, count);
    return count;
}

/* ---- Load ----------------------------------------------------------------- */

static int Enrolled(unsigned phase)
{
    return phase != WT_JOURNAL_EMPTY && phase != WT_JOURNAL_ENROLLING;
}

static int ReadPhase(CpApp *app, unsigned *phase, unsigned char saveID[16])
{
    WtJournal journal;
    WtJournalEntry entry;
    int result = WtJournal_Open(&journal, JournalIO(app));
    if (result == 0) result = WtJournal_Read(&journal, &entry);
    if (result == 0) { *phase = entry.phase; memcpy(saveID, entry.saveID, 16); }
    WtJournal_Close(&journal);
    memset(&entry, 0, sizeof(entry));
    return result;
}

/* Backups live in <root>/<stem>-<id>/, where <id> is the first four bytes of
 * the enrolled journal's saveID in hex. The saveID travels with the save: a
 * moved or renamed file keeps its backups, two saves with the same file name
 * in different folders never share a folder, and a restored older copy that
 * enrolls again gets a folder of its own rather than a conflicting one.
 * Backups made before this naming, in <root>/<stem>/, still count when they
 * hold this enrollment. */
size_t CpApp_BackupStem(const char *name, char out[CP_APP_BACKUP_STEM_MAX + 1])
{
    size_t length = strlen(name), i;
    if (EndsWithSav(name)) length -= 4;
    if (length > CP_APP_BACKUP_STEM_MAX) {
        /* Cut before a character, never inside one: back over continuation bytes. */
        length = CP_APP_BACKUP_STEM_MAX;
        while (length > 0 && ((unsigned char)name[length] & 0xC0) == 0x80) --length;
    }
    for (i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)name[i];
        out[i] = c < 0x20 || c == 0x7F || strchr("\\/:*?\"<>|", c) ? '_' : (char)c;
    }
    /* FAT drops trailing dots and spaces from a name. */
    while (length > 0 && (out[length - 1] == '.' || out[length - 1] == ' ')) --length;
    if (!length) { memcpy(out, "save", 4); length = 4; }
    out[length] = 0;
    return length;
}

static void BackupName(const CpApp *app, const unsigned char saveID[16], char out[64])
{
    static const char hex[] = "0123456789abcdef";
    size_t length = CpApp_BackupStem(Basename(app->saves[app->index].path), out), i;
    out[length++] = '-';
    for (i = 0; i < 4; ++i) { out[length++] = hex[saveID[i] >> 4]; out[length++] = hex[saveID[i] & 15]; }
    memcpy(out + length, ".sav", 5);
}

/* The backup contract: a backup taken after enrollment exists before the
 * first edit. One that holds this enrollment (its saveID) already counts;
 * otherwise one is made now. Any failure stops. */
static int Backup(CpApp *app, const unsigned char saveID[16])
{
    const char *legacy = Basename(app->saves[app->index].path);
    char name[64];
    CpBackupResult result;
    int existing;
    if (app->backedUp) return 0;
    BackupName(app, saveID, name);
    existing = CpBackup_HasIdentity(&app->platform->backup, name, saveID);
    if (existing == 0) existing = CpBackup_HasIdentity(&app->platform->backup, legacy, saveID);
    if (existing == 1) {
        Log(app, "backup: one of this enrollment exists\n");
        app->backedUp = 1;
        return 0;
    }
    if (existing < 0) { Log(app, "backup: cannot read the backups\n"); return -1; }
    result = CpBackup_Create(&app->platform->backup, &app->file, name, gCpAppImage.globalCounter);
    Log(app, "backup: counter %lu result %d\n", (unsigned long)gCpAppImage.globalCounter, (int)result);
    if (result != CP_BACKUP_OK) return -1;
    app->backedUp = 1;
    return 0;
}

const CpSaveLayout *CpApp_Layout(CpFamily family)
{
    switch (family) {
    case CP_FAMILY_DP: return &CpSaveLayout_DiamondPearl;
    case CP_FAMILY_PLATINUM: return &CpSaveLayout_Platinum;
    case CP_FAMILY_HGSS: return &CpSaveLayout_HeartGoldSoulSilver;
    case CP_FAMILY_BW: return &CpSaveLayout_BlackWhite;
    case CP_FAMILY_B2W2: return &CpSaveLayout_Black2White2;
    default: return NULL;
    }
}

static int Gen5Family(CpFamily family)
{
    return family == CP_FAMILY_BW || family == CP_FAMILY_B2W2;
}

static int Reload(CpApp *app)
{
    CpFamily family = app->game.rom.family;
    uint32_t magic = Gen5Family(family) ? CP_SAVE_MAGIC_GEN5
        : app->game.rom.language == CP_LANGUAGE_KOREAN ? CP_SAVE_MAGIC_KOREAN : CP_SAVE_MAGIC_INTERNATIONAL;
    /* The journal of the paired game's family, from here until it is unloaded. */
    CpCore_SelectFamily(Gen5Family(family) ? CP_CORE_GEN5 : CP_CORE_GEN4);
    return CpSaveImage_LoadLayout(&gCpAppImage, &app->file, CpApp_Layout(family), magic);
}

static int LoadJob(void *arg)
{
    CpApp *app = arg;
    const CpAppPlatform *platform = app->platform;
    CpAppSave *save = &app->saves[app->index];
    CpSaveResult loaded;
    CpSaveJournalDetection detection;
    unsigned phase = WT_JOURNAL_EMPTY;
    unsigned char saveID[16];
    int boot;
    app->result.loadMessage = Companion_Text_SaveError;
    app->result.recovery = 0;
    if (app->model.saves[app->index].gameCard) {
        CpRomInfo current = {0};
        app->result.loadMessage = Companion_Text_GameCardError;
        if (platform->gameCard(platform->arg, &current, &app->platformFile) != CP_OK ||
            (save->info.buildCode && current.buildCode != save->info.buildCode)) return -1;
        save->info = current;
        app->game.rom = current;
        int opened = platform->openCardTrade
            ? platform->openCardTrade(platform->arg, &current, &app->romReader, &app->platformFile)
            : CP_ERR_UNSUPPORTED;
        if (opened == CP_ERR_UNSUPPORTED) {
            app->game.table = NULL;
            if (platform->previewCardRom && platform->previewCardRom(&app->romReader) == CP_OK &&
                (CpGame_Open(&app->romReader, &app->game) != CP_OK || app->game.rom.buildCode != current.buildCode)) {
                app->game.table = NULL;
                app->game.rom = current;
            }
            loaded = Reload(app);
            Log(app, "slot-1: preview save image %d\n", loaded);
            if (loaded != CP_SAVE_OK) {
                if (loaded == CP_SAVE_NEEDS_GAME_SAVE || loaded == CP_SAVE_INVALID)
                    app->result.loadMessage = Companion_Text_SaveInGameFirst;
                return -1;
            }
            if (app->game.table) {
                app->hasFont = CpGame_Font(&app->game, CP_FONT_SYSTEM, &app->font) == CP_OK;
                if (platform->loadMusic) platform->loadMusic(&app->romReader, current.family);
            }
            app->result.phase = WT_JOURNAL_EMPTY;
            app->result.partyCount = FillParty(app, app->result.party);
            return 0;
        }
        if (opened != CP_OK) {
            app->result.loadMessage = Companion_Text_CardRecovery;
            return -1;
        }
        app->saveOpen = 1;
        snprintf(save->path, sizeof(save->path), "%.4s.sav", current.gameCode);
    } else {
        if (platform->openRom(platform->arg, CP_APP_ROM_GAME, save->rom, &app->romReader) != 0) {
            Log(app, "load: cannot open %s\n", save->rom);
            app->result.loadMessage = Companion_Text_MatchingRomMissing;
            return -1;
        }
        app->romOpen = 1;
    }
    if (CpGame_Open(&app->romReader, &app->game) != CP_OK) {
        Log(app, "load: %s is not a game the companion reads\n", save->rom);
        app->result.loadMessage = Companion_Text_SaveUnsupported;
        return -1;
    }
    if (app->game.rom.buildCode != save->info.buildCode) return -1;
    app->hasFont = CpGame_Font(&app->game, CP_FONT_SYSTEM, &app->font) == CP_OK;
    if (!app->saveOpen && platform->openSave(platform->arg, save->path, &app->platformFile) != 0) {
        Log(app, "load: cannot open %s\n", save->path);
        return -1;
    }
    app->saveOpen = 1;
    app->result.loadMessage = Companion_Text_SaveError;
    loaded = Reload(app);
    Log(app, "load: %s image %d\n", save->path, (int)loaded);
    /* A file the game never saved to, or one it would not load either. */
    if (loaded == CP_SAVE_NEEDS_GAME_SAVE || loaded == CP_SAVE_INVALID) app->result.loadMessage = Companion_Text_SaveInGameFirst;
    if (loaded != CP_SAVE_OK) return -1;
    app->adapter.image = &gCpAppImage;
    app->adapter.file = &app->file;
    app->adapter.holdable = CpAdapter_RomHoldable;
    app->adapter.holdableArg = &app->game;
    app->adapter.version = app->game.rom.version;
    /* Matched deliveries take the game's receive effects from the paired ROM. */
    CpAdapter_RomData(&app->romData, &app->game);
    app->adapter.data = &app->romData;
    /* Black/White and Black 2/White 2: a downloaded musical the game would
     * still load lives where the journal goes; trading would erase it. */
    if (CpGen5_MusicalSaved(&gCpAppImage)) {
        Log(app, "load: the save holds a downloaded musical\n");
        app->result.loadMessage = Companion_Text_MusicalSaved;
        return -1;
    }
    detection = CpSaveJournal_DetectArea(&app->file, JournalArea(app));
    Log(app, "load: journal %s\n", detection == CP_SAVE_JOURNAL_HAS_JOURNAL ? "present"
        : detection == CP_SAVE_JOURNAL_UNUSED ? "unused" : "refused");
    if (detection == CP_SAVE_JOURNAL_REFUSE) return -1;
    app->needsProvision = detection == CP_SAVE_JOURNAL_UNUSED;
    if (app->model.saves[app->index].gameCard && app->needsProvision) {
        unsigned char hash[CP_SAVE_HASH_SIZE];
        char initial[48];
        if (CpSaveImage_Hash(&gCpAppImage, hash) != CP_SAVE_OK) return -1;
        snprintf(initial, sizeof(initial), "%.4s-original-%02x%02x%02x%02x.sav", save->info.gameCode,
            hash[0], hash[1], hash[2], hash[3]);
        if (CpBackup_Create(&platform->backup, &app->file, initial, gCpAppImage.globalCounter) != CP_BACKUP_OK) {
            app->result.loadMessage = Companion_Text_BackupFailed;
            return -1;
        }
    }
    if (detection == CP_SAVE_JOURNAL_HAS_JOURNAL) {
        if (ReadPhase(app, &phase, saveID) != 0) { Log(app, "load: journal read failed\n"); return -1; }
        /* The boot check may finish a trade's local step in the save: back it up first. */
        if (Enrolled(phase) && Backup(app, saveID) != 0) { app->result.loadMessage = Companion_Text_BackupFailed; return -1; }
        boot = WtBoot_Check(&app->adapter, JournalIO(app));
        app->result.recovery = boot != 0;
        if (!gCpAppImage.loaded && Reload(app) != CP_SAVE_OK) return -1;
        if (ReadPhase(app, &phase, saveID) != 0) app->result.recovery = 1;
        Log(app, "load: boot check %d phase %u\n", boot, phase);
    }
    app->result.phase = phase;
    app->result.partyCount = FillParty(app, app->result.party);
    if (platform->loadMusic) platform->loadMusic(&app->romReader, app->game.rom.family);
    app->result.loadMessage = -1;
    return 0;
}

/* ---- Visits ---------------------------------------------------------------- */

static int Random(void *arg, unsigned char *bytes, size_t size)
{
    (void)arg;
    return sApp && sApp->platform->random(sApp->platform->arg, bytes, size) == 0 ? 0 : -1;
}

/* The received Pokémon's card, from what the visit read before its ACK. */
static void FillReceived(CpApp *app)
{
    const WtReceivedPokemon *from = &app->visit.received;
    CpUiReceived *to = &app->result.received;
    unsigned i;
    memset(to, 0, sizeof(*to));
    app->result.hasReceived = app->visit.hasReceived;
    if (!app->visit.hasReceived) return;
    const unsigned char *image = (const unsigned char *)from->image;
    unsigned char box[WT_POKEMON_SIZE], ext[PK_EXTENSION_SIZE] = {0};
    if (WtPokemon_Decode(image, box) == 0) {
        unsigned length = app->visit.receivedLength;
        int valid = 0;
        if (length == sizeof(box)) {
            valid = app->game.table && (app->game.table->gen5PersonalSize
                ? CpReceive5_BoxStats(&app->romData, box, ext)
                : CpReceive_LevelAndStats(&app->romData, box, ext)) == 0;
        } else if (length == 220 || length == 236) {
            memcpy(ext, image + sizeof(box), length - sizeof(box));
            Crypt(ext, length - sizeof(box), Read32(image));
            valid = 1;
        }
        if (valid) Summary(&app->game, box, ext, &to->summary);
    }
    to->species = from->species;
    to->gender = from->gender > CP_UI_GENDERLESS ? CP_UI_GENDERLESS : from->gender;
    to->shiny = from->shiny;
    CpPortrait_Load(&app->game, to->species, from->form, to->gender == CP_UI_FEMALE,
                    to->shiny, 0, &to->portrait);
    to->hasNickname = from->hasNickname != 0;
    to->originalTrainerGender = from->originalTrainerGender;
    for (i = 0; i + 1 < CP_UI_NAME_MAX && i < WT_GAME_NAME_LENGTH + 1; ++i) to->nickname[i] = from->nickname[i];
    to->nickname[CP_UI_NAME_MAX - 1] = CP_CHAR_EOS;
    for (i = 0; i + 1 < CP_UI_TRAINER_MAX && i < WT_GAME_TRAINER_NAME_LENGTH + 1; ++i)
        to->originalTrainer[i] = from->originalTrainer[i];
    to->originalTrainer[CP_UI_TRAINER_MAX - 1] = CP_CHAR_EOS;
    if (CpGame_SpeciesName(&app->game, to->species, to->speciesName, CP_UI_NAME_MAX, NULL) != CP_OK)
        memcpy(to->speciesName, to->nickname, sizeof(to->speciesName));
}

static int Provision(CpApp *app)
{
    unsigned char seed[32];
    WtJournal journal;
    CpSaveJournalDetection detection = CpSaveJournal_DetectArea(&app->file, JournalArea(app));
    int result;
    if (detection == CP_SAVE_JOURNAL_HAS_JOURNAL) { app->needsProvision = 0; return 0; }
    if (detection != CP_SAVE_JOURNAL_UNUSED) return CP_VISIT_ERROR_JOURNAL;
    result = app->platform->seed(app->platform->arg, seed);
    if (result == WT_ENTROPY_WAIT) { app->needsEntropy = 1; memset(seed, 0, sizeof(seed)); return 1; }
    if (result != 0) { memset(seed, 0, sizeof(seed)); return CP_APP_ERROR_ENTROPY; }
    memset(&journal, 0, sizeof(journal));
    result = CpSaveJournal_ProvisionArea(&app->file, JournalArea(app), &journal, JournalIO(app), seed);
    WtJournal_Close(&journal);
    memset(seed, 0, sizeof(seed));
    Log(app, "journal: provisioned %d\n", result);
    if (result != 0) return CP_VISIT_ERROR_JOURNAL;
    app->needsProvision = 0;
    return 0;
}

static void LogVisit(CpApp *app, const char *what, const CpVisit *visit)
{
    Log(app, "visit %s slot=%d action=%u: result=%d phase=%u done=%d ret=%d rej=%d wait=%d sup=%d ref=%d leave=%d\n",
        what, app->slot, app->action, visit->result, visit->phase, visit->completed, visit->returned, visit->rejected,
        visit->waiting, visit->superseded, visit->refused, visit->canLeave);
}

static int RoomCommand(CpApp *app)
{
    WtWireRequest command = {0};
    command.body.room.action = (unsigned char)app->friendAction;
    memcpy(command.body.room.code, app->friendCode, sizeof(app->friendCode));
    if (app->friendAction == WT_FRIEND_CREATE || app->friendAction == WT_FRIEND_JOIN) {
        enum { DP_HGSS_NAME = 0x64, PLATINUM_NAME = 0x68, GEN5_NAME = 4, PUBLIC_ID = 0x10 };
        const CpSaveGen5 *gen5 = gCpAppImage.layout->gen5;
        const unsigned char *player = CpSaveImage_Block(&gCpAppImage, gen5 ? gen5->trainerBlock : 0);
        if (!player) return CP_VISIT_ERROR_JOURNAL;
        player += gen5 ? GEN5_NAME : app->game.rom.family == CP_FAMILY_PLATINUM ? PLATINUM_NAME : DP_HGSS_NAME;
        unsigned char *trainer = command.body.room.trainer;
        for (size_t i = 0; i < WT_WIRE_FRIEND_TRAINER_SIZE - sizeof(uint16_t); i += sizeof(uint16_t)) {
            if (!Read16(player+i) || Read16(player+i) == CP_CHAR_EOS) break;
            memcpy(trainer+i, player+i, sizeof(uint16_t));
        }
        memcpy(trainer + WT_WIRE_FRIEND_TRAINER_SIZE - sizeof(uint16_t), player + PUBLIC_ID, sizeof(uint16_t));
        command.body.room.allowCustom = app->depositAllowCustom;
    }
    if (app->friendAction == WT_FRIEND_OFFER) {
        WtJournalEntry preview = app->engine.entry;
        if (app->slot < 0 || (unsigned)app->slot >= app->model.partyCount ||
            WtGame_Inventory(&app->adapter, WT_INVENTORY_PREPARE_REMOVE, &preview, (unsigned)app->slot) != 0)
            return CP_VISIT_ERROR_DEPOSIT;
        memcpy(command.body.room.pokemon, preview.outgoing, sizeof(preview.outgoing));
        command.body.room.slot = (unsigned char)app->slot;
        command.body.room.level = app->model.party[app->slot].level;
    }
    return CpVisit_Friend(&app->engine, &app->platform->transport, &command, &app->room, &app->roomSession);
}

static void FriendCard(CpApp *app)
{
    const unsigned char *box = app->room.pokemon;
    CpUiReceived *card = &app->result.received;
    unsigned char ext[PK_EXTENSION_SIZE] = {0};
    memset(card, 0, sizeof(*card));
    card->species = Read16(box + PK_SPECIES);
    card->gender = (box[PK_FLAGS] & 4) ? CP_UI_GENDERLESS : (box[PK_FLAGS] & 2) ? CP_UI_FEMALE : CP_UI_MALE;
    card->hasNickname = Read32(box + PK_IVS) >> 31;
    card->shiny = IsShiny(box);
    CopyName(card->nickname, box + PK_NICKNAME);
    if (CpGame_SpeciesName(&app->game, card->species, card->speciesName, CP_UI_NAME_MAX, NULL) != CP_OK)
        memcpy(card->speciesName, card->nickname, sizeof(card->speciesName));
    CpPortrait_Load(&app->game, card->species, box[PK_FLAGS] >> 3, card->gender == CP_UI_FEMALE, card->shiny, 0, &card->portrait);
    if (app->game.table && (app->game.table->gen5PersonalSize
        ? CpReceive5_BoxStats(&app->romData, box, ext) : CpReceive_LevelAndStats(&app->romData, box, ext)) == 0)
        Summary(&app->game, box, ext, &card->summary);
    else card->summary.level = app->room.level;
}

static int VisitJob(void *arg)
{
    CpApp *app = arg;
    WtEngine *engine = &app->engine;
    WtEngineIO io = { &app->adapter, Random, WtGame_Inventory, WtGame_CanHold };
    WtJournalIO journal = JournalIO(app);
    uint32_t build = app->saves[app->index].info.buildCode;
    int result, resumed = 0;
    if (app->model.saves[app->index].gameCard) Log(app, "visit: cartridge save/check started\n");
    memset(&app->visit, 0, sizeof(app->visit));
    app->result.hasReceived = 0;
    app->visitOpened = 0;
    app->visitCanLeave = 0;
    if (CpGen5_Is(&gCpAppImage)) {
        /* As the patched game opens Wonder Trade: the game must never read
         * the journal's area again, and a musical's leftovers go first. */
        result = CpGen5_ReleaseMusical(&app->adapter);
        Log(app, "visit: musical area %d\n", result);
        if (result != 0) {
            /* As a blocked engine: only verified pre-enrollment data may leave. */
            app->visitCanLeave = WtRecovery_Check(JournalIO(app)) == 0;
            if (!gCpAppImage.loaded && Reload(app) != CP_SAVE_OK) app->visitCanLeave = 0;
            return CP_APP_ERROR_SAVE;
        }
    }
    if (app->needsProvision) {
        result = Provision(app);
        if (result != 0) { app->visitCanLeave = 1; return result > 0 ? 0 : result; }
    }
    if (WtEngine_Open(engine, journal, io) != 0) {
        /* Only verified pre-enrollment data may leave, as in the game. */
        app->visitCanLeave = WtRecovery_Check(journal) == 0;
        WtEngine_Close(engine);
        Log(app, "visit: engine blocked\n");
        return CP_VISIT_ERROR_JOURNAL;
    }
    app->visitOpened = 1;
    engine->depositAllowCustom = app->depositAllowCustom;
    if (!app->backedUp) {
        if (!Enrolled(engine->entry.phase)) {
            /* Enroll and reconcile first: a fresh enrollment has nothing to edit. */
            result = CpVisit_Run(engine, &app->adapter, build, -1, 0, &app->platform->transport, &app->visit);
            LogVisit(app, "enroll", &app->visit);
            resumed = 1;
            if (result != 0) goto done;
        }
        if (WtJournal_Read(&engine->journal, &engine->entry) != 0 || !Enrolled(engine->entry.phase)) {
            result = CP_VISIT_ERROR_JOURNAL; goto done;
        }
        if (Backup(app, engine->entry.saveID) != 0) {
            result = CP_APP_ERROR_BACKUP;
            app->visit.phase = engine->entry.phase;
            app->visit.canLeave = WtGame_CanLeave(&app->adapter, &engine->entry);
            goto done;
        }
    }
    if (app->friendAction && app->friendAction != CP_FRIEND_CONFIRM) {
        if (!resumed)
            result = CpVisit_Run(engine, &app->adapter, build, -1, 0, &app->platform->transport, &app->visit);
        if (result == 0) result = RoomCommand(app);
        goto done;
    }
    if (app->friendAction == CP_FRIEND_CONFIRM) memcpy(engine->friendCode, app->friendCode, sizeof(engine->friendCode));
    if (!resumed || app->slot >= 0 || app->action) {
        result = CpVisit_Run(engine, &app->adapter, build, app->slot, app->action, &app->platform->transport, &app->visit);
        LogVisit(app, "run", &app->visit);
    }
    result = app->visit.result;
done:
    app->visitCanLeave = app->visit.canLeave;
    WtEngine_Close(engine);
    if (!gCpAppImage.loaded) {
        /* A failed write unloads the image: read what the card holds again. */
        if (Reload(app) != CP_SAVE_OK) { app->visitCanLeave = 0; if (result == 0) result = CP_APP_ERROR_SAVE; }
    }
    app->result.partyCount = FillParty(app, app->result.party);
    FillReceived(app);
    if (result == 0 && app->friendAction && app->friendAction != CP_FRIEND_CONFIRM && app->room.level) FriendCard(app);
    return result;
}

/* ---- Ops ------------------------------------------------------------------- */

static int Start(CpApp *app, int job, CpAppJob function, WtSeed *journal)
{
    if (app->job || app->platform->start(app->platform->arg, function, app, journal) != 0) return -1;
    app->job = job;
    return 0;
}

static void ClearOutcome(CpUiModel *model)
{
    model->serverTradeState = WT_TRADE_NONE;
    model->completed = model->returned = model->rejected = model->waiting = 0;
    model->superseded = model->needsEntropy = model->refused = model->hasReceived = model->held = 0;
    model->refusal = 0;
    model->error = 0;
}

static void Scan(void *context)
{
    CpApp *app = context;
    app->model.busy = 1;
    if (Start(app, JOB_SCAN, ScanJob, NULL) != 0) {
        app->model.busy = 0;
        app->model.saveCount = 0;
    }
}

static void CloseFiles(CpApp *app)
{
    if (app->platform->stopMusic) app->platform->stopMusic();
    if (app->saveOpen) app->platform->closeSave(app->platform->arg);
    if (app->romOpen) app->platform->closeRom(app->platform->arg, CP_APP_ROM_GAME);
    app->saveOpen = app->romOpen = app->hasFont = 0;
    gCpAppImage.loaded = 0;
    Invalidate();
}

static void Unload(void *context)
{
    CpApp *app = context;
    CpUiModel *model = &app->model;
    if (app->job) return;
    CloseFiles(app);
    memset(&app->room, 0, sizeof(app->room));
    memset(&model->room, 0, sizeof(model->room));
    memset(&app->roomSession, 0, sizeof(app->roomSession));
    app->loaded = app->needsProvision = app->backedUp = app->leaveProven = 0;
    model->palPadCode = 0;
    model->partyCount = 0;
    memset(model->party, 0, sizeof(model->party));
    model->loadMessage = -1;
    model->font = NULL;
    model->recovery = 0;
    model->gameVersion = model->gameLanguage = 0;
    model->tradePhase = WT_JOURNAL_IDLE;
    model->canLeave = 1;
    model->net = CP_UI_NET_CLOSED;
    ClearOutcome(model);
}

static void Load(void *context, unsigned index)
{
    CpApp *app = context;
    CpUiModel *model = &app->model;
    Unload(app);
    model->loadMessage = Companion_Text_SaveError;
    if (index >= model->saveCount) return;
    app->index = index;
    if (model->saves[index].status == CP_UI_SAVE_NO_ROM) { model->loadMessage = Companion_Text_MatchingRomMissing; return; }
    if (model->saves[index].status != CP_UI_SAVE_READY) { model->loadMessage = Companion_Text_SaveUnsupported; return; }
    model->busy = 1;
    if (Start(app, JOB_LOAD, LoadJob, NULL) != 0) model->busy = 0;
}

static int ReadPalPadJob(void *arg)
{
    CpApp *app = arg;
    const CpAppPlatform *platform = app->platform;
    const CpAppSave *save = &app->saves[app->index];
    CpRomInfo rom = save->info;
    if (rom.family != CP_FAMILY_PLATINUM) return -1;
    if (app->model.saves[app->index].gameCard) {
        if (platform->gameCard(platform->arg, &rom, &app->platformFile) != CP_OK
            || rom.buildCode != save->info.buildCode) return -1;
    } else {
        if (!platform->openSaveReadOnly || platform->openSaveReadOnly(platform->arg, save->path, &app->platformFile) != 0) return -1;
        app->saveOpen = 1;
    }
    uint32_t magic = rom.language == CP_LANGUAGE_KOREAN ? CP_SAVE_MAGIC_KOREAN : CP_SAVE_MAGIC_INTERNATIONAL;
    return CpSaveImage_Load(&gCpAppImage, &app->file, magic) == CP_SAVE_OK ? 0 : -1;
}

static void ReadPalPad(void *context, unsigned index)
{
    CpApp *app = context;
    if (app->job) return;
    Unload(app);
    app->model.loadMessage = Companion_Text_SaveError;
    if (index >= app->model.saveCount || app->model.saves[index].status != CP_UI_SAVE_READY) return;
    app->index = index;
    app->model.busy = Start(app, JOB_PAL_PAD, ReadPalPadJob, NULL) == 0;
}

/* ---- Wi-Fi ------------------------------------------------------------------ */

enum { WIFI_IDLE, WIFI_STORED, WIFI_SLOTS, WIFI_SCAN, WIFI_JOIN };
/* Frames between refreshes of the network list. */
#define WIFI_LIST_FRAMES 20

static int HasSetup(const CpAppPlatform *platform)
{
    return platform->wifiScan && platform->wifiNetworks && platform->wifiJoin;
}

/* Start joining one named network with its key. */
static int JoinNetwork(CpApp *app, const CpWifiConfig *network)
{
    unsigned char key[CP_WIFI_KEY_MAX];
    int length = CpWifi_KeyBytes(network->security, network->key, key), result;
    if (length < 0) return -1;
    result = app->platform->wifiJoin(app->platform->arg, network->ssid, key, (size_t)length);
    CpWifiConfig_Wipe(key, sizeof(key));
    return result;
}

/* Join automatically: the stored network first, then the console's saved
 * connections (CpApp_StartWifi says why). */
static int StartAuto(CpApp *app)
{
    const CpAppPlatform *platform = app->platform;
    if (app->wifi.haveConfig && HasSetup(platform) && JoinNetwork(app, &app->wifi.config) == 0) {
        Log(app, "wifi: joining the network stored in the Wi-Fi settings\n");
        app->wifi.phase = WIFI_STORED;
        return 0;
    }
    if (platform->wifiConnect(platform->arg) != 0) {
        app->wifi.phase = WIFI_IDLE;
        return -1;
    }
    Log(app, "wifi: connecting with the console's saved connections\n");
    app->wifi.phase = WIFI_SLOTS;
    return 0;
}

void CpApp_StartWifi(CpApp *app)
{
    if (StartAuto(app) != 0) Log(app, "wifi: cannot start\n");
}

static int FailureCode(unsigned failure)
{
    switch (failure) {
    case CP_WIFI_FAILURE_NOT_FOUND: return CP_APP_ERROR_WIFI_NOT_FOUND;
    case CP_WIFI_FAILURE_REJECTED: return CP_APP_ERROR_WIFI_REJECTED;
    case CP_WIFI_FAILURE_NO_ADDRESS: return CP_APP_ERROR_WIFI_NO_ADDRESS;
    default: return CP_APP_ERROR_WIFI_TIMEOUT;
    }
}

static unsigned LastFailure(const CpApp *app)
{
    const CpAppPlatform *platform = app->platform;
    return platform->wifiFailure ? (unsigned)platform->wifiFailure(platform->arg) : CP_WIFI_FAILURE_TIMEOUT;
}

/* Merge what the scan found into the list: in the order first seen, one row
 * per name (several access points may share one) with the strongest signal. */
static void PublishNetworks(CpApp *app)
{
    static CpWifiNetwork found[CP_UI_NETWORKS_MAX * 2];
    CpUiModel *model = &app->model;
    unsigned count = app->platform->wifiNetworks(app->platform->arg, found, sizeof(found) / sizeof(*found));
    unsigned i, j, bars[CP_UI_NETWORKS_MAX];
    int seen[CP_UI_NETWORKS_MAX] = { 0 }, changed = 0;
    if (count > sizeof(found) / sizeof(*found)) count = sizeof(found) / sizeof(*found);
    for (i = 0; i < count; ++i) {
        found[i].ssid[CP_WIFI_SSID_MAX] = 0;
        if (!found[i].ssid[0]) continue; /* a hidden network has no name to choose */
        for (j = 0; j < model->wifi.count; ++j) if (!strcmp(model->wifi.networks[j].ssid, found[i].ssid)) break;
        if (j == model->wifi.count) {
            if (j == CP_UI_NETWORKS_MAX) continue;
            model->wifi.networks[j] = found[i];
            model->wifi.count++;
            bars[j] = found[i].bars;
            seen[j] = 1;
            changed = 1;
        } else if (!seen[j] || found[i].bars > bars[j]) {
            bars[j] = found[i].bars;
            seen[j] = 1;
        }
    }
    for (j = 0; j < model->wifi.count; ++j)
        if (seen[j] && model->wifi.networks[j].bars != bars[j]) {
            model->wifi.networks[j].bars = (uint8_t)bars[j];
            changed = 1;
        }
    if (changed) model->wifi.revision++;
}

static void Joined(CpApp *app)
{
    CpUiModel *model = &app->model;
    model->wifi.saveFailed = !app->wifi.path[0] || CpWifiConfig_Save(app->wifi.path, &app->wifi.joining) != 0;
    if (!model->wifi.saveFailed) {
        app->wifi.config = app->wifi.joining;
        app->wifi.haveConfig = 1;
        model->wifi.saved = 1;
        memcpy(model->wifi.savedSsid, app->wifi.config.ssid, sizeof(model->wifi.savedSsid));
    }
    Log(app, model->wifi.saveFailed ? "wifi: joined the chosen network; storing it failed\n"
        : "wifi: joined the chosen network and stored it\n");
    CpWifiConfig_Wipe(&app->wifi.joining, sizeof(app->wifi.joining));
    model->wifi.state = CP_UI_NETWORK_JOINED;
}

static void JoinFailed(CpApp *app, int status)
{
    CpUiModel *model = &app->model;
    model->wifi.failure = status == CP_WIFI_OFF ? CP_WIFI_FAILURE_TIMEOUT : LastFailure(app);
    model->wifi.code = status == CP_WIFI_OFF ? CP_APP_ERROR_WIFI_OFF : FailureCode(model->wifi.failure);
    Log(app, "wifi: joining the chosen network failed (code %d)\n", model->wifi.code);
    CpWifiConfig_Wipe(&app->wifi.joining, sizeof(app->wifi.joining));
    model->wifi.state = CP_UI_NETWORK_FAILED;
}

/* Once per frame: follow the attempt under way. */
static void WifiUpdate(CpApp *app)
{
    const CpAppPlatform *platform = app->platform;
    CpUiModel *model = &app->model;
    int status;
    switch (app->wifi.phase) {
    case WIFI_STORED:
    case WIFI_SLOTS:
        status = platform->wifiStatus(platform->arg);
        if (status == CP_WIFI_CONNECTING) return;
        if (status == CP_WIFI_CONNECTED) {
            app->wifi.phase = WIFI_IDLE;
            app->wifi.dropped = 0;
            Log(app, "wifi: connected\n");
            if (app->connecting) {
                app->connecting = 0;
                model->net = CP_UI_NET_READY;
            }
            return;
        }
        if (app->wifi.phase == WIFI_STORED) {
            Log(app, "wifi: the stored network failed (code %d); trying the console's saved connections\n",
                FailureCode(LastFailure(app)));
            if (platform->wifiConnect(platform->arg) == 0) {
                app->wifi.phase = WIFI_SLOTS;
                return;
            }
        }
        app->wifi.phase = WIFI_IDLE;
        Log(app, "wifi: no saved connection worked (%d)\n", status);
        if (app->connecting) {
            app->connecting = 0;
            model->net = CP_UI_NET_ERROR;
            model->error = status == CP_WIFI_OFF ? CP_APP_ERROR_WIFI_OFF : CP_APP_ERROR_WIFI;
            /* The screens offer the Wi-Fi settings. */
            model->wifiError = status != CP_WIFI_OFF;
        }
        return;
    case WIFI_SCAN:
        if (app->wifi.frames++ % WIFI_LIST_FRAMES == 0) PublishNetworks(app);
        return;
    case WIFI_JOIN:
        status = platform->wifiStatus(platform->arg);
        if (status == CP_WIFI_CONNECTING) return;
        app->wifi.phase = WIFI_IDLE;
        if (status == CP_WIFI_CONNECTED) {
            app->wifi.dropped = 0;
            Joined(app);
        } else {
            JoinFailed(app, status);
        }
        return;
    default:
        return;
    }
}

static void WifiScan(void *context)
{
    CpApp *app = context;
    CpUiModel *model = &app->model;
    CpWifiConfig_Wipe(&app->wifi.joining, sizeof(app->wifi.joining));
    model->wifi.state = CP_UI_NETWORK_SCANNING;
    model->wifi.count = 0;
    model->wifi.revision++;
    model->wifi.wpa2 = app->platform->wifiWpa2;
    app->wifi.frames = 0;
    /* The scan ends any attempt and leaves any network: the next connect, or
     * leaving the settings, must connect again. */
    app->wifi.phase = WIFI_IDLE;
    app->wifi.dropped = 1;
    app->connecting = 0;
    if (app->platform->wifiScan(app->platform->arg) != 0) {
        Log(app, "wifi: cannot list networks\n");
        return;
    }
    Log(app, "wifi: listing networks\n");
    app->wifi.phase = WIFI_SCAN;
}

static void WifiJoin(void *context, const char *ssid, unsigned security, const char *key)
{
    CpApp *app = context;
    CpUiModel *model = &app->model;
    CpWifiConfig *joining = &app->wifi.joining;
    CpWifiConfig_Wipe(joining, sizeof(*joining));
    model->wifi.state = CP_UI_NETWORK_JOINING;
    model->wifi.saveFailed = 0;
    app->wifi.phase = WIFI_IDLE;
    joining->security = security;
    if (!ssid || !key || strlen(ssid) > CP_WIFI_SSID_MAX || strlen(key) > CP_WIFI_KEY_MAX) {
        JoinFailed(app, CP_WIFI_FAILED);
        return;
    }
    memcpy(joining->ssid, ssid, strlen(ssid) + 1);
    memcpy(joining->key, key, strlen(key) + 1);
    if (JoinNetwork(app, joining) != 0) {
        JoinFailed(app, CP_WIFI_OFF);
        return;
    }
    Log(app, "wifi: joining the chosen network\n");
    app->wifi.phase = WIFI_JOIN;
}

static void WifiForget(void *context)
{
    CpApp *app = context;
    CpUiModel *model = &app->model;
    model->wifi.forgetFailed = 0;
    if (app->wifi.path[0] && CpWifiConfig_Forget(app->wifi.path) != 0) {
        /* The password is still on the card and would be joined next launch:
         * keep showing it as stored, so the player can retry or delete it. */
        Log(app, "wifi: cannot delete wifi.cfg\n");
        model->wifi.forgetFailed = 1;
        model->wifi.code = CP_APP_ERROR_WIFI_FORGET;
        return;
    }
    Log(app, "wifi: forgot the stored network\n");
    CpWifiConfig_Wipe(&app->wifi.config, sizeof(app->wifi.config));
    app->wifi.haveConfig = 0;
    model->wifi.saved = 0;
    model->wifi.savedSsid[0] = 0;
}

static void WifiLeave(void *context)
{
    CpApp *app = context;
    const CpAppPlatform *platform = app->platform;
    CpWifiConfig_Wipe(&app->wifi.joining, sizeof(app->wifi.joining));
    app->model.wifi.state = CP_UI_NETWORK_IDLE;
    if (app->wifi.phase == WIFI_SCAN || app->wifi.phase == WIFI_JOIN) app->wifi.phase = WIFI_IDLE;
    if (app->wifi.phase == WIFI_IDLE && (app->wifi.dropped || platform->wifiStatus(platform->arg) != CP_WIFI_CONNECTED))
        CpApp_StartWifi(app);
}

static void Connect(void *context)
{
    CpApp *app = context;
    CpUiModel *model = &app->model;
    const CpAppPlatform *platform = app->platform;
    ClearOutcome(model);
    model->wifiError = 0;
    app->closing = 0;
    /* Only what the last check proved: a reconnect never grants leave. */
    model->canLeave = app->leaveProven && !model->recovery;
    if (!app->wifi.dropped && platform->wifiStatus(platform->arg) == CP_WIFI_CONNECTED) {
        model->net = CP_UI_NET_READY;
        return;
    }
    model->net = CP_UI_NET_BUSY;
    app->connecting = 1;
    /* Join the attempt already under way, such as the one started at boot. */
    if (app->wifi.phase == WIFI_STORED || app->wifi.phase == WIFI_SLOTS) return;
    if (StartAuto(app) != 0) {
        Log(app, "wifi: cannot start\n");
        app->connecting = 0;
        model->net = CP_UI_NET_ERROR;
        model->error = CP_APP_ERROR_WIFI_OFF;
    }
}

static void Visit(CpApp *app, int slot, unsigned action)
{
    CpUiModel *model = &app->model;
    ClearOutcome(model);
    if (!app->loaded || !app->platformFile.writeAt || !app->saveOpen) {
        model->net = CP_UI_NET_ERROR;
        model->error = CP_APP_ERROR_SAVE;
        return;
    }
    app->needsEntropy = 0;
    app->slot = slot;
    app->action = action;
    app->depositAllowCustom = model->customPreference == WT_CUSTOM_ON;
    /* As the game's network: nothing may leave until the visit proves it. */
    model->canLeave = 0;
    model->net = CP_UI_NET_BUSY;
    if (Start(app, JOB_VISIT, VisitJob, &app->engine.journal) != 0) {
        model->net = CP_UI_NET_ERROR;
        model->error = CP_APP_ERROR_WORKER;
        model->canLeave = app->leaveProven;
    }
}

static void Trade(void *context, int slot)
{
    CpApp *app = context;
    app->friendAction = 0;
    Visit(app, slot, 0);
}

static void Collect(void *context, int cancel)
{
    CpApp *app = context;
    app->friendAction = 0;
    Visit(app, -1, cancel ? WT_OP_CANCEL : WT_OP_COLLECT);
}

static void FriendTrade(void *context, unsigned action, const unsigned char *code, int slot)
{
    CpApp *app = context;
    app->friendAction = action;
    if (code) memcpy(app->friendCode, code, sizeof(app->friendCode));
    Visit(app, slot, 0);
}

static void Close(void *context)
{
    CpApp *app = context;
    app->connecting = 0;
    if (app->job == JOB_VISIT) {
        app->platform->cancel(app->platform->arg);
        app->closing = 1;
        app->model.net = CP_UI_NET_BUSY;
        return;
    }
    app->model.net = CP_UI_NET_CLOSED;
}

/* ---- Publishing results --------------------------------------------------- */

static void Finish(CpApp *app, int job, int result)
{
    CpUiModel *model = &app->model;
    switch (job) {
    case JOB_SCAN:
        model->saveCount = app->result.saveCount;
        memcpy(model->saves, app->result.saves, sizeof(model->saves));
        model->busy = 0;
        break;
    case JOB_LOAD:
        model->busy = 0;
        model->loadMessage = result == 0 ? -1 : app->result.loadMessage;
        model->saves[app->index].writableCard = model->saves[app->index].gameCard && result == 0 && app->saveOpen;
        if (result != 0) { CloseFiles(app); break; }
        app->loaded = 1;
        model->gameVersion = app->saves[app->index].info.version;
        model->gameLanguage = app->saves[app->index].info.language;
        model->font = app->hasFont ? &app->font : NULL;
        model->recovery = app->result.recovery;
        /* The boot check proved gameplay may resume, or recovery fences it. */
        app->leaveProven = !app->result.recovery;
        model->tradePhase = app->result.phase;
        model->partyCount = app->result.partyCount;
        memcpy(model->party, app->result.party, sizeof(model->party));
        model->canLeave = 1;
        model->net = CP_UI_NET_CLOSED;
        break;
    case JOB_PAL_PAD:
        model->busy = 0;
        if (result == 0) {
            model->palPadCode = CpSaveImage_PalPadCode(&gCpAppImage);
            model->loadMessage = model->palPadCode ? Companion_Text_YourPalPadCode : Companion_Text_NoPalPadCode;
        }
        CloseFiles(app);
        break;
    case JOB_VISIT:
        if (model->saves[app->index].writableCard && app->platformFile.sync(app->platformFile.arg) != 0) {
            app->visitCanLeave = 0;
            result = CP_APP_ERROR_SAVE;
            app->visit.completed = app->visit.returned = app->result.hasReceived = 0;
        }
        model->partyCount = app->result.partyCount;
        memcpy(model->party, app->result.party, sizeof(model->party));
        if (app->visitOpened) model->tradePhase = app->visit.phase;
        model->completed = app->visit.completed;
        model->returned = app->visit.returned;
        model->rejected = app->visit.rejected;
        model->waiting = app->visit.waiting;
        model->serverTradeState = app->visit.serverTradeState;
        model->superseded = app->visit.superseded;
        model->refused = app->visit.refused;
        model->held = app->visit.held;
        model->refusal = app->visit.refusal;
        model->needsEntropy = app->needsEntropy;
        model->hasReceived = app->result.hasReceived;
        model->received = app->result.received;
        model->room = app->room;
        model->canLeave = app->leaveProven = app->visitCanLeave;
        /* Match WT_NET_ERROR_ROLLED_BACK and WT_NET_ERROR_UNKNOWN_SAVE without changing the visit's result. */
        model->error = result == CP_VISIT_ERROR_ROLLED_BACK ? -41 : result == CP_VISIT_ERROR_UNKNOWN_SAVE ? -42 : result;
        if (result == 0) model->recovery = 0;
        if (app->closing) {
            app->closing = 0;
            model->net = CP_UI_NET_CLOSED;
        } else {
            model->net = result == 0 ? CP_UI_NET_RESPONSE : CP_UI_NET_ERROR;
        }
        break;
    default:
        break;
    }
}

static void Update(void *context)
{
    CpApp *app = context;
    const CpAppPlatform *platform = app->platform;
    int result = 0, job = app->job;
    if (platform->frame) platform->frame(platform->arg);
    if (job && platform->finished(platform->arg, &result)) {
        app->job = JOB_NONE;
        Finish(app, job, result);
    }
    WifiUpdate(app);
}

static const CpUiOps kOps = { Scan, Load, Unload, Connect, Trade, Collect, Close, Update,
    WifiScan, WifiJoin, WifiForget, WifiLeave };
/* Without the platform's Wi-Fi settings the screens offer none. */
static const CpUiOps kOpsWithoutSettings = { Scan, Load, Unload, Connect, Trade, Collect, Close, Update,
    NULL, NULL, NULL, NULL };

static const char *const localeCodes[Companion_Language_Count] = {
    "en_US", "fr_FR", "de_DE", "it_IT", "es_ES", "ja_JP", "ko_KR"
};

static int PreferencePath(const CpApp *app, char path[CP_PATH_MAX], const char *name, const char *suffix)
{
    const char *root = app->platform->root;
    return root && *root && Join(path, root, name, suffix);
}

static size_t ReadPreference(const CpApp *app, const char *name, char *value, size_t capacity)
{
    char path[CP_PATH_MAX];
    if (!PreferencePath(app, path, name, "")) return 0;
    FILE *file = fopen(path, "rb");
    if (!file && PreferencePath(app, path, name, ".tmp")) file = fopen(path, "rb");
    if (!file) return 0;
    size_t size = fread(value, 1, capacity, file);
    fclose(file);
    return size;
}

static int StorePreference(const CpApp *app, const char *name, const char *value)
{
    char path[CP_PATH_MAX], temp[CP_PATH_MAX];
    if (!PreferencePath(app, path, name, "") || !PreferencePath(app, temp, name, ".tmp")) return -1;
    FILE *file = fopen(temp, "wb");
    if (!file) return -1;
    int ok = fputs(value, file) >= 0 && fputc('\n', file) != EOF && fflush(file) == 0 && fsync(fileno(file)) == 0;
    if (fclose(file) != 0 || !ok) return -1;
    if (!rename(temp, path)) return 0;
    /* FatFs cannot rename over a file. A cut after removal leaves the synced
     * temporary preference, which ReadPreference also recognizes. */
    if (remove(path) != 0) return -1;
    return rename(temp, path);
}

static CompanionLanguage ReadLanguage(const CpApp *app)
{
    char code[8];
    size_t size = ReadPreference(app, "_nds/dswt/language.cfg", code, sizeof(code));
    for (int i = 0; i < Companion_Language_Count; ++i)
        if (size == 6 && code[5] == '\n' && !memcmp(code, localeCodes[i], 5)) return (CompanionLanguage)i;
    return Companion_Language_Count;
}

static int StoreLanguage(void *context, CompanionLanguage language)
{
    if ((unsigned)language >= Companion_Language_Count) return -1;
    return StorePreference(context, "_nds/dswt/language.cfg", localeCodes[language]);
}

static unsigned char ReadCustom(const CpApp *app)
{
    char value[3];
    if (ReadPreference(app, "_nds/dswt/custom.cfg", value, sizeof(value)) != 2 || value[1] != '\n')
        return WT_CUSTOM_UNSET;
    if (value[0] == '0') return WT_CUSTOM_OFF;
    if (value[0] == '1') return WT_CUSTOM_ON;
    return WT_CUSTOM_UNSET;
}

static int StoreCustom(void *context, int allow)
{
    return StorePreference(context, "_nds/dswt/custom.cfg", allow ? "1" : "0");
}

void CpApp_Init(CpApp *app, const CpAppPlatform *platform, CompanionLanguage uiLanguage)
{
    memset(app, 0, sizeof(*app));
    sApp = app;
    app->platform = platform;
    app->file.context = app;
    app->file.readAt = FileRead;
    app->file.writeAt = FileWrite;
    app->file.sync = FileSync;
    app->file.size = FileSize;
    app->model.ops = HasSetup(platform) ? &kOps : &kOpsWithoutSettings;
    app->model.context = app;
    if (uiLanguage == Companion_Language_Count) uiLanguage = ReadLanguage(app);
    app->model.needsLanguage = uiLanguage == Companion_Language_Count;
    app->model.uiLanguage = app->model.needsLanguage ? Companion_Language_en_US : uiLanguage;
    app->model.storeLanguage = StoreLanguage;
    app->model.customPreference = ReadCustom(app);
    app->model.storeCustom = StoreCustom;
    app->model.friendTrade = FriendTrade;
    app->model.readPalPad = ReadPalPad;
    app->model.loadMessage = -1;
    app->model.canLeave = 1;
    app->model.tradePhase = WT_JOURNAL_IDLE;
    app->model.net = CP_UI_NET_CLOSED;
    app->model.wifi.wpa2 = platform->wifiWpa2;
    /* The network the Wi-Fi settings stored, for StartWifi to join. */
    if (platform->root && platform->root[0]
        && (size_t)snprintf(app->wifi.path, sizeof(app->wifi.path), "%s%s", platform->root, CP_WIFI_CONFIG_PATH)
            < sizeof(app->wifi.path)) {
        int result = CpWifiConfig_Load(app->wifi.path, &app->wifi.config);
        if (result == 0) {
            app->wifi.haveConfig = 1;
            app->model.wifi.saved = 1;
            memcpy(app->model.wifi.savedSsid, app->wifi.config.ssid, sizeof(app->model.wifi.savedSsid));
        } else if (result < 0) {
            Log(app, "wifi: ignoring an unreadable wifi.cfg\n");
        }
    } else {
        app->wifi.path[0] = 0;
    }
}
