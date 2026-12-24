// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Slice H-1. Fixed-capacity, allocation-free type-70 daily history.
#include "heat_history.h"
#include "history_tail.h"
#include "history_binning.h"
#include "history_persistence.h"
#include "stats_render.h"
#include "tsm_abi.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "history_reporter.h"
#include "stats_history_index.h"
#include <float.h>
#include <limits.h>
#include <math.h>
#include "connected_stock.h"
#include "stats_crew.h"
#include "stats_sample_range.h"
#include <stdio.h>
#include <string.h>

namespace
{
static const double HEAT_HISTORY_MIN_WORKDAY_EXPOSURE = 0.25;
static const TsmHost* g_host;
static HeatHistoryConfig g_config;
static HeatDispatchContext g_context;
static int g_open;
static int g_hookInstalled;
static int g_canary;
static char g_canaryName[48];
static int g_nextLogicalId = 1;
static long long g_lastLoadState;
static volatile LONG g_sequence;
static volatile LONG g_healthSequence;

struct RecipeSet
{
    unsigned char* resource[HEAT_HISTORY_RESOURCE_CAP];
    char name[HEAT_HISTORY_RESOURCE_CAP][64];
    float rate[HEAT_HISTORY_RESOURCE_CAP];
    int count;
};

struct Bucket
{
    int ordinal;
    int year;
    int day;
    int partial;
    double generatedRaw;
    double fuelConsumed;
    double stockWeighted;
    double capacityWeighted;
    double workersWeighted;
    double workersMaxWeighted;
    double factorWeighted;
    double stateWeight;
    double stockWeight;
    unsigned intervals;
    // Subset of `intervals` on which the plant was measured idle. Never exceeds
    // `intervals`: both are counted in the same exposure-weighted block.
    unsigned idleIntervals;
    int generatedValid;
    int fuelConsumedValid;
    int stateValid;
    int flowInvalid;
    int stockInvalid;
    char epoch[HEAT_HISTORY_EPOCH_CAPACITY];
};

struct StoredDay
{
    HeatRenderDay render;
    char epoch[HEAT_HISTORY_EPOCH_CAPACITY];
};

struct Series
{
    int used;
    int seen;
    void* building;
    long long loadState;
    int logicalId;
    int generation;
    int missed;
    int gone;    // left this world; the slot is free for another plant
    int serial;
    int qx;
    int qz;
    unsigned long long signature;
    unsigned long long productionDigest;
    unsigned long long consumptionDigest;
    int identityQueued;
    int replacedLogicalId;
    unsigned char* heatResource;
    unsigned char* fuelResource;
    char definition[64];
    char fuel[64];
    HeatRenderBuilding* published;
    void* heldDescriptor;
    double workers, workersMax, factor;
    bool haveState, haveStock;
    double stock, capacity;
    int bucketOpen;
    Bucket bucket;
    int dayCount;
    StoredDay days[HEAT_HISTORY_RENDER_DAYS];
    // The full-span binned history. Seeded wholesale from the archive when the
    // seed is adopted, appended to as live days close, wiped with the rest of
    // the series on every seam - the ring and the daily tail go stale or reset
    // together instead of separately.
    HeatSpanRing span;
};
static Series g_series[HEAT_HISTORY_MAX_BUILDINGS];
static StatsHistoryIndex<HEAT_HISTORY_MAX_BUILDINGS,
    StatsTrackedIndex<HEAT_HISTORY_MAX_BUILDINGS, STATS_TRACK_HEAT>> g_byAddress;
static StatsHistoryIndex<HEAT_HISTORY_MAX_BUILDINGS> g_byPosition;
static StatsIndex<HEAT_HISTORY_MAX_BUILDINGS> g_publishedIndex;
static int g_firstUnused, g_firstGone;

static void ResetSeries()
{
    g_byAddress.clear();
    g_byPosition.clear();
    g_firstUnused = 0;
    g_firstGone = HEAT_HISTORY_MAX_BUILDINGS;
    memset(g_series, 0, sizeof(g_series));
}
static HeatRenderBuilding g_published[HEAT_HISTORY_MAX_BUILDINGS];
static int g_publishedCount;
static HeatHistoryHealth g_health;
static HeatHistoryHealth g_healthSnapshot;
static volatile LONG64 g_renderFaults;
static int g_incompleteOrdinal = -1;
struct IncompleteBuilding { void* building; int ordinal; };
static IncompleteBuilding g_incompleteBuilding[HEAT_HISTORY_MAX_BUILDINGS];
static StatsHistoryIndex<HEAT_HISTORY_MAX_BUILDINGS> g_incompleteIndex;
static int g_nextIncomplete, g_lastIncompleteOrdinal;

static void ResetIncomplete()
{
    memset(g_incompleteBuilding, 0, sizeof(g_incompleteBuilding));
    g_incompleteIndex.clear();
    g_nextIncomplete = 0;
}

#define HEAT_PERSISTENCE_RING_CAPACITY (2 * HEAT_HISTORY_MAX_BUILDINGS)
#define HEAT_IDENTITY_EVENT_CAPACITY (2 * HEAT_HISTORY_MAX_BUILDINGS)
#define HEAT_ARCHIVE_ROW_CAPACITY (HEAT_HISTORY_MAX_BUILDINGS * HEAT_HISTORY_RENDER_DAYS)
#define HEAT_METRIC_COUNT 5

struct PersistenceRowSlot { volatile LONG ready; HistoryPersistenceRow row; };
struct IdentityEvent
{
    long long loadState;
    HistoryPersistenceIdentity identity;
    int replacedLogicalId; // the id whose slot this one took, or 0
    char folder[HEAT_HISTORY_FOLDER_CAPACITY];
};
struct IdentityEventSlot { volatile LONG ready; IdentityEvent event; };
struct ContextRequest
{
    volatile LONG sequence;
    long long request;
    long long loadState;
    int year;
    int day;
    char folder[HEAT_HISTORY_FOLDER_CAPACITY];
};
struct IdentitySeed
{
    volatile LONG sequence;
    long long request;
    int count;
    int nextLogicalId;
    HistoryPersistenceIdentity identities[HEAT_HISTORY_MAX_BUILDINGS];
};
struct ArchivedRow
{
    int logicalId;
    int generation;
    int year;
    int day;
    double workdays;
    double generatedGJ;
    double fuelConsumed;
    double fuelStock;
    double fuelCapacity;
    double workers;
    double workersMax;
    double factor;
    char epoch[HEAT_HISTORY_EPOCH_CAPACITY];
};
// Built from EVERY projected archive row, not from the few rows per identity the
// seed keeps for the daily tail. That distinction is the whole reason this side
// table exists: AddArchiveRow drops or replaces rows past the tail, and the
// dropped rows are exactly the rows the long view is made of. Indexed by the
// reporter's identity slot; keyed by logicalId/generation for the adopt-time
// match, because the game thread has no business assuming the reporter's order.
struct ArchiveSpanSeed
{
    int logicalId;
    int generation;
    HeatSpanRing ring;
};
struct ArchiveSeed
{
    volatile LONG sequence;
    long long request;
    int count;
    ArchivedRow rows[HEAT_ARCHIVE_ROW_CAPACITY];
    ArchiveSpanSeed spans[HEAT_HISTORY_MAX_BUILDINGS];
};
struct ReporterState
{
    long long request;
    long long loadState;
    char folder[HEAT_HISTORY_FOLDER_CAPACITY];
    int identityCount;
    int nextLogicalId;
    HistoryPersistenceIdentity identities[HEAT_HISTORY_MAX_BUILDINGS];
    HistoryPersistenceArchiveReader archive;
    int archiveLoading;
    int sidecarDirty; // the table on disk is older than `identities`
    int contextResolved;
    HistoryPersistenceProjection projection;
};

static PersistenceRowSlot g_persistenceRing[HEAT_PERSISTENCE_RING_CAPACITY];
static volatile LONG g_persistenceWrite, g_persistenceRead;
static IdentityEventSlot g_identityEvents[HEAT_IDENTITY_EVENT_CAPACITY];
static volatile LONG g_identityEventWrite, g_identityEventRead;
static ContextRequest g_contextRequest;
static IdentitySeed g_identitySeed;
static ArchiveSeed g_archiveSeed;
static ReporterState g_reporter;
// A context whose identity table could not be read is retried, not guessed at.
static ULONGLONG g_adoptRetryAt;
static long long g_adoptRetryRequest;
static long long g_nextContextRequest, g_adoptedIdentityRequest, g_adoptedArchiveRequest;
static int g_identityReady, g_archiveReady;
static char g_activeFolder[HEAT_HISTORY_FOLDER_CAPACITY];
static char g_activeEpoch[HEAT_HISTORY_EPOCH_CAPACITY];
static int g_dateValid, g_dateYear, g_dateDay, g_pendingGap;
static volatile LONG64 g_droppedRows, g_ioErrors;
static volatile LONG g_archiveHealthy;

static_assert((HEAT_PERSISTENCE_RING_CAPACITY & (HEAT_PERSISTENCE_RING_CAPACITY - 1)) == 0,
              "heat persistence ring must be a power of two");

static bool PersistenceReady(int identityReady, int archiveReady)
{
    return identityReady != 0 && archiveReady != 0;
}

static bool Finite(double value)
{
    return _finite(value) != 0;
}

static bool ReadName(const unsigned char* p, char* out, size_t capacity)
{
    out[0] = 0;
    if (!p || capacity < 2 || !StatsSampleRange(p, capacity)) return false;
    size_t i = 0;
    for (; i + 1 < capacity; ++i)
    {
        unsigned char c = p[i];
        if (!c) break;
        if (c < 32 || c > 126) { out[0] = 0; return false; }
        out[i] = (char)c;
    }
    out[i] = 0;
    return i > 0;
}

static unsigned long long HashBytes(unsigned long long hash, const void* data, size_t size)
{
    const unsigned char* bytes = (const unsigned char*)data;
    for (size_t i = 0; i < size; ++i) { hash ^= bytes[i]; hash *= 1099511628211ULL; }
    return hash;
}

static bool CopyFixed(const char* source, char* destination, size_t capacity)
{
    if (!source || !destination || capacity < 2) return false;
    size_t length = strnlen_s(source, capacity);
    if (!length || length >= capacity) return false;
    memcpy(destination, source, length + 1);
    return true;
}

static bool SafeComponent(const char* text, size_t capacity)
{
    return HistoryPersistenceSafeComponent(text, capacity);
}

static unsigned long long RecipeDigest(const RecipeSet* set, const char* domain)
{
    unsigned long long hash = HashBytes(1469598103934665603ULL, domain, strlen(domain) + 1);
    hash = HashBytes(hash, &set->count, sizeof(set->count));
    for (int i = 0; i < set->count; ++i)
    {
        hash = HashBytes(hash, set->name[i], strlen(set->name[i]) + 1);
        hash = HashBytes(hash, &set->rate[i], sizeof(set->rate[i]));
    }
    return hash;
}

static unsigned long long HeatSignature(const char* definition, const char* heat,
                                        const char* fuel, unsigned long long productionDigest,
                                        unsigned long long consumptionDigest)
{
    static const unsigned char domain[] = { 'H','E','A','T',0,'V','1',0 };
    unsigned long long hash = HashBytes(1469598103934665603ULL, domain, sizeof(domain));
    hash = HashBytes(hash, definition, strlen(definition) + 1);
    hash = HashBytes(hash, heat, strlen(heat) + 1);
    hash = HashBytes(hash, fuel, strlen(fuel) + 1);
    hash = HashBytes(hash, &productionDigest, sizeof(productionDigest));
    return HashBytes(hash, &consumptionDigest, sizeof(consumptionDigest));
}

static bool EncodeIdentityDefinition(const char* definition, const char* heat, const char* fuel,
                                     unsigned long long productionDigest,
                                     unsigned long long consumptionDigest,
                                     char* out, size_t capacity)
{
    return _snprintf_s(out, capacity, _TRUNCATE, "%s\n%s\n%s\n%016llX\n%016llX",
                       definition, heat, fuel, productionDigest, consumptionDigest) >= 0;
}

static bool DecodeIdentityDefinition(const char* encoded, char* definition, size_t definitionCapacity,
                                     char* heat, size_t heatCapacity, char* fuel, size_t fuelCapacity,
                                     unsigned long long* productionDigest,
                                     unsigned long long* consumptionDigest)
{
    if (!encoded || !definition || !heat || !fuel || !productionDigest || !consumptionDigest)
        return false;
    const char* fields[5] = {};
    size_t lengths[5] = {};
    fields[0] = encoded;
    for (int i = 0; i < 4; ++i)
    {
        const char* separator = strchr(fields[i], '\n');
        if (!separator || separator == fields[i]) return false;
        lengths[i] = (size_t)(separator - fields[i]);
        fields[i + 1] = separator + 1;
    }
    lengths[4] = strlen(fields[4]);
    if (!lengths[4] || strchr(fields[4], '\n') || lengths[0] >= definitionCapacity ||
        lengths[1] >= heatCapacity || lengths[2] >= fuelCapacity ||
        lengths[3] != 16 || lengths[4] != 16) return false;
    memcpy(definition, fields[0], lengths[0]); definition[lengths[0]] = 0;
    memcpy(heat, fields[1], lengths[1]); heat[lengths[1]] = 0;
    memcpy(fuel, fields[2], lengths[2]); fuel[lengths[2]] = 0;
    char production[17], consumption[17], extra = 0;
    memcpy(production, fields[3], 16); production[16] = 0;
    memcpy(consumption, fields[4], 16); consumption[16] = 0;
    return sscanf_s(production, "%llX%c", productionDigest, &extra, 1) == 1 &&
           sscanf_s(consumption, "%llX%c", consumptionDigest, &extra, 1) == 1;
}

static bool ValidateHeatIdentity(const HistoryPersistenceIdentity* identity, void*)
{
    char definition[64], heat[64], fuel[64];
    unsigned long long production = 0, consumption = 0;
    return DecodeIdentityDefinition(identity->definition, definition, sizeof(definition),
                                    heat, sizeof(heat), fuel, sizeof(fuel),
                                    &production, &consumption) &&
           strcmp(heat, "heat") == 0 &&
           identity->signature == HeatSignature(definition, heat, fuel, production, consumption);
}

static bool ValidArchivedRow(const HistoryPersistenceRow* row);

static HistoryPersistenceLane HeatPersistenceLane(void)
{
    HistoryPersistenceLane lane = {};
    lane.baseDir = g_host ? g_host->baseDir : NULL;
    lane.directory = "heat";
    lane.kind = "heat";
    lane.idPrefix = "H";
    lane.lineagePrefix = "__heat_lineage_";
    lane.lineageMagic = "HEATLINE1\n";
    lane.ownerMagic = "HEATOWN1\n";
    lane.identityMagic = "HEATID1";
    lane.minimumUnitKind = STATS_UNIT_UNKNOWN;
    lane.maximumUnitKind = STATS_UNIT_COUNT;
    lane.validateIdentity = ValidateHeatIdentity;
    lane.validateRow = ValidArchivedRow;
    lane.loadState = g_reporter.loadState;
    return lane;
}

static bool ExactAnchor(const Series* series, int serial, int qx, int qz,
                        unsigned long long signature)
{
    return series->serial == serial && series->qx == qx && series->qz == qz &&
           series->signature == signature;
}

static bool ReadRecipes(unsigned char* typeDesc, unsigned offset, RecipeSet* out)
{
    out->count = 0;
    if (!StatsSampleRange(typeDesc + offset, sizeof(void*) * 2)) return false;
    unsigned char* begin = *(unsigned char**)(typeDesc + offset);
    unsigned char* end = *(unsigned char**)(typeDesc + offset + sizeof(void*));
    if (!begin && !end) return true;
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
    if (!begin || !end || b < a || !g_config.recipeEntrySize ||
        ((b - a) % g_config.recipeEntrySize) != 0) return false;
    unsigned long long count = (b - a) / g_config.recipeEntrySize;
    if (count > g_config.recipeCountCap || count > HEAT_HISTORY_RESOURCE_CAP ||
        (count && !StatsSampleRange(begin, (size_t)(b - a)))) return false;
    for (unsigned long long i = 0; i < count; ++i)
    {
        unsigned char* entry = begin + i * g_config.recipeEntrySize;
        unsigned char* resource = *(unsigned char**)entry;
        float rate = *(float*)(entry + sizeof(void*));
        if (!resource || !_finite(rate) || rate < 0.0f ||
            !ReadName(resource + g_config.typeDescNameOffset,
                      out->name[out->count], sizeof(out->name[out->count]))) return false;
        out->resource[out->count++] = resource;
        out->rate[out->count - 1] = rate;
    }
    return true;
}

static __declspec(noinline) bool ReadFuelStock(unsigned char* building, unsigned char* fuel,
                          double* quantity, double* capacity)
{
    *quantity = *capacity = 0.0;
    if (!StatsSampleRange(building + g_config.storageVectorOffset, sizeof(void*) * 3)) return false;
    unsigned char* begin = *(unsigned char**)(building + g_config.storageVectorOffset);
    unsigned char* end = *(unsigned char**)(building + g_config.storageVectorOffset + sizeof(void*));
    unsigned char* cap = *(unsigned char**)(building + g_config.storageVectorOffset + sizeof(void*) * 2);
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end, c = (ULONG_PTR)cap;
    if ((!begin && cap) || a > b || b > c || !g_config.storageRecordStride ||
        ((b - a) % g_config.storageRecordStride) != 0) return false;
    unsigned long long records = (b - a) / g_config.storageRecordStride;
    if (records > g_config.storageRecordCap || (records && !StatsSampleRange(begin, (size_t)(b - a)))) return false;
    int matches = 0;
    unsigned totalEntries = 0;
    for (unsigned long long r = 0; r < records; ++r)
    {
        unsigned char* record = begin + r * g_config.storageRecordStride;
        int kind = *(int*)(record + g_config.storageKindOffset);
        if (kind == (int)g_config.heatStorageKind) continue;
        float recordCapacity = *(float*)(record + g_config.storageCapacityOffset);
        if (!_finite(recordCapacity) || recordCapacity < 0.0f) return false;
        unsigned char* entries = *(unsigned char**)record;
        unsigned char* entriesEnd = *(unsigned char**)(record + sizeof(void*));
        unsigned char* entriesCap = *(unsigned char**)(record + sizeof(void*) * 2);
        if (!entries && !entriesEnd && !entriesCap) continue;
        ULONG_PTR e0 = (ULONG_PTR)entries, e1 = (ULONG_PTR)entriesEnd, e2 = (ULONG_PTR)entriesCap;
        if (!entries || !entriesEnd || !entriesCap || e0 > e1 || e1 > e2 ||
            !g_config.storageEntryStride || ((e1 - e0) % g_config.storageEntryStride) != 0) return false;
        unsigned long long entryCount = (e1 - e0) / g_config.storageEntryStride;
        if (entryCount > g_config.storageEntryCap || totalEntries + entryCount > g_config.storageTotalEntryCap ||
            (entryCount && !StatsSampleRange(entries, (size_t)(e1 - e0)))) return false;
        totalEntries += (unsigned)entryCount;
        for (unsigned long long e = 0; e < entryCount; ++e)
        {
            unsigned char* entry = entries + e * g_config.storageEntryStride;
            if (*(unsigned char**)entry != fuel) continue;
            float stock = *(float*)(entry + sizeof(void*));
            if (!_finite(stock) || stock < 0.0f) return false;
            *quantity = stock;
            *capacity = recordCapacity;
            ++matches;
        }
    }
    if (matches > 1) return false;
    if (g_config.storageVectorOffset == PF_B_STORAGES)
    {
        const auto supply = ConnectedStock::Read(building, fuel, false, *quantity);
        *quantity += supply.quantity;
        *capacity += supply.capacity;
        if (supply.found) return true;
    }
    return matches == 1;
}

static bool BuildRenderDay(const Bucket* source, HeatRenderDay* target)
{
    memset(target, 0, sizeof(*target));
    target->year = source->year;
    target->day = source->day;
    target->partial = source->partial;
    double exposure = source->stateWeight;
    target->workdays = exposure;
    bool flowExposureValid = source->generatedValid && source->fuelConsumedValid &&
        !source->flowInvalid && !source->partial && Finite(exposure) &&
        exposure >= HEAT_HISTORY_MIN_WORKDAY_EXPOSURE;
    if (flowExposureValid)
    {
        target->generatedGJ = source->generatedRaw * g_config.heatGJDisplayFactor / exposure;
        target->fuelConsumed = source->fuelConsumed / exposure;
        flowExposureValid = Finite(target->generatedGJ) && target->generatedGJ >= 0.0 &&
                            Finite(target->fuelConsumed) && target->fuelConsumed >= 0.0;
    }
    target->generatedValid = flowExposureValid ? 1 : 0;
    target->fuelConsumedValid = flowExposureValid ? 1 : 0;
    if (!source->partial && source->stateValid && source->stateWeight > 0.0)
    {
        target->workers = source->workersWeighted / source->stateWeight;
        target->workersMax = source->workersMaxWeighted / source->stateWeight;
        target->factor = source->factorWeighted / source->stateWeight;
        target->staffingValid = target->factorValid =
            Finite(target->workers) && Finite(target->workersMax) && Finite(target->factor) ? 1 : 0;
    }
    if (!source->partial && source->stockWeight > 0.0)
    {
        target->fuelStock = source->stockWeighted / source->stockWeight;
        target->fuelCapacity = source->capacityWeighted / source->stockWeight;
        target->fuelStockValid = !source->stockInvalid && Finite(target->fuelStock) &&
            Finite(target->fuelCapacity) ? 1 : 0;
    }
    return target->generatedValid && target->fuelConsumedValid && target->fuelStockValid &&
           target->staffingValid && target->factorValid;
}

static bool PushPersistenceRow(const HistoryPersistenceRow* row)
{
    LONG write = g_persistenceWrite;
    LONG read = InterlockedCompareExchange(&g_persistenceRead, 0, 0);
    if ((unsigned)(write - read) >= HEAT_PERSISTENCE_RING_CAPACITY)
    {
        InterlockedIncrement64(&g_droppedRows);
        InterlockedExchange(&g_archiveHealthy, 0);
        return false;
    }
    PersistenceRowSlot* slot = &g_persistenceRing[write & (HEAT_PERSISTENCE_RING_CAPACITY - 1)];
    if (InterlockedCompareExchange(&slot->ready, 0, 0))
    {
        InterlockedIncrement64(&g_droppedRows);
        InterlockedExchange(&g_archiveHealthy, 0);
        return false;
    }
    slot->row = *row;
    MemoryBarrier();
    InterlockedExchange(&slot->ready, 1);
    InterlockedExchange(&g_persistenceWrite, write + 1);
    return true;
}

static bool FillPersistedIdentity(const Series* series, HistoryPersistenceIdentity* out)
{
    memset(out, 0, sizeof(*out));
    out->logicalId = series->logicalId;
    out->generation = series->generation;
    out->serializationIndex = series->serial;
    out->quantizedX = series->qx;
    out->quantizedZ = series->qz;
    out->signature = series->signature;
    return EncodeIdentityDefinition(series->definition, "heat", series->fuel,
                                    series->productionDigest, series->consumptionDigest,
                                    out->definition, sizeof(out->definition));
}

static void PushIdentityEvent(Series* series)
{
    HistoryPersistenceIdentity identity;
    if (!FillPersistedIdentity(series, &identity))
    {
        InterlockedIncrement64(&g_droppedRows);
        InterlockedExchange(&g_archiveHealthy, 0);
        return;
    }
    LONG write = g_identityEventWrite;
    LONG read = InterlockedCompareExchange(&g_identityEventRead, 0, 0);
    if ((unsigned)(write - read) >= HEAT_IDENTITY_EVENT_CAPACITY)
    {
        InterlockedIncrement64(&g_droppedRows);
        InterlockedExchange(&g_archiveHealthy, 0);
        return;
    }
    IdentityEventSlot* slot = &g_identityEvents[write & (HEAT_IDENTITY_EVENT_CAPACITY - 1)];
    if (InterlockedCompareExchange(&slot->ready, 0, 0))
    {
        InterlockedIncrement64(&g_droppedRows);
        InterlockedExchange(&g_archiveHealthy, 0);
        return;
    }
    IdentityEvent event = {};
    event.loadState = g_context.loadState;
    event.identity = identity;
    event.replacedLogicalId = series->replacedLogicalId;
    CopyFixed(g_activeFolder, event.folder, sizeof(event.folder));
    slot->event = event;
    MemoryBarrier();
    InterlockedExchange(&slot->ready, 1);
    InterlockedExchange(&g_identityEventWrite, write + 1);
    series->identityQueued = 1;
}

static void SetMetric(HistoryPersistenceMetric* metric, const char* name, int unit,
                      double quantity, double capacity, double weight)
{
    memset(metric, 0, sizeof(*metric));
    metric->key = HashBytes(1469598103934665603ULL, name, strlen(name));
    metric->unitKind = unit;
    metric->quantity = quantity;
    metric->capacity = capacity;
    metric->presentWeight = weight;
    CopyFixed(name, metric->name, sizeof(metric->name));
}

static void PushDay(Series* series, const StoredDay* day);

static void CloseBucket(Series* series, int forcePartial)
{
    if (!series->bucketOpen) return;
    Bucket* source = &series->bucket;
    if (forcePartial) source->partial = 1;
    HeatRenderDay day;
    // A shift can still have people present after its target was lowered.
    bool complete = BuildRenderDay(source, &day) && !day.partial && source->intervals &&
                    day.fuelStock <= day.fuelCapacity &&
                    SafeComponent(source->epoch, sizeof(source->epoch));
    StoredDay stored = {};
    stored.render = day;
    CopyFixed(source->epoch, stored.epoch, sizeof(stored.epoch));
    PushDay(series, &stored);
    // Into the long view too. The tail keeps the newest; this keeps all of them,
    // binned. Both are fed from the SAME closed day, so they cannot report
    // different numbers for it - including the idle case: a staffed-but-idle
    // day arrives here with generatedValid = 1 and a value of 0.0, and the ring
    // averages that zero in exactly as the tail draws it. A day whose flow
    // stayed unknown arrives with the flag down and counts only as covered.
    HeatSpanRingAdd(&series->span, &day);
    if (complete)
    {
        HistoryPersistenceRow row = {};
        row.loadState = g_context.loadState;
        row.logicalId = series->logicalId;
        row.generation = series->generation;
        row.year = day.year;
        row.day = day.day;
        row.samples = (int)source->intervals;
        row.complete = 1;
        row.resourceCount = HEAT_METRIC_COUNT;
        row.weight = row.completeScanWeight = source->stateWeight;
        row.serializationIndex = series->serial;
        row.quantizedX = series->qx;
        row.quantizedZ = series->qz;
        row.signature = series->signature;
        CopyFixed(g_activeFolder, row.folder, sizeof(row.folder));
        CopyFixed(source->epoch, row.epoch, sizeof(row.epoch));
        CopyFixed(series->definition, row.definition, sizeof(row.definition));
        SetMetric(&row.resources[0], "generated_gj_per_workday", STATS_UNIT_HEAT,
                  day.generatedGJ, 0.0, row.weight);
        SetMetric(&row.resources[1], "fuel_per_workday", STATS_UNIT_MASS,
                  day.fuelConsumed, 0.0, row.weight);
        SetMetric(&row.resources[2], "fuel_stock", STATS_UNIT_MASS,
                  day.fuelStock, day.fuelCapacity, row.weight);
        SetMetric(&row.resources[3], "staffing", STATS_UNIT_COUNT,
                  day.workers, day.workersMax, row.weight);
        SetMetric(&row.resources[4], "factor", STATS_UNIT_UNKNOWN,
                  day.factor, 1.0, row.weight);
        PushPersistenceRow(&row);
        // Only counted once the day is actually kept. This is the recovered
        // data, as opposed to missingNoRecord which counts every idle tick
        // including ones on days discarded for some unrelated reason.
        g_health.idleZeroIntervals += source->idleIntervals;
    }
    memset(&series->bucket, 0, sizeof(series->bucket));
    series->bucketOpen = 0;
    series->published = NULL;
}

static int CompareDayKey(int year, int day, const char* epoch, const StoredDay* existing)
{
    if (year != existing->render.year) return year < existing->render.year ? -1 : 1;
    if (day != existing->render.day) return day < existing->render.day ? -1 : 1;
    return strcmp(epoch, existing->epoch);
}

static void PushDay(Series* series, const StoredDay* day)
{
    int slot = -1;
    for (int i = 0; i < series->dayCount; ++i)
        if (series->days[i].render.year == day->render.year &&
            series->days[i].render.day == day->render.day &&
            strcmp(series->days[i].epoch, day->epoch) == 0) { slot = i; break; }
    if (slot < 0)
    {
        int insert = 0;
        while (insert < series->dayCount &&
               CompareDayKey(day->render.year, day->render.day, day->epoch,
                             &series->days[insert]) >= 0) ++insert;
        if (series->dayCount == HEAT_HISTORY_RENDER_DAYS)
        {
            if (!insert) return;
            memmove(series->days, series->days + 1,
                    sizeof(series->days[0]) * (HEAT_HISTORY_RENDER_DAYS - 1));
            --series->dayCount;
            --insert;
        }
        memmove(series->days + insert + 1, series->days + insert,
                sizeof(series->days[0]) * (series->dayCount - insert));
        slot = insert;
        ++series->dayCount;
    }
    series->days[slot] = *day;
}

static void RetireSeries(int slot)
{
    Series* series = &g_series[slot];
    CloseBucket(series, 1);
    if (slot < g_firstGone) g_firstGone = slot;
    g_byAddress.erase(series->building, slot);
    series->building = NULL;
    series->seen = 0;
    series->gone = 1;
}

static Series* FindOrClaim(void* building, int serial, int qx, int qz,
                           unsigned long long signature)
{
    Series* series = NULL;
    for (int i = g_byPosition.findPosition(qx, qz);
         i >= 0 && !series; i = g_byPosition.next(i))
        if (g_series[i].used && g_series[i].loadState == g_context.loadState &&
            ExactAnchor(&g_series[i], serial, qx, qz, signature)) series = &g_series[i];
    // An address belongs to just one live identity, even when it changes
    // straight to another heat plant or to an anchor restored from disk.
    int former = g_byAddress.find(building);
    if (former >= 0 && &g_series[former] != series) RetireSeries(former);
    if (series && !series->gone && (!series->building || series->building == building))
    {
        if (!series->building) g_byAddress.put(building, (int)(series - g_series));
        series->building = building;
        return series;
    }
    int logicalId = g_nextLogicalId, generation = 1, replacedLogicalId = 0;
    if (series)
    {
        // The plant that had this anchor left, or another stands in its place now. A
        // plant keeps its address while it stands. Its days are not this one's.
        logicalId = series->logicalId;
        generation = series->generation + 1;
        CloseBucket(series, 1);
    }
    else
    {
        // Slots stay used until reset. Retirement can move the first
        // reclaimable slot back; filling one moves it forward on demand.
        while (g_firstUnused < HEAT_HISTORY_MAX_BUILDINGS && g_series[g_firstUnused].used) ++g_firstUnused;
        if (g_firstUnused < HEAT_HISTORY_MAX_BUILDINGS) series = &g_series[g_firstUnused];
        for (int i = g_firstGone; i < HEAT_HISTORY_MAX_BUILDINGS && !series; ++i)
        {
            if (g_series[i].gone) series = &g_series[i];
            if (!series) ++g_firstGone;
        }
        if (!series || g_nextLogicalId > HISTORY_PERSISTENCE_MAX_LOGICAL_ID)
        {
            ++g_health.overflows;
            return NULL;
        }
        if (series->used) replacedLogicalId = series->logicalId;
        ++g_nextLogicalId;
    }
    int slot = (int)(series - g_series);
    if (series->used)
    {
        g_byAddress.erase(series->building, slot);
        g_byPosition.erasePosition(series->qx, series->qz, slot);
    }
    g_byAddress.put(building, slot);
    g_byPosition.putPosition(qx, qz, slot);
    memset(series, 0, sizeof(*series));
    series->used = 1;
    series->building = building;
    series->loadState = g_context.loadState;
    series->logicalId = logicalId;
    series->generation = generation;
    series->replacedLogicalId = replacedLogicalId;
    series->serial = serial;
    series->qx = qx;
    series->qz = qz;
    series->signature = signature;
    return series;
}

static bool IsPreviousCalendarDay(const StoredDay* previous, int ordinal)
{
    if (!previous) return false;
    long long previousOrdinal =
        (long long)previous->render.year * 365 + previous->render.day;
    return previousOrdinal + 1 == ordinal;
}

static Bucket* OpenBucket(Series* series)
{
    int ordinal = g_context.year * 365 + g_context.day;
    if (series->bucketOpen && series->bucket.ordinal == ordinal &&
        strcmp(series->bucket.epoch, g_activeEpoch) == 0) return &series->bucket;
    if (series->bucketOpen) CloseBucket(series, 1);
    Bucket* day = &series->bucket;
    memset(day, 0, sizeof(*day));
    series->bucketOpen = 1;
    day->ordinal = ordinal;
    day->year = g_context.year;
    day->day = g_context.day;
    CopyFixed(g_activeEpoch, day->epoch, sizeof(day->epoch));
    day->partial = 1;
    const StoredDay* previous = NULL;
    for (int i = 0; i < series->dayCount; ++i)
        if (strcmp(series->days[i].epoch, g_activeEpoch) == 0 &&
            (!previous || series->days[i].render.year > previous->render.year ||
             (series->days[i].render.year == previous->render.year &&
              series->days[i].render.day > previous->render.day)))
            previous = &series->days[i];
    if (IsPreviousCalendarDay(previous, ordinal)) day->partial = 0;
    if (g_incompleteOrdinal == ordinal)
    { day->flowInvalid = 1; day->partial = 1; }
    for (int i = g_incompleteIndex.find(series->building); i >= 0; i = g_incompleteIndex.next(i))
        if (g_incompleteBuilding[i].ordinal == ordinal)
        { day->flowInvalid = 1; day->partial = 1; break; }
    return day;
}

static bool PrepareDate(int year, int day)
{
    if (year < 0 || day < 0 || day >= 365)
    {
        for (int i = 0; i < HEAT_HISTORY_MAX_BUILDINGS; ++i)
            if (g_series[i].used) CloseBucket(&g_series[i], 1);
        g_dateValid = 0;
        g_pendingGap = 1;
        return false;
    }
    if (!g_dateValid)
    {
        g_dateValid = 1;
        g_dateYear = year;
        g_dateDay = day;
        if (g_pendingGap)
        {
            g_incompleteOrdinal = year * 365 + day;
            g_pendingGap = 0;
        }
        return true;
    }
    long long current = (long long)g_dateYear * 365 + g_dateDay;
    long long next = (long long)year * 365 + day;
    if (next == current) return true;
    int forcePartial = next != current + 1;
    for (int i = 0; i < HEAT_HISTORY_MAX_BUILDINGS; ++i)
        if (g_series[i].used) CloseBucket(&g_series[i], forcePartial);
    g_dateYear = year;
    g_dateDay = day;
    return true;
}

static void MarkBuildingIncomplete(void* building)
{
    if (!building || g_context.year < 0 || g_context.day < 0) return;
    int ordinal = g_context.year * 365 + g_context.day;
    int known = g_byAddress.find(building);
    if (known >= 0)
    {
        g_series[known].heldDescriptor = NULL;
        g_series[known].missed = 0; // it cannot be read, but it is still there
        Bucket* day = OpenBucket(&g_series[known]);
        day->flowInvalid = 1;
        day->partial = 1;
        return;
    }
    // Like the old first-free rule, spend one slot per missed observation,
    // even for a duplicate. Revisit older markers on calendar rollback.
    if (g_lastIncompleteOrdinal != ordinal)
    {
        g_lastIncompleteOrdinal = ordinal;
        g_nextIncomplete = 0;
    }
    while (g_nextIncomplete < HEAT_HISTORY_MAX_BUILDINGS &&
           g_incompleteBuilding[g_nextIncomplete].building &&
           g_incompleteBuilding[g_nextIncomplete].ordinal == ordinal) ++g_nextIncomplete;
    if (g_nextIncomplete >= HEAT_HISTORY_MAX_BUILDINGS) { ++g_health.overflows; return; }
    int slot = g_nextIncomplete++;
    g_incompleteIndex.erase(g_incompleteBuilding[slot].building, slot);
    g_incompleteBuilding[slot] = { building, ordinal };
    g_incompleteIndex.put(building, slot);
}

static void Publish()
{
    auto burn = [](const HeatRenderDay& day) {
        return day.fuelConsumedValid ? day.fuelConsumed : -1.0;
    };
    g_publishedIndex.clear();
    g_publishedCount = 0;
    for (int i = 0; i < HEAT_HISTORY_MAX_BUILDINGS; ++i)
    {
        Series* series = &g_series[i];
        if (!series->used || !series->seen) { series->published = NULL; continue; }
        if (g_publishedIndex.find(series->building) < 0)
            g_publishedIndex.put(series->building, g_publishedCount);
        HeatRenderBuilding* out = &g_published[g_publishedCount++];
        // Same slot, same open day at the end: only that day has changed.
        // CloseBucket and a disappearance both invalidate this shortcut.
        if (series->published == out)
        {
            BuildRenderDay(&series->bucket, &out->days[out->dayCount - 1]);
            ConnectedStock::RecordBurn(*out, burn);
            continue;
        }
        // Every header field is assigned below. Only the occupied daily tail
        // and span prefix are visible; do not clear 20 KiB per plant first.
        out->building = series->building;
        out->loadState = series->loadState;
        out->logicalId = series->logicalId;
        out->generation = series->generation;
        sprintf_s(out->displayId, sizeof(out->displayId), "H%04d", series->logicalId);
        strcpy_s(out->definition, sizeof(out->definition), series->definition);
        strcpy_s(out->fuel, sizeof(out->fuel), series->fuel);
        StoredDay visible[HEAT_HISTORY_RENDER_DAYS + 1];
        int visibleCount = series->dayCount;
        memcpy(visible, series->days, sizeof(visible[0]) * (size_t)visibleCount);
        if (series->bucketOpen)
        {
            StoredDay open = {};
            BuildRenderDay(&series->bucket, &open.render);
            CopyFixed(series->bucket.epoch, open.epoch, sizeof(open.epoch));
            int insert = 0;
            while (insert < visibleCount &&
                   CompareDayKey(open.render.year, open.render.day, open.epoch,
                                 &visible[insert]) > 0) ++insert;
            if (insert < visibleCount &&
                CompareDayKey(open.render.year, open.render.day, open.epoch,
                              &visible[insert]) == 0)
                visible[insert] = open;
            else
            {
                memmove(visible + insert + 1, visible + insert,
                        sizeof(visible[0]) * (size_t)(visibleCount - insert));
                visible[insert] = open;
                ++visibleCount;
            }
            series->published = insert == visibleCount - 1 ? out : NULL;
        }
        int first = visibleCount > HEAT_HISTORY_RENDER_DAYS
            ? visibleCount - HEAT_HISTORY_RENDER_DAYS : 0;
        out->dayCount = visibleCount - first;
        for (int d = first; d < visibleCount; ++d)
            out->days[d - first] = visible[d].render;
        memcpy(&out->span, &series->span, offsetof(HeatSpanRing, buckets) +
               sizeof(HeatSpanBucket) * (size_t)series->span.count);
        ConnectedStock::RecordBurn(*out, burn);
    }
    g_health.published = g_publishedCount;
    InterlockedIncrement(&g_healthSequence);
    g_healthSnapshot = g_health;
    InterlockedIncrement(&g_healthSequence);
}

static void Trip(const char* name)
{
    if (!g_canary) { g_canary = 1; strcpy_s(g_canaryName, sizeof(g_canaryName), name); }
}

static void PublishContextRequest(const char* folder, long long loadState, int year, int day)
{
    InterlockedIncrement(&g_contextRequest.sequence);
    g_contextRequest.request = ++g_nextContextRequest;
    g_contextRequest.loadState = loadState;
    g_contextRequest.year = year;
    g_contextRequest.day = day;
    CopyFixed(folder, g_contextRequest.folder, sizeof(g_contextRequest.folder));
    MemoryBarrier();
    InterlockedIncrement(&g_contextRequest.sequence);
}

static void AdoptIdentitySeed(void)
{
    if (g_adoptedIdentityRequest == g_nextContextRequest) return;
    IdentitySeed seed;
    for (int attempt = 0; attempt < 4; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&g_identitySeed.sequence, 0, 0);
        if (before & 1) continue;
        memcpy(&seed, &g_identitySeed, sizeof(seed));
        MemoryBarrier();
        LONG after = InterlockedCompareExchange(&g_identitySeed.sequence, 0, 0);
        if (before != after || (after & 1)) continue;
        if (!seed.request || seed.request != g_nextContextRequest ||
            seed.request == g_adoptedIdentityRequest) return;
        g_adoptedIdentityRequest = seed.request;
        for (int i = 0; i < seed.count; ++i)
        {
            const HistoryPersistenceIdentity* source = &seed.identities[i];
            char definition[64], heat[64], fuel[64];
            unsigned long long production = 0, consumption = 0;
            if (!DecodeIdentityDefinition(source->definition, definition, sizeof(definition),
                                          heat, sizeof(heat), fuel, sizeof(fuel),
                                          &production, &consumption) || strcmp(heat, "heat") != 0)
                continue;
            Series* destination = NULL;
            for (int j = 0; j < HEAT_HISTORY_MAX_BUILDINGS; ++j)
                if (!g_series[j].used) { destination = &g_series[j]; break; }
            if (!destination) break;
            memset(destination, 0, sizeof(*destination));
            destination->used = 1;
            destination->loadState = g_context.loadState;
            destination->logicalId = source->logicalId;
            destination->generation = source->generation;
            destination->serial = source->serializationIndex;
            destination->qx = source->quantizedX;
            destination->qz = source->quantizedZ;
            destination->signature = source->signature;
            g_byPosition.putPosition(destination->qx, destination->qz, (int)(destination - g_series));
            destination->productionDigest = production;
            destination->consumptionDigest = consumption;
            destination->identityQueued = 1;
            CopyFixed(definition, destination->definition, sizeof(destination->definition));
            CopyFixed(fuel, destination->fuel, sizeof(destination->fuel));
        }
        if (seed.nextLogicalId > g_nextLogicalId) g_nextLogicalId = seed.nextLogicalId;
        g_identityReady = 1;
        return;
    }
}

