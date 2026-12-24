// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_MINE_HISTORY_H
#define TESMIO_MINE_HISTORY_H

#include <stddef.h>

struct TsmHost;

// One mine past the cap costs that mine its history and nobody else's.
#define MINE_HISTORY_MAX_BUILDINGS 128
// First MAX_BUILDINGS as they come, then only mines already tracked; see
// STORAGE_MAX_SAMPLES for why twice the cap is always enough.
#define MINE_HISTORY_MAX_SAMPLES (MINE_HISTORY_MAX_BUILDINGS * 2)
// Dispatches a mine must go unseen before its slot may be reused.
#define MINE_IDENTITY_STALE_TICKS 30
// The DAILY tail: the most recent 64 closed days at one-day resolution, which holds this
// month and the last one whole. See STORAGE_RENDER_DAYS.
#define MINE_HISTORY_RENDER_DAYS 64
// The SPAN ring: the whole archive, binned, 96 frames - the same budget the
// factory, warehouse and station lanes use (STATS_RENDER_FULL_DAYS), so all four
// choose the same resolution for the same range.
//
// Mine is the cheap one. A bucket here carries ONE series, not 128, so the ring
// is 40 bytes a frame against the warehouse's 3096: 4 KB per mine, under 500 KB
// across all 128 of them. There was never a memory argument against giving this lane its
// full history.
#define MINE_HISTORY_SPAN_FRAMES 96
#define MINE_DEFINITION_CAPACITY 128
#define MINE_RESOURCE_CAPACITY 64
#define MINE_EPOCH_CAPACITY 64
#define MINE_FOLDER_CAPACITY 80
#define MINE_CANARY_CAPACITY 48

// Deposit types (typeDesc+0x370) M-1 collects and draws: ore + gravel only.
// 0 oil, 1 iron, 2 coal, 3 gravel, 6 uranium, 7 bauxite. Bit N = deposit type N.
// 4 (wood/forestry) and 8/9 (water) share the SAME panel builder and the SAME
// primary type family but have different sim branches and different panel rows;
// they are deliberately skipped rather than drawn unvalidated. 10+ are mod
// deposits from deposits.ini - also skipped, because "unknown is not zero".
#define MINE_DEPOSIT_MASK_ORE_GRAVEL 0x00CFu

struct MineHistoryConfig
{
    int enabled;
    unsigned mineType;                 // typeDesc+0x368 primary type (7)
    unsigned depositMask;              // allowed (1u << depositType) bits
    unsigned buildingTypeDescOffset;   // building+0x318
    unsigned typeDescTypeOffset;       // typeDesc+0x368
    unsigned typeDescNameOffset;       // typeDesc+0x000 canonical definition name
    unsigned buildingDefinitionOffset; // building+0x004 serialized name cross-check
    unsigned serializationIndexOffset; // building+0x000
    unsigned positionXOffset;
    unsigned positionZOffset;
    unsigned completionOffset;         // building+0x604
    unsigned demolishedOffset;         // building+0xEA8
    unsigned depositTypeOffset;        // typeDesc+0x370 (a TYPE enum, not an amount)
    unsigned rateOffset;               // building+0xDDC - an ABSOLUTE rate, see below
    unsigned productionRecipesOffset;  // typeDesc+0x8C8
    unsigned recipeEntrySize;          // 0x10
    unsigned storageVectorOffset;      // building+0x970 (canary only in M-1)
    unsigned storageRecordStride;      // 0xE0
    unsigned storageCapacityOffset;    // record+0x8C
    unsigned storageEntryStride;       // 0x10
    unsigned storageRecordCap;
    unsigned resourceVectorRva;        // exe+0xA2B270 (resource registry, for unit kind)
    unsigned resourceStride;           // 0x380
    unsigned char* exeBase;
    // Canary thresholds. See MineHistoryHealth: every one of these FAILS CLOSED.
    unsigned rateModelSamples;         // producing ticks before demanding a >1.0 read
    unsigned stockCanaryEveryTicks;    // 0 disables the storage plausibility canary
};

