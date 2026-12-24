// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_STATION_SERVED_FLOW_H
#define TESMIO_STATION_SERVED_FLOW_H

#include <stddef.h>

struct TsmHost;

// Vehicle-side SERVED / ALIGHTINGS collector. This is the real feature behind the
// dead Building+0xBB0 path: it walks the global vehicle master registry every
// tick (the validated 0xA317E8/0xA317F0 walk), reuses the probe's consist
// normalization, and computes per-station boarding/alighting deltas from the
// runtime-proven predicate:
//   docked(v): target = parent ? *(parent+0x528) : *(v+0x528); target != null;
//              *(int)(*(target+0x318)+0x368) == 1 (type-1 passenger station);
//              phase = *(int)(v+0x594) != 0 (servicing, not en route);
//              load  = (*(vnorm+0x4B0) - *(vnorm+0x4A8))/8 >= 0
//   where vnorm = parent ? parent : v (the consist-normalized vehicle for load).
// A bounded per-vehicle tracking table holds each docked consist's last-seen
// {station, load}; a per-tick load rise = SERVED (boarding), a drop = ALIGHTINGS.
// Deltas are only taken across consecutive ticks at the SAME station for the SAME
// consist (vehicle-ptr reuse / station change / gap all reset the visit). The
// per-station sums are credited into station_history's existing daily buckets via
// StationHistoryAddServedFlow -- this module owns no rollover of its own.
//
// All game reads go through the host readablePtr guard inside SEH; strictly
// read-only; every offset is version-pinned via stats.ini [servedflow].
struct StationServedFlowConfig
{
    int enabled;
    unsigned char* exeBase;
    unsigned long registryBeginRva;    // 0xA317E8 -> Vehicle** begin
    unsigned long registryEndRva;      // 0xA317F0 -> Vehicle** end
    unsigned vehicleSize;              // 0x1C30 (guarded read span)
    unsigned countCap;                 // bail closed if (end-begin)/8 exceeds this
    unsigned reportEveryTicks;         // SERVEDFLOW validation-log throttle (walk is every tick)
    unsigned parentOffset;             // Vehicle + 0x398 (consist parent; null = root)
    unsigned stationOffset;            // Vehicle + 0x528 (fallback current-stop station)
    unsigned buildingTypeDescOffset;   // Building + 0x318 -> typeDesc
    unsigned typeDescTypeOffset;       // typeDesc + 0x368 == 1 (passenger station)
    unsigned phaseOffset;              // Vehicle + 0x594 (kept for config compat; NOT gated on --
                                       //   alightings occur at phase 0 and 2, so a phase!=0 gate
                                       //   wrongly discarded them. The load DELTA is the signal.)
    unsigned loadBeginOffset;          // Vehicle + 0x4A8 onboard Person* vector begin
    unsigned loadEndOffset;            // Vehicle + 0x4B0 onboard Person* vector end
    unsigned stationType;              // 1 (passenger)
    // Primary current-stop attribution (runtime winner: rv_at type-1 in 205/230).
    // +0x528 is only 150/230 (advances away at drop-offs); +0x538/+0xC80 always
    // null. Resolve = route_vec[ridx] if type-1, else +0x528 if type-1, else skip.
    unsigned routeBeginOffset;         // Vehicle + 0x680 (route stop vector begin; Building*[])
    unsigned routeEndOffset;           // Vehicle + 0x688 (route stop vector end)
    unsigned routeIndexOffset;         // Vehicle + 0x698 (current route index int)

    // Adjusted-workers/day: commute-weighted alightings. Per bus each tick, the
    // avg onboard commute weight is computed from Person+0x70 (ladder) with the
    // Person+0x748 role override (weight 1.0). Alightings are credited with the
    // PREVIOUS tick's avg (the alighters were still onboard then).
    int adjustedWorkersEnabled;
    unsigned personCommuteOffset;      // Person + 0x70 (float, accumulated commute time)
    unsigned personRoleFlagOffset;     // Person + 0x748 (int; !=0 => role, weight 1.0)
    float ladderThreshold[8];          // ascending game-seconds thresholds (retunable)
    float ladderWeight[8];             // weights for each band (retunable)

    // Bus fill (load factor): onboard / seat capacity, ONE sample per docked tick
    // per bus (so the daily mean is time-weighted over the ticks buses were here).
    //   td       = *(void**)(vehicle +0x1748)
    //   ttype    = *(int*)(td + 0x8650)      -- 7 = passenger vehicle
    //   capacity = (int)*(float*)(td + 0x8654)
    // RUNTIME-VALIDATED by the VEHPROBE loadfactor probe (VEHICLE_CAPACITY_RE.md /
    // VEHPROBE_RUNTIME_FINDINGS.md): capacities read 7/45/85 seats, load factors
    // 0-100%, no invalid reads. Every read still goes through readablePtr + SEH.
    // CONSISTS ARE SKIPPED (fail closed): a consist's correct capacity is the SUM
    // across members, so crediting the consist's onboard against a single car's
    // seats would over-report. Buses (single vehicles) are the target.
    int busFillEnabled;
    unsigned vehTypeDescOffset;        // Vehicle +0x1748 (-> per-vehicle type descriptor)
    unsigned transportTypeOffset;      // typeDesc + 0x8650 (int; 7 = passenger)
    unsigned capacityOffset;           // typeDesc + 0x8654 (float seat capacity)
    unsigned passengerTransportType;   // 7

    // Carried past: per VISIT of a consist to a station,
    //   carriedThrough = max(0, onboardAtArrival - alightedThisVisit)
    // credited ONCE when the visit closes. onboardAtArrival is the onboard count on
    // the FIRST tick the consist is seen servicing that station; alightedThisVisit
    // is the sum of the load DECREASES credited to that station during the visit.
    // Deliberately NOT the departing load: a bus that drops 14 and boards 10 leaves
    // with 40 but only carried 30 through, so boarding must not inflate it.
    // The visit uses the SAME keying/continuity discipline as the delta engine (per
    // vnorm; a resolved-station change or a tick-continuity break closes the visit
    // and opens a new one), so a visit can never span two stations or a seam.
    // NO new game reads: it is derived entirely from values the walk already reads.
    int carriedThroughEnabled;

    // Emit the PER-STATION validation lines (one per tracked station per report).
    // OFF by default: 19,476 lines / 5.1 MB of a real 6-hour session. The
    // aggregate "SERVEDFLOW tick=" rollup is NOT gated - it carries every
    // overflow/unmatched/anomaly counter this collector has, which is what makes
    // a session diagnosable, at one line per report instead of one per station.
    int discoveryLogging;
};

// Init stores config + host; performs no game reads. Returns false on bad args.
bool StationServedFlowInit(const TsmHost* host, const StationServedFlowConfig* config);

// Sim-thread only. Call EVERY tick from the dispatcher post-hook AFTER
// StationHistoryEndDispatch. Not throttled (deltas need per-tick sampling); only
// the SERVEDFLOW validation log is throttled. Self-guarded by its own SEH: a
// fault permanently disables ONLY this collector.
void StationServedFlowObserve(long long tick);

// Drop the per-vehicle tracking table (e.g. a save/generation seam). The tick
// continuity guard already prevents cross-seam deltas, so this is belt-and-braces.
void StationServedFlowReset(void);

#endif