static void AdoptArchiveSeed(void)
{
    LONG before = InterlockedCompareExchange(&g_archiveSeed.sequence, 0, 0);
    if ((before & 1) || !g_archiveSeed.request || g_archiveSeed.request != g_nextContextRequest ||
        g_archiveSeed.request == g_adoptedArchiveRequest) return;
    for (int i = 0; i < g_archiveSeed.count; ++i)
    {
        ArchivedRow row = g_archiveSeed.rows[i];
        Series* series = NULL;
        for (int j = 0; j < HEAT_HISTORY_MAX_BUILDINGS; ++j)
            if (g_series[j].used && g_series[j].logicalId == row.logicalId &&
                g_series[j].generation == row.generation) { series = &g_series[j]; break; }
        if (!series) continue;
        StoredDay day = {};
        day.render.year = row.year;
        day.render.day = row.day;
        day.render.workdays = row.workdays;
        day.render.generatedGJ = row.generatedGJ;
        day.render.fuelConsumed = row.fuelConsumed;
        day.render.fuelStock = row.fuelStock;
        day.render.fuelCapacity = row.fuelCapacity;
        day.render.workers = row.workers;
        day.render.workersMax = row.workersMax;
        day.render.factor = row.factor;
        day.render.generatedValid = day.render.fuelConsumedValid = day.render.fuelStockValid =
            day.render.staffingValid = day.render.factorValid = 1;
        CopyFixed(row.epoch, day.epoch, sizeof(day.epoch));
        PushDay(series, &day);
    }
    // Hand each identity its full-span ring, built row by row on the reporter
    // thread from the SAME projected rows the tail above was trimmed from. A
    // whole-struct copy, so a torn read that fails the sequence check below is
    // simply overwritten on the retry - and no live day can have crept in
    // between, because dispatch stays closed until g_archiveReady is set.
    for (int i = 0; i < HEAT_HISTORY_MAX_BUILDINGS; ++i)
    {
        const ArchiveSpanSeed* span = &g_archiveSeed.spans[i];
        if (span->ring.count <= 0) continue;
        for (int j = 0; j < HEAT_HISTORY_MAX_BUILDINGS; ++j)
            if (g_series[j].used && g_series[j].logicalId == span->logicalId &&
                g_series[j].generation == span->generation)
            { g_series[j].span = span->ring; break; }
    }
    MemoryBarrier();
    LONG after = InterlockedCompareExchange(&g_archiveSeed.sequence, 0, 0);
    if (before == after && !(after & 1))
    {
        g_adoptedArchiveRequest = g_archiveSeed.request;
        g_archiveReady = 1;
    }
}

