// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// See water_history.h. Three threads touch this file: the simulation thread collects, the
// reporter thread owns the disk, the render thread copies what is published. They meet in
// sequence-counted mailboxes and single-producer rings, as in heat_history.cpp.
#include "water_history.h"
#include "history_tail.h"
#include "history_persistence.h"
#include "stats_render.h"
#include "tsm_abi.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "history_reporter.h"
#include "stats_history_index.h"
#include "stats_sample_range.h"
#include "stats_crew.h"
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

namespace
{
// Dispatches a plant must go unseen before its slot may be used for another.
#define WATER_STALE_TICKS 30
#define WATER_ROW_RING_CAPACITY (2 * WATER_HISTORY_MAX_BUILDINGS)
#define WATER_IDENTITY_EVENT_CAPACITY (2 * WATER_HISTORY_MAX_BUILDINGS)
#define WATER_ARCHIVE_ROW_CAPACITY (WATER_HISTORY_MAX_BUILDINGS * WATER_HISTORY_RENDER_DAYS)

struct Bucket
{
    int ordinal;
    int year;
    int day;
    int partial;
    int invalid; // a tick of this day could not be read
    unsigned intervals;
    double weight;
    double rateWeighted;
    double workersWeighted;
    double neededWeighted;
    double productivityWeighted;
    char epoch[WATER_HISTORY_EPOCH_CAPACITY];
};

struct StoredDay
{
    WaterRenderDay render;
    char epoch[WATER_HISTORY_EPOCH_CAPACITY];
};

struct Sample
{
    int treatmentKind;
    int serial;
    int qx;
    int qz;
    unsigned long long signature;
    double rate;
    double workers;
    double workersNeeded;
    double productivity;
    char definition[WATER_HISTORY_DEFINITION_CAPACITY];
};

struct Series
{
    int used;
    int seen;
    int gone; // left this world; the slot is free for another plant
    int missed;
    void* building;
    long long loadState;
    int logicalId;
    int generation;
    int replacedLogicalId;
    int identityQueued;
    int treatmentKind;
    int serial;
    int qx;
    int qz;
    unsigned long long signature;
    char definition[WATER_HISTORY_DEFINITION_CAPACITY];
    void* heldDescriptor;
    Sample held;
    WaterRenderBuilding* published;
    int bucketOpen;
    Bucket bucket;
    int dayCount;
    StoredDay days[WATER_HISTORY_RENDER_DAYS];
    HeatSpanRing span;
};

struct RowSlot { volatile LONG ready; HistoryPersistenceRow row; };
struct IdentityEvent
{
    long long loadState;
    HistoryPersistenceIdentity identity;
    int replacedLogicalId; // the id whose slot this one took, or 0
    char folder[WATER_HISTORY_FOLDER_CAPACITY];
};
struct IdentityEventSlot { volatile LONG ready; IdentityEvent event; };
struct ContextRequest
{
    volatile LONG sequence;
    long long request;
    long long loadState;
    int year;
    int day;
    char folder[WATER_HISTORY_FOLDER_CAPACITY];
};
// Everything the reporter read from disk for one context, handed over in one piece.
struct ArchiveSeed
{
    volatile LONG sequence;
    long long request;
    int identityCount;
    int nextLogicalId;
    HistoryPersistenceIdentity identities[WATER_HISTORY_MAX_BUILDINGS];
    HeatSpanRing spans[WATER_HISTORY_MAX_BUILDINGS]; // beside `identities`
    int rowCount;
    struct Row { int logicalId; int generation; StoredDay day; } rows[WATER_ARCHIVE_ROW_CAPACITY];
};
struct ReporterState
{
    long long request;
    long long loadState;
    char folder[WATER_HISTORY_FOLDER_CAPACITY];
    int identityCount;
    int nextLogicalId;
    HistoryPersistenceIdentity identities[WATER_HISTORY_MAX_BUILDINGS];
    HistoryPersistenceArchiveReader archive;
    int archiveLoading;
    int sidecarDirty; // the table on disk is older than `identities`
    int contextResolved;
    HistoryPersistenceProjection projection;
};

const TsmHost* g_host;
WaterHistoryConfig g_config;
void* g_nativeWater;
void* g_nativeUsageWater;

// Simulation thread.
WaterDispatchContext g_context;
volatile LONG g_open; // written here, read by the health line of another thread
Series g_series[WATER_HISTORY_MAX_BUILDINGS];
static StatsHistoryIndex<WATER_HISTORY_MAX_BUILDINGS,
    StatsTrackedIndex<WATER_HISTORY_MAX_BUILDINGS, STATS_TRACK_WATER>> g_byAddress;
static StatsHistoryIndex<WATER_HISTORY_MAX_BUILDINGS> g_byPosition;
static StatsIndex<WATER_HISTORY_MAX_BUILDINGS> g_publishedIndex;
static int g_firstUnused, g_firstGone;

static void ResetSeries()
{
    g_byAddress.clear();
    g_byPosition.clear();
    g_firstUnused = 0;
    g_firstGone = WATER_HISTORY_MAX_BUILDINGS;
    memset(g_series, 0, sizeof(g_series));
}
// Type changes apply only to buildings already tracked on the preceding walk.
StatsIndex<WATER_HISTORY_MAX_BUILDINGS> g_tracked;
int g_nextLogicalId;
long long g_activeLoadState;
char g_activeFolder[WATER_HISTORY_FOLDER_CAPACITY];
char g_activeEpoch[WATER_HISTORY_EPOCH_CAPACITY];
int g_dateValid, g_dateYear, g_dateDay, g_pendingGap;
int g_incompleteOrdinal; // a day during which a dispatch could not be sampled
int g_overflowLogged;
int g_unidentified;      // a plant could not be read this tick, and it is not known which
long long g_nextContextRequest, g_adoptedRequest;

// Published to the render thread.
volatile LONG g_publishSequence;
WaterRenderBuilding g_published[WATER_HISTORY_MAX_BUILDINGS];
int g_publishedCount;

// Between the simulation and the reporter thread.
RowSlot g_rows[WATER_ROW_RING_CAPACITY];
volatile LONG g_rowWrite, g_rowRead;
IdentityEventSlot g_identityEvents[WATER_IDENTITY_EVENT_CAPACITY];
volatile LONG g_identityEventWrite, g_identityEventRead;
ContextRequest g_contextRequest;
ArchiveSeed g_seed;

// Reporter thread.
ReporterState g_reporter;
ULONGLONG g_adoptRetryAt;
long long g_adoptRetryRequest;

volatile LONG g_ready, g_archiveHealthy, g_live;
volatile LONG64 g_invalidSamples, g_overflows, g_droppedRows, g_ioErrors, g_renderFaults;

static_assert((WATER_ROW_RING_CAPACITY & (WATER_ROW_RING_CAPACITY - 1)) == 0 &&
              (WATER_IDENTITY_EVENT_CAPACITY & (WATER_IDENTITY_EVENT_CAPACITY - 1)) == 0,
              "water rings must be powers of two");
static_assert(WATER_HISTORY_MAX_BUILDINGS <= WATER_IDENTITY_EVENT_CAPACITY,
              "one dispatch can announce every plant at once");

bool FiniteNonnegative(double value) { return _finite(value) != 0 && value >= 0.0; }

bool CopyFixed(const char* source, char* destination, size_t capacity)
{
    if (!source || !destination || capacity < 2) return false;
    size_t length = strnlen_s(source, capacity);
    if (!length || length >= capacity) return false;
    memcpy(destination, source, length + 1);
    return true;
}

void ArchiveFailed(volatile LONG64* counter)
{
    InterlockedExchange(&g_archiveHealthy, 0);
    InterlockedIncrement64(counter);
}

// --- Identity ----------------------------------------------------------------------------

unsigned long long HashBytes(unsigned long long hash, const void* data, size_t size)
{
    const unsigned char* bytes = (const unsigned char*)data;
    for (size_t i = 0; i < size; ++i) { hash ^= bytes[i]; hash *= 1099511628211ULL; }
    return hash;
}

unsigned long long WaterSignature(const char* definition, int treatmentKind)
{
    static const char prefix[] = "WATER_TREATMENT\0V1";
    unsigned long long hash = HashBytes(1469598103934665603ULL, prefix, sizeof(prefix));
    hash = HashBytes(hash, &treatmentKind, sizeof(treatmentKind));
    return HashBytes(hash, definition, strlen(definition) + 1);
}

// The table keeps the kind beside the name, so a row can be told to be a water or a sewage
// plant's without trusting the row.
bool EncodeIdentityDefinition(const char* definition, int kind, char* out, size_t capacity)
{
    return _snprintf_s(out, capacity, _TRUNCATE, "%s\n%d", definition, kind) >= 0;
}

bool DecodeIdentityDefinition(const char* encoded, char* definition, size_t capacity, int* kind)
{
    const char* separator = strchr(encoded, '\n');
    size_t length = separator ? (size_t)(separator - encoded) : 0;
    if (!length || length >= capacity) return false;
    if (strcmp(separator + 1, "97") == 0) *kind = WATER_TREATMENT_TYPE_97;
    else if (strcmp(separator + 1, "98") == 0) *kind = WATER_TREATMENT_TYPE_98;
    else return false;
    memcpy(definition, encoded, length);
    definition[length] = 0;
    return true;
}

bool ValidateIdentity(const HistoryPersistenceIdentity* identity, void*)
{
    char definition[WATER_HISTORY_DEFINITION_CAPACITY];
    int kind = 0;
    return DecodeIdentityDefinition(identity->definition, definition, sizeof(definition), &kind) &&
           identity->signature == WaterSignature(definition, kind);
}

// --- Rows --------------------------------------------------------------------------------

struct MetricFormat { const char* name; int unit; };
const MetricFormat kMetricFormat[WATER_METRICS] = {
    { "processing_rate_m3_day", STATS_UNIT_VOLUME },
    { "staffing", STATS_UNIT_COUNT },
    { "productivity", STATS_UNIT_UNKNOWN },
};

bool ReadRow(const HistoryPersistenceRow* row, StoredDay* day)
{
    if (!row || row->resourceCount != WATER_METRICS || row->partial || !row->complete) return false;
    for (int i = 0; i < WATER_METRICS; ++i)
        if (strcmp(row->resources[i].name, kMetricFormat[i].name) != 0 ||
            row->resources[i].unitKind != kMetricFormat[i].unit ||
            !FiniteNonnegative(row->resources[i].quantity) ||
            !FiniteNonnegative(row->resources[i].capacity)) return false;
    if (row->resources[WATER_METRIC_RATE].capacity != 0.0 ||
        row->resources[WATER_METRIC_PRODUCTIVITY].capacity != 1.0) return false;
    memset(day, 0, sizeof(*day));
    day->render.year = row->year;
    day->render.day = row->day;
    day->render.workdays = row->weight;
    day->render.rateM3PerDay = row->resources[WATER_METRIC_RATE].quantity;
    day->render.workers = row->resources[WATER_METRIC_WORKERS].quantity;
    day->render.workersNeeded = row->resources[WATER_METRIC_WORKERS].capacity;
    day->render.productivity = row->resources[WATER_METRIC_PRODUCTIVITY].quantity;
    day->render.rateValid = day->render.staffingValid = day->render.productivityValid = 1;
    return CopyFixed(row->epoch, day->epoch, sizeof(day->epoch));
}

void SetMetric(HistoryPersistenceRow* row, int metric, double quantity, double capacity)
{
    HistoryPersistenceMetric* target = &row->resources[metric];
    memset(target, 0, sizeof(*target));
    CopyFixed(kMetricFormat[metric].name, target->name, sizeof(target->name));
    target->key = HashBytes(1469598103934665603ULL, target->name, strlen(target->name));
    target->unitKind = kMetricFormat[metric].unit;
    target->quantity = quantity;
    target->capacity = capacity;
    target->presentWeight = row->weight;
}

void FillMetrics(HistoryPersistenceRow* row, const WaterRenderDay* day)
{
    row->resourceCount = WATER_METRICS;
    SetMetric(row, WATER_METRIC_RATE, day->rateM3PerDay, 0.0);
    SetMetric(row, WATER_METRIC_WORKERS, day->workers, day->workersNeeded);
    SetMetric(row, WATER_METRIC_PRODUCTIVITY, day->productivity, 1.0);
}

bool ValidateRow(const HistoryPersistenceRow* row)
{
    StoredDay unused;
    return ReadRow(row, &unused);
}

HistoryPersistenceLane WaterLane(void)
{
    HistoryPersistenceLane lane = {};
    lane.baseDir = g_host ? g_host->baseDir : NULL;
    lane.directory = "water";
    lane.kind = "water";
    lane.idPrefix = "W";
    lane.lineagePrefix = "__water_lineage_";
    lane.lineageMagic = "WATRLINE1\n";
    lane.ownerMagic = "WATROWN1\n";
    // The probe that preceded this lane wrote "WATRID1" tables with another layout. One of
    // those is set aside like any table that does not validate, and its rows stay on disk.
    lane.identityMagic = "WATRID2";
    lane.minimumUnitKind = STATS_UNIT_UNKNOWN;
    lane.maximumUnitKind = STATS_UNIT_COUNT;
    lane.validateIdentity = ValidateIdentity;
    lane.validateRow = ValidateRow;
    lane.loadState = g_reporter.loadState;
    return lane;
}

// --- Days --------------------------------------------------------------------------------

void WaterSpanDay(const WaterRenderDay* day, HeatRenderDay* out)
{
    memset(out, 0, sizeof(*out));
    out->year = day->year;
    out->day = day->day;
    out->generatedGJ = day->rateM3PerDay;
    out->generatedValid = day->rateValid;
    out->workers = day->workers;
    out->workersMax = day->workersNeeded;
    out->staffingValid = day->staffingValid;
    out->factor = day->productivity;
    out->factorValid = day->productivityValid;
}

void AddToSpan(HeatSpanRing* ring, const WaterRenderDay* day)
{
    HeatRenderDay converted;
    WaterSpanDay(day, &converted);
    HeatSpanRingAdd(ring, &converted);
}

// A day is shown when every tick of it was read; otherwise its values are not known.
bool BuildRenderDay(const Bucket* bucket, WaterRenderDay* day)
{
    memset(day, 0, sizeof(*day));
    day->year = bucket->year;
    day->day = bucket->day;
    day->partial = bucket->partial || bucket->invalid;
    if (day->partial || !bucket->intervals || !(bucket->weight > 0.0) || !_finite(bucket->weight))
        return false;
    day->workdays = bucket->weight;
    day->rateM3PerDay = bucket->rateWeighted / bucket->weight;
    day->workers = bucket->workersWeighted / bucket->weight;
    day->workersNeeded = bucket->neededWeighted / bucket->weight;
    day->productivity = bucket->productivityWeighted / bucket->weight;
    day->rateValid = FiniteNonnegative(day->rateM3PerDay) ? 1 : 0;
    day->staffingValid = FiniteNonnegative(day->workers) &&
                         FiniteNonnegative(day->workersNeeded) ? 1 : 0;
    day->productivityValid = FiniteNonnegative(day->productivity) ? 1 : 0;
    return day->rateValid && day->staffingValid && day->productivityValid;
}

void AddInterval(Bucket* bucket, const Sample* sample, double weight)
{
    ++bucket->intervals;
    bucket->weight += weight;
    bucket->rateWeighted += sample->rate * weight;
    bucket->workersWeighted += sample->workers * weight;
    bucket->neededWeighted += sample->workersNeeded * weight;
    bucket->productivityWeighted += sample->productivity * weight;
}

int CompareDays(const StoredDay* left, const StoredDay* right)
{
    if (left->render.year != right->render.year) return left->render.year < right->render.year ? -1 : 1;
    if (left->render.day != right->render.day) return left->render.day < right->render.day ? -1 : 1;
    return strcmp(left->epoch, right->epoch);
}

// Keeps the newest `capacity` days in order; the same day of the same session replaces itself.
void InsertDay(StoredDay* days, int* count, int capacity, const StoredDay* day)
{
    int insert = 0;
    while (insert < *count && CompareDays(&days[insert], day) < 0) ++insert;
    if (insert < *count && CompareDays(&days[insert], day) == 0) { days[insert] = *day; return; }
    if (*count == capacity)
    {
        if (!insert) return;
        memmove(days, days + 1, sizeof(days[0]) * (size_t)(capacity - 1));
        --*count;
        --insert;
    }
    memmove(days + insert + 1, days + insert, sizeof(days[0]) * (size_t)(*count - insert));
    days[insert] = *day;
    ++*count;
}

bool PushRow(const HistoryPersistenceRow* row)
{
    LONG write = g_rowWrite;
    LONG read = InterlockedCompareExchange(&g_rowRead, 0, 0);
    RowSlot* slot = &g_rows[write & (WATER_ROW_RING_CAPACITY - 1)];
    if ((unsigned)(write - read) >= WATER_ROW_RING_CAPACITY ||
        InterlockedCompareExchange(&slot->ready, 0, 0))
    {
        ArchiveFailed(&g_droppedRows);
        return false;
    }
    slot->row = *row;
    MemoryBarrier();
    InterlockedExchange(&slot->ready, 1);
    InterlockedExchange(&g_rowWrite, write + 1);
    return true;
}

void CloseBucket(Series* series, bool forcePartial)
{
    if (!series->bucketOpen) return;
    Bucket* bucket = &series->bucket;
    if (forcePartial) bucket->partial = 1;
    StoredDay day = {};
    bool complete = BuildRenderDay(bucket, &day.render);
    CopyFixed(bucket->epoch, day.epoch, sizeof(day.epoch));
    InsertDay(series->days, &series->dayCount, WATER_HISTORY_RENDER_DAYS, &day);
    AddToSpan(&series->span, &day.render);
    series->published = NULL;
    if (complete)
    {
        static HistoryPersistenceRow row; // 13 KB; simulation thread only
        memset(&row, 0, sizeof(row));
        row.loadState = series->loadState;
        row.logicalId = series->logicalId;
        row.generation = series->generation;
        row.year = bucket->year;
        row.day = bucket->day;
        row.samples = bucket->intervals > INT_MAX ? INT_MAX : (int)bucket->intervals;
        row.complete = 1;
        row.weight = row.completeScanWeight = bucket->weight;
        row.serializationIndex = series->serial;
        row.quantizedX = series->qx;
        row.quantizedZ = series->qz;
        row.signature = series->signature;
        CopyFixed(g_activeFolder, row.folder, sizeof(row.folder));
        CopyFixed(bucket->epoch, row.epoch, sizeof(row.epoch));
        CopyFixed(series->definition, row.definition, sizeof(row.definition));
        FillMetrics(&row, &day.render);
        PushRow(&row);
    }
    memset(bucket, 0, sizeof(*bucket));
    series->bucketOpen = 0;
}

void CloseAll(bool forcePartial)
{
    for (int i = 0; i < WATER_HISTORY_MAX_BUILDINGS; ++i)
        if (g_series[i].used) CloseBucket(&g_series[i], forcePartial);
}

Bucket* OpenBucket(Series* series)
{
    int ordinal = g_context.year * 365 + g_context.day;
    if (series->bucketOpen && series->bucket.ordinal == ordinal) return &series->bucket;
    CloseBucket(series, true);
    Bucket* bucket = &series->bucket;
    series->bucketOpen = 1;
    bucket->ordinal = ordinal;
    bucket->year = g_context.year;
    bucket->day = g_context.day;
    CopyFixed(g_activeEpoch, bucket->epoch, sizeof(bucket->epoch));
    // The first day a plant is seen, or seen again, did not start with this tick.
    bucket->partial = 1;
    if (series->dayCount)
    {
        const StoredDay* previous = &series->days[series->dayCount - 1];
        if (strcmp(previous->epoch, g_activeEpoch) == 0 &&
            (long long)previous->render.year * 365 + previous->render.day + 1 == ordinal)
            bucket->partial = 0;
    }
    if (g_incompleteOrdinal == ordinal) bucket->invalid = 1;
    return bucket;
}

// Part of the day the context names went by unsampled, for every plant.
void MarkDispatchIncomplete(void)
{
    if (!g_dateValid) return;
    g_incompleteOrdinal = g_dateYear * 365 + g_dateDay;
    for (int i = 0; i < WATER_HISTORY_MAX_BUILDINGS; ++i)
        if (g_series[i].used && g_series[i].bucketOpen) g_series[i].bucket.invalid = 1;
}

bool PrepareDate(int year, int day)
{
    if (year < 0 || day < 0 || day >= 365)
    {
        CloseAll(true);
        g_dateValid = 0;
        g_pendingGap = 1;
        return false;
    }
    if (g_dateValid && year == g_dateYear && day == g_dateDay) return true;
    if (g_dateValid)
        CloseAll((long long)year * 365 + day != (long long)g_dateYear * 365 + g_dateDay + 1);
    g_dateValid = 1;
    g_dateYear = year;
    g_dateDay = day;
    if (g_pendingGap) g_incompleteOrdinal = year * 365 + day;
    g_pendingGap = 0;
    return true;
}

// --- Reading a plant ----------------------------------------------------------------------

bool ReadName(const unsigned char* source, char* out, size_t capacity)
{
    if (!StatsSampleRange(source, capacity)) return false;
    const unsigned char* end = (const unsigned char*)memchr(source, 0, capacity);
    if (!end || end == source) return false;
    for (const unsigned char* at = source; at < end; ++at)
        if (*at < 32 || *at == '"' || *at == '\\') return false;
    memcpy(out, source, (size_t)(end - source) + 1);
    return true;
}

bool RecipeContains(unsigned char* typeDesc, unsigned offset, const void* expected)
{
    if (!StatsSampleRange(typeDesc + offset, sizeof(void*) * 2)) return false;
    unsigned char* begin = *(unsigned char**)(typeDesc + offset);
    unsigned char* end = *(unsigned char**)(typeDesc + offset + sizeof(void*));
    if (!begin || end <= begin || (size_t)(end - begin) % g_config.recipeEntrySize != 0 ||
        (size_t)(end - begin) / g_config.recipeEntrySize > 16 ||
        !StatsSampleRange(begin, (size_t)(end - begin))) return false;
    for (unsigned char* entry = begin; entry != end; entry += g_config.recipeEntrySize)
        if (*(void**)entry == expected) return true;
    return false;
}

bool ReadWorkers(unsigned char* building, double* out)
{
    if (!StatsSampleRange(building + g_config.workersBeginOffset, sizeof(void*)) ||
        !StatsSampleRange(building + g_config.workersEndOffset, sizeof(void*))) return false;
    ULONG_PTR begin = *(ULONG_PTR*)(building + g_config.workersBeginOffset);
    ULONG_PTR end = *(ULONG_PTR*)(building + g_config.workersEndOffset);
    if (end < begin || (!begin && end) || (end - begin) % sizeof(void*) != 0 ||
        (end - begin) / sizeof(void*) > 4096) return false;
    *out = (double)((end - begin) / sizeof(void*));
    return true;
}

enum ReadResult
{
    READ_FAILED,     // it may be a plant with a history, and this tick of it is unknown
    READ_NOT_A_PLANT, // under construction, or not a treatment plant this lane understands
    READ_DEMOLISHED,
    READ_HELD,
    READ_OK
};

__declspec(noinline) ReadResult ReadPlantFields(void* buildingPointer, void* typeDescriptorPointer, int primaryType,
                     Sample* sample)
{
    memset(sample, 0, sizeof(*sample));
    unsigned char* building = (unsigned char*)buildingPointer;
    unsigned char* typeDesc = (unsigned char*)typeDescriptorPointer;
    if (!building || !typeDesc ||
        !StatsSampleRange(building + g_config.buildingTypeDescOffset, sizeof(void*)) ||
        *(void**)(building + g_config.buildingTypeDescOffset) != typeDesc ||
        !StatsSampleRange(typeDesc + g_config.typeDescTypeOffset, sizeof(int)) ||
        *(int*)(typeDesc + g_config.typeDescTypeOffset) != primaryType ||
        !StatsSampleRange(building + g_config.demolishedOffset, 1) ||
        !StatsSampleRange(building + g_config.completionOffset, sizeof(float))) return READ_FAILED;
    if (*(building + g_config.demolishedOffset)) return READ_DEMOLISHED;
    float completion = *(float*)(building + g_config.completionOffset);
    if (!_finite(completion)) return READ_FAILED;
    if (completion < 0.999f) return READ_NOT_A_PLANT;

    // What the plant is, from its definition alone: the copy of the name inside the
    // building is empty until the republic is first saved. A water plant's recipe makes
    // `water`, a sewage plant's takes `usagewater`, and anything else is not admitted.
    const void* expected = primaryType == WATER_TREATMENT_TYPE_97 ? g_nativeWater : g_nativeUsageWater;
    if (!expected || !ReadName(typeDesc + g_config.typeDescNameOffset, sample->definition,
                               sizeof(sample->definition)) ||
        !StatsSampleRange(building + g_config.serializationIndexOffset, sizeof(int)) ||
        !StatsSampleRange(building + g_config.positionXOffset, sizeof(float)) ||
        !StatsSampleRange(building + g_config.positionZOffset, sizeof(float))) return READ_FAILED;
    if (!RecipeContains(typeDesc, g_config.consumptionRecipesOffset, expected) &&
        !RecipeContains(typeDesc, g_config.productionRecipesOffset, expected)) return READ_NOT_A_PLANT;
    double x = floor(*(float*)(building + g_config.positionXOffset) * 4.0 + 0.5);
    double z = floor(*(float*)(building + g_config.positionZOffset) * 4.0 + 0.5);
    if (!(fabs(x) < INT_MAX) || !(fabs(z) < INT_MAX)) return READ_FAILED;
    sample->treatmentKind = primaryType;
    sample->serial = *(int*)(building + g_config.serializationIndexOffset);
    sample->qx = (int)x;
    sample->qz = (int)z;
    sample->signature = WaterSignature(sample->definition, primaryType);

    if (!StatsSampleRange(building + g_config.processingRateOffset, sizeof(float)) ||
        !StatsSampleRange(building + g_config.productivityOffset, sizeof(float)) ||
        !StatsSampleRange(typeDesc + g_config.workersNeededOffset, sizeof(int)) ||
        !ReadWorkers(building, &sample->workers)) return READ_FAILED;
    sample->rate = *(float*)(building + g_config.processingRateOffset);
    sample->productivity = *(float*)(building + g_config.productivityOffset);
    const int typeMax = *(int*)(typeDesc + g_config.workersNeededOffset);
    if (typeMax < 0 || typeMax > 4096) return READ_FAILED;
    sample->workersNeeded = StatsCrewLayout(g_config.workersBeginOffset, g_config.workersNeededOffset)
        ? StatsEffectiveCrew(building, typeMax) : typeMax;
    // A rate that is not a number is missing, not zero.
    return FiniteNonnegative(sample->rate) && FiniteNonnegative(sample->productivity) ? READ_OK : READ_FAILED;
}

// A range check is not a page probe. Keep the raw reader out of the SEH
// wrapper so even optimized builds protect the call and all nested loads.
__declspec(noinline) ReadResult ReadPlant(void* building, void* type, int primaryType, Sample* sample)
{
    __try { return ReadPlantFields(building, type, primaryType, sample); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return READ_FAILED; }
}

// --- Which plant is which -------------------------------------------------------------------

Series* FindByAddress(void* building)
{
    int i = g_byAddress.find(building);
    return i >= 0 ? &g_series[i] : NULL;
}

void Retire(Series* series)
{
    CloseBucket(series, true);
    int slot = (int)(series - g_series);
    if (slot < g_firstGone) g_firstGone = slot;
    g_byAddress.erase(series->building, slot);
    series->building = NULL;
    series->gone = 1;
}

Series* FindOrClaim(void* building, const Sample* sample)
{
    Series* series = NULL;
    for (int i = g_byPosition.findPosition(sample->qx, sample->qz);
         i >= 0 && !series; i = g_byPosition.next(i))
        if (g_series[i].used && g_series[i].serial == sample->serial &&
            g_series[i].qx == sample->qx && g_series[i].qz == sample->qz &&
            g_series[i].signature == sample->signature) series = &g_series[i];
    // A plant keeps its address while it stands, so whatever else is known by this one left.
    Series* former = FindByAddress(building);
    if (former && former != series) Retire(former);
    if (series && !series->gone && (!series->building || series->building == building))
    {
        if (!series->building) g_byAddress.put(building, (int)(series - g_series));
        series->building = building;
        return series;
    }
    int logicalId = g_nextLogicalId, generation = 1, replacedLogicalId = 0;
    if (series)
    {
        // Rebuilt where another stood. Those days are not this plant's.
        CloseBucket(series, true);
        logicalId = series->logicalId;
        generation = series->generation + 1;
    }
    else
    {
        // Slots stay used until reset. Retirement can move the first
        // reclaimable slot back; filling one moves it forward on demand.
        while (g_firstUnused < WATER_HISTORY_MAX_BUILDINGS && g_series[g_firstUnused].used) ++g_firstUnused;
        if (g_firstUnused < WATER_HISTORY_MAX_BUILDINGS) series = &g_series[g_firstUnused];
        for (int i = g_firstGone; i < WATER_HISTORY_MAX_BUILDINGS && !series; ++i)
        {
            if (g_series[i].gone) series = &g_series[i];
            if (!series) ++g_firstGone;
        }
        // Over the cap this plant goes without a history. No other plant notices.
        if (!series || g_nextLogicalId > HISTORY_PERSISTENCE_MAX_LOGICAL_ID)
        {
            InterlockedIncrement64(&g_overflows);
            if (!g_overflowLogged && g_host->log)
                g_host->log("stats water: a treatment plant is not being tracked (limit %d); the "
                            "plants already tracked are unaffected", WATER_HISTORY_MAX_BUILDINGS);
            g_overflowLogged = 1;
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
    g_byPosition.putPosition(sample->qx, sample->qz, slot);
    memset(series, 0, sizeof(*series));
    series->used = 1;
    series->building = building;
    series->loadState = g_context.loadState;
    series->logicalId = logicalId;
    series->generation = generation;
    series->replacedLogicalId = replacedLogicalId;
    series->treatmentKind = sample->treatmentKind;
    series->serial = sample->serial;
    series->qx = sample->qx;
    series->qz = sample->qz;
    series->signature = sample->signature;
    CopyFixed(sample->definition, series->definition, sizeof(series->definition));
    return series;
}

void PushIdentityEvent(Series* series)
{
    IdentityEvent event = {};
    event.loadState = g_context.loadState;
    event.replacedLogicalId = series->replacedLogicalId;
    event.identity.logicalId = series->logicalId;
    event.identity.generation = series->generation;
    event.identity.serializationIndex = series->serial;
    event.identity.quantizedX = series->qx;
    event.identity.quantizedZ = series->qz;
    event.identity.signature = series->signature;
    LONG write = g_identityEventWrite;
    LONG read = InterlockedCompareExchange(&g_identityEventRead, 0, 0);
    IdentityEventSlot* slot = &g_identityEvents[write & (WATER_IDENTITY_EVENT_CAPACITY - 1)];
    // Not queued is tried again on the next tick.
    if ((unsigned)(write - read) >= WATER_IDENTITY_EVENT_CAPACITY ||
        InterlockedCompareExchange(&slot->ready, 0, 0) ||
        !EncodeIdentityDefinition(series->definition, series->treatmentKind,
                                  event.identity.definition, sizeof(event.identity.definition)) ||
        !CopyFixed(g_activeFolder, event.folder, sizeof(event.folder))) return;
    slot->event = event;
    MemoryBarrier();
    InterlockedExchange(&slot->ready, 1);
    InterlockedExchange(&g_identityEventWrite, write + 1);
    series->identityQueued = 1;
}

void Publish(void)
{
    InterlockedIncrement(&g_publishSequence);
    MemoryBarrier();
    g_publishedIndex.clear();
    g_publishedCount = 0;
    g_tracked.clear();
    for (int i = 0; i < WATER_HISTORY_MAX_BUILDINGS; ++i)
    {
        Series* series = &g_series[i];
        if (!series->used || !series->building) continue;
        g_tracked.put(series->building, i);
        if (!series->seen) { series->published = NULL; continue; }
        if (g_publishedIndex.find(series->building) < 0)
            g_publishedIndex.put(series->building, g_publishedCount);
        WaterRenderBuilding* out = &g_published[g_publishedCount++];
        // Only closed days are visible. Recopy on close or when the list moves.
        if (series->published == out) continue;
        series->published = out;
        out->building = series->building;
        out->loadState = series->loadState;
        out->logicalId = series->logicalId;
        out->generation = series->generation;
        out->treatmentKind = series->treatmentKind;
        _snprintf_s(out->displayId, sizeof(out->displayId), _TRUNCATE, "W%04d", series->logicalId);
        CopyFixed(series->definition, out->definition, sizeof(out->definition));
        out->dayCount = series->dayCount;
        for (int d = 0; d < series->dayCount; ++d) out->days[d] = series->days[d].render;
        out->span = series->span;
    }
    MemoryBarrier();
    InterlockedIncrement(&g_publishSequence);
    InterlockedExchange(&g_live, g_publishedCount);
}

// --- Simulation thread to reporter and back --------------------------------------------------

void RequestContext(const WaterDispatchContext* context)
{
    InterlockedIncrement(&g_contextRequest.sequence);
    MemoryBarrier();
    g_contextRequest.request = ++g_nextContextRequest;
    g_contextRequest.loadState = context->loadState;
    g_contextRequest.year = context->year;
    g_contextRequest.day = context->day;
    CopyFixed(context->folder, g_contextRequest.folder, sizeof(g_contextRequest.folder));
    MemoryBarrier();
    InterlockedIncrement(&g_contextRequest.sequence);
}

bool CopyContextRequest(ContextRequest* out)
{
    for (int attempt = 0; attempt < 4; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&g_contextRequest.sequence, 0, 0);
        if (before & 1) continue;
        memcpy(out, &g_contextRequest, sizeof(*out));
        MemoryBarrier();
        if (before == InterlockedCompareExchange(&g_contextRequest.sequence, 0, 0)) return true;
    }
    return false;
}

// Nothing is collected before this succeeds, so g_series holds nothing worth keeping and a
// torn read is simply overwritten by the next attempt.
void AdoptSeed(void)
{
    if (g_adoptedRequest == g_nextContextRequest) return;
    LONG before = InterlockedCompareExchange(&g_seed.sequence, 0, 0);
    if ((before & 1) || g_seed.request != g_nextContextRequest) return;
    ResetSeries();
    int identities = g_seed.identityCount, rows = g_seed.rowCount;
    if (identities < 0 || identities > WATER_HISTORY_MAX_BUILDINGS || rows < 0 ||
        rows > WATER_ARCHIVE_ROW_CAPACITY) return;
    for (int i = 0; i < identities; ++i)
    {
        const HistoryPersistenceIdentity* source = &g_seed.identities[i];
        Series* series = &g_series[i];
        if (!DecodeIdentityDefinition(source->definition, series->definition,
                                      sizeof(series->definition), &series->treatmentKind)) continue;
        series->used = 1;
        series->loadState = g_context.loadState;
        series->logicalId = source->logicalId;
        series->generation = source->generation;
        series->serial = source->serializationIndex;
        series->qx = source->quantizedX;
        series->qz = source->quantizedZ;
        series->signature = source->signature;
        series->identityQueued = 1;
        series->span = g_seed.spans[i];
        g_byPosition.putPosition(series->qx, series->qz, i);
    }
    for (int i = 0; i < rows; ++i)
        for (int j = 0; j < identities; ++j)
            if (g_series[j].used && g_series[j].logicalId == g_seed.rows[i].logicalId &&
                g_series[j].generation == g_seed.rows[i].generation)
            {
                InsertDay(g_series[j].days, &g_series[j].dayCount, WATER_HISTORY_RENDER_DAYS,
                          &g_seed.rows[i].day);
                break;
            }
    g_nextLogicalId = g_seed.nextLogicalId;
    MemoryBarrier();
    if (before != InterlockedCompareExchange(&g_seed.sequence, 0, 0)) return;
    g_adoptedRequest = g_nextContextRequest;
    InterlockedExchange(&g_ready, 1);
}

// --- Reporter thread ------------------------------------------------------------------------

void FlushSidecar(void)
{
    if (!g_reporter.sidecarDirty) return;
    HistoryPersistenceLane lane = WaterLane();
    if (HistoryPersistenceSaveSidecar(&lane, g_reporter.folder, g_reporter.identities,
                                      g_reporter.identityCount, g_reporter.nextLogicalId))
        g_reporter.sidecarDirty = 0;
    else ArchiveFailed(&g_ioErrors); // tried again on the next pump
}

void PumpIdentityEvents(void)
{
    HistoryPersistenceLane lane = WaterLane();
    for (int count = 0; count < WATER_IDENTITY_EVENT_CAPACITY; ++count)
    {
        LONG read = g_identityEventRead;
        if (read == InterlockedCompareExchange(&g_identityEventWrite, 0, 0)) break;
        IdentityEventSlot* slot = &g_identityEvents[read & (WATER_IDENTITY_EVENT_CAPACITY - 1)];
        if (!InterlockedCompareExchange(&slot->ready, 0, 0)) break;
        IdentityEvent event = slot->event;
        char resolved[WATER_HISTORY_FOLDER_CAPACITY] = {};
        if (event.loadState == g_reporter.loadState &&
            HistoryPersistenceResolveFolder(&lane, event.folder, resolved, sizeof(resolved)) &&
            _stricmp(resolved, g_reporter.folder) == 0 &&
            HistoryPersistenceMergeIdentity(g_reporter.identities, &g_reporter.identityCount,
                                            WATER_HISTORY_MAX_BUILDINGS, &g_reporter.nextLogicalId,
                                            &event.identity, event.replacedLogicalId))
            g_reporter.sidecarDirty = 1;
        MemoryBarrier();
        InterlockedExchange(&slot->ready, 0);
        InterlockedExchange(&g_identityEventRead, read + 1);
    }
    FlushSidecar();
}

void WriteClosedRows(void)
{
    HistoryPersistenceAppendRows(WaterLane(), g_rows, WATER_ROW_RING_CAPACITY,
                                 &g_rowRead, &g_rowWrite, WATER_ROW_RING_CAPACITY,
        [](const RowSlot& slot) { return &slot.row; },
        [](const RowSlot&, bool ok, const char*) {
            if (!ok) ArchiveFailed(&g_ioErrors);
        });
}

// A row that belongs to nobody in the table is not an error; its plant's slot was reused.
bool AddArchiveRow(const HistoryPersistenceRow* row, int sourceRank)
{
    StoredDay day;
    if (!ReadRow(row, &day)) return false;
    if (!HistoryPersistenceProjectRow(&g_reporter.projection, sourceRank, row->year, row->day) ||
        !g_reporter.archive.replaying) return true;
    int owner = -1;
    for (int i = 0; i < g_reporter.identityCount && owner < 0; ++i)
        if (g_reporter.identities[i].logicalId == row->logicalId &&
            g_reporter.identities[i].generation == row->generation) owner = i;
    if (owner < 0) return true;
    char definition[WATER_HISTORY_DEFINITION_CAPACITY];
    int kind = 0;
    if (!DecodeIdentityDefinition(g_reporter.identities[owner].definition, definition,
                                  sizeof(definition), &kind) ||
        strcmp(definition, row->definition) != 0) return false;
    // Every day goes into the ring. The list below keeps the newest of each plant.
    AddToSpan(&g_seed.spans[owner], &day.render);
    int kept = 0, oldest = -1;
    for (int i = 0; i < g_seed.rowCount; ++i)
    {
        if (g_seed.rows[i].logicalId != row->logicalId ||
            g_seed.rows[i].generation != row->generation) continue;
        ++kept;
        if (oldest < 0 || CompareDays(&g_seed.rows[i].day, &g_seed.rows[oldest].day) < 0) oldest = i;
    }
    int target = kept < WATER_HISTORY_RENDER_DAYS && g_seed.rowCount < WATER_ARCHIVE_ROW_CAPACITY
        ? g_seed.rowCount++ : oldest;
    if (target < 0 || (target == oldest && CompareDays(&day, &g_seed.rows[target].day) <= 0))
        return true;
    g_seed.rows[target].logicalId = row->logicalId;
    g_seed.rows[target].generation = row->generation;
    g_seed.rows[target].day = day;
    return true;
}

// The seed's sequence is odd from here until the archive has been read.
void OpenSeed(void)
{
    if (InterlockedCompareExchange(&g_seed.sequence, 0, 0) & 1) return;
    InterlockedIncrement(&g_seed.sequence);
    MemoryBarrier();
}

void PumpArchiveSeed(void)
{
    if (!g_reporter.archiveLoading) return;
    static HistoryPersistenceRow row;
    HistoryPersistenceLane lane = WaterLane();
    for (int lines = 0; lines < HISTORY_PERSISTENCE_ARCHIVE_LINES_PER_PUMP; ++lines)
    {
        int result = HistoryPersistenceReadArchiveLine(&g_reporter.archive);
        bool survey = !g_reporter.archive.replaying;
        if (!result && survey)
        {
            HistoryPersistenceBeginReplay(&g_reporter.archive, &g_reporter.projection);
            continue;
        }
        if (!result)
        {
            g_reporter.archiveLoading = 0;
            g_seed.request = g_reporter.request;
            g_seed.identityCount = g_reporter.identityCount;
            g_seed.nextLogicalId = g_reporter.nextLogicalId;
            memcpy(g_seed.identities, g_reporter.identities, sizeof(g_seed.identities));
            MemoryBarrier();
            InterlockedIncrement(&g_seed.sequence);
            return;
        }
        // A damaged row costs that row, and an unreadable file costs that file.
        bool parsed = result > 0 && HistoryPersistenceParseSchema1Row(
            &lane, g_reporter.archive.line, g_reporter.archive.lineLength, &row);
        if (result < 0) HistoryPersistenceCloseArchive(&g_reporter.archive);
        if (parsed && survey &&
            HistoryPersistenceNoteArchivedRow(g_reporter.identities, g_reporter.identityCount,
                                              &g_reporter.nextLogicalId, &row))
            g_reporter.sidecarDirty = 1;
        if ((!parsed || !AddArchiveRow(&row, g_reporter.archive.currentFileRank)) && survey)
            ArchiveFailed(&g_ioErrors);
    }
}

// This context cannot be opened yet. Collection stays closed until it can.
void RetryContext(const ContextRequest* request)
{
    ArchiveFailed(&g_ioErrors);
    g_reporter.request = 0;
    g_adoptRetryAt = GetTickCount64() + 5000;
    g_adoptRetryRequest = request->request;
}

void AdoptContext(void)
{
    ContextRequest request;
    if (!CopyContextRequest(&request) || !request.request ||
        (request.request == g_reporter.request && g_reporter.contextResolved) ||
        (request.request == g_adoptRetryRequest && GetTickCount64() < g_adoptRetryAt)) return;
    // The collector closed the last context before it asked for this one. All of it goes to
    // disk first: what is read below decides which ids are free.
    PumpIdentityEvents();
    WriteClosedRows();
    HistoryPersistenceCloseArchive(&g_reporter.archive);
    memset(&g_reporter, 0, sizeof(g_reporter));
    g_reporter.archive.file = INVALID_HANDLE_VALUE;
    g_reporter.request = request.request;
    g_reporter.loadState = request.loadState;
    HistoryPersistenceInitProjection(&g_reporter.projection, request.year, request.day);
    HistoryPersistenceLane lane = WaterLane();
    // A folder may not resolve while its link is being written. Asked again next pump.
    if (!HistoryPersistenceResolveFolder(&lane, request.folder, g_reporter.folder,
                                         sizeof(g_reporter.folder))) return;
    g_reporter.contextResolved = 1;
    InterlockedExchange(&g_archiveHealthy, 1); // of this context, not of the last one
    HistoryPersistenceSidecarState sidecar = HISTORY_SIDECAR_UNREADABLE;
    if (!HistoryPersistenceLoadSidecar(&lane, g_reporter.folder, g_reporter.identities,
                                       WATER_HISTORY_MAX_BUILDINGS, &g_reporter.identityCount,
                                       &g_reporter.nextLogicalId, &sidecar))
        ArchiveFailed(&g_ioErrors);
    if (sidecar != HISTORY_SIDECAR_VALID)
    {
        if (!HistoryPersistenceIsolateIdentities(&lane, g_reporter.folder, sidecar,
                                                 &g_reporter.nextLogicalId))
        {
            RetryContext(&request);
            return;
        }
        if ((sidecar == HISTORY_SIDECAR_CORRUPT || g_reporter.nextLogicalId > 1) && g_host->log)
            g_host->log("stats water: identity table for %s is %s; earlier rows are kept on disk "
                        "but not shown, new identities start at W%04d", g_reporter.folder,
                        sidecar == HISTORY_SIDECAR_CORRUPT ? "corrupt" : "missing",
                        g_reporter.nextLogicalId);
    }
    if (!HistoryPersistenceBeginArchive(&lane, g_reporter.folder, &g_reporter.archive))
    {
        RetryContext(&request);
        return;
    }
    if (g_reporter.archive.orderInferred && g_host->log)
        g_host->log("stats water: the file times of %s are not the originals; sessions from "
                    "before epochs carried a date are ordered by the days they cover",
                    g_reporter.folder);
    OpenSeed();
    g_seed.rowCount = 0;
    memset(g_seed.spans, 0, sizeof(g_seed.spans));
    g_reporter.archiveLoading = 1;
}
} // namespace

bool WaterHistoryInit(const TsmHost* host, const WaterHistoryConfig* config)
{
    if (!config) return false;
    g_config = *config;
    g_host = host; // saves are linked even when the lane is off
    if (!config->enabled) return true;
    if (!host || !host->baseDir || !config->recipeEntrySize ||
        config->recipeEntrySize > 0x100 || !config->processingRateOffset ||
        !config->demolishedOffset) { g_config.enabled = 0; return false; }
    g_nativeWater = g_nativeUsageWater = NULL;
    memset(&g_context, 0, sizeof(g_context));
    ResetSeries();
    memset(g_published, 0, sizeof(g_published));
    memset(g_rows, 0, sizeof(g_rows));
    memset(g_identityEvents, 0, sizeof(g_identityEvents));
    memset(&g_contextRequest, 0, sizeof(g_contextRequest));
    memset(&g_seed, 0, sizeof(g_seed));
    memset(&g_reporter, 0, sizeof(g_reporter));
    g_reporter.archive.file = INVALID_HANDLE_VALUE;
    InterlockedExchange(&g_open, 0);
    g_tracked.clear();
    g_publishedIndex.clear();
    g_publishedCount = g_unidentified = g_overflowLogged = 0;
    g_nextLogicalId = 1;
    g_activeLoadState = 0;
    g_activeFolder[0] = g_activeEpoch[0] = 0;
    g_dateValid = g_dateYear = g_dateDay = g_pendingGap = 0;
    g_incompleteOrdinal = -1;
    g_nextContextRequest = g_adoptedRequest = g_adoptRetryRequest = 0;
    g_adoptRetryAt = 0;
    g_rowWrite = g_rowRead = g_identityEventWrite = g_identityEventRead = 0;
    g_publishSequence = g_ready = g_live = 0;
    g_archiveHealthy = 1;
    g_invalidSamples = g_overflows = g_droppedRows = g_ioErrors = g_renderFaults = 0;
    return true;
}

void WaterHistorySetNativeDescriptors(void* water, void* usageWater)
{
    if (water != g_nativeWater || usageWater != g_nativeUsageWater)
        for (Series& series : g_series) series.heldDescriptor = NULL;
    g_nativeWater = water;
    g_nativeUsageWater = usageWater;
}

void WaterHistoryBeginDispatch(const WaterDispatchContext* context)
{
    InterlockedExchange(&g_open, 0);
    if (!g_config.enabled || !context || !context->contextSettled || !context->loadState ||
        !HistoryPersistenceSafeComponent(context->folder, sizeof(context->folder)) ||
        !HistoryPersistenceSafeComponent(context->epoch, sizeof(context->epoch))) return;
    if (context->loadState != g_activeLoadState || strcmp(g_activeEpoch, context->epoch) != 0)
    {
        CloseAll(true);
        ResetSeries();
        InterlockedExchange(&g_ready, 0);
        g_nextLogicalId = 1;
        g_incompleteOrdinal = -1;
        g_dateValid = g_pendingGap = 0;
        g_activeLoadState = context->loadState;
        CopyFixed(context->folder, g_activeFolder, sizeof(g_activeFolder));
        CopyFixed(context->epoch, g_activeEpoch, sizeof(g_activeEpoch));
        Publish();
        RequestContext(context);
    }
    g_context = *context;
    AdoptSeed();
    if (!g_ready || !PrepareDate(context->year, context->day)) return;
    InterlockedExchange(&g_open, 1);
    g_unidentified = 0;
    for (int i = 0; i < WATER_HISTORY_MAX_BUILDINGS; ++i) g_series[i].seen = 0;
}

void WaterHistoryObserveBuilding(void* building, void* guardedTypeDescriptor, int primaryType)
{
    if (!g_open || (primaryType != WATER_TREATMENT_TYPE_97 && primaryType != WATER_TREATMENT_TYPE_98))
        return;
    Sample sample;
    Series* known = FindByAddress(building);
    // The dispatcher checked position, serial, completion and demolition this tick.
    bool reuse = !StatsSampleDue() && guardedTypeDescriptor && known && !known->missed &&
                 known->heldDescriptor == guardedTypeDescriptor && known->treatmentKind == primaryType;
    ReadResult result = reuse ? READ_HELD : ReadPlant(building, guardedTypeDescriptor, primaryType, &sample);
    if (result != READ_OK && result != READ_HELD)
    {
        if (result == READ_FAILED) InterlockedIncrement64(&g_invalidSamples);
        if (!known) { if (result == READ_FAILED) g_unidentified = 1; return; }
        known->heldDescriptor = NULL;
        if (result == READ_DEMOLISHED) { Retire(known); return; }
        if (result == READ_NOT_A_PLANT) return; // goes stale unless it comes back
        // It is still there, but what it did this tick is not known.
        known->seen = 1;
        known->missed = 0;
        OpenBucket(known)->invalid = 1;
        return;
    }
    Series* series = known;
    if (result == READ_OK)
    {
        series = FindOrClaim(building, &sample);
        if (!series) return;
        series->held = sample;
        series->heldDescriptor = guardedTypeDescriptor;
    }
    series->seen = 1;
    series->missed = 0;
    if (!series->identityQueued) PushIdentityEvent(series);
    Bucket* bucket = OpenBucket(series);
    double weight = g_context.elapsedWeight;
    // Integrate the held reading immediately, including the first tick after midnight.
    if (_finite(weight) && weight > 0.0) AddInterval(bucket, &series->held, weight);
}

void WaterHistoryObserveBuildingTypeChange(void* building, int primaryType)
{
    if (!g_open || primaryType == WATER_TREATMENT_TYPE_97 || primaryType == WATER_TREATMENT_TYPE_98)
        return;
    if (g_tracked.find(building) < 0) return;
    Series* series = FindByAddress(building);
    if (series) Retire(series);
}

void WaterHistoryRecordUnread(void* building, int primaryType)
{
    if (!g_open) return;
    Series* series = building ? FindByAddress(building) : NULL;
    if (!series)
    {
        // As in ObserveBuilding: a plant, and it is not known which.
        if (primaryType == WATER_TREATMENT_TYPE_97 || primaryType == WATER_TREATMENT_TYPE_98)
            g_unidentified = 1;
        return;
    }
    if (series->seen) return; // it was sampled before whatever went wrong
    InterlockedIncrement64(&g_invalidSamples);
    series->heldDescriptor = NULL;
    series->seen = 1; // unreadable is not demolished
    series->missed = 0;
    // In a pause there was nothing to miss. A length that is not a number spoils every plant
    // when the dispatch ends.
    if (g_context.elapsedWeight > 0.0) OpenBucket(series)->invalid = 1;
}

void WaterHistoryEndDispatch(void)
{
    if (!g_open) return;
    InterlockedExchange(&g_open, 0);
    // Not a number, or negative: time passed and how much is not known. Zero is a pause.
    if (!_finite(g_context.elapsedWeight) || g_context.elapsedWeight < 0.0) MarkDispatchIncomplete();
    else if (!g_unidentified)
        for (int i = 0; i < WATER_HISTORY_MAX_BUILDINGS; ++i)
        {
            Series* series = &g_series[i];
            if (series->used && !series->gone && !series->seen &&
                ++series->missed >= WATER_STALE_TICKS) Retire(series);
        }
    Publish();
}

void WaterHistoryAbortDispatch(void)
{
    if (!g_open) return;
    g_context.elapsedWeight = NAN;
    WaterHistoryEndDispatch();
}

void WaterHistoryReporterPump(void)
{
    if (!g_config.enabled) return;
    AdoptContext();
    PumpArchiveSeed();
    PumpIdentityEvents();
    WriteClosedRows();
}

bool WaterHistoryAssociateSave(const char* sourceFolder, const char* destinationFolder,
                               long long sourceState)
{
    if (!g_host) return false;
    HistoryPersistenceLane lane = WaterLane();
    char lineage[WATER_HISTORY_FOLDER_CAPACITY] = {};
    if (!HistoryPersistenceAssociateSave(&lane, sourceFolder, destinationFolder,
                                         lineage, sizeof(lineage), sourceState)) return false;
    // The open context's folder may just have been promoted, or its name given to another
    // republic, which it does not follow.
    if (g_reporter.loadState &&
        HistoryPersistenceResolveFolder(&lane, g_reporter.folder, lineage, sizeof(lineage)))
        CopyFixed(lineage, g_reporter.folder, sizeof(g_reporter.folder));
    return true;
}

int WaterHistoryCopyBuildingAt(int index, WaterRenderBuilding* out, int maxDays)
{
    if (!g_config.enabled || index < 0 || index >= WATER_HISTORY_MAX_BUILDINGS || !out) return 0;
    for (int attempt = 0; attempt < 64; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&g_publishSequence, 0, 0);
        if (before & 1) { YieldProcessor(); continue; }
        const bool found = index < g_publishedCount && g_published[index].building;
        if (found) HistoryCopyTail(out, g_published[index], maxDays);
        MemoryBarrier();
        if (before == InterlockedCompareExchange(&g_publishSequence, 0, 0)) return found ? 1 : 0;
    }
    return -1;
}