struct MineDispatchContext
{
    long long loadState;
    long long observationTick;
    int contextSettled;
    int year;
    int day;
    double elapsedWeight;   // tickScale = PowerTime(step) / production period (60s)
    char folder[MINE_FOLDER_CAPACITY];
    char epoch[MINE_EPOCH_CAPACITY];
};

struct MineRenderDay
{
    int year;
    int day;
    int complete;
    int partial;
    double extracted;             // resource units integrated over the in-game day
    unsigned char extractedValid;
    char epoch[MINE_EPOCH_CAPACITY];
};

// One binned frame: a TOTAL and a COUNT, never an average. Same reason as the
// warehouse ring (see storage_history.h): totals are what let the ring be
// rebinned in place when it fills, because bucket indices are absolute
// (ordinal / width) and widths are powers of two, so bucket b at width w merges
// exactly into bucket b/2 at width 2w. Averages cannot be merged without the
// counts, and merging them as if they could would weight a 16-day bucket the
// same as a 1-day one.
//
// `observations` counts the days that actually PUBLISHED a value, which is not
// the same as the days in the bucket: a mine day with no valid integrated
// interval is UNKNOWN extraction, not zero, and must not be averaged in as one.
struct MineSpanBucket
{
    long long bucket;
    int year;            // representative date: the bucket's first observed day
    int day;
    int observedDays;
    int observations;
    int lastOrdinal;     // the bucket's last observed day
    double extractedTotal;
};

// Carried by the live identity, by the archive-seed summary and by the published
// render row, so the same ring survives the hand-off from archive to live
// without being rebuilt differently at either end.
struct MineSpanRing
{
    long long durableStartOrdinal;
    long long durableEndOrdinal;
    long long bucketWidth;      // days per frame; always a power of two
    int count;                  // frames in use; only OBSERVED buckets exist
    int reserved;
    MineSpanBucket buckets[MINE_HISTORY_SPAN_FRAMES];
};

struct MineRenderBuilding
{
    void* building;
    long long loadState;
    int logicalId;
    int generation;
    int depositType;
    int unitKind;                 // STATS_UNIT_* (mass / volume / unknown)
    int dayCount;
    int firstYear;                // first in-game day this mod watched this mine
    int firstDay;
    int totalPartial;             // 1 = the cumulative total has known gaps
    double maxRate;               // $PRODUCTION rating, resource units per workday
    double totalExtracted;        // cumulative over the selected visible branch
    double lastRate;              // most recent +0xDDC read (units per workday)
    char displayId[8];
    char definition[MINE_DEFINITION_CAPACITY];
    char resource[MINE_RESOURCE_CAPACITY];
    char epoch[MINE_EPOCH_CAPACITY];
    MineRenderDay days[MINE_HISTORY_RENDER_DAYS];
    // The whole archive, binned. The renderer chooses this or the daily tail from
    // the same date selection used by the warehouse and station panels.
    MineSpanRing span;
};