static bool CopyContextRequest(ContextRequest* out)
{
    for (int attempt = 0; attempt < 4; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&g_contextRequest.sequence, 0, 0);
        if (before & 1) continue;
        memcpy(out, &g_contextRequest, sizeof(*out));
        MemoryBarrier();
        LONG after = InterlockedCompareExchange(&g_contextRequest.sequence, 0, 0);
        if (before == after && !(after & 1)) return true;
    }
    return false;
}

static void PublishIdentitySeed(void)
{
    InterlockedIncrement(&g_identitySeed.sequence);
    g_identitySeed.request = g_reporter.request;
    g_identitySeed.count = g_reporter.identityCount;
    g_identitySeed.nextLogicalId = g_reporter.nextLogicalId;
    memcpy(g_identitySeed.identities, g_reporter.identities,
           sizeof(g_reporter.identities[0]) * (size_t)g_reporter.identityCount);
    MemoryBarrier();
    InterlockedIncrement(&g_identitySeed.sequence);
}

static bool BeginArchiveSeed(void)
{
    HistoryPersistenceLane lane = HeatPersistenceLane();
    if (!HistoryPersistenceBeginArchive(&lane, g_reporter.folder, &g_reporter.archive))
        return false;
    if (g_reporter.archive.orderInferred && g_host && g_host->log)
        g_host->log("stats heat: the file times of %s are not the originals; sessions from before "
                    "epochs carried a date are ordered by the days they cover", g_reporter.folder);
    InterlockedIncrement(&g_archiveSeed.sequence);
    g_archiveSeed.request = g_reporter.request;
    g_archiveSeed.count = 0;
    memset(g_archiveSeed.spans, 0, sizeof(g_archiveSeed.spans));
    g_reporter.archiveLoading = 1;
    return true;
}

