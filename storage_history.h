// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_STORAGE_HISTORY_H
#define TESMIO_STORAGE_HISTORY_H

#include <stddef.h>

struct TsmHost;

// Warehouses and stations tracked per family. One past the cap costs that one
// building its history and nobody else's; see FindIdentity in either collector.
#define STORAGE_MAX_BUILDINGS 256
// The first MAX_BUILDINGS operational buildings of a dispatch are sampled as they
// come; past that only buildings already being tracked are. Twice the cap is
// therefore always enough room for every tracked one.
#define STORAGE_MAX_SAMPLES (STORAGE_MAX_BUILDINGS * 2)
// Dispatches a building must go unseen before its slot may be reused, or its open
// day given up on. Matches the mine lane and the factory identities.
#define STORAGE_IDENTITY_STALE_TICKS 30
// One dispatch can announce every tracked building at once.
#define STORAGE_IDENTITY_EVENT_CAPACITY 1024
#define STORAGE_MAX_RECORDS 16
#define STORAGE_MAX_ENTRIES_PER_RECORD 64
#define STORAGE_MAX_TOTAL_ENTRIES 128
#define STORAGE_RING_CAPACITY 1024
#define STORAGE_LINE_CAPACITY 65536
#define STORAGE_HISTORY_FILE_CAPACITY 1024
#define STORAGE_HISTORY_LINES_PER_PUMP 512
#define STORAGE_RESOURCE_NAME_CAPACITY 64
#define STORAGE_DEFINITION_CAPACITY 256
#define STORAGE_FOLDER_CAPACITY 80
#define STORAGE_EPOCH_CAPACITY 64
// The DAILY tail: the most recent 64 closed days, at full one-day resolution. "This month"
// and "Last month" reach back 62 days at most, so both are always answered day by day and
// never by a bucket that reaches into the month next to them.
#define STORAGE_RENDER_DAYS 64
// The SPAN ring: the WHOLE archive, binned. 96 rather than any other number
// because that is STATS_RENDER_FULL_DAYS, the budget the factory lane already
// bins to - four lanes drawing the same archive at two different resolutions
// would be a chart that disagrees with itself.
//
// 96 is also the smallest number that survives contact with a real save, and
// the reason is easy to get wrong. Widths are powers of two, so at ~981 archived
// days a 64-frame ring and a 96-frame ring choose the SAME width, 16 - a 64-slot
// ring looks like a free third off the memory for identical resolution. It is
// not free: 64 frames hold width 16 only to about 1024 days, roughly 40 in-game
// days from there, and the chart would fall to month-wide averages inside an
// hour of play. Measured, at 96 frames: 365 days -> width 4, 981 -> 16, and
// width 16 holds to about 1520 days (4.2 years) before it becomes 32.
//
// What that buys the reader, measured on a 981-day archive: 62 buckets across
// the whole history, and a "This year" selection resolves to 22 points of about
// a fortnight each. It is not daily, and it is not meant to be - the daily tail
// beside it is. It IS the difference between seeing one year and seeing two months.
#define STORAGE_RENDER_SPAN_FRAMES 96

enum StorageUnitKind
{
    STORAGE_UNIT_UNKNOWN = 0,
    STORAGE_UNIT_MASS = 1,
    STORAGE_UNIT_VOLUME = 2,
    STORAGE_UNIT_ELECTRIC = 3,
    STORAGE_UNIT_HEAT = 4,
    STORAGE_UNIT_COUNT = 5
};

struct StorageHistoryConfig
{
    int enabled;
    unsigned char* exeBase;
    void* nativeWater;
    void* nativeUsageWater;
    unsigned resourceVectorRva;
    unsigned resourceStride;
    unsigned buildingTypeDescOffset;
    unsigned typeDescTypeOffset;
    unsigned typeDescNameOffset;
    unsigned buildingDefinitionOffset;
    unsigned serializationIndexOffset;
    unsigned positionXOffset;
    unsigned positionZOffset;
    unsigned completionOffset;
    unsigned demolishedOffset;
    unsigned storageVectorOffset;
};

// All fields are scalar dispatch-level evidence acquired once by stats.cpp.
struct StorageDispatchContext
{
    long long loadState;
    long long observationTick;
    int contextSettled;
    int year;
    int day;
    double elapsedWeight;
    char folder[STORAGE_FOLDER_CAPACITY];
    char epoch[STORAGE_EPOCH_CAPACITY];
};

struct StorageRenderResource
{
    unsigned long long key;
    int unitKind;
    char name[STORAGE_RESOURCE_NAME_CAPACITY];
};

struct StorageRenderValue
{
    double quantity;
    double capacity;
    unsigned char present;
};

