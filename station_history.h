// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_STATION_HISTORY_H
#define TESMIO_STATION_HISTORY_H

#include <stddef.h>

// The passenger-station waiting-history collector reuses the storage feature's
// multi-series render schema (StorageRenderBuilding / StorageRenderSnapshot):
// each station stores four named series (workers / passengers / students /
// tourists), exactly as storage stores multiple named resources per building.
// See STATION_PANEL_RE.md for the static reverse-engineering evidence.
#include "storage_history.h"

struct TsmHost;

// Category order matches the panel builder's label mapping (STATION_PANEL_RE.md
// section 4.1): 0 = workers, 1 = passengers, 2 = students, 3 = tourists.
#define STATION_CATEGORY_COUNT 4
#define STATION_CAT_WORKERS 0
#define STATION_CAT_PASSENGERS 1
#define STATION_CAT_STUDENTS 2
#define STATION_CAT_TOURISTS 3
// Hard cap on persons classified per station per sample (a busy platform can
// hold hundreds of waiters); over-cap samples are marked, never latched off.
#define STATION_MAX_PERSONS 4096

// Per-day FLOW series (STATION_THROUGHPUT_RE.md §6). These are accumulated per
// in-game day (sums, not stock averages) and stored/rendered alongside the four
// waiting series as extra named lanes. Stored order matches this enum.
// arrivals and gave_up are inferred, not observed: the game only shows the queue
// length. gave_up is therefore "left the queue without boarding anything we saw", which
// waiting too long is the usual but not the only reason for. They are settled once per
// tick, after the vehicle walk has reported who boarded, so that a queue that shrank
// because a bus loaded is never read as people giving up. See StationHistorySettleFlow.
#define STATION_FLOW_COUNT 4
// How long a queue loss waits for a boarding to explain it, and the reverse. The
// two are written by the same boarding step, so one tick should do; eight is a
// fifth of a second. A boarding exactly this many ticks late still counts.
#define STATION_FLOW_SETTLE_TICKS 8
#define STATION_FLOW_ARRIVALS 0
#define STATION_FLOW_SERVED   1
#define STATION_FLOW_GAVEUP   2
#define STATION_FLOW_ALIGHT   3
// Series names shared by the collector (accumulate/emit) and the renderer
// (section split). Changing these changes the stored/parsed schema.
#define STATION_FLOW_NAME_ARRIVALS "arrivals"
#define STATION_FLOW_NAME_SERVED   "served"
#define STATION_FLOW_NAME_GAVEUP   "gave_up"
#define STATION_FLOW_NAME_ALIGHT   "alightings"
// Adjusted-workers/day (commute-weighted alightings). Persisted as an EXTRA named
// series (NOT part of STATION_FLOW_COUNT / flowAccum): it is appended to a day's
// row only when that day had at least MIN_SAMPLES alighters, so a day with NO
// observed alighter renders absent (present=0) rather than drawing a fabricated 0.
// This keeps the four base flow series byte-for-byte and gives the series a per-day
// presence guard.
// The guard is 1 (was 3) by OWNER DECISION: at 3 the plotted line was full of holes
// on quiet stops, and a complete line is worth more here than a strictly-sampled
// one - a single-visit day is noisy but TRUTHFUL, whereas an omitted day tells the
// reader nothing. 1 is the lowest the guard can go while keeping the distinction
// that matters: zero observed alighters is still ABSENT IN THE ARCHIVE - the stored
// record keeps saying "not observed" and never asserts a measured zero.
//
// CONTINUITY (owner decision, supersedes the "absent, never a plotted 0" reasoning
// as far as the PICTURE is concerned): the archive still stores absence, but the
// station RENDERER now draws an absent Service-history day as 0 so the plotted line
// has no holes. See stats_render.cpp DrawStationLaneSet, "Continuity fill". That is
// deliberately a RENDER-side choice: it is reversible, it does not corrupt rows
// already on disk, and it makes EXISTING historical gaps continuous - which writing
// new rows never could, because old days cannot be backfilled. Do NOT "fix" this by
// emitting fabricated 0 rows from CloseBucket().
#define STATION_FLOW_NAME_ADJUSTED "adjusted"
#define STATION_FLOW_ADJUSTED_MIN_SAMPLES 1
// Avg travel time to the stop (mean raw Person+0x70 = wait+ride over the day's
// alighters). Same extra-series treatment; it is emitted from inside the "adjusted"
// block (same adjSamples denominator) but keeps its OWN named threshold so the two
// can be reasoned about separately.
// The owner call arrived: this is now 1, MATCHING the adjusted guard above. It has
// to. Both lanes count the SAME adjSamples denominator, so at 3-vs-1 a thin day
// existed for "Adjusted workers" and did not exist for "Avg travel" - two lanes in
// the same section visibly disagreeing about whether the day happened. A one-visit
// mean is noisy, but the noise is visible in the line; a hole is not.
#define STATION_FLOW_NAME_TRAVEL "travel"
#define STATION_FLOW_TRAVEL_MIN_SAMPLES 1
// Avg bus fill (load factor, onboard/seats) over the ticks a bus was docked here.
// Stored as a PERCENTAGE (0..100) so the lane reads 0-100. Same extra-series
// treatment; its own sample counter with a >= MIN_SAMPLES guard.
#define STATION_FLOW_NAME_FILL "fill"
#define STATION_FLOW_FILL_MIN_SAMPLES 3
// Passengers carried PAST this stop: per bus VISIT, the onboard count on arrival
// minus the people who actually got off here. A bus that pulls in with 44 aboard
// and drops 14 carried 30 through. Same extra-named-series treatment as the three
// above. Its samples are VISITS, not ticks or persons, so the presence guard is 1:
// this is a daily SUM (like "alightings"), not a mean, so a single observed visit
// is already a truthful number and needs no averaging headroom. The guard still
// does its real job - a day with NO observed visit renders ABSENT rather than
// drawing a misleading 0 that would read as "nobody was carried past".
#define STATION_FLOW_NAME_CARRIED "carried"
#define STATION_FLOW_CARRIED_MIN_SAMPLES 1

