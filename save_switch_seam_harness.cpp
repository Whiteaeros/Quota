// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// save_switch_seam_harness.cpp - the SAVE-SWITCH (load-state) SEAM regression.
//
// WHY THIS EXISTS
// ---------------
// The owner loaded save A, went to the main menu, loaded save B in the SAME
// running game, and every panel rendered as literally the vanilla game. Root
// cause: g_renderThreadId in stats_render.cpp is a one-way ownership latch
// claimed with InterlockedCompareExchange. Across the load seam the game
// replaced its UI/render thread, the stale owner never cleared, and every
// subsequent panel draw was rejected:
//
//     stats RENDER_THREAD reject current=35252 owner=39540
//     ... hook_calls=1727 panels=0
//
// Fixed in f6f3f9c (StatsRenderResetHistory clears the latch at a confirmed
// load-state change) and validated live at hook_calls=2052 panels=2052.
//
// That release blocker shipped because NO test loaded a second save, and the
// suites asserted "rows reached disk" rather than "history reached the panel".
// A test that passes while the panel draws nothing is exactly the test we
// already had. So this harness asserts on what the PANEL READS.
//
// WHAT IT DOES
// ------------
// It links the REAL stats_render.cpp (by #include, so the panel's own static
// readers FindFactory / CopyFullHistory are reachable without adding any test
// seam to production code) and the REAL five history collectors, then runs:
//
//   1. session A: publish/collect on load-state A, draw on render thread A
//   2. a FOREIGN thread draws mid-session A            -> must be REJECTED
//      (pins the semantics the fix had to preserve: the latch still guards an
//      active save; only a verified load-state seam may clear it)
//   3. the load seam: StatsRenderResetHistory(loadState B) + every collector
//      gets a dispatch on load-state B
//   4. session B: draw on a DIFFERENT render thread id than session A used
//      -> every lane must claim the render thread AND see repopulated history
//
// The thread-id change in step 4 is the essential part. A same-thread test
// would have passed before f6f3f9c too.
//
// Each lane is exercised at its own panel-hook call site's ordering: claim the
// shared render thread first (FactoryPanelHook, StoragePanelHook,
// StationPanelHook, MinePanelHook all do exactly this), then read the lane's
// panel-visible snapshot. "visible" here is the same function the renderer
// calls, not a row on disk.
//
// HONEST COVERAGE LIMITS - read these before trusting this file
// -------------------------------------------------------------
//  * The game's real render thread is not reproducible here. This harness
//    creates ordinary Win32 threads and serialises them; it cannot reproduce
//    the game's actual scheduling, its render-device thread affinity, or a draw
//    that races a dispatch. It reproduces the ONE property the bug turned on:
//    the id of the thread that draws changes across a save load.
//  * It does NOT draw. Everything between "claim the render thread" and "read
//    the visible history" in a real hook is game-pointer validation on the
//    window/building object, which no load seam can change. Geometry, fonts,
//    C3D_PANEL2D and the graph-segment import are all out of scope; a panel
//    that claims the thread and has visible history can still fail to draw for
//    reasons this harness will never see.
//  * host->readablePtr is the permissive fixture stub (pointer && size), the
//    same convention heat_history_cold_start_harness.cpp uses. Guard-failure
//    paths are therefore NOT covered.
//  * The factory lane reads CopyFullHistory, which SOL-4 is presently
//    refactoring to be range-driven. This harness only CALLS it. If that
//    signature changes, update the call here - do not delete the assertion.
//  * KNOWN BLIND SPOT, found by WRSR-Terra-1 (branch seam-tests, c0c4908):
//    THIS HARNESS DOES NOT VERIFY THE STORAGE AND STATION REPORTER CLEARS.
//    Delete the `ClearRender()` call from
//    ReporterAdoptContext in storage_history.cpp or station_history.cpp and
//    every assertion below still passes, for two compounding reasons: the
//    lane checks assert "save B became VISIBLE", which stale save-A state
//    satisfies just as well as a correct clear does; and the VisibleDays
//    accessors return empty regardless, so they never touch the stale object.
//    "The seam harness is green" is therefore not evidence about that step of
//    the seam - which is awkward, because evicting the previous save's
//    buildings is most of what the seam IS.
//    That step is covered instead by storage_reporter_clear_harness.cpp and
//    station_reporter_clear_harness.cpp, driven two-directionally from
//    test_reporter_clear_seam.py: they assert the postcondition DIRECTLY
//    (g_render.buildingCount == 0) rather than inferring it from something a
//    stale snapshot also satisfies. Do not "fix" this limit by weakening
//    those; the two files test different things on purpose.

#include "stats_render.cpp" // deliberate: reach the panel's own static readers

#include "heat_history.h"
#include "mine_history.h"
#include "station_history.h"
#include "storage_history.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>

// Owned by stats.cpp in the real DLL; stats.cpp is not linked here (it is the
// plugin entry point and would drag in every hook install path).
StatsRuntimeFeatures g_statsRuntimeFeatures;

