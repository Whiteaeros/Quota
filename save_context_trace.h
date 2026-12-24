// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Bounded save-path tracing for the M0.5 probe. Detours call their existing IAT
// target exactly once and only publish fixed records; the reporter does all I/O.
#ifndef STATS_SAVE_CONTEXT_TRACE_H
#define STATS_SAVE_CONTEXT_TRACE_H

#include <wchar.h>

#include "history_persistence.h"

#define SAVE_TRACE_CAPACITY 4096
#define SAVE_PATH_LIMIT 511
#define SAVE_FOLDER_CAPACITY 80
#define SAVE_LEAF_CAPACITY 64
#define SAVE_SENTINEL_BUILDINGS 0x1
#define SAVE_SENTINEL_WORKERS   0x2
#define SAVE_SENTINEL_STATS     0x4
#define SAVE_SENTINEL_ALL       0x7
#define SAVE_TRANSACTION_MAX_OPENS 256
#define SAVE_LINEAGE_EVENT_CAPACITY 32

enum SaveApi
{
    SAVE_EXE_CREATEFILEW,
    SAVE_EXE_FOPEN,
    SAVE_EXE_FOPEN_S,
    SAVE_EXE_WFOPEN,
    SAVE_EXE_WFOPEN_S,
    SAVE_ENGINE_CREATEFILEA,
    SAVE_ENGINE_CREATEFILE2,
    SAVE_ENGINE_FOPEN,
    SAVE_ENGINE_FOPEN_S,
    SAVE_ENGINE_WFOPEN,
};

struct SaveTraceEvent
{
    volatile LONG ready;
    DWORD thread;
    DWORD access;
    int api;
    int succeeded;
    int staging;
    int transactionAction;
    DWORD transactionMask;
    DWORD transactionOpens;
    LONG64 confirmedState;
    DWORD lastError;
    char folder[SAVE_FOLDER_CAPACITY] = {0};
    char leaf[SAVE_LEAF_CAPACITY] = {0};
};

struct SaveLineageEvent
{
    volatile LONG ready;
    LONG64 sourceState;
    char sourceFolder[SAVE_FOLDER_CAPACITY];
    char destinationFolder[SAVE_FOLDER_CAPACITY];
};

static SaveTraceEvent g_saveEvents[SAVE_TRACE_CAPACITY];
static volatile LONG g_saveEventClaims;
static volatile LONG g_saveEventDropped;
// High bits are the confirmed-load sequence; bit 0 is exact SMOKETEST.
static volatile LONG64 g_confirmedLoadState;
// Reusable context mailbox. The bounded trace below is diagnostics only and may
// fill during a long session; production context must not depend on a trace slot.
static char g_confirmedSaveFolders[2][SAVE_FOLDER_CAPACITY];
static volatile LONG64 g_confirmedSaveFolderStates[2];
static SRWLOCK g_saveCandidateLock = SRWLOCK_INIT;
static char g_saveCandidateFolder[SAVE_FOLDER_CAPACITY];
static DWORD g_saveCandidateMask;
static DWORD g_saveCandidateOpens;
static DWORD g_saveCandidateThread;
static ULONGLONG g_saveCandidateStarted;
static SRWLOCK g_saveWriteCandidateLock = SRWLOCK_INIT;
static char g_saveWriteCandidateFolder[SAVE_FOLDER_CAPACITY];
static char g_saveWriteCandidateSource[SAVE_FOLDER_CAPACITY];
static DWORD g_saveWriteCandidateMask;
static DWORD g_saveWriteCandidateOpens;
static DWORD g_saveWriteCandidateThread;
static ULONGLONG g_saveWriteCandidateStarted;
static LONG64 g_saveWriteCandidateSourceState;
static int g_saveWriteCandidateAhead;
static SaveLineageEvent g_saveLineageEvents[SAVE_LINEAGE_EVENT_CAPACITY];
static volatile LONG g_saveLineageWrite;
static volatile LONG g_saveLineageRead;
static volatile LONG g_saveLineageDropped;
// Successful read opens of any save's buildings file, staging copies included,
// whether or not the load that follows is ever confirmed.
static volatile LONG g_saveReadOpens;
static void SettleStagedSavesForLoad(LONG64 state);

static const char* SaveApiName(int api)
{
    static const char* names[] = {
        "exe CreateFileW", "exe fopen", "exe fopen_s", "exe _wfopen",
        "exe _wfopen_s", "engine CreateFileA", "engine CreateFile2",
        "engine fopen", "engine fopen_s", "engine _wfopen",
    };
    return (api >= 0 && api < (int)(sizeof(names) / sizeof(names[0]))) ? names[api] : "unknown";
}

static bool CopyConfirmedSaveFolder(LONG64 state, char* out, size_t capacity)
{
    if (!state || !out || capacity == 0) return false;
    int slot = (int)((state >> 1) & 1);
    if (InterlockedCompareExchange64(&g_confirmedSaveFolderStates[slot], 0, 0) != state)
        return false;
    strncpy_s(out, capacity, g_confirmedSaveFolders[slot], _TRUNCATE);
    MemoryBarrier();
    return InterlockedCompareExchange64(&g_confirmedSaveFolderStates[slot], 0, 0) == state;
}

template<typename C> static char SaveAscii(C value)
{
    unsigned int c = (unsigned int)value;
    return c <= 0x7f ? (char)c : '?';
}

static char SaveLower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

// Windows finds the same folder whatever the case, so a slot is one slot however it is spelt.
static bool SameSaveSlot(const char* left, const char* right)
{
    return _stricmp(left, right) == 0;
}

template<typename C> static bool SaveComponentEquals(const C* text, size_t length, const char* expected)
{
    size_t i = 0;
    for (; expected[i]; i++)
        if (i >= length || SaveLower(SaveAscii(text[i])) != expected[i]) return false;
    return i == length;
}

// What the file system makes of a character when it compares two names. Two spellings of one
// folder must hash alike, and two folders must not, so this is Windows' own table and not a
// linguistic one, which would also equate letters the file system keeps apart.
static wchar_t SaveFold(wchar_t c)
{
    if (c <= 0x7f) return (wchar_t)SaveLower((char)c);
    typedef WCHAR (WINAPI *t_Upcase)(WCHAR);
    static const t_Upcase upcase = (t_Upcase)(void*)GetProcAddress(
        GetModuleHandleA("ntdll.dll"), "RtlUpcaseUnicodeChar");
    return upcase ? upcase(c) : c;
}

