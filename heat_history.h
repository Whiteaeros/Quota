// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_HEAT_HISTORY_H
#define TESMIO_HEAT_HISTORY_H

#include <stddef.h>

struct TsmHost;

#define HEAT_HISTORY_MAX_BUILDINGS 128
// The DAILY tail: the most recent 64 days at one-day resolution, which holds this month and
// the last one whole. See STORAGE_RENDER_DAYS.
#define HEAT_HISTORY_RENDER_DAYS 64
// The SPAN ring: the whole archive, binned, 96 frames - the same budget the
// factory, warehouse, station and mine lanes use, so all five choose the same
// resolution for the same range.
#define HEAT_HISTORY_SPAN_FRAMES 96
#define HEAT_HISTORY_RESOURCE_CAP 16
#define HEAT_HISTORY_FOLDER_CAPACITY 80
#define HEAT_HISTORY_EPOCH_CAPACITY 64

struct HeatHistoryConfig
{
    int enabled;
    unsigned heatPlantType;
    unsigned buildingTypeDescOffset;
    unsigned typeDescTypeOffset;
    unsigned typeDescNameOffset;
    unsigned serializationIndexOffset;
    unsigned positionXOffset;
    unsigned positionZOffset;
    unsigned completionOffset;
    unsigned factorOffset;
    unsigned workersBeginOffset;
    unsigned workersEndOffset;
    unsigned workersMaxOffset;
    unsigned workersCountCap;
    unsigned consumptionRecipesOffset;
    unsigned productionRecipesOffset;
    unsigned recipeEntrySize;
    unsigned recipeCountCap;
    unsigned storageVectorOffset;
    unsigned storageRecordStride;
    unsigned storageKindOffset;
    unsigned storageCapacityOffset;
    unsigned storageEntryStride;
    unsigned storageRecordCap;
    unsigned storageEntryCap;
    unsigned storageTotalEntryCap;
    unsigned heatStorageKind;
    double heatGJDisplayFactor;
};

struct HeatDispatchContext
{
    long long loadState;
    long long observationTick;
    int contextSettled;
    int year;
    int day;
    double elapsedWeight;
    char folder[HEAT_HISTORY_FOLDER_CAPACITY];
    char epoch[HEAT_HISTORY_EPOCH_CAPACITY];
};

struct HeatAcceptedResource
{
    void* resource;
    double produced;
    double consumed;
};

// `observed`/`complete`/`applyCount`/`resources` are CALL-SITE 1 ONLY -- that is
// the attribution contract, not an oversight. `frameRecordFound` and
// `totalApplyCount` are diagnostic-only and span BOTH call sites, so a consumer
// can tell "the game applied nothing for this building this tick" apart from
// "it applied something, but not where we attribute from". Nothing reads them
// for product history.
//
// `frameIncomplete` says the capture could not hold every building this tick. With
// it set, a missing record means "not captured", not "the game applied nothing".
struct HeatAcceptedSample
{
    int hookInstalled;
    int observed;
    int complete;
    int applyCount;
    int frameRecordFound;
    int totalApplyCount;
    int frameIncomplete;
    int resourceCount;
    HeatAcceptedResource resources[HEAT_HISTORY_RESOURCE_CAP];
};

struct HeatRenderDay
{
    int year;
    int day;
    int partial;
    double generatedGJ;
    double fuelConsumed;
    double fuelStock;
    double fuelCapacity;
    double workers;
    double workersMax;
    double factor;
    unsigned char generatedValid;
    unsigned char fuelConsumedValid;
    unsigned char fuelStockValid;
    unsigned char staffingValid;
    unsigned char factorValid;
    double workdays; // elapsed time behind the daily mean; rates are per workday
};

// The five heat metrics, in the order the panel draws its lanes, so a lane
// index and a metric index are the same number and cannot be paired wrongly.
enum
{
    HEAT_SPAN_GENERATED = 0,
    HEAT_SPAN_FUEL_CONSUMED,
    HEAT_SPAN_FUEL_STOCK,
    HEAT_SPAN_STAFFING,
    HEAT_SPAN_FACTOR,
    HEAT_SPAN_METRICS
};