struct MineHistoryHealth
{
    int enabled;
    int dispatchOpen;
    int canaryTripped;            // non-zero = collection frozen, render refuses
    int live;                     // eligible mines seen on the most recent dispatch
    int published;                // mines with a render-ready snapshot
    // --- why a mine was or was not admitted -----------------------------------
    // Every rejection path has its own counter, so an INERT collector names its
    // own cause in the health line instead of just reporting live=0. This is the
    // same lesson as the tooltip probe's hit / have_text split: a silent
    // uncounted `return false` is indistinguishable from a broken feature.
    unsigned long long observed;            // buildings handed to the sampler
    unsigned long long eligible;            // ...that passed every gate
    unsigned long long rejArgs;             // null pointers / wrong primary type
    unsigned long long rejTypeDesc;         // typeDesc unreadable or != caller's
    unsigned long long rejType;             // typeDesc+0x368 unreadable or not a mine
    unsigned long long rejDepositRead;      // typeDesc+0x370 unreadable
    unsigned long long rejFields;           // serial / position / completion unreadable
    unsigned long long rejGeometry;         // non-finite position or completion
    unsigned long long rejDescriptorName;   // typeDesc+0x000 name unreadable (identity anchor)
    // Soft observations: counted, never fatal. See the note on the serialized
    // name in mine_history.cpp - it is empty until the game first serializes.
    unsigned long long softNameUnreadable;
    unsigned long long softNameMismatch;
    unsigned long long softDemolished;
    unsigned long long rateZero;            // ticks a live mine read exactly 0 (idle)
    unsigned depositSeen;                   // bitmask of deposit types actually observed
    unsigned long long samples;             // ticks integrated
    unsigned long long producingSamples;    // ticks with a finite +0xDDC > 0
    unsigned long long ratedProducing;      // ...of those, on a mine rated > 1.0/day
    unsigned long long rateOverOne;         // ...of those, that read > 1.0 (V5)
    unsigned long long rateOverRating;      // reads implausibly above the rating
    unsigned long long maxRateReadable;     // observations with a usable $PRODUCTION
    unsigned long long maxRateUnreadable;   // observations without one (V6)
    unsigned long long stockChecks;
    unsigned long long stockImplausible;    // structurally impossible +0x970 scan (V10)
    unsigned long long depositSkipped;      // forestry / water / mod deposits skipped
    unsigned long long invalidSamples;
    unsigned long long overflows;
    unsigned long long droppedRows;
    unsigned long long ioErrors;
    int archiveHealthy;
    double lastRate;
    double lastMaxRate;
    char canary[MINE_CANARY_CAPACITY];      // which canary tripped, "" when none
};

// Init performs no game calls. The simulation-thread sampler guards its own reads with SEH.
bool MineHistoryInit(const TsmHost* host, const MineHistoryConfig* config);
void MineHistoryReset(void);
void MineHistoryBeginDispatch(const MineDispatchContext* context);
void MineHistoryObserveBuilding(void* building, void* guardedTypeDescriptor, int primaryType);
void MineHistoryObserveBuildingTypeChange(void* building, int primaryType);
void MineHistoryEndDispatch(void);
void MineHistoryAbortDispatch(void);
// Reporter-thread only: owns persistence I/O and archive loading.
void MineHistoryReporterPump(void);
bool MineHistoryAssociateSave(const char* sourceFolder, const char* destinationFolder,
                               long long sourceState);

// Render-thread reader. `out` must be caller-owned persistent/static storage.
bool MineHistoryCopyBuildingForPointer(void* building, MineRenderBuilding* out);
// The same by place in the list, for a table of all of them. 1: it is in `out`, 0: the list is
// shorter, -1: it is being written, so ask again.
// With maxDays > 0 returns only that daily tail (no binned span).
int MineHistoryCopyBuildingAt(int index, MineRenderBuilding* out, int maxDays = 0);
void MineHistoryGetHealth(MineHistoryHealth* out);
// Non-zero once any canary tripped: collection is frozen and nothing may draw.
int MineHistoryCanaryTripped(void);

// --- Span ring -----------------------------------------------------------------
// Pure in-memory arithmetic; no I/O, no game memory, no threading. The bucket
// width comes from the SHARED history_binning planner over the ring's durable
// span, and the divisor from its averaging rule, so the two rules that could
// drift between lanes are not reimplemented here.

// Fold one closed day in. `valid` is the day's extractedValid: a day the
// collector could not integrate is counted as a day the bucket COVERS but not as
// an OBSERVATION, so it never averages in as a measured zero - which for a mine
// would read as "the mine stopped", not "we did not measure". Days must arrive
// in ascending order; anything not strictly after the ring's last day is
// refused, because a running total cannot absorb the same day twice and there is
// no un-adding a day out of a merged bucket.
void MineSpanRingAdd(MineSpanRing* ring, int year, int day, int valid, double extracted);

// The average a bucket draws, or false when nothing in it was observed.
bool MineSpanRingValue(const MineSpanBucket* bucket, double* extracted);

// Proves the merge identity, the unknown-is-not-zero rule and the divisor rule.
// Gates plugin activation, so a break here stops the plugin rather than letting
// it draw a number nothing checked.
bool MineSpanRingSelfTest(void);

// Bounded arithmetic + canary fixtures; safe to call during plugin startup.
bool MineHistorySelfTest(void);

#endif
