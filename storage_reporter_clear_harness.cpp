// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// storage_reporter_clear_harness.cpp - the STORAGE reporter's save-seam clear.
//
// ORIGINALLY WRITTEN BY WRSR-Terra-1 (branch seam-tests, c0c4908). Ported here
// unchanged in substance so it can be driven from the Python suite with a
// two-directional mutation proof; see test_reporter_clear_seam.py.
//
// WHAT IT PINS
// ------------
// When the reporter adopts a new save's context, the render snapshot still
// holds save A's buildings. ReporterAdoptContext must CLEAR it - the
// `ClearRender()` call between the two renderSequence
// increments - before save B's archive seed is opened. Otherwise a panel drawn
// in the window between adoption and reseed shows the previous save's
// warehouses.
//
// WHY IT EXISTS SEPARATELY FROM save_switch_seam_harness.cpp
// ----------------------------------------------------------
// Terra-1's finding, and it is the reason this file is worth keeping: the
// canonical seam harness does NOT catch a missing reporter clear. Delete that
// memset and the seam harness stays GREEN, for two compounding reasons:
//
//   * it asserts "save B became visible", which stale save-A state satisfies
//     just as well as a correct clear does; and
//   * its StorageVisibleDays-style accessor returns empty regardless, so it
//     never touches the stale object at all.
//
// So this asserts the postcondition DIRECTLY - g_render.buildingCount == 0 -
// rather than inferring it from something a stale snapshot also satisfies. That
// is the whole difference between the two files, and it is why "the seam
// harness is green" was not evidence about this behaviour.
//
// It includes storage_history.cpp to reach that file's statics (g_render,
// g_reporter, g_contextRequest, ReporterAdoptContext), the same deliberate
// technique save_switch_seam_harness.cpp uses on stats_render.cpp.
//
// COVERAGE LIMITS
// ---------------
//  * This drives ONE function against hand-set globals. It is not a save
//    switch; it is the single step in a save switch that the seam harness
//    cannot see.
//  * Readable() is a permissive stub, so guard-failure paths are not covered.
//  * It asserts the clear happened and the new load-state was taken. It says
//    nothing about the archive seed that follows.

#include "storage_history.cpp"

static int Readable(const void*, size_t) { return 1; }

int main(void)
{
    TsmHost host = {};
    host.baseDir = ".";
    host.readablePtr = Readable;
    g_host = &host;
    g_enabled = 1;
    g_reporter.archive.file = INVALID_HANDLE_VALUE;
    g_reporter.request = 1;

    // Save A is live and visible: one building, load-state 1001.
    static StorageRenderBuilding building;
    building.loadState = 1001;
    building.dayCount = 1;
    g_render.buildings[0] = &building;
    g_render.buildingCount = 1;

    // Save B's context arrives.
    g_contextRequest.sequence = 2;
    g_contextRequest.request = 2;
    g_contextRequest.loadState = 1002;
    g_contextRequest.year = 1991;
    g_contextRequest.day = 20;
    strcpy_s(g_contextRequest.folder, "save_b");

    ReporterAdoptContext();

    // The direct postcondition. buildingCount != 0 here means a panel drawn
    // now would render save A's warehouses under save B.
    int cleared = g_render.buildingCount == 0;
    int adopted = g_reporter.loadState == 1002;
    printf("REPORTER_CLEAR lane=storage cleared=%d adopted=%d building_count=%d\n",
           cleared, adopted, g_render.buildingCount);
    return cleared && adopted ? 0 : 1;
}
