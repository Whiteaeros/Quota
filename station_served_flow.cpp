// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Vehicle-side SERVED / ALIGHTINGS collector. See station_served_flow.h for the
// predicate and design. Walks the validated vehicle registry every tick, keeps a
// bounded per-consist tracking table, and credits per-station boarding/alighting
// deltas into station_history's existing daily buckets. Read-only; all game reads
// go through readablePtr inside the collector's own SEH.
#include "station_served_flow.h"
#include "station_history.h"
#include "tsm_abi.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

namespace
{
// Bounded, sim-thread-local state (no locks: single sim thread, same discipline
// as the building dispatcher observation).
#define SERVEDFLOW_TRACK_CAP 256   // concurrent docked consists tracked for deltas
#define SERVEDFLOW_TALLY_CAP 128   // distinct stations logged per report interval

#define SERVEDFLOW_ONBOARD_CAP 256 // passengers told apart per consist; past it, counted net
#define SERVEDFLOW_WEIGHT_SAMPLE_CAP 64  // onboard persons sampled per bus for the avg weight

struct TrackEntry
{
    void* vehicle;      // consist-normalized vnorm pointer (the key)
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
    void* onboard[SERVEDFLOW_ONBOARD_CAP];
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
    int used;
};

static const TsmHost* g_host = NULL;
static StationServedFlowConfig g_config = {};
static volatile long g_disabled = 0;       // first fault permanently disables the lane
static long long g_lastReportTick = -1;    // SERVEDFLOW log throttle bookkeeping

static TrackEntry g_track[SERVEDFLOW_TRACK_CAP];
static StationTally g_tally[SERVEDFLOW_TALLY_CAP];
static long long g_tableOverflow = 0;      // tracking table full (cumulative)
static long long g_tallyOverflow = 0;      // station tally full (cumulative)
static long long g_unmatchedPushes = 0;    // AddServedFlow returned 0 (station not settled)
static long long g_adjUnmatched = 0;       // AddAdjustedWorkers returned 0 (station not settled)
static volatile long g_consistLogged = 0;  // one-time CONSIST_OBSERVED diagnostic latch
static long long g_fillCredited = 0;       // bus-fill samples accepted by station_history
static long long g_fillUnmatched = 0;      // AddBusFill returned 0 (station not settled)
static long long g_fillNoCapacity = 0;     // not a passenger vehicle / capacity unreadable
static long long g_fillConsistSkipped = 0; // consist member: capacity would need summing
static long long g_carriedVisits = 0;      // visits closed and credited (cumulative)
static long long g_carriedUnmatched = 0;   // AddCarriedThrough returned 0 (station not settled)
static long long g_carriedAnomalies = 0;   // alighted > onboard-at-arrival (clamped to 0)

static bool Readable(const void* pointer, size_t size)
{
    return pointer && g_host && g_host->readablePtr && g_host->readablePtr(pointer, size) != 0;
}

// Onboard passenger count = (vnorm+0x4B0 - vnorm+0x4A8)/8. Caller has validated
// Readable(vnorm, span) covering both fields. -1 if the vector is malformed.
static int ReadLoad(unsigned char* vnorm)
{
    unsigned char* b = *(unsigned char**)(vnorm + g_config.loadBeginOffset);
    unsigned char* e = *(unsigned char**)(vnorm + g_config.loadEndOffset);
    ULONG_PTR lb = (ULONG_PTR)b, le = (ULONG_PTR)e;
    if (b && e && le >= lb && ((le - lb) % sizeof(void*)) == 0)
    {
        ULONG_PTR l = (le - lb) / sizeof(void*);
        if (l <= 0x10000) return (int)l;
    }
    return -1;
}

// Primary type of a candidate station (target+0x318 -> typeDesc+0x368). -1 if any
// deref is null/unreadable.
static int TypeCodeOf(unsigned char* building)
{
    if (!building || !Readable(building + g_config.buildingTypeDescOffset, sizeof(void*)))
        return -1;
    unsigned char* typeDesc = *(unsigned char**)(building + g_config.buildingTypeDescOffset);
    if (!typeDesc || !Readable(typeDesc + g_config.typeDescTypeOffset, sizeof(int)))
        return -1;
    return *(int*)(typeDesc + g_config.typeDescTypeOffset);
}

// Copies the onboard list, or returns -1 if it is too long or cannot be read.
static int ReadOnboard(unsigned char* vnorm, int load, void** out)
{
    unsigned char* begin = *(unsigned char**)(vnorm + g_config.loadBeginOffset);
    if (load < 0 || load > SERVEDFLOW_ONBOARD_CAP ||
        (load && !Readable(begin, (size_t)load * sizeof(void*)))) return -1;
    if (load) memcpy(out, begin, (size_t)load * sizeof(void*));
    return load;
}

// Finite check without <float.h>: NaN fails x==x; +/-inf fail the magnitude bound.
static bool IsFiniteF(float x) { return x == x && x <= 3.4e38f && x >= -3.4e38f; }

// Seat capacity of a SINGLE passenger vehicle (VEHICLE_CAPACITY_RE.md, confirmed
// live by the VEHPROBE loadfactor probe): td = *(void**)(v+0x1748); the vehicle is
// a passenger vehicle iff *(int*)(td+0x8650) == 7; seats = (int)*(float*)(td+0x8654).
// Returns -1 (fail closed -> no fill credited) on any unreadable deref, a
// non-passenger transport type, or a non-finite / out-of-range seat count. The
// caller has already validated Readable(v, span) with span >= vehTypeDesc+8.
static int ReadSeatCapacity(unsigned char* v)
{
    if (!Readable(v + g_config.vehTypeDescOffset, sizeof(void*))) return -1;
    unsigned char* td = *(unsigned char**)(v + g_config.vehTypeDescOffset);
    if (!td || !Readable(td + g_config.transportTypeOffset, sizeof(int))) return -1;
    if (*(int*)(td + g_config.transportTypeOffset) != (int)g_config.passengerTransportType)
        return -1;                                  // not a passenger vehicle
    if (!Readable(td + g_config.capacityOffset, sizeof(float))) return -1;
    float capacity = *(float*)(td + g_config.capacityOffset);
    if (!IsFiniteF(capacity) || capacity < 1.0f || capacity > 100000.0f) return -1;
    return (int)capacity;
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
static float ComputeAvgWeight(unsigned char* vnorm, int* samplesOut, float* avgP70Out)
{
    *samplesOut = 0;
    if (avgP70Out) *avgP70Out = 0.0f;
    unsigned char* begin = *(unsigned char**)(vnorm + g_config.loadBeginOffset);
    unsigned char* end   = *(unsigned char**)(vnorm + g_config.loadEndOffset);
    ULONG_PTR lb = (ULONG_PTR)begin, le = (ULONG_PTR)end;
    if (!begin || !end || le < lb || ((le - lb) % sizeof(void*)) != 0) return 0.0f;
    unsigned long long onboard = (le - lb) / sizeof(void*);
    if (onboard == 0 || onboard > 0x10000) return 0.0f;
    if (!Readable(begin, (size_t)(le - lb))) return 0.0f;
    unsigned long long sampleN = onboard < SERVEDFLOW_WEIGHT_SAMPLE_CAP
        ? onboard : SERVEDFLOW_WEIGHT_SAMPLE_CAP;
    double wSum = 0.0, p70Sum = 0.0;
    int n = 0;
    for (unsigned long long j = 0; j < sampleN; ++j)
    {
        unsigned char* person = *(unsigned char**)(begin + j * sizeof(void*));
        if (!person || !Readable(person + g_config.personCommuteOffset, sizeof(float)) ||
            !Readable(person + g_config.personRoleFlagOffset, sizeof(int)))
            continue;
        float p70 = *(float*)(person + g_config.personCommuteOffset);
        if (!IsFiniteF(p70)) continue; // skip non-finite from both averages
        int role = *(int*)(person + g_config.personRoleFlagOffset);
        wSum += (double)(role != 0 ? g_config.ladderWeight[0] : LadderWeight(p70));
        p70Sum += (double)p70;
        ++n;
    }
    *samplesOut = n;
    if (avgP70Out) *avgP70Out = n > 0 ? (float)(p70Sum / (double)n) : 0.0f;
    return n > 0 ? (float)(wSum / (double)n) : 0.0f;
}

// Resolve the consist's CURRENT servicing station (the runtime-validated fix).
// Primary: route_vec[ridx] -- the current stop -- which the candidate dump found
// is a type-1 station in 205/230 alighting events; +0x528 advances away at
// drop-offs (only 150/230). Fallback: consist-normalized +0x528 when it is
// type-1. Returns NULL if neither resolves to a type-1 passenger station.
// vnorm has already been validated Readable for the full span, so the direct
// field reads are safe; the route element deref is bounds-guarded + Readable.
static unsigned char* ResolveStation(unsigned char* vnorm)
{
    unsigned char* rvbeg = *(unsigned char**)(vnorm + g_config.routeBeginOffset); // +0x680
    unsigned char* rvend = *(unsigned char**)(vnorm + g_config.routeEndOffset);   // +0x688
    int ridx = *(int*)(vnorm + g_config.routeIndexOffset);                        // +0x698
    ULONG_PTR rb = (ULONG_PTR)rvbeg, re = (ULONG_PTR)rvend;
    if (rvbeg && rvend && re >= rb && ((re - rb) % sizeof(void*)) == 0)
    {
        unsigned long long count = (re - rb) / sizeof(void*);
        if (count <= 1024 && ridx >= 0 && (unsigned long long)ridx < count &&
            Readable(rvbeg + (size_t)ridx * sizeof(void*), sizeof(void*)))
        {
            unsigned char* rvAt = *(unsigned char**)(rvbeg + (size_t)ridx * sizeof(void*));
            if (rvAt && TypeCodeOf(rvAt) == (int)g_config.stationType) return rvAt;
        }
    }
    unsigned char* s528 = *(unsigned char**)(vnorm + g_config.stationOffset);     // +0x528
    if (s528 && TypeCodeOf(s528) == (int)g_config.stationType) return s528;
    return NULL;
}

static int TrackFind(void* vnorm)
{
    for (int i = 0; i < SERVEDFLOW_TRACK_CAP; ++i)
        if (g_track[i].used && g_track[i].vehicle == vnorm) return i;
    return -1;
}

// A free slot, or (failing that) a stale one whose consist was not seen last tick.
static int TrackClaim(long long tick)
{
    int stale = -1;
    for (int i = 0; i < SERVEDFLOW_TRACK_CAP; ++i)
    {
        if (!g_track[i].used) return i;
        if (stale < 0 && g_track[i].lastTick < tick - 1) stale = i;
    }
    return stale;
}

static void TallyBeginTick(void)
{
    for (int i = 0; i < SERVEDFLOW_TALLY_CAP; ++i)
        if (g_tally[i].used) { g_tally[i].dockedNow = 0; g_tally[i].avgwSum = 0.0; g_tally[i].avgwN = 0; }
}

// Bump the station's current-tick docked count and (when the bus has onboard
// passengers, samples>0) fold its avg onboard weight into avgw_now.
static void TallyBump(void* station, float avgWeight, int weightSamples)
{
    int slot = -1;
    for (int i = 0; i < SERVEDFLOW_TALLY_CAP; ++i)
        if (g_tally[i].used && g_tally[i].station == station) { slot = i; break; }
    if (slot < 0)
        for (int i = 0; i < SERVEDFLOW_TALLY_CAP; ++i)
            if (!g_tally[i].used) { g_tally[i].used = 1; g_tally[i].station = station; slot = i; break; }
    if (slot < 0) { g_tallyOverflow++; return; }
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
        e->onboardSteady = 1;
    else if (e->onboardSteady && onboardCount >= 0 && e->onboardCount >= 0)
    {
        // Compare the people. Trusted only once this vehicle has been seen to carry the
        // same list from one tick to the next, or a list the game rebuilds every tick
        // would read as everybody getting off and on.
        static bool matched[SERVEDFLOW_ONBOARD_CAP];
        memset(matched, 0, sizeof(matched));
        kept = 0;
        for (int i = 0; i < e->onboardCount; ++i)
            for (int j = 0; j < onboardCount; ++j)
                if (!matched[j] && onboard[j] == e->onboard[i])
                { matched[j] = true; ++kept; break; }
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

// End-of-tick sweep: any consist with an open visit that was NOT updated on this
// tick has left the stop (it stopped resolving to a type-1 station, left the
// registry, or the walk lost sight of it), so its visit ends here. This is the
// departure edge the main loop cannot see - the loop `continue`s on such vehicles.
static void CloseDepartedVisits(long long tick)
{
    for (int i = 0; i < SERVEDFLOW_TRACK_CAP; ++i)
        if (g_track[i].used && g_track[i].visitOpen && g_track[i].lastTick < tick)
            CloseVisit(&g_track[i]);
}

// A vehicle that was at a station last tick and is no longer in the registry took
// whatever it did in between with it.
static void ReportVanishedVehicles(long long tick)
{
    for (int i = 0; i < SERVEDFLOW_TRACK_CAP; ++i)
        if (g_track[i].used && g_track[i].lastTick == tick - 1 && g_track[i].seenTick != tick)
            StationHistoryBoardingsUnknown(g_track[i].station, INT_MAX);
}

// Walk the registry (every tick) and, on a throttle boundary, emit SERVEDFLOW.
// Returns whether every vehicle in the registry could be looked at. No C++ object unwinding here so
// the enclosing __except in Observe is legal.
static bool WalkAndMaybeLog(long long tick)
{
    unsigned char* base = g_config.exeBase;
    const void* beginSlot = base + g_config.registryBeginRva;
    const void* endSlot   = base + g_config.registryEndRva;
    if (!Readable(beginSlot, sizeof(void*)) || !Readable(endSlot, sizeof(void*))) return false;
    unsigned char** begin = *(unsigned char***)beginSlot;
    unsigned char** end   = *(unsigned char***)endSlot;
    if (!begin && !end) return true; // no vehicles, so nobody boarded one
    if (!begin || !end) return false;
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
    if (b < a || ((b - a) % sizeof(void*)) != 0) return false;
    unsigned long long count = (unsigned long long)((b - a) / sizeof(void*));
    if (count > g_config.countCap) return false;
    if (count && !Readable(begin, (size_t)(b - a))) return false;

    size_t span = (size_t)g_config.vehicleSize;
    if (span < (size_t)g_config.loadEndOffset + sizeof(void*))
        span = (size_t)g_config.loadEndOffset + sizeof(void*);
    // Bus fill reads the per-vehicle type-descriptor pointer at +0x1748; make sure
    // the single Readable(v, span) gate up front actually covers it.
    if (g_config.busFillEnabled &&
        span < (size_t)g_config.vehTypeDescOffset + sizeof(void*))
        span = (size_t)g_config.vehTypeDescOffset + sizeof(void*);

    TallyBeginTick();
    int dockedThisTick = 0;
    bool everyVehicleRead = true;
    static void* onboard[SERVEDFLOW_ONBOARD_CAP];

    for (unsigned long long i = 0; i < count; ++i)
    {
        unsigned char* v = begin[i];
        if (!v) continue;
        if (!Readable(v, span)) { everyVehicleRead = false; continue; }

        unsigned char* parent = *(unsigned char**)(v + g_config.parentOffset);
        unsigned char* vnorm = parent ? parent : v;
        if (parent && !Readable(parent, span)) { everyVehicleRead = false; continue; }

        // One-time diagnostic: flag the untested train/consist path. On the test
        // map nparent=0 so this should never fire; if it does, load may be per-car
        // (read from vnorm=parent here) and could need summation across cars.
        if (parent && InterlockedCompareExchange(&g_consistLogged, 1, 0) == 0)
            g_host->log("stats SERVEDFLOW CONSIST_OBSERVED vnorm=%p child=%p load=%d",
                        (void*)vnorm, (void*)v, ReadLoad(vnorm));

        // Runtime-validated attribution: the CURRENT servicing station is
        // route_vec[ridx] (fallback +0x528), gated to type-1. NO phase gate --
        // alightings occur at phase 0 and 2, so requiring phase!=0 discarded them;
        // the load DELTA is the event signal (load holds steady between stops).
        int load = ReadLoad(vnorm);
        int onboardCount = ReadOnboard(vnorm, load, onboard);
        int idx = TrackFind(vnorm);
        if (idx >= 0) g_track[idx].seenTick = tick;
        unsigned char* target = load < 0 ? NULL : ResolveStation(vnorm);
        if (!target) // malformed passenger vector, or no type-1 station -> no attribution
        {
            if (idx >= 0) CreditDeparture(&g_track[idx], load, onboard, onboardCount, tick);
            continue;
        }

        // This tick's avg onboard commute weight AND avg raw +0x70 (for adjusted-
        // workers and avg-travel). Computed once per consist; used to update the
        // baseline AFTER crediting.
        int curSamples = 0;
        float curAvgWeight = 0.0f, curAvgP70 = 0.0f;
        if (g_config.adjustedWorkersEnabled)
            curAvgWeight = ComputeAvgWeight(vnorm, &curSamples, &curAvgP70);

        // Delta engine, keyed by consist (vnorm) with per-tick dedup. Baseline
        // resets when the RESOLVED station changes (new visit) or tick-continuity
        // breaks, so no delta ever spans a visit or a station change.
        if (idx >= 0 && g_track[idx].lastTick == tick) continue; // same consist already done this tick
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
            int slot = TrackClaim(tick);
            if (slot < 0) { g_tableOverflow++; continue; } // table full of live visits
            TrackEntry* e = &g_track[slot];
            // A recycled STALE slot may still hold the previous consist's open
            // visit; close it (crediting its own station) before the slot changes
            // owner, so a visit is never silently dropped or mis-attributed.
            if (e->used) CloseVisit(e);
            e->vehicle = vnorm;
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
                int capacity = ReadSeatCapacity(v);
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

    // Departure edge: every consist that had an open visit but was not seen
    // servicing a station on THIS tick has left; close and credit those visits now.
    // Runs after the walk so entries touched this tick (lastTick == tick) are kept.
    if (g_config.carriedThroughEnabled) CloseDepartedVisits(tick);
    ReportVanishedVehicles(tick);

    // Throttled SERVEDFLOW validation log: one line per station visited this
    // interval (served/alight-today read back from station_history's day bucket),
    // plus a summary. Reading back keeps station_history the single source of truth.
    if (g_lastReportTick < 0 || (tick - g_lastReportTick) >= (long long)g_config.reportEveryTicks)
    {
        int trackedInUse = 0;
        for (int i = 0; i < SERVEDFLOW_TRACK_CAP; ++i) if (g_track[i].used) ++trackedInUse;

        int stations = 0;
        double totServed = 0.0, totAlight = 0.0;
        for (int i = 0; i < SERVEDFLOW_TALLY_CAP; ++i)
        {
            if (!g_tally[i].used) continue;
            char name[STORAGE_DEFINITION_CAPACITY];
            name[0] = 0;
            int serial = -1;
            double served = 0.0, alight = 0.0;
            double adjusted = 0.0, adjSamples = 0.0, avgP70 = 0.0;
            StationHistoryQueryAdjusted(g_tally[i].station, &adjusted, &adjSamples, &avgP70);
            // Today's avg bus fill (0..1 fraction) + the docked-tick sample count.
            double avgFill = 0.0, fillSamples = 0.0;
            StationHistoryQueryBusFill(g_tally[i].station, &avgFill, &fillSamples);
            // Today's carried-past total + the number of CLOSED visits behind it.
            double carried = 0.0, carriedVisits = 0.0;
            StationHistoryQueryCarried(g_tally[i].station, &carried, &carriedVisits);
            double avgwNow = g_tally[i].avgwN > 0 ? g_tally[i].avgwSum / (double)g_tally[i].avgwN : 0.0;
            if (StationHistoryQueryServedFlow(g_tally[i].station, name, sizeof(name),
                                              &serial, &served, &alight))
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
                    tick, stations, totServed, totAlight, trackedInUse, dockedThisTick,
                    g_tableOverflow, g_tallyOverflow, g_unmatchedPushes, g_adjUnmatched,
                    g_fillCredited, g_fillUnmatched, g_fillNoCapacity, g_fillConsistSkipped,
                    g_carriedVisits, g_carriedUnmatched, g_carriedAnomalies,
                    StationHistoryUnexplainedLosses());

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
    g_lastReportTick = -1;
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
    memset(g_track, 0, sizeof(g_track));
    memset(g_tally, 0, sizeof(g_tally));
}

void StationServedFlowObserve(long long tick)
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
        complete = WalkAndMaybeLog(tick);
    }
    __except (g_host->faultFilter("stats SERVEDFLOW registry walk", GetExceptionInformation()))
    {
        InterlockedExchange(&g_disabled, 1);
        g_host->log("stats SERVEDFLOW disabled after a fault; collector unaffected");
    }
    StationHistorySettleFlow(complete ? 1 : 0);
}