// One binned series in one frame: TOTALS and a COUNT, never an average. Same
// reason as the warehouse and mine rings (see storage_history.h): totals are
// what let the ring be rebinned in place when it fills, because bucket indices
// are absolute (ordinal / width) and widths are powers of two, so bucket b at
// width w merges exactly into bucket b/2 at width 2w.
//
// `observations` counts the days that actually PUBLISHED this metric, which is
// not the same as the days in the bucket - and for THIS lane the distinction
// cuts both ways. A staffed-but-idle heating plant records a REAL ZERO
// (generatedValid = 1, generatedGJ = 0): that zero is an observation and must
// be averaged in, or a summer of measured idleness would draw as no data. A day
// whose flow was UNKNOWN (hook down, invalid walk) has generatedValid = 0: it
// counts toward the days the bucket covers and toward nothing else. Idle is a
// measurement; unknown is not; absent is no day at all.
struct HeatSpanValue
{
    double quantityTotal;
    double capacityTotal;
    int observations;
};

struct HeatSpanBucket
{
    long long bucket;
    int year;            // representative date: the bucket's first observed day
    int day;
    int observedDays;
    int lastOrdinal;     // the bucket's last observed day
    HeatSpanValue values[HEAT_SPAN_METRICS];
};

// Carried by the live series, by the archive-seed side table and by the
// published render row, so the same ring survives the hand-off from archive to
// live without being rebuilt differently at either end.
struct HeatSpanRing
{
    long long durableStartOrdinal;
    long long durableEndOrdinal;
    long long bucketWidth;      // days per frame; always a power of two
    int count;                  // frames in use; only OBSERVED buckets exist
    int reserved;
    HeatSpanBucket buckets[HEAT_HISTORY_SPAN_FRAMES];
};

struct HeatRenderBuilding
{
    void* building;
    long long loadState;
    int logicalId;
    int generation;
    int dayCount;
    char displayId[8];
    char definition[64];
    char fuel[64];
    HeatRenderDay days[HEAT_HISTORY_RENDER_DAYS];
    // The whole archive, binned. The renderer draws this whenever it holds more
    // than the daily tail; the tail stays the daily-resolution view.
    HeatSpanRing span;
};

struct HeatHistoryHealth
{
    int enabled;
    int hookInstalled;
    int dispatchOpen;
    int canaryTripped;
    int live;
    int published;
    unsigned long long observed;
    unsigned long long eligible;
    unsigned long long integrated;
    // missingTransactions is the unchanged grand total. The five sub-counters
    // below partition it exactly (their sum must equal it) so a live session can
    // say WHICH of the disjuncts fired.
    //   hookDown       - our capture was unavailable; a real instrumentation gap.
    //   noRecord       - the game applied NO transaction for this building this
    //                    tick at any call site. This is an IDLE plant, and it is
    //                    the only one of the four that is recorded as a measured
    //                    zero rather than discarded as unknown.
    //   callsite2Only  - it applied one, but not at call site 1. If this is ever
    //                    nonzero our attribution is blind to real production,
    //                    AND "no record" stops being evidence of idleness --
    //                    see idleZeroActive.
    //   recordEmpty    - a frame record exists but counted zero applies, i.e. it
    //                    was created by the invalid-summary path. Expected zero.
    //   notCaptured    - the capture ran out of room this tick, so a missing record
    //                    says nothing. Unknown, never idle.
    unsigned long long missingTransactions;
    unsigned long long missingHookDown;
    unsigned long long missingNoRecord;
    unsigned long long missingCallsite2Only;
    unsigned long long missingRecordEmpty;
    unsigned long long missingNotCaptured;
    // Idle ticks that actually reached a persisted/rendered day. Strictly less
    // than missingNoRecord, which also counts idle ticks on zero-exposure ticks
    // and on days that were later discarded for an unrelated reason. This is
    // the direct measure of the summer data the zero path recovers.
    unsigned long long idleZeroIntervals;
    // The canary interlock, derived from missingCallsite2Only == 0. While set,
    // an absent transaction record is trusted to mean "the plant produced
    // nothing" and is recorded as zero. The instant call site 2 is ever seen it
    // clears -- permanently, because the counter only climbs -- and the lane
    // falls back to discarding those ticks as unknown.
    int idleZeroActive;
    unsigned long long incompleteTransactions;
    unsigned long long incompleteWalks;
    unsigned long long invalidSamples;
    unsigned long long overflows;
    unsigned long long renderFaults;
    unsigned long long droppedRows;
    unsigned long long ioErrors;
    int archiveHealthy;
    char canary[48];
};