bool WaterHistoryCopyBuildingForPointer(void* building, WaterRenderBuilding* out)
{
    if (!g_config.enabled || !building || !out) return false;
    for (int attempt = 0; attempt < 1000; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&g_publishSequence, 0, 0);
        if (before & 1) { YieldProcessor(); continue; }
        int i = g_publishedIndex.find(building);
        bool found = i >= 0 && i < g_publishedCount && g_published[i].building == building;
        if (found) *out = g_published[i];
        MemoryBarrier();
        if (before == InterlockedCompareExchange(&g_publishSequence, 0, 0)) return found;
    }
    return false;
}

bool WaterSpanValue(const HeatSpanBucket* bucket, int metric, double* quantity,
                    double* capacity, int* observedDays)
{
    static const int series[WATER_METRICS] = {
        HEAT_SPAN_GENERATED, HEAT_SPAN_STAFFING, HEAT_SPAN_FACTOR };
    if (metric < 0 || metric >= WATER_METRICS ||
        !HeatSpanRingValue(bucket, series[metric], quantity, capacity)) return false;
    if (observedDays) *observedDays = bucket->values[series[metric]].observations;
    return true;
}

void WaterHistoryRecordRenderFault(void) { InterlockedIncrement64(&g_renderFaults); }

void WaterHistoryGetHealth(WaterHistoryHealth* out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->enabled = g_config.enabled;
    out->dispatchOpen = InterlockedCompareExchange(&g_open, 0, 0);
    out->identityReady = InterlockedCompareExchange(&g_ready, 0, 0);
    out->archiveHealthy = InterlockedCompareExchange(&g_archiveHealthy, 0, 0);
    out->live = InterlockedCompareExchange(&g_live, 0, 0);
    out->invalidSamples = (unsigned long long)InterlockedCompareExchange64(&g_invalidSamples, 0, 0);
    out->overflows = (unsigned long long)InterlockedCompareExchange64(&g_overflows, 0, 0);
    out->droppedRows = (unsigned long long)InterlockedCompareExchange64(&g_droppedRows, 0, 0);
    out->ioErrors = (unsigned long long)InterlockedCompareExchange64(&g_ioErrors, 0, 0);
    out->renderFaults = (unsigned long long)InterlockedCompareExchange64(&g_renderFaults, 0, 0);
}

