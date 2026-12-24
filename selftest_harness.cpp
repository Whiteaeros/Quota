// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// selftest_harness.cpp - runs EVERY compiled self-test that gates plugin
// activation, outside the game.
//
// WHY THIS EXISTS
// ---------------
// TsmPluginStart runs a chain of compiled self-tests and treats any false
// return as fatal, standing the whole plugin down:
//
//     stats M3 FAILED factory history parser/binning self-test
//     plugin   stats started with 1 - inactive
//
// That is fail-closed by design and it is correct - but it means a bug in a
// self-test is a TOTAL BLACKOUT bug, not a degraded-feature bug. On 2026-07-31
// the owner launched into exactly that: no panels at all, and time lost
// suspecting freshly-installed Workshop mods.
//
// The reason it reached them is that the Python suite never touched these
// functions. `python -m unittest discover` reported "73 tests pass" for a
// commit whose only new code was a compiled self-test block that had never
// executed anywhere. Both the deploying agent and its author asserted on a
// PROXY rather than on the object under test.
//
// The factory lane was instrumented first, and the M1 bisect it produced
// (b4d2d78 good / bbb6301 first bad) is what found the real culprit two
// commits behind the one that got blamed. This file now covers the remaining
// five lanes, which are gated identically and could take the whole plugin down
// the same way with no warning outside the game.
//
// WHAT IT COVERS - and how that differs from in-game
// --------------------------------------------------
// In TsmPluginStart every lane except the factory is behind BOTH a
// compile-time flag and a runtime feature flag:
//
//     if (g_statsRuntimeFeatures.storageHistory && !StorageHistorySelfTest())
//
// so a lane switched off in stats.ini never runs its self-test in-game. This
// harness deliberately calls them UNCONDITIONALLY, guarded only by the
// compile-time flags. That is stronger, not weaker: a lane the owner enables
// later must not be carrying a self-test that has never executed. The runtime
// flag decides whether a lane RUNS, never whether its self-test would pass.
//
// HOW IT REACHES THE FUNCTIONS
// ----------------------------
// The five lane self-tests are ordinary exported functions declared in their
// headers, so they are called directly.
//
// The factory lane is not: m1_collector.h is not a standalone header (it is
// included by stats.cpp at a point where ~190 lines of that file's macros and
// structs are already in scope) and every function in it is `static`.
// Re-declaring that preamble here would create a second, drifting copy of
// production's compile environment - precisely the kind of proxy this file
// exists to abolish. So it includes the REAL stats.cpp, the same way
// save_switch_seam_harness.cpp includes the real stats_render.cpp to reach
// that file's static readers.
//
// WHY THE LANES MUST BE INITIALISED FIRST
// ---------------------------------------
// The factory self-tests are pure. The five lane self-tests are NOT, and this
// cost real time to discover, so it is written down here:
//
//   * storage, station and heat build a HistoryPersistenceLane whose baseDir
//     comes from the lane's cached `g_host`. HistoryPersistenceFormatSchema1Row
//     starts with ValidLane(), which requires baseDir - so with no host the
//     schema-1 round-trip at the end of those self-tests returns false.
//   * mine's ReadInlineName calls Readable(), i.e. host->readablePtr.
//
// In-game TsmPluginInit runs long before TsmPluginStart, so the host is always
// cached by the time the self-tests execute. A harness that skips Init sees
// four lanes fail and looks like it found four blackout bugs. It has not: it
// has mis-built the fixture. (Ask how that was ruled out here - by diffing the
// lane sources against the last build whose log shows those same self-tests
// passing, and finding them byte-identical.)
//
// Init needs are small and are checked at the top of each *HistoryInit: a host
// with readablePtr + baseDir, plus one or two non-zero config fields. No
// building fixtures are needed, because no self-test observes a building. That
// is why this file does not carry the large game-object fixtures that
// save_switch_seam_harness.cpp and heat_history_cold_start_harness.cpp need.
//
// HONEST COVERAGE LIMITS - read these before trusting this file
// -------------------------------------------------------------
//  * This proves the self-tests PASS. It does not prove they assert the right
//    thing. The 2026-07-31 blackout WAS a self-test asserting the wrong thing;
//    a harness like this can only catch that once the assertion goes false.
//  * It does not exercise plugin init proper, hook installation, IAT
//    resolution, or anything else in TsmPluginStart after the self-test chain.
//    A build green here can still fail to activate for those reasons.
//  * It calls the lane self-tests unconditionally, so it says nothing about
//    whether the runtime feature flags route to them correctly in-game.
//  * host->readablePtr is the permissive fixture stub (pointer && size), the
//    same convention the other two harnesses use. Mine's ReadInlineName is
//    therefore exercised on its accept path only; guard-failure paths are NOT
//    covered here.
//  * The lane configs below are the MINIMUM each Init accepts, not the game's
//    real offsets. Nothing downstream of a self-test reads them, but that is a
//    property of today's self-tests, not a guarantee - if a lane self-test
//    grows a dependency on a real offset it must get a real fixture, not a
//    bigger stub.

#include "stats.cpp" // deliberate: reach m1_collector.h's static self-tests

