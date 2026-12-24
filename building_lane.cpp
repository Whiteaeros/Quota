// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// See building_lane.h. Three threads use a lane: the simulation thread collects, the
// reporter thread owns the disk, the render thread copies what is published. The first two
// meet in two single-producer rings, a request and a seed; the third in a sequence count.
#include "building_lane.h"
#include "stats_history_index.h"
#include "history_binning.h"
#include "stats_render.h"
#include "tsm_abi.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "history_reporter.h"
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace
{
// Dispatches with time in them a building must go unseen before its slot may be used for another.
#define LANE_STALE_TICKS 30
#define LANE_ANNEX_RING 1024
// One normal batch per pump. The other lanes get their turn in between.
#define LANE_ROWS_PER_PUMP 64

struct Sum { double quantity; double capacity; double weight; unsigned intervals; };
struct Bucket
{
    long long ordinal;
    int year;
    int day;
    int gap; // some of this day was not seen
    unsigned intervals;
    double weight;
    Sum sums[LANE_MAX_METRICS];
};

struct Series
{
    int used;
    int gone; // left this world; the slot is free for another building
    int seen;
    int missed;
    int changed; // since it was last published
    bool annexChanged;
    bool hasSample;
    int published; // reset with the slot, even when its storage is reused
    int closedSincePublish;
    void* building;
    long long loadState;
    int logicalId;
    int generation;
    int replacedLogicalId;
    int identityQueued;
    int type;
    int qx;
    int qz;
    unsigned long long signature;
    char definition[LANE_DEFINITION_CAPACITY];
    long long closedOrdinal; // the last day closed, if it was watched from then on, or -2
    int bucketOpen;
    Bucket bucket;
    LaneHistory* history;
    void* annex; // NULL where the family has none
    int hasLevel; // `level` is of the end of the last tick, and nothing was missed since
    double level;
    LaneSample held; // survives midnight, never a change of identity
};

struct Published
{
    void* building; // NULL: nothing to show
    long long loadState;
    int logicalId;
    int generation;
    int type;
    char definition[LANE_DEFINITION_CAPACITY];
    LaneHistory* history; // kept for the process once taken, so no reader can see it freed
    void* annex;          // so is this
    size_t annexBytes;
};

struct ClosedRow
{
    volatile LONG ready;
    long long loadState;
    int logicalId;
    int generation;
    int qx;
    int qz;
    unsigned intervals;
    double weight;
    unsigned long long signature;
    LaneDay day;
    char folder[LANE_FOLDER_CAPACITY];
    char epoch[LANE_EPOCH_CAPACITY];
    char definition[LANE_DEFINITION_CAPACITY];
};

struct ClosedEvent
{
    volatile LONG ready;
    long long loadState;
    int logicalId;
    int generation;
    LaneEvent event;
    char folder[LANE_FOLDER_CAPACITY];
    char epoch[LANE_EPOCH_CAPACITY];
};

struct IdentityEvent
{
    volatile LONG ready;
    long long loadState;
    HistoryPersistenceIdentity identity;
    int replacedLogicalId; // the id whose slot this one took, or 0
    char folder[LANE_FOLDER_CAPACITY];
};

struct ContextRequest
{
    volatile LONG sequence;
    long long request;
    long long loadState;
    int year;
    int day;
    char folder[LANE_FOLDER_CAPACITY];
};

// What the reporter read from disk for one request. It belongs to the reporter until `ready`
// is set and to the simulation thread from then on, until that asks for another.
struct ArchiveSeed
{
    volatile LONG ready;
    long long request;
    int identityCount;
    int nextLogicalId;
    HistoryPersistenceIdentity identities[LANE_MAX_BUILDINGS];
    LaneHistory* histories[LANE_MAX_BUILDINGS]; // beside `identities`; NULL without rows
    void* annexes[LANE_MAX_BUILDINGS];          // likewise
};

struct Reporter
{
    long long request;
    long long loadState;
    char folder[LANE_FOLDER_CAPACITY];
    int identityCount;
    int nextLogicalId;
    HistoryPersistenceIdentity identities[LANE_MAX_BUILDINGS];
    StatsIndex<LANE_MAX_BUILDINGS> archiveIndex; // logical ID -> sidecar slot while seeding
    HistoryPersistenceArchiveReader archive;
    int archiveLoading;
    int sidecarDirty; // the table on disk is older than `identities`
    int contextResolved;
    HistoryPersistenceProjection projection;
    ULONGLONG retryAt;
    long long retryRequest;
    HistoryPersistenceRow row; // scratch; 13 KB
};

bool FiniteNonnegative(double value) { return value >= 0.0 && value <= DBL_MAX; }

bool CopyFixed(const char* source, char* destination, size_t capacity)
{
    if (!source || !destination || capacity < 2) return false;
    size_t length = strnlen_s(source, capacity);
    if (!length || length >= capacity) return false;
    memcpy(destination, source, length + 1);
    return true;
}

unsigned long long HashBytes(unsigned long long hash, const void* data, size_t size)
{
    const unsigned char* bytes = (const unsigned char*)data;
    for (size_t i = 0; i < size; ++i) { hash ^= bytes[i]; hash *= 1099511628211ULL; }
    return hash;
}

// Written to disk and checked on every load.
unsigned long long LaneSignature(const char* definition, int type)
{
    static const char prefix[] = "BUILDING_LANE\0V1";
    unsigned long long hash = HashBytes(1469598103934665603ULL, prefix, sizeof(prefix));
    hash = HashBytes(hash, &type, sizeof(type));
    return HashBytes(hash, definition, strlen(definition) + 1);
}

// The table keeps the type beside the name, so what a row is of does not hang on the row.
bool EncodeIdentity(const char* definition, int type, char* out, size_t capacity)
{
    return _snprintf_s(out, capacity, _TRUNCATE, "%s\n%d", definition, type) >= 0;
}

bool DecodeIdentity(const LaneSpec* spec, const char* encoded, char* definition, size_t capacity,
                    int* type)
{
    const char* separator = strchr(encoded, '\n');
    size_t length = separator ? (size_t)(separator - encoded) : 0;
    if (!length || length >= capacity) return false;
    char* end = NULL;
    long value = strtol(separator + 1, &end, 10);
    char canonical[16];
    _snprintf_s(canonical, sizeof(canonical), _TRUNCATE, "%ld", value);
    if (end == separator + 1 || *end || strcmp(canonical, separator + 1) != 0 ||
        !spec->typeBelongs((int)value)) return false;
    memcpy(definition, encoded, length);
    definition[length] = 0;
    *type = (int)value;
    return true;
}

bool ValidateIdentity(const HistoryPersistenceIdentity* identity, void* context)
{
    char definition[LANE_DEFINITION_CAPACITY];
    int type = 0;
    return DecodeIdentity((const LaneSpec*)context, identity->definition, definition,
                          sizeof(definition), &type) &&
           identity->signature == LaneSignature(definition, type);
}

void ClearDay(LaneDay* day, int year, int ordinalDay)
{
    day->workdays = 0.0;
    day->year = year;
    day->day = ordinalDay;
    for (int i = 0; i < LANE_MAX_METRICS; ++i)
    {
        day->values[i].quantity = LANE_NOT_MEASURED;
        day->values[i].capacity = 0.0f;
    }
}

// The metrics a row holds are those that were measured all day, in the order of the spec.
bool ReadRow(const LaneSpec* spec, const HistoryPersistenceRow* row, LaneDay* day)
{
    if (!row || row->partial || !row->complete || row->resourceCount < 1 ||
        row->resourceCount > spec->metricCount) return false;
    ClearDay(day, row->year, row->day);
    day->workdays = row->weight;
    int metric = 0;
    for (int i = 0; i < row->resourceCount; ++i, ++metric)
    {
        const HistoryPersistenceMetric* source = &row->resources[i];
        while (metric < spec->metricCount && strcmp(spec->metrics[metric].name, source->name) != 0)
            ++metric;
        if (metric >= spec->metricCount || source->unitKind != spec->metrics[metric].unit ||
            !FiniteNonnegative(source->quantity) || !FiniteNonnegative(source->capacity) ||
            source->quantity > FLT_MAX || source->capacity > FLT_MAX) return false;
        day->values[metric].quantity = (float)source->quantity;
        day->values[metric].capacity = (float)source->capacity;
    }
    return true;
}

void FillRow(const LaneSpec* spec, const LaneDay* day, HistoryPersistenceRow* row)
{
    row->year = day->year;
    row->day = day->day;
    row->resourceCount = 0;
    for (int i = 0; i < spec->metricCount; ++i)
    {
        if (day->values[i].quantity < 0.0f) continue;
        HistoryPersistenceMetric* target = &row->resources[row->resourceCount++];
        memset(target, 0, sizeof(*target));
        CopyFixed(spec->metrics[i].name, target->name, sizeof(target->name));
        target->key = HashBytes(1469598103934665603ULL, target->name, strlen(target->name));
        target->unitKind = spec->metrics[i].unit;
        target->quantity = day->values[i].quantity;
        target->capacity = day->values[i].capacity;
        target->presentWeight = row->weight;
    }
}

// False when no metric was measured from the first tick of the day to the last.
bool BuildDay(const LaneSpec* spec, const Bucket* bucket, LaneDay* day)
{
    ClearDay(day, bucket->year, bucket->day);
    day->workdays = bucket->weight;
    if (bucket->gap || !bucket->intervals || !_finite(bucket->weight) || !(bucket->weight > 0.0))
        return false;
    bool any = false;
    for (int i = 0; i < spec->metricCount; ++i)
    {
        const Sum* sum = &bucket->sums[i];
        // Counted, not weighed: a tick that said nothing is one too many, however short it was.
        if (sum->intervals != bucket->intervals) continue;
        double quantity = sum->quantity / sum->weight, capacity = sum->capacity / sum->weight;
        if (!FiniteNonnegative(quantity) || !FiniteNonnegative(capacity) ||
            quantity > FLT_MAX || capacity > FLT_MAX) continue;
        day->values[i].quantity = (float)quantity;
        day->values[i].capacity = (float)capacity;
        any = true;
    }
    return any;
}

void AddInterval(const LaneSpec* spec, Bucket* bucket, const LaneSample* sample, double weight)
{
    ++bucket->intervals;
    bucket->weight += weight;
    for (int i = 0; i < spec->metricCount; ++i)
    {
        const LaneReading* reading = &sample->values[i];
        if (!reading->measured || !FiniteNonnegative(reading->quantity) ||
            !FiniteNonnegative(reading->capacity)) continue;
        bucket->sums[i].quantity += reading->quantity * weight;
        bucket->sums[i].capacity += reading->capacity * weight;
        bucket->sums[i].weight += weight;
        ++bucket->sums[i].intervals;
    }
}

// The change since the last tick, added to a day's totals. A day is given the metric only if
// every tick of it had a level before it, as with everything else.
void AddLevelChange(const LaneSpec* spec, Series* series, const LaneSample* sample, double weight)
{
    if (spec->levelAdded == spec->levelTaken || !series->hasLevel || !sample->hasLevel) return;
    const double change = sample->level - series->level;
    Sum* added = &series->bucket.sums[spec->levelAdded];
    Sum* taken = &series->bucket.sums[spec->levelTaken];
    added->quantity += change > 0.0 ? change : 0.0;
    taken->quantity += change < 0.0 ? -change : 0.0;
    added->weight += weight;
    taken->weight += weight;
    ++added->intervals;
    ++taken->intervals;
}

// Doubles the width. Bucket b becomes b / 2, which moves no boundary.
void WidenSpan(LaneSpan* span)
{
    span->width *= 2;
    int out = 0;
    for (int in = 0; in < span->count; ++in)
    {
        const LaneSpanBucket source = span->buckets[in];
        const long long merged = source.bucket / 2;
        if (!out || span->buckets[out - 1].bucket != merged)
        {
            span->buckets[out] = source;
            span->buckets[out++].bucket = merged;
            continue;
        }
        LaneSpanBucket* target = &span->buckets[out - 1]; // the earlier one keeps its date
        target->observedDays += source.observedDays;
        target->lastOrdinal = source.lastOrdinal;
        for (int i = 0; i < LANE_MAX_METRICS; ++i)
        {
            target->values[i].quantity += source.values[i].quantity;
            target->values[i].capacity += source.values[i].capacity;
            target->values[i].days += source.values[i].days;
        }
    }
    span->count = out;
}
} // namespace

