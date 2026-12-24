// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// A lane is one family of buildings with a daily history: which building is which, the open
// day, 64 exact days, everything older in at most 96 bins, and the files behind them. The eight
// families of panel_families.cpp are eight lanes over this one body, which works as
// water_history.cpp does. What a family adds is the list of its
// metrics and the function that reads one building.
//
// A lane can keep something else beside the days of a building: an annex, a block of memory of its
// owner's making, and events, rows of their own in the same files, which make it up again after a
// load. They follow the building and the save as its days do. do_job_tickets.cpp has the only one.
//
// All of a lane's memory is taken when it is initialised, or when a building first needs a
// slot. A lane that is off, and a slot nobody uses, cost nothing.

#ifndef TESMIO_BUILDING_LANE_H
#define TESMIO_BUILDING_LANE_H

#include <stddef.h>

#include "history_persistence.h"

struct TsmHost;
struct BuildingLane;

#define LANE_MAX_BUILDINGS HISTORY_PERSISTENCE_MAX_IDENTITIES
#define LANE_MAX_METRICS 14
#define LANE_RENDER_DAYS 64 // this month and the last one whole; see STORAGE_RENDER_DAYS
#define LANE_SPAN_FRAMES 96 // the budget every other lane bins to
#define LANE_DEFINITION_CAPACITY 128
#define LANE_FOLDER_CAPACITY 80
#define LANE_EPOCH_CAPACITY 64
// Metrics of one event.
#define LANE_EVENT_METRICS 6
// A value that was not measured. No quantity here can be negative.
#define LANE_NOT_MEASURED (-1.0f)

struct LaneMetric
{
    const char* name; // in the archive; never renamed
    int unit;         // STATS_UNIT_*
};

struct LaneSpec
{
    const char* tag;       // in the log
    const char* directory; // of the archive, and the kind its rows carry
    const char* idPrefix;  // one character no other lane uses
    const char* lineagePrefix;
    const char* lineageMagic;
    const char* ownerMagic;
    const char* identityMagic; // seven characters
    int capacity;              // buildings; at most LANE_MAX_BUILDINGS
    int metricCount;
    const LaneMetric* metrics;
    bool (*typeBelongs)(int type);
    HistoryPersistenceValidateRow validateRow; // LaneRowIsValid with this spec
    // Two metrics the lane works out itself from LaneSample::level: what was added to it and what
    // was taken from it, per workday. The same number twice: the family has no level.
    int levelAdded;
    int levelTaken;
    // Bytes of the annex, all zero for a building that is new. 0: the family has none. It is copied
    // as it is, so it holds no pointers to memory of its own.
    size_t annexSize;
    // Adds an event from the archive to `annex`. With `annex` NULL: is `row` an event of this lane?
    // Events come oldest first, and only those of days that are over in the save that was loaded.
    bool (*annexRow)(void* annex, const HistoryPersistenceRow* row);
    // Only this prefix (up to the given limit) belongs in snapshots. The rest
    // is simulation scratch, e.g. pending rows and source fingerprints.
    size_t annexLimit;
    size_t (*annexBytes)(const void* annex);
};

struct LaneDispatchContext
{
    long long loadState;
    int contextSettled;
    int year;
    int day;
    double elapsedWeight; // workdays that passed on this tick; NaN when it is not known
    char folder[LANE_FOLDER_CAPACITY];
    char epoch[LANE_EPOCH_CAPACITY];
};

struct LaneReading
{
    double quantity;
    double capacity;
    bool measured;
};

struct LaneSample
{
    int type;
    int serial;
    int qx;
    int qz;
    char definition[LANE_DEFINITION_CAPACITY];
    LaneReading values[LANE_MAX_METRICS];
    // How much there is now of what levelAdded and levelTaken count the changes of. A building's
    // first level, and the first after time it was not seen, is only where counting starts.
    bool hasLevel;
    double level;
    // Keys for matching fresh transactions to a held recipe. Never dereferenced.
    const void* product;
    const void* fuel;
};

enum LaneOutcome
{
    LANE_UNREADABLE,   // it may have a history, and what it did on this tick is not known
    LANE_NOT_ELIGIBLE, // under construction, or nothing this lane understands
    LANE_SUSPENDED,    // standing, but the game does not run it; the day has a gap
    LANE_DEMOLISHED,   // the sample says who it was, or has no definition
    LANE_SAMPLED
};

struct LaneValue { float quantity; float capacity; };
struct LaneDay
{
    int year;
    int day;
    LaneValue values[LANE_MAX_METRICS]; // all LANE_NOT_MEASURED on a day with a gap
    double workdays; // elapsed time behind the daily mean; rates are per workday
};

// Totals and counts, never averages, so that two bins add up to the wider one.
struct LaneSpanValue { double quantity; float capacity; int days; };
struct LaneSpanBucket
{
    long long bucket; // absolute: ordinal / width
    int year;         // its first recorded day
    int day;
    int observedDays;
    int lastOrdinal;  // its last recorded day
    LaneSpanValue values[LANE_MAX_METRICS];
};
struct LaneSpan
{
    long long firstOrdinal;
    long long lastOrdinal;
    long long width; // days per bucket, a power of two
    int count;
    LaneSpanBucket buckets[LANE_SPAN_FRAMES];
};

struct LaneHistory
{
    int dayCount;
    LaneDay days[LANE_RENDER_DAYS];
    LaneSpan span;
};