static void FinishArchiveSeed(void)
{
    if (!g_reporter.archiveLoading) return;
    g_reporter.archiveLoading = 0;
    MemoryBarrier();
    InterlockedIncrement(&g_archiveSeed.sequence);
}

static int CompareArchivedRows(const ArchivedRow* left, const ArchivedRow* right)
{
    if (left->year != right->year) return left->year < right->year ? -1 : 1;
    if (left->day != right->day) return left->day < right->day ? -1 : 1;
    return strcmp(left->epoch, right->epoch);
}

static bool BuildArchivedRow(const HistoryPersistenceRow* source, ArchivedRow* row)
{
    static const char* names[HEAT_METRIC_COUNT] = {
        "generated_gj_per_workday", "fuel_per_workday", "fuel_stock", "staffing", "factor"
    };
    static const int units[HEAT_METRIC_COUNT] = {
        STATS_UNIT_HEAT, STATS_UNIT_MASS, STATS_UNIT_MASS, STATS_UNIT_COUNT, STATS_UNIT_UNKNOWN
    };
    if (!source || !row || source->resourceCount != HEAT_METRIC_COUNT ||
        source->partial || !source->complete) return false;
    for (int i = 0; i < HEAT_METRIC_COUNT; ++i)
        if (strcmp(source->resources[i].name, names[i]) != 0 ||
            source->resources[i].unitKind != units[i] ||
            !Finite(source->resources[i].quantity) || source->resources[i].quantity < 0.0 ||
            !Finite(source->resources[i].capacity) || source->resources[i].capacity < 0.0)
            return false;
    if (source->resources[0].capacity != 0.0 || source->resources[1].capacity != 0.0 ||
        source->resources[2].quantity > source->resources[2].capacity ||
        source->resources[4].capacity != 1.0 || source->resources[4].quantity > 1.0)
        return false;
    memset(row, 0, sizeof(*row));
    row->logicalId = source->logicalId;
    row->generation = source->generation;
    row->year = source->year;
    row->day = source->day;
    row->workdays = source->weight;
    row->generatedGJ = source->resources[0].quantity;
    row->fuelConsumed = source->resources[1].quantity;
    row->fuelStock = source->resources[2].quantity;
    row->fuelCapacity = source->resources[2].capacity;
    row->workers = source->resources[3].quantity;
    row->workersMax = source->resources[3].capacity;
    row->factor = source->resources[4].quantity;
    return CopyFixed(source->epoch, row->epoch, sizeof(row->epoch));
}

static bool ValidArchivedRow(const HistoryPersistenceRow* row)
{
    ArchivedRow unused;
    return BuildArchivedRow(row, &unused);
}

static bool AddArchiveRow(const HistoryPersistenceRow* source, int sourceRank)
{
    ArchivedRow candidate;
    if (!BuildArchivedRow(source, &candidate)) return false;
    if (!HistoryPersistenceProjectRow(&g_reporter.projection, sourceRank,
                                      candidate.year, candidate.day)) return true;
    // The survey only settles which session owns which day.
    if (!g_reporter.archive.replaying) return true;
    const HistoryPersistenceIdentity* identity = NULL;
    int identityIndex = -1;
    for (int i = 0; i < g_reporter.identityCount; ++i)
        if (g_reporter.identities[i].logicalId == source->logicalId &&
            g_reporter.identities[i].generation == source->generation)
        { identity = &g_reporter.identities[i]; identityIndex = i; break; }
    if (!identity) return true;
    char definition[64], heat[64], fuel[64];
    unsigned long long production = 0, consumption = 0;
    if (!DecodeIdentityDefinition(identity->definition, definition, sizeof(definition),
                                  heat, sizeof(heat), fuel, sizeof(fuel),
                                  &production, &consumption) ||
        strcmp(source->definition, definition) != 0) return false;
    // EVERY projected archive row reaches the ring HERE, before the
    // retention below drops or replaces the rows past the daily tail - which
    // are precisely the rows the long view is made of. Filling the ring from
    // the retained rows instead would produce a "full span" that is no longer
    // than the tail and looks correct; the mine lane learned that ordering lesson
    // the hard way, and this call sits before the trim for the same reason its
    // running total does. All five valid flags are set because an archived row
    // is by construction a COMPLETE day - a persisted zero here is the
    // owner-validated idle measurement, not a gap.
    if (identityIndex >= 0 && identityIndex < HEAT_HISTORY_MAX_BUILDINGS)
    {
        ArchiveSpanSeed* span = &g_archiveSeed.spans[identityIndex];
        span->logicalId = candidate.logicalId;
        span->generation = candidate.generation;
        HeatRenderDay archivedDay = {};
        archivedDay.year = candidate.year;
        archivedDay.day = candidate.day;
        archivedDay.generatedGJ = candidate.generatedGJ;
        archivedDay.fuelConsumed = candidate.fuelConsumed;
        archivedDay.fuelStock = candidate.fuelStock;
        archivedDay.fuelCapacity = candidate.fuelCapacity;
        archivedDay.workers = candidate.workers;
        archivedDay.workersMax = candidate.workersMax;
        archivedDay.factor = candidate.factor;
        archivedDay.generatedValid = archivedDay.fuelConsumedValid =
            archivedDay.fuelStockValid = archivedDay.staffingValid =
            archivedDay.factorValid = 1;
        HeatSpanRingAdd(&span->ring, &archivedDay);
    }
    for (int i = 0; i < g_archiveSeed.count; ++i)
        if (g_archiveSeed.rows[i].logicalId == candidate.logicalId &&
            g_archiveSeed.rows[i].generation == candidate.generation &&
            g_archiveSeed.rows[i].year == candidate.year &&
            g_archiveSeed.rows[i].day == candidate.day &&
            strcmp(g_archiveSeed.rows[i].epoch, candidate.epoch) == 0)
        {
            g_archiveSeed.rows[i] = candidate;
            return true;
        }
    int retained = 0, oldest = -1;
    for (int i = 0; i < g_archiveSeed.count; ++i)
        if (g_archiveSeed.rows[i].logicalId == candidate.logicalId &&
            g_archiveSeed.rows[i].generation == candidate.generation)
        {
            ++retained;
            if (oldest < 0 || CompareArchivedRows(&g_archiveSeed.rows[i],
                                                   &g_archiveSeed.rows[oldest]) < 0) oldest = i;
        }
    if (retained < HEAT_HISTORY_RENDER_DAYS)
    {
        if (g_archiveSeed.count >= HEAT_ARCHIVE_ROW_CAPACITY) return false;
        g_archiveSeed.rows[g_archiveSeed.count++] = candidate;
    }
    else if (oldest >= 0 && CompareArchivedRows(&candidate, &g_archiveSeed.rows[oldest]) > 0)
        g_archiveSeed.rows[oldest] = candidate;
    return true;
}

static void PumpArchiveSeed(void)
{
    if (!g_reporter.archiveLoading) return;
    HistoryPersistenceLane lane = HeatPersistenceLane();
    for (int lines = 0; lines < HISTORY_PERSISTENCE_ARCHIVE_LINES_PER_PUMP; ++lines)
    {
        int result = HistoryPersistenceReadArchiveLine(&g_reporter.archive);
        bool survey = !g_reporter.archive.replaying;
        if (!result)
        {
            if (g_reporter.archive.replaying) { PublishIdentitySeed(); FinishArchiveSeed(); return; }
            HistoryPersistenceBeginReplay(&g_reporter.archive, &g_reporter.projection);
            continue;
        }
        // A row that is torn or makes no sense costs that row, and a file that cannot be
        // read costs that file. Whose rows they are is settled by the identity table,
        // which was checked before any of them was opened.
        HistoryPersistenceRow row;
        bool parsed = result > 0 &&
            HistoryPersistenceParseSchema1Row(&lane, g_reporter.archive.line,
                                              g_reporter.archive.lineLength, &row);
        if (result < 0) HistoryPersistenceCloseArchive(&g_reporter.archive);
        if (parsed && survey &&
            HistoryPersistenceNoteArchivedRow(g_reporter.identities, g_reporter.identityCount,
                                              &g_reporter.nextLogicalId, &row))
            g_reporter.sidecarDirty = 1;
        if ((!parsed || !AddArchiveRow(&row, g_reporter.archive.currentFileRank)) && survey)
        {
            InterlockedExchange(&g_archiveHealthy, 0);
            InterlockedIncrement64(&g_ioErrors);
        }
    }
}

// Retried on every pump until it succeeds: rows go on being appended meanwhile, and the
// table must catch up with them.
static void FlushSidecar(void)
{
    if (!g_reporter.sidecarDirty) return;
    HistoryPersistenceLane lane = HeatPersistenceLane();
    if (HistoryPersistenceSaveSidecar(&lane, g_reporter.folder, g_reporter.identities,
                                      g_reporter.identityCount, g_reporter.nextLogicalId))
        g_reporter.sidecarDirty = 0;
    else
    {
        InterlockedExchange(&g_archiveHealthy, 0);
        InterlockedIncrement64(&g_ioErrors);
    }
}

static void PumpIdentityEvents(void)
{
    HistoryPersistenceLane lane = HeatPersistenceLane();
    for (int count = 0; count < 512; ++count)
    {
        LONG read = g_identityEventRead;
        if (read == InterlockedCompareExchange(&g_identityEventWrite, 0, 0)) break;
        IdentityEventSlot* slot = &g_identityEvents[read & (HEAT_IDENTITY_EVENT_CAPACITY - 1)];
        if (!InterlockedCompareExchange(&slot->ready, 0, 0)) break;
        IdentityEvent event = slot->event;
        char canonical[HEAT_HISTORY_FOLDER_CAPACITY] = {};
        if (event.loadState == g_reporter.loadState &&
            HistoryPersistenceResolveFolder(&lane, event.folder, canonical, sizeof(canonical)) &&
            strcmp(canonical, g_reporter.folder) == 0)
        {
            if (HistoryPersistenceMergeIdentity(g_reporter.identities, &g_reporter.identityCount,
                                                HEAT_HISTORY_MAX_BUILDINGS,
                                                &g_reporter.nextLogicalId, &event.identity,
                                                event.replacedLogicalId))
                g_reporter.sidecarDirty = 1;
        }
        MemoryBarrier();
        InterlockedExchange(&slot->ready, 0);
        InterlockedExchange(&g_identityEventRead, read + 1);
    }
    FlushSidecar();
}

// Appends what the collector has closed.
static void WriteClosedRows(int limit)
{
    HistoryPersistenceAppendRows(HeatPersistenceLane(), g_persistenceRing, HEAT_PERSISTENCE_RING_CAPACITY,
                                 &g_persistenceRead, &g_persistenceWrite, limit,
        [](const PersistenceRowSlot& slot) { return &slot.row; },
        [](const PersistenceRowSlot&, bool ok, const char*) {
            if (!ok)
            {
                InterlockedExchange(&g_archiveHealthy, 0);
                InterlockedIncrement64(&g_ioErrors);
            }
        });
}

// This context cannot be opened yet. Collection stays closed until it can.
static void RetryContext(const ContextRequest* request)
{
    InterlockedExchange(&g_archiveHealthy, 0);
    InterlockedIncrement64(&g_ioErrors);
    g_reporter.request = 0;
    g_adoptRetryAt = GetTickCount64() + 5000;
    g_adoptRetryRequest = request->request;
}

static void ReporterAdoptContext(void)
{
    ContextRequest request;
    if (!CopyContextRequest(&request) || !request.request ||
        (request.request == g_reporter.request && g_reporter.contextResolved) ||
        (request.request == g_adoptRetryRequest && GetTickCount64() < g_adoptRetryAt))
        return;
    HistoryPersistenceLane lane = HeatPersistenceLane();
    // The collector closed the last context before it asked for this one. All of it goes
    // to disk first: what is read below decides which ids are free.
    PumpIdentityEvents();
    WriteClosedRows(HEAT_PERSISTENCE_RING_CAPACITY);
    HistoryPersistenceCloseArchive(&g_reporter.archive);
    FinishArchiveSeed();
    memset(&g_reporter, 0, sizeof(g_reporter));
    g_reporter.archive.file = INVALID_HANDLE_VALUE;
    g_reporter.request = request.request;
    g_reporter.loadState = lane.loadState = request.loadState;
    HistoryPersistenceInitProjection(&g_reporter.projection, request.year, request.day);
    // A save context can become visible before its stats/lineage path settles.
    // Do not publish a terminal bad seed for that transient bootstrap state;
    // retry this same request on the next reporter pump.
    if (!HistoryPersistenceResolveFolder(&lane, request.folder, g_reporter.folder,
                                         sizeof(g_reporter.folder)))
        return;
    g_reporter.contextResolved = 1;
    InterlockedExchange(&g_archiveHealthy, 1); // of this context, not of the last one
    HistoryPersistenceSidecarState sidecar = HISTORY_SIDECAR_UNREADABLE;
    if (!HistoryPersistenceLoadSidecar(&lane, g_reporter.folder, g_reporter.identities,
                                       HEAT_HISTORY_MAX_BUILDINGS,
                                       &g_reporter.identityCount,
                                       &g_reporter.nextLogicalId, &sidecar))
    {
        InterlockedExchange(&g_archiveHealthy, 0);
        InterlockedIncrement64(&g_ioErrors);
    }
    if (sidecar != HISTORY_SIDECAR_VALID)
    {
        if (!HistoryPersistenceIsolateIdentities(&lane, g_reporter.folder, sidecar,
                                                 &g_reporter.nextLogicalId))
        {
            RetryContext(&request);
            return;
        }
        if ((sidecar == HISTORY_SIDECAR_CORRUPT || g_reporter.nextLogicalId > 1) &&
            g_host && g_host->log)
            g_host->log("stats heat: identity table for %s is %s; earlier rows are kept on disk but "
                        "not shown, new identities start at H%04d", g_reporter.folder,
                        sidecar == HISTORY_SIDECAR_CORRUPT ? "corrupt" : "missing",
                        g_reporter.nextLogicalId);
    }
    // Both seeds are published when the archive has been replayed; see PumpArchiveSeed.
    if (!BeginArchiveSeed()) RetryContext(&request);
}
} // namespace

bool HeatHistoryAssociateSave(const char* sourceFolder, const char* destinationFolder,
                               long long sourceState)
{
    if (!g_config.enabled || !g_host || !g_host->baseDir) return false;
    HistoryPersistenceLane lane = HeatPersistenceLane();
    char lineage[HEAT_HISTORY_FOLDER_CAPACITY] = {};
    if (!HistoryPersistenceAssociateSave(&lane, sourceFolder, destinationFolder,
                                          lineage, sizeof(lineage), sourceState)) return false;
    // The open context's folder may just have been promoted. Its name may also have gone to
    // another republic, which it does not follow.
    if (g_reporter.loadState &&
        HistoryPersistenceResolveFolder(&lane, g_reporter.folder, lineage, sizeof(lineage)))
        CopyFixed(lineage, g_reporter.folder, sizeof(g_reporter.folder));
    return true;
}