struct BuildingLane
{
    const TsmHost* host;
    const LaneSpec* spec;

    // Simulation thread.
    LaneDispatchContext context;
    volatile LONG open; // written here, read by the health line of another thread
    Series* series; // spec->capacity, including the last readings
    StatsTrackedIndex<LANE_MAX_BUILDINGS> index;
    StatsHistoryIndex<LANE_MAX_BUILDINGS> identities;
    int extent, firstUnused, firstGone;
    bool dirty;
    int nextLogicalId;
    long long activeLoadState;
    char activeFolder[LANE_FOLDER_CAPACITY];
    char activeEpoch[LANE_EPOCH_CAPACITY];
    int dateValid;
    long long dateOrdinal;
    long long gapOrdinal; // a day during which some dispatch was not sampled at all
    int pendingGap;
    int overflowLogged;
    int unidentified;     // the walk could not read something, and it is not known what
    long long nextRequest;
    long long adoptedRequest;

    // Published to the render thread.
    volatile LONG64 settledLoad; // whose snapshots may be shown; 0 while no context is settled
    volatile LONG publishSequence;
    Published published[LANE_MAX_BUILDINGS];
    StatsIndex<LANE_MAX_BUILDINGS> publishedIndex; // same sequence as published[]

    // Between the simulation and the reporter thread.
    ClosedRow* rows;
    int rowCapacity;
    volatile LONG rowWrite, rowRead;
    IdentityEvent* events;
    int eventCapacity;
    volatile LONG eventWrite, eventRead;
    ClosedEvent* closed; // LANE_ANNEX_RING of them, or NULL in a lane without an annex
    volatile LONG closedWrite, closedRead;
    ContextRequest request;
    ArchiveSeed seed;

    Reporter reporter;

    volatile LONG ready, archiveHealthy, live;
    volatile LONG64 invalidSamples, overflows, droppedRows, ioErrors, renderFaults;
};

static_assert((LANE_ANNEX_RING & (LANE_ANNEX_RING - 1)) == 0, "lane rings must be powers of two");