bool HeatHistoryInit(const TsmHost* host, const HeatHistoryConfig* config);
void HeatHistorySetTransactionHookInstalled(int installed);
void HeatHistoryBeginDispatch(const HeatDispatchContext* context);
void HeatHistoryRecordIncomplete(const HeatDispatchContext* context);
void HeatHistoryObserveBuilding(void* building, void* guardedTypeDescriptor,
                                int primaryType, const HeatAcceptedSample* accepted);
void HeatHistoryObserveBuildingTypeChange(void* building, int primaryType);
void HeatHistoryEndDispatch(void);
void HeatHistoryAbortDispatch(void);
// Reporter-thread only: owns persistence I/O and archive loading.
void HeatHistoryReporterPump(void);
bool HeatHistoryAssociateSave(const char* sourceFolder, const char* destinationFolder,
                               long long sourceState);
bool HeatHistoryCopyBuildingForPointer(void* building, HeatRenderBuilding* out);
// The same by place in the list, for a table of all of them. 1: it is in `out`, 0: the list is
// shorter, -1: it is being written, so ask again.
// With maxDays > 0 returns only that daily tail (no binned span).
int HeatHistoryCopyBuildingAt(int index, HeatRenderBuilding* out, int maxDays = 0);
void HeatHistoryGetHealth(HeatHistoryHealth* out);
// The lane's PASS/FAIL verdict. Lives here, not inline in the reporter thread,
// so it can be asserted outside the game -- a predicate nobody can test is a
// predicate that quietly rots.
bool HeatHistoryHealthFailed(const HeatHistoryHealth* health);
void HeatHistoryRecordRenderFault(void);
int HeatHistoryCanaryTripped(void);
bool HeatHistorySelfTest(void);

// --- Span ring -----------------------------------------------------------------
// Pure in-memory arithmetic; no I/O, no game memory, no threading. The bucket
// width comes from the SHARED history_binning planner over the ring's durable
// span, and the divisor from its averaging rule, so the two rules that could
// drift between lanes are not reimplemented here.

// Fold one closed day in. Each of the five metrics is admitted by its own valid
// flag: an idle plant's zero (generatedValid = 1, value 0.0) is a real
// observation and averages in; an unknown flow (generatedValid = 0) counts only
// toward the days the bucket covers. Days must arrive in ascending order;
// anything not strictly after the ring's last day is refused, because a running
// total cannot absorb the same day twice and there is no un-adding a day out of
// a merged bucket.
void HeatSpanRingAdd(HeatSpanRing* ring, const HeatRenderDay* day);

// The average a bucket draws for one metric (HEAT_SPAN_*), or false when no day
// in the bucket observed it - absent, not zero.
bool HeatSpanRingValue(const HeatSpanBucket* bucket, int metric,
                       double* quantity, double* capacity);

// Proves the merge identity, the idle-zero-averages-in rule, the
// unknown-is-not-zero rule, the absent-days-stay-absent rule and the divisor
// rule. Gates plugin activation, so a break here stops the plugin rather than
// letting it draw a number nothing checked.
bool HeatSpanRingSelfTest(void);

#endif