namespace seam
{

// --- fixture-wide constants ---------------------------------------------------

static const long long LOAD_A = 0x5A5A0001LL;
static const long long LOAD_B = 0x5B5B0002LL;
static const char* FOLDER_A = "SeamSaveA";
static const char* FOLDER_B = "SeamSaveB";
static const char* EPOCH_A = "SeamEpochA";
static const char* EPOCH_B = "SeamEpochB";
static const int YEAR = 1971;

static int g_failures;

static void Fail(const char* lane, const char* what)
{
    printf("FAIL lane=%s %s\n", lane, what);
    ++g_failures;
}

// --- host stub ----------------------------------------------------------------

static int ReadablePointer(const void* pointer, size_t size)
{
    return pointer && size ? 1 : 0;
}

static void LogLine(const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    fputs("  log: ", stdout);
    vprintf(format, arguments);
    fputc('\n', stdout);
    va_end(arguments);
}

static long FaultFilter(const char*, void*) { return EXCEPTION_EXECUTE_HANDLER; }

static int ConfigInt(const char*, const char*, const char*, int fallback)
{
    return fallback;
}

static int ConfigString(const char*, const char*, const char*, char* out, int outSize,
                        const char* fallback)
{
    if (!out || outSize <= 0) return 0;
    strncpy_s(out, (size_t)outSize, fallback ? fallback : "", _TRUNCATE);
    return (int)strlen(out);
}

static TsmHost g_hostStorage;
// stats_render.cpp resolves imports off this; nothing here ever installs a hook,
// so it only has to be a readable, non-null base.
static unsigned char g_fakeExeImage[0x1000];

static const TsmHost* MakeHost(const char* baseDirectory)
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
    g_hostStorage.configInt = ConfigInt;
    g_hostStorage.configString = ConfigString;
    return &g_hostStorage;
}

// --- shared game-object shapes ------------------------------------------------
// Every offset the collectors read is configured with offsetof against these,
// exactly as heat_history_cold_start_harness.cpp does. Nothing here claims to
// be the game's real layout; the layout under test is the PLUGIN's, not the
// game's.

struct Resource
{
    char name[64];
    unsigned char pad[0x400 - 64]; // room for +0x44 unit and +0xCC storage table
};

struct RecipeEntry
{
    Resource* resource;
    float rate;
    unsigned padding;
};

struct PointerRange
{
    unsigned char* begin;
    unsigned char* end;
    unsigned char* capacity;
};

// --- factory lane -------------------------------------------------------------
// The factory lane has no separate collector object: m1_collector.h publishes
// straight into stats_render.cpp through the public publish API, and
// DrawFactorySparkline reads it back with FindFactory + CopyFullHistory. So the
// fixture IS the publish API.

static unsigned char g_factoryBuilding[64];

static void FactoryPublishSession(long long loadState, int firstDay, int dayCount,
                                  double quantity)
{
    static StatsRenderFactoryRef reference;
    memset(&reference, 0, sizeof(reference));
    reference.building = g_factoryBuilding;
    reference.loadState = loadState;
    reference.logicalId = 7;
    reference.generation = 1;
    reference.primaryOutputResource = 3;
    reference.primaryOutputKey = 0x1111ULL;
    reference.primaryOutputUnit = STATS_UNIT_MASS;
    reference.outputCount = 1;
    reference.inputCount = 1;
    strcpy_s(reference.outputs[0].name, sizeof(reference.outputs[0].name), "clothes");
    reference.outputs[0].resource = 3;
    reference.outputs[0].unitKind = STATS_UNIT_MASS;
    reference.outputs[0].nominalRate = 10.0f;
    strcpy_s(reference.inputs[0].name, sizeof(reference.inputs[0].name), "fabric");
    reference.inputs[0].resource = 4;
    reference.inputs[0].unitKind = STATS_UNIT_MASS;
    reference.inputs[0].nominalRate = 20.0f;
    StatsRenderPublishFactories(&reference, 1);

    for (int index = 0; index < dayCount; ++index)
    {
        StatsRenderDailyFrame frame = {};
        frame.year = YEAR;
        frame.day = firstDay + index;
        frame.outputCount = 1;
        frame.outputs[0].descriptorSlot = 0;
        frame.outputs[0].quantity = (float)(quantity + index);
        frame.inputCount = 1;
        frame.inputs[0].descriptorSlot = 0;
        frame.inputs[0].quantity = (float)(2.0 * (quantity + index));
        frame.workers = 40.0f;
        frame.workersNeeded = 50.0f;
        frame.factor = 0.8f;
        frame.powerAvailability = 1.0f;
        frame.auxiliaryElectricity = 0.0f;
        StatsRenderPublishFrame(&reference, &frame);
        StatsRenderPublishDay(reference.logicalId, reference.generation,
                              reference.primaryOutputResource, YEAR, firstDay + index,
                              quantity + index);
    }
}

// CopyFullHistory's trailing out-parameters are being reworked (archiveTruncated
// -> durable start/end ordinals) as the factory history goes range-driven. This
// test has no opinion about that and MUST NOT constrain it: it only needs the day
// count the panel would plot. These two overloads bind whichever trailing shape
// the renderer currently has, so the seam regression survives that refactor
// instead of going red and getting deleted by whoever lands it. If a third shape
// appears, add a third overload - do not weaken the assertion.
template <typename Reader>
static auto ReadFactoryFrames(Reader reader, const StatsRenderFactoryRef* factory,
                              StatsRenderDailyFrame* frames, int capacity, int)
    -> decltype(reader(factory, frames, capacity, (int*)0))
{
    int archiveTruncated = 0;
    return reader(factory, frames, capacity, &archiveTruncated);
}