#include "history_persistence.h"
#include "history_binning.h"
#if STATS_FEAT_STORAGE_HISTORY
#include "storage_history.h"
#endif
#if STATS_FEAT_STATION_HISTORY
#include "station_history.h"
#endif
#if STATS_FEAT_WATER
#include "water_history.h"
#endif
#if STATS_FEAT_MINE_HISTORY
#include "mine_history.h"
#endif
#if STATS_FEAT_HEAT_HISTORY
#include "heat_history.h"
#endif

#include <stdio.h>

namespace
{

int g_selfTestFailures;

// One line per self-test, so a failure NAMES the guilty one instead of making
// the next person bisect the chain by hand the way this incident had to be.
void Report(const char* name, bool passed)
{
    printf("SELFTEST %s=%d\n", name, passed ? 1 : 0);
    if (!passed) ++g_selfTestFailures;
}

// --- host stub ----------------------------------------------------------------
// Same permissive convention as heat_history_cold_start_harness.cpp and
// save_switch_seam_harness.cpp. No self-test logs, opens a file, or reads a
// game pointer, so only readablePtr and baseDir are ever consulted.

int ReadablePointer(const void* pointer, size_t size)
{
    return pointer && size ? 1 : 0;
}

void LogLine(const char*, ...) {}

long FaultFilter(const char*, void*) { return EXCEPTION_EXECUTE_HANDLER; }

TsmHost g_hostStorage;
unsigned char g_fakeExeImage[0x1000];

const TsmHost* MakeHost(const char* baseDirectory)
{
    memset(&g_hostStorage, 0, sizeof(g_hostStorage));
    g_hostStorage.apiVersion = TSM_API_VERSION;
    g_hostStorage.structSize = sizeof(g_hostStorage);
    g_hostStorage.exeBase = g_fakeExeImage;
    g_hostStorage.exeSize = sizeof(g_fakeExeImage);
    g_hostStorage.baseDir = baseDirectory;
    g_hostStorage.log = LogLine;
    g_hostStorage.readablePtr = ReadablePointer;
    g_hostStorage.faultFilter = FaultFilter;
    return &g_hostStorage;
}

// An Init failure is a broken FIXTURE, not a failing self-test, so it is
// reported and exited differently - conflating the two is how a harness starts
// reporting bugs that are its own.
bool InitialiseLanes(const TsmHost* host)
{
    bool ok = true;
#if STATS_FEAT_STORAGE_HISTORY
    {
        StorageHistoryConfig config = {};
        config.enabled = 1;
        config.resourceStride = 0x340; // non-zero is all StorageHistoryInit requires
        if (!StorageHistoryInit(host, &config))
        { printf("FIXTURE storage_init=0\n"); ok = false; }
    }
#endif
#if STATS_FEAT_STATION_HISTORY
    {
        StationHistoryConfig config = {};
        config.enabled = 1;
        config.waitingVectorOffset = 0xBC0;
        if (!StationHistoryInit(host, &config))
        { printf("FIXTURE station_init=0\n"); ok = false; }
    }
#endif
#if STATS_FEAT_WATER
    {
        WaterHistoryConfig config = {};
        config.enabled = 1;
        config.recipeEntrySize = 16; // non-zero is all WaterHistoryInit requires of these
        config.processingRateOffset = WATER_PROCESSING_RATE_OFFSET;
        config.demolishedOffset = WATER_DEMOLISHED_OFFSET;
        if (!WaterHistoryInit(host, &config))
        { printf("FIXTURE water_init=0\n"); ok = false; }
    }
#endif
#if STATS_FEAT_MINE_HISTORY
    {
        MineHistoryConfig config = {};
        config.enabled = 1;
        if (!MineHistoryInit(host, &config))
        { printf("FIXTURE mine_init=0\n"); ok = false; }
    }
#endif
#if STATS_FEAT_HEAT_HISTORY
    {
        HeatHistoryConfig config = {};
        config.enabled = 1;
        config.recipeEntrySize = 0x10;
        config.recipeCountCap = HEAT_HISTORY_RESOURCE_CAP;
        config.heatGJDisplayFactor = 0.02;
        if (!HeatHistoryInit(host, &config))
        { printf("FIXTURE heat_init=0\n"); ok = false; }
    }
#endif
    return ok;
}

// One output bin with a mix, not one full resource. The fixture has no
// inputs, so no connection records are needed beside its local store.
static bool FactoryWasteSamples()
{
    BYTE building[0x988] = {}, store[0xE0] = {};
    *(BYTE**)(building + 0x970) = store;
    *(BYTE**)(building + 0x978) = *(BYTE**)(building + 0x980) = store + sizeof(store);
    struct Entry { BYTE* resource; float amount, unused; };
    Entry entries[] = { { building, 3.0f, 0.0f }, { building + 1, 6.995f, 0.0f } };
    *(Entry**)store = entries;
    *(Entry**)(store + 8) = *(Entry**)(store + 16) = entries + 2;
    *(float*)(store + 0x8C) = 10.0f;
    *(int*)(store + 0x90) = 17;
    FactorySample sample;
    auto read = [&]() {
        sample = {};
        sample.building = building;
        sample.buildingType = FACTORY_TYPE;
        sample.logicalId = sample.productionCount = sample.recipesValid = 1;
        sample.factor = 0.19f;
        ReadRecipeStocks(&sample);
        return sample.wasteFull;
    };
    H = &g_hostStorage;
    g_m1ActiveLoadState = 1;
    bool ok = read();
    M1Accumulate(&sample, 1.0);
    entries[1].amount = 6.98f;
    ok = !read() && ok;
    M1Accumulate(&sample, 1.0);
    g_m1ActiveLoadState = 0;
    StatsRenderFactoryRef factory;
    StatsRenderDailyFrame day;
    M1BuildFrame(&g_m1Buckets[0], 1, "coal", factory, day);
    g_m1Buckets[0] = {};
    if (!ok || day.wasteFullPercent != 50.0f ||
        StatsFactoryDayLimit(&factory, &day, NULL) != FACTORY_LIMIT_WASTE_FULL) return false;
    entries[1].amount = 7.0f;
    store[0x84] = 1;
    if (read()) return false;
    store[0x84] = 0;
    *(int*)(store + 0x88) = 6;
    if (read()) return false;
    *(int*)(store + 0x88) = 0;
    *(int*)(store + 0x90) = 16;
    if (read()) return false;
    *(int*)(store + 0x90) = 17;
    entries[1].amount = NAN;
    return !read() && !sample.stockComplete;
}

} // namespace