void HeatHistoryReporterPump(void)
{
    if (!g_config.enabled) return;
    ReporterAdoptContext();
    PumpArchiveSeed();
    PumpIdentityEvents();
    WriteClosedRows(512);
}

bool HeatHistoryInit(const TsmHost* host, const HeatHistoryConfig* config)
{
    if (!host || !host->baseDir || !config || !config->recipeEntrySize || !Finite(config->heatGJDisplayFactor) ||
        config->heatGJDisplayFactor <= 0.0 ||
        config->recipeCountCap > HEAT_HISTORY_RESOURCE_CAP) return false;
    g_host = host;
    g_config = *config;
    ResetSeries();
    memset(g_published, 0, sizeof(g_published));
    ResetIncomplete();
    memset(&g_health, 0, sizeof(g_health));
    memset(g_persistenceRing, 0, sizeof(g_persistenceRing));
    memset(g_identityEvents, 0, sizeof(g_identityEvents));
    memset(&g_contextRequest, 0, sizeof(g_contextRequest));
    memset(&g_identitySeed, 0, sizeof(g_identitySeed));
    memset(&g_archiveSeed, 0, sizeof(g_archiveSeed));
    memset(&g_reporter, 0, sizeof(g_reporter));
    g_reporter.archive.file = INVALID_HANDLE_VALUE;
    g_health.enabled = config->enabled;
    g_healthSnapshot = g_health;
    g_publishedIndex.clear();
    g_open = g_hookInstalled = g_canary = g_publishedCount = 0;
    g_canaryName[0] = 0;
    g_nextLogicalId = 1;
    g_lastLoadState = 0;
    g_incompleteOrdinal = -1;
    g_activeFolder[0] = g_activeEpoch[0] = 0;
    g_dateValid = g_dateYear = g_dateDay = g_pendingGap = 0;
    g_persistenceWrite = g_persistenceRead = 0;
    g_identityEventWrite = g_identityEventRead = 0;
    g_nextContextRequest = g_adoptedIdentityRequest = g_adoptedArchiveRequest = 0;
    g_adoptRetryAt = 0;
    g_adoptRetryRequest = 0;
    g_identityReady = g_archiveReady = 0;
    g_droppedRows = g_ioErrors = 0;
    g_archiveHealthy = 1;
    InterlockedExchange(&g_sequence, 0);
    InterlockedExchange(&g_healthSequence, 0);
    InterlockedExchange64(&g_renderFaults, 0);
    return true;
}

void HeatHistorySetTransactionHookInstalled(int installed)
{
    g_hookInstalled = installed ? 1 : 0;
    g_health.hookInstalled = g_hookInstalled;
    InterlockedIncrement(&g_healthSequence);
    g_healthSnapshot = g_health;
    InterlockedIncrement(&g_healthSequence);
}

void HeatHistoryBeginDispatch(const HeatDispatchContext* context)
{
    if (!g_config.enabled || g_canary || !context) return;
    if (g_open) { Trip("dispatch_reentry"); return; }
    if (!context->contextSettled || !context->loadState ||
        !SafeComponent(context->folder, sizeof(context->folder)) ||
        !SafeComponent(context->epoch, sizeof(context->epoch))) return;
    InterlockedIncrement(&g_sequence);
    bool loadChanged = context->loadState != g_lastLoadState;
    bool epochChanged = g_activeEpoch[0] && strcmp(g_activeEpoch, context->epoch) != 0;
    if (loadChanged || epochChanged)
    {
        for (int i = 0; i < HEAT_HISTORY_MAX_BUILDINGS; ++i)
            if (g_series[i].used) CloseBucket(&g_series[i], 1);
        ResetSeries();
        memset(g_published, 0, sizeof(g_published));
        ResetIncomplete();
        g_publishedIndex.clear();
        g_publishedCount = 0;
        g_nextLogicalId = 1;
        g_incompleteOrdinal = -1;
        g_identityReady = g_archiveReady = 0;
        g_dateValid = g_pendingGap = 0;
        g_lastLoadState = context->loadState;
        CopyFixed(context->folder, g_activeFolder, sizeof(g_activeFolder));
        CopyFixed(context->epoch, g_activeEpoch, sizeof(g_activeEpoch));
        PublishContextRequest(context->folder, context->loadState, context->year, context->day);
    }
    g_context = *context;
    AdoptIdentitySeed();
    AdoptArchiveSeed();
    if (!PersistenceReady(g_identityReady, g_archiveReady))
    {
        InterlockedIncrement(&g_sequence);
        return;
    }
    if (!PrepareDate(context->year, context->day))
    {
        Publish();
        InterlockedIncrement(&g_sequence);
        return;
    }
    g_open = 1;
    g_health.dispatchOpen = 1;
    g_health.live = 0;
    for (int i = 0; i < HEAT_HISTORY_MAX_BUILDINGS; ++i) g_series[i].seen = 0;
}

void HeatHistoryRecordIncomplete(const HeatDispatchContext* context)
{
    if (!g_config.enabled || g_canary || !context ||
        !PersistenceReady(g_identityReady, g_archiveReady) ||
        context->year < 0 || context->day < 0) return;
    bool alreadyOpen = g_open != 0;
    ++g_health.incompleteWalks;
    if (!alreadyOpen) InterlockedIncrement(&g_sequence);
    int ordinal = context->year * 365 + context->day;
    g_incompleteOrdinal = ordinal;
    for (int i = 0; i < HEAT_HISTORY_MAX_BUILDINGS; ++i)
    {
        Series* series = &g_series[i];
        if (!series->used || !series->bucketOpen) continue;
        Bucket* day = &series->bucket;
        if (day->ordinal == ordinal) { day->flowInvalid = 1; day->partial = 1; }
    }
    if (!alreadyOpen)
    {
        Publish();
        InterlockedIncrement(&g_sequence);
    }
}

// Why a transaction sample carried nothing for this building this tick. These
// five causes partition the old single "missing" counter exactly, and they mean
// very different things -- only one of them is a number we actually know.
enum HeatMissingCause
{
    HEAT_MISSING_NONE = 0,
    HEAT_MISSING_HOOK_DOWN,
    HEAT_MISSING_NO_RECORD,
    HEAT_MISSING_CALLSITE2_ONLY,
    HEAT_MISSING_RECORD_EMPTY,
    HEAT_MISSING_NOT_CAPTURED
};

// Pure so it can be driven from the self-test; the live path must not have a
// classification rule that only exists inside a memory-walking function.
// accepted->observed and accepted->applyCount > 0 are the same condition by
// construction (CopyHeatAcceptedSample sets observed = callsite1ApplyCount > 0
// and the count is never negative); both are tested so neither can drift.
static int ClassifyMissingTransaction(int hookInstalled, const HeatAcceptedSample* accepted)
{
    if (!hookInstalled || !accepted || !accepted->hookInstalled)
        return HEAT_MISSING_HOOK_DOWN;
    if (accepted->observed && accepted->applyCount > 0) return HEAT_MISSING_NONE;
    if (!accepted->frameRecordFound)
        return accepted->frameIncomplete ? HEAT_MISSING_NOT_CAPTURED : HEAT_MISSING_NO_RECORD;
    if (accepted->totalApplyCount > 0) return HEAT_MISSING_CALLSITE2_ONLY;
    return HEAT_MISSING_RECORD_EMPTY;
}

// THE CANARY. "The game applied no transaction anywhere for this building this
// tick" only means "the plant produced nothing" while we have never seen the
// game apply one at call site 2. If it ever does, production exists that our
// call-site-1 attribution is blind to, and an absent record is no longer
// evidence of a zero -- so the lane must fall back to treating it as unknown.
// missingCallsite2Only only ever counts up, so this gate is a one-way latch and
// needs no separate flag to stay tripped.
static bool IdleZeroPermitted(unsigned long long callsite2OnlySeen)
{
    return callsite2OnlySeen == 0;
}

// The whole of the idle-as-zero decision, in one place: idle, and trusted.
static bool MissingCauseIsMeasuredZero(int cause, unsigned long long callsite2OnlySeen)
{
    return cause == HEAT_MISSING_NO_RECORD && IdleZeroPermitted(callsite2OnlySeen);
}

static __declspec(noinline) Series* ReadHeatIdentity(unsigned char* building, unsigned char* typeDesc,
                                                      int primaryType)
{
    if (!StatsSampleRange(building + g_config.buildingTypeDescOffset, sizeof(void*)) ||
        *(void**)(building + g_config.buildingTypeDescOffset) != typeDesc ||
        !StatsSampleRange(typeDesc + g_config.typeDescTypeOffset, sizeof(int)) ||
        *(int*)(typeDesc + g_config.typeDescTypeOffset) != primaryType ||
        !StatsSampleRange(building + g_config.serializationIndexOffset, sizeof(int)) ||
        !StatsSampleRange(building + g_config.positionXOffset, sizeof(float)) ||
        !StatsSampleRange(building + g_config.positionZOffset, sizeof(float)) ||
        !StatsSampleRange(building + g_config.completionOffset, sizeof(float)) ||
        (g_config.storageVectorOffset == PF_B_STORAGES && !StatsSampleRange(building + PF_B_DEMOLISHED, 1)))
    { ++g_health.invalidSamples; MarkBuildingIncomplete(building); return NULL; }
    if (g_config.storageVectorOffset == PF_B_STORAGES && building[PF_B_DEMOLISHED])
    {
        int slot = g_byAddress.find(building);
        if (slot >= 0) RetireSeries(slot);
        return NULL;
    }
    float x = *(float*)(building + g_config.positionXOffset);
    float z = *(float*)(building + g_config.positionZOffset);
    float completion = *(float*)(building + g_config.completionOffset);
    if (!_finite(x) || !_finite(z) || !_finite(completion))
    { ++g_health.invalidSamples; MarkBuildingIncomplete(building); return NULL; }
    if (completion < 0.999f) return NULL;
    int serial = *(int*)(building + g_config.serializationIndexOffset);
    int qx = (int)floor(x * 4.0f + 0.5f), qz = (int)floor(z * 4.0f + 0.5f);
    char definition[64];
    if (!ReadName(typeDesc + g_config.typeDescNameOffset, definition, sizeof(definition)))
    { ++g_health.invalidSamples; MarkBuildingIncomplete(building); return NULL; }
    RecipeSet production, consumption;
    if (!ReadRecipes(typeDesc, g_config.productionRecipesOffset, &production) ||
        !ReadRecipes(typeDesc, g_config.consumptionRecipesOffset, &consumption) ||
        production.count < 1 || consumption.count < 1)
    { ++g_health.invalidSamples; MarkBuildingIncomplete(building); return NULL; }
    int heatIndex = -1;
    for (int i = 0; i < production.count; ++i)
        if (strcmp(production.name[i], "heat") == 0) { heatIndex = i; break; }
    if (heatIndex < 0)
    { ++g_health.invalidSamples; MarkBuildingIncomplete(building); return NULL; }
    unsigned long long productionDigest = RecipeDigest(&production, "HEAT-PRODUCTION-V1");
    unsigned long long consumptionDigest = RecipeDigest(&consumption, "HEAT-CONSUMPTION-V1");
    unsigned long long signature = HeatSignature(definition, production.name[heatIndex],
                                                  consumption.name[0], productionDigest,
                                                  consumptionDigest);
    Series* series = FindOrClaim(building, serial, qx, qz, signature);
    if (!series) return NULL;
    if (series->missed || series->fuelResource != consumption.resource[0]) series->haveState = false;
    series->heatResource = production.resource[heatIndex];
    series->fuelResource = consumption.resource[0];
    series->productionDigest = productionDigest;
    series->consumptionDigest = consumptionDigest;
    strcpy_s(series->definition, sizeof(series->definition), definition);
    strcpy_s(series->fuel, sizeof(series->fuel), consumption.name[0]);
    return series;
}

static bool ReadHeatState(unsigned char* building, unsigned char* typeDesc, Series* series)
{
    if (!StatsSampleRange(building + g_config.factorOffset, sizeof(float)) ||
        !StatsSampleRange(building + g_config.workersBeginOffset, sizeof(void*)) ||
        !StatsSampleRange(building + g_config.workersEndOffset, sizeof(void*)) ||
        !StatsSampleRange(typeDesc + g_config.workersMaxOffset, sizeof(int)))
        return false;
    float factor = *(float*)(building + g_config.factorOffset);
    unsigned char* workersBegin = *(unsigned char**)(building + g_config.workersBeginOffset);
    unsigned char* workersEnd = *(unsigned char**)(building + g_config.workersEndOffset);
    ULONG_PTR wa = (ULONG_PTR)workersBegin, wb = (ULONG_PTR)workersEnd;
    int workersMax = *(int*)(typeDesc + g_config.workersMaxOffset);
    if (!_finite(factor) || factor < 0.0f || factor > 1.0f ||
        ((!workersBegin || !workersEnd) && workersBegin != workersEnd) || wb < wa ||
        ((wb - wa) % sizeof(void*)) != 0 || (wb - wa) / sizeof(void*) > g_config.workersCountCap ||
        workersMax < 0 || (unsigned)workersMax > g_config.workersCountCap)
        return false;
    if (g_context.elapsedWeight > 0.0)
    {
        series->workers = (double)(wb - wa) / sizeof(void*);
        series->workersMax = StatsCrewLayout(g_config.workersBeginOffset, g_config.workersMaxOffset)
            ? StatsEffectiveCrew(building, workersMax) : workersMax;
        series->factor = factor;
        // A stale optional store must not invalidate measured heat generation.
        __try { series->haveStock = ReadFuelStock(building, series->fuelResource,
                                                  &series->stock, &series->capacity); }
        __except (EXCEPTION_EXECUTE_HANDLER) { series->haveStock = false; }
        series->haveState = true;
    }
    // A first observation during a pause can identify the plant but has no
    // stock reading. Force that read on its first tick with exposure.
    else if (series->heldDescriptor != typeDesc) series->haveState = false;
    series->heldDescriptor = typeDesc;
    return true;
}