template <typename Reader>
static auto ReadFactoryFrames(Reader reader, const StatsRenderFactoryRef* factory,
                              StatsRenderDailyFrame* frames, int capacity, long)
    -> decltype(reader(factory, frames, capacity, (long long*)0, (long long*)0))
{
    long long durableStart = 0;
    long long durableEnd = 0;
    return reader(factory, frames, capacity, &durableStart, &durableEnd);
}

// What FactoryPanelHook -> DrawFactorySparkline actually reads, in that order.
static int FactoryVisibleDays(long long* visibleLoadStateOut)
{
    static StatsRenderFactoryRef resolved;
    static StatsRenderDailyFrame frames[STATS_RENDER_FULL_DAYS];
    memset(&resolved, 0, sizeof(resolved));
    memset(frames, 0, sizeof(frames));
    if (visibleLoadStateOut) *visibleLoadStateOut = 0;
    if (!FindFactory(g_factoryBuilding, &resolved)) return 0;
    if (visibleLoadStateOut) *visibleLoadStateOut = resolved.loadState;
    return ReadFactoryFrames(&CopyFullHistory, &resolved, frames,
                             STATS_RENDER_FULL_DAYS, 0);
}

// --- heat lane ----------------------------------------------------------------

struct HeatTypeDescriptor
{
    char name[64];
    int type;
    int workersMax;
    PointerRange production;
    PointerRange consumption;
};

struct HeatStorageEntry
{
    Resource* resource;
    float quantity;
    unsigned padding;
};

struct HeatStorageRecord
{
    PointerRange entries;
    int kind;
    float capacity;
};

struct HeatBuilding
{
    HeatTypeDescriptor* typeDescriptor;
    int serializationIndex;
    float x;
    float z;
    float completion;
    float factor;
    void** workersBegin;
    void** workersEnd;
    PointerRange storage;
};

struct HeatFixture
{
    Resource heat;
    Resource fuel;
    RecipeEntry production[1];
    RecipeEntry consumption[1];
    HeatTypeDescriptor typeDescriptor;
    HeatStorageEntry storageEntries[1];
    HeatStorageRecord storageRecords[1];
    void* workers[3];
    HeatBuilding building;

    void Build()
    {
        memset(this, 0, sizeof(*this));
        strcpy_s(heat.name, sizeof(heat.name), "heat");
        strcpy_s(fuel.name, sizeof(fuel.name), "coal");
        production[0].resource = &heat;
        production[0].rate = 1.0f;
        consumption[0].resource = &fuel;
        consumption[0].rate = 0.5f;
        strcpy_s(typeDescriptor.name, sizeof(typeDescriptor.name), "heating_plant");
        typeDescriptor.type = 70;
        typeDescriptor.workersMax = 5;
        typeDescriptor.production.begin = (unsigned char*)production;
        typeDescriptor.production.end = (unsigned char*)(production + 1);
        typeDescriptor.production.capacity = typeDescriptor.production.end;
        typeDescriptor.consumption.begin = (unsigned char*)consumption;
        typeDescriptor.consumption.end = (unsigned char*)(consumption + 1);
        typeDescriptor.consumption.capacity = typeDescriptor.consumption.end;
        storageEntries[0].resource = &fuel;
        storageEntries[0].quantity = 12.0f;
        storageRecords[0].entries.begin = (unsigned char*)storageEntries;
        storageRecords[0].entries.end = (unsigned char*)(storageEntries + 1);
        storageRecords[0].entries.capacity = storageRecords[0].entries.end;
        storageRecords[0].kind = 1;
        storageRecords[0].capacity = 20.0f;
        workers[0] = &workers[0];
        workers[1] = &workers[1];
        workers[2] = &workers[2];
        building.typeDescriptor = &typeDescriptor;
        building.serializationIndex = 41;
        building.x = 10.0f;
        building.z = -2.0f;
        building.completion = 1.0f;
        building.factor = 0.75f;
        building.workersBegin = workers;
        building.workersEnd = workers + 3;
        building.storage.begin = (unsigned char*)storageRecords;
        building.storage.end = (unsigned char*)(storageRecords + 1);
        building.storage.capacity = building.storage.end;
    }
};

static HeatFixture g_heat;

static bool HeatInit(const TsmHost* host)
{
    HeatHistoryConfig config = {};
    config.enabled = 1;
    config.heatPlantType = 70;
    config.buildingTypeDescOffset = (unsigned)offsetof(HeatBuilding, typeDescriptor);
    config.typeDescTypeOffset = (unsigned)offsetof(HeatTypeDescriptor, type);
    config.typeDescNameOffset = (unsigned)offsetof(HeatTypeDescriptor, name);
    config.serializationIndexOffset = (unsigned)offsetof(HeatBuilding, serializationIndex);
    config.positionXOffset = (unsigned)offsetof(HeatBuilding, x);
    config.positionZOffset = (unsigned)offsetof(HeatBuilding, z);
    config.completionOffset = (unsigned)offsetof(HeatBuilding, completion);
    config.factorOffset = (unsigned)offsetof(HeatBuilding, factor);
    config.workersBeginOffset = (unsigned)offsetof(HeatBuilding, workersBegin);
    config.workersEndOffset = (unsigned)offsetof(HeatBuilding, workersEnd);
    config.workersMaxOffset = (unsigned)offsetof(HeatTypeDescriptor, workersMax);
    config.workersCountCap = 16;
    config.consumptionRecipesOffset = (unsigned)offsetof(HeatTypeDescriptor, consumption);
    config.productionRecipesOffset = (unsigned)offsetof(HeatTypeDescriptor, production);
    config.recipeEntrySize = sizeof(RecipeEntry);
    config.recipeCountCap = 4;
    config.storageVectorOffset = (unsigned)offsetof(HeatBuilding, storage);
    config.storageRecordStride = sizeof(HeatStorageRecord);
    config.storageKindOffset = (unsigned)offsetof(HeatStorageRecord, kind);
    config.storageCapacityOffset = (unsigned)offsetof(HeatStorageRecord, capacity);
    config.storageEntryStride = sizeof(HeatStorageEntry);
    config.storageRecordCap = 4;
    config.storageEntryCap = 4;
    config.storageTotalEntryCap = 4;
    config.heatStorageKind = 14;
    config.heatGJDisplayFactor = 0.02;
    g_heat.Build();
    if (!HeatHistoryInit(host, &config)) return false;
    HeatHistorySetTransactionHookInstalled(1);
    return true;
}

