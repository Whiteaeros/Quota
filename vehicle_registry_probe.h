// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_VEHICLE_REGISTRY_PROBE_H
#define TESMIO_VEHICLE_REGISTRY_PROBE_H

#include <stddef.h>

struct TsmHost;

// Read-only diagnostic probe (evidence-first RE validation, NOT a shipping
// feature). It proves -- or disproves -- that the game's global vehicle master
// registry is walkable from the existing dispatcher post-hook and that vehicles
// docked at a passenger (type-1) station can be identified consist-normalized.
//
// Evidence: STATION_SERVED_ALIGHTINGS_DECISION.md (option A, RVAs 0xA317E8 /
// 0xA317F0), SERVED_ALIGHT_RE_CROSSVERIFY.md (blind cross-verify), and
// TRANSIT_NATIVE_FIELD_RECON.md sections 3.1-3.3 (the station-service predicate).
// Every value is a version-pinned static candidate for build 2026-11-24 (SHA-256 3eb4649c...) and is
// RUNTIME-UNPROVEN -- that is exactly what this probe tests. All offsets come
// from stats.ini [vehprobe] so they are version-pinned, not hardcoded. Game
// memory is read only through the host readablePtr guard inside SEH; the probe
// never writes game state and installs no new hook.
struct VehicleRegistryProbeConfig
{
    int enabled;
    unsigned char* exeBase;

    // Global std::vector<Vehicle*>. The RVA names a global VARIABLE that holds
    // the begin/end pointer (the load site is mov rax,[rip+disp]), so it is read
    // as *(Vehicle***)(exeBase + rva) -- exactly how stats.cpp reads the building
    // and descriptor vectors.
    unsigned long registryBeginRva;    // 0xA317E8 -> Vehicle** begin
    unsigned long registryEndRva;      // 0xA317F0 -> Vehicle** end
    unsigned vehicleSize;              // 0x1C30 object size (guarded read span)
    unsigned countCap;                 // bail closed if (end-begin)/8 exceeds this
    unsigned reportEveryTicks;         // throttle: walk+log once per N dispatch ticks
    unsigned detailLineCap;            // max per-docked-vehicle detail lines per report

    // Consist normalization + station-service predicate
    // (TRANSIT_NATIVE_FIELD_RECON.md sec 3.3).
    unsigned parentOffset;             // Vehicle + 0x398 (consist parent; null = root)
    unsigned stationPrimaryOffset;     // Vehicle + 0x538 (root primary station candidate)
    unsigned stationFallbackOffset;    // Vehicle + 0x528 (root fallback AND parent station)
    unsigned physicalOffset;           // Vehicle + 0x5E8 (enclosed-building/depot ONLY; NOT
                                       //   at-station -- 0x4982EF sets +0x5FD=1 while clearing
                                       //   +0x5E8=0. Kept for the comparison counters only.)
    unsigned consistChildStateOffset;  // Vehicle + 0x182C (0 -> use parent physical)
    unsigned atStationFlagOffset;      // Vehicle + 0x5FD (byte AT_STATION bool; ==1 => docked.
                                       //   GLM v3 discriminator; works for open platforms)

    // Per-vehicle sample fields.
    unsigned loadBeginOffset;          // Vehicle + 0x4A8 onboard Person* vector begin
    unsigned loadEndOffset;            // Vehicle + 0x4B0 onboard Person* vector end
    unsigned phaseOffset;              // Vehicle + 0x594 (0 unload,1 board,2 complete)
    unsigned lineOffset;               // Vehicle + 0x650 (Line*; null = not a line vehicle)

    // Station identification -- reuses the same building-polymorphism spine the
    // collector uses (Building+0x318 -> typeDesc+0x368 == 1).
    unsigned buildingTypeDescOffset;   // Building + 0x318 -> typeDesc
    unsigned typeDescTypeOffset;       // typeDesc + 0x368 == 1 (passenger station)
    unsigned typeDescNameOffset;       // typeDesc + 0x0 canonical definition name
    unsigned serializationIndexOffset; // Building + 0x0 serialization ordinal (diag id)
    unsigned stationType;              // 1 (passenger)