namespace
{
void ArchiveFailed(BuildingLane* lane, volatile LONG64* counter)
{
    InterlockedExchange(&lane->archiveHealthy, 0);
    InterlockedIncrement64(counter);
}

HistoryPersistenceLane Files(const TsmHost* host, const LaneSpec* spec, long long loadState)
{
    HistoryPersistenceLane files = {};
    files.baseDir = host->baseDir;
    files.directory = files.kind = spec->directory;
    files.idPrefix = spec->idPrefix;
    files.lineagePrefix = spec->lineagePrefix;
    files.lineageMagic = spec->lineageMagic;
    files.ownerMagic = spec->ownerMagic;
    files.identityMagic = spec->identityMagic;
    files.minimumUnitKind = STATS_UNIT_UNKNOWN;
    files.maximumUnitKind = STATS_UNIT_COUNT;
    files.validateIdentity = ValidateIdentity;
    files.validateIdentityContext = (void*)spec;
    files.validateRow = spec->validateRow;
    files.loadState = loadState;
    return files;
}
HistoryPersistenceLane Files(const BuildingLane* lane)
{ return Files(lane->host, lane->spec, lane->reporter.loadState); }

// --- Slots ----------------------------------------------------------------------------------

Series* FindByAddress(BuildingLane* lane, const void* building)
{
    int i = lane->index.find(building);
    return i >= 0 ? &lane->series[i] : NULL;
}

void IndexIdentity(BuildingLane* lane, Series* s)
{
    const int slot = (int)(s - lane->series);
    lane->identities.putPosition(s->qx, s->qz, slot);
    if (lane->extent <= slot) lane->extent = slot + 1;
}

void ClearSeries(BuildingLane* lane)
{
    for (int i = 0; i < lane->spec->capacity; ++i)
    {
        free(lane->series[i].history);
        free(lane->series[i].annex);
    }
    memset(lane->series, 0, sizeof(Series) * lane->spec->capacity);
    lane->index.clear();
    lane->identities.clear();
    lane->extent = lane->firstUnused = 0;
    lane->firstGone = lane->spec->capacity;
    lane->dirty = true; // also hide the previous load's published addresses
}

size_t AnnexLimit(const LaneSpec* spec)
{
    return spec->annexBytes ? spec->annexLimit : spec->annexSize;
}

// Copies what changed. On nearly every tick that is nothing.
void Publish(BuildingLane* lane)
{
    if (!lane->dirty) return;
    lane->dirty = false;
    InterlockedIncrement(&lane->publishSequence);
    MemoryBarrier();
    int live = 0;
    for (int i = 0; i < lane->spec->capacity; ++i)
    {
        Series* series = &lane->series[i];
        Published* out = &lane->published[i];
        if (series->used && series->building) ++live;
        if (series->used && !series->changed) continue;
        series->changed = 0;
        if (!series->published || !series->building)
        {
            // A former address may have been published at a lower slot this very pass.
            if (out->building && lane->publishedIndex.find(out->building) == i)
                lane->publishedIndex.erase(out->building);
            out->building = NULL;
            if (!series->used || !series->building) continue;
            if (!out->history) out->history = (LaneHistory*)calloc(1, sizeof(LaneHistory));
            if (!out->annex && lane->spec->annexSize) out->annex = calloc(1, AnnexLimit(lane->spec));
            if (!out->history || (lane->spec->annexSize && !out->annex))
            {
                series->changed = lane->dirty = true; // try again on the next tick
                continue;
            }
            out->loadState = series->loadState;
            out->logicalId = series->logicalId;
            out->generation = series->generation;
            out->type = series->type;
            memcpy(out->definition, series->definition, sizeof(out->definition));
            out->building = series->building;
            lane->publishedIndex.put(out->building, i);
        }
        // Only CloseBucket adds to a bound history. Replay that one addition (including
        // any widening of the bins), not the entire 64-day + 96-bin history. An annex
        // alone can change on every tick without changing the history at all.
        const LaneHistory* history = series->history;
        if (!series->published || series->closedSincePublish > 1)
            *out->history = *history;
        else if (series->closedSincePublish == 1 && history->dayCount)
            LaneAddDay(out->history, &history->days[history->dayCount - 1]);
        if (out->annex && (!series->published || series->annexChanged))
        {
            const LaneSpec* spec = lane->spec;
            out->annexBytes = spec->annexBytes ? spec->annexBytes(series->annex) : spec->annexSize;
            if (out->annexBytes <= AnnexLimit(spec)) memcpy(out->annex, series->annex, out->annexBytes);
            series->annexChanged = false;
        }
        series->published = 1;
        series->closedSincePublish = 0;
    }
    MemoryBarrier();
    InterlockedIncrement(&lane->publishSequence);
    InterlockedExchange(&lane->live, live);
}

// --- Days -----------------------------------------------------------------------------------

void PushRow(BuildingLane* lane, const Series* series, const LaneDay* day)
{
    LONG write = lane->rowWrite;
    ClosedRow* row = &lane->rows[write & (lane->rowCapacity - 1)];
    if ((unsigned)(write - InterlockedCompareExchange(&lane->rowRead, 0, 0)) >= (unsigned)lane->rowCapacity ||
        InterlockedCompareExchange(&row->ready, 0, 0))
    {
        ArchiveFailed(lane, &lane->droppedRows);
        return;
    }
    row->loadState = series->loadState;
    row->logicalId = series->logicalId;
    row->generation = series->generation;
    row->qx = series->qx;
    row->qz = series->qz;
    row->intervals = series->bucket.intervals;
    row->weight = series->bucket.weight;
    row->signature = series->signature;
    row->day = *day;
    CopyFixed(lane->activeFolder, row->folder, sizeof(row->folder));
    CopyFixed(lane->activeEpoch, row->epoch, sizeof(row->epoch));
    CopyFixed(series->definition, row->definition, sizeof(row->definition));
    MemoryBarrier();
    InterlockedExchange(&row->ready, 1);
    InterlockedExchange(&lane->rowWrite, write + 1);
}

void CloseBucket(BuildingLane* lane, Series* series, bool gap)
{
    if (!series->bucketOpen) return;
    if (gap) series->bucket.gap = 1;
    LaneDay day;
    const bool whole = BuildDay(lane->spec, &series->bucket, &day);
    LaneAddDay(series->history, &day);
    ++series->closedSincePublish;
    if (whole) PushRow(lane, series, &day);
    series->closedOrdinal = series->bucket.ordinal;
    series->changed = lane->dirty = true;
    memset(&series->bucket, 0, sizeof(series->bucket));
    series->bucketOpen = 0;
}

void CloseAll(BuildingLane* lane, bool gap)
{
    for (int i = 0; i < lane->extent; ++i)
        if (lane->series[i].used) CloseBucket(lane, &lane->series[i], gap);
}

Bucket* OpenBucket(BuildingLane* lane, Series* series)
{
    if (series->bucketOpen && series->bucket.ordinal == lane->dateOrdinal) return &series->bucket;
    CloseBucket(lane, series, true);
    Bucket* bucket = &series->bucket;
    series->bucketOpen = 1;
    bucket->ordinal = lane->dateOrdinal;
    bucket->year = lane->context.year;
    bucket->day = lane->context.day;
    // The first day a building is seen, or seen again, did not start with this tick.
    bucket->gap = series->closedOrdinal + 1 != bucket->ordinal || lane->gapOrdinal == bucket->ordinal;
    return bucket;
}

// Time passed that nobody sampled. What changed in it belongs to no tick that did count. (Where
// the next day has a gap anyway, as after a date that was skipped, its first tick sees to that.)
void ForgetLevels(BuildingLane* lane, bool ofTheUnseen)
{
    if (lane->spec->levelAdded == lane->spec->levelTaken) return;
    for (int i = 0; i < lane->extent; ++i)
        if (!ofTheUnseen || !lane->series[i].seen) lane->series[i].hasLevel = 0;
}

// Part of the day went by unsampled, for every building.
void MarkDispatchIncomplete(BuildingLane* lane)
{
    if (!lane->dateValid) return;
    lane->gapOrdinal = lane->dateOrdinal;
    for (int i = 0; i < lane->extent; ++i)
    {
        lane->series[i].hasSample = false;
        if (lane->series[i].bucketOpen) lane->series[i].bucket.gap = 1;
    }
}

bool PrepareDate(BuildingLane* lane, int year, int day)
{
    if (year < 0 || day < 0 || day >= 365)
    {
        CloseAll(lane, true);
        lane->dateValid = 0;
        lane->pendingGap = 1;
        return false;
    }
    const long long ordinal = (long long)year * 365 + day;
    if (lane->dateValid && ordinal == lane->dateOrdinal) return true;
    if (lane->dateValid) CloseAll(lane, ordinal != lane->dateOrdinal + 1);
    lane->dateValid = 1;
    lane->dateOrdinal = ordinal;
    if (lane->pendingGap) lane->gapOrdinal = ordinal;
    lane->pendingGap = 0;
    return true;
}

// Time passed and nothing was sampled, since nobody could say whose time it was. When the same
// context comes back its day has a gap. Another context starts without one.
void NoteUnsettled(BuildingLane* lane, const LaneDispatchContext* context)
{
    if (!context || context->elapsedWeight == 0.0) return; // a pause
    ForgetLevels(lane, false);
    const bool dated = context->year >= 0 && context->day >= 0 && context->day < 365;
    const bool sameDay = dated && lane->dateValid &&
                         (long long)context->year * 365 + context->day == lane->dateOrdinal;
    if (sameDay || !dated) MarkDispatchIncomplete(lane);
    if (!sameDay) lane->pendingGap = 1; // of the next day, once there is one
}

// --- Which building is which ------------------------------------------------------------------

void Retire(BuildingLane* lane, Series* series)
{
    CloseBucket(lane, series, true);
    lane->index.erase(series->building);
    const int slot = (int)(series - lane->series);
    if (lane->firstGone > slot) lane->firstGone = slot;
    series->building = NULL;
    series->gone = 1;
    series->changed = lane->dirty = true;
}

Series* FindByIdentity(BuildingLane* lane, const LaneSample* sample, unsigned long long signature)
{
    // Keep first-match order for different definitions on the same plot.
    for (int i = lane->identities.findPosition(sample->qx, sample->qz); i >= 0; i = lane->identities.next(i))
    {
        Series& s = lane->series[i];
        if (s.qx == sample->qx && s.qz == sample->qz && s.signature == signature) return &s;
    }
    return NULL;
}

// True when `series` is what the archive told of and nobody had met yet. This is it.
bool BindSeeded(BuildingLane* lane, Series* series, void* building)
{
    if (!series || series->gone || series->building) return false;
    series->building = building;
    series->changed = lane->dirty = true;
    lane->index.put(building, (int)(series - lane->series));
    return true;
}

// A building is told by where it stands and what it is. Its place in the game's list, which
// other lanes keep as well, is rewritten on every tick (0x15564E) and moves when something
// older is demolished, so it says nothing about who this is.
Series* FindOrClaim(BuildingLane* lane, void* building, const LaneSample* sample)
{
    Series* former = FindByAddress(lane, building);
    if (former && sample == &former->held) return former;
    const unsigned long long signature = LaneSignature(sample->definition, sample->type);
    if (former && former->qx == sample->qx && former->qz == sample->qz &&
        former->signature == signature) return former;
    // A building keeps its address while it stands, so whatever else is known by it has left.
    if (former) Retire(lane, former);

    Series* series = FindByIdentity(lane, sample, signature);
    if (BindSeeded(lane, series, building)) return series;
    int logicalId = lane->nextLogicalId, generation = 1, replacedLogicalId = 0;
    if (series)
    {
        // Rebuilt where another stood. Those days are not this one's.
        CloseBucket(lane, series, true);
        logicalId = series->logicalId;
        generation = series->generation + 1;
    }
    else
    {
        // Unused slots never become unused again before a reset. Retire moves
        // the gone cursor back. At capacity a miss no longer rescans both lists.
        int& unused = lane->firstUnused;
        int& gone = lane->firstGone;
        const int limit = lane->spec->capacity;
        while (unused < limit && lane->series[unused].used) ++unused;
        if (unused < limit) series = &lane->series[unused];
        else
        {
            while (gone < limit && !lane->series[gone].gone) ++gone;
            if (gone < limit) series = &lane->series[gone];
        }
    }
    LaneHistory* history = series ? series->history : NULL;
    if (series && !history && logicalId <= HISTORY_PERSISTENCE_MAX_LOGICAL_ID)
        history = series->history = (LaneHistory*)calloc(1, sizeof(LaneHistory));
    void* annex = series ? series->annex : NULL;
    if (history && !annex && lane->spec->annexSize)
    {
        annex = series->annex = calloc(1, lane->spec->annexSize);
        if (!annex) history = NULL;
    }
    // Over the cap this building goes without a history. No other building notices.
    if (!history || logicalId > HISTORY_PERSISTENCE_MAX_LOGICAL_ID)
    {
        InterlockedIncrement64(&lane->overflows);
        if (!lane->overflowLogged && lane->host->log)
            lane->host->log("stats %s: a building is not being tracked (limit %d); those already "
                            "tracked are unaffected", lane->spec->tag, lane->spec->capacity);
        lane->overflowLogged = 1;
        return NULL;
    }
    if (logicalId == lane->nextLogicalId)
    {
        if (series->used) replacedLogicalId = series->logicalId;
        ++lane->nextLogicalId;
    }
    if (series->used) lane->identities.erasePosition(series->qx, series->qz, (int)(series - lane->series));
    if (series->building) lane->index.erase(series->building);
    memset(series, 0, sizeof(*series));
    memset(history, 0, sizeof(*history));
    if (annex) memset(annex, 0, lane->spec->annexSize);
    series->used = series->changed = lane->dirty = true;
    series->history = history;
    series->annex = annex;
    series->building = building;
    series->loadState = lane->context.loadState;
    series->logicalId = logicalId;
    series->generation = generation;
    series->replacedLogicalId = replacedLogicalId;
    series->type = sample->type;
    series->qx = sample->qx;
    series->qz = sample->qz;
    series->signature = signature;
    series->closedOrdinal = -2;
    memcpy(series->definition, sample->definition, sizeof(series->definition));
    IndexIdentity(lane, series);
    lane->index.put(building, (int)(series - lane->series));
    return series;
}

void PushIdentityEvent(BuildingLane* lane, Series* series)
{
    LONG write = lane->eventWrite;
    IdentityEvent* event = &lane->events[write & (lane->eventCapacity - 1)];
    HistoryPersistenceIdentity* identity = &event->identity;
    // Not queued is tried again on the next tick.
    if ((unsigned)(write - InterlockedCompareExchange(&lane->eventRead, 0, 0)) >= (unsigned)lane->eventCapacity ||
        InterlockedCompareExchange(&event->ready, 0, 0)) return;
    memset(identity, 0, sizeof(*identity)); // the list position stays 0; see FindOrClaim
    if (!EncodeIdentity(series->definition, series->type, identity->definition,
                        sizeof(identity->definition)) ||
        !CopyFixed(lane->activeFolder, event->folder, sizeof(event->folder))) return;
    event->loadState = lane->context.loadState;
    event->replacedLogicalId = series->replacedLogicalId;
    identity->logicalId = series->logicalId;
    identity->generation = series->generation;
    identity->quantizedX = series->qx;
    identity->quantizedZ = series->qz;
    identity->signature = series->signature;
    MemoryBarrier();
    InterlockedExchange(&event->ready, 1);
    InterlockedExchange(&lane->eventWrite, write + 1);
    series->identityQueued = 1;
}

// --- Simulation thread to reporter and back -----------------------------------------------------

void RequestContext(BuildingLane* lane, const LaneDispatchContext* context)
{
    ContextRequest* request = &lane->request;
    InterlockedIncrement(&request->sequence);
    MemoryBarrier();
    request->request = ++lane->nextRequest;
    request->loadState = context->loadState;
    request->year = context->year;
    request->day = context->day;
    CopyFixed(context->folder, request->folder, sizeof(request->folder));
    MemoryBarrier();
    InterlockedIncrement(&request->sequence);
}

bool CopyContextRequest(BuildingLane* lane, ContextRequest* out)
{
    for (int attempt = 0; attempt < 4; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&lane->request.sequence, 0, 0);
        if (before & 1) continue;
        memcpy(out, &lane->request, sizeof(*out));
        MemoryBarrier();
        if (before == InterlockedCompareExchange(&lane->request.sequence, 0, 0)) return true;
    }
    return false;
}