static void HeatObserveDay(long long loadState, const char* folder, const char* epoch,
                           int day, double generated)
{
    HeatDispatchContext context = {};
    context.loadState = loadState;
    context.observationTick = day;
    context.contextSettled = 1;
    context.year = YEAR;
    context.day = day;
    context.elapsedWeight = 0.5;
    strcpy_s(context.folder, sizeof(context.folder), folder);
    strcpy_s(context.epoch, sizeof(context.epoch), epoch);
    HeatHistoryBeginDispatch(&context);
    HeatAcceptedSample accepted = {};
    accepted.hookInstalled = 1;
    accepted.observed = 1;
    accepted.complete = 1;
    accepted.applyCount = 1;
    accepted.resourceCount = 2;
    accepted.resources[0].resource = &g_heat.heat;
    accepted.resources[0].produced = generated;
    accepted.resources[1].resource = &g_heat.fuel;
    accepted.resources[1].consumed = 2.0;
    HeatHistoryObserveBuilding(&g_heat.building, &g_heat.typeDescriptor, 70, &accepted);
    HeatHistoryEndDispatch();
    HeatHistoryReporterPump();
}

static int HeatVisibleDays(long long* visibleLoadStateOut)
{
    static HeatRenderBuilding visible;
    memset(&visible, 0, sizeof(visible));
    if (visibleLoadStateOut) *visibleLoadStateOut = 0;
    if (!HeatHistoryCopyBuildingForPointer(&g_heat.building, &visible)) return 0;
    if (visibleLoadStateOut) *visibleLoadStateOut = visible.loadState;
    return visible.dayCount;
}

// --- mine lane ----------------------------------------------------------------

struct MineTypeDescriptor
{
    char name[64];
    int type;
    int depositType;
    PointerRange production;
};

struct MineBuilding
{
    int serializationIndex;
    char definition[128];
    MineTypeDescriptor* typeDescriptor;
    float x;
    float z;
    float completion;
    float rate;
    unsigned char demolished;
    PointerRange storage;
};

struct MineFixture
{
    Resource ore;
    RecipeEntry production[1];
    MineTypeDescriptor typeDescriptor;
    MineBuilding building;

    void Build()
    {
        memset(this, 0, sizeof(*this));
        strcpy_s(ore.name, sizeof(ore.name), "coal");
        production[0].resource = &ore;
        production[0].rate = 120.0f;
        strcpy_s(typeDescriptor.name, sizeof(typeDescriptor.name), "coal_mine");
        typeDescriptor.type = 7;
        typeDescriptor.depositType = 2; // coal, inside MINE_DEPOSIT_MASK_ORE_GRAVEL
        typeDescriptor.production.begin = (unsigned char*)production;
        typeDescriptor.production.end = (unsigned char*)(production + 1);
        typeDescriptor.production.capacity = typeDescriptor.production.end;
        building.serializationIndex = 77;
        strcpy_s(building.definition, sizeof(building.definition), "coal_mine");
        building.typeDescriptor = &typeDescriptor;
        building.x = 42.0f;
        building.z = 13.0f;
        building.completion = 1.0f;
        building.rate = 60.0f;
        building.demolished = 0;
    }
};

static MineFixture g_mine;

static bool MineInit(const TsmHost* host)
{
    MineHistoryConfig config = {};
    config.enabled = 1;
    config.mineType = 7;
    config.depositMask = MINE_DEPOSIT_MASK_ORE_GRAVEL;
    config.buildingTypeDescOffset = (unsigned)offsetof(MineBuilding, typeDescriptor);
    config.typeDescTypeOffset = (unsigned)offsetof(MineTypeDescriptor, type);
    config.typeDescNameOffset = (unsigned)offsetof(MineTypeDescriptor, name);
    config.buildingDefinitionOffset = (unsigned)offsetof(MineBuilding, definition);
    config.serializationIndexOffset = (unsigned)offsetof(MineBuilding, serializationIndex);
    config.positionXOffset = (unsigned)offsetof(MineBuilding, x);
    config.positionZOffset = (unsigned)offsetof(MineBuilding, z);
    config.completionOffset = (unsigned)offsetof(MineBuilding, completion);
    config.demolishedOffset = (unsigned)offsetof(MineBuilding, demolished);
    config.depositTypeOffset = (unsigned)offsetof(MineTypeDescriptor, depositType);
    config.rateOffset = (unsigned)offsetof(MineBuilding, rate);
    config.productionRecipesOffset = (unsigned)offsetof(MineTypeDescriptor, production);
    config.recipeEntrySize = sizeof(RecipeEntry);
    config.storageVectorOffset = (unsigned)offsetof(MineBuilding, storage);
    config.storageRecordStride = 0xE0;
    config.storageCapacityOffset = 0x8C;
    config.storageEntryStride = 0x10;
    config.storageRecordCap = 4;
    config.rateModelSamples = 0;
    config.stockCanaryEveryTicks = 0; // the V10 canary needs a real storage vector
    g_mine.Build();
    return MineHistoryInit(host, &config);
}