struct StorageRenderDay
{
    int year;
    int day;
    int complete;
    char epoch[STORAGE_EPOCH_CAPACITY];
    StorageRenderValue values[STORAGE_MAX_TOTAL_ENTRIES];
};

// One binned frame of the span ring: TOTALS and COUNTS, never averages.
//
// Storing the total is what makes the ring rebinnable IN PLACE. Bucket indices
// are absolute (ordinal / width) and widths are powers of two, so when the ring
// fills and the width doubles, bucket b at width w merges into bucket b/2 at
// width 2w - exactly, with no boundary moving and no day landing anywhere it
// would not have landed had the wider width been in force all along. Two totals
// add; two averages cannot be merged without the counts anyway. That identity is
// the whole reason this lane needs no range-request channel and never rereads
// the archive: the ring it already has IS the wider ring.
//
// `observations` is per RESOURCE, not per bucket, because a resource can be
// absent on a day the building recorded (an incomplete day, or a resource not
// stocked yet). Dividing by the bucket's day count instead would drag a series
// down toward zero for every day one of its neighbours happened to be measured
// on and it was not.
struct StorageSpanValue
{
    double quantityTotal;
    double capacityTotal;
    int observations;
    // Of those days. An average over weeks cannot say that one of them was empty.
    unsigned short emptyDays;
    unsigned short fullDays;
};

// Empty is a day that reads 0.0 on the panel. Full is where the factory panel warns.
inline bool StorageDayIsEmpty(double quantity) { return quantity < 0.05; }
// Shared pools can report stock without a per-good allocation. A limit that
// reads 0.0 at panel precision cannot describe a useful fill percentage.
inline bool StorageHasCapacity(double capacity) { return capacity >= 0.05; }
inline bool StorageDayIsFull(double quantity, double capacity)
{
    return StorageHasCapacity(capacity) && quantity >= capacity * 0.95;
}

struct StorageSpanBucket
{
    long long bucket;   // ABSOLUTE index: ordinal / bucketWidth. See above.
    int year;           // representative calendar date - the bucket's first
    int day;            //   OBSERVED day, so a label never names a day with no data
    int observedDays;
    int lastOrdinal;    // its last observed day; with year/day, what the totals are OF
    StorageSpanValue values[STORAGE_MAX_TOTAL_ENTRIES];
};

struct StorageRenderBuilding
{
    void* building;
    long long loadState;
    int logicalId;
    int generation;
    int resourceCount;
    char displayId[8];
    char definition[STORAGE_DEFINITION_CAPACITY];
    StorageRenderResource resources[STORAGE_MAX_TOTAL_ENTRIES];
    int dayCount;
    StorageRenderDay days[STORAGE_RENDER_DAYS];
    // The full-span view, beside the daily tail rather than instead of it. The
    // renderer draws the tail whenever the selection fits inside it, so the
    // current month stays daily; the ring is what makes "This year" and "All"
    // mean more than the tail.
    //
    // durableStart/EndOrdinal are the first and last day this building has ANY
    // archived data for. They are what the date presets have to be computed
    // against: before this, storage and station passed -1/-1 and "This year"
    // silently meant "this year, within the days we happen to be holding".
    long long durableStartOrdinal;
    long long durableEndOrdinal;
    long long spanBucketWidth;   // days per bucket; always a power of two
    int spanCount;               // buckets in use; only OBSERVED buckets exist
    int spanReserved;
    StorageSpanBucket span[STORAGE_RENDER_SPAN_FRAMES];
};

struct StorageRenderSnapshot
{
    long long loadState;
    int buildingCount;
    unsigned long long invalidSamples;
    unsigned long long overflows;
    unsigned long long droppedRows;
    unsigned long long ioErrors;
    int archiveHealthy;
    // Allocated the first time a slot is used and then kept for the process, so a
    // reader inside the seqlock never sees one freed. At 500 KB each, a fixed array
    // for the full cap would be 125 MB per lane whatever the republic holds.
    StorageRenderBuilding* buildings[STORAGE_MAX_BUILDINGS];
};

// Diagnostic day accounting, shared by the storage and station collectors --
// they close buckets through identical logic, so they share one shape. NOTHING
// here changes what is collected, persisted or rendered. These counters exist
// only to make an already-existing silent behaviour visible: a bucket that comes
// out `complete = 0` renders every series absent for that day, and neither
// health line said so.
//
// A closed bucket is either complete or rejected, so
//     daysClosed == daysComplete + daysRejected
// is an exact invariant. Check it in the log; if it ever fails, a close path was
// added that does not report.
//
// The rejection CAUSES are deliberately NOT a partition and must not be read as
// one. `complete` is an AND over independent predicates, so a single bad day can
// fail several at once and the cause counters sum to >= daysRejected. Recording
// only a first cause would hide the other faults on the same day, which is the
// opposite of what this is for.
struct StorageDayHealth
{
    unsigned long long daysClosed;
    unsigned long long daysComplete;
    unsigned long long daysRejected;
    unsigned long long rejectedNoWeight;        // day had no eligible exposure at all
    unsigned long long rejectedInvalidSamples;  // >= 1 bad sample poisoned the whole day
    unsigned long long rejectedScanGap;         // eligible intervals != complete intervals
    unsigned long long rejectedResourceMath;    // a weighted mean was not finite
    unsigned long long rejectedResourceGap;     // a series was absent for some intervals
    unsigned long long invalidSamples;          // running total across all days
    unsigned long long overflows;
    unsigned long long droppedRows;
    unsigned long long ioErrors;
    int archiveHealthy;
};