// Nothing is collected before this succeeds, so the slots hold nothing worth keeping.
void AdoptSeed(BuildingLane* lane)
{
    ArchiveSeed* seed = &lane->seed;
    if (lane->adoptedRequest == lane->nextRequest ||
        !InterlockedCompareExchange(&seed->ready, 0, 0) || seed->request != lane->nextRequest) return;
    ClearSeries(lane);
    for (int i = 0; i < seed->identityCount && i < lane->spec->capacity; ++i)
    {
        const HistoryPersistenceIdentity* source = &seed->identities[i];
        Series* series = &lane->series[i];
        LaneHistory* history = seed->histories[i];
        void* annex = seed->annexes[i];
        seed->histories[i] = NULL;
        seed->annexes[i] = NULL;
        if (!history) history = (LaneHistory*)calloc(1, sizeof(LaneHistory));
        if (!annex && lane->spec->annexSize) annex = calloc(1, lane->spec->annexSize);
        if (!history || (lane->spec->annexSize && !annex) || !DecodeIdentity(lane->spec, source->definition, series->definition,
                                        sizeof(series->definition), &series->type))
        {
            free(history);
            free(annex);
            continue;
        }
        series->used = series->identityQueued = 1;
        series->history = history;
        series->annex = annex;
        series->loadState = lane->context.loadState;
        series->logicalId = source->logicalId;
        series->generation = source->generation;
        series->qx = source->quantizedX;
        series->qz = source->quantizedZ;
        series->signature = source->signature;
        IndexIdentity(lane, series);
        series->closedOrdinal = -2;
    }
    lane->nextLogicalId = seed->nextLogicalId;
    lane->adoptedRequest = lane->nextRequest;
    InterlockedExchange(&lane->ready, 1);
}

// --- Reporter thread ----------------------------------------------------------------------------

void FlushSidecar(BuildingLane* lane)
{
    Reporter* reporter = &lane->reporter;
    if (!reporter->sidecarDirty) return;
    HistoryPersistenceLane files = Files(lane);
    if (HistoryPersistenceSaveSidecar(&files, reporter->folder, reporter->identities,
                                      reporter->identityCount, reporter->nextLogicalId))
        reporter->sidecarDirty = 0;
    else ArchiveFailed(lane, &lane->ioErrors); // tried again on the next pump
}

void PumpIdentityEvents(BuildingLane* lane)
{
    Reporter* reporter = &lane->reporter;
    HistoryPersistenceLane files = Files(lane);
    for (int count = 0; count < lane->eventCapacity; ++count)
    {
        LONG read = lane->eventRead;
        if (read == InterlockedCompareExchange(&lane->eventWrite, 0, 0)) break;
        IdentityEvent* event = &lane->events[read & (lane->eventCapacity - 1)];
        if (!InterlockedCompareExchange(&event->ready, 0, 0)) break;
        char resolved[LANE_FOLDER_CAPACITY] = {};
        if (event->loadState == reporter->loadState &&
            HistoryPersistenceResolveFolder(&files, event->folder, resolved, sizeof(resolved)) &&
            _stricmp(resolved, reporter->folder) == 0 &&
            HistoryPersistenceMergeIdentity(reporter->identities, &reporter->identityCount,
                                            lane->spec->capacity, &reporter->nextLogicalId,
                                            &event->identity, event->replacedLogicalId))
            reporter->sidecarDirty = 1;
        MemoryBarrier();
        InterlockedExchange(&event->ready, 0);
        InterlockedExchange(&lane->eventRead, read + 1);
    }
    FlushSidecar(lane);
}