static void MineObserveDay(long long loadState, const char* folder, const char* epoch,
                           int day, int samples)
{
    for (int sample = 0; sample < samples; ++sample)
    {
        MineDispatchContext context = {};
        context.loadState = loadState;
        context.observationTick = (long long)day * 16 + sample;
        context.contextSettled = 1;
        context.year = YEAR;
        context.day = day;
        context.elapsedWeight = 1.0 / (double)samples;
        strcpy_s(context.folder, sizeof(context.folder), folder);
        strcpy_s(context.epoch, sizeof(context.epoch), epoch);
        MineHistoryBeginDispatch(&context);
        MineHistoryObserveBuilding(&g_mine.building, &g_mine.typeDescriptor, 7);
        MineHistoryEndDispatch();
    }
    MineHistoryReporterPump();
}

static int MineVisibleDays(long long* visibleLoadStateOut)
{
    static MineRenderBuilding visible;
    memset(&visible, 0, sizeof(visible));
    if (visibleLoadStateOut) *visibleLoadStateOut = 0;
    if (MineHistoryCanaryTripped()) return 0; // MinePanelHook refuses on a canary
    if (!MineHistoryCopyBuildingForPointer(&g_mine.building, &visible)) return 0;
    if (visibleLoadStateOut) *visibleLoadStateOut = visible.loadState;
    return visible.dayCount;
}

// --- storage lane -------------------------------------------------------------

struct StorageTypeDescriptor
{
    char name[64];
    int type;
    int subtype;
};

// The storage record layout is read at fixed offsets (0x8C capacity, 0x90 type,
// 0x18/0x20/0x28 allocations) with a 0xE0 stride, so it is laid out by hand.
struct StorageRecordRaw
{
    unsigned char bytes[0xE0];
};

struct StorageEntryRaw
{
    Resource* resource;
    float quantity;
    float extra;
};

struct StorageBuilding
{
    int serializationIndex;
    char definition[256];
    StorageTypeDescriptor* typeDescriptor;
    float x;
    float z;
    float completion;
    unsigned char demolished;
    PointerRange storage;
};

struct StorageFixture
{
    Resource good;
    StorageTypeDescriptor typeDescriptor;
    StorageEntryRaw entries[1];
    StorageEntryRaw allocations[1];
    StorageRecordRaw records[1];
    StorageBuilding building;

    void Build()
    {
        memset(this, 0, sizeof(*this));
        strcpy_s(good.name, sizeof(good.name), "gravel");
        // Resource+0x44 is the native unit enum. -1 resolves to STORAGE_UNIT_COUNT
        // without consulting the game's resource registry, which does not exist
        // in this process.
        *(int*)((unsigned char*)&good + 0x44) = -1;
        // Resource+0xCC + storageType*0x20 is the per-storage-type capacity
        // coefficient. storageType 1 -> +0xEC.
        *(float*)((unsigned char*)&good + 0xCC + 1 * 0x20) = 1.0f;

        strcpy_s(typeDescriptor.name, sizeof(typeDescriptor.name), "warehouse");
        typeDescriptor.type = 5;
        typeDescriptor.subtype = 0;

        entries[0].resource = &good;
        entries[0].quantity = 250.0f;
        allocations[0].resource = &good;
        allocations[0].quantity = 1.0f; // share
        allocations[0].extra = 0.0f;    // share-enabled flag (<= 0.5 = off)

        unsigned char* record = records[0].bytes;
        *(unsigned char**)(record + 0x00) = (unsigned char*)entries;
        *(unsigned char**)(record + 0x08) = (unsigned char*)(entries + 1);
        *(unsigned char**)(record + 0x10) = (unsigned char*)(entries + 1);
        *(unsigned char**)(record + 0x18) = (unsigned char*)allocations;
        *(unsigned char**)(record + 0x20) = (unsigned char*)(allocations + 1);
        *(unsigned char**)(record + 0x28) = (unsigned char*)(allocations + 1);
        *(float*)(record + 0x8C) = 1000.0f; // capacity
        *(int*)(record + 0x90) = 1;         // storage type

        building.serializationIndex = 12;
        building.definition[0] = 0; // not yet serialised - legal, see ReadSample
        building.typeDescriptor = &typeDescriptor;
        building.x = -8.0f;
        building.z = 4.0f;
        building.completion = 1.0f;
        building.demolished = 0;
        building.storage.begin = (unsigned char*)records;
        building.storage.end = (unsigned char*)(records + 1);
        building.storage.capacity = building.storage.end;
    }
};

static StorageFixture g_storage;

