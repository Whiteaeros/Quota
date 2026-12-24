// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_STATION_SERVED_FLOW_H
#define TESMIO_STATION_SERVED_FLOW_H

#include <stddef.h>

struct TsmHost;

// The sim thread discovers passenger candidates in the 0xA317E8/0xA317F0
// registry every 32 ticks and on registry, day or context changes. It checks
// the candidates' live registry slots and polls them on EVERY tick.
// For each consist, resolve its parent's (or its own) current route stop, then
// +0x528 as a fallback. Only a type-1 passenger station qualifies. No phase
// gate: alightings happen in phases 0 and 2 as well as during loading.
// Track the onboard list across consecutive ticks, falling back to net load
// changes when individuals cannot be compared. A departure delta belongs to
// the previous stop. StationHistoryAddServedFlow owns the daily buckets.
//
// All game reads go through a range check and a local SEH guard; strictly
// read-only; every offset is version-pinned via stats.ini [servedflow].
struct StationServedFlowConfig
{
    int enabled;
    unsigned char* exeBase;
    unsigned long registryBeginRva;    // 0xA317E8 -> Vehicle** begin
    unsigned long registryEndRva;      // 0xA317F0 -> Vehicle** end
    unsigned vehicleSize;              // 0x1C30 (guarded read span)
    unsigned countCap;                 // bail closed if (end-begin)/8 exceeds this
    unsigned reportEveryTicks;         // SERVEDFLOW validation-log throttle (poll is every tick)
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
    // 0-100%, no invalid reads. Every read still uses a range check + SEH.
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
// StationHistoryEndDispatch. Midnight refreshes discovery, not the per-vehicle
// baselines: a boarding can straddle midnight. A bad game read is local; only
// an unexpected collector fault disables the lane.
void StationServedFlowObserve(long long tick, int dayOfYear = -1);

// Drop the watchlist and per-vehicle tracking table (e.g. a save/generation seam). The tick
// continuity guard already prevents cross-seam deltas, so this is belt-and-braces.
void StationServedFlowReset(void);

#endif