void WriteClosedRows(BuildingLane* lane, int limit)
{
    HistoryPersistenceAppendRows(Files(lane), lane->rows, lane->rowCapacity,
                                 &lane->rowRead, &lane->rowWrite, limit,
        [lane](const ClosedRow& closed) {
            HistoryPersistenceRow* row = &lane->reporter.row;
            memset(row, 0, sizeof(*row));
            row->loadState = closed.loadState;
            row->logicalId = closed.logicalId;
            row->generation = closed.generation;
            row->samples = closed.intervals > INT_MAX ? INT_MAX : (int)closed.intervals;
            row->complete = 1;
            row->weight = row->completeScanWeight = closed.weight;
            row->quantizedX = closed.qx;
            row->quantizedZ = closed.qz;
            row->signature = closed.signature;
            CopyFixed(closed.folder, row->folder, sizeof(row->folder));
            CopyFixed(closed.epoch, row->epoch, sizeof(row->epoch));
            CopyFixed(closed.definition, row->definition, sizeof(row->definition));
            FillRow(lane->spec, &closed.day, row);
            return row;
        },
        [lane](const ClosedRow&, bool ok, const char*) {
            if (!ok) ArchiveFailed(lane, &lane->ioErrors);
        });
}

void WriteEvents(BuildingLane* lane, int limit)
{
    if (!lane->closed) return;
    HistoryPersistenceAppendRows(Files(lane), lane->closed, LANE_ANNEX_RING,
                                 &lane->closedRead, &lane->closedWrite, limit,
        [lane](const ClosedEvent& closed) {
            HistoryPersistenceRow* row = &lane->reporter.row;
            memset(row, 0, sizeof(*row));
            row->loadState = closed.loadState;
            row->logicalId = closed.logicalId;
            row->generation = closed.generation;
            row->year = closed.event.year;
            row->day = closed.event.day;
            row->samples = closed.event.samples;
            row->complete = 1;
            row->weight = row->completeScanWeight = 1.0;
            row->resourceCount = closed.event.metricCount;
            memcpy(row->resources, closed.event.metrics, sizeof(closed.event.metrics));
            CopyFixed(closed.folder, row->folder, sizeof(row->folder));
            CopyFixed(closed.epoch, row->epoch, sizeof(row->epoch));
            CopyFixed(closed.event.definition, row->definition, sizeof(row->definition));
            return row;
        },
        [lane](const ClosedEvent&, bool ok, const char*) {
            if (!ok) ArchiveFailed(lane, &lane->ioErrors);
        });
}

// A row that belongs to nobody in the table is not an error; its slot was given to another.
bool AddArchiveRow(BuildingLane* lane, const HistoryPersistenceRow* row, int sourceRank)
{
    Reporter* reporter = &lane->reporter;
    LaneDay day;
    const bool event = lane->spec->annexRow && lane->spec->annexRow(NULL, row);
    if (!event && !ReadRow(lane->spec, row, &day)) return false;
    if (!HistoryPersistenceProjectRow(&reporter->projection, sourceRank, row->year, row->day) ||
        !reporter->archive.replaying) return true;
    const int i = reporter->archiveIndex.findKey(row->logicalId);
    if (i >= 0)
    {
        const HistoryPersistenceIdentity* identity = &reporter->identities[i];
        if (identity->logicalId != row->logicalId || identity->generation != row->generation) return true;
        if (event)
        {
            void** annex = &lane->seed.annexes[i];
            if (!*annex) *annex = calloc(1, lane->spec->annexSize);
            return *annex && lane->spec->annexRow(*annex, row);
        }
        char definition[LANE_DEFINITION_CAPACITY];
        int type = 0;
        if (!DecodeIdentity(lane->spec, identity->definition, definition, sizeof(definition), &type) ||
            strcmp(definition, row->definition) != 0) return false;
        LaneHistory** history = &lane->seed.histories[i];
        if (!*history) *history = (LaneHistory*)calloc(1, sizeof(LaneHistory));
        if (!*history) return false;
        LaneAddDay(*history, &day);
        return true;
    }
    return true;
}

void PumpArchiveSeed(BuildingLane* lane)
{
    Reporter* reporter = &lane->reporter;
    if (!reporter->archiveLoading) return;
    HistoryPersistenceLane files = Files(lane);
    for (int lines = 0; lines < HISTORY_PERSISTENCE_ARCHIVE_LINES_PER_PUMP; ++lines)
    {
        int result = HistoryPersistenceReadArchiveLine(&reporter->archive);
        bool survey = !reporter->archive.replaying;
        if (!result && survey)
        {
            HistoryPersistenceBeginReplay(&reporter->archive, &reporter->projection);
            continue;
        }
        if (!result)
        {
            reporter->archiveLoading = 0;
            lane->seed.request = reporter->request;
            lane->seed.identityCount = reporter->identityCount;
            lane->seed.nextLogicalId = reporter->nextLogicalId;
            memcpy(lane->seed.identities, reporter->identities, sizeof(lane->seed.identities));
            MemoryBarrier();
            InterlockedExchange(&lane->seed.ready, 1);
            return;
        }
        // A damaged row costs that row, and an unreadable file costs that file.
        bool parsed = result > 0 && HistoryPersistenceParseSchema1Row(
            &files, reporter->archive.line, reporter->archive.lineLength, &reporter->row);
        if (result < 0) HistoryPersistenceCloseArchive(&reporter->archive);
        if (parsed && survey)
        {
            // An unknown ID still raises nextLogicalId. A known one can only
            // change the generation of its own entry, never its slot or key.
            int i = reporter->archiveIndex.findKey(reporter->row.logicalId);
            if (HistoryPersistenceNoteArchivedRow(i < 0 ? NULL : &reporter->identities[i], i < 0 ? 0 : 1,
                                                  &reporter->nextLogicalId, &reporter->row))
                reporter->sidecarDirty = 1;
        }
        if ((!parsed || !AddArchiveRow(lane, &reporter->row, reporter->archive.currentFileRank)) &&
            survey) ArchiveFailed(lane, &lane->ioErrors);
    }
}

// This context cannot be opened yet. Collection stays closed until it can.
void RetryContext(BuildingLane* lane, const ContextRequest* request)
{
    ArchiveFailed(lane, &lane->ioErrors);
    lane->reporter.request = 0;
    lane->reporter.retryAt = GetTickCount64() + 5000;
    lane->reporter.retryRequest = request->request;
}

void AdoptContext(BuildingLane* lane)
{
    Reporter* reporter = &lane->reporter;
    ContextRequest request;
    if (!CopyContextRequest(lane, &request) || !request.request ||
        (request.request == reporter->request && reporter->contextResolved) ||
        (request.request == reporter->retryRequest && GetTickCount64() < reporter->retryAt)) return;
    // The collector closed the last context before it asked for this one. All of it goes to
    // disk first: what is read below decides which ids are free.
    PumpIdentityEvents(lane);
    WriteClosedRows(lane, lane->rowCapacity);
    WriteEvents(lane, LANE_ANNEX_RING);
    HistoryPersistenceCloseArchive(&reporter->archive);
    // Whoever asked for this has done with the last seed, taken or not.
    InterlockedExchange(&lane->seed.ready, 0);
    for (int i = 0; i < LANE_MAX_BUILDINGS; ++i)
    {
        free(lane->seed.histories[i]);
        free(lane->seed.annexes[i]);
        lane->seed.histories[i] = NULL;
        lane->seed.annexes[i] = NULL;
    }
    memset(reporter, 0, sizeof(*reporter));
    reporter->archive.file = INVALID_HANDLE_VALUE;
    reporter->request = request.request;
    reporter->loadState = request.loadState;
    HistoryPersistenceInitProjection(&reporter->projection, request.year, request.day);
    HistoryPersistenceLane files = Files(lane);
    // A folder may not resolve while its link is being written. Asked again next pump.
    if (!HistoryPersistenceResolveFolder(&files, request.folder, reporter->folder,
                                         sizeof(reporter->folder))) return;
    reporter->contextResolved = 1;
    InterlockedExchange(&lane->archiveHealthy, 1); // of this context, not of the last one
    HistoryPersistenceSidecarState sidecar = HISTORY_SIDECAR_UNREADABLE;
    if (!HistoryPersistenceLoadSidecar(&files, reporter->folder, reporter->identities,
                                       lane->spec->capacity, &reporter->identityCount,
                                       &reporter->nextLogicalId, &sidecar))
        ArchiveFailed(lane, &lane->ioErrors);
    if (sidecar != HISTORY_SIDECAR_VALID)
    {
        if (!HistoryPersistenceIsolateIdentities(&files, reporter->folder, sidecar,
                                                 &reporter->nextLogicalId))
        {
            RetryContext(lane, &request);
            return;
        }
        if ((sidecar == HISTORY_SIDECAR_CORRUPT || reporter->nextLogicalId > 1) && lane->host->log)
            lane->host->log("stats %s: identity table for %s is %s; earlier rows are kept on disk "
                            "but not shown, new identities start at %s%04d", lane->spec->tag,
                            reporter->folder,
                            sidecar == HISTORY_SIDECAR_CORRUPT ? "corrupt" : "missing",
                            lane->spec->idPrefix, reporter->nextLogicalId);
    }
    if (!HistoryPersistenceBeginArchive(&files, reporter->folder, &reporter->archive))
    {
        RetryContext(lane, &request);
        return;
    }
    // No new identities can be issued before this seed is ready. AdoptContext
    // zeroes this index with the reporter and drains all earlier events first.
    for (int i = 0; i < reporter->identityCount; ++i)
        reporter->archiveIndex.putKey(reporter->identities[i].logicalId, i);
    reporter->archiveLoading = 1;
}
} // namespace