// Init performs no game calls. The simulation-thread sampler guards its own reads with SEH.
bool StorageHistoryInit(const TsmHost* host, const StorageHistoryConfig* config);
void StorageHistorySetNativeWaterDescriptors(void* water, void* usageWater);
void StorageHistoryReset(void);
void StorageHistoryBeginDispatch(const StorageDispatchContext* context);
void StorageHistoryObserveBuilding(void* building, void* guardedTypeDescriptor, int primaryType);
void StorageHistoryObserveBuildingTypeChange(void* building, int primaryType);
void StorageHistoryEndDispatch(void);
void StorageHistoryAbortDispatch(void);

// Call only from the reporter thread. It owns directory creation, archive I/O and render publication.
void StorageHistoryReporterPump(void);
bool StorageHistoryAssociateSave(const char* sourceFolder, const char* destinationFolder,
                                  long long sourceState);
// `out` must be caller-owned persistent/static storage; do not put it on the stack.
bool StorageHistoryCopyBuildingForPointer(void* building, StorageRenderBuilding* out);
// Diagnostic only. `live` = type-5 storage buildings the collector saw operational
// on the most recent dispatch (i.e. "does this republic actually have a warehouse
// built"); `published` = buildings with a render-ready daily history. Both are
// needed to read a STORAGE_HEALTH line with hook_calls = 0 honestly: live = 0 means
// there is nothing to open, live > 0 with hook_calls = 0 means the panel exists but
// the game never routed it to the builder we hook.
void StorageHistoryGetTrackedCounts(int* live, int* published);
// Diagnostic only; safe from any thread. See StorageDayHealth above.
void StorageHistoryGetDayHealth(StorageDayHealth* out);

// --- Span ring maintenance -----------------------------------------------------
// Pure in-memory arithmetic over the types above. It lives here rather than in a
// lane because the STATION lane reuses StorageRenderBuilding wholesale, so these
// are the same three operations for both; a second copy would be a second set of
// bucket boundaries for the same archive.
//
// Call all three only from the reporter thread, inside the same seqlock bracket
// that already guards the daily ring. They touch no game memory and do no I/O.

// Fold one closed day into the ring. `day` is the day already written into the
// daily ring, and its ordinal is derived from it here rather than passed in, so
// the two rings cannot end up disagreeing about which day this was. Widens the
// ring in place when it fills. Days are expected in ascending order, which is
// how both the archive seed and the live collector deliver them; an out-of-order
// day is folded into its own absolute bucket wherever that falls, never appended
// blindly at the end. Also maintains durableStart/EndOrdinal, since this sees
// every day the building has.
void StorageSpanRingAdd(StorageRenderBuilding* building, const StorageRenderDay* day);

// Branch rewind. Drops every bucket at or after the one `ordinal` falls in.
// The bucket CONTAINING the rewind point goes whole, because a merged total
// cannot be un-merged back into the days that made it. It then rebuilds from the
// days that are re-published after the rewind, and reads as an average over the
// days actually observed - which is the ordinary rule for a partial bucket, not
// a special case, but it is a real difference from the daily tail, which can
// drop individual days precisely.
void StorageSpanRingTruncate(StorageRenderBuilding* building, long long ordinal);

// The average a bucket draws for one resource, or `absent` when nothing landed.
// Rules 4/5/6 of history_binning, applied to this lane's storage: totals divide
// by observations, never by the bucket width, and an unobserved series stays
// absent rather than becoming a measured zero.
bool StorageSpanRingValue(const StorageSpanBucket* bucket, int resource,
                          double* quantity, double* capacity);

// Proves the merge identity, the absent-bucket rule and the divisor rule.
// Runs in the plugin's activation self-test chain: a failure here means the
// charts would silently disagree with the archive, so the plugin declines to
// activate rather than draw a number nothing checked.
bool StorageSpanRingSelfTest(void);

// Bounded parser and unequal-weight mean fixtures; safe to call during plugin startup.
bool StorageHistorySelfTest(void);

#endif