struct StationHistoryConfig
{
    int enabled;
    unsigned char* exeBase;
    unsigned buildingTypeDescOffset;   // building + 0x318 -> typeDesc
    unsigned typeDescTypeOffset;       // typeDesc + 0x368 == 1 (passenger station)
    unsigned typeDescSubtypeOffset;    // typeDesc + 0x36C (sub-mode; recorded only)
    unsigned typeDescNameOffset;
    unsigned buildingDefinitionOffset;
    unsigned serializationIndexOffset;
    unsigned positionXOffset;
    unsigned positionZOffset;
    unsigned completionOffset;
    unsigned demolishedOffset;
    unsigned waitingVectorOffset;      // building + 0xBC0 (std::vector<Person*>)
    unsigned personTouristOffset;      // Person + 0x71C (tourist flag)
    unsigned personStudentOffset;      // Person + 0xC8  (student association ptr)
    unsigned personWorkerFlagOffset;   // Person + 0x748 (worker flag)
    unsigned personTripMetricOffset;   // Person + 0x90  (trip metric)
    unsigned personTripRefineOffset;   // Person + 0xA8  (trip-metric refinement)
    // Per-day FLOW inputs (STATION_THROUGHPUT_RE.md §6). flowEnabled gates the
    // whole flow feature; when 0 the collector reads none of the offsets below.
    int flowEnabled;
    unsigned dockedVehicleOffset;      // Building + 0xBB0 (UNVALIDATED docked Vehicle*)
    unsigned vehicleStationBackptrOffset; // Vehicle + 0xC80 (back-pointer == building)
    unsigned vehiclePhaseOffset;       // Vehicle + 0x594 (0 unload,1 board,2 complete)
    unsigned vehicleLoadBeginOffset;   // Vehicle + 0x4A8 (onboard Person* vector begin)
    unsigned vehicleLoadEndOffset;     // Vehicle + 0x4B0 (onboard Person* vector end)
    // When set, the vehicle-side collector (station_served_flow.cpp) owns the
    // SERVED and ALIGHTINGS daily series; the OLD Building+0xBB0 load-delta path
    // in AccumulateFlow stops writing flowAccum[SERVED]/[ALIGHT] (it is dead code
    // -- 0xBB0/0x5FD never validate at runtime). ARRIVALS/GAVEUP are unaffected.
    int servedFlowEnabled;
    // Gate for the adjusted-workers/day daily accumulators (commute-weighted
    // alightings, fed by StationHistoryAddAdjustedWorkers). Cleanly disable-able.
    int adjustedWorkersEnabled;
    // Gate for the bus-fill (load-factor) daily accumulators, fed by
    // StationHistoryAddBusFill. Cleanly disable-able.
    int busFillEnabled;
    // Gate for the carried-past daily accumulators (passengers aboard on arrival
    // who did not alight here), fed by StationHistoryAddCarriedThrough.
    int carriedThroughEnabled;
};

// All fields are scalar dispatch-level evidence acquired once by stats.cpp.
struct StationDispatchContext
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

// Init performs no game calls. The host readablePtr callback is the only game-memory seam.
bool StationHistoryInit(const TsmHost* host, const StationHistoryConfig* config);
void StationHistoryReset(void);
void StationHistoryBeginDispatch(const StationDispatchContext* context);
void StationHistoryObserveBuilding(void* building, void* guardedTypeDescriptor, int primaryType);
void StationHistoryObserveBuildingTypeChange(void* building, int primaryType);
void StationHistoryEndDispatch(void);
void StationHistoryAbortDispatch(void);

// Call only from the reporter thread. It owns directory creation, archive I/O and render publication.
void StationHistoryReporterPump(void);
bool StationHistoryAssociateSave(const char* sourceFolder, const char* destinationFolder,
                                  long long sourceState);