BuildingLane* LaneCreate(const TsmHost* host, const LaneSpec* spec)
{
    if (!host || !host->readablePtr || !host->baseDir || !spec || spec->capacity < 1 ||
        spec->capacity > LANE_MAX_BUILDINGS || spec->metricCount < 1 ||
        spec->metricCount > LANE_MAX_METRICS || !spec->annexSize != !spec->annexRow ||
        !spec->annexBytes != !spec->annexLimit || spec->annexLimit > spec->annexSize) return NULL;
    BuildingLane* lane = (BuildingLane*)calloc(1, sizeof(BuildingLane));
    if (!lane) return NULL;
    // Every building closes its day on the same tick. Keep the old minimum for
    // small families and the same four days of headroom for the larger ones.
    int slots = 256;
    while (slots < spec->capacity) slots *= 2;
    lane->rowCapacity = slots * 4;
    lane->eventCapacity = slots * 2;
    lane->series = (Series*)calloc(spec->capacity, sizeof(Series));
    lane->rows = (ClosedRow*)calloc(lane->rowCapacity, sizeof(ClosedRow));
    lane->events = (IdentityEvent*)calloc(lane->eventCapacity, sizeof(IdentityEvent));
    if (!lane->series || !lane->rows || !lane->events ||
        (spec->annexSize && !(lane->closed = (ClosedEvent*)calloc(LANE_ANNEX_RING, sizeof(ClosedEvent)))))
    {
        free(lane->events);
        free(lane->rows);
        free(lane->series);
        free(lane);
        return NULL;
    }
    lane->host = host;
    lane->spec = spec;
    lane->reporter.archive.file = INVALID_HANDLE_VALUE;
    lane->nextLogicalId = 1;
    lane->gapOrdinal = -1;
    lane->archiveHealthy = 1;
    return lane;
}

bool LaneOpen(const BuildingLane* lane) { return lane && lane->open != 0; }

void LaneBeginDispatch(BuildingLane* lane, const LaneDispatchContext* context)
{
    if (!lane) return;
    InterlockedExchange(&lane->open, 0);
    const bool settled = context && context->contextSettled && context->loadState &&
        HistoryPersistenceSafeComponent(context->folder, sizeof(context->folder)) &&
        HistoryPersistenceSafeComponent(context->epoch, sizeof(context->epoch));
    InterlockedExchange64(&lane->settledLoad, settled ? context->loadState : 0);
    if (!settled)
    {
        NoteUnsettled(lane, context);
        return; // everything is kept: the same context may come back
    }
    if (context->loadState != lane->activeLoadState ||
        strcmp(lane->activeEpoch, context->epoch) != 0)
    {
        CloseAll(lane, true);
        ClearSeries(lane);
        InterlockedExchange(&lane->ready, 0);
        lane->nextLogicalId = 1;
        lane->gapOrdinal = -1;
        lane->dateValid = lane->pendingGap = 0;
        lane->activeLoadState = context->loadState;
        CopyFixed(context->folder, lane->activeFolder, sizeof(lane->activeFolder));
        CopyFixed(context->epoch, lane->activeEpoch, sizeof(lane->activeEpoch));
        Publish(lane);
        RequestContext(lane, context);
    }
    lane->context = *context;
    AdoptSeed(lane);
    if (!lane->ready || !PrepareDate(lane, context->year, context->day)) return;
    lane->unidentified = 0;
    for (int i = 0; i < lane->extent; ++i) lane->series[i].seen = 0;
    InterlockedExchange(&lane->open, 1);
}

// In a pause there is nothing to miss. A length that is not a number spoils every building
// when the dispatch ends.
static bool TimePassed(const BuildingLane* lane) { return lane->context.elapsedWeight > 0.0; }

LaneSample* LaneHeldSample(BuildingLane* lane, void* building, int type)
{
    Series* s = LaneOpen(lane) ? FindByAddress(lane, building) : NULL;
    return s && s->hasSample && s->type == type ? &s->held : NULL;
}

void LaneObserve(BuildingLane* lane, void* building, LaneOutcome outcome, const LaneSample* sample)
{
    if (!LaneOpen(lane)) return;
    if (outcome != LANE_SAMPLED)
    {
        Series* known = FindByAddress(lane, building);
        // After a load nobody has an address yet, and one that is not run now still stands there.
        // One that is torn down now did, and whoever builds there next does not inherit.
        if (!known && (outcome == LANE_SUSPENDED || (outcome == LANE_DEMOLISHED && sample->definition[0])))
        {
            Series* seeded = FindByIdentity(lane, sample, LaneSignature(sample->definition, sample->type));
            if (BindSeeded(lane, seeded, building)) known = seeded;
        }
        if (outcome == LANE_UNREADABLE) InterlockedIncrement64(&lane->invalidSamples);
        if (!known) { if (outcome == LANE_UNREADABLE) lane->unidentified = 1; return; }
        if (outcome == LANE_DEMOLISHED) { Retire(lane, known); return; }
        known->hasSample = false;
        if (outcome == LANE_NOT_ELIGIBLE) return; // goes stale unless it comes back
        known->seen = 1;
        known->missed = 0;
        if (TimePassed(lane)) OpenBucket(lane, known)->gap = 1;
        if (lane->context.elapsedWeight != 0.0) known->hasLevel = 0;
        return;
    }
    Series* series = FindOrClaim(lane, building, sample);
    if (!series) return;
    if (sample != &series->held)
    {
        series->held = *sample;
        series->hasSample = true;
    }
    series->seen = 1;
    series->missed = 0;
    if (!series->identityQueued) PushIdentityEvent(lane, series);
    Bucket* bucket = OpenBucket(lane, series);
    double weight = lane->context.elapsedWeight;
    if (_finite(weight) && weight > 0.0)
    {
        AddInterval(lane->spec, bucket, sample, weight);
        AddLevelChange(lane->spec, series, sample, weight);
    }
    // In a pause the level stays that of the last tick. Whatever that tick still did after this
    // pass over the buildings shows first in a paused look, and belongs to the next interval.
    if (weight != 0.0 || !series->hasLevel)
    {
        series->hasLevel = sample->hasLevel;
        series->level = sample->level;
    }
}

void LaneObserveOther(BuildingLane* lane, void* building)
{
    if (!LaneOpen(lane)) return;
    Series* series = FindByAddress(lane, building);
    if (series) Retire(lane, series);
}

void LaneRecordUnread(BuildingLane* lane, void* building, bool mine)
{
    if (!LaneOpen(lane)) return;
    Series* series = building ? FindByAddress(lane, building) : NULL;
    if (!series)
    {
        if (mine || !building) lane->unidentified = 1;
        return;
    }
    if (series->seen) return; // it was sampled before whatever went wrong
    LaneObserve(lane, building, LANE_UNREADABLE, NULL);
}

void LaneEndDispatch(BuildingLane* lane)
{
    if (!LaneOpen(lane)) return;
    InterlockedExchange(&lane->open, 0);
    const double weight = lane->context.elapsedWeight;
    if (weight != 0.0) ForgetLevels(lane, true);
    // Not a number, or negative: time passed and how much is not known. Zero is a pause.
    if (!_finite(weight) || weight < 0.0) MarkDispatchIncomplete(lane);
    else
        for (int i = 0; i < lane->extent; ++i)
        {
            Series* series = &lane->series[i];
            if (!series->used || series->gone || series->seen) continue;
            if (weight > 0.0) series->hasSample = false;
            if (series->bucketOpen && weight > 0.0) series->bucket.gap = 1;
            else if (weight > 0.0) series->closedOrdinal = -2; // today has a gap before it is opened
            // It may be what could not be read, and unreadable is not demolished. And nothing goes
            // stale while time stands still.
            if (weight > 0.0 && !lane->unidentified && ++series->missed >= LANE_STALE_TICKS)
                Retire(lane, series);
        }
    Publish(lane);
}

void LaneAbortDispatch(BuildingLane* lane)
{
    if (!LaneOpen(lane)) return;
    lane->context.elapsedWeight = NAN;
    LaneEndDispatch(lane);
}

void* LaneAnnex(BuildingLane* lane, void* building)
{
    if (!LaneOpen(lane)) return NULL;
    Series* series = FindByAddress(lane, building);
    return series && series->seen ? series->annex : NULL;
}