// A name with other than ASCII letters in it is told from its neighbours by a hash. Up to
// Wave 1 the hash was of the spelling (`foldCase` false), so one slot could have several.
static bool CopyCanonicalSavePart(const wchar_t* text, size_t length,
                                  char* out, size_t capacity, bool foldCase = true)
{
    if (!length) return false;
    static const char hex[] = "0123456789ABCDEF";
    unsigned hash = 2166136261u;
    bool nonAscii = false;
    for (size_t i = 0; i < length; i++)
    {
        unsigned value = (unsigned)(foldCase ? SaveFold(text[i]) : text[i]);
        hash = (hash ^ (value & 0xff)) * 16777619u;
        hash = (hash ^ ((value >> 8) & 0xff)) * 16777619u;
        if ((unsigned)text[i] > 0x7f) nonAscii = true;
    }
    size_t used = 0;
    size_t reserve = nonAscii ? 9 : 0;
    for (size_t i = 0; i < length; i++)
    {
        unsigned c = (unsigned)text[i];
        if (c == '~')
        {
            if (used + 2 + reserve >= capacity) return false;
            out[used++] = '~';
            out[used++] = '~';
        }
        else
        {
            if (used + 1 + reserve >= capacity) return false;
            out[used++] = c <= 0x7f ? (char)c : '_';
        }
    }
    if (nonAscii)
    {
        out[used++] = '~';
        for (int shift = 28; shift >= 0; shift -= 4) out[used++] = hex[(hash >> shift) & 0xf];
    }
    out[used] = 0;
    return true;
}

static bool CopySavePart(const wchar_t* path, size_t start, size_t end,
                         char* out, size_t capacity, bool foldCase = true)
{
    return end > start && CopyCanonicalSavePart(path + start, end - start, out, capacity, foldCase);
}

static bool CopySavePart(const char* path, size_t start, size_t end,
                         char* out, size_t capacity, bool foldCase = true)
{
    if (end <= start || end - start > 255) return false;
    wchar_t wide[256];
    int count = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, path + start,
                                    (int)(end - start), wide, (int)(sizeof(wide) / sizeof(wide[0])));
    return count > 0 && CopyCanonicalSavePart(wide, (size_t)count, out, capacity, foldCase);
}

// --- Slots whose folder was named by the old hash -------------------------------------------
// Their history is still in that folder. The reporter renames it before anything is read or
// linked under the new name; see PumpOldSlotNames in stats.cpp. A spelling that finds the new
// name already taken keeps its folder: which of two histories is the slot's cannot be told.
#define SAVE_OLD_SLOT_CAPACITY 64
struct OldSlotName
{
    char old[SAVE_FOLDER_CAPACITY];
    char folder[SAVE_FOLDER_CAPACITY];
    int settled;
};
static SRWLOCK g_oldSlotLock = SRWLOCK_INIT;
static OldSlotName g_oldSlots[SAVE_OLD_SLOT_CAPACITY];
static int g_oldSlotCount;

static int FindOldSlotLocked(const char* old)
{
    for (int i = 0; i < g_oldSlotCount; ++i)
        if (strcmp(g_oldSlots[i].old, old) == 0) return i;
    return -1;
}

static void NoteOldSlotName(const char* old, const char* folder)
{
    AcquireSRWLockShared(&g_oldSlotLock);
    bool known = FindOldSlotLocked(old) >= 0;
    ReleaseSRWLockShared(&g_oldSlotLock);
    if (known) return;
    AcquireSRWLockExclusive(&g_oldSlotLock);
    if (FindOldSlotLocked(old) < 0 && g_oldSlotCount < SAVE_OLD_SLOT_CAPACITY)
    {
        OldSlotName* slot = &g_oldSlots[g_oldSlotCount++];
        strcpy_s(slot->old, sizeof(slot->old), old);
        strcpy_s(slot->folder, sizeof(slot->folder), folder);
        slot->settled = 0;
    }
    ReleaseSRWLockExclusive(&g_oldSlotLock);
}

// Whether history that belongs to `folder` may still be under its old name. Every name is
// noted before the save or load that used it is announced.
static bool OldSlotNamePending(const char* folder)
{
    bool pending = false;
    AcquireSRWLockShared(&g_oldSlotLock);
    for (int i = 0; i < g_oldSlotCount && !pending; ++i)
        pending = !g_oldSlots[i].settled && SameSaveSlot(g_oldSlots[i].folder, folder);
    ReleaseSRWLockShared(&g_oldSlotLock);
    return pending;
}

template<typename C> static bool CopySaveSlot(const C* path, size_t start, size_t end, char* folder)
{
    if (!CopySavePart(path, start, end, folder, SAVE_FOLDER_CAPACITY)) return false;
    char old[SAVE_FOLDER_CAPACITY];
    if (CopySavePart(path, start, end, old, sizeof(old), false) && strcmp(old, folder) != 0)
        NoteOldSlotName(old, folder);
    return true;
}

