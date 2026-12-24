// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_MINE_PROBE_H
#define TESMIO_MINE_PROBE_H

#include <stddef.h>

struct TsmHost;

// Read-only MINE diagnostic probe (evidence-first RE validation, NOT a shipping
// feature and NOT a panel hook). It validates -- or falsifies -- the offsets in
// MINE_STATS_RE.md before any mine-stats feature is written.
//
// It rides the EXISTING per-tick building-dispatcher post-hook (exe+0x1523B0) and
// walks the same global building vector the collector walks
// (game+0x11BB8..game+0x11BC0). It installs NO hook of its own and in particular
// does NOT touch the extraction-family panel builder 0x7C4190 (which is shared
// with type 0x5C water wells and is also the site the shipped `depletion` plugin
// hooks). It draws nothing and writes nothing to game memory.
//
// The load-bearing question it answers is V5: on a mine, Building+0xDDC is
// claimed to be `factor * recipeRate` (an ABSOLUTE rate), not the factory's
// 0..1 productivity factor. If the observed value never exceeds 1.0 on a running
// mine whose max rate is > 1, MINE_STATS_RE.md section 4.2 is FALSIFIED and the
// whole feature design changes. Because +0xDDC is 0 on any tick the mine did not
// produce, the probe tracks a per-mine running MAX across every tick (bounded
// table) and reports it alongside the instantaneous sample, so a throttled report
// cannot accidentally sample only idle ticks.
//
// Every value below is a version-pinned static candidate for build 2026-11-24 (SHA-256 3eb4649c...) and is
// RUNTIME-UNPROVEN -- that is exactly what this probe tests. All offsets come from
// stats.ini [mineprobe] (with the spine offsets shared with the collector) so they
// are version-pinned, not hardcoded. Game memory is read only through the host
// readablePtr guard inside SEH; a fault permanently disables ONLY this probe.
struct MineProbeConfig
{
    int enabled;

    // Global std::vector<Building*> -- game-relative, exactly as the collector
    // reads it (the dispatcher subject is the game object).
    unsigned buildingsBeginOffset;     // game + 0x11BB8 (Building** begin)
    unsigned buildingsEndOffset;       // game + 0x11BC0 (Building** end)
    unsigned countCap;                 // bail closed if (end-begin)/8 exceeds this
    unsigned reportEveryTicks;         // throttle: log once per N dispatch ticks
    unsigned detailLineCap;            // max per-mine detail lines per report

    // Building-polymorphism spine (shared with the collector).
    unsigned buildingTypeDescOffset;   // Building + 0x318 -> BuildingTypeDescriptor*
    unsigned typeDescTypeOffset;       // typeDesc + 0x368 (primary type; 7 = mine)
    unsigned typeDescNameOffset;       // typeDesc + 0x0 canonical definition name
    unsigned serializationIndexOffset; // Building + 0x0 serialization ordinal (diag id)
    unsigned mineType;                 // 7

    // Mine production fields (MINE_STATS_RE.md sec 4.1/4.3).
    unsigned rateOffset;               // Building + 0xDDC -- CLAIMED absolute rate
                                       //   (factor * maxRate), NOT a 0..1 factor
    unsigned smoothedRateOffset;       // Building + 0xDE0 -- the per-workday figure
                                       //   the vanilla panel prints
    unsigned qualityOffset;            // Building + 0xDF8 -- quality of source (0..1);
                                       //   diagnostic only, explains a low +0xDDC
    unsigned depositTypeOffset;        // typeDesc + 0x370 -- deposit TYPE enum
                                       //   (0 oil,1 iron,2 coal,3 gravel,4 wood,
                                       //   6 uranium,7 bauxite,8/9 water). NOT an amount.
    unsigned productionRecipesOffset;  // typeDesc + 0x8C8 (begin; end at +0x8).
                                       //   entry: +0x00 Resource*, +0x08 float max rate
    unsigned recipeEntrySize;          // 0x10

    // Staffing: workers, and the mine-only second axis, mechanisms.
    unsigned workersBeginOffset;       // Building + 0xBC0
    unsigned workersEndOffset;         // Building + 0xBC8
    unsigned workersNeededOffset;      // typeDesc + 0xA1C
    unsigned mechanismsBeginOffset;    // Building + 0xC70
    unsigned mechanismsEndOffset;      // Building + 0xC78
    unsigned mechanismsNeededOffset;   // typeDesc + 0xA30

    // On-site output storage -- the same record scan the factory path uses.
    unsigned storageVectorOffset;      // Building + 0x970 (begin; end +0x8, cap +0x10)
    unsigned storageRecordStride;      // 0xE0
    unsigned storageCapacityOffset;    // record + 0x8C (float capacity)
    unsigned storageEntryStride;       // 0x10 (entry: +0x00 Resource*, +0x08 float amount)
    unsigned storageRecordCap;         // bail closed above this many records

    // Unproven: the factory's power-availability probe pointer. UNKNOWN IS NOT
    // ZERO -- the probe reports what it actually reads, nothing more.
    unsigned powerPointerOffset;       // Building + 0x10E8
};

// Init stores config + host; performs no game reads. Returns false on bad args.
bool MineProbeInit(const TsmHost* host, const MineProbeConfig* config);

// Sim-thread only. Call from the dispatcher post-hook AFTER the original
// dispatcher returns (same thread discipline as the collector's building walk).
// `game` is the dispatcher subject. The lightweight tracking pass runs every tick
// (so per-mine max +0xDDC is not missed between reports); logging is throttled to
// reportEveryTicks. Self-guarded by its own SEH: a fault permanently disables ONLY
// this probe, never the collector.
void MineProbeObserve(void* game, long long tick);

#endif
