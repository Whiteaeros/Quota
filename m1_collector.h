// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// M1 fixed-buffer collector. The simulation thread performs arithmetic and
// publishes immutable records; the reporter thread owns every filesystem call.
#ifndef STATS_M1_COLLECTOR_H
#define STATS_M1_COLLECTOR_H

#include "history_persistence.h"
#include "history_binning.h"
#include "stats_index.h"

#define M1_RING_CAPACITY 1024
#define M1_MAX_BUCKETS MAX_IDENTITIES
#define M1_RESOURCE_COUNT 63
#define M1_EPOCH_CAPACITY 64
#define M1_PATH_CAPACITY 512
// Ids are handed out one at a time, so a larger one on disk is damage, not an id.
#define M1_MAX_LOGICAL_ID 1000000
#define M1_HISTORY_FILE_CAPACITY 1024 // Larger archives skip seeding, never truncate it.
#define M1_HISTORY_LINES_PER_PUMP 512
#define M1_HISTORY_REQUEST_QUEUE_CAPACITY 16
#define M1_HISTORY_RESPONSE_QUEUE_CAPACITY 4

typedef float (*t_PowerTime)(void*, float, bool, bool);

struct M1EntityRegistration
{
    int buildingType;
    int outputResource;
};

// Eligibility is behavioral, not a display-name comparison: workshop and DLC
// variants can have distinct definition keys while producing the same resource.
static const M1EntityRegistration kM1Entities[] = {
    { FACTORY_TYPE, -1 }, // every factory with at least one output recipe
};
#define M1_ENTITY_COUNT (sizeof(kM1Entities) / sizeof(kM1Entities[0]))

// Native registry order of the 2026-11-24 build, read out of the resource table
// builder at exe+0x2BDDF0: 61 records. kerosene/udmh/n2o4/lox were inserted after
// fuel, so everything from fabric on moved up by 4 relative to 1.1.1.x. The last
// two are standalone descriptors, never vector members.
static constexpr const char* kM1ResourceNames[M1_RESOURCE_COUNT] = {
    "workers", "eletric", "vehicles", "trains", "heat", "gravel", "rawgravel",
    "plants", "steel", "aluminium", "prefabpanels", "bricks", "wood", "oil",
    "chemicals", "coal", "rawcoal", "iron", "rawiron", "bauxite", "rawbauxite",
    "bitumen", "boards", "uranium", "yellowcake", "uf6", "nuclearfuel",
    "nuclearfuelburned", "fuel", "kerosene", "udmh", "n2o4", "lox", "fabric",
    "alcohol", "cement", "alumina", "food", "clothes", "meat", "livestock",
    "asphalt", "concrete", "ecomponents", "mcomponents", "plastics", "eletronics",
    "explosives", "water", "usagewater", "fertiliser_liquid", "waste_gravel",
    "waste_steel", "waste_aluminium", "waste_plastic", "waste_bio", "fertiliser",
    "waste_burnable", "waste_toxic", "waste_other", "waste_ash", "waste_mixed",
    "service_material"
};

struct M1MetricValue
{
    int resource;
    unsigned long long resourceKey;
    int unitKind;
    double quantity;
    double capacity;
    char resourceName[64];
};

struct M1Bucket
{
    int used;
    const void* building;
    int logicalId;
    int generation;
    int year;
    int day;
    double workersNeeded; // sum of targets, not the first setting of the day
    double waterWeight;
    double waterLowWeight;
    double waterQualityWeight;
    double waterQualitySum;
    int ticks;
    double poweredWeight;
    double powerObservedWeight;
    double stateWeight;
    double wasteFullWeight;
    int partial;
    double workers;
    double factor;
    double completion;
    double auxiliaryElectricity;
    int auxiliaryElectricityObserved;
    int outputCount;
    int inputCount;
    int acceptedOutputCount;
    int acceptedInputCount;
    // Part of what this factory transacted today is unknown: the capture missed it, could
    // not read all of it, or the factory itself could not be read. Its accepted totals
    // are then short by an unknown amount, so the day has none.
    int acceptedIncomplete;
    int stockInputCount;
    int stockOutputCount;
    M1MetricValue outputs[MAX_RECIPES];
    M1MetricValue inputs[MAX_RECIPES];
    M1MetricValue acceptedOutputs[MAX_RECIPES];
    M1MetricValue acceptedInputs[MAX_RECIPES];
    M1MetricValue stockInputs[MAX_RECIPES];
    double stockInputWeight[MAX_RECIPES];
    M1MetricValue stockOutputs[MAX_RECIPES];
    double stockOutputWeight[MAX_RECIPES];
    char definition[DEFINITION_NAME_CAPACITY];
};

struct M1ClosedRow
{
    LONG64 loadState;
    char folder[SAVE_FOLDER_CAPACITY];
    char epoch[M1_EPOCH_CAPACITY];
    M1Bucket bucket;
};

struct M1Context
{
    LONG sequence;
    LONG64 loadState;
    int identityCount;
    int nextLogicalId;
    char folder[SAVE_FOLDER_CAPACITY];
    char epoch[M1_EPOCH_CAPACITY];
    IdentityRecord identities[MAX_IDENTITIES];
};

struct M1IdentitySnapshot
{
    LONG sequence;
    LONG64 loadState;
    LONG revision;
    int nextLogicalId;
    char folder[SAVE_FOLDER_CAPACITY];
    IdentityRecord identities[MAX_IDENTITIES];
};

struct M1HistoryRequest
{
    volatile LONG sequence;
    StatsRenderHistoryRequest render;
    int cutoffYear;
    int cutoffDay;
    char folder[SAVE_FOLDER_CAPACITY];
    char currentEpoch[M1_EPOCH_CAPACITY];
};

struct M1HistorySeedFrame
{
    int ticks;
    int line;
    char epoch[M1_EPOCH_CAPACITY];
    StatsRenderDailyFrame frame;
};

struct M1HistorySeedFactory
{
    StatsRenderFactoryRef factory;
    int count;
    int metricObservations[STATS_RENDER_FULL_DAYS][6][STATS_RENDER_METRIC_CAPACITY];
    int capacityObservations[STATS_RENDER_FULL_DAYS][STATS_RENDER_METRIC_CAPACITY];
    int scalarObservations[STATS_RENDER_FULL_DAYS][5];
    M1HistorySeedFrame days[STATS_RENDER_FULL_DAYS];
};

struct M1HistoryBatchFactory
{
    StatsRenderFactoryRef factory;
    int count;
    StatsRenderDailyFrame days[STATS_RENDER_FULL_DAYS];
};

struct M1HistoryBatch
{
    volatile LONG sequence;
    StatsRenderHistoryRequest request;
    long long durableStartOrdinal;
    long long durableEndOrdinal;
    int factoryCount;
    M1HistoryBatchFactory factories[1];
};

struct M1HistoryReader
{
    int active;
    M1HistoryRequest request;
    int fileCount;
    int fileOverflow;
    int fileIndex;
    int line;
    FILE* file;
    int phase;
    int invalid;
    int sourceRank;
    int sourceLastValid;
    long long sourceLastOrdinal;
    long long durableStartOrdinal;
    long long durableEndOrdinal;
    // Mirrors of the shared HistoryBinningPlan. They stay flat fields because
    // the binning self-tests below override bucketWidth directly to exercise a
    // width the range would not have chosen on its own.
    long long selectedStartOrdinal;
    long long selectedEndOrdinal;
    long long bucketWidth;
    // Set while the files are being ranked: a row is checked and dated, not collected.
    int dateOnly;
    long long rowOrdinal;
    HistoryPersistenceProjection projection;
    char paths[M1_HISTORY_FILE_CAPACITY][M1_PATH_CAPACITY];
    char epochs[M1_HISTORY_FILE_CAPACITY][M1_EPOCH_CAPACITY];
    HistoryPersistenceSourceKey sources[M1_HISTORY_FILE_CAPACITY];
    M1HistorySeedFactory factories[1];
};

static M1ClosedRow g_m1Ring[M1_RING_CAPACITY];
static volatile LONG64 g_m1RingHead;
static volatile LONG64 g_m1RingTail;
static volatile LONG g_m1DroppedRows;
static volatile LONG g_m1IoErrors;
static volatile LONG g_m1RowsWritten;
static volatile LONG g_m1PendingGap;
static volatile LONG64 g_m1EligibleSamples;
static volatile LONG64 g_m1IntegratedTicks;
static volatile LONG g_m1InvalidSamples;
static volatile LONG g_m1WriterDisabled;
// Simulation thread only. Buckets append in first-seen order until day/load
// rollover. The durable key is (id, generation); pointer-only gaps go to the
// first bucket for that address, just as in the original array walk.
static M1Bucket g_m1Buckets[M1_MAX_BUCKETS];
static int g_m1BucketCount;
static StatsIndex<M1_MAX_BUCKETS> g_m1ByIdentity;
static StatsIndex<M1_MAX_BUCKETS> g_m1ByBuilding;
static int g_m1BucketYear = -1;
static int g_m1BucketDay = -1;
static int g_m1CurrentDayPartial = 1;
// Factories that had a tick today nothing could be read from, before their bucket opened.
#define M1_GAP_CAPACITY 64
static StatsIndex<M1_GAP_CAPACITY> g_m1AcceptedGaps;
static int g_m1AcceptedGapCount; // past the capacity, every factory
// A dispatch nothing was sampled in, on a day whose buckets are not open yet.
static int g_m1LateGap;
static int g_m1LateGapYear; // -1 if that dispatch could not even be dated
static int g_m1LateGapDay;
static volatile LONG64 g_m1ActiveLoadState;
static char g_m1ActiveFolder[SAVE_FOLDER_CAPACITY];
static char g_m1ActiveEpoch[M1_EPOCH_CAPACITY];
static M1Context g_m1Contexts[2];
static volatile LONG g_m1PublishedContext = -1;
static LONG g_m1ContextWrite;
static M1IdentitySnapshot g_m1IdentitySnapshots[2];
static volatile LONG g_m1PublishedIdentity = -1;
static LONG g_m1IdentityWrite;
static volatile LONG g_m1IdentityRevision;
static LONG g_m1PublishedIdentityRevision;
static M1HistoryRequest g_m1HistoryRequests[M1_HISTORY_REQUEST_QUEUE_CAPACITY];
static volatile LONG64 g_m1HistoryRequestHead;
static volatile LONG64 g_m1HistoryRequestTail;
static M1HistoryBatch g_m1HistoryBatches[M1_HISTORY_RESPONSE_QUEUE_CAPACITY];
static volatile LONG64 g_m1HistoryBatchHead;
static volatile LONG64 g_m1HistoryBatchTail;
static LONG g_m1HistoryConsumedId;
static M1HistoryBatch g_m1HistoryConsumeScratch;

static bool M1CopyStable(void* destination, const void* source, size_t bytes,
                         volatile LONG* sequence)
{
    for (int attempt = 0; attempt < 4; attempt++)
    {
        LONG before = InterlockedCompareExchange(sequence, 0, 0);
        if (before & 1) continue;
        memcpy(destination, source, bytes);
        MemoryBarrier();
        LONG after = InterlockedCompareExchange(sequence, 0, 0);
        if (before == after && !(after & 1)) return true;
    }
    return false;
}

static void M1SafeFolder(const char* folder, char* out, size_t capacity)
{
    size_t used = 0;
    for (size_t i = 0; folder[i] && used + 1 < capacity; i++)
    {
        unsigned char c = (unsigned char)folder[i];
        out[used++] = (c < 32 || strchr("<>:\"/\\|?*", c)) ? '_' : (char)c;
    }
    if (!used && capacity > 1) out[used++] = '_';
    out[used] = 0;
}

static bool M1EnsureDirectory(const char* path)
{
    if (CreateDirectoryA(path, NULL)) return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}

static bool M1WriteAll(HANDLE file, const void* data, DWORD size);

static bool M1SafeComponent(const char* value)
{
    if (!value || !value[0] || strnlen_s(value, SAVE_FOLDER_CAPACITY) >= SAVE_FOLDER_CAPACITY)
        return false;
    char safe[SAVE_FOLDER_CAPACITY];
    M1SafeFolder(value, safe, sizeof(safe));
    return strcmp(value, safe) == 0;
}

static bool M1RawContextDirectory(const char* folder, char* out, size_t capacity,
                                  bool create)
{
    char safe[SAVE_FOLDER_CAPACITY];
    M1SafeFolder(folder, safe, sizeof(safe));
    char root[M1_PATH_CAPACITY];
    if (_snprintf_s(root, sizeof(root), _TRUNCATE, "%s\\stats", H->baseDir) < 0) return false;
    if (create && !M1EnsureDirectory(root)) return false;
    if (_snprintf_s(out, capacity, _TRUNCATE, "%s\\%s", root, safe) < 0) return false;
    return !create || M1EnsureDirectory(out);
}

enum M1LineageRead { M1_LINEAGE_MISSING, M1_LINEAGE_VALID, M1_LINEAGE_INVALID };

static M1LineageRead M1ReadLineage(const char* folder, char* lineage, size_t capacity)
{
    char directory[M1_PATH_CAPACITY], path[M1_PATH_CAPACITY];
    if (!M1RawContextDirectory(folder, directory, sizeof(directory), false) ||
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\factory_lineage.v1", directory) < 0)
        return M1_LINEAGE_INVALID;
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE)
    {
        DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND
            ? M1_LINEAGE_MISSING : M1_LINEAGE_INVALID;
    }
    char content[SAVE_FOLDER_CAPACITY + 16] = {};
    DWORD read = 0;
    bool ok = ReadFile(file, content, sizeof(content) - 1, &read, NULL) != 0;
    CloseHandle(file);
    static const char prefix[] = "FACTLINE1\n";
    if (!ok || read <= sizeof(prefix) - 1 ||
        memcmp(content, prefix, sizeof(prefix) - 1) != 0) return M1_LINEAGE_INVALID;
    size_t length = read - (sizeof(prefix) - 1);
    while (length && (content[sizeof(prefix) - 1 + length - 1] == '\r' ||
                      content[sizeof(prefix) - 1 + length - 1] == '\n')) --length;
    if (!length || length >= capacity) return M1_LINEAGE_INVALID;
    memcpy(lineage, content + sizeof(prefix) - 1, length);
    lineage[length] = 0;
    return M1SafeComponent(lineage) ? M1_LINEAGE_VALID : M1_LINEAGE_INVALID;
}

// `loadState` is the context that named the folder, or 0 for its link as it is now. See
// HistoryPersistenceRememberSlot.
static bool M1ResolveFolder(const char* folder, char* resolved, size_t capacity,
                            LONG64 loadState = 0)
{
    if (!folder || !resolved || !M1SafeComponent(folder)) return false;
    if (HistoryPersistenceSlotAsOf("factory", folder, loadState, resolved, capacity))
        return resolved[0] != 0;
    char current[SAVE_FOLDER_CAPACITY];
    strcpy_s(current, sizeof(current), folder);
    char visited[8][SAVE_FOLDER_CAPACITY] = {};
    for (int depth = 0; depth < 8; ++depth)
    {
        for (int prior = 0; prior < depth; ++prior)
            if (_stricmp(visited[prior], current) == 0) return false;
        strcpy_s(visited[depth], sizeof(visited[depth]), current);
        char next[SAVE_FOLDER_CAPACITY] = {};
        M1LineageRead result = M1ReadLineage(current, next, sizeof(next));
        if (result == M1_LINEAGE_MISSING)
        {
            strncpy_s(resolved, capacity, current, _TRUNCATE);
            return true;
        }
        if (result != M1_LINEAGE_VALID) return false;
        strcpy_s(current, sizeof(current), next);
    }
    return false;
}

static bool M1ContextDirectory(const char* folder, char* out, size_t capacity, LONG64 loadState)
{
    char resolved[SAVE_FOLDER_CAPACITY];
    return M1ResolveFolder(folder, resolved, sizeof(resolved), loadState) &&
           M1RawContextDirectory(resolved, out, capacity, true);
}