static bool StorageInit(const TsmHost* host)
{
    StorageHistoryConfig config = {};
    config.enabled = 1;
    config.exeBase = g_fakeExeImage;
    config.resourceVectorRva = 0;  // no registry in-process; unit -1 short-circuits
    config.resourceStride = 0x340;
    config.buildingTypeDescOffset = (unsigned)offsetof(StorageBuilding, typeDescriptor);
    config.typeDescTypeOffset = (unsigned)offsetof(StorageTypeDescriptor, type);
    config.typeDescNameOffset = (unsigned)offsetof(StorageTypeDescriptor, name);
    config.buildingDefinitionOffset = (unsigned)offsetof(StorageBuilding, definition);
    config.serializationIndexOffset = (unsigned)offsetof(StorageBuilding, serializationIndex);
    config.positionXOffset = (unsigned)offsetof(StorageBuilding, x);
    config.positionZOffset = (unsigned)offsetof(StorageBuilding, z);
    config.completionOffset = (unsigned)offsetof(StorageBuilding, completion);
    config.demolishedOffset = (unsigned)offsetof(StorageBuilding, demolished);
    config.storageVectorOffset = (unsigned)offsetof(StorageBuilding, storage);
    g_storage.Build();
    return StorageHistoryInit(host, &config);
}

static void StorageObserveDay(long long loadState, const char* folder, const char* epoch,
                              int day, int samples)
{
    for (int sample = 0; sample < samples; ++sample)
    {
        StorageDispatchContext context = {};
        context.loadState = loadState;
        context.observationTick = (long long)day * 16 + sample;
        context.contextSettled = 1;
        context.year = YEAR;
        context.day = day;
        context.elapsedWeight = 1.0 / (double)samples;
        strcpy_s(context.folder, sizeof(context.folder), folder);
        strcpy_s(context.epoch, sizeof(context.epoch), epoch);
        StorageHistoryBeginDispatch(&context);
        StorageHistoryObserveBuilding(&g_storage.building, &g_storage.typeDescriptor, 5);
        StorageHistoryEndDispatch();
    }
    StorageHistoryReporterPump();
}

static int StorageVisibleDays(long long* visibleLoadStateOut)
{
    static StorageRenderBuilding visible;
    memset(&visible, 0, sizeof(visible));
    if (visibleLoadStateOut) *visibleLoadStateOut = 0;
    if (!StorageHistoryCopyBuildingForPointer(&g_storage.building, &visible)) return 0;
    if (visibleLoadStateOut) *visibleLoadStateOut = visible.loadState;
    return visible.dayCount;
}

// --- station lane -------------------------------------------------------------

struct StationPerson
{
    unsigned char bytes[0x800];
};

struct StationTypeDescriptor
{
    char name[64];
    int type;
    int subtype;
};

struct StationBuilding
{
    int serializationIndex;
    char definition[256];
    StationTypeDescriptor* typeDescriptor;
    float x;
    float z;
    float completion;
    unsigned char demolished;
    PointerRange waiting;
};

struct StationFixture
{
    StationTypeDescriptor typeDescriptor;
    StationPerson persons[2];
    StationPerson* waiting[2];
    StationBuilding building;

    void Build()
    {
        memset(this, 0, sizeof(*this));
        strcpy_s(typeDescriptor.name, sizeof(typeDescriptor.name), "bus_stop");
        typeDescriptor.type = 1;
        typeDescriptor.subtype = 0;
        // Person+0x748 is the worker flag; both waiters classify as workers.
        for (int index = 0; index < 2; ++index)
        {
            *(int*)(persons[index].bytes + 0x748) = 1;
            waiting[index] = &persons[index];
        }
        building.serializationIndex = 31;
        building.definition[0] = 0;
        building.typeDescriptor = &typeDescriptor;
        building.x = 3.0f;
        building.z = -19.0f;
        building.completion = 1.0f;
        building.demolished = 0;
        building.waiting.begin = (unsigned char*)waiting;
        building.waiting.end = (unsigned char*)(waiting + 2);
        building.waiting.capacity = building.waiting.end;
    }
};

static StationFixture g_station;

static bool StationInit(const TsmHost* host)
{
    StationHistoryConfig config = {};
    config.enabled = 1;
    config.exeBase = g_fakeExeImage;
    config.buildingTypeDescOffset = (unsigned)offsetof(StationBuilding, typeDescriptor);
    config.typeDescTypeOffset = (unsigned)offsetof(StationTypeDescriptor, type);
    config.typeDescSubtypeOffset = (unsigned)offsetof(StationTypeDescriptor, subtype);
    config.typeDescNameOffset = (unsigned)offsetof(StationTypeDescriptor, name);
    config.buildingDefinitionOffset = (unsigned)offsetof(StationBuilding, definition);
    config.serializationIndexOffset = (unsigned)offsetof(StationBuilding, serializationIndex);
    config.positionXOffset = (unsigned)offsetof(StationBuilding, x);
    config.positionZOffset = (unsigned)offsetof(StationBuilding, z);
    config.completionOffset = (unsigned)offsetof(StationBuilding, completion);
    config.demolishedOffset = (unsigned)offsetof(StationBuilding, demolished);
    config.waitingVectorOffset = (unsigned)offsetof(StationBuilding, waiting);
    config.personTouristOffset = 0x71C;
    config.personStudentOffset = 0xC8;
    config.personWorkerFlagOffset = 0x748;
    config.personTripMetricOffset = 0x90;
    config.personTripRefineOffset = 0xA8;
    config.flowEnabled = 0; // the docked-vehicle offsets are unvalidated; see the header
    config.servedFlowEnabled = 0;
    config.adjustedWorkersEnabled = 0;
    config.busFillEnabled = 0;
    config.carriedThroughEnabled = 0;
    g_station.Build();
    return StationHistoryInit(host, &config);
}