int main(int argc, char** argv)
{
    // TsmPluginInit caches the host in every lane before TsmPluginStart runs
    // the self-tests. Reproduce that, or four lanes fail for want of a baseDir.
    if (!InitialiseLanes(MakeHost(argc > 1 ? argv[1] : ".")))
    {
        printf("RESULT fixture_failed\n");
        return 2; // distinct from 1, which means a self-test genuinely failed
    }

    // Shared by four lanes (storage, station, mine, heat), each of which calls
    // it as its own first statement. Reported separately because a break here
    // is a four-lane blackout with ONE cause, and four lanes going red at once
    // without this line would send the next person hunting four bugs.
    Report("persistence_projection", HistoryPersistenceProjectionSelfTest());

    // The shared range-binning arithmetic. Reported separately for the same
    // reason as the projection above: every lane that bins chains to it, so a
    // break here reddens all of them at once with a single cause.
    Report("history_binning", HistoryBinningSelfTest());

#if STATS_FEAT_SCHEMA_GATE
    // The factory lane. M1HistoryParserSelfTest is what TsmPluginStart gates
    // on; it CHAINS to the other two, which are reported first as diagnostics
    // for it.
    Report("m1_binning", M1HistoryBinningSelfTest());
    Report("m1_load_fence", M1HistoryLoadFenceSelfTest());
    Report("m1_parser_chain", M1HistoryParserSelfTest());
    if (!FactoryWasteSamples()) { printf("FIXTURE factory_waste_samples=0\n"); ++g_selfTestFailures; }
#endif
#if STATS_FEAT_STORAGE_HISTORY
    Report("storage", StorageHistorySelfTest());
    // The full-span binned ring, reported apart from "storage" because it is a
    // different claim about a different structure: "storage" says the archive
    // parses and the daily means are right, this says the ring the panel draws
    // beyond the daily tail equals what binning the finished archive would
    // have produced. The STATION lane calls the same three functions, so a break
    // here is a break in both panels and one name says so.
    Report("storage_span", StorageSpanRingSelfTest());
#endif
#if STATS_FEAT_STATION_HISTORY
    Report("station", StationHistorySelfTest());
#endif
#if STATS_FEAT_WATER
    Report("water", WaterHistorySelfTest());
#endif
    // The families of panel_families.h: one body, run for each of the eight.
    Report("panels", PanelFamiliesSelfTest(&g_hostStorage));
    // The same body once more, and a day of a ticket through its row and back.
    Report("job_tickets", DoJobTicketsSelfTest(&g_hostStorage));
#if STATS_FEAT_MINE_HISTORY
    Report("mine", MineHistorySelfTest());
    // The mine full-span ring. Separate name, separate claim: "mine" says the
    // collector integrates and gates correctly, this says the binned history
    // the panel draws past 96 days equals what binning the archive once would.
    Report("mine_span", MineSpanRingSelfTest());
#endif
#if STATS_FEAT_HEAT_HISTORY
    Report("heat", HeatHistorySelfTest());
    // The heat full-span ring. Separate name, separate claim, same split as
    // mine/mine_span: "heat" says attribution, idle-as-zero and the archive
    // round-trip are right, this says the binned history the panel draws past
    // 96 days equals what binning the archive once would - including that an
    // idle plant's measured zeros average in and absent days stay absent.
    Report("heat_span", HeatSpanRingSelfTest());
#endif

    // Same fail-closed direction TsmPluginStart uses: any false return means
    // the plugin would refuse to activate.
    printf("RESULT %s failures=%d\n", g_selfTestFailures ? "fail" : "ok",
           g_selfTestFailures);
    return g_selfTestFailures ? 1 : 0;
}