template<typename C> static bool ParseSavePath(const C* path, char* folder, char* leaf, int* staging)
{
    if (!path) return false;

    __try
    {
        size_t length = 0;
        while (length < SAVE_PATH_LIMIT && path[length]) length++;
        if (!length || length == SAVE_PATH_LIMIT) return false;

        for (size_t first = 0; first < length; first++)
        {
            if (first && path[first - 1] != (C)'/' && path[first - 1] != (C)'\\') continue;
            size_t a = first;
            while (a < length && path[a] != (C)'/' && path[a] != (C)'\\') a++;
            bool hasMediaPrefix = SaveComponentEquals(path + first, a - first, "media_soviet");
            bool startsAtSave = SaveComponentEquals(path + first, a - first, "save");
            bool startsAtStaging = SaveComponentEquals(path + first, a - first, "saved_last");
            if (!hasMediaPrefix && !startsAtSave && !startsAtStaging) continue;

            size_t root = first;
            size_t b = a;
            if (hasMediaPrefix)
            {
                if (a == length) continue;
                root = a + 1;
                b = root;
                while (b < length && path[b] != (C)'/' && path[b] != (C)'\\') b++;
                startsAtSave = SaveComponentEquals(path + root, b - root, "save");
                startsAtStaging = SaveComponentEquals(path + root, b - root, "saved_last");
                if (!startsAtSave && !startsAtStaging) continue;
            }

            if (b == length) continue;
            if (startsAtStaging)
            {
                size_t leafStart = b + 1;
                size_t leafEnd = leafStart;
                while (leafEnd < length && path[leafEnd] != (C)'/' && path[leafEnd] != (C)'\\') leafEnd++;
                if (leafEnd != length || !CopySavePart(path, leafStart, leafEnd, leaf, SAVE_LEAF_CAPACITY))
                    return false;
                memcpy(folder, "saved_last", sizeof("saved_last"));
                *staging = 1;
                return true;
            }

            size_t folderStart = b + 1;
            size_t c = folderStart;
            while (c < length && path[c] != (C)'/' && path[c] != (C)'\\') c++;
            if (c == length || !CopySaveSlot(path, folderStart, c, folder)) return false;

            size_t leafStart = c + 1;
            size_t d = leafStart;
            while (d < length && path[d] != (C)'/' && path[d] != (C)'\\') d++;
            if (d != length || !CopySavePart(path, leafStart, d, leaf, SAVE_LEAF_CAPACITY)) return false;
            *staging = 0;
            return true;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
}

static DWORD SaveSentinelBit(const char* leaf)
{
    if (strcmp(leaf, "buildings_game.bin") == 0) return SAVE_SENTINEL_BUILDINGS;
    if (strcmp(leaf, "workers.bin") == 0) return SAVE_SENTINEL_WORKERS;
    if (strcmp(leaf, "stats.ini") == 0) return SAVE_SENTINEL_STATS;
    return 0;
}

static int UpdateSaveTransaction(const char* folder, const char* leaf, int staging,
                                 DWORD access, int succeeded, DWORD* mask, DWORD* opens,
                                 LONG64* confirmedState)
{
    *mask = 0;
    *opens = 0;
    *confirmedState = InterlockedCompareExchange64(&g_confirmedLoadState, 0, 0);
    if (!succeeded || staging || !(access & GENERIC_READ) || (access & GENERIC_WRITE)) return 0;

    DWORD sentinel = SaveSentinelBit(leaf);
    int action = 0;
    DWORD thread = GetCurrentThreadId();
    ULONGLONG now = GetTickCount64();
    AcquireSRWLockExclusive(&g_saveCandidateLock);
    bool candidateValid = g_saveCandidateStarted &&
                          SameSaveSlot(g_saveCandidateFolder, folder) &&
                          g_saveCandidateThread == thread &&
                          now - g_saveCandidateStarted <= 120000;
    if (sentinel == SAVE_SENTINEL_BUILDINGS)
    {
        strcpy_s(g_saveCandidateFolder, sizeof(g_saveCandidateFolder), folder);
        g_saveCandidateMask = SAVE_SENTINEL_BUILDINGS;
        g_saveCandidateOpens = 1;
        g_saveCandidateThread = thread;
        g_saveCandidateStarted = now;
        action = 1;
    }
    else if (!candidateValid)
    {
        ReleaseSRWLockExclusive(&g_saveCandidateLock);
        return 0;
    }
    else g_saveCandidateOpens++;
    if (g_saveCandidateOpens > SAVE_TRANSACTION_MAX_OPENS)
    {
        g_saveCandidateMask = 0;
        g_saveCandidateOpens = 0;
        g_saveCandidateStarted = 0;
        action = 1;
    }
    if (sentinel == SAVE_SENTINEL_WORKERS &&
        g_saveCandidateMask == SAVE_SENTINEL_BUILDINGS)
    {
        g_saveCandidateMask |= SAVE_SENTINEL_WORKERS;
        action = 1;
    }
    else if (sentinel == SAVE_SENTINEL_STATS &&
             g_saveCandidateMask == (SAVE_SENTINEL_BUILDINGS | SAVE_SENTINEL_WORKERS))
    {
        g_saveCandidateMask |= SAVE_SENTINEL_STATS;
        action = 1;
    }
    if (g_saveCandidateMask == SAVE_SENTINEL_ALL)
    {
        LONG64 before = InterlockedCompareExchange64(&g_confirmedLoadState, 0, 0);
        SettleStagedSavesForLoad(before);
        LONG64 sequence = (before >> 1) + 1;
        LONG64 after = (sequence << 1) |
                       (strcmp(folder, "99998 - SMOKETEST") == 0 ? 1 : 0);
        int slot = (int)(sequence & 1);
        strcpy_s(g_confirmedSaveFolders[slot], sizeof(g_confirmedSaveFolders[slot]), folder);
        MemoryBarrier();
        InterlockedExchange64(&g_confirmedSaveFolderStates[slot], after);
        InterlockedExchange64(&g_confirmedLoadState, after);
        *confirmedState = after;
        *mask = SAVE_SENTINEL_ALL;
        *opens = g_saveCandidateOpens;
        g_saveCandidateMask = 0;
        g_saveCandidateOpens = 0;
        g_saveCandidateStarted = 0;
        action = 2;
    }
    else
    {
        *mask = g_saveCandidateMask;
        *opens = g_saveCandidateOpens;
    }
    ReleaseSRWLockExclusive(&g_saveCandidateLock);
    return action;
}

// Notices when the republic being simulated changes without a load being confirmed:
// the player started a new one. Simulation thread only, except where noted.
//
// The calendar cannot answer this alone: a new republic can start on the very day the
// old one was left. The building list can. A building keeps its address and its place
// for as long as it stands, so between two dispatches of one republic almost every
// sampled building is still there, and between two republics almost none is.
//
// Almost, because the player can demolish most of a small town at once. What is left
// then still stands at its address, and the calendar has not moved. A new republic could
// only match that by being allocated a building of the same type at the same address and
// the same place, on the very day the old one was left. Demolishing everything looks like
// a republic being cleared, and is taken for one.
#define WORLD_SETTLE_OBSERVATIONS 30
#define WORLD_ANCHOR_CAPACITY 32
struct WorldAnchor
{
    void* building;
    const void* type;
    int index;
    float x;
    float z;
};
struct WorldWatch
{
    int observed;
    long long ordinal;
    int anchorCount;     // buildings sampled evenly from the last list seen
    WorldAnchor anchors[WORLD_ANCHOR_CAPACITY];
    LONG readOpens;
    LONG64 confirmed;    // the confirmed state the world was last seen under
    int arrival;         // that load has not been seen to replace the world yet
    long long rewoundFrom;
    int rewound;         // dispatches the calendar has spent behind rewoundFrom
    int recentRead;      // counts down from the last dispatch that saw a save being read
    int fromSave;        // a save was read on the way in, so this is not a new republic
    int detached;        // the bound context belongs to a republic that is gone
    int leftCount;       // what that republic looked like, in case it comes back
    long long leftOrdinal;
    WorldAnchor left[WORLD_ANCHOR_CAPACITY];
    int settled;
};
enum WorldVerdict
{
    WORLD_UNCHANGED = 0,
    WORLD_LEFT,          // the bound context just stopped applying
    WORLD_NEEDS_CONTEXT, // a new republic has run long enough to be given one
    WORLD_UNRECOGNISED   // a save was read but never confirmed; reported once
};
enum WorldMatch
{
    WORLD_MATCH_SAME,
    WORLD_MATCH_REWOUND, // the same buildings, but the calendar ran backwards
    WORLD_MATCH_OTHER,
    WORLD_MATCH_UNREADABLE // the list went away while it was being read; says nothing
};
static WorldWatch g_world;
static SRWLOCK g_worldLock = SRWLOCK_INIT; // the save hooks read the watch too

// Both live in stats.cpp, beside the offsets they need. Neither faults, and nothing below
// may either while it holds a lock: nobody would release it.
static bool ReadWorldAnchor(void* building, WorldAnchor* anchor);
static bool ReadLiveWorld(void* const** begin, int* count, long long* ordinal);

// Nothing may be attributed to the bound context while either holds.
static bool WorldSuspended(const WorldWatch* watch)
{
    return watch->detached || watch->rewound;
}

// How many of `anchors` are still in the list, as they were. -1 if it cannot be read.
static int CountStanding(const WorldAnchor* anchors, int anchorCount,
                         void* const* begin, int count)
{
    int standing = 0;
    __try
    {
        for (int i = 0; i < anchorCount; ++i)
        {
            const WorldAnchor* anchor = &anchors[i];
            bool listed = anchor->index < count && begin[anchor->index] == anchor->building;
            for (int at = 0; !listed && at < count; ++at) listed = begin[at] == anchor->building;
            // The address may have been handed to somebody else's building since.
            WorldAnchor now = {};
            if (listed && ReadWorldAnchor(anchor->building, &now) && now.type == anchor->type &&
                now.x == anchor->x && now.z == anchor->z) ++standing;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    return standing;
}

// Samples the list evenly. -1 if it cannot be read.
static int SampleWorld(WorldAnchor* anchors, void* const* begin, int count)
{
    int sampled = 0;
    int samples = count < WORLD_ANCHOR_CAPACITY ? count : WORLD_ANCHOR_CAPACITY;
    __try
    {
        for (int i = 0; i < samples; ++i)
        {
            WorldAnchor* anchor = &anchors[sampled];
            anchor->index = (int)((long long)i * count / samples);
            anchor->building = begin[anchor->index];
            if (ReadWorldAnchor(anchor->building, anchor)) ++sampled;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    return sampled;
}

static WorldMatch MatchWorld(const WorldWatch* watch, long long ordinal,
                             void* const* begin, int count)
{
    if (!watch->observed) return WORLD_MATCH_OTHER;
    // One dispatch advances the calendar by at most a day.
    bool consecutive = ordinal >= watch->ordinal && ordinal <= watch->ordinal + 1;
    // With nothing built the calendar is the only evidence there is.
    if (!watch->anchorCount) return consecutive ? WORLD_MATCH_SAME : WORLD_MATCH_OTHER;
    int standing = CountStanding(watch->anchors, watch->anchorCount, begin, count);
    if (standing < 0) return WORLD_MATCH_UNREADABLE;
    bool most = standing * 2 >= watch->anchorCount;
    if (!most && !(standing && consecutive)) return WORLD_MATCH_OTHER;
    return ordinal < watch->ordinal ? WORLD_MATCH_REWOUND : WORLD_MATCH_SAME;
}

// Slots whose last save could not be queued. What they are linked to is out of date, so
// they must not be read, nor saved from, until they are saved again. Guarded by
// g_saveWriteCandidateLock.
static char g_lostSaves[SAVE_LINEAGE_EVENT_CAPACITY][SAVE_FOLDER_CAPACITY];
static int g_lostSaveCount; // past the capacity, every slot

static int FindLostSave(const char* folder)
{
    if (g_lostSaveCount > SAVE_LINEAGE_EVENT_CAPACITY) return g_lostSaveCount;
    for (int i = 0; i < g_lostSaveCount; ++i)
        if (SameSaveSlot(g_lostSaves[i], folder)) return i;
    return -1;
}

static void LoseSave(const char* folder)
{
    InterlockedIncrement(&g_saveLineageDropped);
    if (FindLostSave(folder) >= 0) return;
    if (g_lostSaveCount < SAVE_LINEAGE_EVENT_CAPACITY)
        strcpy_s(g_lostSaves[g_lostSaveCount], sizeof(g_lostSaves[0]), folder);
    ++g_lostSaveCount;
}

static void ForgetLostSave(const char* folder)
{
    int at = FindLostSave(folder);
    if (at < 0 || at >= g_lostSaveCount) return;
    memmove(g_lostSaves[at], g_lostSaves[--g_lostSaveCount], sizeof(g_lostSaves[0]));
}

static void QueueSaveLineageEvent(LONG64 sourceState, const char* source,
                                  const char* destination)
{
    LONG write = InterlockedCompareExchange(&g_saveLineageWrite, 0, 0);
    LONG read = InterlockedCompareExchange(&g_saveLineageRead, 0, 0);
    // The latest event for a slot decides what it links to. Saying it again changes
    // nothing, and would fill the ring while an association is being retried.
    for (LONG at = write - 1; at >= read; --at)
    {
        const SaveLineageEvent* queued = &g_saveLineageEvents[at % SAVE_LINEAGE_EVENT_CAPACITY];
        if (!SameSaveSlot(queued->destinationFolder, destination)) continue;
        // A slot's name is only the same source while the same context is loaded from it.
        if (queued->sourceState != sourceState || !SameSaveSlot(queued->sourceFolder, source)) break;
        ForgetLostSave(destination);
        return;
    }
    if (write - read >= SAVE_LINEAGE_EVENT_CAPACITY || FindLostSave(source) >= 0)
    {
        LoseSave(destination);
        return;
    }
    SaveLineageEvent* event = &g_saveLineageEvents[write % SAVE_LINEAGE_EVENT_CAPACITY];
    if (InterlockedCompareExchange(&event->ready, 0, 0))
    {
        LoseSave(destination);
        return;
    }
    ForgetLostSave(destination);
    event->sourceState = sourceState;
    strcpy_s(event->sourceFolder, sizeof(event->sourceFolder), source);
    strcpy_s(event->destinationFolder, sizeof(event->destinationFolder), destination);
    MemoryBarrier();
    InterlockedExchange(&event->ready, 1);
    InterlockedExchange(&g_saveLineageWrite, write + 1);
}

// Saves written while nobody could say which history they belong to. Each waits here
// until the republic it was written from has one. Guarded by g_saveWriteCandidateLock.
struct StagedSave
{
    char folder[SAVE_FOLDER_CAPACITY];
    int ahead; // written from a world no dispatch had shown yet
};
static StagedSave g_stagedSaves[SAVE_LINEAGE_EVENT_CAPACITY];
static volatile LONG g_stagedSaveCount;

static void UnstageSaveLocked(const char* folder)
{
    for (int i = 0; i < g_stagedSaveCount; ++i)
        if (SameSaveSlot(g_stagedSaves[i].folder, folder))
        {
            g_stagedSaves[i] = g_stagedSaves[g_stagedSaveCount - 1];
            InterlockedDecrement(&g_stagedSaveCount);
            return;
        }
}

static void StageSaveLocked(const char* folder, int ahead)
{
    UnstageSaveLocked(folder);
    if (g_stagedSaveCount >= SAVE_LINEAGE_EVENT_CAPACITY)
    {
        LoseSave(folder);
        return;
    }
    StagedSave* staged = &g_stagedSaves[g_stagedSaveCount];
    strcpy_s(staged->folder, sizeof(staged->folder), folder);
    staged->ahead = ahead;
    InterlockedIncrement(&g_stagedSaveCount);
}

enum StagedFate
{
    STAGED_LINK,  // to `source`
    STAGED_CLOSE, // to a history of their own, which stays empty
    STAGED_FORGET // leave the slots' existing links alone
};

// Settles every staged save, or with `keepAhead` only those of a world already seen.
static void SettleStagedSaves(StagedFate fate, const char* source, LONG64 state, bool keepAhead)
{
    if (!InterlockedCompareExchange(&g_stagedSaveCount, 0, 0)) return;
    AcquireSRWLockExclusive(&g_saveWriteCandidateLock);
    char closed[SAVE_FOLDER_CAPACITY] = {}, epoch[64];
    if (fate == STAGED_CLOSE)
    {
        // The slot was overwritten by a republic that never got a context. Whatever
        // history the slot used to show is not this republic's.
        static LONG64 sequence;
        if (HistoryPersistenceFormatEpoch(epoch, sizeof(epoch), ++sequence) &&
            _snprintf_s(closed, sizeof(closed), _TRUNCATE, "__closed_%s", epoch) > 0)
            source = closed;
        else source = NULL;
    }
    int kept = 0;
    for (int i = 0; i < g_stagedSaveCount; ++i)
    {
        if (keepAhead && g_stagedSaves[i].ahead) g_stagedSaves[kept++] = g_stagedSaves[i];
        else if (fate != STAGED_FORGET && source)
            QueueSaveLineageEvent(state, source, g_stagedSaves[i].folder);
    }
    InterlockedExchange(&g_stagedSaveCount, kept);
    ReleaseSRWLockExclusive(&g_saveWriteCandidateLock);
}

static void StagedSavesArrived(void)
{
    AcquireSRWLockExclusive(&g_saveWriteCandidateLock);
    for (int i = 0; i < g_stagedSaveCount; ++i) g_stagedSaves[i].ahead = 0;
    ReleaseSRWLockExclusive(&g_saveWriteCandidateLock);
}

static WorldVerdict ObserveWorldLocked(WorldWatch* watch, long long ordinal, void* const* begin,
                                       int count, const WorldAnchor* sample, int sampled,
                                       LONG64 confirmed, LONG64 bound)
{
    LONG readOpens = InterlockedCompareExchange(&g_saveReadOpens, 0, 0);
    if (confirmed != watch->confirmed)
    {
        // A load was confirmed. The world it brings with it is not news.
        watch->confirmed = confirmed;
        watch->arrival = 1;
        watch->detached = watch->rewound = watch->leftCount = 0;
    }
    bool loadPending = (confirmed >> 1) > (bound >> 1);
    if (!loadPending) watch->arrival = 0;
    if (watch->arrival) watch->recentRead = 0; // that is what it was
    else if (readOpens != watch->readOpens)
    {
        watch->recentRead = WORLD_SETTLE_OBSERVATIONS;
        // With nothing bound, whatever is being loaded is what is about to appear.
        if (watch->detached || !confirmed) watch->fromSave = 1;
    }
    else if (watch->recentRead) --watch->recentRead;
    WorldMatch match = ordinal < 0 || sampled < 0 ? WORLD_MATCH_UNREADABLE
                                                  : MatchWorld(watch, ordinal, begin, count);
    if (match == WORLD_MATCH_UNREADABLE) { watch->readOpens = readOpens; return WORLD_UNCHANGED; }
    if (watch->detached && watch->leftCount && ordinal >= watch->leftOrdinal &&
        CountStanding(watch->left, watch->leftCount, begin, count) * 2 >= watch->leftCount)
    {
        // The republic that was left is back: its list was only unusable for a moment. No
        // other republic could show those buildings at those addresses.
        watch->detached = watch->leftCount = watch->fromSave = 0;
        match = WORLD_MATCH_SAME;
    }
    if (match != WORLD_MATCH_OTHER && watch->rewound)
    {
        if (ordinal >= watch->rewoundFrom) watch->rewound = 0;
        else if (++watch->rewound >= WORLD_SETTLE_OBSERVATIONS) match = WORLD_MATCH_OTHER;
    }
    else if (match == WORLD_MATCH_REWOUND)
    {
        // No republic's calendar runs backwards, but one odd reading is not a verdict.
        if (watch->arrival) match = WORLD_MATCH_OTHER;
        else if (watch->detached || !confirmed)
        {
            if (!watch->fromSave) watch->settled = 0; // nothing is bound, so nothing is at stake
        }
        else
        {
            watch->rewound = 1;
            watch->rewoundFrom = watch->ordinal;
        }
    }

    WorldVerdict verdict = WORLD_UNCHANGED;
    if (match == WORLD_MATCH_OTHER)
    {
        bool rewound = watch->rewound != 0;
        SettleStagedSaves(watch->fromSave ? STAGED_FORGET : STAGED_CLOSE, NULL, confirmed, true);
        StagedSavesArrived();
        watch->settled = watch->rewound = 0;
        if (watch->arrival) watch->arrival = watch->fromSave = 0;
        else
        {
            watch->fromSave = watch->recentRead != 0;
            watch->recentRead = 0;
            if (confirmed && !watch->detached)
            {
                watch->detached = 1;
                watch->leftCount = watch->anchorCount;
                watch->leftOrdinal = rewound ? watch->rewoundFrom : watch->ordinal;
                memcpy(watch->left, watch->anchors, sizeof(watch->left));
                verdict = WORLD_LEFT;
            }
        }
    }
    watch->observed = 1;
    watch->ordinal = ordinal;
    watch->readOpens = readOpens;
    watch->anchorCount = sampled;
    memcpy(watch->anchors, sample, sizeof(*sample) * (size_t)sampled);

    if (verdict != WORLD_UNCHANGED || watch->rewound) return verdict;
    if (confirmed && !watch->detached)
    {
        char folder[SAVE_FOLDER_CAPACITY];
        if (InterlockedCompareExchange(&g_stagedSaveCount, 0, 0) &&
            CopyConfirmedSaveFolder(confirmed, folder, sizeof(folder)))
            SettleStagedSaves(STAGED_LINK, folder, confirmed, false);
        return WORLD_UNCHANGED;
    }
    if (watch->settled >= WORLD_SETTLE_OBSERVATIONS) return WORLD_UNCHANGED;
    if (++watch->settled < WORLD_SETTLE_OBSERVATIONS) return WORLD_UNCHANGED;
    return watch->fromSave ? WORLD_UNRECOGNISED : WORLD_NEEDS_CONTEXT;
}

static WorldVerdict ObserveWorld(WorldWatch* watch, int year, int day, void* const* begin,
                                 int count, LONG64 confirmed, LONG64 bound)
{
    long long ordinal = year < 0 || day < 0 ? -1 : (long long)year * 365 + day;
    WorldAnchor sample[WORLD_ANCHOR_CAPACITY] = {};
    int sampled = SampleWorld(sample, begin, count);
    AcquireSRWLockExclusive(&g_worldLock);
    WorldVerdict verdict = ObserveWorldLocked(watch, ordinal, begin, count, sample, sampled,
                                              confirmed, bound);
    ReleaseSRWLockExclusive(&g_worldLock);
    return verdict;
}

// The confirmed state just became `state` because this plugin named the running
// republic, not because the game loaded another one.
static void WorldNamed(WorldWatch* watch, LONG64 state)
{
    AcquireSRWLockExclusive(&g_worldLock);
    watch->confirmed = state;
    watch->arrival = watch->detached = watch->leftCount = 0;
    ReleaseSRWLockExclusive(&g_worldLock);
}

// Which history a save being written right now belongs to. False when that cannot be
// said yet; the save is then staged. The world is compared as it is at this moment: the
// player may have left the old republic and saved the new one between two dispatches.
static bool SaveSource(LONG64 confirmed, char* source, size_t capacity, int* ahead)
{
    AcquireSRWLockShared(&g_worldLock);
    bool suspended = WorldSuspended(&g_world) && g_world.confirmed == confirmed;
    *ahead = g_world.rewound && g_world.confirmed == confirmed;
    // Until a load has been seen to arrive there is nothing to compare its world with.
    if (!confirmed || (g_world.confirmed == confirmed && !g_world.arrival))
    {
        void* const* begin = NULL;
        int count = 0;
        long long ordinal = -1;
        if (!ReadLiveWorld(&begin, &count, &ordinal) ||
            MatchWorld(&g_world, ordinal, begin, count) != WORLD_MATCH_SAME) *ahead = 1;
    }
    ReleaseSRWLockShared(&g_worldLock);
    return confirmed && !suspended && !*ahead &&
           CopyConfirmedSaveFolder(confirmed, source, capacity);
}

// Bind a republic that has never been saved. It gets a private folder name, which
// from here on behaves like any save's: the first save written from it runs through
// the ordinary lineage association and inherits everything recorded so far. Nothing
// is written to disk until there is something to record.
//
// Fails if a load was confirmed since the caller looked, in which case that load wins.
static bool PublishUnsavedContext(LONG64 expectedState, char* folderOut, size_t capacity)
{
    char epoch[64], folder[SAVE_FOLDER_CAPACITY];
    LONG64 sequence = (expectedState >> 1) + 1;
    if (!HistoryPersistenceFormatEpoch(epoch, sizeof(epoch), sequence) ||
        _snprintf_s(folder, sizeof(folder), _TRUNCATE, "__unsaved_%s", epoch) < 0) return false;
    AcquireSRWLockExclusive(&g_saveCandidateLock);
    bool current =
        InterlockedCompareExchange64(&g_confirmedLoadState, 0, 0) == expectedState;
    if (current)
    {
        // What was saved before this republic had a name belongs to it.
        SettleStagedSaves(STAGED_LINK, folder, sequence << 1, false);
        int slot = (int)(sequence & 1);
        LONG64 after = sequence << 1;
        strcpy_s(g_confirmedSaveFolders[slot], sizeof(g_confirmedSaveFolders[slot]), folder);
        MemoryBarrier();
        InterlockedExchange64(&g_confirmedSaveFolderStates[slot], after);
        WorldNamed(&g_world, after);
        InterlockedExchange64(&g_confirmedLoadState, after);
    }
    ReleaseSRWLockExclusive(&g_saveCandidateLock);
    if (current && folderOut) strcpy_s(folderOut, capacity, folder);
    return current;
}

// A load is about to replace the running republic, which never got a context. Its saves
// are queued now, ahead of the confirmation, so none can be read under its old link.
static void SettleStagedSavesForLoad(LONG64 state)
{
    AcquireSRWLockShared(&g_worldLock);
    bool unrecognised = g_world.fromSave != 0;
    ReleaseSRWLockShared(&g_worldLock);
    SettleStagedSaves(unrecognised ? STAGED_FORGET : STAGED_CLOSE, NULL, state, false);
}

static void UpdateSaveWriteTransaction(const char* folder, const char* leaf, int staging,
                                       DWORD access, int succeeded)
{
    if (!succeeded || staging || !(access & GENERIC_WRITE)) return;
    DWORD sentinel = SaveSentinelBit(leaf);
    DWORD thread = GetCurrentThreadId();
    ULONGLONG now = GetTickCount64();
    LONG64 sourceState = InterlockedCompareExchange64(&g_confirmedLoadState, 0, 0);
    char source[SAVE_FOLDER_CAPACITY] = {};
    int ahead = 0;
    if (sentinel == SAVE_SENTINEL_BUILDINGS &&
        !SaveSource(sourceState, source, sizeof(source), &ahead)) source[0] = 0;
    AcquireSRWLockExclusive(&g_saveWriteCandidateLock);
    // A save without a source yet survives the context that will give it one.
    bool candidateValid = g_saveWriteCandidateStarted &&
                          SameSaveSlot(g_saveWriteCandidateFolder, folder) &&
                          g_saveWriteCandidateThread == thread &&
                          (g_saveWriteCandidateSourceState == sourceState ||
                           !g_saveWriteCandidateSource[0]) &&
                          now - g_saveWriteCandidateStarted <= 120000;
    if (sentinel == SAVE_SENTINEL_BUILDINGS)
    {
        strcpy_s(g_saveWriteCandidateFolder, sizeof(g_saveWriteCandidateFolder), folder);
        strcpy_s(g_saveWriteCandidateSource, sizeof(g_saveWriteCandidateSource), source);
        g_saveWriteCandidateMask = SAVE_SENTINEL_BUILDINGS;
        g_saveWriteCandidateOpens = 1;
        g_saveWriteCandidateThread = thread;
        g_saveWriteCandidateStarted = now;
        g_saveWriteCandidateSourceState = sourceState;
        g_saveWriteCandidateAhead = ahead;
    }
    else if (!candidateValid)
    {
        ReleaseSRWLockExclusive(&g_saveWriteCandidateLock);
        return;
    }
    else g_saveWriteCandidateOpens++;
    if (g_saveWriteCandidateOpens > SAVE_TRANSACTION_MAX_OPENS)
    {
        g_saveWriteCandidateMask = 0;
        g_saveWriteCandidateOpens = 0;
        g_saveWriteCandidateStarted = 0;
    }
    else if (sentinel == SAVE_SENTINEL_WORKERS &&
             g_saveWriteCandidateMask == SAVE_SENTINEL_BUILDINGS)
        g_saveWriteCandidateMask |= SAVE_SENTINEL_WORKERS;
    else if (sentinel == SAVE_SENTINEL_STATS &&
             g_saveWriteCandidateMask == (SAVE_SENTINEL_BUILDINGS | SAVE_SENTINEL_WORKERS))
        g_saveWriteCandidateMask |= SAVE_SENTINEL_STATS;
    if (g_saveWriteCandidateMask == SAVE_SENTINEL_ALL)
    {
        if (g_saveWriteCandidateSource[0])
        {
            UnstageSaveLocked(g_saveWriteCandidateFolder);
            QueueSaveLineageEvent(g_saveWriteCandidateSourceState,
                                  g_saveWriteCandidateSource,
                                  g_saveWriteCandidateFolder);
        }
        else StageSaveLocked(g_saveWriteCandidateFolder, g_saveWriteCandidateAhead);
        g_saveWriteCandidateMask = 0;
        g_saveWriteCandidateOpens = 0;
        g_saveWriteCandidateStarted = 0;
    }
    ReleaseSRWLockExclusive(&g_saveWriteCandidateLock);
}

// The oldest event, which stays in the ring until CompleteSaveLineageEvent: until then
// its slot must not be read as a save. See SaveAssociationPending.
static bool PeekSaveLineageEvent(SaveLineageEvent* out)
{
    if (!out) return false;
    LONG read = InterlockedCompareExchange(&g_saveLineageRead, 0, 0);
    if (read == InterlockedCompareExchange(&g_saveLineageWrite, 0, 0)) return false;
    SaveLineageEvent* event = &g_saveLineageEvents[read % SAVE_LINEAGE_EVENT_CAPACITY];
    if (!InterlockedCompareExchange(&event->ready, 0, 0)) return false;
    out->sourceState = event->sourceState;
    memcpy(out->sourceFolder, event->sourceFolder, sizeof(out->sourceFolder));
    memcpy(out->destinationFolder, event->destinationFolder, sizeof(out->destinationFolder));
    return true;
}

static void CompleteSaveLineageEvent(void)
{
    LONG read = InterlockedCompareExchange(&g_saveLineageRead, 0, 0);
    if (read == InterlockedCompareExchange(&g_saveLineageWrite, 0, 0)) return;
    InterlockedExchange(&g_saveLineageEvents[read % SAVE_LINEAGE_EVENT_CAPACITY].ready, 0);
    InterlockedExchange(&g_saveLineageRead, read + 1);
}

// Whether `folder` was saved to and is not linked to that save's history: not yet, or not
// at all because the save was lost. Reporter thread. A save is always queued before a load
// of it is confirmed, so a caller that reads the confirmed state first cannot miss one.
static bool SaveAssociationPending(const char* folder)
{
    if (OldSlotNamePending(folder)) return true;
    LONG write = InterlockedCompareExchange(&g_saveLineageWrite, 0, 0);
    for (LONG at = InterlockedCompareExchange(&g_saveLineageRead, 0, 0); at < write; ++at)
        if (SameSaveSlot(g_saveLineageEvents[at % SAVE_LINEAGE_EVENT_CAPACITY].destinationFolder,
                         folder)) return true;
    AcquireSRWLockShared(&g_saveWriteCandidateLock);
    bool lost = FindLostSave(folder) >= 0;
    ReleaseSRWLockShared(&g_saveWriteCandidateLock);
    return lost;
}

template<typename C> static void PublishSaveEvent(int api, const C* path, DWORD access,
                                                   int succeeded, DWORD lastError)
{
    char folder[SAVE_FOLDER_CAPACITY] = {0};
    char leaf[SAVE_LEAF_CAPACITY] = {0};
    int staging = 0;
    if (!ParseSavePath(path, folder, leaf, &staging)) return;
    if (succeeded && (access & GENERIC_READ) && !(access & GENERIC_WRITE) &&
        SaveSentinelBit(leaf) == SAVE_SENTINEL_BUILDINGS)
        InterlockedIncrement(&g_saveReadOpens);

    DWORD transactionMask = 0;
    DWORD transactionOpens = 0;
    LONG64 confirmedState = 0;
    int transactionAction = UpdateSaveTransaction(folder, leaf, staging, access, succeeded,
                                                   &transactionMask, &transactionOpens,
                                                   &confirmedState);
    UpdateSaveWriteTransaction(folder, leaf, staging, access, succeeded);

    LONG index = InterlockedIncrement(&g_saveEventClaims) - 1;
    if (index < 0 || index >= SAVE_TRACE_CAPACITY)
    {
        InterlockedIncrement(&g_saveEventDropped);
        return;
    }

    SaveTraceEvent* event = &g_saveEvents[index];
    event->thread = GetCurrentThreadId();
    event->access = access;
    event->api = api;
    event->succeeded = succeeded;
    event->staging = staging;
    event->transactionAction = transactionAction;
    event->transactionMask = transactionMask;
    event->transactionOpens = transactionOpens;
    event->confirmedState = confirmedState;
    event->lastError = lastError;
    memcpy(event->folder, folder, sizeof(event->folder));
    memcpy(event->leaf, leaf, sizeof(event->leaf));
    MemoryBarrier();
    InterlockedExchange(&event->ready, 1);
}

static DWORD SaveModeAccess(const char* mode)
{
    DWORD access = 0;
    if (!mode) return access;
    for (size_t i = 0; mode[i] && i < 8; i++)
    {
        if (mode[i] == 'r') access |= GENERIC_READ;
        if (mode[i] == 'w' || mode[i] == 'a') access |= GENERIC_WRITE;
        if (mode[i] == '+') access |= GENERIC_READ | GENERIC_WRITE;
    }
    return access;
}

static DWORD SaveModeAccess(const wchar_t* mode)
{
    DWORD access = 0;
    if (!mode) return access;
    for (size_t i = 0; mode[i] && i < 8; i++)
    {
        if (mode[i] == L'r') access |= GENERIC_READ;
        if (mode[i] == L'w' || mode[i] == L'a') access |= GENERIC_WRITE;
        if (mode[i] == L'+') access |= GENERIC_READ | GENERIC_WRITE;
    }
    return access;
}

typedef HANDLE (WINAPI* StatsCreateFileA)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef HANDLE (WINAPI* StatsCreateFileW)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef HANDLE (WINAPI* StatsCreateFile2)(LPCWSTR, DWORD, DWORD, DWORD, LPCREATEFILE2_EXTENDED_PARAMETERS);
typedef FILE* (__cdecl* StatsFopen)(const char*, const char*);
typedef errno_t (__cdecl* StatsFopenS)(FILE**, const char*, const char*);
typedef FILE* (__cdecl* StatsWfopen)(const wchar_t*, const wchar_t*);
typedef errno_t (__cdecl* StatsWfopenS)(FILE**, const wchar_t*, const wchar_t*);

static StatsCreateFileW nextExeCreateFileW;
static StatsFopen nextExeFopen;
static StatsFopenS nextExeFopenS;
static StatsWfopen nextExeWfopen;
static StatsWfopenS nextExeWfopenS;
static StatsCreateFileA nextEngineCreateFileA;
static StatsCreateFile2 nextEngineCreateFile2;
static StatsFopen nextEngineFopen;
static StatsFopenS nextEngineFopenS;
static StatsWfopen nextEngineWfopen;

// Both roots accepted by ParseSavePath (save and saved_last) contain this
// ASCII substring, even in a relative path. Leave component, slash, slot and
// leaf checks to the parser. Do not read past a NUL or the parser's limit.
template<typename C> static __declspec(noinline) bool ContainsSave(const volatile C* path)
{
    for (size_t i = 0; i + 3 < SAVE_PATH_LIMIT; ++i)
    {
        C c = path[i];
        if (!c) break;
        if ((c == 's' || c == 'S') && SaveLower(SaveAscii(path[i + 1])) == 'a' &&
            SaveLower(SaveAscii(path[i + 2])) == 'v' && SaveLower(SaveAscii(path[i + 3])) == 'e')
            return true;
    }
    return false;
}

// The target may have failed on an invalid path. Keep every speculative
// read in a separate call inside SEH, including in optimized builds.
template<typename C> static __declspec(noinline) bool MightBeSavePath(const C* path)
{
    if (!path) return false;
    __try { return ContainsSave(path); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

#define SAVE_DETOUR_BODY(API, PATH, ACCESS, CALL, OK)      \
    auto result = (CALL);                                   \
    DWORD after = GetLastError();                           \
    if (MightBeSavePath(PATH))                              \
        PublishSaveEvent(API, PATH, ACCESS, (OK), after);   \
    SetLastError(after);                                    \
    return result

static HANDLE WINAPI StatsExeCreateFileW(LPCWSTR p, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa,
                                          DWORD d, DWORD f, HANDLE t)
{ SAVE_DETOUR_BODY(SAVE_EXE_CREATEFILEW, p, a, nextExeCreateFileW(p, a, s, sa, d, f, t), result != INVALID_HANDLE_VALUE); }
static FILE* __cdecl StatsExeFopen(const char* p, const char* m)
{ SAVE_DETOUR_BODY(SAVE_EXE_FOPEN, p, SaveModeAccess(m), nextExeFopen(p, m), result != NULL); }
static errno_t __cdecl StatsExeFopenS(FILE** o, const char* p, const char* m)
{ SAVE_DETOUR_BODY(SAVE_EXE_FOPEN_S, p, SaveModeAccess(m), nextExeFopenS(o, p, m), result == 0 && o && *o); }
static FILE* __cdecl StatsExeWfopen(const wchar_t* p, const wchar_t* m)
{ SAVE_DETOUR_BODY(SAVE_EXE_WFOPEN, p, SaveModeAccess(m), nextExeWfopen(p, m), result != NULL); }
static errno_t __cdecl StatsExeWfopenS(FILE** o, const wchar_t* p, const wchar_t* m)
{ SAVE_DETOUR_BODY(SAVE_EXE_WFOPEN_S, p, SaveModeAccess(m), nextExeWfopenS(o, p, m), result == 0 && o && *o); }
static HANDLE WINAPI StatsEngineCreateFileA(LPCSTR p, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa,
                                             DWORD d, DWORD f, HANDLE t)
{ SAVE_DETOUR_BODY(SAVE_ENGINE_CREATEFILEA, p, a, nextEngineCreateFileA(p, a, s, sa, d, f, t), result != INVALID_HANDLE_VALUE); }
static HANDLE WINAPI StatsEngineCreateFile2(LPCWSTR p, DWORD a, DWORD s, DWORD d,
                                             LPCREATEFILE2_EXTENDED_PARAMETERS e)
{ SAVE_DETOUR_BODY(SAVE_ENGINE_CREATEFILE2, p, a, nextEngineCreateFile2(p, a, s, d, e), result != INVALID_HANDLE_VALUE); }
static FILE* __cdecl StatsEngineFopen(const char* p, const char* m)
{ SAVE_DETOUR_BODY(SAVE_ENGINE_FOPEN, p, SaveModeAccess(m), nextEngineFopen(p, m), result != NULL); }
static errno_t __cdecl StatsEngineFopenS(FILE** o, const char* p, const char* m)
{ SAVE_DETOUR_BODY(SAVE_ENGINE_FOPEN_S, p, SaveModeAccess(m), nextEngineFopenS(o, p, m), result == 0 && o && *o); }
static FILE* __cdecl StatsEngineWfopen(const wchar_t* p, const wchar_t* m)
{ SAVE_DETOUR_BODY(SAVE_ENGINE_WFOPEN, p, SaveModeAccess(m), nextEngineWfopen(p, m), result != NULL); }

#undef SAVE_DETOUR_BODY

static bool PatchSaveImport(HMODULE module, const char* dll, const char* name, void* detour,
                            void** next, const char* label, int* installed)
{
    if (!FindIatSlot(module, dll, name))
    {
        Logf("stats M0.5 save hook MISSING label=%s import=%s!%s", label, dll, name);
        return false;
    }
    if (!PatchIat(module, dll, name, detour, next, label)) return false;
    (*installed)++;
    return true;
}

static bool InstallSaveTraceHooks(int* installed)
{
    *installed = 0;
    bool ok = true;
    ok &= PatchSaveImport(g_exe, "KERNEL32.dll", "CreateFileW", (void*)StatsExeCreateFileW,
                          (void**)&nextExeCreateFileW, "stats exe CreateFileW", installed);
    ok &= PatchSaveImport(g_exe, DLL_STDIO, "fopen", (void*)StatsExeFopen,
                          (void**)&nextExeFopen, "stats exe fopen", installed);
    ok &= PatchSaveImport(g_exe, DLL_STDIO, "fopen_s", (void*)StatsExeFopenS,
                          (void**)&nextExeFopenS, "stats exe fopen_s", installed);
    ok &= PatchSaveImport(g_exe, DLL_STDIO, "_wfopen", (void*)StatsExeWfopen,
                          (void**)&nextExeWfopen, "stats exe _wfopen", installed);
    ok &= PatchSaveImport(g_exe, DLL_STDIO, "_wfopen_s", (void*)StatsExeWfopenS,
                          (void**)&nextExeWfopenS, "stats exe _wfopen_s", installed);

    if (g_engine)
    {
        ok &= PatchSaveImport(g_engine, "KERNEL32.dll", "CreateFileA", (void*)StatsEngineCreateFileA,
                              (void**)&nextEngineCreateFileA, "stats engine CreateFileA", installed);
        ok &= PatchSaveImport(g_engine, "KERNEL32.dll", "CreateFile2", (void*)StatsEngineCreateFile2,
                              (void**)&nextEngineCreateFile2, "stats engine CreateFile2", installed);
        ok &= PatchSaveImport(g_engine, DLL_STDIO, "fopen", (void*)StatsEngineFopen,
                              (void**)&nextEngineFopen, "stats engine fopen", installed);
        ok &= PatchSaveImport(g_engine, DLL_STDIO, "fopen_s", (void*)StatsEngineFopenS,
                              (void**)&nextEngineFopenS, "stats engine fopen_s", installed);
        ok &= PatchSaveImport(g_engine, DLL_STDIO, "_wfopen", (void*)StatsEngineWfopen,
                              (void**)&nextEngineWfopen, "stats engine _wfopen", installed);
    }
    return ok;
}

#endif