bool WaterHistorySelfTest(void)
{
    if (!HistoryPersistenceProjectionSelfTest()) return false;
    // The signature is written to disk and checked on every load.
    if (WaterSignature("water_plant", 97) != 0x7ED6C8B3BFA205B8ULL ||
        WaterSignature("water_plant", 97) == WaterSignature("water_plant", 98) ||
        WaterSignature("water_plant", 97) == WaterSignature("warehouse", 97)) return false;

    HistoryPersistenceIdentity identity = {};
    identity.logicalId = identity.generation = 1;
    identity.signature = WaterSignature("sewage_plant", 98);
    if (!EncodeIdentityDefinition("sewage_plant", 98, identity.definition,
                                  sizeof(identity.definition)) ||
        !ValidateIdentity(&identity, NULL)) return false;
    identity.signature = WaterSignature("sewage_plant", 97);
    if (ValidateIdentity(&identity, NULL)) return false;
    identity.signature = WaterSignature("sewage_plant", 96);
    if (!EncodeIdentityDefinition("sewage_plant", 96, identity.definition,
                                  sizeof(identity.definition)) ||
        ValidateIdentity(&identity, NULL)) return false;

    // The day's rate is weighted by time: 10 for one part and 40 for three is 32.5, not 25.
    // A plant that processed nothing has a measured zero in it.
    Bucket bucket = {};
    bucket.year = 1;
    bucket.day = 2;
    Sample sample = {};
    // The target drops from 10 to zero after a quarter day; four people remain.
    struct { unsigned char pad[0xDEC]; int workers, specialists; } plant = {};
    plant.workers = 10;
    sample.rate = 10.0; sample.workers = 4.0; sample.productivity = 0.5;
    sample.workersNeeded = StatsEffectiveCrew(&plant, 20);
    AddInterval(&bucket, &sample, 1.0);
    sample.rate = 40.0;
    plant.workers = 0;
    sample.workersNeeded = StatsEffectiveCrew(&plant, 20);
    AddInterval(&bucket, &sample, 3.0);
    StoredDay day = {};
    if (!BuildRenderDay(&bucket, &day.render) || day.render.rateM3PerDay != 32.5 ||
        day.render.workers != 4.0 || day.render.workersNeeded != 2.5 ||
        day.render.productivity != 0.5) return false;
    Bucket spoiled = bucket;
    spoiled.invalid = 1;
    WaterRenderDay unknown;
    if (BuildRenderDay(&spoiled, &unknown) || unknown.rateValid || !unknown.partial) return false;

    HistoryPersistenceLane lane = WaterLane();
    if (!lane.baseDir) return false;
    static HistoryPersistenceRow row, parsed;
    memset(&row, 0, sizeof(row));
    row.logicalId = row.generation = row.year = 1;
    row.day = 2;
    row.samples = 2;
    row.complete = 1;
    row.weight = row.completeScanWeight = 4.0;
    CopyFixed("E1", row.epoch, sizeof(row.epoch));
    CopyFixed("sewage_plant", row.definition, sizeof(row.definition));
    char line[2048];
    size_t length = 0;
    for (int idle = 0; idle < 2; ++idle)
    {
        if (idle) day.render.rateM3PerDay = 0.0;
        FillMetrics(&row, &day.render);
        StoredDay read;
        if (!HistoryPersistenceFormatSchema1Row(&lane, &row, line, sizeof(line), &length) ||
            !HistoryPersistenceParseSchema1Row(&lane, line, length, &parsed) ||
            !ReadRow(&parsed, &read) || !read.render.rateValid ||
            read.render.rateM3PerDay != day.render.rateM3PerDay || read.render.workers != 4.0 ||
            read.render.workersNeeded != 2.5 || read.render.productivity != 0.5) return false;
    }
    row.resources[WATER_METRIC_RATE].unitKind = STATS_UNIT_MASS;
    if (ValidateRow(&row)) return false;
    FillMetrics(&row, &day.render);
    row.resources[WATER_METRIC_RATE].quantity = NAN;
    if (ValidateRow(&row)) return false;

    // The newest days are the ones kept, whatever order they come in.
    StoredDay days[WATER_HISTORY_RENDER_DAYS];
    int count = 0;
    for (int ordinal = WATER_HISTORY_RENDER_DAYS + 8; ordinal >= 1; --ordinal)
    {
        day.render.day = ordinal;
        InsertDay(days, &count, WATER_HISTORY_RENDER_DAYS, &day);
        InsertDay(days, &count, WATER_HISTORY_RENDER_DAYS, &day);
    }
    return count == WATER_HISTORY_RENDER_DAYS && days[0].render.day == 9 &&
           days[count - 1].render.day == WATER_HISTORY_RENDER_DAYS + 8;
}