static __declspec(noinline) void SampleHeatBuilding(void* buildingPointer, void* guardedTypeDescriptor,
                                int primaryType, const HeatAcceptedSample* accepted)
{
    if (!g_open || g_canary) return;
    ++g_health.observed;
    unsigned char* building = (unsigned char*)buildingPointer;
    unsigned char* typeDesc = (unsigned char*)guardedTypeDescriptor;
    if (!g_context.contextSettled || g_context.year < 0 || g_context.day < 0 ||
        !Finite(g_context.elapsedWeight)) return;
    if (!building || !typeDesc || primaryType != (int)g_config.heatPlantType ||
        g_context.elapsedWeight < 0.0)
    { ++g_health.invalidSamples; MarkBuildingIncomplete(buildingPointer); return; }
    int slot = StatsSampleDue() ? -1 : g_byAddress.find(building);
    Series* series = slot >= 0 ? &g_series[slot] : NULL;
    bool reuse = series && !series->missed && series->heldDescriptor == typeDesc &&
                 (series->haveState || g_context.elapsedWeight == 0.0);
    if (!reuse) series = ReadHeatIdentity(building, typeDesc, primaryType);
    if (!series) return;
    series->seen = 1;
    series->missed = 0;
    if (!series->identityQueued) PushIdentityEvent(series);
    ++g_health.eligible;
    ++g_health.live;
    Bucket* day = OpenBucket(series);

    int missingCause = ClassifyMissingTransaction(g_hookInstalled, accepted);
    bool idleZero = false;
    if (missingCause != HEAT_MISSING_NONE)
    {
        ++g_health.missingTransactions;
        if (missingCause == HEAT_MISSING_HOOK_DOWN) ++g_health.missingHookDown;
        else if (missingCause == HEAT_MISSING_NO_RECORD) ++g_health.missingNoRecord;
        else if (missingCause == HEAT_MISSING_CALLSITE2_ONLY) ++g_health.missingCallsite2Only;
        else if (missingCause == HEAT_MISSING_NOT_CAPTURED) ++g_health.missingNotCaptured;
        else ++g_health.missingRecordEmpty;
        // Read the canary AFTER the increment, so the very tick that first sees
        // call site 2 is already excluded rather than being the last one let in.
        idleZero = MissingCauseIsMeasuredZero(missingCause, g_health.missingCallsite2Only);
        if (idleZero)
        {
            // A measured zero, not an unknown. The plant ran and produced
            // nothing, which is the true answer for a heating plant in July.
            // Nothing new is measured here: generatedRaw and fuelConsumed take
            // +0.0, and the exposure denominator below is accumulated exactly
            // as it always was, so generatedGJ comes out 0/exposure = 0. We are
            // only refusing to discard a number we already have. Marking the
            // day flowInvalid instead threw the ENTIRE day away -- the measured
            // productive ticks with it -- which is why the owner's archive is
            // blank from June to September.
            day->generatedValid = 1;
            day->fuelConsumedValid = 1;
        }
        else
        {
            // hookDown, callsite2Only, recordEmpty and notCaptured are genuine
            // unknowns and must stay unknown. Only "no record" is evidence of a zero.
            day->flowInvalid = 1;
        }
    }
    else if (!accepted->complete)
    { ++g_health.incompleteTransactions; day->flowInvalid = 1; }
    else
    {
        bool heatSeen = false, fuelSeen = false, wrongDirection = false;
        for (int i = 0; i < accepted->resourceCount; ++i)
        {
            if (accepted->resources[i].resource == series->heatResource)
            {
                if (accepted->resources[i].produced > 0.0)
                { day->generatedRaw += accepted->resources[i].produced; heatSeen = true; }
                if (accepted->resources[i].consumed > 0.0)
                { day->flowInvalid = 1; wrongDirection = true; }
            }
            if (accepted->resources[i].resource == series->fuelResource)
            {
                if (accepted->resources[i].consumed > 0.0)
                { day->fuelConsumed += accepted->resources[i].consumed; fuelSeen = true; }
                if (accepted->resources[i].produced > 0.0)
                { day->flowInvalid = 1; wrongDirection = true; }
            }
        }
        if (heatSeen) day->generatedValid = 1;
        if (fuelSeen) day->fuelConsumedValid = 1;
        if (!heatSeen || !fuelSeen || wrongDirection)
        { day->flowInvalid = 1; ++g_health.incompleteTransactions; }
    }

    // Only state is sampled in slices. Every transaction above and every tick's
    // actual exposure below belong to the current bucket, even across midnight.
    if (!reuse && !ReadHeatState(building, typeDesc, series))
    { ++g_health.invalidSamples; MarkBuildingIncomplete(buildingPointer); return; }
    if (g_context.elapsedWeight > 0.0)
    {
        double weight = g_context.elapsedWeight;
        ++day->intervals;
        // Counted here, not up in the transaction block, so idleIntervals can
        // never exceed intervals: a tick with no exposure contributes to
        // neither, and to no average either.
        if (idleZero) ++day->idleIntervals;
        if (reuse && series->haveStock && g_config.storageVectorOffset == PF_B_STORAGES)
            ConnectedStock::Replay(building);
        day->workersWeighted += series->workers * weight;
        day->workersMaxWeighted += series->workersMax * weight;
        day->factorWeighted += series->factor * weight;
        day->stateWeight += weight;
        day->stateValid = 1;
        if (series->haveStock)
        {
            day->stockWeighted += series->stock * weight;
            day->capacityWeighted += series->capacity * weight;
            day->stockWeight += weight;
        }
        else day->stockInvalid = 1;
    }
    ++g_health.integrated;
}

__declspec(noinline) void HeatHistoryObserveBuilding(void* buildingPointer, void* guardedTypeDescriptor,
                                int primaryType, const HeatAcceptedSample* accepted)
{
    __try { SampleHeatBuilding(buildingPointer, guardedTypeDescriptor, primaryType, accepted); }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        ++g_health.invalidSamples;
        MarkBuildingIncomplete(buildingPointer);
    }
}

void HeatHistoryObserveBuildingTypeChange(void* building, int primaryType)
{
    if (!g_open || primaryType == (int)g_config.heatPlantType) return;
    for (int i = g_byAddress.find(building); i >= 0; i = g_byAddress.find(building))
        RetireSeries(i);
}

void HeatHistoryEndDispatch(void)
{
    if (!g_open) return;
    g_open = 0;
    g_health.dispatchOpen = 0;
    if (!g_canary && Finite(g_context.elapsedWeight))
    {
        for (int i = 0; i < HEAT_HISTORY_MAX_BUILDINGS; ++i)
            if (g_series[i].used && !g_series[i].gone && !g_series[i].seen &&
                ++g_series[i].missed >= 30)
                RetireSeries(i);
        Publish();
    }
    InterlockedIncrement(&g_sequence);
}

void HeatHistoryAbortDispatch(void)
{
    if (!g_open) return;
    g_open = 0;
    g_health.dispatchOpen = 0;
    for (int i = 0; i < HEAT_HISTORY_MAX_BUILDINGS; ++i)
        if (g_series[i].used && g_series[i].bucketOpen)
        { g_series[i].bucket.flowInvalid = 1; g_series[i].bucket.partial = 1; }
    Publish();
    InterlockedIncrement(&g_sequence);
}

int HeatHistoryCopyBuildingAt(int index, HeatRenderBuilding* out, int maxDays)
{
    if (g_canary || index < 0 || index >= HEAT_HISTORY_MAX_BUILDINGS || !out) return 0;
    for (int attempt = 0; attempt < 64; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&g_sequence, 0, 0);
        if (before & 1) { YieldProcessor(); continue; }
        const bool found = index < g_publishedCount && g_published[index].building;
        if (found) HistoryCopyTail(out, g_published[index], maxDays);
        MemoryBarrier();
        if (before == InterlockedCompareExchange(&g_sequence, 0, 0)) return found ? 1 : 0;
    }
    return -1;
}

bool HeatHistoryCopyBuildingForPointer(void* building, HeatRenderBuilding* out)
{
    if (!building || !out || g_canary) return false;
    for (int retry = 0; retry < 1000; ++retry)
    {
        LONG before = InterlockedCompareExchange(&g_sequence, 0, 0);
        if (before & 1) { YieldProcessor(); continue; }
        int i = g_publishedIndex.find(building);
        bool found = i >= 0 && i < g_publishedCount && g_published[i].building == building;
        if (found) *out = g_published[i];
        MemoryBarrier();
        if (before == InterlockedCompareExchange(&g_sequence, 0, 0)) return found;
    }
    return false;
}

void HeatHistoryGetHealth(HeatHistoryHealth* out)
{
    if (!out) return;
    for (int retry = 0; retry < 100; ++retry)
    {
        LONG before = InterlockedCompareExchange(&g_healthSequence, 0, 0);
        if (before & 1) { YieldProcessor(); continue; }
        *out = g_healthSnapshot;
        out->renderFaults = (unsigned long long)InterlockedCompareExchange64(&g_renderFaults, 0, 0);
        out->droppedRows = (unsigned long long)InterlockedCompareExchange64(&g_droppedRows, 0, 0);
        out->ioErrors = (unsigned long long)InterlockedCompareExchange64(&g_ioErrors, 0, 0);
        out->archiveHealthy = InterlockedCompareExchange(&g_archiveHealthy, 0, 0);
        // Derived here rather than stored, so it can never disagree with the
        // counter the live path actually gates on.
        out->idleZeroActive = IdleZeroPermitted(out->missingCallsite2Only) ? 1 : 0;
        out->canaryTripped = g_canary;
        strcpy_s(out->canary, sizeof(out->canary), g_canaryName);
        LONG after = InterlockedCompareExchange(&g_healthSequence, 0, 0);
        if (before == after && !(after & 1)) return;
    }
    memset(out, 0, sizeof(*out));
    out->enabled = g_config.enabled;
    out->droppedRows = (unsigned long long)InterlockedCompareExchange64(&g_droppedRows, 0, 0);
    out->ioErrors = (unsigned long long)InterlockedCompareExchange64(&g_ioErrors, 0, 0);
    out->archiveHealthy = InterlockedCompareExchange(&g_archiveHealthy, 0, 0);
    out->canaryTripped = 1;
    strcpy_s(out->canary, sizeof(out->canary), "snapshot_busy");
}

void HeatHistoryRecordRenderFault(void)
{
    InterlockedIncrement64(&g_renderFaults);
}

// The session-scale twin of the day-scale bug. This predicate was
// threshold-free over missingTransactions, which is the GRAND TOTAL and so
// includes idle ticks -- meaning one heating plant idling on one July afternoon
// condemned the entire session to FAIL, permanently, because the counter never
// comes back down. Same shape as a day being thrown away over one benign tick,
// just over a much larger unit.
//
// So fail on the four causes that have no benign occurrence in normal play,
// and let idleness out of the verdict entirely. Zero tolerance is the RIGHT
// rule for what remains, and it is right precisely BECAUSE idle has been
// classified out of it: hookDown means our capture was down, callsite2Only
// means production exists we cannot see, recordEmpty means the invalid-summary
// path fired, notCaptured means the frame overflowed. None is ever normal. Do not soften them into a
// ratio -- a ratio here would only hide the one signal worth having.
bool HeatHistoryHealthFailed(const HeatHistoryHealth* health)
{
    if (!health) return true;
    return health->canaryTripped || !health->hookInstalled ||
           health->missingHookDown || health->missingCallsite2Only ||
           health->missingRecordEmpty || health->missingNotCaptured ||
           health->incompleteTransactions ||
           health->incompleteWalks || health->invalidSamples ||
           health->overflows || health->renderFaults || !health->archiveHealthy ||
           health->droppedRows || health->ioErrors;
}

int HeatHistoryCanaryTripped(void) { return g_canary; }

// --- Span ring -----------------------------------------------------------------
// The heat lane's full-span binned history. Structurally the same as the
// warehouse ring in storage_span_ring.cpp and deliberately NOT shared with it:
// that one carries 128 resource series per bucket and this one carries five
// named metrics, so reusing it would spend 3096 bytes a frame to store 144. The
// two rules that could actually DRIFT between lanes - which bucket width a span
// gets, and what an average divides by - are not duplicated here. Both come
// from history_binning, the same functions the factory, warehouse, station and
// mine lanes call, so all five agree how coarse a given range is.
//
// What IS different in this lane is what a zero means. Idle-as-zero is live
// here: a staffed-but-idle plant closes its day with generatedValid = 1 and
// 0.0 GJ - an owner-validated real measurement, not a gap. The ring needs no
// special case for it, because the valid flags already carry the distinction,
// but the self-test below pins it: averaging those zeros in is the difference
// between a summer that reads "idle" and a summer that reads "no data". The
// other side of the same coin: this lane's archive only became dense when
// idle-as-zero shipped, so older archive days are genuinely ABSENT, and the
// ring must not invent zeros for them - an absent day contributes no bucket,
// an unknown day contributes coverage only, and an idle day contributes a zero.

namespace
{

// Fold `source` into `target`. `target` is the EARLIER bucket, so it keeps its
// representative date; only the accumulators combine. Totals add because they
// are totals - this is the one line that makes an in-place rebin exact.
void HeatSpanMergeInto(HeatSpanBucket* target, const HeatSpanBucket* source)
{
    target->observedDays += source->observedDays;
    for (int metric = 0; metric < HEAT_SPAN_METRICS; ++metric)
    {
        target->values[metric].quantityTotal += source->values[metric].quantityTotal;
        target->values[metric].capacityTotal += source->values[metric].capacityTotal;
        target->values[metric].observations += source->values[metric].observations;
    }
    long long targetOrdinal = (long long)target->year * 365 + target->day;
    long long sourceOrdinal = (long long)source->year * 365 + source->day;
    if (source->observedDays > 0 && sourceOrdinal < targetOrdinal)
    {
        target->year = source->year;
        target->day = source->day;
    }
    if (source->lastOrdinal > target->lastOrdinal) target->lastOrdinal = source->lastOrdinal;
}

// Double the width and merge in place: bucket b becomes bucket b/2. Absolute
// indices and power-of-two widths make that an identity, not an approximation,
// which is why this ring never has to reread the archive to get coarser.
void HeatSpanWiden(HeatSpanRing* ring)
{
    ring->bucketWidth *= 2;
    int out = 0;
    for (int in = 0; in < ring->count; ++in)
    {
        long long merged = ring->buckets[in].bucket / 2;
        if (out > 0 && ring->buckets[out - 1].bucket == merged)
        {
            HeatSpanMergeInto(&ring->buckets[out - 1], &ring->buckets[in]);
            continue;
        }
        if (out != in) ring->buckets[out] = ring->buckets[in];
        ring->buckets[out].bucket = merged;
        ++out;
    }
    for (int slot = out; slot < ring->count; ++slot)
        memset(&ring->buckets[slot], 0, sizeof(ring->buckets[slot]));
    ring->count = out;
}

// Coarsen to whatever the SHARED planner says a full-span view of this archive
// needs. Choosing the width from how many buckets happen to be OCCUPIED would
// keep more detail on a gappy archive - and this lane's early archive is
// genuinely gappy, because idle-as-zero only recently densified it - but it
// would make the resolution depend on where the gaps are, so two plants with
// the same first and last day would draw at different resolutions. It also
// guarantees the ring cannot fill, because the planner bounds the bucket count
// by the budget.
void HeatSpanWidenToPlan(HeatSpanRing* ring)
{
    HistoryBinningPlan plan;
    if (!HistoryBinningPlanRange(ring->durableStartOrdinal, ring->durableEndOrdinal,
                                 -1, -1, HEAT_HISTORY_SPAN_FRAMES, &plan))
        return;
    while (ring->bucketWidth < plan.bucketWidth && ring->bucketWidth <= (1LL << 40))
        HeatSpanWiden(ring);
}

int HeatSpanSlotFor(HeatSpanRing* ring, long long ordinal)
{
    long long index = ordinal / ring->bucketWidth;
    int insert = 0;
    while (insert < ring->count && ring->buckets[insert].bucket < index) ++insert;
    if (insert < ring->count && ring->buckets[insert].bucket == index) return insert;
    if (ring->count >= HEAT_HISTORY_SPAN_FRAMES) return -1;
    for (int slot = ring->count; slot > insert; --slot)
        ring->buckets[slot] = ring->buckets[slot - 1];
    memset(&ring->buckets[insert], 0, sizeof(ring->buckets[insert]));
    ring->buckets[insert].bucket = index;
    ++ring->count;
    return insert;
}

// One metric, admitted by its own flag. A zero with the flag UP is a
// measurement and accumulates; a value with the flag DOWN is unknown and
// touches nothing - once averaged in, the two could never be told apart again.
void HeatSpanAccumulate(HeatSpanBucket* bucket, int metric, int valid,
                        double quantity, double capacity)
{
    if (!valid || !Finite(quantity) || quantity < 0.0 ||
        !Finite(capacity) || capacity < 0.0) return;
    HeatSpanValue* value = &bucket->values[metric];
    value->quantityTotal += quantity;
    value->capacityTotal += capacity;
    ++value->observations;
}

} // namespace

