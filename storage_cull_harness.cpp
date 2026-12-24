// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// storage_cull_harness.cpp - warehouse EMPTY-LANE CULLING, driven outside the game.
//
// WHY THIS EXISTS
// ---------------
// The owner's report: "we need a way for storages to cull graphs for resources
// that are not being stored. Maybe we only show resources that have data in the
// displayed range?" A warehouse reserves a lane for every resource its
// definition can hold, so a general-goods depot stocking two things drew those
// two plus thirty-odd flat zero lines.
//
// The rule that answers it is small, and every part of it is a way to be wrong:
//   * cull on the DISPLAYED range, so moving the date controls re-decides the
//     visible set - a decision taken once when the panel opened would keep
//     hiding a resource the new range does contain;
//   * an unobserved day is ABSENT, not a measured zero (the distinction the
//     whole history system is built on), and both are culled but for reasons
//     that must stay distinguishable;
//   * and it must never hide EVERY lane, because a graph area with no series
//     and no explanation is a worse answer than the cluttered one.
//
// A wrong culling rule does not crash, log, or draw anything odd - it silently
// omits a resource the owner is looking for, which is the failure mode of a
// feature whose whole job is omission. So it is asserted here on the real
// renderer rather than on a description of it.
//
// WHAT IT DOES
// ------------
// It links the REAL stats_render.cpp (by #include, the same way
// save_switch_seam_harness.cpp reaches that file's static readers, so no test
// seam is added to production code) and drives the two functions the feature is:
//
//   StorageCullSelfTest      - the compiled self-test that ARMS culling at
//                              install. If it returns false the plugin draws
//                              every lane exactly as it did before the feature,
//                              so this harness reports it by name.
//   CullStorageResourceOrder - the rule itself, run against a warehouse fixture
//                              shaped like the owner's complaint and read back
//                              as the lane NAMES a reader would see.
//
// The fixture is deliberately named rather than indexed: the assertions in
// test_storage_cull.py are about which resources a player sees, and an index
// would let a rule that keeps the wrong lane pass while looking right.
//
// HONEST COVERAGE LIMITS - read these before trusting this file
// -------------------------------------------------------------
//  * It DRAWS NOTHING. Whether the surviving lanes lay out correctly, whether
//    the footer note is legible, and whether the panel's height accounting is
//    still right are not tested here and need the owner's eyes.
//  * It does not exercise the ini flag or the install-time arming path. It
//    proves the rule and the self-test; that stats.cpp reads
//    storage_cull_empty and StatsRenderInstall latches the self-test's result
//    is read, not run.
//  * The date controls themselves are not driven. The harness passes the
//    filtered frame window directly, which is exactly what the draw path
//    computes from FilterDateRange - covered separately by DateRangeFilterSelfTest
//    - so "the range moved" is modelled here as "a different window arrived".

#include "stats_render.cpp" // deliberate: reach the cull rule's static functions

#include "storage_history.h"

#include <stdio.h>
#include <string.h>

StatsRuntimeFeatures g_statsRuntimeFeatures;

