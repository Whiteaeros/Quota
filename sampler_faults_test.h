// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Included by stage1_regression_harness.cpp. The collectors are separately compiled,
// as shipped. Count first-chance AVs, but never handle one here: a skipped sampler
// (or a host probe short-circuiting a load) is not a successful SEH test.
namespace SamplerFaults
{
const char epoch[] = "20261222T000000000Z-00000004-00000001-1";
const char folder[] = "SamplerFaults";
BYTE* denied;
volatile LONG faults, unexpected;
LONG CALLBACK CountFault(EXCEPTION_POINTERS* info)
{
    const EXCEPTION_RECORD* record = info->ExceptionRecord;
    if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION)
    {
        ULONG_PTR address = record->ExceptionInformation[1];
        bool expected = record->ExceptionInformation[0] == 0 &&
            (address - (ULONG_PTR)denied < 0x9000 ||
             address - (ULONG_PTR)(g_exeBase + g_resourceVector) < 16 ||
             address - (ULONG_PTR)(g_exeBase + 0xA317E8) < 16);
        InterlockedIncrement(expected ? &faults : &unexpected);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

template <class Run>
void ExpectFault(const char* name, Run run)
{
    LONG before = faults;
    run();
    Check(name, faults > before);
}

template <class Run>
void DenySlots(const char* name, void* slots, Run run)
{
    DWORD old;
    if (!VirtualProtect(slots, 16, PAGE_NOACCESS, &old)) { Check("deny_registry", false); return; }
    ExpectFault(name, run);
    if (!VirtualProtect(slots, 16, old, &old)) { Check("restore_registry", false); exit(1); }
}

// An invalid building pointer cannot go through the harness's Tick helper, which
// would dereference it itself. Hand it straight to the open production dispatcher.
template <class Lane, class Context, class Observe>
void Headers(Building& building, void (*begin)(const Context*), Observe observe, void (*end)())
{
    void* address = &building;
    Open<Lane>(1, folder, epoch, 730, &address, 1);
    Context context = MakeContext<Context>(1, folder, epoch, 730, 0.25);
    begin(&context);
    void*& type = At<void*>(address, 0x318);
    void* saved = type;
    LONG before = faults;
    observe(denied, saved);
    bool root = faults > before;
    before = faults;
    type = denied;
    observe(address, type);
    bool descriptor = faults > before;
    before = faults;
    type = (void*)1;
    observe(address, type);
    observe((void*)~(ULONG_PTR)0, saved);
    type = saved;
    end();
    char claim[64];
    sprintf_s(claim, "%s_denied_and_wild_headers", Lane::Name());
    Check(claim, root && descriptor && faults == before);
}

template <class Lane>
void Tick(void* address, int day = 731)
{
    Lane::Tick(1, folder, epoch, day, &address, 1);
}

// A torn scan must reject the day, not contribute a measured zero, and the
// next complete day must close normally.
template <class Lane>
void CheckGap(const char* name, void* address, void (*health)(StorageDayHealth*))
{
    StorageDayHealth before, gap, clean;
    health(&before);
    Tick<Lane>(address, 732);
    health(&gap);
    Tick<Lane>(address, 733);
    health(&clean);
    Check(name, gap.rejectedInvalidSamples == before.rejectedInvalidSamples + 1 &&
          gap.rejectedScanGap == before.rejectedScanGap + 1 && clean.daysComplete == gap.daysComplete + 1);
}

void Storage(Warehouse& house)
{
    StorageLane::Init(g_resourceVector);
    Headers<StorageLane>(house.building, StorageHistoryBeginDispatch,
        [](void* b, void* t) { StorageHistoryObserveBuilding(b, t, 5); }, StorageHistoryEndDispatch);
    auto tick = [&] { Tick<StorageLane>(&house.building); };
    StorageDayHealth before, after;
    StorageHistoryGetDayHealth(&before);
    // The native unit sentinel is enough for counted stock, even without a registry.
    DenySlots("storage_unit_lookup", g_exeBase + g_resourceVector, tick);
    SetVector(&house.building, 0x970, denied, denied + sizeof(Record));
    ExpectFault("storage_record", tick);
    SetVector(&house.building, 0x970, &house.record, &house.record + 1);
    SetVector(&house.record, 0, denied, denied + sizeof(Entry));
    ExpectFault("storage_entry", tick);
    SetVector(&house.record, 0, &house.entry, &house.entry + 1);
    SetVector(&house.record, 0x18, denied, denied + sizeof(Entry));
    ExpectFault("storage_allocation", tick);
    SetVector(&house.record, 0x18, &house.allocation, &house.allocation + 1);
    house.entry.resource = denied;
    ExpectFault("storage_resource", tick);
    house.entry.resource = g_goods[0];
    StorageHistoryGetDayHealth(&after);
    Check("storage_incomplete_scans", before.invalidSamples >= 4 && after.invalidSamples == before.invalidSamples + 4);
    CheckGap<StorageLane>("warehouse_gap", &house.building, StorageHistoryGetDayHealth);
}

void Station(Stop& stop)
{
    StationLane::Init(false, true); // old building-side docked-vehicle path
    Headers<StationLane>(stop.building, StationHistoryBeginDispatch,
        [](void* b, void* t) { StationHistoryObserveBuilding(b, t, 1); }, StationHistoryEndDispatch);
    auto tick = [&] { Tick<StationLane>(&stop.building); };
    StorageDayHealth before, after;
    StationHistoryGetDayHealth(&before);
    At<void*>(&stop.building, 0xBB0) = denied;
    ExpectFault("station_docked_vehicle", tick);
    At<void*>(&stop.building, 0xBB0) = NULL;
    int total, counts[STATION_CATEGORY_COUNT];
    auto probe = [&] { return StationHistoryProbeCounts(&stop.building, &total, counts, NULL); };
    SetVector(&stop.building, 0xBC0, denied, denied + sizeof(void*));
    ExpectFault("station_queue", tick);
    Check("station_probe_bad_queue", !probe());
    stop.SetQueue(2);
    stop.queue[0] = denied;
    ExpectFault("station_person", tick);
    Check("station_probe_skips_bad_person", probe() && total == 2 && counts[STATION_CAT_PASSENGERS] == 1);
    stop.SetQueue(2);
    StationHistoryGetDayHealth(&after);
    Check("station_incomplete_scans", before.invalidSamples >= 4 && after.invalidSamples == before.invalidSamples + 2);
    CheckGap<StationLane>("station_gap", &stop.building, StationHistoryGetDayHealth);
}

void Extraction(Mine& mine)
{
    MineLane::Init(1, g_resourceVector); // force the stock canary on every tick
    Headers<MineLane>(mine.building, MineHistoryBeginDispatch,
        [](void* b, void* t) { MineHistoryObserveBuilding(b, t, 7); }, MineHistoryEndDispatch);
    MineHistoryHealth before, after;
    MineHistoryGetHealth(&before);
    auto tick = [&] { Tick<MineLane>(&mine.building); };
    DenySlots("mine_unit_lookup", g_exeBase + g_resourceVector, tick);
    SetVector(&mine.building, 0x970, denied, denied + sizeof(Record));
    ExpectFault("mine_stock", tick);
    SetVector(&mine.building, 0x970, NULL, NULL);
    Entry* recipe = At<Entry*>(&g_mineType7, 0x8C8);
    SetVector(&g_mineType7, 0x8C8, denied, denied + sizeof(Entry));
    ExpectFault("mine_recipe", tick);
    SetVector(&g_mineType7, 0x8C8, recipe, recipe + 1);
    // Leave identity intact but put both +DDC (rate) and +EA8 (demolished)
    // across the page boundary. Unknown rate is not a measured idle tick.
    BYTE* split = denied - 0xDD8;
    memcpy(split, &mine.building, 0xDD8);
    LONG count = faults;
    Tick<MineLane>(split);
    MineHistoryGetHealth(&after);
    Check("mine_optional_reads", before.rejTypeDesc == 2 && before.rejType == 2 && !after.canaryTripped &&
          after.stockChecks == before.stockChecks + 4 && !after.stockImplausible &&
          after.maxRateUnreadable == before.maxRateUnreadable + 1 && faults >= count + 2 &&
          after.softDemolished == before.softDemolished + 1 && after.invalidSamples > before.invalidSamples &&
          after.rateZero == before.rateZero && after.samples == before.samples + 3);
}

void Heat(HeatPlant& plant)
{
    HeatLane::Init();
    Headers<HeatLane>(plant.building, HeatHistoryBeginDispatch,
        [](void* b, void* t) { HeatHistoryObserveBuilding(b, t, 70, NULL); }, HeatHistoryEndDispatch);
    HeatHistoryHealth before, after;
    HeatHistoryGetHealth(&before);
    auto tick = [&] { Tick<HeatLane>(&plant.building); };
    Entry* recipe = At<Entry*>(&g_heatType, 0x8C8);
    SetVector(&g_heatType, 0x8C8, denied, denied + sizeof(Entry));
    ExpectFault("heat_recipe", tick);
    SetVector(&g_heatType, 0x8C8, recipe, recipe + 1);
    SetVector(&plant.record, 0, denied, denied + sizeof(Entry));
    ExpectFault("heat_entry", tick);
    HeatHistoryGetHealth(&after);
    Check("heat_optional_stock", before.invalidSamples >= 4 && after.invalidSamples == before.invalidSamples + 1 &&
          after.integrated == before.integrated + 1 && !after.canaryTripped);
}

void Water(WaterPlant& works)
{
    WaterLane::Init();
    Headers<WaterLane>(works.building, WaterHistoryBeginDispatch,
        [](void* b, void* t) { WaterHistoryObserveBuilding(b, t, 97); }, WaterHistoryEndDispatch);
    WaterHistoryHealth before, after;
    WaterHistoryGetHealth(&before);
    Tick<WaterLane>(&works.building);
    Entry* recipe = At<Entry*>(&g_waterType, 0x8C8);
    SetVector(&g_waterType, 0x8C8, denied, denied + sizeof(Entry));
    ExpectFault("water_recipe", [&] { Tick<WaterLane>(&works.building); });
    SetVector(&g_waterType, 0x8C8, recipe, recipe + 1);
    Tick<WaterLane>(&works.building, 732);
    Tick<WaterLane>(&works.building, 733);
    WaterHistoryGetHealth(&after);
    static WaterRenderBuilding view;
    auto gap = WaterDay(&works.building, &view, 731);
    bool missing = gap && !gap->rateValid;
    auto clean = WaterDay(&works.building, &view, 732);
    Check("water_gap", before.invalidSamples >= 4 && after.invalidSamples == before.invalidSamples + 1 &&
          missing && clean && clean->rateValid && !clean->partial && view.generation == 1);
}

void Vehicles()
{
    static StationScene scene;
    scene.Begin(2, true);
    auto step = [&] { scene.Step(); };
    // One bus cannot be read; the other boarded three. The missing five are
    // unknown, not gave up. The first bus must resume without bridging the gap.
    scene.stop.SetQueue(20); step();
    scene.registry[0] = denied;
    scene.stop.SetQueue(12); scene.buses[1].SetLoad(3);
    ExpectFault("vehicle_denied", step);
    scene.registry[0] = &scene.buses[0].vehicle;
    scene.buses[0].SetLoad(5); step();
    scene.buses[0].SetLoad(6); scene.stop.SetQueue(11); step();
    long long unknown = StationHistoryUnexplainedLosses();
    Check("vehicle_recovery", FlowIs(scene.End(), 20, 4, 0) && unknown == 5);

    scene.Begin(1, true);
    Bus& bus = scene.buses[0];
    void* vehicle = &bus.vehicle;
    void* station = &scene.stop.building;
    void* slots = g_exeBase + 0xA317E8;
    DenySlots("vehicle_registry_slots", slots, step);
    At<void*>(slots, 0) = denied;
    At<void*>(slots, 8) = denied + sizeof(void*);
    ExpectFault("vehicle_registry_array", step);
    At<void*>(slots, 0) = scene.registry;
    At<void*>(slots, 8) = scene.registry + 1;
    scene.stop.SetQueue(5); step();
    scene.stop.SetQueue(2);
    At<void*>(vehicle, 0x398) = denied;
    ExpectFault("vehicle_parent", step);
    Check("vehicle_parent_gap", StationHistoryUnexplainedLosses() == 3);
    At<void*>(vehicle, 0x398) = NULL;
    SetVector(vehicle, 0x680, denied, denied + sizeof(void*));
    ExpectFault("vehicle_route", step);
    SetVector(vehicle, 0x680, bus.route, bus.route + 2);
    bus.route[0] = denied;
    ExpectFault("vehicle_stop", step);
    static Building badStop;
    At<void*>(&badStop, 0x318) = denied;
    bus.route[0] = &badStop;
    ExpectFault("vehicle_stop_type", step);
    bus.route[0] = station;
    step(); // fresh baseline
    SetVector(vehicle, 0x4A8, denied, denied + sizeof(void*));
    ExpectFault("vehicle_onboard_list", step);
    bus.SetLoad(1);
    bus.onboard[0] = denied;
    ExpectFault("vehicle_passenger", step);
    bus.onboard[0] = &g_person;
    bus.SetLoad(0);
    At<void*>(vehicle, 0x1748) = denied;
    ExpectFault("vehicle_type", step);
    // Type readable but its seat count on the next page.
    At<void*>(vehicle, 0x1748) = denied - 0x8654;
    *(int*)(denied - 4) = 7;
    ExpectFault("vehicle_seats", step);
    static BYTE busType[0x8660];
    At<int>(busType, 0x8650) = 7;
    At<float>(busType, 0x8654) = 10.0f;
    At<void*>(vehicle, 0x1748) = busType;
    bus.SetLoad(2); step();
    bus.SetLoad(1); step();
    double served, alight, seats, adjusted;
    Check("vehicle_optional_reads",
          StationHistoryQueryServedFlow(station, NULL, 0, NULL, &served, &alight) && served == 3 && alight == 2 &&
          StationHistoryQueryBusFill(station, NULL, &seats) && seats == 2 &&
          StationHistoryQueryAdjusted(station, NULL, &adjusted, NULL) && adjusted == 1);
}
} // namespace SamplerFaults

void SampleFaults(Warehouse& house, Stop& stop, Mine& mine, HeatPlant& plant, WaterPlant& works)
{
    using namespace SamplerFaults;
    // The first half is writable for split records. The rest spans even the
    // passenger vehicle descriptor's seat count at +8654.
    BYTE* pages = (BYTE*)VirtualAlloc(NULL, 0x12000, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
    DWORD old;
    if (!pages) { Check("allocate_fault_pages", false); return; }
    denied = pages + 0x9000;
    void* handler = VirtualProtect(pages, 0x9000, PAGE_READWRITE, &old)
        ? AddVectoredExceptionHandler(1, CountFault) : NULL;
    if (!handler) { VirtualFree(pages, 0, MEM_RELEASE); Check("install_fault_counter", false); return; }
    g_testHost.readablePtr = CountProbe;
    probes = 0;
    Storage(house);
    Station(stop);
    Extraction(mine);
    Heat(plant);
    Water(works);
    Check("no_history_queries", probes == 0);
    probes = 0;
    Vehicles();
    Check("no_vehicle_queries", probes == 0);
    Check("only_fixture_reads_faulted", unexpected == 0);
    g_testHost.readablePtr = Readable;
    RemoveVectoredExceptionHandler(handler);
    VirtualFree(pages, 0, MEM_RELEASE);
}