    // Alighting-candidate dump mode (alightCandEnabled): on every tick, track each
    // vehicle's onboard load; when it CHANGES, dump every current-stop candidate
    // pointer + its building type code so a live drop-off (dload<0) reveals WHICH
    // field points to a type-1 station during the unload window. +0x528 is
    // unreliable mid-dwell (+0x698 advances, +0x528 clears on departure); the fix
    // is disputed so we dump all candidates. +0xC80 is the SUSPECT mirror of
    // Building+0xBB0 (the DockProbe runtime dead-end) -- tested explicitly.
    int alightCandEnabled;
    unsigned destTargetOffset;         // Vehicle + 0x4F0 (active destination/target building)
    unsigned homeBaseOffset;           // Vehicle + 0x4F8 (home/base/owning building)
    unsigned stationBackptrOffset;     // Vehicle + 0xC80 (SUSPECT: mirror of Building+0xBB0)
    unsigned routeBeginOffset;         // Vehicle + 0x680 (route stop vector begin; Building*[])
    unsigned routeEndOffset;           // Vehicle + 0x688 (route stop vector end)
    unsigned routeIndexOffset;         // Vehicle + 0x698 (current route index int)

    // Labor-weight validation probe (weightProbeEnabled): confirm Person+0x70 is
    // live accumulated commute time (wait+ride, game-seconds) before building the
    // weighted collector. Reads onboard persons of buses and applies the ladder
    // in-plugin (NO game call). Docs PERSON_LABOR_WEIGHT_RE.md + _CROSSVERIFY.md.
    int weightProbeEnabled;
    unsigned personCommuteOffset;      // Person + 0x70 (float, accumulated commute time)
    unsigned personRoleFlagOffset;     // Person + 0x748 (int; !=0 => role bypasses bonus, w=1.0)

    // Calibration-verification probe (calibProbeEnabled): walk the BUILDING vector
    // (game+0x11BB8..0x11BC0) and dump, per type-1 station, the +0x70 distribution
    // of WAITING persons (wait-only vs the onboard wait+ride from weight_probe),
    // and per type-6 factory, per-worker +0x70 / +0x90 (work progress) / ladder
    // weight to sanity-check the multiplier end-to-end. Read-only, bounded.
    int calibProbeEnabled;
    unsigned buildingsBeginOffset;     // game + 0x11BB8 (Building** begin)
    unsigned buildingsEndOffset;       // game + 0x11BC0 (Building** end)
    unsigned waitingVectorOffset;      // Building + 0xBC0 (Person* vector: waiting / workers)
    unsigned personWorkProgressOffset; // Person + 0x90 (float work-progress; fill rate / weight)
    unsigned factoryType;              // 6 (factory primary type)

    // Load-factor validation probe (loadFactorProbeEnabled): per registry vehicle,
    // td = *(void**)(vehicle+0x1748); transport_type = *(int*)(td+0x8650) (==7 =>
    // passenger); seat capacity = (int)*(float*)(td+0x8654). load factor =
    // onboard / max(1,capacity). Single-RE-track offsets (VEHICLE_CAPACITY_RE.md) --
    // validated read-only before any feature is built. Read-only, bounded.
    int loadFactorProbeEnabled;
    unsigned vehTypeDescOffset;        // Vehicle + 0x1748 (-> per-vehicle type descriptor)
    unsigned transportTypeOffset;      // typeDesc + 0x8650 (int; 7 = passenger)
    unsigned capacityOffset;           // typeDesc + 0x8654 (float seat capacity)
};

// Init stores config + host; performs no game reads. Returns false on bad args.
bool VehicleRegistryProbeInit(const TsmHost* host, const VehicleRegistryProbeConfig* config);

// Sim-thread only. Call from the dispatcher post-hook AFTER the original
// dispatcher returns (same thread discipline as the building walk). `game` is the
// dispatcher subject (for the calibration probe's building-vector walk); the
// registry/alight/weight modes ignore it. Self-throttled and self-guarded by its
// own SEH: a fault permanently disables ONLY this probe, never the collector.
void VehicleRegistryProbeObserve(void* game, long long tick);

#endif
