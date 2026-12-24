// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Vehicle-side SERVED / ALIGHTINGS collector. See station_served_flow.h for the
// predicate and design. Polls a validated passenger watchlist every tick, keeps a
// bounded per-consist tracking table, and credits per-station boarding/alighting
// deltas into station_history's existing daily buckets. Read-only; all game reads
// use a cheap address-range check and a local SEH guard.
#include "station_served_flow.h"
#include "station_history.h"
#include "tsm_abi.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include "stats_sample_range.h"
#include "stats_index.h"
#include "stats_perf.h"

namespace
{
// Bounded, sim-thread-local state (no locks: single sim thread, same discipline
// as the building dispatcher observation).
#define SERVEDFLOW_TYPE_CAP 512    // distinct vehicle descriptors cached per walk
#define SERVEDFLOW_TRACK_CAP 1024  // concurrent docked consists tracked for deltas
#define SERVEDFLOW_TALLY_CAP 512   // distinct stations logged per report interval
#define SERVEDFLOW_WATCH_CAP 8192  // above this many candidates, poll the full vector
#define SERVEDFLOW_REFRESH_TICKS 32

#define SERVEDFLOW_ONBOARD_CAP 256 // passengers told apart per consist; past it, counted net
#define SERVEDFLOW_WEIGHT_SAMPLE_CAP 64  // onboard persons sampled per bus for the avg weight

struct TrackEntry
{
    void* vehicle;      // consist-normalized vnorm pointer (the key)
    void* descriptor;   // type of the normalized head; a change breaks continuity
    void* routeBase;    // allocation identities only; never dereference across ticks
    void* loadBase;
    void* station;      // last-seen target station Building*
    int load;           // last-seen onboard passenger count
    long long lastTick; // tick of the last update (continuity guard)
    float prevAvgWeight;   // LAST tick's avg onboard commute weight (for alight crediting)
    float prevAvgP70;      // LAST tick's avg raw onboard +0x70 (for avg-travel crediting)
    int prevWeightSamples; // LAST tick's weight sample count
    // Carried-past visit state. A "visit" is one continuous run of ticks on which
    // this consist resolves to the SAME station. visitOpen==1 means a visit is
    // being accumulated for visitStation and has not been credited yet.
    int visitOpen;
    void* visitStation;    // the station this open visit belongs to
    int visitOnboard;      // onboard count on the FIRST tick of the visit (arrival)
    int visitAlighted;     // everybody credited as getting off at visitStation this visit
    long long seenTick;    // last tick the registry listed it, servicing a station or not
    // Who was aboard last tick. Eight off and eight on in one tick leaves the count as
    // it was; only the people can say it happened.
    void** onboard;        // slice of g_onboard, kept out of the tick-end sweep
    int onboardCount;      // -1 when they were not read
    int onboardSteady;     // the same people were once seen aboard on two ticks running
    int used;
};

struct StationTally
{
    void* station;
    int dockedNow;      // docked consists at this station on the current tick
    double avgwSum;     // sum of current-tick avg onboard weights (loaded buses only)
    int avgwN;          // count contributing to avgwSum
};

static const TsmHost* g_host = NULL;
static StationServedFlowConfig g_config = {};
static volatile long g_disabled = 0;       // first fault permanently disables the lane
static long long g_lastReportTick = -1;    // SERVEDFLOW log throttle bookkeeping

// Only indices into the current registry are authoritative. The saved vehicle
// address is a cookie to catch in-place swaps, never a license to dereference it.
struct WatchSlot
{
    unsigned index;
    unsigned char* vehicle;
};
static WatchSlot g_watch[SERVEDFLOW_WATCH_CAP];
static unsigned g_watchCount;
static unsigned char **g_watchBegin, **g_watchEnd;
static long long g_refreshTick;
static int g_watchDay;
static bool g_watchValid;

static TrackEntry g_track[SERVEDFLOW_TRACK_CAP];
static void* g_onboard[SERVEDFLOW_TRACK_CAP][SERVEDFLOW_ONBOARD_CAP];
static StationTally g_tally[SERVEDFLOW_TALLY_CAP];
static StatsIndex<SERVEDFLOW_TRACK_CAP> g_trackIndex;
static StatsIndex<SERVEDFLOW_TALLY_CAP> g_tallyIndex;
static int g_trackCount, g_tallyCount;

struct VehicleType
{
    int transportType; // -1: unknown, do not filter the vehicle
    int seats;         // 0: no usable seat capacity
};
static StatsIndex<SERVEDFLOW_TYPE_CAP> g_typeIndex;
static VehicleType g_types[SERVEDFLOW_TYPE_CAP];
static int g_typeCount;
static long long g_tableOverflow = 0;      // tracking table full (cumulative)
static long long g_tallyOverflow = 0;      // station tally full (cumulative)
static long long g_unmatchedPushes = 0;    // AddServedFlow returned 0 (station not settled)
static long long g_adjUnmatched = 0;       // AddAdjustedWorkers returned 0 (station not settled)
static bool g_consistLogged;  // one-time CONSIST_OBSERVED diagnostic latch
static long long g_fillCredited = 0;       // bus-fill samples accepted by station_history
static long long g_fillUnmatched = 0;      // AddBusFill returned 0 (station not settled)
static long long g_fillNoCapacity = 0;     // not a passenger vehicle / capacity unreadable
static long long g_fillConsistSkipped = 0; // consist member: capacity would need summing
static long long g_carriedVisits = 0;      // visits closed and credited (cumulative)
static long long g_carriedUnmatched = 0;   // AddCarriedThrough returned 0 (station not settled)
static long long g_carriedAnomalies = 0;   // alighted > onboard-at-arrival (clamped to 0)

// Keep the load in a non-inlined callee of the SEH wrapper. With Clang's
// asynchronous exceptions a plain inline load can escape the protected range.
// Output is used only on success; a torn optional field cannot end the walk.
template<class T> static __declspec(noinline) T LoadRaw(const void* address)
{
    return *(const volatile T*)address;
}

template<class T> static __declspec(noinline) bool ReadField(const void* address, T* out)
{
    if (!StatsSampleRange(address, sizeof(T))) return false;
    __try { *out = LoadRaw<T>(address); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Onboard passenger count = (vnorm+0x4B0 - vnorm+0x4A8)/8. Keep the vector
// pointer with its count so both identity and commute reads use the same view.
static int ReadLoad(unsigned char* vnorm, unsigned char** begin, bool* everyVehicleRead)
{
    unsigned char* end;
    if (!ReadField(vnorm + g_config.loadBeginOffset, begin) ||
        !ReadField(vnorm + g_config.loadEndOffset, &end))
    {
        *everyVehicleRead = false;
        return -1;
    }
    ULONG_PTR lb = (ULONG_PTR)*begin, le = (ULONG_PTR)end;
    if (le >= lb && !(lb % sizeof(void*)) && !(le % sizeof(void*)) &&
        StatsSampleRange(*begin, (size_t)(le - lb)))
    {
        ULONG_PTR l = (le - lb) / sizeof(void*);
        if (l <= 0x10000) return (int)l;
    }
    return -1;
}

static bool PassengerStation(unsigned char* building)
{
    unsigned char* td;
    int type;
    return StatsSampleRange(building, 1) && ReadField(building + g_config.buildingTypeDescOffset, &td) &&
           StatsSampleRange(td, 1) &&
           ReadField(td + g_config.typeDescTypeOffset, &type) && type == (int)g_config.stationType;
}

static __declspec(noinline) void CopyOnboardRaw(void** out, unsigned char* begin, size_t bytes)
{
    memcpy(out, begin, bytes);
}

static __declspec(noinline) bool CopyOnboard(void** out, unsigned char* begin, int count)
{
    size_t bytes = (size_t)count * sizeof(void*);
    if (!StatsSampleRange(begin, bytes)) return false;
    __try { CopyOnboardRaw(out, begin, bytes); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Finite check without <float.h>: NaN fails x==x; +/-inf fail the magnitude bound.
static bool IsFiniteF(float x) { return x == x && x <= 3.4e38f && x >= -3.4e38f; }

static bool PassengerCandidate(VehicleType type)
{
    return type.transportType < 0 || type.transportType == (int)g_config.passengerTransportType;
}

// Cache classification per descriptor for this poll, not across ticks: many
// vehicles share a descriptor, but its address could be reused. A full cache
// only costs an uncached read, never lost evidence.
static VehicleType ReadVehicleType(unsigned char* td)
{
    VehicleType result = { -1, 0 };
    if (!StatsSampleRange(td, 1)) return result;
    int slot = g_typeIndex.find(td);
    if (slot >= 0) return g_types[slot];
    float capacity;
    if (ReadField(td + g_config.transportTypeOffset, &result.transportType) &&
        g_config.busFillEnabled && result.transportType == (int)g_config.passengerTransportType &&
        ReadField(td + g_config.capacityOffset, &capacity) && IsFiniteF(capacity) &&
        capacity >= 1.0f && capacity <= 100000.0f) result.seats = (int)capacity;
    if (g_typeCount < SERVEDFLOW_TYPE_CAP)
    {
        g_typeIndex.put(td, g_typeCount);
        g_types[g_typeCount++] = result;
    }
    return result;
}

// Labor-weight ladder: highest band whose ascending threshold <= t. Pure config
// lookup (retunable via [servedflow]); NOT a call to the game's mapping function.
static float LadderWeight(float t)
{
    for (int b = 7; b >= 0; --b)
        if (t >= g_config.ladderThreshold[b]) return g_config.ladderWeight[b];
    return g_config.ladderWeight[0];
}

// Mean onboard commute weight AND mean raw commute time (+0x70) for a consist
// (sample up to K onboard persons). role (+0x748 != 0) => weight 1.0 but its raw
// +0x70 still counts toward avg travel; non-finite +0x70 persons are skipped from
// both. *samplesOut gets the contributing count; *avgP70Out gets the mean raw
// +0x70. Returns the mean weight (0 with 0 samples).
template<bool individual>
static __declspec(noinline) float ComputeAvgWeightRaw(void* const* onboard, int count,
                                                     int* samplesOut, float* avgP70Out)
{
    size_t span = (size_t)g_config.personRoleFlagOffset + sizeof(int);
    if (span < (size_t)g_config.personCommuteOffset + sizeof(float))
        span = (size_t)g_config.personCommuteOffset + sizeof(float);
    int sampleN = count < SERVEDFLOW_WEIGHT_SAMPLE_CAP ? count : SERVEDFLOW_WEIGHT_SAMPLE_CAP;
    double wSum = 0.0, p70Sum = 0.0;
    int n = 0;
    for (int j = 0; j < sampleN; ++j)
    {
        unsigned char* person = (unsigned char*)onboard[j];
        float p70;
        int role;
        if (!StatsSampleRange(person, span)) continue;
        if constexpr (individual)
        {
            if (!ReadField(person + g_config.personCommuteOffset, &p70) ||
                !ReadField(person + g_config.personRoleFlagOffset, &role)) continue;
        }
        else
        {
            p70 = *(const volatile float*)(person + g_config.personCommuteOffset);
            role = *(const volatile int*)(person + g_config.personRoleFlagOffset);
        }
        if (!IsFiniteF(p70)) continue;
        wSum += (double)(role != 0 ? g_config.ladderWeight[0] : LadderWeight(p70));
        p70Sum += (double)p70;
        ++n;
    }
    *samplesOut = n;
    if (avgP70Out) *avgP70Out = n > 0 ? (float)(p70Sum / (double)n) : 0.0f;
    return n > 0 ? (float)(wSum / (double)n) : 0.0f;
}

// One local SEH frame per bus in the common case, not two guarded calls per
// passenger. On a fault retry field by field to retain every readable sample.
static __declspec(noinline) float ComputeAvgWeight(void* const* onboard, int count,
                                                  int* samplesOut, float* avgP70Out)
{
    __try { return ComputeAvgWeightRaw<false>(onboard, count, samplesOut, avgP70Out); }
    __except (EXCEPTION_EXECUTE_HANDLER)
    { return ComputeAvgWeightRaw<true>(onboard, count, samplesOut, avgP70Out); }
}

// Resolve the consist's CURRENT servicing station (the runtime-validated fix).
// Primary: route_vec[ridx] -- the current stop -- which the candidate dump found
// is a type-1 station in 205/230 alighting events; +0x528 advances away at
// drop-offs (only 150/230). Fallback: consist-normalized +0x528 when it is
// type-1. Returns NULL if neither resolves to a type-1 passenger station.
static unsigned char* ResolveStation(unsigned char* vnorm, unsigned char** routeBase)
{
    unsigned char *rvbeg, *rvend, *candidate;
    int ridx;
    if (ReadField(vnorm + g_config.routeBeginOffset, &rvbeg) && rvbeg &&
        ReadField(vnorm + g_config.routeEndOffset, &rvend) && rvend &&
        ReadField(vnorm + g_config.routeIndexOffset, &ridx))
    {
        ULONG_PTR rb = (ULONG_PTR)rvbeg, re = (ULONG_PTR)rvend;
        if (re >= rb && !(rb % sizeof(void*)) && !(re % sizeof(void*)) &&
            StatsSampleRange(rvbeg, (size_t)(re - rb)))
        {
            *routeBase = rvbeg;
            ULONG_PTR count = (re - rb) / sizeof(void*);
            if (count <= 1024 && ridx >= 0 && (ULONG_PTR)ridx < count &&
                ReadField(rvbeg + (size_t)ridx * sizeof(void*), &candidate) &&
                PassengerStation(candidate)) return candidate;
        }
    }
    if (ReadField(vnorm + g_config.stationOffset, &candidate) && PassengerStation(candidate))
        return candidate;
    return NULL;
}

// A free slot, or (failing that) a stale one whose consist was not seen last
// tick. A walk only refreshes slots, so each need be checked at most once.
static int TrackClaim(long long tick, int* cursor)
{
    if (g_trackCount < SERVEDFLOW_TRACK_CAP) return g_trackCount++;
    while (*cursor < g_trackCount)
    {
        int i = (*cursor)++;
        if (g_track[i].lastTick < tick - 1) return i;
    }
    return -1;
}

static void TallyBeginTick(void)
{
    for (int i = 0; i < g_tallyCount; ++i)
    {
        g_tally[i].dockedNow = 0;
        g_tally[i].avgwSum = 0.0;
        g_tally[i].avgwN = 0;
    }
}

// Bump the station's current-tick docked count and (when the bus has onboard
// passengers, samples>0) fold its avg onboard weight into avgw_now.
static void TallyBump(void* station, float avgWeight, int weightSamples)
{
    int slot = g_tallyIndex.find(station);
    if (slot < 0)
    {
        if (g_tallyCount == SERVEDFLOW_TALLY_CAP) { g_tallyOverflow++; return; }
        slot = g_tallyCount++;
        g_tally[slot].station = station;
        g_tallyIndex.put(station, slot);
    }
    if (!g_config.discoveryLogging) return;
    g_tally[slot].dockedNow++;
    if (weightSamples > 0) { g_tally[slot].avgwSum += (double)avgWeight; g_tally[slot].avgwN++; }
}

// Close an open visit and credit its carried-past count ONCE, to the station the
// visit belonged to. carriedThrough = max(0, onboardAtArrival - alightedThisVisit):
// the people who were aboard when the bus reached this stop and did not get off
// here. Boardings during the visit are deliberately excluded (they are NOT carried
// past this stop; they got on here). A negative pre-clamp value means more people
// alighted than we ever saw aboard - only possible if the arrival baseline was
// missed - so it is counted as an anomaly and credited as 0, never as a negative.
// Always clears visitOpen, so a visit can never be credited twice.
static void CloseVisit(TrackEntry* e)
{
    if (!e || !e->visitOpen) return;
    e->visitOpen = 0;
    void* station = e->visitStation;
    int carried = e->visitOnboard - e->visitAlighted;
    e->visitStation = NULL;
    e->visitOnboard = 0;
    e->visitAlighted = 0;
    if (carried < 0) { ++g_carriedAnomalies; carried = 0; }
    if (!station || carried <= 0) return;    // nothing to credit
    if (StationHistoryAddCarriedThrough(station, (double)carried, 1.0)) ++g_carriedVisits;
    else ++g_carriedUnmatched;
}

// Open a fresh visit for this consist at `station`, baselined on the onboard count
// observed on this (the visit's first) tick.
static void OpenVisit(TrackEntry* e, void* station, int load)
{
    e->visitOpen = 1;
    e->visitStation = station;
    e->visitOnboard = load < 0 ? 0 : load;
    e->visitAlighted = 0;
}

// Credit what changed aboard since the last tick to the station `e` was servicing then,
// and make `load` the new baseline. Safe to call once per car of a consist.
static void CreditLoadChange(TrackEntry* e, int load, void* const* onboard, int onboardCount)
{
    int kept = load < e->load ? load : e->load; // all the counts alone can say
    if (onboardCount > 0 && onboardCount == e->onboardCount &&
        memcmp(onboard, e->onboard, (size_t)onboardCount * sizeof(void*)) == 0)
    {
        e->onboardSteady = 1;
        return; // load and identities unchanged; no need to copy them back
    }
    else if (e->onboardSteady && onboardCount >= 0 && e->onboardCount >= 0)
    {
        // Compare the people. Trusted only once this vehicle has been seen to carry the
        // same list from one tick to the next, or a list the game rebuilds every tick
        // would read as everybody getting off and on.
        // Multiset intersection, not set membership: repeated pointers (even
        // nulls) match only as often as they appear on BOTH ticks.
        static StatsIndex<SERVEDFLOW_ONBOARD_CAP> remaining;
        remaining.clear();
        int nulls = 0;
        for (int i = 0; i < onboardCount; ++i)
        {
            if (!onboard[i]) { ++nulls; continue; }
            int count = remaining.find(onboard[i]);
            remaining.put(onboard[i], count < 0 ? 1 : count + 1);
        }
        kept = 0;
        for (int i = 0; i < e->onboardCount; ++i)
        {
            void* person = e->onboard[i];
            if (!person)
            {
                if (nulls > 0) { --nulls; ++kept; }
                continue;
            }
            int count = remaining.find(person);
            if (count > 0) { remaining.put(person, count - 1); ++kept; }
        }
    }
    int served = load - kept, alight = e->load - kept;
    e->load = load;
    e->onboardCount = onboardCount;
    if (onboardCount > 0) memcpy(e->onboard, onboard, (size_t)onboardCount * sizeof(void*));
    if (!served && !alight) return;
    if (!StationHistoryAddServedFlow(e->station, served, alight)) g_unmatchedPushes++;
    if (!alight) return;
    // The same people that feed the ALIGHTINGS series feed the visit's alighted-here
    // total, so "carried past" is exactly "aboard on arrival minus who got off here".
    if (e->visitOpen && e->visitStation == e->station)
    {
        int room = 0x7FFFFFFF - e->visitAlighted;
        e->visitAlighted += (alight < room ? alight : room);  // no overflow
    }
    // Adjusted-workers: weight the K alighters by the PREVIOUS tick's avg (they were
    // still onboard then, so they're in that average).
    if (g_config.adjustedWorkersEnabled && e->prevWeightSamples > 0)
    {
        double adjusted = (double)alight * (double)e->prevAvgWeight;
        double travel = (double)alight * (double)e->prevAvgP70;
        if (!StationHistoryAddAdjustedWorkers(e->station, adjusted, (double)alight, travel))
            g_adjUnmatched++;
    }
}

// The vehicle has just stopped servicing e->station. A vehicle cannot have gone anywhere
// in one tick, so whoever got on or off during it did so there.
static void CreditDeparture(TrackEntry* e, int load, void* const* onboard, int onboardCount,
                            long long tick)
{
    if (e->lastTick != tick - 1) return;
    if (load < 0) StationHistoryBoardingsUnknown(e->station, INT_MAX);
    else CreditLoadChange(e, load, onboard, onboardCount);
}

// No trusted game-side vehicle generation number. On evidence of address
// reuse, discard both the departure baseline and the old open visit.
static void BreakContinuity(TrackEntry* e, long long tick)
{
    if (e->lastTick == tick - 1) StationHistoryBoardingsUnknown(e->station, INT_MAX);
    e->visitOpen = e->onboardSteady = 0;
    e->lastTick = tick - 2; // stale, even if the replacement is at the same stop
}

// A missing vehicle is not a departure we observed. Do not credit a demolished
// bus's old onboard count as carried through. A freight head still listed after
// detaching its passenger cars, on the other hand, has not vanished.
static bool ReportVanishedVehicles(long long tick, bool checkedRegistry, unsigned char** begin, unsigned count)
{
    for (int i = 0; i < g_trackCount; ++i)
    {
        TrackEntry* e = &g_track[i];
        if (e->lastTick >= tick) continue;
        // Only the passenger car was watched. If it detached without moving,
        // check all heads once for this tick; never dereference a saved address.
        if (!checkedRegistry && e->seenTick != tick && (e->lastTick == tick - 1 || e->visitOpen))
        {
            for (unsigned j = 0; j < count; ++j)
            {
                unsigned char* vehicle;
                if (!ReadField(begin + j, &vehicle)) return false;
                int slot = g_trackIndex.find(vehicle);
                if (slot >= 0) g_track[slot].seenTick = tick;
            }
            checkedRegistry = true;
        }
        if (e->seenTick != tick)
        {
            if (e->lastTick == tick - 1) StationHistoryBoardingsUnknown(e->station, INT_MAX);
            if (e->visitOpen || e->onboardSteady) e->visitOpen = e->onboardSteady = 0;
        }
        else if (e->visitOpen) CloseVisit(e);
    }
    return true;
}

// Same vector bounds do not imply same occupants (e.g. swap-and-pop plus
// append). Check the watched slots BEFORE crediting anything, so a change can
// restart discovery immediately. The sim thread owns the vector throughout.
static __declspec(noinline) bool SlotsMatchRaw(unsigned char* volatile* begin, unsigned count)
{
    for (unsigned i = 0; i < g_watchCount; ++i)
        if (g_watch[i].index >= count || begin[g_watch[i].index] != g_watch[i].vehicle)
            return false;
    return true;
}

static __declspec(noinline) bool SlotsMatch(unsigned char** begin, unsigned count)
{
    __try { return SlotsMatchRaw(begin, count); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Poll every passenger candidate on every tick. Discovery uses the same loop
// over the whole registry, populating the watchlist as it goes. An overfull
// list or a bad read forces another full walk rather than hiding a vehicle.
static bool WalkAndMaybeLog(long long tick, int dayOfYear)
{
    unsigned char* base = g_config.exeBase;
    const void* beginSlot = base + g_config.registryBeginRva;
    const void* endSlot   = base + g_config.registryEndRva;
    unsigned char **begin, **end;
    if (!ReadField(beginSlot, &begin) || !ReadField(endSlot, &end)) return false;
    if ((!begin) != (!end)) return false;
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
    if (b < a || (a % sizeof(void*)) || (b % sizeof(void*))) return false;
    if ((b - a) / sizeof(void*) > g_config.countCap) return false;
    if (begin && !StatsSampleRange(begin, (size_t)(b - a))) return false;
    unsigned count = (unsigned)((b - a) / sizeof(void*));
    StatsPerfTickData.vehicles = (int)count;

    bool refresh = !g_watchValid || begin != g_watchBegin || end != g_watchEnd ||
                   dayOfYear != g_watchDay || tick <= g_refreshTick ||
                   tick - g_refreshTick >= SERVEDFLOW_REFRESH_TICKS || !SlotsMatch(begin, count);
    if (refresh)
    {
        g_watchCount = 0;
        g_watchBegin = begin;
        g_watchEnd = end;
        g_watchDay = dayOfYear;
        g_refreshTick = tick;
        g_watchValid = true;
    }

    size_t span = (size_t)g_config.vehicleSize;
    if (span < (size_t)g_config.loadEndOffset + sizeof(void*))
        span = (size_t)g_config.loadEndOffset + sizeof(void*);
    if (span < (size_t)g_config.vehTypeDescOffset + sizeof(void*))
        span = (size_t)g_config.vehTypeDescOffset + sizeof(void*);

    g_typeIndex.clear();
    g_typeCount = 0;
    int staleCursor = 0;
    if (g_config.discoveryLogging) TallyBeginTick();
    int dockedThisTick = 0;
    bool everyVehicleRead = true;
    static void* onboard[SERVEDFLOW_ONBOARD_CAP];

    unsigned limit = refresh ? count : g_watchCount;
    for (unsigned i = 0; i < limit; ++i)
    {
        unsigned char *v, *parent, *desc;
        if (!refresh) v = g_watch[i].vehicle; // just matched the live slot
        else if (!ReadField(begin + i, &v)) return false;
        if (!v) continue;
        if (!StatsSampleRange(v, span) || !ReadField(v + g_config.parentOffset, &parent) ||
            !ReadField(v + g_config.vehTypeDescOffset, &desc))
        { everyVehicleRead = false; continue; }
        unsigned char* vnorm = parent ? parent : v;
        unsigned char* headDesc = desc;
        if (parent && (!StatsSampleRange(parent, span) ||
                       !ReadField(parent + g_config.vehTypeDescOffset, &headDesc)))
        { everyVehicleRead = false; continue; }

        int idx = g_trackIndex.find(vnorm);
        if (idx >= 0) g_track[idx].seenTick = tick;
        VehicleType type = ReadVehicleType(desc);
        VehicleType head = parent ? ReadVehicleType(headDesc) : type;
        // A torn optional descriptor is not evidence of replacement. Compare
        // only validated identities, retaining the last good one across faults.
        if (head.transportType < 0 || (g_config.busFillEnabled && PassengerCandidate(head) && !head.seats))
            headDesc = NULL;
        if (idx >= 0 && headDesc && g_track[idx].descriptor != headDesc)
        {
            if (g_track[idx].descriptor) BreakContinuity(&g_track[idx], tick);
            g_track[idx].descriptor = headDesc;
        }

        // The passenger car, not necessarily its locomotive, makes a consist
        // eligible. Missing optional type metadata cannot rule out boardings.
        if (!PassengerCandidate(type) && (!parent || !PassengerCandidate(head)))
        {
            if (!refresh) g_watchValid = false; // no longer a passenger candidate
            continue;
        }
        if (refresh)
        {
            if (g_watchCount < SERVEDFLOW_WATCH_CAP) g_watch[g_watchCount++] = { i, v };
            else g_watchValid = false;
        }
        bool credited = idx >= 0 && g_track[idx].lastTick == tick;

        // No phase gate: alightings occur at phase 0 and 2. Read the list
        // itself only for a visit or a just-departed vehicle's final delta.
        unsigned char* passengers = NULL;
        int load = credited ? g_track[idx].load : ReadLoad(vnorm, &passengers, &everyVehicleRead);
        if (parent && !g_consistLogged)
        {
            g_consistLogged = true;
            g_host->log("stats SERVEDFLOW CONSIST_OBSERVED vnorm=%p child=%p load=%d",
                        (void*)vnorm, (void*)v, load);
        }
        if (credited) continue; // same consist already credited
        unsigned char* route = NULL;
        unsigned char* target = load < 0 ? NULL : ResolveStation(vnorm, &route);
        // A load vector can grow during a boarding. A route can be edited.
        // Replacement of BOTH allocations together suggests a new vehicle of
        // the same type, so do not infer a passenger exchange from that tick.
        if (idx >= 0 && route && g_track[idx].routeBase && route != g_track[idx].routeBase &&
            passengers != g_track[idx].loadBase) BreakContinuity(&g_track[idx], tick);
        if (!target && (idx < 0 || g_track[idx].lastTick != tick - 1)) continue;
        int copied = load;
        if (load > SERVEDFLOW_ONBOARD_CAP)
            copied = target && g_config.adjustedWorkersEnabled ? SERVEDFLOW_WEIGHT_SAMPLE_CAP : 0;
        if (copied > 0 && !CopyOnboard(onboard, passengers, copied)) copied = 0;
        int onboardCount = copied == load ? load : -1; // unavailable: count net only
        if (!target)
        {
            CreditDeparture(&g_track[idx], load, onboard, onboardCount, tick);
            if (load < 0) g_track[idx].visitOpen = 0; // unreadable, not a confirmed departure
            continue;
        }

        int curSamples = 0;
        float curAvgWeight = 0.0f, curAvgP70 = 0.0f;
        if (g_config.adjustedWorkersEnabled && copied > 0)
            curAvgWeight = ComputeAvgWeight(onboard, copied, &curSamples, &curAvgP70);

        if (idx >= 0)
        {
            TrackEntry* e = &g_track[idx];
            // Diff only across consecutive ticks at the SAME station for the SAME
            // consist; a reused ptr, a station change, or a gap starts a fresh visit.
            bool sameVisit = (e->station == target && e->lastTick == tick - 1);
            if (!sameVisit)
            {
                CreditDeparture(e, load, onboard, onboardCount, tick);
                // No baseline for this stop yet, so a boarding right now is unseen.
                if (e->lastTick != tick - 1) StationHistoryBoardingsUnknown(target, load);
            }
            // Visit bookkeeping FIRST, so the alight credited below lands in the
            // right visit. A station change or a tick gap ends the previous visit
            // (crediting its carried-past to the OLD station) and starts a new one
            // baselined on this tick's onboard count.
            if (g_config.carriedThroughEnabled && !sameVisit)
            {
                CloseVisit(e);
                OpenVisit(e, target, load);
            }
            if (sameVisit) CreditLoadChange(e, load, onboard, onboardCount);
            e->station = target;
            if (!sameVisit) // the baseline of the new visit
            {
                e->load = load;
                e->onboardCount = onboardCount;
                if (onboardCount > 0)
                    memcpy(e->onboard, onboard, (size_t)onboardCount * sizeof(void*));
            }
            e->lastTick = tick;
            e->prevAvgWeight = curAvgWeight;      // update AFTER crediting
            e->prevAvgP70 = curAvgP70;
            e->prevWeightSamples = curSamples;
        }
        else
        {
            StationHistoryBoardingsUnknown(target, load); // first sight: nothing to compare with
            int slot = TrackClaim(tick, &staleCursor);
            if (slot < 0) { g_tableOverflow++; continue; } // table full of live visits
            idx = slot;
            TrackEntry* e = &g_track[slot];
            // A recycled STALE slot may still hold the previous consist's open
            // visit; close it (crediting its own station) before the slot changes
            // owner, so a visit is never silently dropped or mis-attributed.
            if (e->used)
            {
                CloseVisit(e);
                g_trackIndex.erase(e->vehicle);
            }
            g_trackIndex.put(vnorm, slot);
            e->vehicle = vnorm;
            e->descriptor = headDesc;
            e->onboard = g_onboard[slot];
            e->station = target;
            e->load = load;
            e->onboardCount = onboardCount;
            e->onboardSteady = 0;
            if (onboardCount > 0)
                memcpy(e->onboard, onboard, (size_t)onboardCount * sizeof(void*));
            e->seenTick = tick;
            e->lastTick = tick;
            if (g_config.carriedThroughEnabled) OpenVisit(e, target, load);
            e->prevAvgWeight = curAvgWeight;       // baseline for the next tick
            e->prevAvgP70 = curAvgP70;
            e->prevWeightSamples = curSamples;
            e->used = 1;
        }
        g_track[idx].routeBase = route;
        g_track[idx].loadBase = passengers;
        // Bus fill (load factor): ONE sample per docked tick per bus, so the daily
        // mean is time-weighted over the ticks buses actually spent at this stop.
        // Reached only after the per-tick dedup above, so a consist/vehicle can
        // contribute at most one sample per tick. Consists are SKIPPED (fail
        // closed): correct consist capacity is the SUM over members (each member's
        // own +0x1748 descriptor), and dividing the consist's onboard by a single
        // car's seats would over-report fill. Buses are single vehicles.
        if (g_config.busFillEnabled)
        {
            if (parent) ++g_fillConsistSkipped;
            else
            {
                int capacity = type.seats;
                if (capacity <= 0) ++g_fillNoCapacity;
                else
                {
                    double loadFactor = (double)load / (double)capacity;
                    if (loadFactor < 0.0) loadFactor = 0.0;
                    if (loadFactor > 1.0) loadFactor = 1.0;   // count >100% as full
                    if (StationHistoryAddBusFill(target, loadFactor)) ++g_fillCredited;
                    else ++g_fillUnmatched;
                }
            }
        }
        TallyBump(target, curAvgWeight, curSamples);
        ++dockedThisTick;
    }

    if (!ReportVanishedVehicles(tick, refresh, begin, count)) return false;

    // Throttled SERVEDFLOW validation log: one line per station visited this
    // interval (served/alight-today read back from station_history's day bucket),
    // plus a summary. Reading back keeps station_history the single source of truth.
    if (g_lastReportTick < 0 || (tick - g_lastReportTick) >= (long long)g_config.reportEveryTicks)
    {
        int stations = 0;
        double totServed = 0.0, totAlight = 0.0;
        for (int i = 0; i < g_tallyCount; ++i)
        {
            char name[STORAGE_DEFINITION_CAPACITY];
            name[0] = 0;
            int serial = -1;
            double served = 0.0, alight = 0.0;
            double adjusted = 0.0, adjSamples = 0.0, avgP70 = 0.0;
            double avgFill = 0.0, fillSamples = 0.0;
            double carried = 0.0, carriedVisits = 0.0, avgwNow = 0.0;
            if (g_config.discoveryLogging)
            {
                StationHistoryQueryAdjusted(g_tally[i].station, &adjusted, &adjSamples, &avgP70);
                StationHistoryQueryBusFill(g_tally[i].station, &avgFill, &fillSamples);
                StationHistoryQueryCarried(g_tally[i].station, &carried, &carriedVisits);
                if (g_tally[i].avgwN) avgwNow = g_tally[i].avgwSum / (double)g_tally[i].avgwN;
            }
            if (StationHistoryQueryServedFlow(g_tally[i].station,
                                              g_config.discoveryLogging ? name : NULL,
                                              sizeof(name), &serial, &served, &alight))
            {
                // The per-station detail is discovery volume; the totals it feeds
                // are NOT, so they are accumulated either way and the rollup
                // below stays correct with the detail switched off.
                if (g_config.discoveryLogging)
                {
                    g_host->log("stats SERVEDFLOW station def=\"%s\" serial=%d served_today=%.0f "
                                "alight_today=%.0f docked_now=%d adjusted_today=%.2f adj_samples=%.0f "
                                "avgp70_today=%.2f avgw_now=%.3f fill_today=%.3f fill_samples=%.0f "
                                "carried_today=%.0f carried_visits=%.0f building=%p",
                                name, serial, served, alight, g_tally[i].dockedNow,
                                adjusted, adjSamples, avgP70, avgwNow, avgFill, fillSamples,
                                carried, carriedVisits, g_tally[i].station);
                }
                totServed += served;
                totAlight += alight;
            }
            else if (g_config.discoveryLogging)
            {
                g_host->log("stats SERVEDFLOW station def=\"?\" serial=-1 served_today=0 "
                            "alight_today=0 docked_now=%d adjusted_today=%.2f adj_samples=%.0f "
                            "avgp70_today=%.2f avgw_now=%.3f fill_today=%.3f fill_samples=%.0f "
                            "carried_today=%.0f carried_visits=%.0f building=%p unsettled=1",
                            g_tally[i].dockedNow, adjusted, adjSamples, avgP70, avgwNow,
                            avgFill, fillSamples, carried, carriedVisits, g_tally[i].station);
            }
            ++stations;
        }
        g_host->log("stats SERVEDFLOW tick=%lld stations=%d total_served_today=%.0f "
                    "total_alight_today=%.0f tracked=%d docked_now_total=%d "
                    "table_overflow=%lld tally_overflow=%lld unmatched_pushes=%lld "
                    "adj_unmatched=%lld fill_credited=%lld fill_unmatched=%lld "
                    "fill_nocap=%lld fill_consist_skipped=%lld carried_visits_total=%lld "
                    "carried_unmatched=%lld carried_anomalies=%lld unexplained_losses=%lld",
                    tick, stations, totServed, totAlight, g_trackCount, dockedThisTick,
                    g_tableOverflow, g_tallyOverflow, g_unmatchedPushes, g_adjUnmatched,
                    g_fillCredited, g_fillUnmatched, g_fillNoCapacity, g_fillConsistSkipped,
                    g_carriedVisits, g_carriedUnmatched, g_carriedAnomalies,
                    StationHistoryUnexplainedLosses());

        g_tallyIndex.clear();
        g_tallyCount = 0;
        memset(g_tally, 0, sizeof(g_tally)); // fresh interval
        g_lastReportTick = tick;
    }
    return everyVehicleRead;
}
} // namespace

bool StationServedFlowInit(const TsmHost* host, const StationServedFlowConfig* config)
{
    if (!host || !config) return false;
    g_host = host;
    g_config = *config;
    if (!g_config.countCap) g_config.countCap = 65536;
    if (g_config.countCap > 1048576) g_config.countCap = 1048576;
    if (!g_config.reportEveryTicks) g_config.reportEveryTicks = 256;
    if (!g_config.vehicleSize) g_config.vehicleSize = 0x1C30;
    // Bus-fill offsets: verified defaults if the ini omitted / zeroed them.
    if (!g_config.vehTypeDescOffset) g_config.vehTypeDescOffset = 0x1748;
    if (!g_config.transportTypeOffset) g_config.transportTypeOffset = 0x8650;
    if (!g_config.capacityOffset) g_config.capacityOffset = 0x8654;
    if (!g_config.passengerTransportType) g_config.passengerTransportType = 7;
    // Ladder defaults if the ini did not supply a full, ascending threshold set
    // (band 0 must be reachable, i.e. threshold[0] <= any value).
    bool ladderOk = g_config.ladderThreshold[0] <= 0.0f;
    for (int b = 1; b < 8 && ladderOk; ++b)
        if (!(g_config.ladderThreshold[b] > g_config.ladderThreshold[b - 1])) ladderOk = false;
    if (!ladderOk)
    {
        static const float kThr[8] = { 0.0f, 30.0f, 60.0f, 90.0f, 120.0f, 150.0f, 180.0f, 210.0f };
        static const float kWt[8]  = { 1.0f, 1.2f, 1.5f, 2.0f, 2.5f, 3.0f, 3.5f, 4.0f };
        memcpy(g_config.ladderThreshold, kThr, sizeof(kThr));
        memcpy(g_config.ladderWeight, kWt, sizeof(kWt));
        if (g_host && g_host->log)
            g_host->log("stats SERVEDFLOW invalid ladder config; using verified default");
    }
    g_disabled = 0;
    g_tableOverflow = g_tallyOverflow = g_unmatchedPushes = g_adjUnmatched = 0;
    g_fillCredited = g_fillUnmatched = g_fillNoCapacity = g_fillConsistSkipped = 0;
    g_carriedVisits = g_carriedUnmatched = g_carriedAnomalies = 0;
    StationServedFlowReset();
    return true;
}

void StationServedFlowReset(void)
{
    // Open carried-past visits are DROPPED, not credited: a reset is a seam
    // (save/generation change), and a visit's arrival baseline was taken before it.
    g_watchValid = false;
    g_watchCount = 0;
    g_lastReportTick = -1;
    g_trackIndex.clear();
    g_tallyIndex.clear();
    g_typeIndex.clear();
    g_trackCount = g_tallyCount = g_typeCount = 0;
    memset(g_track, 0, sizeof(g_track));
    memset(g_tally, 0, sizeof(g_tally));
}

void StationServedFlowObserve(long long tick, int dayOfYear)
{
    if (!g_config.enabled || !g_host) return;
    bool complete = false;
    if (InterlockedCompareExchange(&g_disabled, 0, 0))
    {
        StationHistorySettleFlow(0);
        return;
    }
    __try
    {
        complete = WalkAndMaybeLog(tick, dayOfYear);
    }
    __except (g_host->faultFilter("stats SERVEDFLOW registry walk", GetExceptionInformation()))
    {
        InterlockedExchange(&g_disabled, 1);
        g_host->log("stats SERVEDFLOW disabled after a fault; collector unaffected");
    }
    if (!complete) g_watchValid = false;
    StationHistorySettleFlow(complete ? 1 : 0);
}