// A row of its own kind. `definition` is the owner's to fill, as far as a row can hold it.
struct LaneEvent
{
    int year;
    int day;
    int samples; // at least 1
    int metricCount;
    HistoryPersistenceMetric metrics[LANE_EVENT_METRICS];
    char definition[HISTORY_PERSISTENCE_DEFINITION_CAPACITY];
};

// Whose annex it is.
struct LaneAnnexOwner
{
    size_t bytes;
    long long loadState;
    int logicalId;
    int generation;
    int type;
    char definition[LANE_DEFINITION_CAPACITY];
};

struct LaneRenderBuilding
{
    void* building;
    long long loadState;
    int logicalId;
    int generation;
    int type;
    char displayId[8];
    char definition[LANE_DEFINITION_CAPACITY];
    LaneHistory history;
};

struct LaneHealth
{
    int enabled;
    int ready;
    int archiveHealthy;
    int live;
    unsigned long long invalidSamples;
    unsigned long long overflows;
    unsigned long long droppedRows;
    unsigned long long ioErrors;
    unsigned long long renderFaults;
};

// NULL when there is no memory for it.
BuildingLane* LaneCreate(const TsmHost* host, const LaneSpec* spec);

// Simulation thread. One Begin, any number of the others, one End, on every dispatch.
void LaneBeginDispatch(BuildingLane* lane, const LaneDispatchContext* context);
bool LaneOpen(const BuildingLane* lane);
// Only between dispatch begin and observation. Refresh any per-tick values in
// place and pass back to LaneObserve; NULL means a full sample is required.
LaneSample* LaneHeldSample(BuildingLane* lane, void* building, int type);
void LaneObserve(BuildingLane* lane, void* building, LaneOutcome outcome, const LaneSample* sample);
// `building` is of a type that is not this lane's.
void LaneObserveOther(BuildingLane* lane, void* building);
// The walk met `building` and could not read it. `mine` when its type is this lane's. When
// not even the type is known, any building of the lane that goes unseen may have been this one.
void LaneRecordUnread(BuildingLane* lane, void* building, bool mine);
void LaneEndDispatch(BuildingLane* lane);
void LaneAbortDispatch(BuildingLane* lane);
// Simulation thread only, between EndDispatch and the next BeginDispatch. Borrow
// closed days without making a render snapshot; never retain the returned pointer.
const LaneHistory* LanePublishedHistory(const BuildingLane* lane, const void* building, long long load);
// The annex of a building observed on this dispatch, or NULL. After a change say so.
void* LaneAnnex(BuildingLane* lane, void* building);
void LaneAnnexChanged(BuildingLane* lane, void* building);
// Hands an event to the reporter. False when it has no room just now: try again on a later tick.
bool LanePushEvent(BuildingLane* lane, void* building, const LaneEvent* event);

// Reporter thread: all of the disk.
void LaneReporterPump(BuildingLane* lane);
// `lane` is NULL when the family is off. Its saves are linked all the same: a link that stayed
// behind would give the republic saved over a slot the history of the one that was there before.
bool LaneAssociateSave(const TsmHost* host, const LaneSpec* spec, BuildingLane* lane,
                       const char* sourceFolder, const char* destinationFolder, long long sourceState);

// Any thread. `out` is 30 KB: static storage, not the stack. Nothing is found while the last
// dispatch had no settled context: what is published may be of the save before.
bool LaneCopyBuilding(BuildingLane* lane, void* building, LaneRenderBuilding* out);
// The visible annex prefix; `size` must match its limit. Returns the copied length in owner->bytes.
bool LaneCopyAnnex(BuildingLane* lane, void* building, LaneAnnexOwner* owner, void* out, size_t size);
// The buildings there is something to show of. Returns how many, at most `limit`.
int LaneListBuildings(BuildingLane* lane, void** out, int limit);
// For a list of all of them, which needs the last month and not the 30 KB: the building in `slot`,
// 0 to LaneSlots. 1: it is in `out`, 0: there is none, -1: it is being written, so ask again.
#define LANE_RECENT_DAYS 31 // 30 closed days and a baseline for changes in crop stocks
struct LaneRecentBuilding
{
    void* building;
    long long loadState;
    int logicalId;
    int generation;
    int type;
    char displayId[8];
    char definition[LANE_DEFINITION_CAPACITY];
    int dayCount;
    LaneDay days[LANE_RECENT_DAYS]; // the newest it has, oldest first
};
int LaneSlots(const BuildingLane* lane);
int LaneCopyRecent(BuildingLane* lane, int slot, LaneRecentBuilding* out, int maxDays = LANE_RECENT_DAYS);
void LaneRecordRenderFault(BuildingLane* lane);
void LaneGetHealth(BuildingLane* lane, LaneHealth* out);

bool LaneRowIsValid(const LaneSpec* spec, const HistoryPersistenceRow* row);

// Arithmetic only.
void LaneSpanAdd(LaneSpan* span, const LaneDay* day);
void LaneAddDay(LaneHistory* history, const LaneDay* day);
// One metric over one bucket: its average over the days that measured it. False when none did.
bool LaneSpanAverage(const LaneSpanBucket* bucket, int metric, double* quantity, double* capacity,
                     int* days);
bool LaneSelfTest(const TsmHost* host, const LaneSpec* spec);

#endif