static void StationObserveDay(long long loadState, const char* folder, const char* epoch,
                              int day, int samples)
{
    for (int sample = 0; sample < samples; ++sample)
    {
        StationDispatchContext context = {};
        context.loadState = loadState;
        context.observationTick = (long long)day * 16 + sample;
        context.contextSettled = 1;
        context.year = YEAR;
        context.day = day;
        context.elapsedWeight = 1.0 / (double)samples;
        strcpy_s(context.folder, sizeof(context.folder), folder);
        strcpy_s(context.epoch, sizeof(context.epoch), epoch);
        StationHistoryBeginDispatch(&context);
        StationHistoryObserveBuilding(&g_station.building, &g_station.typeDescriptor, 1);
        StationHistoryEndDispatch();
    }
    StationHistoryReporterPump();
}

static int StationVisibleDays(long long* visibleLoadStateOut)
{
    static StorageRenderBuilding visible;
    memset(&visible, 0, sizeof(visible));
    if (visibleLoadStateOut) *visibleLoadStateOut = 0;
    if (!StationHistoryCopyBuildingForPointer(&g_station.building, &visible)) return 0;
    if (visibleLoadStateOut) *visibleLoadStateOut = visible.loadState;
    return visible.dayCount;
}

// --- the panel-draw simulation ------------------------------------------------
// One entry per lane, in the order its real hook does it. Every one of these
// hooks claims the SHARED render-thread latch before it reads any history:
//   FactoryPanelHook   stats_render.cpp
//   StoragePanelHook   storage_render.cpp
//   StationPanelHook   station_render.cpp
//   MinePanelHook      mine_render.cpp
// The heat lane draws from inside FactoryPanelHook, behind the same claim.

enum Lane { LANE_FACTORY, LANE_HEAT, LANE_MINE, LANE_STATION, LANE_STORAGE, LANE_COUNT };

static const char* kLaneNames[LANE_COUNT] =
    { "factory", "heat", "mine", "station", "storage" };

struct LaneDraw
{
    int claimed;
    int visibleDays;
    long long visibleLoadState;
};

struct DrawPass
{
    unsigned long threadId;
    LaneDraw lanes[LANE_COUNT];
};

static int VisibleDaysFor(int lane, long long* loadStateOut)
{
    switch (lane)
    {
    case LANE_FACTORY: return FactoryVisibleDays(loadStateOut);
    case LANE_HEAT:    return HeatVisibleDays(loadStateOut);
    case LANE_MINE:    return MineVisibleDays(loadStateOut);
    case LANE_STATION: return StationVisibleDays(loadStateOut);
    case LANE_STORAGE: return StorageVisibleDays(loadStateOut);
    default:           return 0;
    }
}

static void RunDrawPass(DrawPass* pass)
{
    pass->threadId = GetCurrentThreadId();
    for (int lane = 0; lane < LANE_COUNT; ++lane)
    {
        LaneDraw* result = &pass->lanes[lane];
        result->claimed = StatsRenderClaimRenderThread() ? 1 : 0;
        result->visibleDays = 0;
        result->visibleLoadState = 0;
        // A rejected claim is exactly the shipped bug: the hook returns before
        // reading any history, so the panel draws vanilla. Model that faithfully.
        if (!result->claimed) continue;
        result->visibleDays = VisibleDaysFor(lane, &result->visibleLoadState);
    }
}

static DWORD WINAPI DrawPassThread(void* parameter)
{
    RunDrawPass((DrawPass*)parameter);
    return 0;
}

// Runs one draw pass on a NEW thread and waits for it. The calling thread stays
// alive throughout, so Windows cannot recycle its id into the new thread - the
// id difference the seam depends on is therefore guaranteed, not hoped for.
static bool RunDrawPassOnNewThread(DrawPass* pass)
{
    HANDLE thread = CreateThread(NULL, 0, DrawPassThread, pass, 0, NULL);
    if (!thread) return false;
    bool ok = WaitForSingleObject(thread, 30000) == WAIT_OBJECT_0;
    CloseHandle(thread);
    return ok;
}

static void ReportPass(const char* label, const DrawPass* pass)
{
    for (int lane = 0; lane < LANE_COUNT; ++lane)
        printf("PASS %s thread=%lu lane=%s claim=%d days=%d loadstate=%lld\n",
               label, pass->threadId, kLaneNames[lane], pass->lanes[lane].claimed,
               pass->lanes[lane].visibleDays, pass->lanes[lane].visibleLoadState);
}

// --- the scenario -------------------------------------------------------------

static void CollectSession(long long loadState, const char* folder, const char* epoch,
                           int firstDay, double heatGenerated)
{
    // The factory lane is published by m1_collector.h through this exact API.
    FactoryPublishSession(loadState, firstDay, 4, 100.0);
    // Each collector needs the day AFTER a day to close it, so four days are
    // observed to leave complete visible ones behind.
    for (int day = firstDay; day < firstDay + 4; ++day)
    {
        HeatObserveDay(loadState, folder, epoch, day, heatGenerated);
        MineObserveDay(loadState, folder, epoch, day, 4);
        StationObserveDay(loadState, folder, epoch, day, 4);
        StorageObserveDay(loadState, folder, epoch, day, 4);
    }
}

