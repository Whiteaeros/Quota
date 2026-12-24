// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Daily history of water (type 97) and sewage (type 98) treatment plants. Structured like
// the heat lane and using the same shared persistence: lineage-scoped folders, sessions
// ordered by what they contain, a checksummed identity table, and a cap that costs only the
// plant that is over it.
//
// The measured quantity is the game's own latched processing rate, the number its panel
// prints as "Processing water ... m3/day". It is throughput. Nothing here knows how much
// was asked for, or how clean the water is, and nothing may be presented as if it did.

#ifndef TESMIO_WATER_HISTORY_H
#define TESMIO_WATER_HISTORY_H

#include <stddef.h>

#include "heat_history.h" // HeatSpanRing: see WaterRenderBuilding::span

struct TsmHost;

// 2026-11-24 build, checked by verify_rvas.py. Once per 1/60 workday the simulation copies
// +0x130C to +0x1310 for every building and clears it; while treating, a plant adds the
// amount processed x 60 to +0x130C. So +0x1310 is already a rate per workday.
#define WATER_PROCESSING_RATE_OFFSET 0x1310
#define WATER_DEMOLISHED_OFFSET      0xEA8

#define WATER_HISTORY_MAX_BUILDINGS 128
#define WATER_HISTORY_RENDER_DAYS 64 // this month and the last one whole; see STORAGE_RENDER_DAYS
#define WATER_HISTORY_DEFINITION_CAPACITY 128
#define WATER_HISTORY_FOLDER_CAPACITY 80
#define WATER_HISTORY_EPOCH_CAPACITY 64

enum WaterTreatmentKind
{
    WATER_TREATMENT_NONE = 0,
    WATER_TREATMENT_TYPE_97 = 97,
    WATER_TREATMENT_TYPE_98 = 98
};

struct WaterHistoryConfig
{
    int enabled;
    unsigned buildingTypeDescOffset;
    unsigned typeDescTypeOffset;
    unsigned typeDescNameOffset;
    unsigned serializationIndexOffset;
    unsigned positionXOffset;
    unsigned positionZOffset;
    unsigned completionOffset;
    unsigned demolishedOffset;
    unsigned processingRateOffset;
    unsigned productivityOffset;
    unsigned workersBeginOffset;
    unsigned workersEndOffset;
    unsigned workersNeededOffset;
    unsigned consumptionRecipesOffset;
    unsigned productionRecipesOffset;
    unsigned recipeEntrySize;
};

struct WaterDispatchContext
{
    long long loadState;
    long long observationTick;
    int contextSettled;
    int year;
    int day;
    double elapsedWeight;
    char folder[WATER_HISTORY_FOLDER_CAPACITY];
    char epoch[WATER_HISTORY_EPOCH_CAPACITY];
};

// The three metrics the panel draws, in lane order.
enum
{
    WATER_METRIC_RATE = 0,
    WATER_METRIC_WORKERS,
    WATER_METRIC_PRODUCTIVITY,
    WATER_METRICS
};

struct WaterRenderDay
{
    int year;
    int day;
    int partial;
    double rateM3PerDay;
    double workers;
    double workersNeeded;
    double productivity;
    unsigned char rateValid;
    unsigned char staffingValid;
    unsigned char productivityValid;
    double workdays; // elapsed time behind the daily mean; rates are per workday
};

struct WaterRenderBuilding
{
    void* building;
    long long loadState;
    int logicalId;
    int generation;
    int treatmentKind;
    int dayCount;
    char displayId[8];
    char definition[WATER_HISTORY_DEFINITION_CAPACITY];
    WaterRenderDay days[WATER_HISTORY_RENDER_DAYS];
    // The whole archive, binned. The heat lane's ring rather than a fifth copy of the same
    // arithmetic: rate is kept in its GENERATED series, staffing and productivity in their
    // own. WaterSpanValue is the only reader, WaterSpanDay in the .cpp the only writer.
    HeatSpanRing span;
};

struct WaterHistoryHealth
{
    int enabled;
    int dispatchOpen;
    int identityReady;
    int archiveHealthy;
    int live;
    unsigned long long invalidSamples;
    unsigned long long overflows;
    unsigned long long droppedRows;
    unsigned long long ioErrors;
    unsigned long long renderFaults;
};

// Init performs no game calls. The simulation-thread sampler guards its own reads with SEH.
bool WaterHistoryInit(const TsmHost* host, const WaterHistoryConfig* config);
void WaterHistorySetNativeDescriptors(void* water, void* usageWater);
void WaterHistoryBeginDispatch(const WaterDispatchContext* context);
void WaterHistoryObserveBuilding(void* building, void* guardedTypeDescriptor, int primaryType);
void WaterHistoryObserveBuildingTypeChange(void* building, int primaryType);
// The walk met `building` and could not read it. `primaryType` is -1 when not even that is
// known. If time passed on this tick, the plant's day is no longer a whole one.
void WaterHistoryRecordUnread(void* building, int primaryType);
void WaterHistoryEndDispatch(void);
void WaterHistoryAbortDispatch(void);

// Reporter thread only: owns persistence I/O and archive loading.
void WaterHistoryReporterPump(void);
// Works while the lane is off, once WaterHistoryInit has been given the host.
bool WaterHistoryAssociateSave(const char* sourceFolder, const char* destinationFolder,
                               long long sourceState);

// `out` must be caller-owned persistent/static storage.
bool WaterHistoryCopyBuildingForPointer(void* building, WaterRenderBuilding* out);
// The same by place in the list, for a table of all of them. 1: it is in `out`, 0: the list is
// shorter, -1: it is being written, so ask again.
// With maxDays > 0 returns only that daily tail (no binned span).
int WaterHistoryCopyBuildingAt(int index, WaterRenderBuilding* out, int maxDays = 0);
// One WATER_METRIC_* over one bucket: its average, and how many days of the bucket were
// measured. False when none was.
bool WaterSpanValue(const HeatSpanBucket* bucket, int metric, double* quantity,
                    double* capacity, int* observedDays);
void WaterHistoryRecordRenderFault(void);
void WaterHistoryGetHealth(WaterHistoryHealth* out);

bool WaterHistorySelfTest(void);

#endif