void HeatSpanRingAdd(HeatSpanRing* ring, const HeatRenderDay* day)
{
    if (!ring || !day || day->year < 0 || day->day < 0) return;
    long long ordinal = (long long)day->year * 365 + day->day;
    if (ring->bucketWidth < 1) ring->bucketWidth = 1;
    if (ring->count == 0)
    {
        ring->durableStartOrdinal = ordinal;
        ring->durableEndOrdinal = ordinal;
    }
    // STRICTLY ASCENDING - see the header. Both producers deliver ascending
    // days (the archive seed reads files in rank order, the collector closes
    // one calendar day at a time), and a duplicate close of the same day is
    // refused rather than double-counted: a running total cannot absorb the
    // same day twice and there is no un-adding a day out of a merged bucket.
    else if (ordinal <= ring->durableEndOrdinal) return;
    // Extend the span FIRST, so the planner is asked about the archive this day
    // is part of, then coarsen to match, then place the day - in that order the
    // day lands in the bucket it belongs to at the final width and is never
    // merged a second time.
    ring->durableEndOrdinal = ordinal;
    HeatSpanWidenToPlan(ring);
    int slot = HeatSpanSlotFor(ring, ordinal);
    if (slot < 0) return;
    HeatSpanBucket* bucket = &ring->buckets[slot];
    if (bucket->observedDays == 0 ||
        ordinal < (long long)bucket->year * 365 + bucket->day)
    {
        bucket->year = day->year;
        bucket->day = day->day;
    }
    if (ordinal > bucket->lastOrdinal) bucket->lastOrdinal = (int)ordinal;
    ++bucket->observedDays;
    HeatSpanAccumulate(bucket, HEAT_SPAN_GENERATED, day->generatedValid,
                       day->generatedGJ, 0.0);
    HeatSpanAccumulate(bucket, HEAT_SPAN_FUEL_CONSUMED, day->fuelConsumedValid,
                       day->fuelConsumed, 0.0);
    HeatSpanAccumulate(bucket, HEAT_SPAN_FUEL_STOCK, day->fuelStockValid,
                       day->fuelStock, day->fuelCapacity);
    HeatSpanAccumulate(bucket, HEAT_SPAN_STAFFING, day->staffingValid,
                       day->workers, day->workersMax);
    HeatSpanAccumulate(bucket, HEAT_SPAN_FACTOR, day->factorValid,
                       day->factor, 0.0);
}

bool HeatSpanRingValue(const HeatSpanBucket* bucket, int metric,
                       double* quantity, double* capacity)
{
    if (!bucket || metric < 0 || metric >= HEAT_SPAN_METRICS) return false;
    const HeatSpanValue* value = &bucket->values[metric];
    if (value->observations <= 0) return false;
    double averageQuantity = HistoryBinningAverage(value->quantityTotal,
                                                   value->observations, -1.0);
    double averageCapacity = HistoryBinningAverage(value->capacityTotal,
                                                   value->observations, -1.0);
    if (!Finite(averageQuantity) || averageQuantity < 0.0 ||
        !Finite(averageCapacity) || averageCapacity < 0.0) return false;
    if (quantity) *quantity = averageQuantity;
    if (capacity) *capacity = averageCapacity;
    return true;
}

namespace
{

// Deterministic fixture day. Every value is a small integer (or an exact
// binary fraction), so every sum is exact in double and the incremental ring
// and the reference can be compared with == - a tolerance could hide a merge
// that lost a whole day.
//
//   flows      UNKNOWN on multiples of 5 (flow could not be attributed);
//              IDLE ZERO on multiples of 3 (staffed plant, measured nothing) -
//              a REAL observation of 0.0, the lane's live idle-as-zero shape;
//              ordinary values otherwise
//   fuel stock present every day             - the ordinary series
//   staffing   present on even ordinals only - proves a partial bucket
//   factor     present on ONE day only       - proves the divisor
void HeatSpanFixtureDay(HeatRenderDay* day, long long ordinal, long long soloOrdinal)
{
    memset(day, 0, sizeof(*day));
    day->year = (int)(ordinal / 365);
    day->day = (int)(ordinal % 365);
    if ((ordinal % 5) != 0)
    {
        int idle = (ordinal % 3) == 0;
        day->generatedValid = 1;
        day->fuelConsumedValid = 1;
        day->generatedGJ = idle ? 0.0 : (double)(ordinal % 97);
        day->fuelConsumed = idle ? 0.0 : (double)(ordinal % 7 + 1);
    }
    day->fuelStockValid = 1;
    day->fuelStock = (double)(ordinal % 11);
    day->fuelCapacity = 64.0;
    if ((ordinal % 2) == 0)
    {
        day->staffingValid = 1;
        day->workers = 6.0;
        day->workersMax = 10.0;
    }
    if (ordinal == soloOrdinal)
    {
        day->factorValid = 1;
        day->factor = 0.5;
    }
}

bool HeatSpanFixtureSkipped(long long ordinal)
{
    return ordinal >= 900 && ordinal <= 959;
}

} // namespace

bool HeatSpanRingSelfTest(void)
{
    // ~14 KB; static for the same reason the storage ring's fixture is - the
    // activation chain's thread is not owed a stack this size, and the
    // self-test runs once, single-threaded.
    static HeatSpanRing ring;
    const long long kFirst = 730;
    const long long kLast = 1129;
    const long long kSolo = 1000;

    memset(&ring, 0, sizeof(ring));
    HeatRenderDay day;
    for (long long ordinal = kFirst; ordinal <= kLast; ++ordinal)
    {
        if (HeatSpanFixtureSkipped(ordinal)) continue;
        HeatSpanFixtureDay(&day, ordinal, kSolo);
        HeatSpanRingAdd(&ring, &day);
    }

    // A 400-day span cannot fit in 96 frames at width 4, so the ring must have
    // widened to 8 - three times, in place, without ever rereading a day.
    if (ring.bucketWidth != 8) return false;
    if (ring.durableStartOrdinal != kFirst || ring.durableEndOrdinal != kLast)
        return false;

    // THE LOAD-BEARING CHECK. Rebuild every bucket from scratch AT THE FINAL
    // WIDTH and require the incrementally-merged ring to equal it exactly, for
    // all five metrics. Folding days in as they arrive and doubling the width
    // when full must land where binning the finished archive once would.
    int expectedBuckets = 0;
    for (long long bucket = kFirst / 8; bucket <= kLast / 8; ++bucket)
    {
        double quantityTotal[HEAT_SPAN_METRICS] = {};
        double capacityTotal[HEAT_SPAN_METRICS] = {};
        int observations[HEAT_SPAN_METRICS] = {};
        int observedDays = 0;
        long long firstOrdinal = -1;
        for (long long ordinal = bucket * 8; ordinal < (bucket + 1) * 8; ++ordinal)
        {
            if (ordinal < kFirst || ordinal > kLast || HeatSpanFixtureSkipped(ordinal))
                continue;
            HeatSpanFixtureDay(&day, ordinal, kSolo);
            ++observedDays;
            if (firstOrdinal < 0) firstOrdinal = ordinal;
            const struct { int valid; double quantity; double capacity; } fields[HEAT_SPAN_METRICS] = {
                { day.generatedValid, day.generatedGJ, 0.0 },
                { day.fuelConsumedValid, day.fuelConsumed, 0.0 },
                { day.fuelStockValid, day.fuelStock, day.fuelCapacity },
                { day.staffingValid, day.workers, day.workersMax },
                { day.factorValid, day.factor, 0.0 },
            };
            for (int metric = 0; metric < HEAT_SPAN_METRICS; ++metric)
                if (fields[metric].valid)
                {
                    quantityTotal[metric] += fields[metric].quantity;
                    capacityTotal[metric] += fields[metric].capacity;
                    ++observations[metric];
                }
        }
        const HeatSpanBucket* found = NULL;
        for (int slot = 0; slot < ring.count; ++slot)
            if (ring.buckets[slot].bucket == bucket) { found = &ring.buckets[slot]; break; }
        // Rule 6: a bucket no day landed in is ABSENT, not a zero-valued slot.
        // The 900..959 hole models this lane's real pre-idle-as-zero archive.
        if (observedDays == 0) { if (found) return false; continue; }
        ++expectedBuckets;
        if (!found || found->observedDays != observedDays) return false;
        if ((long long)found->year * 365 + found->day != firstOrdinal) return false;
        for (int metric = 0; metric < HEAT_SPAN_METRICS; ++metric)
        {
            if (found->values[metric].observations != observations[metric]) return false;
            if (found->values[metric].quantityTotal != quantityTotal[metric]) return false;
            if (found->values[metric].capacityTotal != capacityTotal[metric]) return false;
        }
    }
    if (ring.count != expectedBuckets) return false;
    // Buckets stay sorted by absolute index; the renderer walks them in order.
    for (int slot = 1; slot < ring.count; ++slot)
        if (ring.buckets[slot].bucket <= ring.buckets[slot - 1].bucket) return false;

    // Rule 5: the divisor is the OBSERVATIONS of that series, never the bucket
    // width and never the bucket's day count. Factor was measured on exactly
    // one day of an eight-day bucket, so its average is that day's reading.
    const HeatSpanBucket* soloBucket = NULL;
    for (int slot = 0; slot < ring.count; ++slot)
        if (ring.buckets[slot].bucket == kSolo / 8) { soloBucket = &ring.buckets[slot]; break; }
    if (!soloBucket || soloBucket->observedDays < 2) return false;
    double quantity = 0.0;
    double capacity = 0.0;
    if (!HeatSpanRingValue(soloBucket, HEAT_SPAN_FACTOR, &quantity, &capacity) ||
        quantity != 0.5) return false;
    // Staffing was measured on the even days only; its average is still 6 of 10.
    if (!HeatSpanRingValue(soloBucket, HEAT_SPAN_STAFFING, &quantity, &capacity) ||
        quantity != 6.0 || capacity != 10.0) return false;

    // THE LANE-SPECIFIC PART: idle zeros versus unknown days versus absent
    // days, each with a different fate, on a fresh ring whose first bucket is
    // built by hand. Days 0..3 land in one width-4 bucket:
    //     day 0  productive, 30 GJ         - a measurement
    //     day 1  staffed but IDLE, 0 GJ    - a measurement of ZERO
    //     day 2  staffed but IDLE, 0 GJ    - a measurement of ZERO
    //     day 3  flow UNKNOWN              - covered, measured nothing
    // The right average is 30 / 3 = 10: the zeros DILUTE it and the unknown
    // day does not. Every wrong rule lands elsewhere - 30 would mean the zeros
    // were dropped as if idle were "no data", 15 that they left the divisor,
    // 7.5 that the unknown day was averaged in as a fabricated zero.
    memset(&ring, 0, sizeof(ring));
    for (long long ordinal = 0; ordinal <= 199; ++ordinal)
    {
        if (ordinal >= 40 && ordinal <= 47) continue;   // genuinely absent days
        memset(&day, 0, sizeof(day));
        day.year = 0;
        day.day = (int)ordinal;
        if (ordinal >= 100 && ordinal <= 103)
        {
            // A whole bucket of covered-but-unmeasured days: every flag down.
        }
        else if (ordinal == 3)
        {
            // Unknown flow: the flag is down, whatever junk sits in the value.
            day.generatedGJ = 999.0;
        }
        else
        {
            day.generatedValid = 1;
            day.generatedGJ = ordinal == 0 ? 30.0
                            : (ordinal == 1 || ordinal == 2) ? 0.0 : 8.0;
        }
        HeatSpanRingAdd(&ring, &day);
    }
    if (ring.bucketWidth != 4) return false;
    if (ring.durableStartOrdinal != 0 || ring.durableEndOrdinal != 199) return false;
    const HeatSpanBucket* mixed = NULL;
    for (int slot = 0; slot < ring.count; ++slot)
        if (ring.buckets[slot].bucket == 0) { mixed = &ring.buckets[slot]; break; }
    if (!mixed || mixed->observedDays != 4 ||
        mixed->values[HEAT_SPAN_GENERATED].observations != 3) return false;
    if (!HeatSpanRingValue(mixed, HEAT_SPAN_GENERATED, &quantity, NULL) ||
        quantity != 10.0) return false;
    // Absent days stay absent: no bucket exists for days 40..47, and nothing
    // invented zeros to fill the hole the pre-idle-as-zero archive really has.
    for (int slot = 0; slot < ring.count; ++slot)
        if (ring.buckets[slot].bucket == 10 || ring.buckets[slot].bucket == 11)
            return false;
    // Covered-but-unmeasured stays a third thing: the bucket for days 100..103
    // EXISTS (we were watching) but yields no value for any metric (we measured
    // nothing) - neither absent nor zero.
    const HeatSpanBucket* unmeasured = NULL;
    for (int slot = 0; slot < ring.count; ++slot)
        if (ring.buckets[slot].bucket == 25) { unmeasured = &ring.buckets[slot]; break; }
    if (!unmeasured || unmeasured->observedDays != 4) return false;
    for (int metric = 0; metric < HEAT_SPAN_METRICS; ++metric)
        if (HeatSpanRingValue(unmeasured, metric, &quantity, &capacity)) return false;

    // A day already folded in cannot be folded in twice, and a day out of order
    // is refused rather than rewriting a bucket it cannot un-merge.
    const HeatSpanBucket* stale = NULL;
    for (int slot = 0; slot < ring.count; ++slot)
        if (ring.buckets[slot].bucket == 150 / 4) { stale = &ring.buckets[slot]; break; }
    if (!stale) return false;
    int beforeCount = ring.count;
    int beforeDays = ring.buckets[ring.count - 1].observedDays;
    double beforeTotal = ring.buckets[ring.count - 1].values[HEAT_SPAN_GENERATED].quantityTotal;
    int beforeStaleDays = stale->observedDays;
    double beforeStaleTotal = stale->values[HEAT_SPAN_GENERATED].quantityTotal;
    memset(&day, 0, sizeof(day));
    day.year = 0;
    day.day = 199;
    day.generatedValid = 1;
    day.generatedGJ = 5000.0;
    HeatSpanRingAdd(&ring, &day);
    day.day = 150;
    HeatSpanRingAdd(&ring, &day);
    if (ring.count != beforeCount ||
        ring.buckets[ring.count - 1].observedDays != beforeDays ||
        ring.buckets[ring.count - 1].values[HEAT_SPAN_GENERATED].quantityTotal != beforeTotal ||
        stale->observedDays != beforeStaleDays ||
        stale->values[HEAT_SPAN_GENERATED].quantityTotal != beforeStaleTotal)
        return false;
    return true;
}

// A day whose non-flow components are all well formed, so BuildRenderDay's
// verdict turns purely on the flow fields the tests below vary.
static void SeedSelfTestBucket(Bucket* bucket, double exposure, unsigned intervals)
{
    memset(bucket, 0, sizeof(*bucket));
    bucket->year = 5;
    bucket->day = 200;
    bucket->intervals = intervals;
    bucket->stateValid = 1;
    bucket->stateWeight = exposure;
    bucket->stockWeight = exposure;
    bucket->workersWeighted = 6.0 * exposure;
    bucket->workersMaxWeighted = 10.0 * exposure;
    bucket->factorWeighted = 0.5 * exposure;
    bucket->stockWeighted = 78.0 * exposure;
    bucket->capacityWeighted = 80.0 * exposure;
}