void LaneAnnexChanged(BuildingLane* lane, void* building)
{
    Series* series = LaneOpen(lane) ? FindByAddress(lane, building) : NULL;
    if (series) series->changed = series->annexChanged = lane->dirty = true;
}

bool LanePushEvent(BuildingLane* lane, void* building, const LaneEvent* event)
{
    Series* series = LaneOpen(lane) && lane->closed ? FindByAddress(lane, building) : NULL;
    if (!series || event->metricCount < 1 || event->metricCount > LANE_EVENT_METRICS) return false;
    LONG write = lane->closedWrite;
    ClosedEvent* closed = &lane->closed[write & (LANE_ANNEX_RING - 1)];
    if ((unsigned)(write - InterlockedCompareExchange(&lane->closedRead, 0, 0)) >= LANE_ANNEX_RING ||
        InterlockedCompareExchange(&closed->ready, 0, 0)) return false;
    closed->loadState = series->loadState;
    closed->logicalId = series->logicalId;
    closed->generation = series->generation;
    closed->event = *event;
    CopyFixed(lane->activeFolder, closed->folder, sizeof(closed->folder));
    CopyFixed(lane->activeEpoch, closed->epoch, sizeof(closed->epoch));
    MemoryBarrier();
    InterlockedExchange(&closed->ready, 1);
    InterlockedExchange(&lane->closedWrite, write + 1);
    return true;
}

void LaneReporterPump(BuildingLane* lane)
{
    if (!lane) return;
    AdoptContext(lane);
    PumpArchiveSeed(lane);
    PumpIdentityEvents(lane);
    WriteClosedRows(lane, LANE_ROWS_PER_PUMP);
    WriteEvents(lane, LANE_ROWS_PER_PUMP);
}

bool LaneAssociateSave(const TsmHost* host, const LaneSpec* spec, BuildingLane* lane,
                       const char* sourceFolder, const char* destinationFolder, long long sourceState)
{
    if (!host || !spec) return false;
    HistoryPersistenceLane files = Files(host, spec, lane ? lane->reporter.loadState : 0);
    char lineage[LANE_FOLDER_CAPACITY] = {};
    if (!HistoryPersistenceAssociateSave(&files, sourceFolder, destinationFolder, lineage,
                                         sizeof(lineage), sourceState)) return false;
    // The open context's folder may just have been promoted, or its name given to another
    // republic, which it does not follow.
    if (lane && lane->reporter.loadState &&
        HistoryPersistenceResolveFolder(&files, lane->reporter.folder, lineage, sizeof(lineage)))
        CopyFixed(lineage, lane->reporter.folder, sizeof(lane->reporter.folder));
    return true;
}

const LaneHistory* LanePublishedHistory(const BuildingLane* lane, const void* building, long long load)
{
    if (!lane || !load || lane->settledLoad != load) return NULL;
    const int slot = lane->publishedIndex.find(building);
    if (slot < 0) return NULL;
    const Published& source = lane->published[slot];
    return source.building == building && source.loadState == load ? source.history : NULL;
}

bool LaneCopyBuilding(BuildingLane* lane, void* building, LaneRenderBuilding* out)
{
    if (!lane || !building || !out) return false;
    for (int attempt = 0; attempt < 1000; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&lane->publishSequence, 0, 0);
        if (before & 1) { YieldProcessor(); continue; }
        const LONG64 settled = InterlockedCompareExchange64(&lane->settledLoad, 0, 0);
        bool found = false;
        do
        {
            const int i = lane->publishedIndex.find(building);
            if (i < 0 || i >= lane->spec->capacity) break;
            const Published* source = &lane->published[i];
            if (source->building != building || !source->history || source->loadState != settled) continue;
            found = true;
            out->building = source->building;
            out->loadState = source->loadState;
            out->logicalId = source->logicalId;
            out->generation = source->generation;
            out->type = source->type;
            memcpy(out->definition, source->definition, sizeof(out->definition));
            out->history = *source->history;
            _snprintf_s(out->displayId, sizeof(out->displayId), _TRUNCATE, "%s%04d",
                        lane->spec->idPrefix, out->logicalId);
        } while (false);
        MemoryBarrier();
        if (before == InterlockedCompareExchange(&lane->publishSequence, 0, 0)) return found;
    }
    return false;
}

bool LaneCopyAnnex(BuildingLane* lane, void* building, LaneAnnexOwner* owner, void* out, size_t size)
{
    if (!lane || !building || !owner || !out || size != AnnexLimit(lane->spec)) return false;
    for (int attempt = 0; attempt < 1000; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&lane->publishSequence, 0, 0);
        if (before & 1) { YieldProcessor(); continue; }
        const LONG64 settled = InterlockedCompareExchange64(&lane->settledLoad, 0, 0);
        bool found = false;
        do
        {
            const int i = lane->publishedIndex.find(building);
            if (i < 0 || i >= lane->spec->capacity) break;
            const Published* source = &lane->published[i];
            if (source->building != building || !source->annex || source->loadState != settled) continue;
            const size_t bytes = source->annexBytes;
            if (bytes > size) break; // bound even a torn snapshot before the copy
            found = true;
            owner->bytes = bytes;
            owner->loadState = source->loadState;
            owner->logicalId = source->logicalId;
            owner->generation = source->generation;
            owner->type = source->type;
            memcpy(owner->definition, source->definition, sizeof(owner->definition));
            memcpy(out, source->annex, bytes);
        } while (false);
        MemoryBarrier();
        if (before == InterlockedCompareExchange(&lane->publishSequence, 0, 0)) return found;
    }
    return false;
}

int LaneListBuildings(BuildingLane* lane, void** out, int limit)
{
    if (!lane || !out) return 0;
    for (int attempt = 0; attempt < 1000; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&lane->publishSequence, 0, 0);
        if (before & 1) { YieldProcessor(); continue; }
        const LONG64 settled = InterlockedCompareExchange64(&lane->settledLoad, 0, 0);
        int count = 0;
        for (int i = 0; i < lane->spec->capacity && count < limit; ++i)
            if (lane->published[i].building && lane->published[i].loadState == settled)
                out[count++] = lane->published[i].building;
        MemoryBarrier();
        if (before == InterlockedCompareExchange(&lane->publishSequence, 0, 0)) return count;
    }
    return 0;
}

int LaneSlots(const BuildingLane* lane) { return lane ? lane->spec->capacity : 0; }

int LaneCopyRecent(BuildingLane* lane, int slot, LaneRecentBuilding* out, int maxDays)
{
    if (maxDays <= 0 || maxDays > LANE_RECENT_DAYS) return 0;
    if (!lane || !out || slot < 0 || slot >= lane->spec->capacity) return 0;
    for (int attempt = 0; attempt < 64; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&lane->publishSequence, 0, 0);
        if (before & 1) { YieldProcessor(); continue; }
        const LONG64 settled = InterlockedCompareExchange64(&lane->settledLoad, 0, 0);
        const Published* source = &lane->published[slot];
        const LaneHistory* history = source->history;
        const bool found = settled && source->building && history && source->loadState == settled;
        if (found)
        {
            out->building = source->building;
            out->loadState = source->loadState;
            out->logicalId = source->logicalId;
            out->generation = source->generation;
            out->type = source->type;
            memcpy(out->definition, source->definition, sizeof(out->definition));
            // Read while it may be written: held to its bounds before it is used as one.
            int count = history->dayCount;
            if (count < 0) count = 0;
            if (count > LANE_RENDER_DAYS) count = LANE_RENDER_DAYS;
            out->dayCount = count < maxDays ? count : maxDays;
            memcpy(out->days, history->days + (count - out->dayCount), sizeof(LaneDay) * (size_t)out->dayCount);
        }
        MemoryBarrier();
        if (before != InterlockedCompareExchange(&lane->publishSequence, 0, 0)) continue;
        if (!found) return 0;
        out->definition[sizeof(out->definition) - 1] = 0;
        _snprintf_s(out->displayId, sizeof(out->displayId), _TRUNCATE, "%s%04d", lane->spec->idPrefix, out->logicalId);
        return 1;
    }
    return -1;
}

void LaneRecordRenderFault(BuildingLane* lane) { if (lane) InterlockedIncrement64(&lane->renderFaults); }

void LaneGetHealth(BuildingLane* lane, LaneHealth* out)
{
    memset(out, 0, sizeof(*out));
    if (!lane) return;
    out->enabled = 1;
    out->ready = InterlockedCompareExchange(&lane->ready, 0, 0);
    out->archiveHealthy = InterlockedCompareExchange(&lane->archiveHealthy, 0, 0);
    out->live = InterlockedCompareExchange(&lane->live, 0, 0);
    out->invalidSamples = (unsigned long long)InterlockedCompareExchange64(&lane->invalidSamples, 0, 0);
    out->overflows = (unsigned long long)InterlockedCompareExchange64(&lane->overflows, 0, 0);
    out->droppedRows = (unsigned long long)InterlockedCompareExchange64(&lane->droppedRows, 0, 0);
    out->ioErrors = (unsigned long long)InterlockedCompareExchange64(&lane->ioErrors, 0, 0);
    out->renderFaults = (unsigned long long)InterlockedCompareExchange64(&lane->renderFaults, 0, 0);
}