// Reporter adoption is asynchronous in-game. Drive the B context through the
// two collector/reporter pairs before any B sample can overwrite stale A state.
static void AdoptStationAndStorage(long long loadState, const char* folder,
                                  const char* epoch, int day)
{
    StationDispatchContext station = {};
    station.loadState = loadState; station.contextSettled = 1;
    station.year = YEAR; station.day = day; station.elapsedWeight = 1.0;
    strcpy_s(station.folder, sizeof(station.folder), folder);
    strcpy_s(station.epoch, sizeof(station.epoch), epoch);
    StationHistoryBeginDispatch(&station);
    StationHistoryReporterPump();

    StorageDispatchContext storage = {};
    storage.loadState = loadState; storage.contextSettled = 1;
    storage.year = YEAR; storage.day = day; storage.elapsedWeight = 1.0;
    strcpy_s(storage.folder, sizeof(storage.folder), folder);
    strcpy_s(storage.epoch, sizeof(storage.epoch), epoch);
    StorageHistoryBeginDispatch(&storage);
    StorageHistoryReporterPump();
}

static int RunSeamScenario(const char* baseDirectory)
{
    const TsmHost* host = MakeHost(baseDirectory);
    StatsRenderInit(host, g_fakeExeImage, (void*)1, NULL);
    if (!HeatInit(host))    { Fail("heat", "HeatHistoryInit failed"); return 1; }
    if (!MineInit(host))    { Fail("mine", "MineHistoryInit failed"); return 1; }
    if (!StationInit(host)) { Fail("station", "StationHistoryInit failed"); return 1; }
    if (!StorageInit(host)) { Fail("storage", "StorageHistoryInit failed"); return 1; }

    // ---- session A: save A is loaded and every lane is collecting ------------
    StatsRenderResetHistory(LOAD_A);
    CollectSession(LOAD_A, FOLDER_A, EPOCH_A, 100, 900.0);

    DrawPass sessionA = {};
    if (!RunDrawPassOnNewThread(&sessionA))
    {
        Fail("all", "session A draw thread failed to run");
        return 1;
    }
    ReportPass("sessionA", &sessionA);
    for (int lane = 0; lane < LANE_COUNT; ++lane)
    {
        if (!sessionA.lanes[lane].claimed)
            Fail(kLaneNames[lane], "session A could not claim the render thread");
        else if (sessionA.lanes[lane].visibleDays <= 0)
            Fail(kLaneNames[lane], "session A produced no panel-visible history "
                                   "(the fixture is broken, not the seam)");
        else if (sessionA.lanes[lane].visibleLoadState != LOAD_A)
            Fail(kLaneNames[lane], "session A visible history is not on load-state A");
    }

    // ---- a foreign thread draws MID-session A: it must still be rejected -----
    // This pins the semantics f6f3f9c had to preserve. If this passes, the latch
    // was loosened into "last thread wins" and the fix is wrong even though the
    // save-switch case would look green.
    DrawPass foreign = {};
    if (!RunDrawPassOnNewThread(&foreign))
    {
        Fail("all", "mid-session foreign draw thread failed to run");
        return 1;
    }
    ReportPass("foreign", &foreign);
    if (foreign.threadId == sessionA.threadId)
        Fail("all", "foreign pass reused the session A thread id - test is void");
    for (int lane = 0; lane < LANE_COUNT; ++lane)
        if (foreign.lanes[lane].claimed)
            Fail(kLaneNames[lane],
                 "a foreign thread claimed the render thread during an active save");

    // ---- the seam: main menu, then save B is loaded --------------------------
    // m1_collector.h calls StatsRenderResetHistory(context.loadState) from
    // M1TryAdoptContext the moment it adopts the new save's context; every other
    // collector adopts the new load-state on its next BeginDispatch.
    StatsRenderResetHistory(LOAD_B);
    AdoptStationAndStorage(LOAD_B, FOLDER_B, EPOCH_B, 200);
    if (StationVisibleDays(NULL) != 0)
        Fail("station", "save A history survived B context adoption before B collection");
    if (StorageVisibleDays(NULL) != 0)
        Fail("storage", "save A history survived B context adoption before B collection");
    CollectSession(LOAD_B, FOLDER_B, EPOCH_B, 200, 1300.0);

    // ---- session B: the game draws on a DIFFERENT render thread --------------
    DrawPass sessionB = {};
    if (!RunDrawPassOnNewThread(&sessionB))
    {
        Fail("all", "session B draw thread failed to run");
        return 1;
    }
    ReportPass("sessionB", &sessionB);
    if (sessionB.threadId == sessionA.threadId)
        Fail("all", "session B reused the session A thread id - the seam under "
                    "test was never crossed");
    for (int lane = 0; lane < LANE_COUNT; ++lane)
    {
        if (!sessionB.lanes[lane].claimed)
            Fail(kLaneNames[lane], "the post-load render thread was REJECTED - this "
                                   "is the shipped save-switch blocker");
        else if (sessionB.lanes[lane].visibleDays <= 0)
            Fail(kLaneNames[lane], "no panel-visible history after the save switch");
        else if (sessionB.lanes[lane].visibleLoadState != LOAD_B)
            Fail(kLaneNames[lane], "panel-visible history still belongs to save A");
    }

    printf("RESULT %s failures=%d\n", g_failures ? "fail" : "ok", g_failures);
    return g_failures ? 1 : 0;
}

} // namespace seam

int main(int argc, char** argv)
{
    if (argc != 2)
    {
        fprintf(stderr, "usage: save_switch_seam_harness BASE_DIRECTORY\n");
        return 2;
    }
    return seam::RunSeamScenario(argv[1]);
}