// `out` reuses the storage schema and must be caller-owned persistent storage.
bool StationHistoryCopyBuildingForPointer(void* building, StorageRenderBuilding* out);
// For a list of all stations, which needs the last week and not the 500 KB: the station at `index`
// of those there are now. 1: it is in `out`, 0: the list is shorter, -1: it is being written, so
// ask again, 2: there is one, with no day on record yet.
#define STATION_RECENT_DAYS 7
struct StationRecentDay
{
    int year;
    int day;
    float served; // people of the day; below 0 when that was not measured
    float gaveUp;
    float waiting;    // daily mean over all four categories; negative if incomplete
    float busFillPct; // archived percentage, not a fraction; negative if unobserved
};
struct StationRecentBuilding
{
    void* building;
    long long loadState;
    int logicalId;
    int generation;
    char displayId[8];
    char definition[STORAGE_DEFINITION_CAPACITY];
    int dayCount;
    StationRecentDay days[STATION_RECENT_DAYS]; // the newest it has, oldest first
};
int StationHistoryCopyRecent(int index, StationRecentBuilding* out);

// One-shot live classification probe used by the panel hook for runtime
// validation. Guarded reads via host readablePtr; skips unreadable persons.
// total receives the waiting-vector size (the panel's summed total); counts[]
// receives the four classified category counts; overCap flags a capped scan.
bool StationHistoryProbeCounts(void* building, int* total, int counts[STATION_CATEGORY_COUNT], int* overCap);

// Vehicle-side FLOW seam (station_served_flow.cpp). Sim-thread only, called from
// the dispatcher post-hook AFTER StationHistoryEndDispatch (so identity->building
// is current and the day bucket is open). AddServedFlow credits served/alight to
// the passenger station whose current building pointer == stationBuilding; it
// returns 1 if an operational identity with an open bucket matched, else 0 (the
// contribution is dropped -- station not yet settled/operational). QueryServedFlow
// reads back a station's current-day served/alight totals + name/serial for the
// SERVEDFLOW validation log (matches any used identity for the pointer).
int StationHistoryAddServedFlow(void* stationBuilding, int served, int alight);
// The walk could not follow a vehicle at this station this tick, and up to `atMost`
// people may have boarded it unseen. INT_MAX when not even that is known.
void StationHistoryBoardingsUnknown(void* stationBuilding, int atMost);
// Call exactly once per tick after all of the above. `boardingsComplete` is 0 when
// the walk did not run to the end; a queue loss is then left unexplained instead of
// being called giving up. This is what turns queue changes into arrivals/gave_up.
void StationHistorySettleFlow(int boardingsComplete);
// People who left a queue while a vehicle there could not be watched. They are in
// neither served nor gave_up. Diagnostic; cumulative since the last reset.
long long StationHistoryUnexplainedLosses(void);
int StationHistoryQueryServedFlow(void* stationBuilding, char* nameOut, int nameCap,
                                  int* serialOut, double* servedTodayOut, double* alightTodayOut);
// Adjusted-workers/day (commute-weighted alightings) + avg travel time.
// AddAdjustedWorkers credits K_alighters*prevAvgWeight (adjusted), K_alighters
// (samples), and K_alighters*prevAvgP70 (travelWeighted) to the station's open day
// bucket; QueryAdjusted reads today's totals + avg travel (travelWeighted/samples).
int StationHistoryAddAdjustedWorkers(void* stationBuilding, double adjusted, double samples,
                                     double travelWeighted);
int StationHistoryQueryAdjusted(void* stationBuilding, double* adjustedTodayOut,
                                double* adjSamplesOut, double* avgP70TodayOut);
// Bus fill (load factor). AddBusFill credits one per-tick load-factor sample
// (0..1) to the station's open day bucket; QueryBusFill reads today's avg fill
// (0..1 fraction) + sample count for the validation log.
int StationHistoryAddBusFill(void* stationBuilding, double loadFactor);
int StationHistoryQueryBusFill(void* stationBuilding, double* avgFillOut, double* fillSamplesOut);
// Carried past. AddCarriedThrough credits ONE closed bus visit: `carried` people
// who were aboard when the bus reached this stop and did not get off here, plus
// `visits` (normally 1) for the presence guard / confidence denominator.
// QueryCarried reads today's running total + visit count for the validation log.
int StationHistoryAddCarriedThrough(void* stationBuilding, double carried, double visits);
int StationHistoryQueryCarried(void* stationBuilding, double* carriedTodayOut,
                               double* carriedVisitsOut);

// Bounded parser and identity fixtures; safe to call during plugin startup.
// Diagnostic only; safe from any thread. Reuses StorageDayHealth because the two
// collectors close buckets through identical logic. See storage_history.h.
void StationHistoryGetDayHealth(StorageDayHealth* out);

bool StationHistorySelfTest(void);

#endif