bool HeatHistorySelfTest(void)
{
    if (!HistoryPersistenceProjectionSelfTest()) return false;
    if (!PersistenceReady(1, 1) || PersistenceReady(0, 1) || PersistenceReady(1, 0))
        return false;
    StoredDay firstDay = {};
    firstDay.render.year = 1;
    firstDay.render.day = 1;
    firstDay.render.partial = 1;
    if (!IsPreviousCalendarDay(&firstDay, 367)) return false;
    double raw = 10500.0;
    double gj = raw * 0.02;
    double fuel = 8.4;
    if (!Finite(gj) || fabs(gj - 210.0) >= 1e-9 ||
        fabs((raw / fuel) - 1250.0) >= 1e-9 || HEAT_HISTORY_RENDER_DAYS < 63) return false;

    // A heating plant in July genuinely produces nothing, and "nothing" is a
    // measurement. Exactly one of the five missing causes may be read that way.
    HeatAcceptedSample sample = {};
    sample.hookInstalled = 1;
    if (ClassifyMissingTransaction(0, &sample) != HEAT_MISSING_HOOK_DOWN ||
        ClassifyMissingTransaction(1, NULL) != HEAT_MISSING_HOOK_DOWN) return false;
    sample.hookInstalled = 0;
    if (ClassifyMissingTransaction(1, &sample) != HEAT_MISSING_HOOK_DOWN) return false;
    sample.hookInstalled = 1;
    if (ClassifyMissingTransaction(1, &sample) != HEAT_MISSING_NO_RECORD) return false;
    // The same absence proves nothing when the capture ran out of room.
    sample.frameIncomplete = 1;
    if (ClassifyMissingTransaction(1, &sample) != HEAT_MISSING_NOT_CAPTURED) return false;
    sample.frameRecordFound = 1;
    if (ClassifyMissingTransaction(1, &sample) != HEAT_MISSING_RECORD_EMPTY) return false;
    sample.totalApplyCount = 3;
    if (ClassifyMissingTransaction(1, &sample) != HEAT_MISSING_CALLSITE2_ONLY) return false;
    sample.observed = 1;
    sample.applyCount = 3;
    if (ClassifyMissingTransaction(1, &sample) != HEAT_MISSING_NONE) return false;
    sample.applyCount = 0;
    if (ClassifyMissingTransaction(1, &sample) != HEAT_MISSING_CALLSITE2_ONLY) return false;

    // Idle, and only idle, becomes a zero -- and only while call site 2 has
    // never been seen. Once it has, an absent record stops being evidence.
    if (!MissingCauseIsMeasuredZero(HEAT_MISSING_NO_RECORD, 0) ||
        MissingCauseIsMeasuredZero(HEAT_MISSING_NO_RECORD, 1) ||
        MissingCauseIsMeasuredZero(HEAT_MISSING_NONE, 0) ||
        MissingCauseIsMeasuredZero(HEAT_MISSING_HOOK_DOWN, 0) ||
        MissingCauseIsMeasuredZero(HEAT_MISSING_CALLSITE2_ONLY, 0) ||
        MissingCauseIsMeasuredZero(HEAT_MISSING_RECORD_EMPTY, 0) ||
        MissingCauseIsMeasuredZero(HEAT_MISSING_NOT_CAPTURED, 0)) return false;

    // An entirely idle day renders as a real zero rather than disappearing.
    // Flipping flowInvalid back on is the old behaviour, and it must still
    // discard the day -- that is the fallback the canary drops us into.
    double savedDisplayFactor = g_config.heatGJDisplayFactor;
    g_config.heatGJDisplayFactor = 0.02;
    Bucket idleBucket;
    SeedSelfTestBucket(&idleBucket, 1.0, 4);
    idleBucket.idleIntervals = idleBucket.intervals;
    idleBucket.generatedValid = idleBucket.fuelConsumedValid = 1;
    Bucket discardedBucket = idleBucket;
    discardedBucket.flowInvalid = 1;
    HeatRenderDay idleDay = {}, discardedDay = {};
    bool idleComplete = BuildRenderDay(&idleBucket, &idleDay);
    bool discardedComplete = BuildRenderDay(&discardedBucket, &discardedDay);
    g_config.heatGJDisplayFactor = savedDisplayFactor;
    if (!idleComplete || !idleDay.generatedValid || !idleDay.fuelConsumedValid ||
        idleDay.generatedGJ != 0.0 || idleDay.fuelConsumed != 0.0 ||
        idleBucket.idleIntervals > idleBucket.intervals) return false;
    if (discardedComplete || discardedDay.generatedValid ||
        discardedDay.fuelConsumedValid) return false;

    // A SHOULDER-SEASON DAY needs no code of its own, and this is the assertion
    // that says so. It is just a day with some idle ticks and some productive
    // ones: the numerator sums over the productive ticks, the denominator over
    // all of them, and the daily mean falls out of the path idle-as-zero
    // already opened. What used to happen instead is `poisoned` below -- ONE
    // benign idle tick set flowInvalid and condemned the whole day, taking the
    // measured productive ticks into the bin with it. That is the bug: a
    // validity flag that only ever latches toward invalid, over a unit far
    // larger than the observation that set it.
    double savedFactorShoulder = g_config.heatGJDisplayFactor;
    g_config.heatGJDisplayFactor = 0.02;
    Bucket shoulder;
    SeedSelfTestBucket(&shoulder, 2.0, 8);   // 8 ticks at 0.25 exposure each
    shoulder.idleIntervals = 5;              // 5 idle, 3 productive
    shoulder.generatedRaw = 3000.0;          // contributed by the productive 3
    shoulder.fuelConsumed = 3.6;
    shoulder.generatedValid = shoulder.fuelConsumedValid = 1;
    Bucket poisoned = shoulder;
    poisoned.flowInvalid = 1;
    // Same production spread over twice the exposure: the mean must HALVE. Idle
    // ticks have to DILUTE the average, not be skipped -- skipping them would
    // report a summer-idling plant at its winter output.
    Bucket diluted;
    SeedSelfTestBucket(&diluted, 4.0, 16);
    diluted.idleIntervals = 13;
    diluted.generatedRaw = 3000.0;
    diluted.fuelConsumed = 3.6;
    diluted.generatedValid = diluted.fuelConsumedValid = 1;
    HeatRenderDay shoulderDay = {}, poisonedDay = {}, dilutedDay = {};
    bool shoulderComplete = BuildRenderDay(&shoulder, &shoulderDay);
    bool poisonedComplete = BuildRenderDay(&poisoned, &poisonedDay);
    bool dilutedComplete = BuildRenderDay(&diluted, &dilutedDay);
    g_config.heatGJDisplayFactor = savedFactorShoulder;
    if (!shoulderComplete || !shoulderDay.generatedValid ||
        !shoulderDay.fuelConsumedValid ||
        fabs(shoulderDay.generatedGJ - 30.0) >= 1e-9 ||
        fabs(shoulderDay.fuelConsumed - 1.8) >= 1e-9 ||
        shoulder.idleIntervals >= shoulder.intervals) return false;
    if (poisonedComplete || poisonedDay.generatedValid ||
        poisonedDay.fuelConsumedValid) return false;
    if (!dilutedComplete || fabs(dilutedDay.generatedGJ - 15.0) >= 1e-9 ||
        fabs(dilutedDay.fuelConsumed - 0.9) >= 1e-9) return false;
    unsigned long long production = 0x1122334455667788ULL;
    unsigned long long consumption = 0x8877665544332211ULL;
    unsigned long long signature = HeatSignature("heating_plant", "heat", "coal",
                                                 production, consumption);
    Series exact = {};
    exact.serial = 58; exact.qx = 400; exact.qz = -20; exact.signature = signature;
    if (!ExactAnchor(&exact, 58, 400, -20, signature) ||
        ExactAnchor(&exact, 58, 401, -20, signature) ||
        ExactAnchor(&exact, 58, 400, -21, signature) ||
        ExactAnchor(&exact, 58, 400, -20,
                    HeatSignature("heating_plant", "heat", "oil", production, consumption)))
        return false;
    HistoryPersistenceIdentity identity = {};
    identity.logicalId = identity.generation = 1;
    identity.serializationIndex = exact.serial;
    identity.quantizedX = exact.qx;
    identity.quantizedZ = exact.qz;
    identity.signature = signature;
    if (!EncodeIdentityDefinition("heating_plant", "heat", "coal", production, consumption,
                                  identity.definition, sizeof(identity.definition)) ||
        !ValidateHeatIdentity(&identity, NULL)) return false;
    ++identity.signature;
    if (ValidateHeatIdentity(&identity, NULL)) return false;

    // An idle plant is normal play and must not condemn the session, however
    // many idle ticks pile up. Everything else stays zero-tolerance.
    HeatHistoryHealth health = {};
    health.hookInstalled = 1;
    health.archiveHealthy = 1;
    if (HeatHistoryHealthFailed(&health) || !HeatHistoryHealthFailed(NULL)) return false;
    health.missingNoRecord = 5000;
    health.missingTransactions = 5000;
    health.idleZeroIntervals = 4800;
    if (HeatHistoryHealthFailed(&health)) return false;
    for (int probe = 0; probe < 14; ++probe)
    {
        HeatHistoryHealth failing = health;
        switch (probe)
        {
        case 0: failing.missingHookDown = 1; break;
        case 1: failing.missingCallsite2Only = 1; break;
        case 2: failing.missingRecordEmpty = 1; break;
        case 3: failing.incompleteTransactions = 1; break;
        case 4: failing.incompleteWalks = 1; break;
        case 5: failing.invalidSamples = 1; break;
        case 6: failing.overflows = 1; break;
        case 7: failing.renderFaults = 1; break;
        case 8: failing.droppedRows = 1; break;
        case 9: failing.ioErrors = 1; break;
        case 10: failing.archiveHealthy = 0; break;
        case 11: failing.hookInstalled = 0; break;
        case 12: failing.missingNotCaptured = 1; break;
        default: failing.canaryTripped = 1; break;
        }
        if (!HeatHistoryHealthFailed(&failing)) return false;
    }

    HistoryPersistenceRow row = {};
    row.logicalId = row.generation = row.year = 1;
    row.day = 2;
    row.samples = 8;
    row.complete = 1;
    row.resourceCount = HEAT_METRIC_COUNT;
    row.weight = row.completeScanWeight = 1.0;
    strcpy_s(row.epoch, sizeof(row.epoch), "E1");
    strcpy_s(row.definition, sizeof(row.definition), "heating_plant");
    SetMetric(&row.resources[0], "generated_gj_per_workday", STATS_UNIT_HEAT, 210.0, 0.0, 1.0);
    SetMetric(&row.resources[1], "fuel_per_workday", STATS_UNIT_MASS, 8.4, 0.0, 1.0);
    SetMetric(&row.resources[2], "fuel_stock", STATS_UNIT_MASS, 20.0, 50.0, 1.0);
    SetMetric(&row.resources[3], "staffing", STATS_UNIT_COUNT, 12.0, 20.0, 1.0);
    SetMetric(&row.resources[4], "factor", STATS_UNIT_UNKNOWN, 0.75, 1.0, 1.0);
    char line[4096] = {};
    size_t length = 0;
    HistoryPersistenceRow parsed = {};
    HistoryPersistenceLane lane = HeatPersistenceLane();
    ArchivedRow archived = {};
    if (!HistoryPersistenceFormatSchema1Row(&lane, &row, line, sizeof(line), &length) ||
        !HistoryPersistenceParseSchema1Row(&lane, line, length, &parsed) ||
        !BuildArchivedRow(&parsed, &archived) || archived.generatedGJ != 210.0 ||
        archived.fuelConsumed != 8.4 || archived.fuelStock != 20.0 ||
        archived.fuelCapacity != 50.0 || archived.workers != 12.0 ||
        archived.workersMax != 20.0 || archived.factor != 0.75) return false;
    parsed.partial = 1;
    if (BuildArchivedRow(&parsed, &archived)) return false;
    parsed.partial = 0;
    HistoryPersistenceRow malformed = parsed;
    malformed.resources[2].quantity = malformed.resources[2].capacity + 1.0;
    if (BuildArchivedRow(&malformed, &archived)) return false;
    malformed = parsed;
    malformed.resources[3].capacity = -1.0;
    if (BuildArchivedRow(&malformed, &archived)) return false;
    strcpy_s(parsed.resources[4].name, sizeof(parsed.resources[4].name), "unexpected");
    if (BuildArchivedRow(&parsed, &archived)) return false;

    // A verified zero has to survive the archive round trip, or the recovered
    // summer would render this session and vanish on the next load. No schema
    // change was needed for this; assert that, do not assume it.
    HistoryPersistenceRow zeroRow = row;
    SetMetric(&zeroRow.resources[0], "generated_gj_per_workday", STATS_UNIT_HEAT, 0.0, 0.0, 1.0);
    SetMetric(&zeroRow.resources[1], "fuel_per_workday", STATS_UNIT_MASS, 0.0, 0.0, 1.0);
    zeroRow.resources[3].capacity = 0.0; // reduced target, people still present
    char zeroLine[4096] = {};
    size_t zeroLength = 0;
    HistoryPersistenceRow zeroParsed = {};
    ArchivedRow zeroArchived = {};
    if (!HistoryPersistenceFormatSchema1Row(&lane, &zeroRow, zeroLine, sizeof(zeroLine),
                                            &zeroLength) ||
        !HistoryPersistenceParseSchema1Row(&lane, zeroLine, zeroLength, &zeroParsed) ||
        !BuildArchivedRow(&zeroParsed, &zeroArchived) ||
        zeroArchived.generatedGJ != 0.0 || zeroArchived.fuelConsumed != 0.0 ||
        zeroArchived.workers != 12.0 || zeroArchived.workersMax != 0.0) return false;

    Series ring = {};
    StoredDay day = {};
    day.render.year = 9;
    day.render.day = 100;
    strcpy_s(day.epoch, sizeof(day.epoch), "E01");
    PushDay(&ring, &day);
    strcpy_s(day.epoch, sizeof(day.epoch), "E02");
    PushDay(&ring, &day);
    if (ring.dayCount != 2 || strcmp(ring.days[0].epoch, "E01") != 0 ||
        strcmp(ring.days[1].epoch, "E02") != 0) return false;
    memset(&ring, 0, sizeof(ring));
    for (int value = HEAT_HISTORY_RENDER_DAYS + 8; value >= 1; --value)
    {
        day.render.year = 1;
        day.render.day = value;
        _snprintf_s(day.epoch, sizeof(day.epoch), _TRUNCATE,
                    value & 1 ? "900-100-%d" : "100-900-%d", value);
        PushDay(&ring, &day);
        PushDay(&ring, &day);
    }
    StoredDay rollback = day;
    rollback.render.year = 0;
    rollback.render.day = 0;
    strcpy_s(rollback.epoch, sizeof(rollback.epoch), "999-999-41");
    PushDay(&ring, &rollback);
    return ring.dayCount == HEAT_HISTORY_RENDER_DAYS &&
           ring.days[0].render.day == 9 &&
           ring.days[HEAT_HISTORY_RENDER_DAYS - 1].render.day == HEAT_HISTORY_RENDER_DAYS + 8;
}