namespace
{

int g_failures;

void Check(const char* claim, bool passed)
{
    printf("CHECK %s=%d\n", claim, passed ? 1 : 0);
    if (!passed) ++g_failures;
}

// A warehouse shaped like the report. Six resources the building CAN hold, of
// which two are ever stocked and at different times, one is observed and always
// empty, and three were never recorded at all.
//
// Static because StorageRenderBuilding carries both of the panel's histories
// over 128 resource slots and is a third of a megabyte.
StorageRenderBuilding g_warehouse;

const char* const kNames[6] = {
    "gravel",   // 0: stocked in the FIRST half of the archive only
    "cement",   // 1: observed every day, always exactly zero (the flat line)
    "boards",   // 2: stocked in the SECOND half only
    "steel",    // 3: never observed
    "bitumen",  // 4: never observed
    "fabric",   // 5: never observed
};

void BuildWarehouse(void)
{
    memset(&g_warehouse, 0, sizeof(g_warehouse));
    g_warehouse.logicalId = 1;
    g_warehouse.resourceCount = 6;
    g_warehouse.dayCount = 8;
    for (int resource = 0; resource < 6; ++resource)
    {
        g_warehouse.resources[resource].key = (unsigned long long)resource + 1;
        g_warehouse.resources[resource].unitKind = STORAGE_UNIT_MASS;
        strcpy(g_warehouse.resources[resource].name, kNames[resource]);
    }
    for (int day = 0; day < g_warehouse.dayCount; ++day)
    {
        StorageRenderDay* frame = &g_warehouse.days[day];
        frame->year = 1982;
        frame->day = day;
        frame->complete = 1;
        // Capacity is present for all three of the resources the building is
        // configured for, including the empty one: capacity is exactly what a
        // resource the warehouse merely COULD hold does have, which is why the
        // rule tests stored quantity instead.
        frame->values[0].present = 1;
        frame->values[0].quantity = day < 4 ? 120.0 : 0.0;
        frame->values[0].capacity = 400.0;
        frame->values[1].present = 1;
        frame->values[1].quantity = 0.0;
        frame->values[1].capacity = 400.0;
        frame->values[2].present = 1;
        frame->values[2].quantity = day < 4 ? 0.0 : 85.0;
        frame->values[2].capacity = 400.0;
        // 3, 4 and 5 stay present = 0: nothing was ever recorded for them.
    }
}

// Run the rule over one displayed window and print the surviving lane names in
// the order a reader would meet them down the panel.
void Visible(const char* label, int firstFrame, int frameCount,
             int* keptOut, int* culledOut, bool* fellBackOut)
{
    StorageDrawView view;
    view.building = &g_warehouse;
    view.useSpan = false;
    view.count = g_warehouse.dayCount;
    view.bucketWidth = 1;
    for (int resource = 0; resource < g_warehouse.resourceCount; ++resource)
        g_storageResourceOrder[resource] = resource;
    int culled = 0;
    bool fellBack = false;
    const int kept = CullStorageResourceOrder(&view, g_warehouse.resourceCount,
                                              firstFrame, frameCount,
                                              &culled, &fellBack);
    char lanes[256];
    lanes[0] = 0;
    for (int index = 0; index < kept; ++index)
    {
        if (index) strcat(lanes, ",");
        strcat(lanes, kNames[g_storageResourceOrder[index]]);
    }
    printf("VISIBLE range=%s lanes=%s culled=%d fell_back=%d\n",
           label, lanes, culled, fellBack ? 1 : 0);
    if (keptOut) *keptOut = kept;
    if (culledOut) *culledOut = culled;
    if (fellBackOut) *fellBackOut = fellBack;
}

} // namespace

int main(void)
{
    // The gate that arms the feature in-game. Reported by name, because if it
    // returns false the plugin quietly draws every lane as it always did and
    // nothing else in this file would say so.
    Check("cull_selftest", StorageCullSelfTest());

    BuildWarehouse();

    int kept = 0;
    int culled = 0;
    bool fellBack = false;

    // The report itself: four lanes that were never stocked stop being drawn.
    Visible("full", 0, 8, &kept, &culled, &fellBack);
    Check("full_keeps_only_the_stocked_two", kept == 2 && culled == 4 && !fellBack);
    Check("full_keeps_gravel_and_boards",
          g_storageResourceOrder[0] == 0 && g_storageResourceOrder[1] == 2);

    // The requirement that makes it a RANGE feature and not a panel-open
    // decision: the same warehouse, two windows, two different visible sets.
    Visible("early", 0, 4, &kept, &culled, &fellBack);
    Check("early_keeps_only_gravel",
          kept == 1 && culled == 5 && !fellBack && g_storageResourceOrder[0] == 0);
    Visible("late", 4, 4, &kept, &culled, &fellBack);
    Check("late_keeps_only_boards",
          kept == 1 && culled == 5 && !fellBack && g_storageResourceOrder[0] == 2);

    // Absent and measured-zero arrive as genuinely different readings, so the
    // rule is CHOOSING to treat them alike rather than being unable to tell.
    StorageDrawView view;
    view.building = &g_warehouse;
    view.useSpan = false;
    view.count = g_warehouse.dayCount;
    view.bucketWidth = 1;
    double quantity = -1.0;
    double capacity = -1.0;
    const bool emptyIsMeasured =
        StorageViewValue(&view, 0, 1, &quantity, &capacity) && quantity == 0.0;
    const bool neverIsAbsent = !StorageViewValue(&view, 0, 3, &quantity, &capacity);
    Check("absent_and_measured_zero_are_distinguishable",
          emptyIsMeasured && neverIsAbsent);

    // ...and it must never leave an empty graph. Offered a warehouse that held
    // nothing at all in the window, the rule returns every lane untouched and
    // says so, so the panel can explain itself instead of drawing a blank.
    memset(&g_warehouse.days, 0, sizeof(g_warehouse.days));
    for (int day = 0; day < g_warehouse.dayCount; ++day)
    {
        g_warehouse.days[day].year = 1982;
        g_warehouse.days[day].day = day;
        g_warehouse.days[day].complete = 1;
        g_warehouse.days[day].values[1].present = 1; // observed, always empty
        g_warehouse.days[day].values[1].capacity = 400.0;
    }
    Visible("barren", 0, 8, &kept, &culled, &fellBack);
    Check("barren_hides_nothing_and_says_so",
          kept == g_warehouse.resourceCount && culled == 0 && fellBack);

    printf("RESULT %s failures=%d\n", g_failures ? "fail" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