static bool M1IsLineageFolder(const char* folder)
{
    if (!folder || strncmp(folder, "__factory_lineage_", 18) != 0) return false;
    char directory[M1_PATH_CAPACITY], path[M1_PATH_CAPACITY];
    if (!M1RawContextDirectory(folder, directory, sizeof(directory), false) ||
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\factory_owner.v1", directory) < 0)
        return false;
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    char content[16] = {};
    DWORD read = 0;
    bool ok = ReadFile(file, content, sizeof(content), &read, NULL) != 0 &&
              read == sizeof("FACTOWNER1\n") - 1 &&
              memcmp(content, "FACTOWNER1\n", sizeof("FACTOWNER1\n") - 1) == 0;
    CloseHandle(file);
    return ok;
}

static bool M1WriteLineageOwner(const char* lineage)
{
    char directory[M1_PATH_CAPACITY], path[M1_PATH_CAPACITY];
    if (!M1RawContextDirectory(lineage, directory, sizeof(directory), true) ||
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\factory_owner.v1", directory) < 0)
        return false;
    HANDLE file = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    static const char content[] = "FACTOWNER1\n";
    bool ok = M1WriteAll(file, content, sizeof(content) - 1) && FlushFileBuffers(file);
    CloseHandle(file);
    return ok;
}

static bool M1WriteLineage(const char* destination, const char* lineage)
{
    if (!M1SafeComponent(destination) || !M1SafeComponent(lineage) ||
        !M1IsLineageFolder(lineage)) return false;
    char directory[M1_PATH_CAPACITY], path[M1_PATH_CAPACITY], temp[M1_PATH_CAPACITY];
    if (!M1RawContextDirectory(destination, directory, sizeof(directory), true) ||
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\factory_lineage.v1", directory) < 0 ||
        _snprintf_s(temp, sizeof(temp), _TRUNCATE, "%s.tmp", path) < 0) return false;
    char content[SAVE_FOLDER_CAPACITY + 16];
    int length = _snprintf_s(content, sizeof(content), _TRUNCATE, "FACTLINE1\n%s\n", lineage);
    if (length <= 0) return false;
    HANDLE file = CreateFileA(temp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    bool ok = M1WriteAll(file, content, (DWORD)length) && FlushFileBuffers(file);
    CloseHandle(file);
    if (ok) ok = MoveFileExA(temp, path,
                              MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    if (!ok) DeleteFileA(temp);
    return ok;
}

static bool M1CopyArchive(const char* source, const char* destination)
{
    char sourceDirectory[M1_PATH_CAPACITY], destinationDirectory[M1_PATH_CAPACITY];
    char pattern[M1_PATH_CAPACITY];
    if (!M1RawContextDirectory(source, sourceDirectory, sizeof(sourceDirectory), false) ||
        !M1RawContextDirectory(destination, destinationDirectory, sizeof(destinationDirectory), true) ||
        _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s\\*.jsonl", sourceDirectory) < 0)
        return false;
    WIN32_FIND_DATAA found = {};
    HANDLE search = FindFirstFileA(pattern, &found);
    if (search != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            char sourcePath[M1_PATH_CAPACITY], destinationPath[M1_PATH_CAPACITY];
            if (_snprintf_s(sourcePath, sizeof(sourcePath), _TRUNCATE, "%s\\%s",
                            sourceDirectory, found.cFileName) < 0 ||
                _snprintf_s(destinationPath, sizeof(destinationPath), _TRUNCATE, "%s\\%s",
                            destinationDirectory, found.cFileName) < 0 ||
                !CopyFileA(sourcePath, destinationPath, TRUE))
            { FindClose(search); return false; }
        } while (FindNextFileA(search, &found));
        FindClose(search);
    }
    else
    {
        DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return false;
    }
    char sourceIdentity[M1_PATH_CAPACITY], destinationIdentity[M1_PATH_CAPACITY];
    if (_snprintf_s(sourceIdentity, sizeof(sourceIdentity), _TRUNCATE,
                    "%s\\identities.tsv", sourceDirectory) < 0 ||
        _snprintf_s(destinationIdentity, sizeof(destinationIdentity), _TRUNCATE,
                    "%s\\identities.tsv", destinationDirectory) < 0) return false;
    if (!CopyFileA(sourceIdentity, destinationIdentity, TRUE))
    {
        DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return false;
    }
    char sourceMuted[M1_PATH_CAPACITY], destinationMuted[M1_PATH_CAPACITY];
    if (_snprintf_s(sourceMuted, sizeof(sourceMuted), _TRUNCATE,
                    "%s\\muted_alerts.txt", sourceDirectory) < 0 ||
        _snprintf_s(destinationMuted, sizeof(destinationMuted), _TRUNCATE,
                    "%s\\muted_alerts.txt", destinationDirectory) < 0) return false;
    if (!CopyFileA(sourceMuted, destinationMuted, TRUE))
    {
        DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) return false;
    }
    return true;
}

static void M1MigrateMutedAlerts(const char* source, const char* lineage)
{
    if (!source || !lineage || _stricmp(source, lineage) == 0) return;
    char sourceDirectory[M1_PATH_CAPACITY], lineageDirectory[M1_PATH_CAPACITY];
    char sourcePath[M1_PATH_CAPACITY], lineagePath[M1_PATH_CAPACITY];
    if (!M1RawContextDirectory(source, sourceDirectory, sizeof(sourceDirectory), false) ||
        !M1RawContextDirectory(lineage, lineageDirectory, sizeof(lineageDirectory), false) ||
        _snprintf_s(sourcePath, sizeof(sourcePath), _TRUNCATE,
                    "%s\\muted_alerts.txt", sourceDirectory) < 0 ||
        _snprintf_s(lineagePath, sizeof(lineagePath), _TRUNCATE,
                    "%s\\muted_alerts.txt", lineageDirectory) < 0)
        return;
    if (GetFileAttributesA(sourcePath) == INVALID_FILE_ATTRIBUTES) return;
    if (GetFileAttributesA(lineagePath) == INVALID_FILE_ATTRIBUTES)
    {
        if (!MoveFileExA(sourcePath, lineagePath, 0) &&
            CopyFileA(sourcePath, lineagePath, TRUE))
            DeleteFileA(sourcePath);
    }
}

static bool M1PromoteLineage(const char* source, char* lineage, size_t capacity, bool linkSource)
{
    char root[M1_PATH_CAPACITY];
    if (_snprintf_s(root, sizeof(root), _TRUNCATE, "%s\\stats", H->baseDir) < 0 ||
        !M1EnsureDirectory(root)) return false;
    FILETIME timestamp = {};
    GetSystemTimeAsFileTime(&timestamp);
    unsigned seed = timestamp.dwLowDateTime ^ timestamp.dwHighDateTime ^
                    GetCurrentProcessId() ^ GetTickCount();
    char path[M1_PATH_CAPACITY];
    bool created = false;
    for (unsigned attempt = 0; attempt < 32; ++attempt)
    {
        unsigned value = seed + attempt * 0x9E3779B9u;
        if (_snprintf_s(lineage, capacity, _TRUNCATE,
                        "__factory_lineage_%08X", value) < 0 ||
            _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s", root, lineage) < 0)
            return false;
        if (CreateDirectoryA(path, NULL)) { created = true; break; }
        if (GetLastError() != ERROR_ALREADY_EXISTS) return false;
    }
    if (!created) return false;
    if (M1WriteLineageOwner(lineage) && M1CopyArchive(source, lineage) &&
        (!linkSource || M1WriteLineage(source, lineage)))
    {
        char sourceDirectory[M1_PATH_CAPACITY], sourceMuted[M1_PATH_CAPACITY];
        if (M1RawContextDirectory(source, sourceDirectory, sizeof(sourceDirectory), false) &&
            _snprintf_s(sourceMuted, sizeof(sourceMuted), _TRUNCATE,
                        "%s\\muted_alerts.txt", sourceDirectory) >= 0)
            DeleteFileA(sourceMuted);
        return true;
    }
    // Nothing points at the copy yet. Left behind, every retry would add another.
    HistoryPersistenceRemoveDirectory(path);
    return false;
}

// The factory lane's HistoryPersistenceAssociateSave.
static bool M1AssociateSave(const char* sourceFolder, const char* destinationFolder,
                            LONG64 sourceState)
{
    if (!M1SafeComponent(sourceFolder) || !M1SafeComponent(destinationFolder)) return false;
    char lineage[SAVE_FOLDER_CAPACITY], previous[SAVE_FOLDER_CAPACITY] = {};
    if (!M1ResolveFolder(sourceFolder, lineage, sizeof(lineage), sourceState)) return false;
    char slotCheck[SAVE_FOLDER_CAPACITY];
    bool reused = HistoryPersistenceSlotAsOf("factory", sourceFolder, sourceState,
                                             slotCheck, sizeof(slotCheck));
    if (!M1IsLineageFolder(lineage))
    {
        char promoted[SAVE_FOLDER_CAPACITY];
        if (!M1PromoteLineage(lineage, promoted, sizeof(promoted), !reused)) return false;
        if (reused) HistoryPersistenceMoveSlot("factory", lineage, promoted);
        strcpy_s(lineage, sizeof(lineage), promoted);
    }
    else if (!reused)
    {
        M1MigrateMutedAlerts(sourceFolder, lineage);
    }
    if (!M1ResolveFolder(destinationFolder, previous, sizeof(previous))) previous[0] = 0;
    if (!M1WriteLineage(destinationFolder, lineage)) return false;
    if (_stricmp(previous, lineage) != 0)
        HistoryPersistenceRememberSlot("factory", destinationFolder, sourceState, previous);
    return true;
}

static bool M1WriteAll(HANDLE file, const void* data, DWORD size)
{
    const BYTE* cursor = (const BYTE*)data;
    while (size)
    {
        DWORD wrote = 0;
        if (!WriteFile(file, cursor, size, &wrote, NULL) || !wrote) return false;
        cursor += wrote;
        size -= wrote;
    }
    return true;
}

static unsigned long long M1IdentityLineHash(unsigned long long hash, const char* line)
{
    for (size_t i = 0; line[i]; i++)
    {
        hash ^= (unsigned char)line[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

enum M1IdentityTable { M1_IDENTITIES_MISSING, M1_IDENTITIES_VALID,
                       M1_IDENTITIES_CORRUPT, M1_IDENTITIES_UNREADABLE };

// A line is accepted only if it is exactly what the writer prints for the values read
// from it. sscanf stops at the first thing it does not understand and reports what it
// has, so "END 1 XXXX" would otherwise pass for a footer that never had a checksum.
static bool M1ReadTableHeader(const char* line, int* next, bool* checked)
{
    char exact[64];
    if (sscanf_s(line, "WRSR_IDENTITIES_V1\t%d", next) != 1 ||
        *next <= 0 || *next > M1_MAX_LOGICAL_ID + 1) return false;
    *checked = false;
    _snprintf_s(exact, sizeof(exact), _TRUNCATE, "WRSR_IDENTITIES_V1\t%d\r\n", *next);
    if (strcmp(line, exact) == 0) return true;
    *checked = true;
    _snprintf_s(exact, sizeof(exact), _TRUNCATE, "WRSR_IDENTITIES_V1\t%d\tsum\r\n", *next);
    return strcmp(line, exact) == 0;
}

static bool M1ReadTableRow(const char* line, IdentityRecord* record)
{
    unsigned long long signature = 0;
    char exact[256];
    if (sscanf_s(line, "%d\t%d\t%d\t%d\t%d\t%d\t%llX",
                 &record->logicalId, &record->generation, &record->serializationIndex,
                 &record->quantizedX, &record->quantizedZ, &record->type, &signature) != 7 ||
        record->logicalId <= 0 || record->logicalId > M1_MAX_LOGICAL_ID ||
        record->generation <= 0 || record->generation > HISTORY_PERSISTENCE_MAX_GENERATION)
        return false;
    record->recipeSignature = (ULONGLONG)signature;
    _snprintf_s(exact, sizeof(exact), _TRUNCATE, "%d\t%d\t%d\t%d\t%d\t%d\t%016llX\r\n",
                record->logicalId, record->generation, record->serializationIndex,
                record->quantizedX, record->quantizedZ, record->type, record->recipeSignature);
    return strcmp(line, exact) == 0;
}

// Tables written before the checksum end after the count. A header that promises one
// must have it, or cutting a table short would turn it into one of those.
static bool M1ReadTableFooter(const char* line, int count, unsigned long long hash, bool checked)
{
    char exact[64];
    _snprintf_s(exact, sizeof(exact), _TRUNCATE, "END\t%d\t%016llX\r\n", count, hash);
    if (strcmp(line, exact) == 0) return true;
    _snprintf_s(exact, sizeof(exact), _TRUNCATE, "END\t%d\r\n", count);
    return !checked && strcmp(line, exact) == 0;
}

// Fills `context` only from a table that is whole: header, every row, matching
// footer, nothing after it, distinct ids, and a next id above all of them. Anything
// less commits nothing, because two factories sharing an id would share one bucket and
// one chart.
static M1IdentityTable M1ReadIdentities(const char* path, M1Context* context)
{
    context->identityCount = 0;
    context->nextLogicalId = 1;
    memset(context->identities, 0, sizeof(context->identities));
    FILE* file = NULL;
    errno_t opened = fopen_s(&file, path, "rb");
    if (opened != 0 || !file)
        return opened == ENOENT ? M1_IDENTITIES_MISSING : M1_IDENTITIES_UNREADABLE;
    char line[256];
    int declaredNext = 0;
    bool checked = false;
    unsigned long long hash = 1469598103934665603ULL;
    bool valid = fgets(line, sizeof(line), file) &&
                 M1ReadTableHeader(line, &declaredNext, &checked);
    if (valid) hash = M1IdentityLineHash(hash, line);
    static IdentityRecord records[MAX_IDENTITIES];
    static StatsIndex<MAX_IDENTITIES> seenIds;
    seenIds.clear();
    int count = 0;
    int maximum = 0;
    bool complete = false;
    while (valid && fgets(line, sizeof(line), file))
    {
        if (strncmp(line, "END", 3) == 0)
        {
            complete = M1ReadTableFooter(line, count, hash, checked) && fgetc(file) == EOF;
            break;
        }
        IdentityRecord record = {};
        valid = count < MAX_IDENTITIES && M1ReadTableRow(line, &record) &&
                seenIds.findKey(record.logicalId) < 0;
        if (!valid) break;
        seenIds.putKey(record.logicalId, count);
        hash = M1IdentityLineHash(hash, line);
        record.used = 1;
        record.active = 1;
        if (record.logicalId > maximum) maximum = record.logicalId;
        records[count++] = record;
    }
    bool readError = ferror(file) != 0;
    fclose(file);
    if (readError) return M1_IDENTITIES_UNREADABLE;
    if (!valid || !complete || declaredNext <= maximum) return M1_IDENTITIES_CORRUPT;
    memcpy(context->identities, records, sizeof(records[0]) * (size_t)count);
    context->identityCount = count;
    context->nextLogicalId = declaredNext;
    return M1_IDENTITIES_VALID;
}

static bool M1QuarantineIdentities(const char* path)
{
    char aside[M1_PATH_CAPACITY];
    unsigned seed = GetTickCount();
    for (unsigned attempt = 0; attempt < 32; ++attempt)
    {
        if (_snprintf_s(aside, sizeof(aside), _TRUNCATE, "%s.corrupt-%08X", path,
                        seed + attempt) < 0) return false;
        if (MoveFileExA(path, aside, MOVEFILE_WRITE_THROUGH)) return true;
        if (GetLastError() != ERROR_ALREADY_EXISTS) return false;
    }
    return false;
}

static bool M1IdentitiesUnavailable(const char* folder, const char* reason)
{
    static char logged[SAVE_FOLDER_CAPACITY];
    InterlockedIncrement(&g_m1IoErrors);
    if (strcmp(logged, folder) != 0)
        Logf("stats M1 IDENTITIES folder=\"%s\" %s; nothing is recorded until that is "
             "resolved, and it is retried", folder, reason);
    strcpy_s(logged, sizeof(logged), folder);
    return false;
}

// False when it cannot be established which ids this history already uses: its lineage
// does not resolve, its table is there but cannot be read or set aside, or an archived
// session cannot be read. The caller retries. An id guessed here could be one that
// already has rows, and those rows would become a new factory's past.
static bool M1LoadIdentities(const char* folder, M1Context* context)
{
    context->identityCount = 0;
    context->nextLogicalId = 1;
    // Looks without creating: a republic with nothing to record leaves no folder.
    char resolved[SAVE_FOLDER_CAPACITY];
    char directory[M1_PATH_CAPACITY], path[M1_PATH_CAPACITY];
    if (!M1ResolveFolder(folder, resolved, sizeof(resolved), context->loadState) ||
        !M1RawContextDirectory(resolved, directory, sizeof(directory), false) ||
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\identities.tsv", directory) < 0)
        return M1IdentitiesUnavailable(folder, "has a lineage that does not resolve");
    M1IdentityTable table = M1ReadIdentities(path, context);
    if (table == M1_IDENTITIES_UNREADABLE)
        return M1IdentitiesUnavailable(folder, "cannot be read");
    // The table can lag the rows whatever state it is in: rows go on being appended while
    // saving the table fails. No row may ever describe a factory it was not written for,
    // so new ids start above every id on disk.
    int maximum = 0;
    if (!HistoryPersistenceScanMaximumId(directory, 'F', M1_MAX_LOGICAL_ID, &maximum))
        return M1IdentitiesUnavailable(folder, "has a session file that cannot be read");
    if (table == M1_IDENTITIES_CORRUPT && !M1QuarantineIdentities(path))
        return M1IdentitiesUnavailable(folder, "is corrupt and cannot be set aside");
    bool behind = context->nextLogicalId <= maximum;
    if (behind) context->nextLogicalId = maximum + 1;
    if (table == M1_IDENTITIES_CORRUPT || behind)
    {
        InterlockedIncrement(&g_m1IoErrors);
        Logf("stats M1 IDENTITIES folder=\"%s\" table=%s; rows it does not account for are kept "
             "on disk but not shown, new identities start at F%04d", folder,
             table == M1_IDENTITIES_VALID ? "stale" :
             table == M1_IDENTITIES_CORRUPT ? "corrupt" : "missing", context->nextLogicalId);
    }
    return true;
}

static bool M1PersistIdentities(const M1IdentitySnapshot* snapshot)
{
    char directory[M1_PATH_CAPACITY], path[M1_PATH_CAPACITY], temp[M1_PATH_CAPACITY];
    if (!M1ContextDirectory(snapshot->folder, directory, sizeof(directory), snapshot->loadState) ||
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\identities.tsv", directory) < 0 ||
        _snprintf_s(temp, sizeof(temp), _TRUNCATE, "%s\\identities.tmp", directory) < 0)
        return false;
    HANDLE file = CreateFileA(temp, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    char line[256];
    int length = _snprintf_s(line, sizeof(line), _TRUNCATE, "WRSR_IDENTITIES_V1\t%d\tsum\r\n",
                             snapshot->nextLogicalId);
    bool ok = length > 0 && M1WriteAll(file, line, (DWORD)length);
    unsigned long long hash = M1IdentityLineHash(1469598103934665603ULL, line);
    int count = 0;
    for (int i = 0; ok && i < MAX_IDENTITIES; i++)
    {
        const IdentityRecord* r = &snapshot->identities[i];
        if (!r->used || !r->active) continue;
        length = _snprintf_s(line, sizeof(line), _TRUNCATE, "%d\t%d\t%d\t%d\t%d\t%d\t%016llX\r\n",
                             r->logicalId, r->generation, r->serializationIndex,
                             r->quantizedX, r->quantizedZ, r->type, r->recipeSignature);
        ok = length > 0 && M1WriteAll(file, line, (DWORD)length);
        hash = M1IdentityLineHash(hash, line);
        count++;
    }
    length = _snprintf_s(line, sizeof(line), _TRUNCATE, "END\t%d\t%016llX\r\n", count, hash);
    ok = ok && length > 0 && M1WriteAll(file, line, (DWORD)length) && FlushFileBuffers(file);
    CloseHandle(file);
    return ok && MoveFileExA(temp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

static void M1PublishContext(M1Context* context)
{
    LONG index = g_m1ContextWrite++ & 1;
    M1Context* slot = &g_m1Contexts[index];
    InterlockedIncrement(&slot->sequence);
    LONG sequence = slot->sequence;
    memcpy((BYTE*)slot + sizeof(slot->sequence), (BYTE*)context + sizeof(context->sequence),
           sizeof(*context) - sizeof(context->sequence));
    MemoryBarrier();
    InterlockedExchange(&slot->sequence, sequence + 1);
    InterlockedExchange(&g_m1PublishedContext, index);
}

static bool M1PushRow(const M1Bucket* bucket);

static void M1ResetBuckets()
{
    // Unopened slots are already zero (static storage or a previous reset).
    // Avoid clearing the whole multi-megabyte array at every midnight.
    memset(g_m1Buckets, 0, g_m1BucketCount * sizeof(M1Bucket));
    g_m1BucketCount = 0;
    g_m1ByIdentity.clear();
    g_m1ByBuilding.clear();
    g_m1AcceptedGaps.clear();
    g_m1AcceptedGapCount = 0;
}

static bool M1TryAdoptContext(LONG64 boundState, IdentityRecord* identities, int* nextLogicalId)
{
    if (!boundState || boundState == g_m1ActiveLoadState) return boundState != 0;
    LONG index = InterlockedCompareExchange(&g_m1PublishedContext, 0, 0);
    if (index < 0 || index > 1) return false;
    M1Context context = {};
    if (!M1CopyStable(&context, &g_m1Contexts[index], sizeof(context),
                      &g_m1Contexts[index].sequence) || context.loadState != boundState)
        return false;

    if (g_m1ActiveLoadState)
        for (int i = 0; i < g_m1BucketCount; i++)
        {
            g_m1Buckets[i].partial = 1;
            M1PushRow(&g_m1Buckets[i]);
        }
    memcpy(identities, context.identities, sizeof(context.identities));
    *nextLogicalId = context.nextLogicalId;
    InterlockedExchange64(&g_m1ActiveLoadState, context.loadState);
    StatsRenderResetHistory(context.loadState);
    strcpy_s(g_m1ActiveFolder, sizeof(g_m1ActiveFolder), context.folder);
    strcpy_s(g_m1ActiveEpoch, sizeof(g_m1ActiveEpoch), context.epoch);
    M1ResetBuckets();
    g_m1LateGap = 0;
    g_m1BucketYear = -1;
    g_m1BucketDay = -1;
    g_m1CurrentDayPartial = 1;
    InterlockedExchange64(&g_m1EligibleSamples, 0);
    InterlockedExchange64(&g_m1IntegratedTicks, 0);
    InterlockedExchange(&g_m1InvalidSamples, 0);
    return true;
}

static void M1IdentityDirty(void)
{
    InterlockedIncrement(&g_m1IdentityRevision);
}

static void M1PublishIdentitySnapshot(const IdentityRecord* identities, int nextLogicalId)
{
    LONG revision = InterlockedCompareExchange(&g_m1IdentityRevision, 0, 0);
    if (!g_m1ActiveLoadState || revision == g_m1PublishedIdentityRevision) return;
    LONG index = g_m1IdentityWrite++ & 1;
    M1IdentitySnapshot* slot = &g_m1IdentitySnapshots[index];
    InterlockedIncrement(&slot->sequence);
    slot->loadState = g_m1ActiveLoadState;
    slot->revision = revision;
    slot->nextLogicalId = nextLogicalId;
    strcpy_s(slot->folder, sizeof(slot->folder), g_m1ActiveFolder);
    memcpy(slot->identities, identities, sizeof(slot->identities));
    MemoryBarrier();
    InterlockedIncrement(&slot->sequence);
    InterlockedExchange(&g_m1PublishedIdentity, index);
    g_m1PublishedIdentityRevision = revision;
}

static bool M1RequestRenderHistory(const StatsRenderHistoryRequest* render,
                                   int year, int day)
{
    if (!render || !render->loadState || render->loadState != g_m1ActiveLoadState ||
        year < 0 || day < 0 || day >= 365)
        return false;

    LONG64 head = InterlockedCompareExchange64(&g_m1HistoryRequestHead, 0, 0);
    LONG64 tail = InterlockedCompareExchange64(&g_m1HistoryRequestTail, 0, 0);
    if (head - tail >= M1_HISTORY_REQUEST_QUEUE_CAPACITY) return false;
    M1HistoryRequest* request =
        &g_m1HistoryRequests[head % M1_HISTORY_REQUEST_QUEUE_CAPACITY];
    request->render = *render;
    request->cutoffYear = year;
    request->cutoffDay = day;
    strcpy_s(request->folder, sizeof(request->folder), g_m1ActiveFolder);
    strcpy_s(request->currentEpoch, sizeof(request->currentEpoch), g_m1ActiveEpoch);
    MemoryBarrier();
    InterlockedExchange64(&g_m1HistoryRequestHead, head + 1);
    return true;
}

static void M1ConsumeRenderHistory(LONG64 loadState)
{
    if (!loadState) return;
    for (;;)
    {
        LONG64 tail = InterlockedCompareExchange64(&g_m1HistoryBatchTail, 0, 0);
        LONG64 head = InterlockedCompareExchange64(&g_m1HistoryBatchHead, 0, 0);
        if (tail >= head) return;
        int index = (int)(tail % M1_HISTORY_RESPONSE_QUEUE_CAPACITY);
        M1HistoryBatch* batch = &g_m1HistoryConsumeScratch;
        memcpy(batch, &g_m1HistoryBatches[index], sizeof(*batch));
        MemoryBarrier();
        if (batch->request.loadState != loadState || batch->factoryCount != 1 ||
            batch->factories[0].count < 0 ||
            batch->factories[0].count > STATS_RENDER_FULL_DAYS)
        {
            InterlockedExchange64(&g_m1HistoryBatchTail, tail + 1);
            continue;
        }
        M1HistoryBatchFactory* factory = &batch->factories[0];
        int result = StatsRenderReplaceHistory(&batch->request,
            batch->durableStartOrdinal, batch->durableEndOrdinal,
            factory->days, factory->count);
        if (result == STATS_HISTORY_REPLACE_RETRY) return;
        InterlockedExchange64(&g_m1HistoryBatchTail, tail + 1);
        if (result == STATS_HISTORY_REPLACE_APPLIED)
            g_m1HistoryConsumedId = batch->request.requestId;
        return;
    }
}

static float M1WaterLowPercent(const M1Bucket* b)
{
    return b->waterWeight ? (float)(b->waterLowWeight * 100.0 / b->waterWeight) : -1.0f;
}

static float M1WaterQualityPercent(const M1Bucket* b)
{
    return b->waterQualityWeight ? (float)(b->waterQualitySum / b->waterQualityWeight) : -1.0f;
}

// A closed bucket as the renderer wants it: its averages and what they are of.
static void M1BuildFrame(const M1Bucket* bucket, LONG64 loadState, const char* epoch,
                         StatsRenderFactoryRef& factory, StatsRenderDailyFrame& frame)
{
    factory = {};
    frame = {};
    frame.year = bucket->year;
    frame.day = bucket->day;
    frame.epochHash = 1469598103934665603ULL;
    for (size_t i = 0; epoch[i]; i++)
    {
        frame.epochHash ^= (unsigned char)epoch[i];
        frame.epochHash *= 1099511628211ULL;
    }
    frame.outputCount = bucket->outputCount;
    frame.inputCount = bucket->inputCount;
    factory.loadState = loadState;
    factory.logicalId = bucket->logicalId;
    factory.generation = bucket->generation;
    factory.outputCount = bucket->outputCount;
    factory.inputCount = bucket->inputCount;
    for (int i = 0; i < frame.outputCount; i++)
    {
        frame.outputs[i].descriptorSlot = (unsigned char)i;
        frame.outputs[i].quantity = (float)bucket->outputs[i].quantity;
        factory.outputs[i].resource = bucket->outputs[i].resource;
        factory.outputs[i].resourceKey = bucket->outputs[i].resourceKey;
        factory.outputs[i].unitKind = bucket->outputs[i].unitKind;
        strcpy_s(factory.outputs[i].name, sizeof(factory.outputs[i].name),
                 bucket->outputs[i].resourceName);
    }
    for (int i = 0; i < frame.inputCount; i++)
    {
        frame.inputs[i].descriptorSlot = (unsigned char)i;
        frame.inputs[i].quantity = (float)bucket->inputs[i].quantity;
        factory.inputs[i].resource = bucket->inputs[i].resource;
        factory.inputs[i].resourceKey = bucket->inputs[i].resourceKey;
        factory.inputs[i].unitKind = bucket->inputs[i].unitKind;
        strcpy_s(factory.inputs[i].name, sizeof(factory.inputs[i].name),
                  bucket->inputs[i].resourceName);
    }
    for (int i = 0; i < bucket->acceptedOutputCount; i++)
        for (int slot = 0; slot < factory.outputCount; slot++)
            if (factory.outputs[slot].resourceKey ==
                bucket->acceptedOutputs[i].resourceKey)
            {
                int index = frame.acceptedOutputCount++;
                frame.acceptedOutputs[index].descriptorSlot = (unsigned char)slot;
                frame.acceptedOutputs[index].quantity =
                    (float)bucket->acceptedOutputs[i].quantity;
                break;
            }
    for (int i = 0; i < bucket->acceptedInputCount; i++)
        for (int slot = 0; slot < factory.inputCount; slot++)
            if (factory.inputs[slot].resourceKey ==
                bucket->acceptedInputs[i].resourceKey)
            {
                int index = frame.acceptedInputCount++;
                frame.acceptedInputs[index].descriptorSlot = (unsigned char)slot;
                frame.acceptedInputs[index].quantity =
                    (float)bucket->acceptedInputs[i].quantity;
                break;
            }
    for (int i = 0; i < bucket->stockInputCount; i++)
        for (int slot = 0; slot < factory.inputCount; slot++)
            if (factory.inputs[slot].resourceKey == bucket->stockInputs[i].resourceKey)
            {
                int index = frame.stockInputCount++;
                frame.stockInputs[index].descriptorSlot = (unsigned char)slot;
                double stockDivisor = bucket->stockInputWeight[i] > 0
                    ? (double)bucket->stockInputWeight[i] : 1.0;
                frame.stockInputs[index].quantity =
                    (float)(bucket->stockInputs[i].quantity / stockDivisor);
                break;
            }
    for (int i = 0; i < bucket->stockOutputCount; i++)
        for (int slot = 0; slot < factory.outputCount; slot++)
            if (factory.outputs[slot].resourceKey == bucket->stockOutputs[i].resourceKey)
            {
                int index = frame.stockOutputCount++;
                frame.stockOutputs[index].descriptorSlot = (unsigned char)slot;
                double stockDivisor = bucket->stockOutputWeight[i] > 0
                    ? (double)bucket->stockOutputWeight[i] : 1.0;
                frame.stockOutputs[index].quantity =
                    (float)(bucket->stockOutputs[i].quantity / stockDivisor);
                frame.stockOutputs[index].capacity =
                    (float)(bucket->stockOutputs[i].capacity / stockDivisor);
                break;
            }
    if (factory.outputCount > 0)
    {
        factory.primaryOutputResource = factory.outputs[0].resource;
        factory.primaryOutputKey = factory.outputs[0].resourceKey;
        factory.primaryOutputUnit = factory.outputs[0].unitKind;
    }
    double divisor = bucket->stateWeight > 0 ? bucket->stateWeight : 1.0;
    frame.workers = (float)(bucket->workers / divisor);
    frame.workersNeeded = (float)(bucket->workersNeeded / divisor);
    if (bucket->waterWeight)
    {
        frame.waterDays = 1;
        frame.waterLowFlowPercent = M1WaterLowPercent(bucket);
        frame.qualityDays = bucket->waterQualityWeight ? 1 : 0;
        frame.waterQualityPercent = M1WaterQualityPercent(bucket);
    }
    frame.factor = (float)(bucket->factor / divisor);
    frame.wasteFullPercent = (float)(bucket->wasteFullWeight * 100.0 / divisor);
    frame.powerAvailability = bucket->powerObservedWeight > 0
        ? (float)(bucket->poweredWeight * 100.0 / bucket->powerObservedWeight) : -1.0f;
    frame.auxiliaryElectricity = bucket->auxiliaryElectricityObserved
        ? (float)bucket->auxiliaryElectricity : -1.0f;
}

static bool M1PushRow(const M1Bucket* bucket)
{
    // The in-memory chart is independent of reporter/disk backpressure. Only
    // the primary recipe output is needed by the compact factory sparkline.
    if (!bucket->partial && bucket->outputCount > 0)
        StatsRenderPublishDay(bucket->logicalId, bucket->generation,
                              bucket->outputs[0].resource, bucket->year,
                              bucket->day, bucket->outputs[0].quantity);
    if (!bucket->partial)
    {
        StatsRenderDailyFrame frame;
        StatsRenderFactoryRef factory;
        M1BuildFrame(bucket, g_m1ActiveLoadState, g_m1ActiveEpoch, factory, frame);
        StatsRenderPublishFrame(&factory, &frame);
    }

    LONG64 head = g_m1RingHead;
    LONG64 tail = InterlockedCompareExchange64(&g_m1RingTail, 0, 0);
    if (head - tail >= M1_RING_CAPACITY)
    {
        InterlockedIncrement(&g_m1DroppedRows);
        InterlockedIncrement(&g_m1PendingGap);
        return false;
    }
    M1ClosedRow* row = &g_m1Ring[head % M1_RING_CAPACITY];
    row->loadState = g_m1ActiveLoadState;
    strcpy_s(row->folder, sizeof(row->folder), g_m1ActiveFolder);
    strcpy_s(row->epoch, sizeof(row->epoch), g_m1ActiveEpoch);
    memcpy(&row->bucket, bucket, sizeof(*bucket));
    MemoryBarrier();
    InterlockedExchange64(&g_m1RingHead, head + 1);
    return true;
}

static void M1PrepareDay(int year, int day)
{
    if (g_m1BucketYear == year && g_m1BucketDay == day)
    {
        if (g_m1LateGapYear < 0) g_m1LateGap = 0; // it was this day's, and is marked there
        return;
    }
    bool hadDay = g_m1BucketYear >= 0;
    if (hadDay)
        for (int i = 0; i < g_m1BucketCount; i++) M1PushRow(&g_m1Buckets[i]);
    M1ResetBuckets();
    g_m1AcceptedGapCount = g_m1LateGap && (g_m1LateGapYear < 0 ||
        (g_m1LateGapYear == year && g_m1LateGapDay == day)) ? M1_GAP_CAPACITY + 1 : 0;
    g_m1LateGap = 0;
    g_m1BucketYear = year;
    g_m1BucketDay = day;
    if (hadDay) g_m1CurrentDayPartial = 0;
}

// A tick of this factory was not accumulated. What it transacted then is unknown, so the
// day has no accepted total: the sum of the other ticks would pass for the whole day.
static void M1AcceptedGap(const void* building)
{
    if (!g_m1ActiveLoadState || !building) return;
    int i = g_m1ByBuilding.find(building);
    if (i >= 0)
    {
        g_m1Buckets[i].acceptedIncomplete = 1;
        g_m1Buckets[i].acceptedOutputCount = g_m1Buckets[i].acceptedInputCount = 0;
        return;
    }
    if (g_m1AcceptedGapCount > M1_GAP_CAPACITY || g_m1AcceptedGaps.find(building) >= 0) return;
    if (g_m1AcceptedGapCount < M1_GAP_CAPACITY)
        g_m1AcceptedGaps.put(building, g_m1AcceptedGapCount);
    ++g_m1AcceptedGapCount;
}

// The same for every factory: nothing was accumulated this tick. The first dispatch of a
// day may be the one that is missed, so the gap goes to the day it is dated, open or not.
static void M1AcceptedGapAll(int year, int day)
{
    if (!g_m1ActiveLoadState) return;
    bool dated = year >= 0 && day >= 0;
    if (!dated || year != g_m1BucketYear || day != g_m1BucketDay)
    {
        g_m1LateGap = 1;
        g_m1LateGapYear = dated ? year : -1;
        g_m1LateGapDay = day;
        if (dated) return;
    }
    for (int i = 0; i < g_m1BucketCount; i++)
    {
        g_m1Buckets[i].acceptedIncomplete = 1;
        g_m1Buckets[i].acceptedOutputCount = g_m1Buckets[i].acceptedInputCount = 0;
    }
    g_m1AcceptedGapCount = M1_GAP_CAPACITY + 1;
}

static bool M1HadAcceptedGap(const void* building)
{
    return g_m1AcceptedGapCount > M1_GAP_CAPACITY || g_m1AcceptedGaps.find(building) >= 0;
}

static unsigned long long M1BucketKey(const FactorySample* sample)
{
    return ((unsigned long long)sample->logicalId << 32) | (unsigned)sample->generation;
}

static M1Bucket* M1FindBucket(const FactorySample* sample)
{
    int i = g_m1ByIdentity.findKey(M1BucketKey(sample));
    return i >= 0 ? &g_m1Buckets[i] : NULL;
}

static M1Bucket* M1BucketFor(const FactorySample* sample)
{
    M1Bucket* existing = M1FindBucket(sample);
    if (existing) return existing;
    if (g_m1BucketCount == M1_MAX_BUCKETS)
    {
        InterlockedIncrement(&g_m1DroppedRows);
        InterlockedIncrement(&g_m1PendingGap);
        return NULL;
    }
    int i = g_m1BucketCount++;
    M1Bucket* bucket = &g_m1Buckets[i];
    bucket->used = 1;
    bucket->building = sample->building;
    bucket->acceptedIncomplete = M1HadAcceptedGap(sample->building) ? 1 : 0;
    bucket->logicalId = sample->logicalId;
    bucket->generation = sample->generation;
    bucket->year = g_m1BucketYear;
    bucket->day = g_m1BucketDay;
    bucket->partial = g_m1CurrentDayPartial;
    strcpy_s(bucket->definition, sizeof(bucket->definition), sample->definition);
    g_m1ByIdentity.putKey(M1BucketKey(sample), i);
    if (g_m1ByBuilding.find(sample->building) < 0) g_m1ByBuilding.put(sample->building, i);
    return bucket;
}

static void M1AddMetric(M1MetricValue* values, int* count,
                        const RecipeSample* recipe, double quantity)
{
    for (int i = 0; i < *count; i++)
        if (values[i].resourceKey == recipe->resourceKey)
        { values[i].quantity += quantity; return; }
    if (*count >= MAX_RECIPES) return;
    values[*count].resource = recipe->resource;
    values[*count].resourceKey = recipe->resourceKey;
    values[*count].unitKind = recipe->unitKind;
    values[*count].quantity = quantity;
    strcpy_s(values[*count].resourceName, sizeof(values[*count].resourceName),
             recipe->resourceName);
    (*count)++;
}

static void M1AddStockMetric(M1Bucket* bucket, const RecipeSample* recipe, double quantity, double weight)
{
    for (int i = 0; i < bucket->stockInputCount; i++)
        if (bucket->stockInputs[i].resourceKey == recipe->resourceKey)
        {
            bucket->stockInputs[i].quantity += quantity;
            bucket->stockInputWeight[i] += weight;
            return;
        }
    if (bucket->stockInputCount >= MAX_RECIPES) return;
    int index = bucket->stockInputCount++;
    bucket->stockInputs[index].resource = recipe->resource;
    bucket->stockInputs[index].resourceKey = recipe->resourceKey;
    bucket->stockInputs[index].unitKind = recipe->unitKind;
    bucket->stockInputs[index].quantity = quantity;
    bucket->stockInputWeight[index] = weight;
    strcpy_s(bucket->stockInputs[index].resourceName,
             sizeof(bucket->stockInputs[index].resourceName), recipe->resourceName);
}

static void M1AddOutputStockMetric(M1Bucket* bucket, const RecipeSample* recipe,
                                   double quantity, double capacity, double weight)
{
    for (int i = 0; i < bucket->stockOutputCount; i++)
        if (bucket->stockOutputs[i].resourceKey == recipe->resourceKey)
        {
            bucket->stockOutputs[i].quantity += quantity;
            bucket->stockOutputs[i].capacity += capacity;
            bucket->stockOutputWeight[i] += weight;
            return;
        }
    if (bucket->stockOutputCount >= MAX_RECIPES) return;
    int index = bucket->stockOutputCount++;
    bucket->stockOutputs[index].resource = recipe->resource;
    bucket->stockOutputs[index].resourceKey = recipe->resourceKey;
    bucket->stockOutputs[index].unitKind = recipe->unitKind;
    bucket->stockOutputs[index].quantity = quantity;
    bucket->stockOutputs[index].capacity = capacity;
    bucket->stockOutputWeight[index] = weight;
    strcpy_s(bucket->stockOutputs[index].resourceName,
             sizeof(bucket->stockOutputs[index].resourceName), recipe->resourceName);
}

static bool M1IsRegistered(const FactorySample* sample)
{
    for (size_t i = 0; i < M1_ENTITY_COUNT; i++)
    {
        if (sample->buildingType != kM1Entities[i].buildingType) continue;
        for (int recipe = 0; recipe < sample->productionCount; recipe++)
            if ((kM1Entities[i].outputResource < 0 ||
                 sample->production[recipe].resource == kM1Entities[i].outputResource))
                return true;
    }
    return false;
}

static M1Bucket* M1Accumulate(const FactorySample* sample, double tickScale)
{
    if (!g_m1ActiveLoadState || !M1IsRegistered(sample) || sample->logicalId <= 0) return NULL;
    InterlockedIncrement64(&g_m1EligibleSamples);
    bool valid = sample->recipesValid && sample->workers >= 0 && sample->workersNeeded >= 0 &&
                 _finite(sample->factor) && sample->factor >= 0.0f &&
                 _finite(sample->completion) && sample->completion >= 0.0f &&
                 _finite(tickScale) && tickScale >= 0.0;
    for (int i = 0; valid && i < sample->productionCount; i++)
        valid = _finite(sample->production[i].rate) && sample->production[i].rate >= 0.0f;
    for (int i = 0; valid && i < sample->consumptionCount; i++)
        valid = _finite(sample->consumption[i].rate) && sample->consumption[i].rate >= 0.0f;
    if (!valid)
    {
        InterlockedIncrement(&g_m1InvalidSamples);
        M1AcceptedGap(sample->building);
        return NULL;
    }
    M1Bucket* bucket = M1BucketFor(sample);
    if (!bucket) return NULL;
    bucket->ticks++;
    bucket->stateWeight += tickScale;
    if (sample->stockComplete && sample->wasteFull) bucket->wasteFullWeight += tickScale;
    if (sample->voltageValid)
    {
        bucket->powerObservedWeight += tickScale;
        if (sample->voltage >= 0.1f) bucket->poweredWeight += tickScale;
    }
    InterlockedIncrement64(&g_m1IntegratedTicks);
    if (!sample->transactionComplete)
    {
        bucket->acceptedIncomplete = 1;
        bucket->acceptedOutputCount = bucket->acceptedInputCount = 0;
    }
    bucket->workers += sample->workers * tickScale;
    bucket->workersNeeded += sample->workersNeeded * tickScale;
    if (sample->waterObserved)
    {
        bucket->waterWeight += tickScale;
        if (sample->waterLow) bucket->waterLowWeight += tickScale;
        if (sample->waterQualityObserved)
        {
            bucket->waterQualityWeight += tickScale;
            bucket->waterQualitySum += sample->waterQualityPercent * tickScale;
        }
    }
    bucket->factor += sample->factor * tickScale;
    bucket->completion += sample->completion * tickScale;
    for (int i = 0; i < sample->productionCount; i++)
        if (sample->production[i].resourceKey)
            M1AddMetric(bucket->outputs, &bucket->outputCount, &sample->production[i],
                        sample->production[i].rate * sample->factor * tickScale);
    for (int i = 0; i < sample->consumptionCount; i++)
        if (sample->consumption[i].resourceKey)
            M1AddMetric(bucket->inputs, &bucket->inputCount, &sample->consumption[i],
                        sample->consumption[i].rate * sample->factor * tickScale);
    if (!bucket->acceptedIncomplete)
    {
        for (int i = 0; i < sample->productionCount; i++)
            if (sample->production[i].resourceKey && sample->acceptedProductionObserved[i])
                M1AddMetric(bucket->acceptedOutputs, &bucket->acceptedOutputCount,
                            &sample->production[i], sample->acceptedProduction[i]);
        for (int i = 0; i < sample->consumptionCount; i++)
            if (sample->consumption[i].resourceKey && sample->acceptedConsumptionObserved[i])
                M1AddMetric(bucket->acceptedInputs, &bucket->acceptedInputCount,
                             &sample->consumption[i], sample->acceptedConsumption[i]);
    }
    if (sample->stockComplete)
    {
        for (int i = 0; i < sample->consumptionCount; i++)
            if (sample->consumption[i].resourceKey && sample->stockObserved[i])
                M1AddStockMetric(bucket, &sample->consumption[i], sample->inputStock[i] * tickScale, tickScale);
        for (int i = 0; i < sample->productionCount; i++)
            if (sample->production[i].resourceKey && sample->outputStockObserved[i])
                M1AddOutputStockMetric(bucket, &sample->production[i],
                                       sample->outputStock[i] * tickScale, sample->outputStockCapacity[i] * tickScale, tickScale);
    }
    return bucket;
}

static void M1JsonString(char* out, size_t capacity, const char* text)
{
    size_t used = 0;
    for (size_t i = 0; text[i] && used + 2 < capacity; i++)
    {
        unsigned char c = (unsigned char)text[i];
        if (c == '"' || c == '\\') out[used++] = '\\';
        out[used++] = (c < 32) ? '?' : (char)c;
    }
    out[used] = 0;
}

static int M1FormatRow(const M1ClosedRow* row, char (&line)[8192])
{
    const M1Bucket* b = &row->bucket;
    char def[DEFINITION_NAME_CAPACITY * 2];
    M1JsonString(def, sizeof(def), b->definition);
    int used = _snprintf_s(line, sizeof(line), _TRUNCATE,
        "{\"schema\":5,\"epoch\":\"%s\",\"y\":%d,\"d\":%d,\"id\":\"F%04d\",\"gen\":%d,\"def\":\"%s\",\"out\":{",
        row->epoch, b->year, b->day, b->logicalId, b->generation, def);
    bool ok = used > 0;
    for (int i = 0; ok && i < b->outputCount; i++)
    {
        int wrote = _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE, "%s\"%s\":%.9g",
                                 i ? "," : "", b->outputs[i].resourceName,
                                 b->outputs[i].quantity);
        if (wrote < 0) ok = false; else used += wrote;
    }
    if (ok)
    {
        int wrote = _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE, "},\"in\":{");
        if (wrote < 0) ok = false; else used += wrote;
    }
    for (int i = 0; ok && i < b->inputCount; i++)
    {
        int wrote = _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE, "%s\"%s\":%.9g",
                                 i ? "," : "", b->inputs[i].resourceName,
                                 b->inputs[i].quantity);
        if (wrote < 0) ok = false; else used += wrote;
    }
    if (ok)
    {
        int wrote = _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE,
                                "},\"accepted_out\":{");
        if (wrote < 0) ok = false; else used += wrote;
    }
    for (int i = 0; ok && i < b->acceptedOutputCount; i++)
    {
        int wrote = _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE,
                                "%s\"%s\":%.9g", i ? "," : "",
                                b->acceptedOutputs[i].resourceName,
                                b->acceptedOutputs[i].quantity);
        if (wrote < 0) ok = false; else used += wrote;
    }
    if (ok)
    {
        int wrote = _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE,
                                "},\"accepted_in\":{");
        if (wrote < 0) ok = false; else used += wrote;
    }
    for (int i = 0; ok && i < b->acceptedInputCount; i++)
    {
        int wrote = _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE,
                                "%s\"%s\":%.9g", i ? "," : "",
                                b->acceptedInputs[i].resourceName,
                                b->acceptedInputs[i].quantity);
        if (wrote < 0) ok = false; else used += wrote;
    }
    if (ok)
    {
        int wrote = _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE,
                                "},\"stock_in\":{");
        if (wrote < 0) ok = false; else used += wrote;
    }
    for (int i = 0; ok && i < b->stockInputCount; i++)
    {
        double divisor = b->stockInputWeight[i] > 0
            ? (double)b->stockInputWeight[i] : 1.0;
        int wrote = _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE,
                                "%s\"%s\":%.9g", i ? "," : "",
                                b->stockInputs[i].resourceName,
                                b->stockInputs[i].quantity / divisor);
        if (wrote < 0) ok = false; else used += wrote;
    }
    if (ok)
    {
        int wrote = _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE,
                                "},\"stock_out\":{");
        if (wrote < 0) ok = false; else used += wrote;
    }
    for (int i = 0; ok && i < b->stockOutputCount; i++)
    {
        double divisor = b->stockOutputWeight[i] > 0
            ? (double)b->stockOutputWeight[i] : 1.0;
        int wrote = _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE,
                                "%s\"%s\":%.9g", i ? "," : "",
                                b->stockOutputs[i].resourceName,
                                b->stockOutputs[i].quantity / divisor);
        if (wrote < 0) ok = false; else used += wrote;
    }
    if (ok)
    {
        int wrote = _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE,
                                "},\"stock_out_capacity\":{");
        if (wrote < 0) ok = false; else used += wrote;
    }
    for (int i = 0; ok && i < b->stockOutputCount; i++)
    {
        double divisor = b->stockOutputWeight[i] > 0
            ? (double)b->stockOutputWeight[i] : 1.0;
        int wrote = _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE,
                                "%s\"%s\":%.9g", i ? "," : "",
                                b->stockOutputs[i].resourceName,
                                b->stockOutputs[i].capacity / divisor);
        if (wrote < 0) ok = false; else used += wrote;
    }
    if (ok)
    {
        double divisor = b->stateWeight > 0 ? b->stateWeight : 1.0;
        char water[112] = {};
        if (b->waterWeight && _snprintf_s(water, sizeof(water), _TRUNCATE,
            ",\"water_low_pct\":%.9g,\"water_quality_pct\":%.9g",
            M1WaterLowPercent(b), M1WaterQualityPercent(b)) < 0) ok = false;
        int wrote = _snprintf_s(line + used, sizeof(line) - used, _TRUNCATE,
            "},\"workers\":%.6g,\"workers_needed\":%.9g,\"factor\":%.9g,\"power_availability\":%.9g,\"aux_electricity\":%.9g,\"completion\":%.9g,\"ticks\":%d,\"waste_full_ticks\":%d%s,\"partial\":%s}\r\n",
            b->workers / divisor, b->workersNeeded / divisor, b->factor / divisor,
            b->powerObservedWeight > 0
                ? b->poweredWeight * 100.0 / b->powerObservedWeight : -1.0,
            b->auxiliaryElectricityObserved ? b->auxiliaryElectricity : -1.0,
            b->completion / divisor,
            // Schema 5 stores this fraction as a whole number of equivalent ticks.
            b->ticks, (int)(b->wasteFullWeight / divisor * b->ticks + 0.5), water, b->partial ? "true" : "false");
        if (wrote < 0) ok = false; else used += wrote;
    }
    return ok ? used : 0;
}