bool LaneRowIsValid(const LaneSpec* spec, const HistoryPersistenceRow* row)
{
    LaneDay unused;
    return ReadRow(spec, row, &unused);
}

void LaneSpanAdd(LaneSpan* span, const LaneDay* day)
{
    const long long ordinal = (long long)day->year * 365 + day->day;
    if (day->year < 0 || day->day < 0 || day->day >= 365) return;
    if (span->width < 1) span->width = 1;
    // Both producers deliver days in order. A total cannot take the same day twice.
    if (span->count && ordinal <= span->lastOrdinal) return;
    if (!span->count) span->firstOrdinal = ordinal;
    span->lastOrdinal = ordinal;
    // As wide as the shared planner says, whatever the gaps, which also bounds the count.
    HistoryBinningPlan plan;
    if (!HistoryBinningPlanRange(span->firstOrdinal, span->lastOrdinal, -1, -1, LANE_SPAN_FRAMES, &plan))
        return;
    while (span->width < plan.bucketWidth) WidenSpan(span);
    LaneSpanBucket* bucket = span->count ? &span->buckets[span->count - 1] : NULL;
    if (!bucket || bucket->bucket != ordinal / span->width)
    {
        if (span->count >= LANE_SPAN_FRAMES) return;
        bucket = &span->buckets[span->count++];
        memset(bucket, 0, sizeof(*bucket));
        bucket->bucket = ordinal / span->width;
        bucket->year = day->year;
        bucket->day = day->day;
    }
    ++bucket->observedDays;
    bucket->lastOrdinal = (int)ordinal;
    for (int i = 0; i < LANE_MAX_METRICS; ++i)
    {
        if (day->values[i].quantity < 0.0f) continue;
        bucket->values[i].quantity += day->values[i].quantity;
        bucket->values[i].capacity += day->values[i].capacity;
        ++bucket->values[i].days;
    }
}

void LaneAddDay(LaneHistory* history, const LaneDay* day)
{
    // The same order the span insists on, so the tail and the span hold the same days.
    if (history->dayCount)
    {
        const LaneDay* last = &history->days[history->dayCount - 1];
        if ((long long)day->year * 365 + day->day <= (long long)last->year * 365 + last->day) return;
    }
    if (history->dayCount == LANE_RENDER_DAYS)
        memmove(history->days, history->days + 1, sizeof(history->days[0]) * --history->dayCount);
    history->days[history->dayCount++] = *day;
    LaneSpanAdd(&history->span, day);
}

bool LaneSpanAverage(const LaneSpanBucket* bucket, int metric, double* quantity, double* capacity,
                     int* days)
{
    if (!bucket || metric < 0 || metric >= LANE_MAX_METRICS || bucket->values[metric].days <= 0)
        return false;
    const LaneSpanValue* value = &bucket->values[metric];
    *quantity = HistoryBinningAverage(value->quantity, value->days, -1.0);
    *capacity = HistoryBinningAverage(value->capacity, value->days, -1.0);
    *days = value->days;
    return FiniteNonnegative(*quantity) && FiniteNonnegative(*capacity);
}

bool LaneSelfTest(const TsmHost* host, const LaneSpec* spec)
{
    if (!HistoryPersistenceProjectionSelfTest() || !spec->validateRow) return false;
    int type = -1;
    for (int i = 0; i < 512 && type < 0; ++i) if (spec->typeBelongs(i)) type = i;
    if (type < 0) return false;

    // The signature is written to disk and checked on every load.
    if (LaneSignature("kino", 22) != 0x60DEF5DF279D3E24ULL ||
        LaneSignature("kino", 22) == LaneSignature("kino", 23)) return false;
    HistoryPersistenceIdentity identity = {};
    identity.logicalId = identity.generation = 1;
    identity.signature = LaneSignature("some_building", type);
    if (!EncodeIdentity("some_building", type, identity.definition, sizeof(identity.definition)) ||
        !ValidateIdentity(&identity, (void*)spec)) return false;
    ++identity.signature;
    if (ValidateIdentity(&identity, (void*)spec)) return false;

    // Ten for one part of the day and forty for three is 32.5. A metric that was not measured
    // for all of the day is missing from it, and a day with a gap has none at all.
    Bucket bucket = {};
    bucket.year = 1;
    bucket.day = 2;
    LaneSample sample = {};
    for (int i = 0; i < spec->metricCount; ++i) sample.values[i] = { 10.0, 80.0, true };
    AddInterval(spec, &bucket, &sample, 1.0);
    for (int i = 0; i < spec->metricCount; ++i) sample.values[i].quantity = 40.0;
    sample.values[spec->metricCount - 1].measured = false;
    AddInterval(spec, &bucket, &sample, 3.0);
    LaneDay day, spoiled;
    if (!BuildDay(spec, &bucket, &day) || day.values[0].quantity != 32.5f ||
        day.values[0].capacity != 80.0f || day.values[spec->metricCount - 1].quantity >= 0.0f)
        return false;
    bucket.gap = 1;
    if (BuildDay(spec, &bucket, &spoiled) || spoiled.values[0].quantity >= 0.0f) return false;

    // Through a row and back, without the metric that was not measured, and with a zero.
    static HistoryPersistenceRow row, parsed;
    HistoryPersistenceLane files = Files(host, spec, 0);
    memset(&row, 0, sizeof(row));
    row.logicalId = row.generation = row.samples = row.complete = 1;
    row.weight = row.completeScanWeight = 4.0;
    CopyFixed("E1", row.epoch, sizeof(row.epoch));
    CopyFixed("some_building", row.definition, sizeof(row.definition));
    day.values[0].quantity = 0.0f;
    FillRow(spec, &day, &row);
    char line[4096];
    size_t length = 0;
    LaneDay read;
    if (row.resourceCount != spec->metricCount - 1 ||
        !HistoryPersistenceFormatSchema1Row(&files, &row, line, sizeof(line), &length) ||
        !HistoryPersistenceParseSchema1Row(&files, line, length, &parsed) ||
        !ReadRow(spec, &parsed, &read) || memcmp(&read, &day, sizeof(day)) != 0) return false;
    row.resources[0].unitKind = row.resources[0].unitKind == STATS_UNIT_HEAT ? STATS_UNIT_MASS
                                                                             : STATS_UNIT_HEAT;
    if (LaneRowIsValid(spec, &row)) return false;
    FillRow(spec, &day, &row);
    row.resources[0].quantity = NAN;
    if (LaneRowIsValid(spec, &row)) return false;

    // Four years with every tenth day missing and one metric on even days only: every bin has
    // the plain average of the days in it, and the tail the newest days.
    static LaneHistory history;
    static double totals[4 * 365];
    memset(&history, 0, sizeof(history));
    for (int ordinal = 0; ordinal < 4 * 365; ++ordinal)
    {
        totals[ordinal] = 0.0;
        if (ordinal % 10 == 3) continue;
        ClearDay(&day, ordinal / 365, ordinal % 365);
        day.values[0].quantity = (float)(ordinal % 97);
        if (ordinal % 2 == 0) day.values[1].quantity = 8.0f;
        LaneAddDay(&history, &day);
        LaneAddDay(&history, &day); // the second time is not another day
        totals[ordinal] = ordinal % 97;
    }
    if (history.span.width != 16 || history.dayCount != LANE_RENDER_DAYS ||
        history.days[LANE_RENDER_DAYS - 1].day != 364 || history.span.firstOrdinal != 0 ||
        history.span.lastOrdinal != 4 * 365 - 1) return false;
    for (int i = 0; i < history.span.count; ++i)
    {
        const LaneSpanBucket* bin = &history.span.buckets[i];
        double total = 0.0, quantity = 0.0, capacity = 0.0;
        int days = 0, even = 0, measured = 0, last = -1;
        for (int ordinal = i * 16; ordinal < (i + 1) * 16 && ordinal < 4 * 365; ++ordinal)
        {
            if (ordinal % 10 == 3) continue;
            total += totals[ordinal];
            ++days;
            even += ordinal % 2 == 0;
            last = ordinal;
        }
        if (bin->bucket != i || bin->observedDays != days || bin->lastOrdinal != last ||
            !LaneSpanAverage(bin, 0, &quantity, &capacity, &measured) || measured != days ||
            quantity != total / days ||
            !LaneSpanAverage(bin, 1, &quantity, &capacity, &measured) || measured != even ||
            quantity != 8.0) return false;
    }
    return true;
}
