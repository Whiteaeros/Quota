// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Real lane and disk, in the empty directory passed by test_history_reporter.py.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "building_lane.h"
#include "history_reporter.h"
#include "tsm_abi.h"

static int flushes;
static bool failNext;
static BOOL TestFlush(HANDLE file)
{
    ++flushes;
    if (failNext) { failNext = false; return FALSE; }
    return FlushFileBuffers(file);
}
#define FlushFileBuffers TestFlush
#include "history_persistence.cpp"
#undef FlushFileBuffers

#define CHECK(test) do { if (!(test)) { printf("failed at %d: %s\n", __LINE__, #test); return 1; } } while (0)

int main(int argc, char** argv)
{
    CHECK(argc == 2);
    // The same queued folder name may already have been given to another save.
    // Drain across wraparound, a load-state change, a malformed row, a new
    // folder and an epoch change; check the actual files on the Python side.
    struct Slot { volatile LONG ready; HistoryPersistenceRow row; };
    static Slot ring[8];
    volatile LONG read = 6, write = 13;
    HistoryPersistenceLane files = { argv[1], "test", "test", "T", "__test_", "LINE1\n",
                                     "OWNER1\n", "TESTID1" };
    HistoryPersistenceRememberSlot("test", "reused", 1, "old");
    for (int i = 0; i < 7; ++i)
    {
        Slot& slot = ring[(read + i) & 7];
        slot.ready = 1;
        slot.row.logicalId = i + 1;
        slot.row.loadState = i < 2 ? 1 : 2;
        strcpy_s(slot.row.folder, i < 5 ? "reused" : "other");
        strcpy_s(slot.row.epoch, i == 6 ? "second" : "first");
        if (i == 3) slot.row.resourceCount = -1;
    }
    int errors = 0;
    HistoryPersistenceAppendRows(files, ring, 8, &read, &write, 8,
        [](const Slot& slot) { return &slot.row; },
        [&](const Slot&, bool ok, const char*) { if (!ok) ++errors; });
    CHECK(errors == 1 && read == write && flushes == 5);
    for (const Slot& slot : ring) CHECK(!slot.ready);

    TsmHost host = {};
    host.baseDir = argv[1];
    host.readablePtr = [](const void*, size_t) { return 1; };
    const LaneMetric metric = { "stock", 1 };
    const LaneSpec spec = { "test", "test", "T", "__test_", "LINE1\n", "OWNER1\n", "TESTID1",
                            3, 1, &metric, [](int) { return true; } };
    BuildingLane* lane = LaneCreate(&host, &spec);
    CHECK(lane);
    LaneDispatchContext context = { 1, 1, 1, 0, 1.0, "save", "epoch" };
    LaneBeginDispatch(lane, &context);
    LaneEndDispatch(lane);
    LaneReporterPump(lane);
    LaneSample sample = {};
    strcpy_s(sample.definition, "plant");
    int buildings[3];
    auto tick = [&](int d) {
        context.day = d;
        LaneBeginDispatch(lane, &context);
        for (int i = 0; i < 3; ++i)
        {
            sample.qx = i;
            sample.values[0] = { (double)d + i, 500, true };
            LaneObserve(lane, &buildings[i], LANE_SAMPLED, &sample);
        }
        LaneEndDispatch(lane);
    };
    tick(0);
    LaneReporterPump(lane); // identities only
    flushes = 0;
    static LaneHistory expected;
    static LaneRenderBuilding out;
    for (int d = 1; d <= 200; ++d)
    {
        tick(d);
        // Match the authoritative closed days through tail eviction and two span widenings.
        LaneDay day = {};
        day.year = 1;
        day.day = d - 1;
        day.workdays = 1;
        for (LaneValue& value : day.values) value.quantity = LANE_NOT_MEASURED;
        if (d > 1) day.values[0] = { (float)(d - 1), 500 }; // first day is a gap
        LaneAddDay(&expected, &day);
        CHECK(LaneCopyBuilding(lane, buildings, &out));
        CHECK(!memcmp(&expected, &out.history, sizeof(expected)));
    }
    CHECK(flushes == 0);
    for (int i = 0; i < 11; ++i) LaneReporterPump(lane);
    CHECK(flushes == 10); // 597 complete rows, max 64 per pump
    tick(201);
    failNext = true;
    LaneReporterPump(lane);
    LaneHealth health;
    LaneGetHealth(lane, &health);
    CHECK(!health.archiveHealthy && health.ioErrors == 3 && !health.droppedRows);
    tick(202);
    LaneReporterPump(lane); // appends after the rolled-back group
    LaneBeginDispatch(lane, &context);
    sample.qx = 0;
    LaneObserve(lane, buildings, LANE_DEMOLISHED, &sample);
    LaneObserve(lane, buildings, LANE_SAMPLED, &sample);
    LaneEndDispatch(lane);
    CHECK(LaneCopyBuilding(lane, buildings, &out));
    CHECK(out.generation == 2 && out.history.dayCount == 0 && out.history.span.count == 0);
    return 0;
}