static bool M1AppendRows(const M1ClosedRow* row, const char* data, DWORD length)
{
    if (InterlockedCompareExchange(&g_m1WriterDisabled, 0, 0)) return false;
    char directory[M1_PATH_CAPACITY], path[M1_PATH_CAPACITY];
    if (!M1ContextDirectory(row->folder, directory, sizeof(directory), row->loadState) ||
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s.jsonl", directory, row->epoch) < 0)
        return false;
    HANDLE file = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER original = {}, end = {};
    bool positioned = GetFileSizeEx(file, &original) && SetFilePointerEx(file, original, NULL, FILE_BEGIN);
    bool ok = positioned && M1WriteAll(file, data, length) && FlushFileBuffers(file);
    if (!ok && positioned)
    {
        bool rolledBack = SetFilePointerEx(file, original, &end, FILE_BEGIN) &&
                          SetEndOfFile(file) && FlushFileBuffers(file);
        if (!rolledBack) InterlockedExchange(&g_m1WriterDisabled, 1);
    }
    CloseHandle(file);
    return ok;
}

static int M1HistoryResource(const char* name)
{
    for (int i = 0; i < M1_RESOURCE_COUNT; i++)
        if (strcmp(name, kM1ResourceNames[i]) == 0) return i;
    return -1;
}

static unsigned long long M1HistoryEpochHash(const char* epoch);

static bool M1HistoryParseMetrics(char* begin, char* end,
                                  const StatsRenderSeriesDescriptor* descriptors,
                                  int descriptorCount,
                                  StatsRenderMetricValue* values, int* count)
{
    *count = 0;
    char* cursor = begin;
    while (cursor < end)
    {
        if (*cursor != '"') return false;
        char* quote = strchr(cursor + 1, '"');
        if (!quote || quote >= end || quote[1] != ':') return false;
        char resourceName[64];
        size_t length = (size_t)(quote - cursor - 1);
        if (!length || length >= sizeof(resourceName)) return false;
        memcpy(resourceName, cursor + 1, length);
        resourceName[length] = 0;

        char* quantityEnd = NULL;
        double quantity = strtod(quote + 2, &quantityEnd);
        if (quantityEnd == quote + 2 || !quantityEnd || quantityEnd > end ||
            !_finite(quantity) || quantity < 0.0 || quantity > FLT_MAX)
            return false;
        unsigned long long resourceKey = M1HistoryEpochHash(resourceName);
        int slot = -1;
        for (int i = 0; i < descriptorCount; i++)
            if (descriptors[i].resourceKey == resourceKey) { slot = i; break; }
        if (slot >= 0)
        {
            if (*count >= STATS_RENDER_METRIC_CAPACITY) return false;
            for (int i = 0; i < *count; i++)
                if (values[i].descriptorSlot == slot) return false;
            values[*count].descriptorSlot = (unsigned char)slot;
            values[*count].quantity = (float)quantity;
            (*count)++;
        }

        cursor = quantityEnd;
        if (cursor == end) break;
        if (*cursor != ',') return false;
        cursor++;
    }
    return cursor == end;
}

static bool M1HistoryValidateMetricObject(char* begin, char* end)
{
    unsigned long long keys[STATS_RENDER_METRIC_CAPACITY] = {};
    int count = 0;
    char* cursor = begin;
    while (cursor < end)
    {
        if (*cursor != '"' || count >= STATS_RENDER_METRIC_CAPACITY) return false;
        char* quote = strchr(cursor + 1, '"');
        if (!quote || quote >= end || quote[1] != ':') return false;
        size_t length = (size_t)(quote - cursor - 1);
        if (!length || length >= 64) return false;
        char name[64];
        memcpy(name, cursor + 1, length);
        name[length] = 0;
        unsigned long long key = M1HistoryEpochHash(name);
        for (int i = 0; i < count; ++i)
            if (keys[i] == key) return false;
        keys[count++] = key;
        char* quantityEnd = NULL;
        double quantity = strtod(quote + 2, &quantityEnd);
        if (quantityEnd == quote + 2 || !quantityEnd || quantityEnd > end ||
            !_finite(quantity) || quantity < 0.0 || quantity > FLT_MAX)
            return false;
        cursor = quantityEnd;
        if (cursor == end) break;
        if (*cursor != ',') return false;
        ++cursor;
    }
    return cursor == end;
}

static unsigned long long M1HistoryEpochHash(const char* epoch)
{
    unsigned long long hash = 1469598103934665603ULL;
    for (size_t i = 0; epoch[i]; i++)
    {
        hash ^= (unsigned char)epoch[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

static void M1HistoryAddMetrics(StatsRenderMetricValue* target, int* targetCount,
                                int* observations,
                                const StatsRenderMetricValue* values, int count,
                                bool includeCapacity, int* capacityObservations)
{
    for (int value = 0; value < count; ++value)
    {
        int slot = values[value].descriptorSlot;
        int index = -1;
        for (int i = 0; i < *targetCount; ++i)
            if (target[i].descriptorSlot == slot) { index = i; break; }
        if (index < 0 && *targetCount < STATS_RENDER_METRIC_CAPACITY)
        {
            index = (*targetCount)++;
            target[index].descriptorSlot = (unsigned char)slot;
        }
        if (index >= 0)
        {
            target[index].quantity += values[value].quantity;
            observations[index]++;
            if (includeCapacity)
            {
                target[index].capacity += values[value].capacity;
                capacityObservations[index]++;
            }
        }
    }
}

static HistoryBinningPlan M1HistoryPlan(const M1HistoryReader* reader)
{
    HistoryBinningPlan plan;
    plan.startOrdinal = reader->selectedStartOrdinal;
    plan.endOrdinal = reader->selectedEndOrdinal;
    plan.bucketWidth = reader->bucketWidth;
    return plan;
}

static void M1HistoryConsiderFrame(M1HistoryReader* reader,
                                   const StatsRenderDailyFrame* frame,
                                   bool capacitiesObserved)
{
    HistoryBinningPlan plan = M1HistoryPlan(reader);
    long long ordinal = (long long)frame->year * 365 + frame->day;
    if (!HistoryBinningContains(&plan, ordinal)) return;
    long long bucket = HistoryBinningBucket(&plan, ordinal);
    M1HistorySeedFactory* factory = &reader->factories[0];
    int index = -1;
    for (int i = 0; i < factory->count; ++i)
    {
        long long existing = HistoryBinningBucket(&plan,
            (long long)factory->days[i].frame.year * 365 + factory->days[i].frame.day);
        if (existing == bucket) { index = i; break; }
    }
    if (index < 0)
    {
        if (factory->count >= STATS_RENDER_FULL_DAYS)
        {
            reader->invalid = 1;
            return;
        }
        long long representative = HistoryBinningRepresentative(&plan, bucket);
        index = 0;
        while (index < factory->count)
        {
            long long current = (long long)factory->days[index].frame.year * 365 +
                                factory->days[index].frame.day;
            if (current > representative) break;
            ++index;
        }
        memmove(&factory->days[index + 1], &factory->days[index],
                (size_t)(factory->count - index) * sizeof(factory->days[0]));
        memmove(&factory->metricObservations[index + 1],
                &factory->metricObservations[index],
                (size_t)(factory->count - index) * sizeof(factory->metricObservations[0]));
        memmove(&factory->capacityObservations[index + 1],
                &factory->capacityObservations[index],
                (size_t)(factory->count - index) * sizeof(factory->capacityObservations[0]));
        memmove(&factory->scalarObservations[index + 1],
                &factory->scalarObservations[index],
                (size_t)(factory->count - index) * sizeof(factory->scalarObservations[0]));
        memset(&factory->days[index], 0, sizeof(factory->days[index]));
        memset(&factory->metricObservations[index], 0,
               sizeof(factory->metricObservations[index]));
        memset(&factory->capacityObservations[index], 0,
               sizeof(factory->capacityObservations[index]));
        memset(&factory->scalarObservations[index], 0,
               sizeof(factory->scalarObservations[index]));
        factory->count++;
        factory->days[index].frame.year = (int)(representative / 365);
        factory->days[index].frame.day = (int)(representative % 365);
        factory->days[index].frame.powerAvailability = 0.0f;
        factory->days[index].frame.auxiliaryElectricity = 0.0f;
    }
    StatsRenderDailyFrame* target = &factory->days[index].frame;
    unsigned shortInputs = 0;
    ++target->observedDays;
    ++target->limitDays[StatsFactoryDayLimit(&factory->factory, frame, &shortInputs)];
    for (int slot = 0; slot < STATS_RENDER_METRIC_CAPACITY; ++slot)
        if (shortInputs & (1u << slot)) ++target->inputShortDays[slot];
    if (!target->epochHash) target->epochHash = frame->epochHash;
    else if (target->epochHash != frame->epochHash) target->epochHash = 0;
    M1HistoryAddMetrics(target->outputs, &target->outputCount,
        factory->metricObservations[index][0], frame->outputs, frame->outputCount, false, NULL);
    M1HistoryAddMetrics(target->inputs, &target->inputCount,
        factory->metricObservations[index][1], frame->inputs, frame->inputCount, false, NULL);
    M1HistoryAddMetrics(target->acceptedOutputs, &target->acceptedOutputCount,
        factory->metricObservations[index][2], frame->acceptedOutputs,
        frame->acceptedOutputCount, false, NULL);
    M1HistoryAddMetrics(target->acceptedInputs, &target->acceptedInputCount,
        factory->metricObservations[index][3], frame->acceptedInputs,
        frame->acceptedInputCount, false, NULL);
    M1HistoryAddMetrics(target->stockInputs, &target->stockInputCount,
        factory->metricObservations[index][4], frame->stockInputs,
        frame->stockInputCount, false, NULL);
    M1HistoryAddMetrics(target->stockOutputs, &target->stockOutputCount,
        factory->metricObservations[index][5], frame->stockOutputs,
        frame->stockOutputCount, capacitiesObserved,
        factory->capacityObservations[index]);
    if (frame->waterDays)
    {
        ++target->waterDays;
        target->waterLowFlowPercent += frame->waterLowFlowPercent;
    }
    if (frame->qualityDays)
    {
        ++target->qualityDays;
        target->waterQualityPercent += frame->waterQualityPercent;
    }
    target->workers += frame->workers;
    target->workersNeeded += frame->workersNeeded;
    target->factor += frame->factor;
    factory->scalarObservations[index][0]++;
    factory->scalarObservations[index][1]++;
    factory->scalarObservations[index][2]++;
    if (frame->powerAvailability >= 0.0f)
    {
        target->powerAvailability += frame->powerAvailability;
        factory->scalarObservations[index][3]++;
    }
    if (frame->auxiliaryElectricity >= 0.0f)
    {
        target->auxiliaryElectricity += frame->auxiliaryElectricity;
        factory->scalarObservations[index][4]++;
    }
}

static bool M1HistoryParseLine(M1HistoryReader* reader, char* line, const char* fileEpoch,
                               int lineNumber)
{
    char epoch[M1_EPOCH_CAPACITY];
    int schema = 1;
    int year, day, logicalId, generation;
    int parsed = sscanf_s(line,
        "{\"schema\":%d,\"epoch\":\"%63[^\"]\",\"y\":%d,\"d\":%d,\"id\":\"F%d\",\"gen\":%d",
        &schema, epoch, (unsigned)_countof(epoch), &year, &day, &logicalId, &generation);
    if (parsed != 6)
    {
        schema = 1;
        parsed = sscanf_s(line,
            "{\"epoch\":\"%63[^\"]\",\"y\":%d,\"d\":%d,\"id\":\"F%d\",\"gen\":%d",
            epoch, (unsigned)_countof(epoch), &year, &day, &logicalId, &generation);
    }
    if ((parsed != 5 && parsed != 6) ||
        (schema != 1 && schema != 3 && schema != 4 && schema != 5) ||
        strcmp(epoch, fileEpoch) != 0 || year < 0 || day < 0 || day >= 365 ||
        logicalId <= 0 || logicalId > M1_MAX_LOGICAL_ID || generation < 0)
        return false;
    // As strict as the scan that keeps ids from being issued twice: %d also takes a sign.
    const char* digits = strstr(line, "\"id\":\"F");
    if (!digits || digits[7] < '0' || digits[7] > '9') return false;
    if (!reader->dateOnly && (year > reader->request.cutoffYear ||
        (year == reader->request.cutoffYear && day > reader->request.cutoffDay)))
        return false;
    char* definition = strstr(line, ",\"def\":\"");
    char* outputKey = definition ? strstr(definition + 8, ",\"out\":{") : NULL;
    char* inputKey = outputKey ? strstr(outputKey + 8, "},\"in\":{") : NULL;
    char* acceptedOutputKey = schema >= 3 && inputKey
        ? strstr(inputKey + 8, "},\"accepted_out\":{") : NULL;
    char* acceptedInputKey = acceptedOutputKey
        ? strstr(acceptedOutputKey + sizeof("},\"accepted_out\":{") - 1,
                 "},\"accepted_in\":{") : NULL;
    char* stockInputKey = acceptedInputKey
        ? strstr(acceptedInputKey + sizeof("},\"accepted_in\":{") - 1,
                  "},\"stock_in\":{") : NULL;
    char* stockOutputKey = schema >= 4 && stockInputKey
        ? strstr(stockInputKey + sizeof("},\"stock_in\":{") - 1,
                 "},\"stock_out\":{") : NULL;
    char* stockOutputCapacityKey = schema == 5 && stockOutputKey
        ? strstr(stockOutputKey + sizeof("},\"stock_out\":{") - 1,
                 "},\"stock_out_capacity\":{") : NULL;
    char* workers = schema >= 3
        ? (schema == 5
           ? (stockOutputCapacityKey
              ? strstr(stockOutputCapacityKey +
                           sizeof("},\"stock_out_capacity\":{") - 1,
                       "},\"workers\":") : NULL)
           : schema == 4
           ? (stockOutputKey
              ? strstr(stockOutputKey + sizeof("},\"stock_out\":{") - 1,
                       "},\"workers\":") : NULL)
           : (stockInputKey
              ? strstr(stockInputKey + sizeof("},\"stock_in\":{") - 1,
                       "},\"workers\":") : NULL))
        : (inputKey ? strstr(inputKey + 8, "},\"workers\":") : NULL);
    char* needed = workers ? strstr(workers, ",\"workers_needed\":") : NULL;
    char* factor = needed ? strstr(needed, ",\"factor\":") : NULL;
    char* powerAvailability = schema == 5 && factor
        ? strstr(factor, ",\"power_availability\":") : NULL;
    char* auxiliaryElectricity = powerAvailability
        ? strstr(powerAvailability, ",\"aux_electricity\":") : NULL;
    char* completion = schema == 5
        ? (auxiliaryElectricity ? strstr(auxiliaryElectricity, ",\"completion\":") : NULL)
        : (factor ? strstr(factor, ",\"completion\":") : NULL);
    char* ticksText = completion ? strstr(completion, ",\"ticks\":") : NULL;
    char* partial = ticksText ? strstr(ticksText, ",\"partial\":") : NULL;
    if (!definition || !outputKey || !inputKey ||
        (schema >= 3 && (!acceptedOutputKey || !acceptedInputKey || !stockInputKey)) ||
        (schema >= 4 && !stockOutputKey) ||
        (schema == 5 && !stockOutputCapacityKey) ||
        !workers || !needed || !factor ||
        (schema == 5 && (!powerAvailability || !auxiliaryElectricity)) ||
        !completion || !ticksText || !partial ||
        strncmp(partial + 1, "\"partial\":false}", 16) != 0)
        return false;
    char* tail = partial + 17;
    if (*tail == '\r') tail++;
    if (*tail != '\n' || tail[1] != 0) return false;
    char* ticksEnd = NULL;
    long ticks = strtol(ticksText + 9, &ticksEnd, 10);
    if (ticks <= 0 || !ticksEnd || *ticksEnd != ',') return false;
    // Schema 5 extension between ticks and partial: older readers skip this
    // space. Pre-extension days have no evidence of a waste limit.
    long wasteFullTicks = 0;
    const char wasteKey[] = ",\"waste_full_ticks\":";
    if (schema == 5 && !strncmp(ticksEnd, wasteKey, sizeof(wasteKey) - 1))
    {
        const char* start = ticksEnd + sizeof(wasteKey) - 1;
        char* end = NULL;
        wasteFullTicks = strtol(start, &end, 10);
        if (*start < '0' || *start > '9' || wasteFullTicks < 0 || wasteFullTicks > ticks)
            return false;
        ticksEnd = end;
    }
    // No fields on old or non-consuming days. -1 quality means the tank
    // never held water with a readable quality, not zero-quality water.
    double waterLow = -1.0, waterQuality = -1.0;
    if (schema == 5 && ticksEnd != partial)
    {
        const char lowKey[] = ",\"water_low_pct\":";
        const char qualityKey[] = ",\"water_quality_pct\":";
        if (strncmp(ticksEnd, lowKey, sizeof(lowKey) - 1)) return false;
        const char* start = ticksEnd + sizeof(lowKey) - 1;
        char* end = NULL;
        waterLow = strtod(start, &end);
        if (end == start || !_finite(waterLow) || waterLow < 0.0 || waterLow > 100.0 ||
            strncmp(end, qualityKey, sizeof(qualityKey) - 1)) return false;
        start = end + sizeof(qualityKey) - 1;
        waterQuality = strtod(start, &end);
        if (end == start || end != partial || !_finite(waterQuality) ||
            (waterQuality < 0.0 && waterQuality != -1.0) || waterQuality > 100.0) return false;
    }
    if (!M1HistoryValidateMetricObject(outputKey + 8, inputKey) ||
        !M1HistoryValidateMetricObject(inputKey + 8,
            schema >= 3 ? acceptedOutputKey : workers) ||
        (schema >= 3 &&
         (!M1HistoryValidateMetricObject(acceptedOutputKey +
                                            sizeof("},\"accepted_out\":{") - 1,
                                         acceptedInputKey) ||
          !M1HistoryValidateMetricObject(acceptedInputKey +
                                            sizeof("},\"accepted_in\":{") - 1,
                                         stockInputKey) ||
          !M1HistoryValidateMetricObject(stockInputKey +
                                            sizeof("},\"stock_in\":{") - 1,
                                         schema >= 4 ? stockOutputKey : workers))) ||
        (schema >= 4 &&
         !M1HistoryValidateMetricObject(stockOutputKey +
                                           sizeof("},\"stock_out\":{") - 1,
                                        schema == 5 ? stockOutputCapacityKey : workers)) ||
        (schema == 5 &&
         !M1HistoryValidateMetricObject(stockOutputCapacityKey +
                                           sizeof("},\"stock_out_capacity\":{") - 1,
                                        workers)))
        return false;

    char* workersEnd = NULL;
    char* neededEnd = NULL;
    char* factorEnd = NULL;
    char* powerEnd = NULL;
    char* auxiliaryEnd = NULL;
    char* completionEnd = NULL;
    double workersValue = strtod(workers + sizeof("},\"workers\":") - 1, &workersEnd);
    double neededValue = strtod(needed + sizeof(",\"workers_needed\":") - 1, &neededEnd);
    double factorValue = strtod(factor + sizeof(",\"factor\":") - 1, &factorEnd);
    double powerValue = schema == 5
        ? strtod(powerAvailability + sizeof(",\"power_availability\":") - 1, &powerEnd)
        : -1.0;
    double auxiliaryValue = schema == 5
        ? strtod(auxiliaryElectricity + sizeof(",\"aux_electricity\":") - 1,
                 &auxiliaryEnd) : -1.0;
    double completionValue = strtod(completion + sizeof(",\"completion\":") - 1,
                                    &completionEnd);
    if (!workersEnd || workersEnd != needed || !neededEnd || neededEnd != factor ||
        !factorEnd || factorEnd != (schema == 5 ? powerAvailability : completion) ||
        (schema == 5 && (!powerEnd || powerEnd != auxiliaryElectricity ||
                         !auxiliaryEnd || auxiliaryEnd != completion)) || !completionEnd ||
        completionEnd != ticksText || !_finite(completionValue) ||
        completionValue < 0.0 || !_finite(workersValue) ||
        workersValue < 0.0 || workersValue > FLT_MAX || !_finite(neededValue) ||
        neededValue < 0.0 || neededValue > FLT_MAX || !_finite(factorValue) ||
        factorValue < 0.0 || factorValue > FLT_MAX || !_finite(powerValue) ||
        powerValue < -1.0 || powerValue > 100.0 || !_finite(auxiliaryValue) ||
        auxiliaryValue < -1.0 || auxiliaryValue > FLT_MAX)
        return false;
    long long ordinal = (long long)year * 365 + day;
    reader->rowOrdinal = ordinal;
    if (reader->dateOnly) return true;
    bool projected = HistoryPersistenceProjectRow(&reader->projection,
                                                   reader->fileIndex, year, day);
    const StatsRenderFactoryRef* frameFactory = &reader->request.render.factory;
    if (frameFactory->logicalId != logicalId || frameFactory->generation != generation)
        return true;
    if (!projected)
        return true;
    StatsRenderDailyFrame frame = {};
    frame.year = year;
    frame.day = day;
    frame.epochHash = M1HistoryEpochHash(epoch);
    if (!M1HistoryParseMetrics(outputKey + 8, inputKey,
                               frameFactory->outputs, frameFactory->outputCount,
                               frame.outputs, &frame.outputCount) ||
        !M1HistoryParseMetrics(inputKey + 8,
                                schema >= 3 ? acceptedOutputKey : workers,
                               frameFactory->inputs, frameFactory->inputCount,
                               frame.inputs, &frame.inputCount))
        return false;
    if (schema >= 3 &&
        (!M1HistoryParseMetrics(acceptedOutputKey +
                                   sizeof("},\"accepted_out\":{") - 1,
                               acceptedInputKey,
                               frameFactory->outputs, frameFactory->outputCount,
                               frame.acceptedOutputs, &frame.acceptedOutputCount) ||
         !M1HistoryParseMetrics(acceptedInputKey +
                                   sizeof("},\"accepted_in\":{") - 1,
                               stockInputKey,
                               frameFactory->inputs, frameFactory->inputCount,
                               frame.acceptedInputs, &frame.acceptedInputCount) ||
         !M1HistoryParseMetrics(stockInputKey + sizeof("},\"stock_in\":{") - 1,
                                schema >= 4 ? stockOutputKey : workers,
                                frameFactory->inputs, frameFactory->inputCount,
                                frame.stockInputs, &frame.stockInputCount)))
        return false;
    if (schema >= 4 &&
        !M1HistoryParseMetrics(stockOutputKey + sizeof("},\"stock_out\":{") - 1,
                               schema == 5 ? stockOutputCapacityKey : workers,
                               frameFactory->outputs, frameFactory->outputCount,
                               frame.stockOutputs, &frame.stockOutputCount))
        return false;
    if (schema == 5)
    {
        StatsRenderMetricValue capacities[STATS_RENDER_METRIC_CAPACITY] = {};
        int capacityCount = 0;
        if (!M1HistoryParseMetrics(stockOutputCapacityKey +
                                      sizeof("},\"stock_out_capacity\":{") - 1,
                                   workers,
                                   frameFactory->outputs, frameFactory->outputCount,
                                   capacities, &capacityCount))
            return false;
        for (int stock = 0; stock < frame.stockOutputCount; stock++)
            for (int capacity = 0; capacity < capacityCount; capacity++)
                if (frame.stockOutputs[stock].descriptorSlot ==
                    capacities[capacity].descriptorSlot)
                {
                    frame.stockOutputs[stock].capacity = capacities[capacity].quantity;
                    break;
                }
    }
    frame.waterDays = waterLow >= 0.0;
    frame.qualityDays = waterQuality >= 0.0;
    frame.waterLowFlowPercent = (float)waterLow;
    frame.waterQualityPercent = (float)waterQuality;
    frame.workers = (float)workersValue;
    frame.workersNeeded = (float)neededValue;
    frame.factor = (float)factorValue;
    frame.wasteFullPercent = (float)(wasteFullTicks * 100.0 / ticks);
    frame.powerAvailability = (float)powerValue;
    frame.auxiliaryElectricity = (float)auxiliaryValue;
    if (reader->sourceRank != reader->fileIndex)
    {
        reader->sourceRank = reader->fileIndex;
        reader->sourceLastValid = 0;
    }
    if (reader->sourceLastValid && ordinal <= reader->sourceLastOrdinal)
    {
        // Factory JSONL is one row/date/file. Ambiguity is never double-counted.
        reader->invalid = 1;
        return false;
    }
    reader->sourceLastOrdinal = ordinal;
    reader->sourceLastValid = 1;
    if (reader->durableStartOrdinal < 0 || ordinal < reader->durableStartOrdinal)
        reader->durableStartOrdinal = ordinal;
    if (reader->durableEndOrdinal < 0 || ordinal > reader->durableEndOrdinal)
        reader->durableEndOrdinal = ordinal;
    if (reader->phase == 1)
        M1HistoryConsiderFrame(reader, &frame, schema == 5);
    return true;
}

static bool M1HistoryBinningSelfTest(void);
static bool M1HistoryLoadFenceSelfTest(void);
// The self-tests below assert on FINALIZED days, the way the panel sees them.
static void M1HistoryFinalizeFrame(M1HistorySeedFactory* source, int day);

static bool M1HistoryParserSelfTest(void)
{
    StatsRenderFactoryRef factory = {};
    factory.logicalId = 7;
    factory.generation = 1;
    factory.outputCount = 1;
    factory.inputCount = 1;
    factory.outputs[0].resource = 38;
    factory.outputs[0].resourceKey = M1HistoryEpochHash("clothes");
    factory.outputs[0].unitKind = STATS_UNIT_MASS;
    strcpy_s(factory.outputs[0].name, sizeof(factory.outputs[0].name), "clothes");
    factory.inputs[0].resource = 33;
    factory.inputs[0].resourceKey = M1HistoryEpochHash("fabric");
    factory.inputs[0].unitKind = STATS_UNIT_MASS;
    strcpy_s(factory.inputs[0].name, sizeof(factory.inputs[0].name), "fabric");

    static M1HistoryReader test;
    memset(&test, 0, sizeof(test));
    test.request.cutoffYear = 9999;
    test.request.cutoffDay = 364;
    test.request.render.factory = factory;
    test.factories[0].factory = factory;
    test.phase = 1;
    test.selectedStartOrdinal = 0;
    test.selectedEndOrdinal = LLONG_MAX;
    test.bucketWidth = 1;
    test.durableStartOrdinal = test.durableEndOrdinal = -1;
    test.sourceRank = -1;
    HistoryPersistenceInitProjection(&test.projection, 9999, 364);
    char legacyLine[] =
        "{\"epoch\":\"legacy\",\"y\":1982,\"d\":10,\"id\":\"F0007\",\"gen\":1,"
        "\"def\":\"clothing_factory\",\"out\":{\"clothes\":1.25},"
        "\"in\":{\"fabric\":2.5},\"workers\":70,\"workers_needed\":80,"
        "\"factor\":0.75,\"completion\":1,\"ticks\":1500,\"partial\":false}\n";
    if (!M1HistoryParseLine(&test, legacyLine, "legacy", 1) ||
        test.factories[0].count != 1 ||
        test.factories[0].days[0].frame.outputCount != 1 ||
        test.factories[0].days[0].frame.inputCount != 1 ||
        test.factories[0].days[0].frame.acceptedOutputCount != 0 ||
        test.factories[0].days[0].frame.acceptedInputCount != 0 ||
        test.factories[0].days[0].frame.stockInputCount != 0)
        return false;

    memset(&test, 0, sizeof(test));
    test.request.cutoffYear = 9999;
    test.request.cutoffDay = 364;
    test.request.render.factory = factory;
    test.factories[0].factory = factory;
    test.phase = 1;
    test.selectedStartOrdinal = 0;
    test.selectedEndOrdinal = LLONG_MAX;
    test.bucketWidth = 1;
    test.durableStartOrdinal = test.durableEndOrdinal = -1;
    test.sourceRank = -1;
    HistoryPersistenceInitProjection(&test.projection, 9999, 364);
    char currentLine[] =
        "{\"schema\":3,\"epoch\":\"current\",\"y\":1982,\"d\":11,"
        "\"id\":\"F0007\",\"gen\":1,\"def\":\"clothing_factory\","
        "\"out\":{\"clothes\":1.2},\"in\":{\"fabric\":2.4},"
        "\"accepted_out\":{\"clothes\":1.1},"
        "\"accepted_in\":{\"fabric\":2.2},\"stock_in\":{\"fabric\":8.5},"
        "\"workers\":72,\"workers_needed\":80,\"factor\":0.8,"
        "\"completion\":1,\"ticks\":1500,\"partial\":false}\n";
    if (!M1HistoryParseLine(&test, currentLine, "current", 1) ||
        test.factories[0].count != 1)
        return false;
    const StatsRenderDailyFrame* frame = &test.factories[0].days[0].frame;
    if (frame->outputCount != 1 || frame->inputCount != 1 ||
        frame->acceptedOutputCount != 1 || frame->acceptedInputCount != 1 ||
        frame->stockInputCount != 1 || frame->stockOutputCount != 0 ||
        frame->acceptedOutputs[0].quantity != 1.1f ||
        frame->acceptedInputs[0].quantity != 2.2f ||
        frame->stockInputs[0].quantity != 8.5f)
        return false;

    memset(&test, 0, sizeof(test));
    test.request.cutoffYear = 9999;
    test.request.cutoffDay = 364;
    test.request.render.factory = factory;
    test.factories[0].factory = factory;
    test.phase = 1;
    test.selectedStartOrdinal = 0;
    test.selectedEndOrdinal = LLONG_MAX;
    test.bucketWidth = 1;
    test.durableStartOrdinal = test.durableEndOrdinal = -1;
    test.sourceRank = -1;
    HistoryPersistenceInitProjection(&test.projection, 9999, 364);
    char schema4Line[] =
        "{\"schema\":4,\"epoch\":\"stockout\",\"y\":1982,\"d\":12,"
        "\"id\":\"F0007\",\"gen\":1,\"def\":\"clothing_factory\","
        "\"out\":{\"clothes\":1.2},\"in\":{\"fabric\":2.4},"
        "\"accepted_out\":{\"clothes\":1.1},"
        "\"accepted_in\":{\"fabric\":2.2},\"stock_in\":{\"fabric\":8.5},"
        "\"stock_out\":{\"clothes\":4.25},\"workers\":72,"
        "\"workers_needed\":80,\"factor\":0.8,\"completion\":1,"
        "\"ticks\":1500,\"partial\":false}\n";
    if (!M1HistoryParseLine(&test, schema4Line, "stockout", 1) ||
        test.factories[0].count != 1)
        return false;
    // A day is an ACCUMULATOR until it is finalized. Since bbb6301 the reader
    // sums observations into the bucket and divides at the end, so between
    // M1HistoryConsiderFrame and M1HistoryFinalizeFrame the fields below hold
    // running totals - powerAvailability and auxiliaryElectricity in particular
    // sit at 0.0f, because a "not measured" bucket has to start at zero to be
    // summable, and only finalize maps zero observations back to the -1
    // sentinel. What the panel is ever handed is the FINALIZED frame:
    // M1HistoryPublishBatch finalizes every day before publishing it.
    //
    // Assert against that, not against the accumulator. Reading the raw bucket
    // is what made this test start failing when bbb6301 changed the internal
    // representation while leaving the shipped values correct - and, because
    // stats.cpp refuses to activate when this test returns false, that stale
    // assertion blacked the whole plugin out on 2026-07-31. The -1 sentinel
    // itself is the thing worth protecting, so it stays asserted; only the
    // layer it is asserted at moves.
    M1HistoryFinalizeFrame(&test.factories[0], 0);
    frame = &test.factories[0].days[0].frame;
    if (frame->stockOutputCount != 1 || frame->stockOutputs[0].quantity != 4.25f ||
        frame->stockOutputs[0].capacity != 0.0f || frame->powerAvailability != -1.0f ||
        frame->auxiliaryElectricity != -1.0f)
        return false;

    memset(&test, 0, sizeof(test));
    test.request.cutoffYear = 9999;
    test.request.cutoffDay = 364;
    test.request.render.factory = factory;
    test.factories[0].factory = factory;
    test.phase = 1;
    test.selectedStartOrdinal = 0;
    test.selectedEndOrdinal = LLONG_MAX;
    test.bucketWidth = 1;
    test.durableStartOrdinal = test.durableEndOrdinal = -1;
    test.sourceRank = -1;
    HistoryPersistenceInitProjection(&test.projection, 9999, 364);
    char schema5Line[] =
        "{\"schema\":5,\"epoch\":\"capacity\",\"y\":1982,\"d\":13,"
        "\"id\":\"F0007\",\"gen\":1,\"def\":\"clothing_factory\","
        "\"out\":{\"clothes\":1.2},\"in\":{\"fabric\":2.4},"
        "\"accepted_out\":{\"clothes\":1.1},"
        "\"accepted_in\":{\"fabric\":2.2},\"stock_in\":{\"fabric\":8.5},"
        "\"stock_out\":{\"clothes\":4.25},"
        "\"stock_out_capacity\":{\"clothes\":7.5},\"workers\":72,"
        "\"workers_needed\":80,\"factor\":0.8,\"power_availability\":96.5,"
        "\"aux_electricity\":3.75,"
        "\"completion\":1,"
        "\"ticks\":1500,\"partial\":false}\n";
    if (!M1HistoryParseLine(&test, schema5Line, "capacity", 1) ||
        test.factories[0].count != 1)
        return false;
    // Same layer as the schema-4 block above: assert the finalized frame. Here
    // finalize divides by one observation, so this also pins that a single
    // measured day survives the averaging unchanged - the other half of the
    // sentinel contract the schema-4 block covers.
    M1HistoryFinalizeFrame(&test.factories[0], 0);
    frame = &test.factories[0].days[0].frame;
    if (frame->stockInputCount != 1 || frame->stockOutputCount != 1 ||
        frame->stockInputs[0].quantity != 8.5f ||
        frame->stockOutputs[0].quantity != 4.25f ||
        frame->stockOutputs[0].capacity != 7.5f ||
        frame->powerAvailability != 96.5f ||
        frame->auxiliaryElectricity != 3.75f || frame->limitDays[FACTORY_LIMIT_WASTE_FULL])
        return false;
    // An old schema-5 row followed by a new one: the limit is counted
    // from the original day's ticks, not classified after binning.
    char wasteLine[] =
        "{\"schema\":5,\"epoch\":\"capacity\",\"y\":1982,\"d\":14,"
        "\"id\":\"F0007\",\"gen\":1,\"def\":\"clothing_factory\","
        "\"out\":{\"clothes\":1.2},\"in\":{\"fabric\":2.4},"
        "\"accepted_out\":{},\"accepted_in\":{},\"stock_in\":{},"
        "\"stock_out\":{},\"stock_out_capacity\":{},\"workers\":72,"
        "\"workers_needed\":80,\"factor\":0.19,\"power_availability\":100,"
        "\"aux_electricity\":-1,\"completion\":1,"
        "\"ticks\":1500,\"waste_full_ticks\":900,\"partial\":false}\n";
    if (!M1HistoryParseLine(&test, wasteLine, "capacity", 2) ||
        test.factories[0].count != 2 ||
        test.factories[0].days[1].frame.limitDays[FACTORY_LIMIT_WASTE_FULL] != 1)
        return false;

    memset(&test, 0, sizeof(test));
    test.request.cutoffYear = 9999;
    test.request.cutoffDay = 364;
    test.request.render.factory = factory;
    test.factories[0].factory = factory;
    test.phase = 1;
    test.selectedStartOrdinal = 0;
    test.selectedEndOrdinal = LLONG_MAX;
    test.bucketWidth = 1;
    test.durableStartOrdinal = test.durableEndOrdinal = -1;
    test.sourceRank = -1;
    HistoryPersistenceInitProjection(&test.projection, 9999, 364);
    char newerOther[] =
        "{\"epoch\":\"newer\",\"y\":1982,\"d\":3,\"id\":\"F0008\",\"gen\":1,"
        "\"def\":\"other\",\"out\":{},\"in\":{},\"workers\":1,"
        "\"workers_needed\":1,\"factor\":1,\"completion\":1,\"ticks\":1,"
        "\"partial\":false}\n";
    char newerSelected[] =
        "{\"epoch\":\"newer\",\"y\":1982,\"d\":5,\"id\":\"F0007\",\"gen\":1,"
        "\"def\":\"selected\",\"out\":{\"clothes\":5},\"in\":{},"
        "\"workers\":1,\"workers_needed\":1,\"factor\":1,\"completion\":1,"
        "\"ticks\":1,\"partial\":false}\n";
    char olderSelected2[] =
        "{\"epoch\":\"older\",\"y\":1982,\"d\":2,\"id\":\"F0007\",\"gen\":1,"
        "\"def\":\"selected\",\"out\":{\"clothes\":2},\"in\":{},"
        "\"workers\":1,\"workers_needed\":1,\"factor\":1,\"completion\":1,"
        "\"ticks\":1,\"partial\":false}\n";
    char olderSelected4[] =
        "{\"epoch\":\"older\",\"y\":1982,\"d\":4,\"id\":\"F0007\",\"gen\":1,"
        "\"def\":\"selected\",\"out\":{\"clothes\":4},\"in\":{},"
        "\"workers\":1,\"workers_needed\":1,\"factor\":1,\"completion\":1,"
        "\"ticks\":1,\"partial\":false}\n";
    char olderSelected6[] =
        "{\"epoch\":\"older\",\"y\":1982,\"d\":6,\"id\":\"F0007\",\"gen\":1,"
        "\"def\":\"selected\",\"out\":{\"clothes\":6},\"in\":{},"
        "\"workers\":1,\"workers_needed\":1,\"factor\":1,\"completion\":1,"
        "\"ticks\":1,\"partial\":false}\n";
    if (!M1HistoryParseLine(&test, newerOther, "newer", 1) ||
        !M1HistoryParseLine(&test, newerSelected, "newer", 2))
        return false;
    test.fileIndex = 1;
    if (!M1HistoryParseLine(&test, olderSelected2, "older", 1) ||
        !M1HistoryParseLine(&test, olderSelected4, "older", 2) ||
        !M1HistoryParseLine(&test, olderSelected6, "older", 3) ||
        test.factories[0].count != 2 ||
        test.factories[0].days[0].frame.day != 2 ||
        test.factories[0].days[1].frame.day != 5)
        return false;
    return M1HistoryBinningSelfTest() && M1HistoryLoadFenceSelfTest();
}

static void M1HistoryCloseReader(M1HistoryReader* reader)
{
    if (reader->file) fclose(reader->file);
    reader->file = NULL;
    reader->active = 0;
}

static bool M1HistoryDateRow(void* context, char* line, size_t, const char* fileEpoch,
                             long long* ordinal, bool* sameEpoch)
{
    M1HistoryReader* reader = (M1HistoryReader*)context;
    if (!M1HistoryParseLine(reader, line, fileEpoch, 0)) return false;
    *ordinal = reader->rowOrdinal;
    *sameEpoch = true; // the parser accepts no other
    return true;
}

static void M1HistoryStartReader(M1HistoryReader* reader, const M1HistoryRequest* request)
{
    M1HistoryCloseReader(reader);
    memset(reader, 0, sizeof(*reader));
    memcpy(&reader->request, request, sizeof(*request));
    reader->durableStartOrdinal = -1;
    reader->durableEndOrdinal = -1;
    reader->sourceRank = -1;
    reader->factories[0].factory = request->render.factory;
    HistoryPersistenceInitProjection(&reader->projection,
                                     request->cutoffYear, request->cutoffDay);

    char directory[M1_PATH_CAPACITY], pattern[M1_PATH_CAPACITY];
    if (!M1ContextDirectory(request->folder, directory, sizeof(directory),
                            request->render.loadState) ||
        _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s\\*.jsonl", directory) < 0)
        return;
    reader->dateOnly = 1;
    WIN32_FIND_DATAA found;
    HANDLE find = FindFirstFileA(pattern, &found);
    if (find != INVALID_HANDLE_VALUE)
    {
        do
        {
            if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            size_t length = strlen(found.cFileName);
            if (length <= 6 || _stricmp(found.cFileName + length - 6, ".jsonl") != 0) continue;
            char epoch[M1_EPOCH_CAPACITY];
            size_t epochLength = length - 6;
            if (epochLength >= sizeof(epoch)) continue;
            memcpy(epoch, found.cFileName, epochLength);
            epoch[epochLength] = 0;
            char path[M1_PATH_CAPACITY];
            if (_snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s", directory,
                            found.cFileName) < 0)
            {
                reader->fileOverflow = 1;
                continue;
            }
            unsigned long long timestamp =
                ((unsigned long long)found.ftLastWriteTime.dwHighDateTime << 32) |
                found.ftLastWriteTime.dwLowDateTime;
            int index = reader->fileCount;
            HistoryPersistenceSourceKey source;
            HistoryPersistenceReadSourceKey(path, timestamp, M1HistoryDateRow, reader, &source);
            if (index >= M1_HISTORY_FILE_CAPACITY)
            {
                reader->fileOverflow = 1;
                index = 0;
                for (int i = 1; i < reader->fileCount; ++i)
                    if (HistoryPersistenceCompareSources(&reader->sources[i], reader->paths[i],
                                                         &reader->sources[index],
                                                         reader->paths[index]) > 0) index = i;
                if (HistoryPersistenceCompareSources(&source, path, &reader->sources[index],
                                                     reader->paths[index]) >= 0) continue;
            }
            else ++reader->fileCount;
            strcpy_s(reader->epochs[index], sizeof(reader->epochs[index]), epoch);
            strcpy_s(reader->paths[index], sizeof(reader->paths[index]), path);
            reader->sources[index] = source;
        } while (FindNextFileA(find, &found));
        FindClose(find);
    }
    reader->dateOnly = 0;
    if (!HistoryPersistenceSettleSourceOrder(reader->sources, &reader->paths[0][0],
                                             sizeof(reader->paths[0]), reader->fileCount))
        Logf("stats M3 HISTORY_ORDER context=%lld inferred=1 reason=file_times_unusable",
             request->render.loadState >> 1);
    for (int i = 0; i < reader->fileCount; ++i)
        for (int j = i + 1; j < reader->fileCount; ++j)
            if (HistoryPersistenceCompareSources(&reader->sources[i], reader->paths[i],
                                                 &reader->sources[j], reader->paths[j]) > 0)
            {
                char path[M1_PATH_CAPACITY], epoch[M1_EPOCH_CAPACITY];
                strcpy_s(path, sizeof(path), reader->paths[i]);
                strcpy_s(reader->paths[i], sizeof(reader->paths[i]), reader->paths[j]);
                strcpy_s(reader->paths[j], sizeof(reader->paths[j]), path);
                strcpy_s(epoch, sizeof(epoch), reader->epochs[i]);
                strcpy_s(reader->epochs[i], sizeof(reader->epochs[i]), reader->epochs[j]);
                strcpy_s(reader->epochs[j], sizeof(reader->epochs[j]), epoch);
                HistoryPersistenceSourceKey source = reader->sources[i];
                reader->sources[i] = reader->sources[j];
                reader->sources[j] = source;
            }
    if (reader->fileOverflow)
    {
        Logf("stats M3 HISTORY_SEED_TRUNCATED context=%lld files=%d reason=archive_limit_or_path",
              request->render.loadState >> 1, reader->fileCount);
    }
    reader->active = 1;
    Logf("stats M3 HISTORY_SEED_START context=%lld files=%d cutoff=%d/%d factories=%d",
          request->render.loadState >> 1, reader->fileCount, request->cutoffYear,
          request->cutoffDay, 1);
}

static bool M1HistoryBeginAggregation(M1HistoryReader* reader)
{
    if (reader->invalid || reader->durableStartOrdinal < 0 ||
        reader->durableEndOrdinal < reader->durableStartOrdinal)
        return false;
    HistoryBinningPlan plan = {};
    bool planned = HistoryBinningPlanRange(reader->durableStartOrdinal,
                                           reader->durableEndOrdinal,
                                           reader->request.render.startOrdinal,
                                           reader->request.render.endOrdinal,
                                           STATS_RENDER_FULL_DAYS, &plan);
    // An empty selection still has to leave the reader in a defined state: the
    // caller aborts on the false return, but a half-written plan would bin the
    // next request against this one's leftovers.
    reader->selectedStartOrdinal = plan.startOrdinal;
    reader->selectedEndOrdinal = plan.endOrdinal;
    reader->bucketWidth = plan.bucketWidth;
    StatsRenderFactoryRef factory = reader->request.render.factory;
    memset(&reader->factories[0], 0, sizeof(reader->factories[0]));
    reader->factories[0].factory = factory;
    reader->phase = 1;
    reader->fileIndex = 0;
    reader->line = 0;
    reader->sourceRank = -1;
    reader->sourceLastValid = 0;
    HistoryPersistenceInitProjection(&reader->projection,
                                     reader->request.cutoffYear,
                                     reader->request.cutoffDay);
    return planned;
}

// A metric slot only exists once some day observed it, so "absent" here is the
// slot not being present at all rather than a sentinel value; 0 is unreachable
// and is passed only so the shared rule has somewhere to land.
static void M1HistoryAverageMetrics(StatsRenderMetricValue* values, int count,
                                    const int* observations)
{
    for (int i = 0; i < count; ++i)
    {
        values[i].quantity =
            HistoryBinningAverageFloat(values[i].quantity, observations[i], 0.0f);
        values[i].observedDays = (unsigned short)(observations[i] < 65535 ? observations[i] : 65535);
    }
}

static void M1HistoryFinalizeFrame(M1HistorySeedFactory* source, int day)
{
    StatsRenderDailyFrame* frame = &source->days[day].frame;
    M1HistoryAverageMetrics(frame->outputs, frame->outputCount,
                            source->metricObservations[day][0]);
    M1HistoryAverageMetrics(frame->inputs, frame->inputCount,
                            source->metricObservations[day][1]);
    M1HistoryAverageMetrics(frame->acceptedOutputs, frame->acceptedOutputCount,
                            source->metricObservations[day][2]);
    M1HistoryAverageMetrics(frame->acceptedInputs, frame->acceptedInputCount,
                            source->metricObservations[day][3]);
    M1HistoryAverageMetrics(frame->stockInputs, frame->stockInputCount,
                            source->metricObservations[day][4]);
    M1HistoryAverageMetrics(frame->stockOutputs, frame->stockOutputCount,
                            source->metricObservations[day][5]);
    for (int metric = 0; metric < frame->stockOutputCount; ++metric)
        frame->stockOutputs[metric].capacity = HistoryBinningAverageFloat(
            frame->stockOutputs[metric].capacity,
            source->capacityObservations[day][metric], 0.0f);
    frame->waterLowFlowPercent = HistoryBinningAverageFloat(
        frame->waterLowFlowPercent, frame->waterDays, -1.0f);
    frame->waterQualityPercent = HistoryBinningAverageFloat(
        frame->waterQualityPercent, frame->qualityDays, -1.0f);
    frame->workers =
        HistoryBinningAverageFloat(frame->workers, source->scalarObservations[day][0], 0.0f);
    frame->workersNeeded = HistoryBinningAverageFloat(
        frame->workersNeeded, source->scalarObservations[day][1], 0.0f);
    frame->factor =
        HistoryBinningAverageFloat(frame->factor, source->scalarObservations[day][2], 0.0f);
    // -1 is this lane's not-measured sentinel: a bucket in which no day
    // measured power must plot a gap, never a real-looking 0%.
    frame->powerAvailability = HistoryBinningAverageFloat(
        frame->powerAvailability, source->scalarObservations[day][3], -1.0f);
    frame->auxiliaryElectricity = HistoryBinningAverageFloat(
        frame->auxiliaryElectricity, source->scalarObservations[day][4], -1.0f);
}

static void M1HistoryTestFrame(StatsRenderDailyFrame* frame, long long ordinal,
                               bool outputPresent, float output)
{
    memset(frame, 0, sizeof(*frame));
    frame->year = (int)(ordinal / 365);
    frame->day = (int)(ordinal % 365);
    frame->powerAvailability = -1.0f;
    frame->auxiliaryElectricity = -1.0f;
    if (outputPresent)
    {
        frame->outputCount = 1;
        frame->outputs[0].descriptorSlot = 0;
        frame->outputs[0].quantity = output;
    }
}

static bool M1HistoryTestRange(M1HistoryReader* reader, long long start, long long end)
{
    memset(reader, 0, sizeof(*reader));
    reader->request.render.factory.logicalId = 1;
    reader->request.render.factory.generation = 1;
    reader->request.render.startOrdinal = start;
    reader->request.render.endOrdinal = end;
    reader->durableStartOrdinal = start;
    reader->durableEndOrdinal = end;
    return M1HistoryBeginAggregation(reader);
}

static bool M1HistoryBinningSelfTest(void)
{
    // Width selection, bucket indexing and the average-over-observations rule
    // are shared with every other lane now. Prove the shared arithmetic before
    // asserting anything about how this lane applies it, so a shared-rule break
    // is not misread as a factory-lane break.
    if (!HistoryBinningSelfTest()) return false;

    static M1HistoryReader reader;
    StatsRenderDailyFrame frame = {};

    if (!M1HistoryTestRange(&reader, 1000, 1095) || reader.bucketWidth != 1) return false;
    for (long long day = 1000; day <= 1095; ++day)
    {
        M1HistoryTestFrame(&frame, day, true, (float)day);
        M1HistoryConsiderFrame(&reader, &frame, false);
    }
    if (reader.factories[0].count != STATS_RENDER_FULL_DAYS) return false;

    if (!M1HistoryTestRange(&reader, 1000, 1399) || reader.bucketWidth <= 1) return false;
    for (long long day = 1000; day <= 1399; ++day)
    {
        M1HistoryTestFrame(&frame, day, true, 1.0f);
        M1HistoryConsiderFrame(&reader, &frame, false);
    }
    if (reader.factories[0].count > STATS_RENDER_FULL_DAYS ||
        reader.selectedStartOrdinal != 1000 || reader.selectedEndOrdinal != 1399)
        return false;

    if (!M1HistoryTestRange(&reader, 0, 2)) return false;
    M1HistoryTestFrame(&frame, 0, true, 1.0f);
    M1HistoryConsiderFrame(&reader, &frame, false);
    M1HistoryTestFrame(&frame, 2, true, 1.0f);
    M1HistoryConsiderFrame(&reader, &frame, false);
    if (reader.factories[0].count != 2) return false;

    if (!M1HistoryTestRange(&reader, 0, 5)) return false;
    reader.bucketWidth = 2;
    for (long long day = 0; day <= 1; ++day)
    {
        M1HistoryTestFrame(&frame, day, true, 0.0f);
        M1HistoryConsiderFrame(&reader, &frame, false);
    }
    for (long long day = 4; day <= 5; ++day)
    {
        M1HistoryTestFrame(&frame, day, true, 5.0f);
        M1HistoryConsiderFrame(&reader, &frame, false);
    }
    if (reader.factories[0].count != 2 ||
        reader.factories[0].days[0].frame.day != 0 ||
        reader.factories[0].days[1].frame.day != 4)
        return false;

    if (!M1HistoryTestRange(&reader, 0, 1)) return false;
    reader.bucketWidth = 2;
    M1HistoryTestFrame(&frame, 0, true, 2.0f);
    M1HistoryConsiderFrame(&reader, &frame, false);
    M1HistoryTestFrame(&frame, 1, true, 4.0f);
    M1HistoryConsiderFrame(&reader, &frame, false);
    M1HistoryFinalizeFrame(&reader.factories[0], 0);
    if (reader.factories[0].days[0].frame.outputs[0].quantity != 3.0f) return false;

    if (!M1HistoryTestRange(&reader, 0, 1)) return false;
    reader.bucketWidth = 2;
    M1HistoryTestFrame(&frame, 0, true, 6.0f);
    M1HistoryConsiderFrame(&reader, &frame, false);
    M1HistoryTestFrame(&frame, 1, false, 0.0f);
    M1HistoryConsiderFrame(&reader, &frame, false);
    M1HistoryFinalizeFrame(&reader.factories[0], 0);
    if (reader.factories[0].days[0].frame.outputs[0].quantity != 6.0f ||
        reader.factories[0].days[0].frame.outputs[0].observedDays != 1 ||
        reader.factories[0].days[0].frame.observedDays != 2) return false;

    // powerAvailability and auxiliaryElectricity carry a -1 "not measured"
    // sentinel, so they cannot be summed the way the metrics above are: a
    // bucket starts them at 0 and counts observations separately. Two things
    // therefore have to hold, and until now neither was tested - which is how a
    // stale assertion about them could survive review and blackout the plugin.
    //
    // 1. A bucket where NO day measured power finalizes back to the -1
    //    sentinel, so the panel plots a gap rather than a real-looking 0%.
    if (!M1HistoryTestRange(&reader, 0, 1)) return false;
    reader.bucketWidth = 2;
    M1HistoryTestFrame(&frame, 0, true, 1.0f);
    M1HistoryConsiderFrame(&reader, &frame, false);
    M1HistoryTestFrame(&frame, 1, true, 1.0f);
    M1HistoryConsiderFrame(&reader, &frame, false);
    M1HistoryFinalizeFrame(&reader.factories[0], 0);
    if (reader.factories[0].days[0].frame.powerAvailability != -1.0f ||
        reader.factories[0].days[0].frame.auxiliaryElectricity != -1.0f)
        return false;

    // 2. A bucket where only SOME days measured power averages over the days
    //    that measured it, not over the days in the bucket. Dividing by the
    //    bucket width instead would halve every reading next to an unmeasured
    //    day and the chart would silently understate availability.
    if (!M1HistoryTestRange(&reader, 0, 1)) return false;
    reader.bucketWidth = 2;
    M1HistoryTestFrame(&frame, 0, true, 1.0f);
    frame.powerAvailability = 80.0f;
    frame.auxiliaryElectricity = 4.0f;
    M1HistoryConsiderFrame(&reader, &frame, false);
    M1HistoryTestFrame(&frame, 1, true, 1.0f); // leaves power/aux at -1
    M1HistoryConsiderFrame(&reader, &frame, false);
    M1HistoryFinalizeFrame(&reader.factories[0], 0);
    if (reader.factories[0].count != 1 ||
        reader.factories[0].days[0].frame.powerAvailability != 80.0f ||
        reader.factories[0].days[0].frame.auxiliaryElectricity != 4.0f)
        return false;

    if (!M1HistoryTestRange(&reader, 0, 364)) return false;
    for (long long day = 0; day <= 364; ++day)
    {
        M1HistoryTestFrame(&frame, day, true, 1.0f);
        M1HistoryConsiderFrame(&reader, &frame, false);
    }
    if (reader.factories[0].count > STATS_RENDER_FULL_DAYS) return false;
    reader.request.render.startOrdinal = 100;
    reader.request.render.endOrdinal = 106;
    if (!M1HistoryBeginAggregation(&reader) || reader.bucketWidth != 1) return false;
    for (long long day = 100; day <= 106; ++day)
    {
        M1HistoryTestFrame(&frame, day, true, 1.0f);
        M1HistoryConsiderFrame(&reader, &frame, false);
    }
    return reader.factories[0].count == 7;
}

static bool M1HistoryLoadMatches(LONG64 requestLoad, LONG64 currentLoad)
{
    return currentLoad && requestLoad == currentLoad;
}

static bool M1HistoryLoadFenceSelfTest(void)
{
    static M1HistoryReader active; // too large for the stack
    active.active = 1;
    active.request.render.loadState = 101;
    const LONG64 currentLoad = 202;
    if (!active.active ||
        M1HistoryLoadMatches(active.request.render.loadState, currentLoad)) return false;

    M1HistoryRequest queued[3] = {};
    queued[0].render.loadState = 101;
    queued[1].render.loadState = 101;
    queued[2].render.loadState = currentLoad;
    int tail = 0;
    while (tail < 3 &&
           !M1HistoryLoadMatches(queued[tail].render.loadState, currentLoad)) ++tail;
    if (tail != 2 ||
        !M1HistoryLoadMatches(queued[tail].render.loadState, currentLoad)) return false;

    M1HistoryBatch completed = {};
    completed.request.loadState = 101;
    return !M1HistoryLoadMatches(completed.request.loadState, currentLoad);
}

static bool M1HistoryPublishBatch(M1HistoryReader* reader)
{
    LONG64 currentLoad = InterlockedCompareExchange64(&g_m1ActiveLoadState, 0, 0);
    if (!M1HistoryLoadMatches(reader->request.render.loadState, currentLoad))
    {
        M1HistoryCloseReader(reader);
        return true;
    }
    LONG64 head = InterlockedCompareExchange64(&g_m1HistoryBatchHead, 0, 0);
    LONG64 tail = InterlockedCompareExchange64(&g_m1HistoryBatchTail, 0, 0);
    if (head - tail >= M1_HISTORY_RESPONSE_QUEUE_CAPACITY) return false;
    int index = (int)(head % M1_HISTORY_RESPONSE_QUEUE_CAPACITY);
    M1HistoryBatch* batch = &g_m1HistoryBatches[index];
    batch->request = reader->request.render;
    batch->durableStartOrdinal = reader->invalid ? -1 : reader->durableStartOrdinal;
    batch->durableEndOrdinal = reader->invalid ? -1 : reader->durableEndOrdinal;
    batch->factoryCount = 1;
    int frameRows = 0;
    for (int i = 0; i < batch->factoryCount; i++)
    {
        M1HistorySeedFactory* source = &reader->factories[i];
        for (int a = 1; a < source->count; a++)
        {
            M1HistorySeedFrame value = source->days[a];
            int b = a;
            while (b > 0 &&
                   (source->days[b - 1].frame.year > value.frame.year ||
                    (source->days[b - 1].frame.year == value.frame.year &&
                     source->days[b - 1].frame.day > value.frame.day)))
            {
                source->days[b] = source->days[b - 1];
                b--;
            }
            source->days[b] = value;
        }
        M1HistoryBatchFactory* target = &batch->factories[i];
        target->factory = source->factory;
        target->count = reader->invalid ? 0 : source->count;
        frameRows += target->count;
        for (int day = 0; day < target->count; day++)
        {
            M1HistoryFinalizeFrame(source, day);
            target->days[day] = source->days[day].frame;
        }
    }
    MemoryBarrier();
    currentLoad = InterlockedCompareExchange64(&g_m1ActiveLoadState, 0, 0);
    if (!M1HistoryLoadMatches(reader->request.render.loadState, currentLoad))
    {
        M1HistoryCloseReader(reader);
        return true;
    }
    InterlockedExchange64(&g_m1HistoryBatchHead, head + 1);
    if (reader->invalid)
        Logf("stats M3 HISTORY_RANGE_REJECT request=%ld reason=order_or_capacity",
             reader->request.render.requestId);
    Logf("stats M3 HISTORY_RANGE_DONE context=%lld request=%ld width=%lld frames=%d",
           batch->request.loadState >> 1, batch->request.requestId,
           reader->bucketWidth, frameRows);
    M1HistoryCloseReader(reader);
    return true;
}

static void M1HistoryReporterPump(void)
{
    static M1HistoryReader reader;
    LONG64 currentLoad = InterlockedCompareExchange64(&g_m1ActiveLoadState, 0, 0);
    if (reader.active &&
        !M1HistoryLoadMatches(reader.request.render.loadState, currentLoad))
        M1HistoryCloseReader(&reader);
    if (!reader.active)
    {
        for (;;)
        {
            LONG64 tail = InterlockedCompareExchange64(&g_m1HistoryRequestTail, 0, 0);
            LONG64 head = InterlockedCompareExchange64(&g_m1HistoryRequestHead, 0, 0);
            if (tail >= head) break;
            M1HistoryRequest request =
                g_m1HistoryRequests[tail % M1_HISTORY_REQUEST_QUEUE_CAPACITY];
            MemoryBarrier();
            InterlockedExchange64(&g_m1HistoryRequestTail, tail + 1);
            if (!M1HistoryLoadMatches(request.render.loadState, currentLoad)) continue;
            M1HistoryStartReader(&reader, &request);
            break;
        }
    }
    if (!reader.active) return;

    int budget = M1_HISTORY_LINES_PER_PUMP;
    char line[4096];
    while (budget > 0)
    {
        if (!reader.file)
        {
            if (reader.fileIndex >= reader.fileCount)
            {
                if (reader.phase == 0 && M1HistoryBeginAggregation(&reader))
                    continue;
                M1HistoryPublishBatch(&reader);
                return;
            }
            if (fopen_s(&reader.file, reader.paths[reader.fileIndex], "rb") != 0)
            {
                reader.fileIndex++;
                continue;
            }
            reader.line = 0;
        }

        if (!fgets(line, sizeof(line), reader.file))
        {
            fclose(reader.file);
            reader.file = NULL;
            reader.fileIndex++;
            continue;
        }
        reader.line++;
        budget--;
        size_t length = strlen(line);
        if (!length || line[length - 1] != '\n')
        {
            int c;
            int drained = 0;
            while (drained < 4096 && (c = fgetc(reader.file)) != '\n' && c != EOF) drained++;
            if (drained == 4096 && c != '\n' && c != EOF)
            {
                fclose(reader.file);
                reader.file = NULL;
                reader.fileIndex++;
            }
            continue;
        }
        M1HistoryParseLine(&reader, line, reader.epochs[reader.fileIndex], reader.line);
    }
}

static void M1DrainRows(void)
{
    // The simulation cannot reuse these slots until tail advances. Drain one
    // bounded, contiguous run of the same file with a single durable append.
    static char data[128 * 1024];
    for (;;)
    {
        LONG64 tail = g_m1RingTail;
        LONG64 head = InterlockedCompareExchange64(&g_m1RingHead, 0, 0);
        if (tail >= head) break;
        const M1ClosedRow* first = &g_m1Ring[tail % M1_RING_CAPACITY];
        int count = 0;
        DWORD length = 0;
        char line[8192];
        while (tail + count < head && count < 64 && length + sizeof(line) <= sizeof(data))
        {
            const M1ClosedRow* row = &g_m1Ring[(tail + count) % M1_RING_CAPACITY];
            if (row->loadState != first->loadState || strcmp(row->folder, first->folder) ||
                strcmp(row->epoch, first->epoch)) break;
            int used = M1FormatRow(row, line);
            if (!used) break;
            memcpy(data + length, line, used);
            length += used;
            ++count;
        }
        if (!count) count = 1; // a malformed first row fails on its own
        bool ok = length && M1AppendRows(first, data, length);
        InterlockedExchangeAdd(ok ? &g_m1RowsWritten : &g_m1IoErrors, count);
#if STATS_FEAT_DASHBOARD
        // The last days of every factory. The render cache has room for those of 64.
        for (int i = 0; g_statsRuntimeFeatures.dashboard && i < count; ++i)
        {
            const M1ClosedRow& row = g_m1Ring[(tail + i) % M1_RING_CAPACITY];
            if (row.bucket.partial) continue;
            StatsRenderDailyFrame frame;
            StatsRenderFactoryRef factory;
            M1BuildFrame(&row.bucket, row.loadState, row.epoch, factory, frame);
            DashboardNoteFactoryDay(row.loadState, row.bucket.logicalId, row.bucket.generation, row.bucket.definition, &frame);
        }
#endif
        InterlockedExchange64(&g_m1RingTail, tail + count);
    }
}

static bool M1SameHistory(const char* left, LONG64 leftState, const char* right,
                          LONG64 rightState)
{
    char a[SAVE_FOLDER_CAPACITY], b[SAVE_FOLDER_CAPACITY];
    return M1ResolveFolder(left, a, sizeof(a), leftState) &&
           M1ResolveFolder(right, b, sizeof(b), rightState) && _stricmp(a, b) == 0;
}

#define M1_CONTEXT_RETRY_MS 5000

static void M1ReporterPump(void)
{
    static LONG64 reporterContextState;
    static LONG64 persistedLoadState;
    static LONG persistedRevision;
    static LONG64 retryState;
    static ULONGLONG retryAt;

    LONG identityIndex = InterlockedCompareExchange(&g_m1PublishedIdentity, 0, 0);
    char unsavedTable[SAVE_FOLDER_CAPACITY] = {};
    LONG64 unsavedState = 0;
    if (identityIndex >= 0 && identityIndex <= 1)
    {
        M1IdentitySnapshot snapshot = {};
        if (M1CopyStable(&snapshot, &g_m1IdentitySnapshots[identityIndex], sizeof(snapshot),
                         &g_m1IdentitySnapshots[identityIndex].sequence) &&
            (snapshot.loadState != persistedLoadState || snapshot.revision != persistedRevision))
        {
            if (M1PersistIdentities(&snapshot))
            {
                persistedLoadState = snapshot.loadState;
                persistedRevision = snapshot.revision;
            }
            else
            {
                InterlockedIncrement(&g_m1IoErrors);
                strcpy_s(unsavedTable, sizeof(unsavedTable), snapshot.folder);
                unsavedState = snapshot.loadState;
            }
        }
    }

    LONG64 confirmed = InterlockedCompareExchange64(&g_confirmedLoadState, 0, 0);
    // Rows still queued were collected before that load, and the scan that keeps new ids
    // clear of old ones reads the disk.
    M1DrainRows();
    char folder[SAVE_FOLDER_CAPACITY];
    // The save being loaded may have been written moments ago and not be linked to its
    // history yet. Reading it through its previous link, or none, would start its
    // factories from the wrong table for the whole session.
    if (confirmed && confirmed != reporterContextState &&
        (confirmed != retryState || GetTickCount64() >= retryAt) &&
        CopyConfirmedSaveFolder(confirmed, folder, sizeof(folder)) &&
        !SaveAssociationPending(folder) &&
        !(unsavedTable[0] && M1SameHistory(unsavedTable, unsavedState, folder, confirmed)))
    {
        M1Context context = {};
        context.loadState = confirmed;
        strcpy_s(context.folder, sizeof(context.folder), folder);
        HistoryPersistenceFormatEpoch(context.epoch, sizeof(context.epoch), confirmed >> 1);
        if (!M1LoadIdentities(folder, &context))
        {
            retryState = confirmed;
            retryAt = GetTickCount64() + M1_CONTEXT_RETRY_MS;
        }
        else if (!SaveAssociationPending(folder)) // saved again while the table was read
        {
            M1PublishContext(&context);
            reporterContextState = confirmed;
            Logf("stats M1 CONTEXT_READY sequence=%lld folder=\"%s\" epoch=%s identities=%d next_id=%d",
                 confirmed >> 1, folder, context.epoch, context.identityCount,
                 context.nextLogicalId);
        }
    }
    M1HistoryReporterPump();
}

#endif
