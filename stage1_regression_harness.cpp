// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// stage1_regression_harness.cpp - the eight Stage 1 bug fixes, and what the review of
// them reproduced, driven outside the game against the real plugin sources.
//
// It includes stats.cpp (the way selftest_harness.cpp does) to reach the factory
// lane, the transaction frame and the context logic, which are all static there, and
// links the real warehouse, station, mine and heat collectors. The game objects below
// use the offsets the plugin ships with, so nothing here configures a layout.
//
// Every claim prints "CHECK name=0|1". test_stage1_regressions.py runs it, and runs
// it again against copies of the sources with one fix backed out at a time, to show
// that each claim can fail.
//
// What this does NOT cover: whether the game really behaves the way the fixtures do.
// That a boarding empties the queue and fills the bus in the same step, or that a new
// republic never reads a save, are assumptions this file shares with the plugin.

#include "stats.cpp" // deliberate: reach its static state and functions

#include <initializer_list>
#include <stdarg.h>
#include <stdio.h>

namespace
{

int g_failures;
char g_logText[1 << 16];
size_t g_logUsed;

void Check(const char* name, bool ok)
{
    printf("CHECK %s=%d\n", name, ok ? 1 : 0);
    fflush(stdout);
    if (!ok) ++g_failures;
}

// --- host ---------------------------------------------------------------------

// Like the loader's, which calls zero bytes at a non-null address readable: an empty
// queue keeps its allocation.
int Readable(const void* pointer, size_t)
{ return pointer ? 1 : 0; }
long Filter(const char*, void*) { return EXCEPTION_EXECUTE_HANDLER; }
void Log(const char* format, ...)
{
    char line[2048];
    va_list arguments;
    va_start(arguments, format);
    int length = _vsnprintf_s(line, sizeof(line), _TRUNCATE, format, arguments);
    va_end(arguments);
    if (length < 0) length = (int)strlen(line);
    if (g_logUsed + (size_t)length + 2 >= sizeof(g_logText)) g_logUsed = 0;
    memcpy(g_logText + g_logUsed, line, (size_t)length);
    g_logUsed += (size_t)length;
    g_logText[g_logUsed++] = '\n';
    g_logText[g_logUsed] = 0;
}
int ConfigInt(const char*, const char*, const char*, int fallback) { return fallback; }
int ConfigString(const char*, const char*, const char*, char* out, int size, const char* fallback)
{
    strncpy_s(out, (size_t)size, fallback ? fallback : "", _TRUNCATE);
    return (int)strlen(out);
}
void ClearLog() { g_logUsed = 0; g_logText[0] = 0; }
bool Logged(const char* text) { return strstr(g_logText, text) != NULL; }

TsmHost g_testHost;
const char* g_root;

// --- game objects ---------------------------------------------------------------

template <typename T> T& At(void* object, size_t offset)
{
    return *(T*)((unsigned char*)object + offset);
}

struct TypeDesc { unsigned char bytes[0xE98]; };
struct Building { unsigned char bytes[0x1400]; };
struct Vehicle { unsigned char bytes[0x1C30]; };
struct Person { unsigned char bytes[0x800]; };
struct Entry { void* resource; float a, b; };
struct Record { unsigned char bytes[0xE0]; };

unsigned char g_goods[4][0x380];

void SetVector(void* object, size_t offset, void* begin, void* end)
{
    At<void*>(object, offset) = begin;
    At<void*>(object, offset + 8) = end;
    At<void*>(object, offset + 16) = end;
}

void InitGood(int index, const char* name, int unit)
{
    memset(g_goods[index], 0, sizeof(g_goods[index]));
    strcpy_s((char*)g_goods[index], 64, name);
    At<int>(g_goods[index], 0x44) = unit;
    At<float>(g_goods[index], 0xCC + 0x20) = 1.0f; // storage kind 1
}

void InitType(TypeDesc* type, const char* name, int primary)
{
    memset(type, 0, sizeof(*type));
    strcpy_s((char*)type, 64, name);
    At<int>(type, 0x368) = primary;
}

void InitBuilding(Building* building, TypeDesc* type, int serial, float x, float z)
{
    memset(building, 0, sizeof(*building));
    At<int>(building, 0x0) = serial;
    At<void*>(building, 0x318) = type;
    At<float>(building, 0x3A0) = x;
    At<float>(building, 0x3A8) = z;
    At<float>(building, 0x604) = 1.0f;
}

struct Warehouse
{
    Building building;
    Entry entry, allocation;
    Record record;
    void Init(TypeDesc* type, int serial, float x, float stock)
    {
        InitBuilding(&building, type, serial, x, 5.0f);
        entry.resource = allocation.resource = g_goods[0];
        entry.a = stock; entry.b = 0.0f;
        allocation.a = 1.0f; allocation.b = 0.0f;
        memset(&record, 0, sizeof(record));
        SetVector(&record, 0x00, &entry, &entry + 1);
        SetVector(&record, 0x18, &allocation, &allocation + 1);
        At<float>(&record, 0x8C) = 1000.0f;
        At<int>(&record, 0x90) = 1;
        SetVector(&building, 0x970, &record, &record + 1);
    }
};

struct Stop
{
    Building building;
    void* queue[64];
    void Init(TypeDesc* type, int serial, float x)
    {
        InitBuilding(&building, type, serial, x, 9.0f);
        SetQueue(0);
    }
    void SetQueue(int count);
    int Queue()
    { return (int)((At<char*>(&building, 0xBC8) - At<char*>(&building, 0xBC0)) / 8); }
};
Person g_person;
void Stop::SetQueue(int count)
{
    for (int i = 0; i < 64; ++i) queue[i] = &g_person;
    At<void*>(&building, 0xBC0) = queue;
    At<void*>(&building, 0xBC8) = queue + count;
}

// --- the lists of the dashboard ----------------------------------------------------
// Whatever a panel is given of a building, the list of all of them has to have as well.
int g_listed, g_unlisted;
template <typename Building> void Listed(int (*at)(int, Building*, int), void* building, const Building* panel)
{
    static Building found;
    int index = 0, answer = 0;
    while ((answer = at(index, &found, 0)) == 1 && found.building != building) ++index;
    ++g_listed;
    if (answer == 1 && memcmp(&found, panel, sizeof(found)) == 0 && at(index, &found, 8) == 1)
    {
        const int days = panel->dayCount < 8 ? panel->dayCount : 8;
        if (found.building == building && found.dayCount == days && !found.span.count &&
            !memcmp(found.days, panel->days + (panel->dayCount - days), days * sizeof(*found.days))) return;
    }
    if (!g_unlisted++) printf("  %s is not in its list as it is on its panel\n", panel->displayId);
}
void StationListed(void* building, const StorageRenderBuilding* panel)
{
    static StationRecentBuilding found;
    int index = 0, answer = 0;
    while (((answer = StationHistoryCopyRecent(index, &found)) == 1 || answer == 2) && found.building != building) ++index;
    ++g_listed;
    const int kept = panel->dayCount < STATION_RECENT_DAYS ? panel->dayCount : STATION_RECENT_DAYS;
    bool same = answer == 1 && found.dayCount == kept && strcmp(found.displayId, panel->displayId) == 0 &&
                strcmp(found.definition, panel->definition) == 0 && found.loadState == panel->loadState;
    for (int i = 0; same && i < kept; ++i)
    {
        const StorageRenderDay* day = &panel->days[panel->dayCount - kept + i];
        float served = -1.0f, gaveUp = -1.0f;
        for (int slot = 0; slot < panel->resourceCount; ++slot)
        {
            if (!day->values[slot].present) continue;
            if (strcmp(panel->resources[slot].name, "served") == 0) served = (float)day->values[slot].quantity;
            if (strcmp(panel->resources[slot].name, "gave_up") == 0) gaveUp = (float)day->values[slot].quantity;
        }
        same = found.days[i].year == day->year && found.days[i].day == day->day && found.days[i].served == served &&
               found.days[i].gaveUp == gaveUp;
    }
    if (!same && !g_unlisted++) printf("  %s is not in its list as it is on its panel\n", panel->displayId);
}

// --- driving one lane ------------------------------------------------------------

TypeDesc g_warehouseType, g_stopType, g_mineType7, g_heatType;
long long g_tick = 1000;

template <typename Context>
Context MakeContext(long long load, const char* folder, const char* epoch, int ordinal,
                    double weight)
{
    Context context = {};
    context.loadState = load;
    context.observationTick = ++g_tick;
    context.contextSettled = 1;
    context.year = ordinal / 365;
    context.day = ordinal % 365;
    context.elapsedWeight = weight;
    strcpy_s(context.folder, sizeof(context.folder), folder);
    strcpy_s(context.epoch, sizeof(context.epoch), epoch);
    return context;
}

struct StorageLane
{
    static const char* Name() { return "storage"; }
    static bool Init(unsigned registry = 0)
    {
        StorageHistoryConfig config = {};
        config.enabled = 1;
        config.exeBase = g_exeBase;
        config.resourceStride = 0x380;
        config.resourceVectorRva = registry;
        config.buildingTypeDescOffset = 0x318;
        config.typeDescTypeOffset = 0x368;
        config.buildingDefinitionOffset = 0x4;
        config.positionXOffset = 0x3A0;
        config.positionZOffset = 0x3A8;
        config.completionOffset = 0x604;
        config.demolishedOffset = 0xEA8;
        config.storageVectorOffset = 0x970;
        return StorageHistoryInit(H, &config);
    }
    static void Tick(long long load, const char* folder, const char* epoch, int ordinal,
                     void* const* buildings, int count, double weight = 0.25)
    {
        StorageDispatchContext context =
            MakeContext<StorageDispatchContext>(load, folder, epoch, ordinal, weight);
        StorageHistoryBeginDispatch(&context);
        for (int i = 0; i < count; ++i)
            StorageHistoryObserveBuilding(buildings[i], At<void*>(buildings[i], 0x318), 5);
        StorageHistoryEndDispatch();
    }
    static void Pump() { StorageHistoryReporterPump(); }
    static bool Associate(const char* source, const char* destination, long long state)
    { return StorageHistoryAssociateSave(source, destination, state); }
    static bool Copy(void* building, StorageRenderBuilding* out)
    { return StorageHistoryCopyBuildingForPointer(building, out); }
};

struct StationLane
{
    static const char* Name() { return "station"; }
    static bool Init(bool flow = false, bool docked = false)
    {
        StationHistoryConfig config = {};
        config.enabled = 1;
        config.exeBase = g_exeBase;
        config.buildingTypeDescOffset = 0x318;
        config.typeDescTypeOffset = 0x368;
        config.typeDescSubtypeOffset = 0x36C;
        config.buildingDefinitionOffset = 0x4;
        config.positionXOffset = 0x3A0;
        config.positionZOffset = 0x3A8;
        config.completionOffset = 0x604;
        config.demolishedOffset = 0xEA8;
        config.waitingVectorOffset = 0xBC0;
        config.personTouristOffset = 0x71C;
        config.personStudentOffset = 0xC8;
        config.personWorkerFlagOffset = 0x748;
        config.personTripMetricOffset = 0x90;
        config.personTripRefineOffset = 0xA8;
        config.flowEnabled = flow || docked;
        config.servedFlowEnabled = flow;
        config.adjustedWorkersEnabled = config.busFillEnabled = config.carriedThroughEnabled = flow;
        config.dockedVehicleOffset = 0xBB0;
        config.vehicleStationBackptrOffset = 0xC80;
        config.vehiclePhaseOffset = 0x594;
        config.vehicleLoadBeginOffset = 0x4A8;
        config.vehicleLoadEndOffset = 0x4B0;
        return StationHistoryInit(H, &config);
    }
    static void Tick(long long load, const char* folder, const char* epoch, int ordinal,
                     void* const* buildings, int count, double weight = 0.25)
    {
        StationDispatchContext context =
            MakeContext<StationDispatchContext>(load, folder, epoch, ordinal, weight);
        StationHistoryBeginDispatch(&context);
        for (int i = 0; i < count; ++i)
            StationHistoryObserveBuilding(buildings[i], At<void*>(buildings[i], 0x318), 1);
        StationHistoryEndDispatch();
    }
    static void Pump() { StationHistoryReporterPump(); }
    static bool Associate(const char* source, const char* destination, long long state)
    { return StationHistoryAssociateSave(source, destination, state); }
    static bool Copy(void* building, StorageRenderBuilding* out)
    {
        if (!StationHistoryCopyBuildingForPointer(building, out)) return false;
        StationListed(building, out);
        return true;
    }
};

struct Mine
{
    Building building;
    void Init(int serial, float x)
    {
        InitBuilding(&building, &g_mineType7, serial, x, 13.0f);
        At<float>(&building, 0xDDC) = 60.0f;
    }
};

struct MineLane
{
    static const char* Name() { return "mine"; }
    static bool Init(unsigned stockEvery = 0, unsigned registry = 0)
    {
        MineHistoryConfig config = {};
        config.enabled = 1;
        config.mineType = 7;
        config.depositMask = MINE_DEPOSIT_MASK_ORE_GRAVEL;
        config.buildingTypeDescOffset = 0x318;
        config.typeDescTypeOffset = 0x368;
        config.buildingDefinitionOffset = 0x4;
        config.positionXOffset = 0x3A0;
        config.positionZOffset = 0x3A8;
        config.completionOffset = 0x604;
        config.demolishedOffset = 0xEA8;
        config.depositTypeOffset = 0x370;
        config.rateOffset = 0xDDC;
        config.productionRecipesOffset = 0x8C8;
        config.recipeEntrySize = 0x10;
        config.exeBase = g_exeBase;
        config.stockCanaryEveryTicks = stockEvery;
        config.resourceVectorRva = registry;
        config.resourceStride = 0x380;
        config.storageVectorOffset = 0x970;
        config.storageRecordStride = sizeof(Record);
        config.storageCapacityOffset = 0x8C;
        config.storageEntryStride = sizeof(Entry);
        config.storageRecordCap = 16;
        return MineHistoryInit(H, &config);
    }
    static void Tick(long long load, const char* folder, const char* epoch, int ordinal,
                     void* const* buildings, int count, double weight = 0.25)
    {
        MineDispatchContext context =
            MakeContext<MineDispatchContext>(load, folder, epoch, ordinal, weight);
        MineHistoryBeginDispatch(&context);
        for (int i = 0; i < count; ++i)
            MineHistoryObserveBuilding(buildings[i], At<void*>(buildings[i], 0x318), 7);
        MineHistoryEndDispatch();
    }
    static void Pump() { MineHistoryReporterPump(); }
    static bool Associate(const char* source, const char* destination, long long state)
    { return MineHistoryAssociateSave(source, destination, state); }
    static bool Copy(void* building, MineRenderBuilding* out)
    {
        if (!MineHistoryCopyBuildingForPointer(building, out)) return false;
        Listed(MineHistoryCopyBuildingAt, building, out);
        return true;
    }
};

struct HeatPlant
{
    Building building;
    Entry fuel;
    Record record;
    void* workers[3];
    void Init(int serial, float x)
    {
        InitBuilding(&building, &g_heatType, serial, x, 21.0f);
        At<int>(&building, 0xDEC) = -1; // use the type maximum
        At<float>(&building, 0xDDC) = 0.75f;
        for (int i = 0; i < 3; ++i) workers[i] = &g_person;
        SetVector(&building, 0xBC0, workers, workers + 3);
        fuel.resource = g_goods[2]; fuel.a = 12.0f; fuel.b = 0.0f;
        memset(&record, 0, sizeof(record));
        SetVector(&record, 0, &fuel, &fuel + 1);
        At<float>(&record, 0x8C) = 20.0f;
        At<int>(&record, 0x90) = 1;
        SetVector(&building, 0x970, &record, &record + 1);
    }
};

struct HeatLane
{
    static const char* Name() { return "heat"; }
    static bool Init()
    {
        HeatHistoryConfig config = {};
        config.enabled = 1;
        config.heatPlantType = 70;
        config.buildingTypeDescOffset = 0x318;
        config.typeDescTypeOffset = 0x368;
        config.positionXOffset = 0x3A0;
        config.positionZOffset = 0x3A8;
        config.completionOffset = 0x604;
        config.factorOffset = 0xDDC;
        config.workersBeginOffset = 0xBC0;
        config.workersEndOffset = 0xBC8;
        config.workersMaxOffset = 0xA1C;
        config.workersCountCap = 64;
        config.consumptionRecipesOffset = 0x898;
        config.productionRecipesOffset = 0x8C8;
        config.recipeEntrySize = 0x10;
        config.recipeCountCap = 16;
        config.storageVectorOffset = 0x970;
        config.storageRecordStride = 0xE0;
        config.storageKindOffset = 0x90;
        config.storageCapacityOffset = 0x8C;
        config.storageEntryStride = 0x10;
        config.storageRecordCap = 16;
        config.storageEntryCap = 64;
        config.storageTotalEntryCap = 128;
        config.heatStorageKind = 14;
        config.heatGJDisplayFactor = 0.02;
        if (!HeatHistoryInit(H, &config)) return false;
        HeatHistorySetTransactionHookInstalled(1);
        return true;
    }
    static void TickWith(long long load, const char* folder, const char* epoch, int ordinal,
                         void* building, const HeatAcceptedSample* accepted, double weight = 0.25)
    {
        HeatDispatchContext context =
            MakeContext<HeatDispatchContext>(load, folder, epoch, ordinal, weight);
        HeatHistoryBeginDispatch(&context);
        if (building)
            HeatHistoryObserveBuilding(building, At<void*>(building, 0x318), 70, accepted);
        HeatHistoryEndDispatch();
    }
    static void Tick(long long load, const char* folder, const char* epoch, int ordinal,
                     void* const* buildings, int count, double weight = 0.25)
    {
        HeatAcceptedSample accepted = {};
        accepted.hookInstalled = accepted.observed = accepted.complete = 1;
        accepted.applyCount = accepted.frameRecordFound = accepted.totalApplyCount = 1;
        accepted.resourceCount = 2;
        accepted.resources[0].resource = g_goods[1];
        accepted.resources[0].produced = 1000.0;
        accepted.resources[1].resource = g_goods[2];
        accepted.resources[1].consumed = 2.0;
        TickWith(load, folder, epoch, ordinal, count ? buildings[0] : NULL, &accepted, weight);
    }
    static void Pump() { HeatHistoryReporterPump(); }
    static bool Associate(const char* source, const char* destination, long long state)
    { return HeatHistoryAssociateSave(source, destination, state); }
    static bool Copy(void* building, HeatRenderBuilding* out)
    {
        if (!HeatHistoryCopyBuildingForPointer(building, out)) return false;
        Listed(HeatHistoryCopyBuildingAt, building, out);
        return true;
    }
};

// Treatment plants. The two goods stand for registry slots 48 and 49.
unsigned char g_waterGoods[2][0x380];
TypeDesc g_waterType, g_sewageType;

struct WaterPlant
{
    Building building;
    void* workers[3];
    void Init(int serial, float x, TypeDesc* type = &g_waterType)
    {
        InitBuilding(&building, type, serial, x, 33.0f);
        At<int>(&building, 0xDEC) = -1; // use the type maximum
        for (int i = 0; i < 3; ++i) workers[i] = &g_person;
        SetVector(&building, 0xBC0, workers, workers + 3);
        At<float>(&building, 0xDDC) = 0.5f;
        At<float>(&building, 0x1310) = 12.5f;
    }
};

void InitWaterTypes()
{
    strcpy_s((char*)g_waterGoods[0], 64, "water");
    strcpy_s((char*)g_waterGoods[1], 64, "usagewater");
    // As the game's own definitions have it: both take used water in and put water out.
    static Entry in = { g_waterGoods[1], 2.6f, 0.0f }, out = { g_waterGoods[0], 24.0f, 0.0f };
    TypeDesc* types[2] = { &g_waterType, &g_sewageType };
    InitType(&g_waterType, "water_treatment_small", 97);
    InitType(&g_sewageType, "sewage_treatment_small", 98);
    for (int i = 0; i < 2; ++i)
    {
        SetVector(types[i], 0x898, &in, &in + 1);
        SetVector(types[i], 0x8C8, &out, &out + 1);
        At<int>(types[i], 0xA1C) = 5;
    }
}

struct WaterLane
{
    static const char* Name() { return "water"; }
    static bool Init()
    {
        WaterHistoryConfig config = {};
        config.enabled = 1;
        config.buildingTypeDescOffset = 0x318;
        config.typeDescTypeOffset = 0x368;
        config.positionXOffset = 0x3A0;
        config.positionZOffset = 0x3A8;
        config.completionOffset = 0x604;
        config.demolishedOffset = WATER_DEMOLISHED_OFFSET;
        config.processingRateOffset = WATER_PROCESSING_RATE_OFFSET;
        config.productivityOffset = 0xDDC;
        config.workersBeginOffset = 0xBC0;
        config.workersEndOffset = 0xBC8;
        config.workersNeededOffset = 0xA1C;
        config.consumptionRecipesOffset = 0x898;
        config.productionRecipesOffset = 0x8C8;
        config.recipeEntrySize = 0x10;
        if (!WaterHistoryInit(H, &config)) return false;
        WaterHistorySetNativeDescriptors(g_waterGoods[0], g_waterGoods[1]);
        return true;
    }
    static void Tick(long long load, const char* folder, const char* epoch, int ordinal,
                     void* const* buildings, int count, double weight = 0.25)
    {
        WaterDispatchContext context =
            MakeContext<WaterDispatchContext>(load, folder, epoch, ordinal, weight);
        WaterHistoryBeginDispatch(&context);
        for (int i = 0; i < count; ++i)
        {
            void* type = At<void*>(buildings[i], 0x318);
            int primary = At<int>(type, 0x368);
            if (primary == 97 || primary == 98) WaterHistoryObserveBuilding(buildings[i], type, primary);
            else WaterHistoryObserveBuildingTypeChange(buildings[i], primary);
        }
        WaterHistoryEndDispatch();
    }
    static void Pump() { WaterHistoryReporterPump(); }
    static bool Associate(const char* source, const char* destination, long long state)
    { return WaterHistoryAssociateSave(source, destination, state); }
    static bool Copy(void* building, WaterRenderBuilding* out)
    {
        if (!WaterHistoryCopyBuildingForPointer(building, out)) return false;
        Listed(WaterHistoryCopyBuildingAt, building, out);
        return true;
    }
};

// A load, as a lane sees one: the context arrives, the reporter seeds, collection opens.
template <typename Lane>
void Open(long long load, const char* folder, const char* epoch, int ordinal,
          void* const* buildings, int count)
{
    Lane::Tick(load, folder, epoch, ordinal, buildings, count);
    for (int i = 0; i < 4; ++i) Lane::Pump(); // enough budget for both passes
    Lane::Tick(load, folder, epoch, ordinal, buildings, count);
}

template <typename Lane>
void PlayDays(long long load, const char* folder, const char* epoch, int first, int last,
              void* const* buildings, int count)
{
    for (int day = first; day <= last; ++day)
    {
        for (int tick = 0; tick < 4; ++tick)
            Lane::Tick(load, folder, epoch, day, buildings, count);
        Lane::Pump();
    }
}

// --- files ------------------------------------------------------------------------

void LanePath(char* out, size_t capacity, const char* folder, const char* lane, const char* leaf)
{
    _snprintf_s(out, capacity, _TRUNCATE, "%s\\stats\\%s\\%s\\%s", g_root, folder, lane, leaf);
}

bool SetFileAge(const char* path, unsigned long long fileTime)
{
    HANDLE file = CreateFileA(path, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    FILETIME time = { (DWORD)fileTime, (DWORD)(fileTime >> 32) };
    bool ok = SetFileTime(file, NULL, NULL, &time) != 0;
    CloseHandle(file);
    return ok;
}

bool ReadAll(const char* path, char* out, size_t capacity, size_t* length)
{
    FILE* file = NULL;
    if (fopen_s(&file, path, "rb") != 0 || !file) return false;
    *length = fread(out, 1, capacity, file);
    fclose(file);
    return true;
}

bool WriteAll(const char* path, const char* bytes, size_t length)
{
    FILE* file = NULL;
    if (fopen_s(&file, path, "wb") != 0 || !file) return false;
    bool ok = fwrite(bytes, 1, length, file) == length;
    fclose(file);
    return ok;
}

int CountFiles(const char* pattern)
{
    WIN32_FIND_DATAA found = {};
    HANDLE search = FindFirstFileA(pattern, &found);
    if (search == INVALID_HANDLE_VALUE) return 0;
    int count = 0;
    do ++count; while (FindNextFileA(search, &found));
    FindClose(search);
    return count;
}

// --- bugs 1 and 2: every session, in the right order, whatever the file times say ---

StorageRenderBuilding g_view;

void SpanOf(const StorageRenderBuilding& view, long long* first, long long* last, int* days)
{
    *first = view.durableStartOrdinal; *last = view.durableEndOrdinal; *days = 0;
    for (int i = 0; i < view.spanCount; ++i) *days += view.span[i].observedDays;
}
void SpanOf(const MineRenderBuilding& view, long long* first, long long* last, int* days)
{
    *first = view.span.durableStartOrdinal; *last = view.span.durableEndOrdinal; *days = 0;
    for (int i = 0; i < view.span.count; ++i) *days += view.span.buckets[i].observations;
}
void SpanOf(const HeatRenderBuilding& view, long long* first, long long* last, int* days)
{
    *first = view.span.durableStartOrdinal; *last = view.span.durableEndOrdinal; *days = 0;
    for (int i = 0; i < view.span.count; ++i) *days += view.span.buckets[i].values[0].observations;
}

void SpanOf(const WaterRenderBuilding& view, long long* first, long long* last, int* days)
{
    *first = view.span.durableStartOrdinal; *last = view.span.durableEndOrdinal; *days = 0;
    int observed = 0;
    for (int i = 0; i < view.span.count; ++i)
        if (WaterSpanValue(&view.span.buckets[i], WATER_METRIC_RATE, NULL, NULL, &observed))
            *days += observed;
}

// Three sessions of forty days each, one of them with the old epoch format, their file
// times written in the reverse of play order. The fourth load must see all of them.
template <typename Lane, typename View>
void MultiSession(void* building)
{
    static View view;
    static const char* const epochs[4] = {
        "0000AAAA-00000001-1", "0000AAAA-00000002-1",
        "20261224T100000000Z-00000001-00000001-1", "20261225T100000000Z-00000001-00000001-1"
    };
    char name[64], path[512];
    bool aged = true;
    for (int session = 0; session < 4; ++session)
    {
        Lane::Init();
        int first = 730 + session * 40;
        void* buildings[1] = { building };
        Open<Lane>(session + 1, "Town", epochs[session], first, buildings, 1);
        if (session == 3) break;
        PlayDays<Lane>(session + 1, "Town", epochs[session], first, first + 40, buildings, 1);
        char leaf[96];
        _snprintf_s(leaf, sizeof(leaf), _TRUNCATE, "%s.jsonl", epochs[session]);
        LanePath(path, sizeof(path), "Town", Lane::Name(), leaf);
        aged = SetFileAge(path, 133000000000000000ULL - (unsigned long long)session * 10000000ULL)
               && aged;
    }
    memset(&view, 0, sizeof(view));
    long long first = 0, last = 0;
    int days = 0;
    bool copied = Lane::Copy(building, &view);
    if (copied) SpanOf(view, &first, &last, &days);
    printf("  %s: copied=%d first=%lld last=%lld days=%d tail=%d\n", Lane::Name(), copied,
           first, last, days, view.dayCount);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "multi_session_%s", Lane::Name());
    // Heat keeps only whole days, so each of its sessions is short its first. The daily tail
    // has to hold two whole months, or "Last month" is answered from bins.
    Check(name, aged && copied && first <= 731 && last == 849 && days >= 117 && days <= 120 &&
                view.dayCount >= 62);
}

void SourceOrder()
{
    // The factory reader ranks its own file list. Two sessions overlap on day 5, and the
    // one played later has the older file time: day 5 must come from it, once.
    char directory[512], path[640];
    _snprintf_s(directory, sizeof(directory), _TRUNCATE, "%s\\stats", g_root);
    CreateDirectoryA(directory, NULL);
    _snprintf_s(directory, sizeof(directory), _TRUNCATE, "%s\\stats\\Factory", g_root);
    CreateDirectoryA(directory, NULL);
    const char* row = "{\"epoch\":\"%s\",\"y\":2,\"d\":%d,\"id\":\"F0001\",\"gen\":1,"
        "\"def\":\"mill\",\"out\":{\"steel\":%d},\"in\":{},\"workers\":1,\"workers_needed\":1,"
        "\"factor\":1,\"completion\":1,\"ticks\":1,\"partial\":false}\n";
    for (int session = 0; session < 2; ++session)
    {
        const char* epoch = session ? "0000BBBB-00000001-1" : "0000CCCC-00000001-1";
        char text[8192];
        size_t used = 0;
        for (int day = session ? 5 : 1; day <= (session ? 9 : 5); ++day)
            used += (size_t)_snprintf_s(text + used, sizeof(text) - used, _TRUNCATE, row, epoch,
                                        day, session ? 200 + day : 100 + day);
        _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\%s.jsonl", directory, epoch);
        WriteAll(path, text, used);
        SetFileAge(path, 133000000000000000ULL - (unsigned long long)session * 10000000ULL);
    }
    static M1HistoryReader reader;
    static M1HistoryRequest request;
    strcpy_s(request.folder, sizeof(request.folder), "Factory");
    request.cutoffYear = 3;
    request.render.startOrdinal = request.render.endOrdinal = -1;
    StatsRenderFactoryRef* factory = &request.render.factory;
    factory->logicalId = factory->generation = 1;
    factory->outputCount = 1;
    factory->outputs[0].resourceKey = M1HistoryEpochHash("steel");
    M1HistoryStartReader(&reader, &request);
    char line[4096];
    for (int phase = 0; phase < 2; ++phase)
    {
        for (reader.fileIndex = 0; reader.fileIndex < reader.fileCount; ++reader.fileIndex)
        {
            FILE* file = NULL;
            fopen_s(&file, reader.paths[reader.fileIndex], "rb");
            for (int number = 1; file && fgets(line, sizeof(line), file); ++number)
                M1HistoryParseLine(&reader, line, reader.epochs[reader.fileIndex], number);
            if (file) fclose(file);
        }
        if (!phase) M1HistoryBeginAggregation(&reader);
    }
    bool values = reader.factories[0].count == 9;
    for (int i = 0; values && i < 9; ++i)
        values = reader.factories[0].days[i].frame.outputs[0].quantity ==
                 (float)(i < 4 ? 101 + i : 201 + i);
    Check("source_order_factory_ignores_file_times", reader.fileCount == 2 && values);
    M1HistoryCloseReader(&reader);
}

// The reader's multi-day frames: how often each input was short, and on how many days each
// figure was measured.
void FactoryFrameCounts()
{
    static M1HistoryReader reader;
    M1HistoryTestRange(&reader, 0, 199); // frames of four days
    StatsRenderFactoryRef* factory = &reader.factories[0].factory;
    factory->inputCount = 2;
    factory->inputs[0].nominalRate = factory->inputs[1].nominalRate = 10.0f;
    // Days 0 to 3: iron short, iron short, coal short, both.
    static const float iron[4] = { 0.0f, 0.0f, 50.0f, 0.0f }, coal[4] = { 50.0f, 50.0f, 0.0f, 0.0f };
    for (int day = 0; day < 8; ++day)
    {
        StatsRenderDailyFrame frame;
        M1HistoryTestFrame(&frame, day, false, 0.0f);
        frame.factor = 1.0f;
        if (day < 4 || day == 5) // of the second four, one has a stock reading
        {
            frame.stockInputCount = 2;
            frame.stockInputs[1].descriptorSlot = 1;
            frame.stockInputs[0].quantity = day < 4 ? iron[day] : 50.0f;
            frame.stockInputs[1].quantity = day < 4 ? coal[day] : 50.0f;
        }
        M1HistoryConsiderFrame(&reader, &frame, false);
    }
    bool frames = reader.bucketWidth == 4 && reader.factories[0].count == 2;
    for (int i = 0; i < 2; ++i) M1HistoryFinalizeFrame(&reader.factories[0], i);
    const StatsRenderDailyFrame* one = &reader.factories[0].days[0].frame;
    const StatsRenderDailyFrame* two = &reader.factories[0].days[1].frame;
    Check("factory_frames_count_each_short_input", frames && one->observedDays == 4 &&
          one->limitDays[FACTORY_LIMIT_INPUT_SHORT] == 4 && one->inputShortDays[0] == 3 &&
          one->inputShortDays[1] == 2 && two->limitDays[FACTORY_LIMIT_INPUT_SHORT] == 0);
    Check("factory_frames_know_the_days_of_each_metric", frames && two->observedDays == 4 &&
          two->stockInputCount == 2 && two->stockInputs[0].observedDays == 1 &&
          two->stockInputs[0].quantity == 50.0f && one->stockInputs[0].observedDays == 4);
}

void BadLineCostsOnlyItself()
{
    static Warehouse house;
    house.Init(&g_warehouseType, 9, 77.0f, 40.0f);
    void* buildings[1] = { &house.building };
    StorageLane::Init();
    Open<StorageLane>(1, "BadLine", "0000DDDD-00000001-1", 730, buildings, 1);
    PlayDays<StorageLane>(1, "BadLine", "0000DDDD-00000001-1", 730, 740, buildings, 1);
    // A blank line and a torn one, ahead of the good rows in the oldest file.
    char path[512];
    static char text[1 << 16], damaged[1 << 16];
    size_t length = 0;
    LanePath(path, sizeof(path), "BadLine", "storage", "0000DDDD-00000001-1.jsonl");
    ReadAll(path, text, sizeof(text), &length);
    int prefix = sprintf_s(damaged, sizeof(damaged), "\r\n\n{\"schema\":1,\"kind\":\"sto\n");
    memcpy(damaged + prefix, text, length);
    WriteAll(path, damaged, length + (size_t)prefix);
    StorageLane::Init();
    Open<StorageLane>(2, "BadLine", "0000DDDD-00000002-1", 741, buildings, 1);
    PlayDays<StorageLane>(2, "BadLine", "0000DDDD-00000002-1", 741, 745, buildings, 1);
    StorageLane::Init();
    Open<StorageLane>(3, "BadLine", "0000DDDD-00000003-1", 746, buildings, 1);
    memset(&g_view, 0, sizeof(g_view));
    long long first = 0, last = 0;
    int days = 0;
    if (StorageLane::Copy(&house.building, &g_view)) SpanOf(g_view, &first, &last, &days);
    Check("bad_line_costs_only_itself", first == 730 && last == 744 && days == 14);
}

// --- bug 3: caps --------------------------------------------------------------------

const char* const CAP_EPOCH = "20261222T000000000Z-00000001-00000001-1";

int CompleteDays(const StorageRenderBuilding& view)
{
    int complete = 0;
    for (int i = 0; i < view.dayCount; ++i)
        complete += view.days[i].complete && view.days[i].values[0].present;
    return complete;
}
int CompleteDays(const MineRenderBuilding& view)
{
    int complete = 0;
    for (int i = 0; i < view.dayCount; ++i) complete += view.days[i].extractedValid;
    return complete;
}
int CompleteDays(const WaterRenderBuilding& view)
{
    int complete = 0;
    for (int i = 0; i < view.dayCount; ++i) complete += view.days[i].rateValid;
    return complete;
}

template <typename Lane, typename View, typename Fixture>
void OverCap(Fixture* fixtures, int total, int cap, int wholeDays = 5)
{
    static View view;
    static void* buildings[512];
    static void* reversed[512];
    char name[96];
    for (int i = 0; i < total; ++i) buildings[i] = &fixtures[i].building;
    for (int i = 0; i < total; ++i) reversed[i] = buildings[total - 1 - i];
    Lane::Init();
    ClearLog();
    Open<Lane>(1, "Metropolis", CAP_EPOCH, 730, buildings, total);
    PlayDays<Lane>(1, "Metropolis", CAP_EPOCH, 730, 732, buildings, total);
    // The game reorders its list when something is demolished. The tracked ones are now
    // the last to be walked, well past the cap.
    PlayDays<Lane>(1, "Metropolis", CAP_EPOCH, 733, 735, reversed, total);
    int tracked = 0, whole = 0;
    for (int i = 0; i < total; ++i)
        if (Lane::Copy(buildings[i], &view))
        {
            ++tracked;
            if (view.dayCount == 5 && CompleteDays(view) == wholeDays) ++whole;
        }
    printf("  %s: tracked=%d whole=%d of %d\n", Lane::Name(), tracked, whole, total);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "over_cap_%s_keeps_every_tracked", Lane::Name());
    Check(name, tracked == cap && whole == cap);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "over_cap_%s_is_reported", Lane::Name());
    Check(name, Logged("is not being tracked"));

    // Demolish as many as were turned away. They stay in the list, flagged, as the game
    // leaves them; the ones that never had room must now get it.
    int freed = total - cap;
    for (int i = 0; i < freed; ++i) At<unsigned char>(buildings[i], 0xEA8) = 1;
    PlayDays<Lane>(1, "Metropolis", CAP_EPOCH, 736, 738, buildings, total);
    int newcomers = 0;
    for (int i = cap; i < total; ++i)
        if (Lane::Copy(buildings[i], &view) && CompleteDays(view) > 0) ++newcomers;
    _snprintf_s(name, sizeof(name), _TRUNCATE, "demolished_%s_give_up_their_slots", Lane::Name());
    Check(name, newcomers == freed);
    // The table on disk has to follow, or the next load brings the dead ones back.
    Lane::Init();
    Open<Lane>(2, "Metropolis", "20261223T000000000Z-00000001-00000001-1", 739,
               buildings + freed, cap);
    int restored = 0;
    for (int i = freed; i < total; ++i)
        if (Lane::Copy(buildings[i], &view) && CompleteDays(view) > 0) ++restored;
    _snprintf_s(name, sizeof(name), _TRUNCATE, "reclaimed_%s_survive_a_reload", Lane::Name());
    Check(name, restored == cap);
    for (int i = 0; i < freed; ++i) At<unsigned char>(buildings[i], 0xEA8) = 0;
}

void DemolitionChurn()
{
    // Never more than one warehouse standing, but four hundred over time, each removed
    // from the list outright.
    static Warehouse houses[400];
    StorageLane::Init();
    const char* epoch = "20261222T000000000Z-00000002-00000001-1";
    void* first[1] = { &houses[0].building };
    for (int i = 0; i < 400; ++i) houses[i].Init(&g_warehouseType, i, 10000.0f + i * 8.0f, 5.0f);
    Open<StorageLane>(1, "Churn", epoch, 730, first, 1);
    int day = 730;
    bool tracked = true;
    for (int i = 0; i < 400; ++i)
    {
        void* one[1] = { &houses[i].building };
        for (int tick = 0; tick < STORAGE_IDENTITY_STALE_TICKS + 2; ++tick)
            StorageLane::Tick(1, "Churn", epoch, day, one, 1, 0.03);
        StorageLane::Pump();
        ++day;
        StorageLane::Tick(1, "Churn", epoch, day, one, 1, 0.03);
        StorageLane::Pump();
        tracked = StorageLane::Copy(&houses[i].building, &g_view) && tracked;
    }
    Check("demolition_churn_never_exhausts_slots", tracked);
}

// --- bug 4: transaction frame ---------------------------------------------------------

struct Applied { float amount; int pad; void* resource; unsigned char rest[0x18]; };

void ApplyTransaction(void* building, Applied* records, int count)
{
    static_assert(sizeof(Applied) == 0x28, "summary record stride");
    unsigned char summary[0x20] = {};
    SetVector(summary, 8, records, records + count);
    CaptureAppliedTransactions(summary, (BYTE*)building, 1);
}

DWORD WINAPI ForeignTransaction(void* building)
{
    Applied one = {};
    one.amount = 1.0f; one.resource = g_goods[0];
    ApplyTransaction(building, &one, 1);
    return 0;
}

void TransactionFrameOverflow()
{
    static Building crowd[TX_FACTORY_CAPACITY + 1];
    static HeatPlant plant;
    plant.Init(41, 10.0f);
    Applied heat[2] = {};
    heat[0].amount = 1000.0f; heat[0].resource = g_goods[1];
    heat[1].amount = -2.0f; heat[1].resource = g_goods[2];
    InterlockedExchange(&g_transactionCaptureEnabled, 1);

    // As many as fit, each found again with its own figures.
    ResetTransactionFrame();
    for (int i = 0; i < TX_FACTORY_CAPACITY; ++i)
    {
        Applied one = {};
        one.amount = (float)(i + 1); one.resource = g_goods[0];
        ApplyTransaction(&crowd[i], &one, 1);
        ApplyTransaction(&crowd[i], &one, 1);
    }
    bool exact = !g_transactionFrame.incomplete &&
                 g_transactionFrame.factoryCount == TX_FACTORY_CAPACITY;
    for (int i = 0; exact && i < TX_FACTORY_CAPACITY; ++i)
    {
        TransactionFactory* captured = CapturedTransactionFactory((BYTE*)&crowd[i]);
        exact = captured && captured->applyCount == 2 &&
                captured->resources[0].produced == 2.0 * (i + 1);
    }
    Check("tx_frame_holds_over_64_buildings", TX_FACTORY_CAPACITY >= 512 && exact);

    // One more, and it is the heating plant. It is running; the frame just has no room.
    ApplyTransaction(&plant.building, heat, 2);
    HeatAcceptedSample lost = {}, idle = {};
    CopyHeatAcceptedSample((BYTE*)&plant.building, &lost);
    FactorySample factory = {};
    factory.building = &plant.building;
    CopyTransactionSample(&factory);
    Check("tx_overflow_is_flagged", g_transactionFrame.incomplete && !lost.frameRecordFound &&
          lost.frameIncomplete && factory.transactionNotCaptured && !factory.transactionComplete);
    ResetTransactionFrame();
    CopyHeatAcceptedSample((BYTE*)&plant.building, &idle);
    Check("tx_frame_reset_forgets_overflow", !idle.frameRecordFound && !idle.frameIncomplete);

    // A summary that cannot be read is a transaction we know nothing about, not none.
    CaptureAppliedTransactions(NULL, (BYTE*)&plant.building, 1);
    HeatAcceptedSample unread = {};
    CopyHeatAcceptedSample((BYTE*)&plant.building, &unread);
    Check("tx_unreadable_summary_is_not_idle", unread.frameRecordFound && !unread.complete);

    static HeatRenderBuilding view;
    HeatLane::Init();
    const char* epoch = "20261222T000000000Z-00000003-00000001-1";
    HeatLane::TickWith(1, "Heat", epoch, 730, &plant.building, &idle);
    HeatLane::Pump();
    for (int day = 730; day < 734; ++day)
        for (int tick = 0; tick < 4; ++tick)
            HeatLane::TickWith(1, "Heat", epoch, day, &plant.building,
                               day == 732 && tick == 2 ? &lost : &idle);
    HeatLane::Pump();
    bool zero = false, gap = false;
    if (HeatLane::Copy(&plant.building, &view))
        for (int i = 0; i < view.dayCount; ++i)
        {
            if (view.days[i].day == 1) zero = view.days[i].generatedValid &&
                                              view.days[i].generatedGJ == 0.0;
            if (view.days[i].day == 2) gap = !view.days[i].generatedValid;
        }
    HeatHistoryHealth health = {};
    HeatHistoryGetHealth(&health);
    Check("heat_true_idle_is_still_zero", zero);
    Check("heat_overflow_tick_is_a_gap_not_idle", gap && health.missingNotCaptured == 1 &&
          HeatHistoryHealthFailed(&health));

    // The factory row of a day with a missed tick must claim no accepted total at all.
    M1ResetBuckets();
    LONG64 savedLoad = g_m1ActiveLoadState;
    g_m1ActiveLoadState = 2;
    FactorySample mill = {};
    mill.building = &crowd[0];
    mill.buildingType = FACTORY_TYPE;
    mill.logicalId = mill.generation = 1;
    mill.recipesValid = mill.transactionComplete = 1;
    mill.productionCount = 1;
    mill.production[0].resource = 8;
    mill.production[0].resourceKey = 8;
    strcpy_s(mill.production[0].resourceName, "steel");
    mill.acceptedProductionObserved[0] = 1;
    mill.acceptedProduction[0] = 5.0;
    M1Accumulate(&mill, 0.25);
    bool counted = g_m1Buckets[0].acceptedOutputCount == 1;
    FactorySample missed = mill;
    missed.transactionNotCaptured = 1;
    missed.transactionComplete = missed.acceptedProductionObserved[0] = 0;
    M1Accumulate(&missed, 0.25);
    M1Accumulate(&mill, 0.25);
    Check("factory_overflow_day_has_no_accepted_total", counted &&
          g_m1Buckets[0].acceptedOutputCount == 0 && g_m1Buckets[0].ticks == 3 &&
          g_m1Buckets[0].outputCount == 1);

    // The same when there is a record and it is known to be short: an unreadable summary,
    // more resources than it can hold, or a tick on which the factory itself was unreadable.
    static const char* const gaps[] = { "unreadable", "resource_limit", "invalid_factory",
                                        "unreadable_first", "foreign_thread" };
    for (int gap = 0; gap < 5; ++gap)
    {
        M1ResetBuckets();
        mill.production[0].resourcePointer = g_goods[0];
        for (int tick = 0; tick < 3; ++tick)
        {
            FactorySample now = mill;
            now.transactionComplete = now.acceptedProductionObserved[0] = 0;
            now.acceptedProduction[0] = 0.0;
            Applied five = {};
            five.amount = 5.0f; five.resource = g_goods[0];
            ResetTransactionFrame();
            ApplyTransaction(now.building, &five, 1);
            bool bad = tick == (gap == 3 ? 0 : 1);
            if (bad && gap == 0) CaptureAppliedTransactions(NULL, (BYTE*)now.building, 1);
            if (bad && gap == 1)
            {
                static unsigned char many[TX_RESOURCE_CAPACITY + 1];
                Applied each[TX_RESOURCE_CAPACITY + 1] = {};
                for (int i = 0; i <= TX_RESOURCE_CAPACITY; ++i)
                { each[i].amount = 1.0f; each[i].resource = &many[i]; }
                ApplyTransaction(now.building, each, TX_RESOURCE_CAPACITY + 1);
            }
            if (bad && gap == 4)
            {
                HANDLE other = CreateThread(NULL, 0, ForeignTransaction, now.building, 0, NULL);
                WaitForSingleObject(other, INFINITE);
                CloseHandle(other);
            }
            CloseTransactionFrame();
            CopyTransactionSample(&now);
            if (bad && (gap == 2 || gap == 3)) now.factor = NAN;
            M1Accumulate(&now, 0.25);
        }
        char claim[96];
        _snprintf_s(claim, sizeof(claim), _TRUNCATE, "factory_%s_day_has_no_accepted_total",
                    gaps[gap]);
        Check(claim, g_m1Buckets[0].used && g_m1Buckets[0].acceptedOutputCount == 0 &&
                     g_m1Buckets[0].ticks == (gap == 2 || gap == 3 ? 2 : 3) &&
                     g_m1Buckets[0].outputCount == 1);
    }
    g_m1ActiveLoadState = savedLoad;
    M1ResetBuckets();
    InterlockedExchange(&g_transactionCaptureEnabled, 0);
}

// --- bug 5: water --------------------------------------------------------------------------

void WaterSlots()
{
    static unsigned char registry[62][0x380];
    memset(registry, 0, sizeof(registry));
    for (int i = 0; i < 61; ++i) strcpy_s((char*)registry[i], 64, kM1ResourceNames[i]);
    BYTE* water = NULL;
    BYTE* usage = NULL;
    bool found = FindNativeWaterDescriptors(registry[0], registry[61], &water, &usage);
    Check("water_resolves_at_48_and_49", found && water == registry[48] && usage == registry[49]);
    // Both or neither: a registry in the previous build's order must not half-match.
    static unsigned char previous[62][0x380];
    memcpy(previous, registry, sizeof(previous));
    memmove(previous[29], previous[33], 0x380 * 28);
    found = FindNativeWaterDescriptors(previous[0], previous[57], &water, &usage);
    bool longer = FindNativeWaterDescriptors(previous[0], previous[61], &water, &usage);
    bool tooShort = FindNativeWaterDescriptors(registry[0], registry[49], &water, &usage);
    Check("water_refuses_other_layouts", !found && !longer && !tooShort && !water && !usage);
}

// The day at `ordinal` of a plant's daily tail, or NULL.
const WaterRenderDay* WaterDay(void* building, WaterRenderBuilding* view, int ordinal)
{
    memset(view, 0, sizeof(*view));
    if (!WaterLane::Copy(building, view)) return NULL;
    for (int i = 0; i < view->dayCount; ++i)
        if (view->days[i].year * 365 + view->days[i].day == ordinal) return &view->days[i];
    return NULL;
}

// What is measured, and what is refused.
void WaterValues()
{
    static WaterPlant water, sewage, foreign;
    static WaterRenderBuilding view;
    static TypeDesc oil;
    static Building office;
    water.Init(1, 100.0f);
    sewage.Init(2, 200.0f, &g_sewageType);
    oil = g_waterType; // type 97 by number, and nothing to do with water by recipe
    static Entry crude = { g_goods[2], 1.0f, 0.0f };
    SetVector(&oil, 0x898, &crude, &crude + 1);
    SetVector(&oil, 0x8C8, &crude, &crude + 1);
    foreign.Init(3, 300.0f, &oil);
    void* buildings[4] = { &water.building, &sewage.building, &foreign.building, &office };
    const char* epoch = "20261222T000000000Z-00000010-00000001-1";
    WaterLane::Init();
    InitBuilding(&office, &g_stopType, 4, 400.0f, 1.0f);
    Open<WaterLane>(1, "Waterworks", epoch, 730, buildings, 4);
    PlayDays<WaterLane>(1, "Waterworks", epoch, 730, 730, buildings, 4);

    // A quarter of day 731 at 10, three quarters at 50. The sewage plant stands idle.
    At<float>(&sewage.building, 0x1310) = 0.0f;
    At<float>(&water.building, 0x1310) = 10.0f;
    WaterLane::Tick(1, "Waterworks", epoch, 731, buildings, 4, 0.25);
    At<float>(&water.building, 0x1310) = 50.0f;
    WaterLane::Tick(1, "Waterworks", epoch, 731, buildings, 4, 0.75);
    WaterLane::Tick(1, "Waterworks", epoch, 731, buildings, 4, 0.0); // paused
    // One tick of day 732 holds no number.
    PlayDays<WaterLane>(1, "Waterworks", epoch, 732, 732, buildings, 4);
    At<float>(&water.building, 0x1310) = NAN;
    WaterLane::Tick(1, "Waterworks", epoch, 732, buildings, 4);
    At<float>(&water.building, 0x1310) = 50.0f;
    // On day 733 one dispatch does not know how long it was.
    PlayDays<WaterLane>(1, "Waterworks", epoch, 733, 733, buildings, 4);
    WaterLane::Tick(1, "Waterworks", epoch, 733, buildings, 0, NAN);
    PlayDays<WaterLane>(1, "Waterworks", epoch, 734, 735, buildings, 4);

    const WaterRenderDay* day = WaterDay(&water.building, &view, 731);
    Check("water_rate_is_weighted_by_time", day && day->rateValid && day->rateM3PerDay == 40.0 &&
          day->workers == 3.0 && day->workersNeeded == 5.0 && day->productivity == 0.5 &&
          view.treatmentKind == 97);
    day = WaterDay(&sewage.building, &view, 731);
    Check("an_idle_sewage_plant_is_a_measured_zero", day && day->rateValid &&
          day->rateM3PerDay == 0.0 && view.treatmentKind == 98);
    day = WaterDay(&water.building, &view, 732);
    bool gap = day && !day->rateValid && day->partial;
    day = WaterDay(&sewage.building, &view, 732);
    Check("a_rate_that_is_no_number_is_a_gap_for_that_plant", gap && day && day->rateValid);
    day = WaterDay(&water.building, &view, 733);
    gap = day && !day->rateValid;
    day = WaterDay(&sewage.building, &view, 733);
    bool whole = WaterDay(&water.building, &view, 734) && WaterDay(&water.building, &view, 734)->rateValid;
    Check("an_unsampled_dispatch_is_a_gap_for_all", gap && day && !day->rateValid && whole);
    Check("another_recipe_is_not_a_water_plant", !WaterLane::Copy(&foreign.building, &view) &&
          !WaterLane::Copy(&office, &view));

    // The address is reused for something else, and later for a plant again.
    At<void*>(&water.building, 0x318) = &g_stopType;
    WaterLane::Tick(1, "Waterworks", epoch, 735, buildings, 4);
    bool gone = !WaterLane::Copy(&water.building, &view);
    At<void*>(&water.building, 0x318) = &g_waterType;
    WaterLane::Tick(1, "Waterworks", epoch, 735, buildings, 4);
    Check("a_plant_turned_into_something_else_is_another_plant", gone &&
          WaterLane::Copy(&water.building, &view) && view.generation == 2 && view.dayCount <= 1);

    // An unreadable descriptor registry: nothing is read, and nothing is forgotten.
    WaterHistorySetNativeDescriptors(NULL, NULL);
    for (int i = 0; i < 40; ++i) WaterLane::Tick(1, "Waterworks", epoch, 735, buildings, 4);
    WaterHistorySetNativeDescriptors(g_waterGoods[0], g_waterGoods[1]);
    WaterLane::Tick(1, "Waterworks", epoch, 736, buildings, 4);
    Check("a_lost_registry_does_not_retire_plants", WaterLane::Copy(&sewage.building, &view) &&
          view.generation == 1 && view.dayCount >= 5);
}

// --- bug 6: new republic ---------------------------------------------------------------------

unsigned char g_game[0x12000];
void* g_republic[9]; // as many as PanelRepublic() puts up
int g_republicCount;
double g_step = 15.0; // a quarter of the 60 s workday

float StepTime(void*, float, bool, bool) { return (float)g_step; }

void SetDate(int ordinal)
{
    *(int*)(g_exeBase + g_yearRva) = ordinal / 365;
    *(int*)(g_exeBase + g_dayRva) = ordinal % 365;
}

void PumpReporter() { PumpReporterLanes(); }

void RunRepublic(int first, int last)
{
    for (int day = first; day <= last; ++day)
    {
        SetDate(day);
        for (int tick = 0; tick < 4; ++tick)
        {
            At<void*>(g_game, g_buildingsBegin) = g_republic;
            At<void*>(g_game, g_buildingsEnd) = g_republic + g_republicCount;
            ObserveBuildings(g_game, ++g_observationTick);
        }
        PumpReporter();
    }
}

// Long enough for a context to be offered, settle and seed, without the date moving.
void Settle(int day)
{
    double step = g_step;
    g_step = 0.0;
    for (int i = 0; i < 20; ++i) RunRepublic(day, day);
    g_step = step;
}

void SaveFiles(const char* folder, DWORD access)
{
    static const char* const leaves[] = { "buildings_game.bin", "workers.bin", "stats.ini" };
    for (int i = 0; i < 3; ++i)
    {
        char path[256];
        _snprintf_s(path, sizeof(path), _TRUNCATE, "media_soviet/save/%s/%s", folder, leaves[i]);
        PublishSaveEvent(SAVE_EXE_FOPEN, path, access, 1, 0);
    }
}

void SaveFilesAs(const wchar_t* folder, DWORD access)
{
    static const wchar_t* const leaves[] = { L"buildings_game.bin", L"workers.bin", L"stats.ini" };
    for (int i = 0; i < 3; ++i)
    {
        wchar_t path[256];
        _snwprintf_s(path, sizeof(path) / sizeof(path[0]), _TRUNCATE, L"media_soviet/save/%ls/%ls",
                     folder, leaves[i]);
        PublishSaveEvent(SAVE_EXE_WFOPEN, path, access, 1, 0);
    }
}

int UnsavedFolders()
{
    char pattern[512];
    _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s\\stats\\__unsaved_*", g_root);
    return CountFiles(pattern);
}

bool Visible(void* building, long long* first, long long* last, int* days)
{
    *first = *last = 0; *days = 0;
    memset(&g_view, 0, sizeof(g_view));
    if (!StorageHistoryCopyBuildingForPointer(building, &g_view)) return false;
    SpanOf(g_view, first, last, days);
    return true;
}

void NewRepublic()
{
    static Warehouse old, fresh, third;
    old.Init(&g_warehouseType, 0, 100.0f, 50.0f);
    fresh.Init(&g_warehouseType, 0, 200.0f, 60.0f);
    third.Init(&g_warehouseType, 0, 300.0f, 70.0f);
    memset(&g_statsRuntimeFeatures, 0, sizeof(g_statsRuntimeFeatures));
    g_statsRuntimeFeatures.storageHistory = 1;
    StorageLane::Init();
    g_powerTime = StepTime;
    *(float*)(g_exeBase + g_productionPeriod) = 60.0f;
    InterlockedExchange(&g_saveHooksComplete, 1);
    long long first = 0, last = 0;
    int days = 0;

    // A brand-new republic, never saved, starting with nothing built.
    ClearLog();
    Settle(700);
    Check("new_republic_gets_a_context", g_m1ActiveLoadState != 0 &&
          strncmp(g_m1ActiveFolder, "__unsaved_", 10) == 0 && Logged("new republic"));
    Check("new_republic_with_nothing_built_writes_nothing", UnsavedFolders() == 0);
    g_republic[0] = &old.building;
    g_republicCount = 1;
    RunRepublic(701, 711);
    bool visible = Visible(&old.building, &first, &last, &days);
    Check("new_republic_records_before_its_first_save", visible && first == 701 && last == 710 &&
          days == 10);

    // First save, play on, then load that save.
    SaveFiles("First", GENERIC_WRITE);
    RunRepublic(712, 720);
    visible = Visible(&old.building, &first, &last, &days);
    Check("first_save_does_not_interrupt_recording", visible && first == 701 && last == 719 &&
          days == 19);
    SaveFiles("First", GENERIC_READ);
    Settle(720);
    RunRepublic(720, 725);
    visible = Visible(&old.building, &first, &last, &days);
    printf("  first: folder=%s first=%lld last=%lld days=%d\n", g_m1ActiveFolder, first, last, days);
    Check("first_save_inherits_the_unsaved_days_once", visible &&
          strcmp(g_m1ActiveFolder, "First") == 0 && first == 701 && last == 724 && days == 24);

    // Back to the menu and straight into another new republic: same process, no load.
    // Its rows must not land in First, and neither must its save.
    ClearLog();
    static void* another[1] = { &fresh.building };
    char savedFolder[SAVE_FOLDER_CAPACITY];
    strcpy_s(savedFolder, g_m1ActiveFolder);
    g_republic[0] = another[0];
    SetDate(100);
    RunRepublic(100, 100);
    SaveFiles("TooEarly", GENERIC_WRITE); // before it even has a context of its own
    PumpReporter();
    char resolvedFirst[SAVE_FOLDER_CAPACITY] = {}, resolvedOther[SAVE_FOLDER_CAPACITY] = {};
    M1ResolveFolder("TooEarly", resolvedOther, sizeof(resolvedOther));
    Check("early_save_is_not_linked_to_the_old_republic", Logged("left without a load") &&
          strcmp(resolvedOther, "TooEarly") == 0);
    Settle(100);
    RunRepublic(101, 111);
    visible = Visible(&fresh.building, &first, &last, &days);
    Check("second_new_republic_has_its_own_history", visible &&
          strncmp(g_m1ActiveFolder, "__unsaved_", 10) == 0 && last == 110 && first >= 100);
    SaveFiles("Second", GENERIC_WRITE);
    PumpReporter();
    M1ResolveFolder("First", resolvedFirst, sizeof(resolvedFirst));
    M1ResolveFolder("Second", resolvedOther, sizeof(resolvedOther));
    Check("second_new_republic_does_not_share_a_lineage",
          strncmp(resolvedFirst, "__factory_lineage_", 18) == 0 &&
          strncmp(resolvedOther, "__factory_lineage_", 18) == 0 &&
          strcmp(resolvedFirst, resolvedOther) != 0);
    g_republic[0] = &old.building;
    SaveFiles("First", GENERIC_READ);
    Settle(725);
    RunRepublic(725, 726);
    visible = Visible(&old.building, &first, &last, &days);
    Check("old_republic_is_untouched_by_the_new_one", visible && first == 701 && last == 725 &&
          days == 25);

    // The date moved but the buildings did not: still the same republic.
    LONG64 bound = g_boundLoadState;
    RunRepublic(800, 802);
    Settle(802);
    Check("date_change_alone_is_not_a_new_republic", g_boundLoadState == bound &&
          strcmp(g_m1ActiveFolder, "First") == 0);

    // A save was read on the way in but the load was never confirmed ("continue"). That
    // is somebody's existing republic. Calling it new would cut it off from its history.
    ClearLog();
    PublishSaveEvent(SAVE_EXE_FOPEN, "media_soviet/saved_last/buildings_game.bin",
                     GENERIC_READ, 1, 0);
    g_republic[0] = &third.building;
    LONG64 confirmed = g_confirmedLoadState;
    Settle(50);
    Check("unconfirmed_load_is_not_a_new_republic", g_confirmedLoadState == confirmed &&
          Logged("was not recognised") &&
          !StorageHistoryCopyBuildingForPointer(&third.building, &g_view));
    memset(&g_statsRuntimeFeatures, 0, sizeof(g_statsRuntimeFeatures));
}

// --- bug 7: served or gave up, never both --------------------------------------------------------

struct Bus
{
    Vehicle vehicle;
    void* onboard[64];
    void* route[2];
    void Init(void* station, void* next)
    {
        memset(this, 0, sizeof(*this));
        route[0] = station; route[1] = next;
        for (int i = 0; i < 64; ++i) onboard[i] = &g_person;
        At<void*>(&vehicle, 0x680) = route;
        At<void*>(&vehicle, 0x688) = route + 2;
        SetLoad(0);
    }
    void SetLoad(int count)
    {
        At<void*>(&vehicle, 0x4A8) = onboard;
        At<void*>(&vehicle, 0x4B0) = onboard + count;
    }
};

struct Flow { double arrivals, served, gaveUp, alighted, carried; bool found; };

struct StationScene
{
    Stop stop, other;
    Bus buses[3];
    void* registry[3];
    int busCount;
    int day;

    void Begin(int count, bool extras = false)
    {
        stop.Init(&g_stopType, 1, 50.0f);
        other.Init(&g_stopType, 2, 90.0f);
        busCount = count;
        for (int i = 0; i < 3; ++i)
        {
            buses[i].Init(&stop.building, &other.building);
            registry[i] = &buses[i].vehicle;
        }
        *(void**)(g_exeBase + 0xA317E8) = registry;
        *(void**)(g_exeBase + 0xA317F0) = registry + busCount;
        StationLane::Init(true);
        StationServedFlowConfig config = {};
        config.enabled = 1;
        config.exeBase = g_exeBase;
        config.registryBeginRva = 0xA317E8;
        config.registryEndRva = 0xA317F0;
        config.parentOffset = 0x398;
        config.stationOffset = 0x528;
        config.buildingTypeDescOffset = 0x318;
        config.typeDescTypeOffset = 0x368;
        config.phaseOffset = 0x594;
        config.loadBeginOffset = 0x4A8;
        config.loadEndOffset = 0x4B0;
        config.stationType = 1;
        config.routeBeginOffset = 0x680;
        config.routeEndOffset = 0x688;
        config.routeIndexOffset = 0x698;
        config.reportEveryTicks = 1000000;
        config.adjustedWorkersEnabled = config.busFillEnabled = config.carriedThroughEnabled = extras;
        config.personCommuteOffset = 0x70;
        config.personRoleFlagOffset = 0x748;
        StationServedFlowInit(H, &config);
        static int scene;
        ++scene;
        char folder[32];
        _snprintf_s(folder, sizeof(folder), _TRUNCATE, "Flow%d", scene);
        strcpy_s(folderName, folder);
        day = 730;
        Step(); StationLane::Pump(); Step(); Step();
    }
    char folderName[32];

    void Step()
    {
        void* stations[2] = { &stop.building, &other.building };
        StationLane::Tick(1, folderName, "20261222T000000000Z-00000004-00000001-1", day,
                          stations, 2, 0.02);
        StationServedFlowObserve(g_tick);
    }
    Flow End()
    {
        for (int i = 0; i < STATION_FLOW_SETTLE_TICKS + 1; ++i) Step();
        ++day;
        Step();
        StationLane::Pump();
        return Read(&stop);
    }
    Flow Read(Stop* station)
    {
        Flow flow = {};
        if (!StationLane::Copy(&station->building, &g_view) || !g_view.dayCount) return flow;
        const StorageRenderDay& last = g_view.days[g_view.dayCount - 1];
        flow.found = last.complete != 0;
        for (int i = 0; i < g_view.resourceCount; ++i)
        {
            const char* name = g_view.resources[i].name;
            double value = last.values[i].quantity;
            if (!strcmp(name, STATION_FLOW_NAME_ARRIVALS)) flow.arrivals = value;
            if (!strcmp(name, STATION_FLOW_NAME_SERVED)) flow.served = value;
            if (!strcmp(name, STATION_FLOW_NAME_GAVEUP)) flow.gaveUp = value;
            if (!strcmp(name, STATION_FLOW_NAME_ALIGHT)) flow.alighted = value;
            if (!strcmp(name, STATION_FLOW_NAME_CARRIED)) flow.carried = value;
        }
        return flow;
    }
};

bool FlowIs(const Flow& flow, double arrivals, double served, double gaveUp)
{
    printf("  flow: found=%d arrivals=%g served=%g gave_up=%g\n", flow.found, flow.arrivals,
           flow.served, flow.gaveUp);
    return flow.found && flow.arrivals == arrivals && flow.served == served &&
           flow.gaveUp == gaveUp;
}

void ServedOrGaveUp()
{
    static StationScene scene;

    scene.Begin(1);
    scene.stop.SetQueue(20); scene.Step();
    scene.stop.SetQueue(12); scene.buses[0].SetLoad(8); scene.Step();
    Check("boarding_is_served_not_gave_up", FlowIs(scene.End(), 20, 8, 0));

    scene.Begin(1);
    scene.stop.SetQueue(20); scene.Step();
    scene.stop.SetQueue(12); scene.Step();
    scene.buses[0].SetLoad(8); scene.Step();
    Check("boarding_seen_a_tick_late_is_not_gave_up", FlowIs(scene.End(), 20, 8, 0));

    scene.Begin(1);
    scene.stop.SetQueue(20); scene.Step();
    scene.buses[0].SetLoad(8); scene.Step();
    scene.stop.SetQueue(12); scene.Step();
    Check("boarding_seen_a_tick_early_is_not_gave_up", FlowIs(scene.End(), 20, 8, 0));

    scene.Begin(3);
    scene.stop.SetQueue(30); scene.Step();
    scene.stop.SetQueue(11);
    scene.buses[0].SetLoad(9); scene.buses[1].SetLoad(12); scene.Step();
    Check("two_buses_and_an_arrival_balance", FlowIs(scene.End(), 32, 21, 0));

    scene.Begin(1);
    scene.stop.SetQueue(20); scene.Step();
    scene.stop.SetQueue(15); scene.Step();
    Check("a_queue_that_shrinks_alone_gave_up", FlowIs(scene.End(), 20, 0, 5));

    scene.Begin(1);
    scene.stop.SetQueue(20); scene.Step();
    scene.stop.SetQueue(9); scene.buses[0].SetLoad(8); scene.Step();
    Check("boarding_and_giving_up_together_split", FlowIs(scene.End(), 20, 8, 3));

    // The last passengers step on as the bus moves to its next stop. They boarded here.
    scene.Begin(1);
    scene.stop.SetQueue(20); scene.Step();
    scene.stop.SetQueue(16); scene.buses[0].SetLoad(4);
    At<int>(&scene.buses[0].vehicle, 0x698) = 1; scene.Step();
    Check("boarding_on_departure_is_served", FlowIs(scene.End(), 20, 4, 0));

    // The walk cannot read the registry, so nobody can say why the queue shrank.
    scene.Begin(1);
    scene.stop.SetQueue(20); scene.Step();
    *(void**)(g_exeBase + 0xA317F0) = (char*)scene.registry - 8;
    scene.stop.SetQueue(12); scene.Step();
    *(void**)(g_exeBase + 0xA317F0) = scene.registry + 1;
    Check("unexplained_loss_without_a_walk_is_not_gave_up", FlowIs(scene.End(), 20, 0, 0));

    // Midnight between the queue and the bus.
    scene.Begin(1);
    scene.stop.SetQueue(20); scene.Step();
    scene.stop.SetQueue(12); scene.Step();
    ++scene.day;
    scene.buses[0].SetLoad(8); scene.Step();
    StationLane::Pump();
    Flow before = scene.Read(&scene.stop);
    Flow after = scene.End();
    Check("boarding_across_midnight_is_not_gave_up", FlowIs(before, 20, 0, 0) &&
          FlowIs(after, 0, 8, 0));

    // The bus fills on the last tick of the window, not one tick outside it.
    scene.Begin(1);
    scene.stop.SetQueue(20); scene.Step();
    scene.stop.SetQueue(12); scene.Step();
    for (int i = 1; i < STATION_FLOW_SETTLE_TICKS; ++i) scene.Step();
    scene.buses[0].SetLoad(8); scene.Step();
    Check("boarding_on_the_last_tick_of_the_window", FlowIs(scene.End(), 20, 8, 0));

    // Eight people leave just before midnight and no bus ever explains it. They left on
    // the old day, whenever that became certain. The same for people who boarded from a
    // queue that never showed them: they had arrived on the old day.
    scene.Begin(1);
    scene.stop.SetQueue(20); scene.Step();
    scene.stop.SetQueue(12); scene.Step();
    ++scene.day;
    for (int i = 0; i < STATION_FLOW_SETTLE_TICKS + 1; ++i) scene.Step();
    StationLane::Pump();
    before = scene.Read(&scene.stop);
    after = scene.End();
    Check("gave_up_before_midnight_stays_there", FlowIs(before, 20, 0, 8) &&
          FlowIs(after, 0, 0, 0));
    scene.Begin(1);
    scene.stop.SetQueue(20); scene.Step();
    scene.buses[0].SetLoad(5); scene.Step();
    ++scene.day;
    for (int i = 0; i < STATION_FLOW_SETTLE_TICKS + 1; ++i) scene.Step();
    StationLane::Pump();
    before = scene.Read(&scene.stop);
    after = scene.End();
    Check("arrival_before_midnight_stays_there", FlowIs(before, 25, 5, 0) &&
          FlowIs(after, 0, 0, 0));

    // Eight off and eight on between two ticks: the bus is as full as before.
    static Person riders[16];
    scene.Begin(1);
    for (int i = 0; i < 8; ++i) scene.buses[0].onboard[i] = &riders[i];
    scene.buses[0].SetLoad(8);
    scene.stop.SetQueue(20); scene.Step(); scene.Step();
    for (int i = 0; i < 8; ++i) scene.buses[0].onboard[i] = &riders[8 + i];
    scene.stop.SetQueue(12); scene.Step();
    Flow swapped = scene.End();
    // Eight had boarded from a queue nobody had seen them in; that is how they got aboard.
    Check("full_exchange_is_seen", FlowIs(swapped, 28, 16, 0) && swapped.alighted == 8);
    // Unless the game never keeps the list, when only the count means anything.
    scene.Begin(1);
    scene.buses[0].SetLoad(8);
    for (int tick = 0; tick < 6; ++tick)
    {
        for (int i = 0; i < 8; ++i) scene.buses[0].onboard[i] = &riders[(tick & 1) * 8 + i];
        scene.Step();
    }
    swapped = scene.End();
    Check("rebuilt_lists_are_not_exchanges", FlowIs(swapped, 8, 8, 0) && swapped.alighted == 0);

    // A bus seen for the first time holds three. It cannot have taken all eight.
    scene.Begin(1);
    scene.stop.SetQueue(20); scene.Step();
    scene.stop.SetQueue(12);
    scene.buses[1].SetLoad(3);
    *(void**)(g_exeBase + 0xA317F0) = scene.registry + 2;
    scene.Step();
    Check("an_unseen_boarding_excuses_no_more_than_it_can_hold", FlowIs(scene.End(), 20, 0, 5));

    // A vehicle in the registry that cannot be read may have taken anybody.
    scene.Begin(2);
    scene.stop.SetQueue(20); scene.Step();
    scene.registry[1] = (void*)1;
    scene.stop.SetQueue(12); scene.Step();
    scene.registry[1] = &scene.buses[1].vehicle;
    Check("an_unreadable_vehicle_is_not_giving_up", FlowIs(scene.End(), 20, 0, 0));
    // So may one that was here a tick ago and is gone from the registry.
    scene.Begin(2);
    scene.stop.SetQueue(20); scene.Step();
    *(void**)(g_exeBase + 0xA317F0) = scene.registry + 1;
    scene.stop.SetQueue(12); scene.Step();
    Check("a_vanished_vehicle_is_not_giving_up", FlowIs(scene.End(), 20, 0, 0));

    // A freight engine is tracked through its passenger car. Detach the car:
    // the engine is still in the registry and cannot have taken the eight.
    for (bool keepCar : { false, true })
    {
        scene.Begin(0, true);
        scene.buses[0].SetLoad(3);
        static unsigned char freight[0x8658];
        At<int>(freight, 0x8650) = 1;
        At<void*>(&scene.buses[0].vehicle, 0x1748) = freight;
        At<void*>(&scene.buses[1].vehicle, 0x398) = &scene.buses[0].vehicle;
        *(void**)(g_exeBase + 0xA317F0) = scene.registry + 2;
        scene.stop.SetQueue(20); scene.Step();
        if (keepCar) At<void*>(&scene.buses[1].vehicle, 0x398) = NULL; // no rediscovery
        else *(void**)(g_exeBase + 0xA317F0) = scene.registry + 1;
        scene.stop.SetQueue(12); scene.Step();
        const Flow flow = scene.End();
        Check(keepCar ? "detaching_between_refreshes_keeps_the_engine" : "a_freight_single_after_detaching_has_not_vanished",
              FlowIs(flow, 20, 0, 8) && flow.carried == 3);
    }
}

// --- bug 8: identity tables ------------------------------------------------------------------------

template <typename Lane>
HistoryPersistenceLane PersistenceLane()
{
    bool station = strcmp(Lane::Name(), "station") == 0;
    HistoryPersistenceLane lane = {};
    lane.baseDir = g_root;
    lane.directory = lane.kind = Lane::Name();
    lane.idPrefix = station ? "T" : "S";
    lane.lineagePrefix = station ? "__station_lineage_" : "__storage_lineage_";
    lane.lineageMagic = station ? "STATLINE1\n" : "STORLINE1\n";
    lane.ownerMagic = station ? "STATOWNER1\n" : "STOROWNER1\n";
    lane.identityMagic = station ? "STATID1" : "STORID1";
    lane.minimumUnitKind = STORAGE_UNIT_MASS;
    lane.maximumUnitKind = STORAGE_UNIT_COUNT;
    return lane;
}

template <typename Lane>
int LoadTable(const char* folder, HistoryPersistenceIdentity* identities, int* next)
{
    HistoryPersistenceLane lane = PersistenceLane<Lane>();
    int count = -1;
    if (!HistoryPersistenceLoadSidecar(&lane, folder, identities, STORAGE_MAX_BUILDINGS, &count,
                                       next)) return -1;
    return count;
}

enum Damage { DAMAGE_FLIP, DAMAGE_TRUNCATE, DAMAGE_DELETE };

template <typename Lane, typename Fixture>
void DamagedTable(Fixture* before, Fixture* after, Damage damage, const char* label)
{
    char folder[64], sidecar[512], archive[512], pattern[512], name[96];
    _snprintf_s(folder, sizeof(folder), _TRUNCATE, "Damaged%s", label);
    const char* epoch = "20261222T000000000Z-00000005-00000001-1";
    void* old[1] = { &before->building };
    void* unrelated[1] = { &after->building };
    Lane::Init();
    Open<Lane>(1, folder, epoch, 730, old, 1);
    PlayDays<Lane>(1, folder, epoch, 730, 740, old, 1);

    static char bytes[1 << 16], rows[1 << 17], rowsAfter[1 << 17];
    size_t length = 0, rowsLength = 0, rowsAfterLength = 0;
    LanePath(sidecar, sizeof(sidecar), folder, Lane::Name(), "identities.v1");
    _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s.corrupt-*", sidecar);
    char leaf[96];
    _snprintf_s(leaf, sizeof(leaf), _TRUNCATE, "%s.jsonl", epoch);
    LanePath(archive, sizeof(archive), folder, Lane::Name(), leaf);
    bool prepared = ReadAll(sidecar, bytes, sizeof(bytes), &length) && length > 64 &&
                    ReadAll(archive, rows, sizeof(rows), &rowsLength) && rowsLength > 0;
    if (damage == DAMAGE_FLIP) { bytes[length - 1] ^= 0x40; WriteAll(sidecar, bytes, length); }
    if (damage == DAMAGE_TRUNCATE) WriteAll(sidecar, bytes, length / 2);
    if (damage == DAMAGE_DELETE) DeleteFileA(sidecar);

    // A different building is the first one seen. It must not become S0001 again, in this
    // session or, once the new table is on disk, in the next.
    bool isolated = prepared;
    int id = 0;
    for (int session = 2; session <= 3; ++session)
    {
        char next[64];
        _snprintf_s(next, sizeof(next), _TRUNCATE, "2026122%dT000000000Z-00000005-00000001-1",
                    session + 1);
        int start = 740 + (session - 2) * 5;
        Lane::Init();
        Open<Lane>(session, folder, next, start, unrelated, 1);
        PlayDays<Lane>(session, folder, next, start, start + 3, unrelated, 1);
        long long first = 0, last = 0;
        int days = 0;
        memset(&g_view, 0, sizeof(g_view));
        if (Lane::Copy(unrelated[0], &g_view)) SpanOf(g_view, &first, &last, &days);
        isolated = isolated && days > 0 && first == 740 && g_view.logicalId > 1 &&
                   (!id || id == g_view.logicalId);
        id = g_view.logicalId;
        printf("  %s %s session %d: id=%d first=%lld last=%lld days=%d\n", label, Lane::Name(),
               session, id, first, last, days);
    }
    ReadAll(archive, rowsAfter, sizeof(rowsAfter), &rowsAfterLength);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "%s_table_%s_isolates_history", label, Lane::Name());
    Check(name, isolated);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "%s_table_%s_keeps_the_evidence", label, Lane::Name());
    Check(name, rowsAfterLength == rowsLength && !memcmp(rows, rowsAfter, rowsLength) &&
                CountFiles(pattern) == (damage == DAMAGE_DELETE ? 0 : 1));
}

template <typename Lane, typename Fixture>
void GenerationGuard(Fixture* house, TypeDesc* rebuiltType)
{
    char name[96];
    static HistoryPersistenceIdentity identities[STORAGE_MAX_BUILDINGS];
    const char* epoch = "20261222T000000000Z-00000006-00000001-1";
    void* buildings[1] = { &house->building };
    Lane::Init();
    Open<Lane>(1, "Rebuilt", epoch, 730, buildings, 1);
    PlayDays<Lane>(1, "Rebuilt", epoch, 730, 731, buildings, 1);
    // Rebuilt in place. The old generation's last day and the new generation's identity
    // are queued together and drained by one pump, identity first.
    At<void*>(&house->building, 0x318) = rebuiltType;
    Lane::Tick(1, "Rebuilt", epoch, 731, buildings, 1);
    Lane::Pump();
    int next = 0;
    int count = LoadTable<Lane>("Rebuilt", identities, &next);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "late_%s_row_keeps_the_new_generation", Lane::Name());
    Check(name, count == 1 && identities[0].generation == 2 &&
                !strcmp(identities[0].definition, (const char*)rebuiltType));
}

void LockedTable()
{
    static Warehouse house;
    house.Init(&g_warehouseType, 3, 60.0f, 11.0f);
    void* buildings[1] = { &house.building };
    const char* epoch = "20261222T000000000Z-00000007-00000001-1";
    StorageLane::Init();
    Open<StorageLane>(1, "Locked", epoch, 730, buildings, 1);
    PlayDays<StorageLane>(1, "Locked", epoch, 730, 735, buildings, 1);
    char sidecar[512];
    LanePath(sidecar, sizeof(sidecar), "Locked", "storage", "identities.v1");
    HANDLE lock = CreateFileA(sidecar, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    StorageLane::Init();
    const char* second = "20261223T000000000Z-00000007-00000001-1";
    Open<StorageLane>(2, "Locked", second, 736, buildings, 1);
    bool waited = lock != INVALID_HANDLE_VALUE &&
                  !StorageLane::Copy(&house.building, &g_view);
    CloseHandle(lock);
    Sleep(5200); // the lane retries every five seconds
    Open<StorageLane>(2, "Locked", second, 736, buildings, 1);
    long long first = 0, last = 0;
    int days = 0;
    if (StorageLane::Copy(&house.building, &g_view)) SpanOf(g_view, &first, &last, &days);
    Check("locked_table_is_waited_for_not_replaced", waited && first == 730 && last == 734 &&
          g_view.logicalId == 1);
}

// The save that would record a new warehouse fails; the next pump has to try again.
void FailedSaveIsRetried()
{
    static Warehouse house;
    house.Init(&g_warehouseType, 4, 61.0f, 11.0f);
    void* buildings[1] = { &house.building };
    const char* epoch = "20261222T000000000Z-00000008-00000001-1";
    static HistoryPersistenceIdentity identities[STORAGE_MAX_BUILDINGS];
    char sidecar[512], blocker[512];
    StorageLane::Init();
    StorageLane::Tick(1, "Blocked", epoch, 730, buildings, 1);
    StorageLane::Pump();
    PlayDays<StorageLane>(1, "Blocked", epoch, 730, 731, buildings, 1);
    LanePath(sidecar, sizeof(sidecar), "Blocked", "storage", "identities.v1");
    // A directory where the temporary file goes makes every save fail.
    _snprintf_s(blocker, sizeof(blocker), _TRUNCATE, "%s.tmp", sidecar);
    DeleteFileA(sidecar);
    bool blocked = CreateDirectoryA(blocker, NULL) != 0;
    static Warehouse second;
    second.Init(&g_warehouseType, 5, 71.0f, 12.0f);
    void* both[2] = { &house.building, &second.building };
    StorageLane::Tick(1, "Blocked", epoch, 731, both, 2);
    StorageLane::Pump();
    int next = 0;
    blocked = blocked && LoadTable<StorageLane>("Blocked", identities, &next) == 0;
    RemoveDirectoryA(blocker);
    StorageLane::Pump();
    Check("failed_table_save_is_retried",
          blocked && LoadTable<StorageLane>("Blocked", identities, &next) == 2);

    // The table vanishes while the game runs, and the same save is loaded again.
    DeleteFileA(sidecar);
    Open<StorageLane>(2, "Blocked", "20261223T000000000Z-00000008-00000001-2", 732, both, 2);
    StorageLane::Pump();
    Check("reload_rewrites_identities_the_table_lost",
          LoadTable<StorageLane>("Blocked", identities, &next) == 2);
}

void FactoryTable()
{
    static M1Context context;
    char directory[512], path[512], archive[512], pattern[600];
    _snprintf_s(directory, sizeof(directory), _TRUNCATE, "%s\\stats\\Tables", g_root);
    CreateDirectoryA(directory, NULL);
    _snprintf_s(path, sizeof(path), _TRUNCATE, "%s\\identities.tsv", directory);
    _snprintf_s(archive, sizeof(archive), _TRUNCATE, "%s\\old.jsonl", directory);
    _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s.corrupt-*", path);
    const char* rows = "{\"epoch\":\"old\",\"y\":1,\"d\":1,\"id\":\"F0001\",\"gen\":1}\n"
                       "{\"epoch\":\"old\",\"y\":1,\"d\":1,\"id\":\"F0037\",\"gen\":1}\n";
    WriteAll(archive, rows, strlen(rows));
#define ROW1 "1\t1\t5\t10\t20\t6\t00000000000000AA\r\n"
#define ROW2 "2\t1\t6\t11\t21\t6\t00000000000000BB\r\n"
    const char* legacy = "WRSR_IDENTITIES_V1\t3\r\n" ROW1 ROW2 "END\t2\r\n";
    WriteAll(path, legacy, strlen(legacy));
    bool loaded = M1LoadIdentities("Tables", &context);
    Check("factory_table_without_checksum_still_loads", loaded && context.identityCount == 2 &&
          context.nextLogicalId == 38 && context.identities[1].logicalId == 2);

    static const char* const broken[] = {
        "WRSR_IDENTITIES_V1\t3\r\n" ROW1,                           // truncated
        "WRSR_IDENTITIES_V1\t3\r\n" ROW1 ROW1 "END\t2\r\n",         // two factories, one id
        "WRSR_IDENTITIES_V1\t2\r\n" ROW1 ROW2 "END\t2\r\n",         // next id already in use
        "WRSR_IDENTITIES_V1\t3\r\n" ROW1 ROW2 "END\t2\t0000000000000001\r\n",
    };
    bool refused = true;
    for (int i = 0; i < 4; ++i)
    {
        Sleep(20); // the quarantine name is the tick count
        WriteAll(path, broken[i], strlen(broken[i]));
        loaded = M1LoadIdentities("Tables", &context);
        int leftovers = 0;
        for (int slot = 0; slot < MAX_IDENTITIES; ++slot) leftovers += context.identities[slot].used;
        refused = refused && loaded && context.identityCount == 0 && leftovers == 0 &&
                  context.nextLogicalId == 38;
    }
    Check("factory_table_damage_commits_nothing", refused);
    Check("factory_table_damage_is_kept", CountFiles(pattern) == 4);
    loaded = M1LoadIdentities("Tables", &context); // the table is gone, the rows are not
    Check("factory_table_missing_skips_used_ids", loaded && context.nextLogicalId == 38);

    static M1IdentitySnapshot snapshot;
    strcpy_s(snapshot.folder, "Tables");
    snapshot.nextLogicalId = 40;
    snapshot.identities[7].used = snapshot.identities[7].active = 1;
    snapshot.identities[7].logicalId = 39;
    snapshot.identities[7].generation = 1;
    loaded = M1PersistIdentities(&snapshot) && M1LoadIdentities("Tables", &context);
    Check("factory_table_round_trips", loaded && context.identityCount == 1 &&
          context.nextLogicalId == 40 && context.identities[0].logicalId == 39);
}

// --- review round 2: which republic is this ------------------------------------------------------

bool SameLineage(const char* left, const char* right)
{
    char a[SAVE_FOLDER_CAPACITY] = {}, b[SAVE_FOLDER_CAPACITY] = {};
    return M1ResolveFolder(left, a, sizeof(a)) && M1ResolveFolder(right, b, sizeof(b)) &&
           strcmp(a, b) == 0;
}

int LineageFolders(const char* kind)
{
    char pattern[512];
    _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s\\stats\\__%s_lineage_*", g_root, kind);
    return CountFiles(pattern);
}

// Three warehouses, so that one of them can go without the republic being another.
struct Town
{
    Warehouse houses[3];
    void Init(float x)
    { for (int i = 0; i < 3; ++i) houses[i].Init(&g_warehouseType, i, x + i * 10.0f, 50.0f); }
    void Enter()
    {
        for (int i = 0; i < 3; ++i) g_republic[i] = &houses[i].building;
        g_republicCount = 3;
    }
};

void StartWorlds()
{
    memset(&g_statsRuntimeFeatures, 0, sizeof(g_statsRuntimeFeatures));
    g_statsRuntimeFeatures.storageHistory = 1;
    StorageLane::Init();
    g_powerTime = StepTime;
    *(float*)(g_exeBase + g_productionPeriod) = 60.0f;
    InterlockedExchange(&g_saveHooksComplete, 1);
}

bool Unsaved() { return strncmp(g_m1ActiveFolder, "__unsaved_", 10) == 0; }

// The confirmed context is one this plugin named, whether or not the reporter knows yet.
bool WorldNamedUnsaved()
{
    char folder[SAVE_FOLDER_CAPACITY] = {};
    return CopyConfirmedSaveFolder(g_confirmedLoadState, folder, sizeof(folder)) &&
           strncmp(folder, "__unsaved_", 10) == 0;
}

void WorldsApart()
{
    static Town first, second, third, fourth, fifth;
    first.Init(1000.0f); second.Init(2000.0f); third.Init(3000.0f); fourth.Init(4000.0f);
    fifth.Init(5000.0f);
    StartWorlds();
    long long from = 0, to = 0;
    int days = 0;

    // Load a save and play it to day 705. Then, on that same day, start another republic.
    first.Enter();
    SaveFiles("autosave1", GENERIC_READ);
    Settle(700);
    RunRepublic(701, 705);
    SaveFiles("autosave1", GENERIC_WRITE);
    PumpReporter();
    bool loaded = strcmp(g_m1ActiveFolder, "autosave1") == 0;
    ClearLog();
    second.Enter();
    Settle(705);
    RunRepublic(706, 708);
    SaveFiles("Second", GENERIC_WRITE);
    PumpReporter();
    Check("same_day_republic_is_a_new_one", loaded && Logged("left without a load") && Unsaved() &&
          !SameLineage("autosave1", "Second") && SameLineage(g_m1ActiveFolder, "Second"));

    // The next one starts a day later, and is saved before a single dispatch has shown it:
    // over a slot of the first republic, and into a new one.
    char previous[SAVE_FOLDER_CAPACITY];
    strcpy_s(previous, g_m1ActiveFolder);
    third.Enter();
    SetDate(709);
    SaveFiles("autosave1", GENERIC_WRITE);
    SaveFiles("Early", GENERIC_WRITE);
    Settle(709);
    RunRepublic(710, 712);
    Check("next_day_republic_is_a_new_one", Unsaved() && strcmp(previous, g_m1ActiveFolder) != 0);
    Check("early_saves_follow_the_republic_they_came_from",
          SameLineage("Early", g_m1ActiveFolder) && SameLineage("autosave1", g_m1ActiveFolder) &&
          !SameLineage("Early", "Second"));

    // The calendar goes back a tick before the buildings do. What is saved in between
    // cannot be told apart yet, and must not be guessed.
    strcpy_s(previous, g_m1ActiveFolder);
    SetDate(100);
    ObserveBuildings(g_game, ++g_observationTick);
    SaveFiles("Between", GENERIC_WRITE);
    fourth.Enter();
    ObserveBuildings(g_game, ++g_observationTick);
    Settle(100);
    RunRepublic(101, 103);
    Check("date_and_buildings_may_change_on_different_ticks", Unsaved() &&
          strcmp(previous, g_m1ActiveFolder) != 0 && !SameLineage("Between", previous) &&
          SameLineage("Between", g_m1ActiveFolder));

    // One odd reading of the calendar is not another republic, and a save made during it
    // still belongs where it was made. Neither is losing one building of three.
    LONG64 bound = g_boundLoadState;
    strcpy_s(previous, g_m1ActiveFolder);
    SetDate(50);
    ObserveBuildings(g_game, ++g_observationTick);
    SaveFiles("Glitch", GENERIC_WRITE);
    RunRepublic(104, 105);
    g_republicCount = 2;
    RunRepublic(106, 107);
    Check("odd_dates_and_demolitions_are_not_new_republics", g_boundLoadState == bound &&
          strcmp(previous, g_m1ActiveFolder) == 0 && SameLineage("Glitch", previous));
    // But a calendar that stays behind is.
    SetDate(20);
    Settle(20);
    Settle(20);
    Check("a_calendar_that_stays_behind_is_a_new_republic", Unsaved() &&
          strcmp(previous, g_m1ActiveFolder) != 0);

    // A republic saved over an old slot and left before it ever got a context: the slot
    // must not show the old republic's history, and shows none.
    RunRepublic(21, 23);
    SaveFiles("Kept", GENERIC_WRITE);
    PumpReporter();
    char kept[SAVE_FOLDER_CAPACITY] = {};
    M1ResolveFolder("Kept", kept, sizeof(kept));
    fifth.Enter();
    SetDate(23);
    ObserveBuildings(g_game, ++g_observationTick);
    SaveFiles("Kept", GENERIC_WRITE);
    SaveFiles("Kept", GENERIC_READ);
    Settle(23);
    RunRepublic(24, 26);
    bool visible = Visible(&fifth.houses[0].building, &from, &to, &days);
    Check("an_abandoned_republics_slot_shows_no_other_history",
          strcmp(g_m1ActiveFolder, "Kept") == 0 && visible && from == 23 &&
          !SameLineage("Kept", kept));

    // The list reads empty for one tick and then is what it was. Nobody left.
    bound = g_boundLoadState;
    ClearLog();
    g_republicCount = 0;
    At<void*>(g_game, g_buildingsEnd) = g_republic;
    ObserveBuildings(g_game, ++g_observationTick);
    fifth.Enter();
    RunRepublic(27, 29);
    Check("a_republic_that_comes_back_was_never_left", Logged("left without a load") &&
          g_boundLoadState == bound && strcmp(g_m1ActiveFolder, "Kept") == 0 &&
          !g_world.detached);

    // An old world is cleared, a save is read, and only later does its world appear. With
    // no confirmation it is somebody's existing republic, not a new one.
    LONG64 confirmed = g_confirmedLoadState;
    ClearLog();
    g_republicCount = 0;
    At<void*>(g_game, g_buildingsEnd) = g_republic;
    ObserveBuildings(g_game, ++g_observationTick);
    PublishSaveEvent(SAVE_EXE_FOPEN, "media_soviet/saved_last/buildings_game.bin",
                     GENERIC_READ, 1, 0);
    ObserveBuildings(g_game, ++g_observationTick);
    first.Enter();
    SetDate(600);
    Settle(600);
    Check("an_unconfirmed_load_in_stages_is_not_a_new_republic",
          g_confirmedLoadState == confirmed && Logged("was not recognised"));
    memset(&g_statsRuntimeFeatures, 0, sizeof(g_statsRuntimeFeatures));
}

// The published context, whatever the simulation has adopted.
const M1Context* PublishedContext()
{
    LONG index = g_m1PublishedContext;
    return index < 0 ? NULL : &g_m1Contexts[index];
}

bool PublishedFor(const char* folder, int next)
{
    const M1Context* context = PublishedContext();
    printf("  published: folder=%s next=%d\n", context ? context->folder : "none",
           context ? context->nextLogicalId : 0);
    return context && context->loadState == g_confirmedLoadState &&
           strcmp(context->folder, folder) == 0 && context->nextLogicalId == next;
}

void SaveThenLoad()
{
    static Town town;
    town.Init(6000.0f);
    town.Enter();
    StartWorlds();
    SetDate(300);
    Settle(300);
    // A republic that has never been saved, with 76 factories behind it.
    static M1IdentitySnapshot snapshot;
    strcpy_s(snapshot.folder, g_m1ActiveFolder);
    snapshot.nextLogicalId = 77;
    snapshot.identities[0].used = snapshot.identities[0].active = 1;
    snapshot.identities[0].logicalId = 76;
    snapshot.identities[0].generation = 1;
    bool prepared = Unsaved() && M1PersistIdentities(&snapshot);
    // Saved for the first time and loaded again before the reporter runs.
    SaveFiles("Quick", GENERIC_WRITE);
    SaveFiles("Quick", GENERIC_READ);
    PumpReporter();
    Check("loading_a_save_just_written_reads_its_own_table", prepared && PublishedFor("Quick", 77));

    // The link cannot be written: a directory is where its temporary file goes. Until it
    // can, the load has no context at all.
    char blocker[512];
    _snprintf_s(blocker, sizeof(blocker), _TRUNCATE, "%s\\stats\\Stuck", g_root);
    CreateDirectoryA(blocker, NULL);
    strcat_s(blocker, "\\factory_lineage.v1.tmp");
    CreateDirectoryA(blocker, NULL);
    int lineages = LineageFolders("factory") + LineageFolders("storage");
    SaveFiles("Stuck", GENERIC_WRITE);
    SaveFiles("Stuck", GENERIC_READ);
    for (int i = 0; i < 5; ++i) PumpReporter();
    bool waited = PublishedContext()->loadState != g_confirmedLoadState;
    RemoveDirectoryA(blocker);
    Sleep(SAVE_ASSOCIATION_RETRY_MS + 200);
    PumpReporter();
    Check("a_load_waits_for_its_link", waited && PublishedFor("Stuck", 77) &&
          lineages == LineageFolders("factory") + LineageFolders("storage"));

    // A promotion that fails half way leaves nothing behind.
    HistoryPersistenceLane lane = PersistenceLane<StorageLane>();
    char ignored[SAVE_FOLDER_CAPACITY];
    _snprintf_s(blocker, sizeof(blocker), _TRUNCATE, "%s\\stats\\HalfWay", g_root);
    CreateDirectoryA(blocker, NULL);
    _snprintf_s(blocker, sizeof(blocker), _TRUNCATE, "%s\\stats\\HalfWay\\storage", g_root);
    WriteAll(blocker, "x", 1);
    lineages = LineageFolders("storage");
    bool failed = !HistoryPersistenceAssociateSave(&lane, "HalfWay", "Elsewhere", ignored,
                                                   sizeof(ignored));
    Check("a_failed_promotion_leaves_nothing_behind", failed &&
          lineages == LineageFolders("storage"));
    memset(&g_statsRuntimeFeatures, 0, sizeof(g_statsRuntimeFeatures));
}

// --- review round 2: which building is this ------------------------------------------------------

// Five days, then the building is gone from the list without ever being seen demolished,
// then another of the same type stands in its place.
template <typename Lane, typename View, typename Fixture>
void Replaced(Fixture* before, Fixture* after)
{
    static View view;
    char folder[64], name[96];
    void* old[1] = { &before->building };
    void* fresh[1] = { &after->building };
    long long first = 0, last = 0;
    int days = 0;
    for (int variant = 0; variant < 3; ++variant)
    {
        static const char* const variants[] = { "after_an_absence", "at_once", "unseen_since_load" };
        const char* epoch = "20261222T000000000Z-00000009-00000001-1";
        _snprintf_s(folder, sizeof(folder), _TRUNCATE, "Replaced%d", variant);
        Lane::Init();
        Open<Lane>(1, folder, epoch, 730, old, 1);
        PlayDays<Lane>(1, folder, epoch, 730, 734, old, 1);
        long long load = 1;
        if (variant == 2)
        {
            load = 2;
            epoch = "20261222T000000000Z-00000009-00000001-2";
            Open<Lane>(load, folder, epoch, 734, old, 0);
        }
        if (variant != 1)
            for (int i = 0; i < 35; ++i) Lane::Tick(load, folder, epoch, 734, old, 0, 0.01);
        Lane::Pump();
        Lane::Tick(load, folder, epoch, 734, fresh, 1);
        bool inherited = false;
        memset(&view, 0, sizeof(view));
        if (Lane::Copy(fresh[0], &view)) { SpanOf(view, &first, &last, &days); inherited = days > 0; }
        PlayDays<Lane>(load, folder, epoch, 735, 738, fresh, 1);
        // And not after a restart either, when only the table can tell them apart.
        epoch = "20261223T000000000Z-00000009-00000001-1";
        Lane::Init();
        Open<Lane>(3, folder, epoch, 739, fresh, 1);
        memset(&view, 0, sizeof(view));
        bool copied = Lane::Copy(fresh[0], &view);
        if (copied) SpanOf(view, &first, &last, &days);
        printf("  %s %s: inherited=%d first=%lld last=%lld days=%d\n", Lane::Name(),
               variants[variant], inherited, first, last, days);
        _snprintf_s(name, sizeof(name), _TRUNCATE, "%s_replaced_%s_starts_afresh", Lane::Name(),
                    variants[variant]);
        Check(name, !inherited && copied && first >= 734 && last >= 737);
    }

    // A building that merely could not be read for a while is still the same one.
    const char* epoch = "20261222T000000000Z-00000009-00000002-1";
    Lane::Init();
    Open<Lane>(1, "Unreadable", epoch, 730, old, 1);
    PlayDays<Lane>(1, "Unreadable", epoch, 730, 734, old, 1);
    float completion = At<float>(&before->building, 0x604);
    At<float>(&before->building, 0x604) = NAN;
    for (int i = 0; i < 40; ++i) Lane::Tick(1, "Unreadable", epoch, 734, old, 1, 0.01);
    At<float>(&before->building, 0x604) = completion;
    PlayDays<Lane>(1, "Unreadable", epoch, 735, 737, old, 1);
    memset(&view, 0, sizeof(view));
    first = 0;
    if (Lane::Copy(old[0], &view)) SpanOf(view, &first, &last, &days);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "%s_unreadable_for_a_while_is_not_replaced",
                Lane::Name());
    Check(name, first >= 730 && first <= 731 && view.generation == 1);
}

// The same save is loaded again with the lane full. A building that was never tracked is
// now first in the list; the tracked ones follow, in another order.
template <typename Lane, typename View, typename Fixture>
void ReloadAtCap(Fixture* fixtures, int cap, long long firstDay = 730)
{
    static View view;
    static void* buildings[512];
    static void* reloaded[512];
    char name[96];
    for (int i = 0; i < cap; ++i) buildings[i] = &fixtures[i].building;
    reloaded[0] = &fixtures[cap].building;
    for (int i = 0; i < cap; ++i) reloaded[i + 1] = buildings[cap - 1 - i];
    Lane::Init();
    Open<Lane>(1, "Full", "20261222T000000000Z-0000000A-00000001-1", 730, buildings, cap);
    PlayDays<Lane>(1, "Full", "20261222T000000000Z-0000000A-00000001-1", 730, 732, buildings, cap);
    g_tick += 60; // what settling into the new context takes
    const char* epoch = "20261222T000000000Z-0000000A-00000001-2";
    Open<Lane>(2, "Full", epoch, 733, reloaded, cap + 1);
    PlayDays<Lane>(2, "Full", epoch, 733, 735, reloaded, cap + 1);
    int kept = 0;
    for (int i = 0; i < cap; ++i)
    {
        long long first = 0, last = 0;
        int days = 0;
        if (Lane::Copy(buildings[i], &view)) SpanOf(view, &first, &last, &days);
        kept += first == firstDay;
    }
    printf("  %s: kept=%d of %d\n", Lane::Name(), kept, cap);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "reload_at_the_cap_keeps_every_%s", Lane::Name());
    Check(name, kept == cap);
}

// --- review round 2: damaged and copied archives ---------------------------------------------------

bool AppendTo(const char* path, const char* text, size_t length)
{
    FILE* file = NULL;
    if (fopen_s(&file, path, "ab") != 0 || !file) return false;
    bool ok = fwrite(text, 1, length, file) == length;
    fclose(file);
    return ok;
}

// Two sessions from before epochs carried a date: 730-733, then 734-737. `tail` is written
// after one of them. Neither may cost the other a day.
void RankingSurvives(const char* folder, const char* claim, int damaged, const char* tail,
                     size_t length, bool chopLast)
{
    static Warehouse house;
    house.Init(&g_warehouseType, 21, 90.0f, 30.0f);
    void* buildings[1] = { &house.building };
    static const char* const epochs[2] = { "0000EEEE-00000001-1", "0000EEEE-00000002-1" };
    char path[512];
    for (int session = 0; session < 2; ++session)
    {
        char leaf[64];
        int start = 730 + session * 4;
        StorageLane::Init();
        Open<StorageLane>(session + 1, folder, epochs[session], start, buildings, 1);
        PlayDays<StorageLane>(session + 1, folder, epochs[session], start, start + 4, buildings, 1);
        _snprintf_s(leaf, sizeof(leaf), _TRUNCATE, "%s.jsonl", epochs[session]);
        LanePath(path, sizeof(path), folder, "storage", leaf);
        if (session == damaged) AppendTo(path, tail, length);
    }
    if (chopLast)
    {
        // The last row lost only its line ending. It is whole, and the replay shows it.
        static char text[1 << 17];
        size_t size = 0;
        ReadAll(path, text, sizeof(text), &size);
        WriteAll(path, text, size - 2);
    }
    StorageLane::Init();
    Open<StorageLane>(3, folder, "20261222T000000000Z-0000000B-00000001-1", 738, buildings, 1);
    long long first = 0, last = 0;
    int days = 0;
    memset(&g_view, 0, sizeof(g_view));
    if (StorageLane::Copy(&house.building, &g_view)) SpanOf(g_view, &first, &last, &days);
    printf("  %s: first=%lld last=%lld days=%d\n", folder, first, last, days);
    Check(claim, first == 730 && last == 737 && days == 8);
}

void DamagedRanking()
{
    const char* lie = "{\"schema\":1,\"y\":9999,\"d\":1,\n";
    RankingSurvives("LyingTail", "a_rejected_row_does_not_date_its_session", 0, lie, strlen(lie), false);
    static char noise[200000];
    memset(noise, 'x', sizeof(noise));
    for (size_t i = 5000; i < sizeof(noise); i += 5000) noise[i] = '\n';
    noise[sizeof(noise) - 1] = '\n';
    RankingSurvives("LongTail", "a_long_damaged_tail_does_not_hide_the_last_day", 1,
                    noise, sizeof(noise), false);
    RankingSurvives("Unterminated", "an_unterminated_row_dates_its_session", 0, "", 0, true);
}

// Days 100-109, then back to an older save for 104-106. Only the file times know which came
// last; they are believed exactly when they fit the uptimes in the file names.
void PlayOrder()
{
    static Warehouse house;
    house.Init(&g_warehouseType, 22, 95.0f, 10.0f);
    void* buildings[1] = { &house.building };
    static const char* const epochs[2] = { "00001111-00200000-1", "00001111-00800000-2" };
    static const int starts[2] = { 100, 104 }, ends[2] = { 110, 107 };
    for (int copied = 0; copied < 2; ++copied)
    {
        const char* folder = copied ? "Copied" : "Original";
        char path[512], leaf[64];
        for (int session = 0; session < 2; ++session)
        {
            house.entry.a = session ? 77.0f : 10.0f;
            StorageLane::Init();
            Open<StorageLane>(session + 1, folder, epochs[session], starts[session], buildings, 1);
            PlayDays<StorageLane>(session + 1, folder, epochs[session], starts[session],
                                  ends[session], buildings, 1);
            _snprintf_s(leaf, sizeof(leaf), _TRUNCATE, "%s.jsonl", epochs[session]);
            LanePath(path, sizeof(path), folder, "storage", leaf);
            // The original's last writes, an hour of play apart; or the copy's, in
            // directory order and a moment apart.
            unsigned long long written = 13400000000000ULL +
                (copied ? (unsigned)(1 - session) * 40ULL : session * 6400000ULL);
            SetFileAge(path, written * 10000ULL);
        }
        house.entry.a = 10.0f;
        StorageLane::Init();
        ClearLog();
        Open<StorageLane>(3, folder, "20261222T000000000Z-0000000C-00000001-1", 200, buildings, 1);
        long long first = 0, last = 0;
        int days = 0;
        memset(&g_view, 0, sizeof(g_view));
        if (StorageLane::Copy(&house.building, &g_view)) SpanOf(g_view, &first, &last, &days);
        double fifth = -1.0;
        for (int i = 0; i < g_view.dayCount; ++i)
            if (g_view.days[i].year * 365 + g_view.days[i].day == 105)
                fifth = g_view.days[i].values[0].quantity;
        printf("  %s: first=%lld last=%lld days=%d day105=%g\n", folder, first, last, days, fifth);
        if (copied) Check("unproven_file_times_do_not_order_sessions", first == 100 && last == 109 &&
                          days == 10 && fifth == 10.0 && Logged("not the originals"));
        else Check("proven_file_times_order_sessions", first == 100 && last == 106 && days == 7 &&
                   fifth == 77.0 && !Logged("not the originals"));
    }
}

template <typename Lane, typename View, typename Fixture>
void TornArchive(Fixture* plant, Fixture* stranger)
{
    static View view;
    static HeatHistoryHealth health;
    char path[512], sidecar[512], name[96];
    void* buildings[1] = { &plant->building };
    void* other[1] = { &stranger->building };
    const char* epoch = "20261222T000000000Z-0000000D-00000001-1";
    const char* second = "20261223T000000000Z-0000000D-00000001-1";
    long long first = 0, last = 0;
    int days = 0;
    for (int damage = 0; damage < 4; ++damage)
    {
        static const char* const labels[] = { "torn_rows", "corrupt_table", "missing_table",
                                              "locked_table" };
        char folder[64];
        _snprintf_s(folder, sizeof(folder), _TRUNCATE, "Torn%d", damage);
        Lane::Init();
        Open<Lane>(1, folder, epoch, 730, buildings, 1);
        PlayDays<Lane>(1, folder, epoch, 730, 735, buildings, 1);
        LanePath(path, sizeof(path), folder, Lane::Name(), "20261222T000000000Z-0000000D-00000001-1.jsonl");
        LanePath(sidecar, sizeof(sidecar), folder, Lane::Name(), "identities.v1");
        AppendTo(path, "{\"schema\":1,", 12);
        static char bytes[1 << 16];
        size_t length = 0;
        HANDLE lock = INVALID_HANDLE_VALUE;
        if (damage == 1)
        {
            ReadAll(sidecar, bytes, sizeof(bytes), &length);
            bytes[length - 1] ^= 0x40;
            WriteAll(sidecar, bytes, length);
        }
        if (damage == 2) DeleteFileA(sidecar);
        if (damage == 3)
            lock = CreateFileA(sidecar, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
        // Without a table the rows are nobody's, so another building must not get them.
        void** now = damage == 1 || damage == 2 ? other : buildings;
        Lane::Init();
        Open<Lane>(2, folder, second, 736, now, 1);
        bool waited = !Lane::Copy(now[0], &view);
        if (damage == 3)
        {
            CloseHandle(lock);
            Sleep(5200);
            Open<Lane>(2, folder, second, 736, now, 1);
        }
        PlayDays<Lane>(2, folder, second, 736, 741, now, 1);
        memset(&view, 0, sizeof(view));
        first = last = days = 0;
        if (Lane::Copy(now[0], &view)) SpanOf(view, &first, &last, &days);
        printf("  %s %s: id=%d first=%lld last=%lld days=%d\n", Lane::Name(), labels[damage],
               view.logicalId, first, last, days);
        bool isolated = now == other;
        _snprintf_s(name, sizeof(name), _TRUNCATE, "%s_survives_%s", Lane::Name(), labels[damage]);
        // Days that were only covered do not count: a lane that opens and measures
        // nothing has not survived.
        Check(name, last == 740 && days >= (isolated ? 4 : 8) &&
                    (isolated ? first >= 736 && view.logicalId == 2
                                             : first <= 731 && view.logicalId == 1) &&
                    (damage != 3 || waited));
    }
    // A clean save opened afterwards is healthy, whatever the last one was.
    Open<Lane>(3, "Clean", "20261224T000000000Z-0000000D-00000001-1", 730, buildings, 1);
    PlayDays<Lane>(3, "Clean", "20261224T000000000Z-0000000D-00000001-1", 730, 735, buildings, 1);
    bool healthy = Lane::Copy(buildings[0], &view);
    if (strcmp(Lane::Name(), "heat") == 0)
    {
        HeatHistoryGetHealth(&health);
        healthy = healthy && health.archiveHealthy;
    }
    else if (strcmp(Lane::Name(), "water") == 0)
    {
        WaterHistoryHealth water = {};
        WaterHistoryGetHealth(&water);
        healthy = healthy && water.archiveHealthy;
    }
    else
    {
        MineHistoryHealth mine = {};
        MineHistoryGetHealth(&mine);
        healthy = healthy && mine.archiveHealthy;
    }
    _snprintf_s(name, sizeof(name), _TRUNCATE, "%s_health_belongs_to_the_context", Lane::Name());
    Check(name, healthy && view.dayCount >= 5);
}

// Two plants ever had this anchor. Only one may be in the table, or the table is refused.
void HeatAnchorsStayUnique(HeatPlant* plant)
{
    static HeatRenderBuilding view;
    void* buildings[1] = { &plant->building };
    const char* epoch = "20261222T000000000Z-0000000E-00000001-1";
    HeatLane::Init();
    Open<HeatLane>(1, "Anchors", epoch, 730, buildings, 1);
    PlayDays<HeatLane>(1, "Anchors", epoch, 730, 732, buildings, 1);
    for (int i = 0; i < 35; ++i)
    {
        HeatDispatchContext context =
            MakeContext<HeatDispatchContext>(1, "Anchors", epoch, 732, 0.01);
        HeatHistoryBeginDispatch(&context);
        HeatHistoryEndDispatch();
    }
    PlayDays<HeatLane>(1, "Anchors", epoch, 733, 738, buildings, 1);
    HeatLane::Init();
    Open<HeatLane>(2, "Anchors", "20261223T000000000Z-0000000E-00000001-1", 739, buildings, 1);
    long long first = 0, last = 0;
    int days = 0;
    if (HeatLane::Copy(&plant->building, &view)) SpanOf(view, &first, &last, &days);
    HeatHistoryHealth health = {};
    HeatHistoryGetHealth(&health);
    Check("heat_table_survives_a_rebuilt_plant", health.archiveHealthy && first >= 733 &&
          last == 737);
}

// --- review round 2: factory ids ----------------------------------------------------------------------

void FactoryIds()
{
    static M1Context context;
    char directory[512], table[512], archive[512], lineage[512], pattern[600];
    _snprintf_s(directory, sizeof(directory), _TRUNCATE, "%s\\stats\\Ids", g_root);
    CreateDirectoryA(directory, NULL);
    _snprintf_s(table, sizeof(table), _TRUNCATE, "%s\\identities.tsv", directory);
    _snprintf_s(archive, sizeof(archive), _TRUNCATE, "%s\\old.jsonl", directory);
    _snprintf_s(lineage, sizeof(lineage), _TRUNCATE, "%s\\factory_lineage.v1", directory);
    _snprintf_s(pattern, sizeof(pattern), _TRUNCATE, "%s.corrupt-*", table);

    // The table knows F0001. F0002 was built and recorded; saving the table failed.
    static M1IdentitySnapshot snapshot;
    strcpy_s(snapshot.folder, "Ids");
    snapshot.nextLogicalId = 2;
    snapshot.identities[0].used = snapshot.identities[0].active = 1;
    snapshot.identities[0].logicalId = snapshot.identities[0].generation = 1;
    snapshot.identities[0].serializationIndex = 5;
    snapshot.identities[0].type = FACTORY_TYPE;
    const char* row = "{\"epoch\":\"old\",\"y\":1,\"d\":1,\"id\":\"F0002\",\"gen\":1,"
        "\"def\":\"mill\",\"out\":{\"steel\":7},\"in\":{},\"workers\":1,\"workers_needed\":1,"
        "\"factor\":1,\"completion\":1,\"ticks\":1,\"partial\":false}\n";
    bool prepared = M1PersistIdentities(&snapshot) && WriteAll(archive, row, strlen(row));
    bool loaded = M1LoadIdentities("Ids", &context);
    static IdentityRecord saved[MAX_IDENTITIES];
    memcpy(saved, g_identities, sizeof(saved));
    int savedNext = g_nextLogicalId;
    memcpy(g_identities, context.identities, sizeof(g_identities));
    g_nextLogicalId = context.nextLogicalId;
    RebuildFactoryIndex();
    FactorySample sample = {};
    sample.serializationIndex = 9; sample.quantizedX = 4000; sample.quantizedZ = 4000;
    bool matched = true, changed = false;
    AssignIdentity(&sample, FACTORY_TYPE, 1, &matched, &changed);
    memcpy(g_identities, saved, sizeof(saved));
    g_nextLogicalId = savedNext;
    RebuildFactoryIndex();
    printf("  stale table: identities=%d next=%d assigned=F%04d\n", context.identityCount,
           context.nextLogicalId, sample.logicalId);
    Check("a_stale_factory_table_reissues_no_id", prepared && loaded &&
          context.identityCount == 1 && !matched && sample.logicalId == 3);

    // The last generation there is, and then the last id. Whatever is issued must be readable.
    static M1IdentitySnapshot ceiling;
    memset(g_identities, 0, sizeof(g_identities));
    g_identities[0].used = g_identities[0].active = 1;
    g_identities[0].logicalId = 1;
    g_identities[0].generation = HISTORY_PERSISTENCE_MAX_GENERATION;
    g_identities[0].serializationIndex = 9;
    g_nextLogicalId = M1_MAX_LOGICAL_ID;
    RebuildFactoryIndex();
    FactorySample lastOne = {}, oneTooMany = {};
    lastOne.serializationIndex = 9; lastOne.quantizedX = 4000;
    oneTooMany.serializationIndex = 10; oneTooMany.quantizedX = 5000;
    AssignIdentity(&lastOne, FACTORY_TYPE, 1, &matched, &changed);
    AssignIdentity(&oneTooMany, FACTORY_TYPE, 1, &matched, &changed);
    strcpy_s(ceiling.folder, "Ceiling");
    memcpy(ceiling.identities, g_identities, sizeof(g_identities));
    ceiling.nextLogicalId = g_nextLogicalId;
    memcpy(g_identities, saved, sizeof(saved));
    g_nextLogicalId = savedNext;
    RebuildFactoryIndex();
    Check("the_last_generation_and_id_can_be_read_back", lastOne.logicalId == M1_MAX_LOGICAL_ID &&
          oneTooMany.logicalId == -1 && M1PersistIdentities(&ceiling) &&
          M1LoadIdentities("Ceiling", &context) && context.identityCount == 2 &&
          context.nextLogicalId == M1_MAX_LOGICAL_ID + 1);

    // Whatever cannot be established is waited for. No id is made up.
    HANDLE lock = CreateFileA(archive, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    bool refusedLocked = !M1LoadIdentities("Ids", &context);
    DeleteFileA(table);
    refusedLocked = refusedLocked && !M1LoadIdentities("Ids", &context);
    CloseHandle(lock);
    Check("an_unreadable_archive_issues_no_factory_id", refusedLocked &&
          M1LoadIdentities("Ids", &context) && context.nextLogicalId == 3);

    M1PersistIdentities(&snapshot);
    WriteAll(lineage, "FACTLINE1\n..\\elsewhere\n", 23);
    bool refusedLineage = !M1LoadIdentities("Ids", &context);
    DeleteFileA(lineage);
    Check("an_unresolved_lineage_issues_no_factory_id", refusedLineage &&
          M1LoadIdentities("Ids", &context) && context.nextLogicalId == 3);

    // A corrupt table that cannot be moved is still the only evidence there is.
    WriteAll(table, "garbage", 7);
    lock = CreateFileA(table, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    bool refusedMove = !M1LoadIdentities("Ids", &context) && CountFiles(pattern) == 0;
    CloseHandle(lock);
    Check("a_table_that_cannot_be_set_aside_is_not_replaced", refusedMove &&
          M1LoadIdentities("Ids", &context) && CountFiles(pattern) == 1);

    // Read in part, each of these used to pass.
    static const char* const forged[] = {
        "WRSR_IDENTITIES_V1\t3\r\n" ROW1 "END\t1\tXXXXINVALID\r\n",
        "WRSR_IDENTITIES_V1\t3\r\n" ROW1 "END\t1\r\n" ROW2,
        "WRSR_IDENTITIES_V1\t3\tsum\r\n" ROW1 "END\t1\r\n",
        "WRSR_IDENTITIES_V1\t3\r\n" ROW1 "END\t1",
        "WRSR_IDENTITIES_V1\t3x\r\n" ROW1 "END\t1\r\n",
        "WRSR_IDENTITIES_V1\t3\r\n1\t2147483647\t5\t10\t20\t6\t00000000000000AA\r\nEND\t1\r\n",
        "WRSR_IDENTITIES_V1\t2147483647\r\n" ROW1 "END\t1\r\n",
    };
    bool refused = true;
    for (int i = 0; i < (int)(sizeof(forged) / sizeof(forged[0])); ++i)
    {
        WriteAll(table, forged[i], strlen(forged[i]));
        M1IdentityTable verdict = M1ReadIdentities(table, &context);
        if (verdict != M1_IDENTITIES_CORRUPT || context.identityCount) refused = false;
    }
    Check("a_factory_table_is_read_whole_or_not_at_all", refused);

    HistoryPersistenceLane lane = PersistenceLane<StorageLane>();
    static HistoryPersistenceRow parsed;
    char huge[512];
    bool bounded = true;
    for (int i = 0; i < 2; ++i)
    {
        int length = _snprintf_s(huge, sizeof(huge), _TRUNCATE,
            "{\"schema\":1,\"kind\":\"storage\",\"epoch\":\"E1\",\"y\":1,\"d\":2,\"id\":\"S0001\","
            "\"gen\":%d,\"def\":\"warehouse\",\"stock\":{},\"capacity\":{},\"unit\":{},"
            "\"samples\":2,\"weight\":4,\"complete_scan_weight\":4,\"invalid_samples\":0,"
            "\"complete\":true,\"partial\":false}", i ? INT_MAX : 3);
        if (HistoryPersistenceParseSchema1Row(&lane, huge, (size_t)length, &parsed) != (i == 0))
            bounded = false;
    }
    Check("a_generation_with_no_successor_is_refused", bounded);
}

void ManyFactories()
{
    static TypeDesc mill;
    static Building mills[100];
    static void* list[100];
    static Entry output = { g_goods[2], 1.0f, 0.0f };
    InitType(&mill, "mill", FACTORY_TYPE);
    SetVector(&mill, 0x8C8, &output, &output + 1);
    for (int i = 0; i < 100; ++i)
    {
        InitBuilding(&mills[i], &mill, i, 7000.0f + i * 10.0f, 5.0f);
        list[i] = &mills[i];
    }
    StartWorlds();
    SetDate(400);
    At<void*>(g_game, g_buildingsBegin) = list;
    At<void*>(g_game, g_buildingsEnd) = list + 100;
    for (int i = 0; i < 160; ++i)
    {
        ObserveBuildings(g_game, ++g_observationTick);
        if (i % 4 == 0) PumpReporter();
    }
    bool distinct = g_renderFactoryCount == 100;
    for (int i = 0; distinct && i < 100; ++i)
        distinct = g_renderFactories[i].building == &mills[i] &&
                   g_renderFactories[i].logicalId > 0 && g_renderFactories[i].outputCount == 1;
    Check("every_factory_can_be_opened", distinct);

    // One dispatch in three has a building list that cannot be walked.
    g_statsRuntimeFeatures.acceptedFlow = 1;
    InterlockedExchange(&g_transactionCaptureEnabled, 1);
    bool counted = false;
    for (int tick = 0; tick < 3; ++tick)
    {
        Applied coal = {};
        coal.amount = 5.0f; coal.resource = g_goods[2];
        ResetTransactionFrame();
        ApplyTransaction(&mills[0], &coal, 1);
        CloseTransactionFrame();
        SetDate(401);
        At<void*>(g_game, g_buildingsEnd) = (char*)(list + 100) + (tick == 1 ? 4 : 0);
        ObserveBuildings(g_game, ++g_observationTick);
        if (tick == 0) counted = g_m1Buckets[0].acceptedOutputCount == 1;
    }
    InterlockedExchange(&g_transactionCaptureEnabled, 0);
    Check("a_dispatch_nothing_was_sampled_in_leaves_no_accepted_total", counted &&
          g_m1Buckets[0].used && g_m1Buckets[0].acceptedOutputCount == 0 &&
          g_m1Buckets[0].ticks == 2);

    // The unwalkable list is the first of day 403. Day 402 is whole; day 403 is not.
    auto dispatch = [&](int day, bool walkable)
    {
        Applied coal = {};
        coal.amount = 5.0f; coal.resource = g_goods[2];
        ResetTransactionFrame();
        ApplyTransaction(&mills[0], &coal, 1);
        CloseTransactionFrame();
        SetDate(day);
        At<void*>(g_game, g_buildingsEnd) = (char*)(list + 100) + (walkable ? 0 : 4);
        ObserveBuildings(g_game, ++g_observationTick);
        for (int i = 0; i < M1_MAX_BUCKETS; ++i)
            if (g_m1Buckets[i].used && g_m1Buckets[i].building == &mills[0])
                return g_m1Buckets[i].acceptedOutputCount;
        return -1;
    };
    InterlockedExchange(&g_transactionCaptureEnabled, 1);
    dispatch(402, true);
    bool whole = dispatch(402, true) == 1 && dispatch(403, false) == 1;
    Check("a_gap_after_midnight_does_not_touch_the_day_before", whole &&
          g_m1BucketDay == 402 % 365);
    int first = dispatch(403, true), second = dispatch(403, true), next = dispatch(404, true);
    Check("a_gap_on_the_first_tick_of_a_day_is_not_forgotten", !first && !second && next == 1);
    // The factory's own type cannot be read for one tick.
    At<void*>(&mills[0], g_buildingTypeDesc) = (void*)1;
    int missed = dispatch(404, true);
    At<void*>(&mills[0], g_buildingTypeDesc) = &mill;
    int after = dispatch(404, true);
    next = dispatch(405, true);
    Check("a_factory_whose_type_is_unreadable_has_a_gap", !missed && !after && next == 1);
    InterlockedExchange(&g_transactionCaptureEnabled, 0);
    memset(&g_statsRuntimeFeatures, 0, sizeof(g_statsRuntimeFeatures));
}

// --- review round 3: reused slots, small towns ---------------------------------------------------

TypeDesc g_mill;
void InitMill(Building* mill, int serial, float x, float factor)
{
    static Entry coal = { g_goods[2], 1.0f, 0.0f };
    InitType(&g_mill, "mill", FACTORY_TYPE);
    SetVector(&g_mill, 0x8C8, &coal, &coal + 1);
    InitBuilding(mill, &g_mill, serial, x, 5.0f);
    At<float>(mill, 0xDDC) = factor;
}

void ObserveRepublic(int day, int ticks)
{
    SetDate(day);
    At<void*>(g_game, g_buildingsBegin) = g_republic;
    At<void*>(g_game, g_buildingsEnd) = g_republic + g_republicCount;
    for (int i = 0; i < ticks; ++i) ObserveBuildings(g_game, ++g_observationTick);
}

// What the chart of an open factory gets from disk: the same request, the same two passes.
struct FactoryDays { int count; int first, last; double coal; };
FactoryDays ReadFactoryDays(void* building, StatsRenderDailyFrame* lastFrame = NULL)
{
    static M1HistoryReader reader;
    static M1HistoryRequest request;
    FactoryDays days = {};
    memset(&request, 0, sizeof(request));
    strcpy_s(request.folder, sizeof(request.folder), g_m1ActiveFolder);
    request.cutoffYear = 1000;
    request.render.loadState = g_m1ActiveLoadState;
    request.render.startOrdinal = request.render.endOrdinal = -1;
    for (int i = 0; i < g_renderFactoryCount; ++i)
        if (g_renderFactories[i].building == building)
            request.render.factory = g_renderFactories[i];
    if (request.render.factory.logicalId <= 0) return days;
    M1HistoryStartReader(&reader, &request);
    char line[4096];
    for (int phase = 0; phase < 2; ++phase)
    {
        for (reader.fileIndex = 0; reader.fileIndex < reader.fileCount; ++reader.fileIndex)
        {
            FILE* file = NULL;
            fopen_s(&file, reader.paths[reader.fileIndex], "rb");
            for (int number = 1; file && fgets(line, sizeof(line), file); ++number)
                M1HistoryParseLine(&reader, line, reader.epochs[reader.fileIndex], number);
            if (file) fclose(file);
        }
        if (!phase && !M1HistoryBeginAggregation(&reader)) break;
    }
    days.count = reader.factories[0].count;
    for (int i = 0; i < days.count; ++i)
    {
        const StatsRenderDailyFrame& frame = reader.factories[0].days[i].frame;
        int ordinal = frame.year * 365 + frame.day;
        if (!i || ordinal < days.first) days.first = ordinal;
        if (!i || ordinal > days.last) days.last = ordinal;
        if (frame.outputCount) days.coal += frame.outputs[0].quantity;
    }
    if (days.count && lastFrame)
    {
        M1HistoryFinalizeFrame(&reader.factories[0], days.count - 1);
        *lastFrame = reader.factories[0].days[days.count - 1].frame;
    }
    M1HistoryCloseReader(&reader);
    return days;
}

bool FileHas(const char* path, const char* text)
{
    static char bytes[1 << 17];
    size_t length = 0;
    if (!ReadAll(path, bytes, sizeof(bytes) - 1, &length)) return false;
    bytes[length] = 0;
    return strstr(bytes, text) != NULL;
}

// The reporter is held up while the player leaves a republic, saves a new one over its
// slot and loads that. Everything the old one still had queued, and the days it had not
// closed, belong to the old one. `early` saves the new republic before it has a context.
void ReusedSlot(const char* label, const wchar_t* spelling, const wchar_t* respelt, bool early)
{
    char slot[SAVE_FOLDER_CAPACITY] = {};
    CopyCanonicalSavePart(spelling, wcslen(spelling), slot, sizeof(slot));
    static Building mills[2], fresh;
    static Warehouse house, freshHouse;
    InitMill(&mills[0], 1, 7000.0f, 1.0f);
    InitMill(&mills[1], 2, 7100.0f, 1.0f);
    InitMill(&fresh, 3, 7000.0f, 0.0f); // same place, same recipe, another republic
    house.Init(&g_warehouseType, 4, 7200.0f, 50.0f);
    freshHouse.Init(&g_warehouseType, 4, 7200.0f, 70.0f);
    g_republic[0] = &mills[0]; g_republic[1] = &house.building;
    g_republicCount = 2;
    StartWorlds();
    SaveFilesAs(spelling, GENERIC_READ);
    Settle(700);
    RunRepublic(701, 703);
    FactoryDays before = ReadFactoryDays(&mills[0]);
    char epoch[M1_EPOCH_CAPACITY], old[SAVE_FOLDER_CAPACITY] = {}, now[SAVE_FOLDER_CAPACITY] = {};
    strcpy_s(epoch, g_m1ActiveEpoch);
    bool prepared = strcmp(g_m1ActiveFolder, slot) == 0 && before.count >= 2 && before.coal > 0 &&
                    M1ResolveFolder(slot, old, sizeof(old));
    g_republic[2] = &mills[1];
    g_republicCount = 3;
    ObserveRepublic(704, 4); // nothing is written from here on
    ObserveRepublic(705, 4);

    g_republic[0] = &fresh; g_republic[1] = &freshHouse.building;
    g_republicCount = 2;
    ObserveRepublic(705, early ? 1 : 0);
    if (!early)
    {
        for (int i = 0; i < 40; ++i) ObserveRepublic(705, 1); // named, but nobody has written a line
        prepared = prepared && WorldNamedUnsaved();
    }
    SaveFilesAs(respelt, GENERIC_WRITE);
    SaveFilesAs(spelling, GENERIC_READ);
    PumpReporter();
    char name[96];
    const M1Context* context = PublishedContext();
    _snprintf_s(name, sizeof(name), _TRUNCATE, "%s_slot_opens_with_the_new_republics_table", label);
    Check(name, prepared && PublishedFor(slot, 1) && context->identityCount == 0);
    Settle(705);
    RunRepublic(706, 708);
    FactoryDays days = ReadFactoryDays(&fresh);
    M1ResolveFolder(slot, now, sizeof(now));
    char oldRows[512], newRows[512];
    _snprintf_s(oldRows, sizeof(oldRows), _TRUNCATE, "%s\\stats\\%s\\%s.jsonl", g_root, old, epoch);
    _snprintf_s(newRows, sizeof(newRows), _TRUNCATE, "%s\\stats\\%s\\%s.jsonl", g_root, now, epoch);
    printf("  %s: days=%d first=%d last=%d coal=%g\n", slot, days.count, days.first, days.last,
           days.coal);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "%s_slot_shows_no_old_factory_days", label);
    Check(name, prepared && strcmp(g_m1ActiveFolder, slot) == 0 && days.count >= 2 &&
          days.first >= 705 && days.last == 707 && days.coal == 0.0);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "%s_slot_leaves_the_old_rows_where_they_were", label);
    Check(name, prepared && strcmp(old, now) != 0 && FileHas(oldRows, "\"y\":1,\"d\":338,") &&
          FileHas(oldRows, "\"y\":1,\"d\":340,") && FileHas(oldRows, "\"id\":\"F0002\"") &&
          !FileHas(newRows, "\"y\""));
    long long first = 0, last = 0;
    int observed = 0;
    bool visible = Visible(&freshHouse.building, &first, &last, &observed);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "%s_slot_shows_no_old_warehouse_days", label);
    Check(name, visible && first >= 705 && last == 707 && g_view.logicalId == 1);
    memset(&g_statsRuntimeFeatures, 0, sizeof(g_statsRuntimeFeatures));
}

// The same for one lane by itself: five days on disk, two more queued, one still open.
template <typename Lane, typename View, typename Fixture>
void ReusedLaneSlot(Fixture* before, Fixture* second, Fixture* after)
{
    static View view;
    const char* epoch = "20261222T000000000Z-0000000F-00000001-1";
    const char* next = "20261222T000000000Z-0000000F-00000001-2";
    void* old[2] = { &before->building, &second->building };
    void* fresh[1] = { &after->building };
    char folder[64], source[64], path[512], text[256] = {}, name[96];
    _snprintf_s(folder, sizeof(folder), _TRUNCATE, "Reused%s", Lane::Name());
    _snprintf_s(source, sizeof(source), _TRUNCATE, "Fresh%s", Lane::Name());
    Lane::Init();
    Open<Lane>(1, folder, epoch, 730, old, 2);
    PlayDays<Lane>(1, folder, epoch, 730, 733, old, 2);
    for (int day = 734; day <= 736; ++day)
        for (int tick = 0; tick < 4; ++tick) Lane::Tick(1, folder, epoch, day, old, 2);
    bool linked = Lane::Associate(source, folder, 1);
    Open<Lane>(2, folder, next, 736, fresh, 1);
    PlayDays<Lane>(2, folder, next, 736, 740, fresh, 1);
    memset(&view, 0, sizeof(view));
    long long first = 0, last = 0;
    int days = 0;
    if (Lane::Copy(fresh[0], &view)) SpanOf(view, &first, &last, &days);
    printf("  reused %s: id=%d first=%lld last=%lld days=%d\n", Lane::Name(), view.logicalId, first,
           last, days);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "reused_%s_slot_shows_no_old_days", Lane::Name());
    Check(name, linked && days >= 3 && first >= 736 && last == 739 && view.logicalId == 1);
    LanePath(path, sizeof(path), folder, Lane::Name(), "20261222T000000000Z-0000000F-00000001-1.jsonl");
    bool kept = FileHas(path, "\"y\":2,\"d\":5,");
    LanePath(path, sizeof(path), folder, Lane::Name(), "lineage.v1");
    size_t length = 0;
    ReadAll(path, text, sizeof(text) - 1, &length);
    char* lineage = strchr(text, '\n');
    if (lineage && strchr(++lineage, '\n')) *strchr(lineage, '\n') = 0;
    LanePath(path, sizeof(path), lineage ? lineage : "?", Lane::Name(),
             "20261222T000000000Z-0000000F-00000001-1.jsonl");
    _snprintf_s(name, sizeof(name), _TRUNCATE, "reused_%s_slot_leaves_the_old_rows_where_they_were",
                Lane::Name());
    Check(name, kept && lineage && !FileHas(path, "\"y\""));
}

template <typename Lane>
void ReusedTable()
{
    static HistoryPersistenceIdentity identities[STORAGE_MAX_BUILDINGS];
    char folder[64], name[96];
    int next = 0;
    _snprintf_s(folder, sizeof(folder), _TRUNCATE, "Reused%s", Lane::Name());
    _snprintf_s(name, sizeof(name), _TRUNCATE, "reused_%s_slot_has_only_the_new_buildings",
                Lane::Name());
    Check(name, LoadTable<Lane>(folder, identities, &next) == 1 && next == 2);
}

// Slots are Windows folders: QUICK is Quick. And a save too many must not leave its slot
// readable under whatever it was linked to before.
void PendingSlots()
{
    static Town town;
    town.Init(8000.0f);
    town.Enter();
    StartWorlds();
    // A save that already has a table, under the names used below.
    static M1IdentitySnapshot snapshot;
    static const char* const slots[] = { "Cased", "Overflow" };
    for (int i = 0; i < 2; ++i)
    {
        strcpy_s(snapshot.folder, slots[i]);
        snapshot.nextLogicalId = 5;
        M1PersistIdentities(&snapshot);
    }
    SetDate(300);
    Settle(300);
    strcpy_s(snapshot.folder, g_m1ActiveFolder);
    snapshot.nextLogicalId = 77;
    bool prepared = Unsaved() && M1PersistIdentities(&snapshot);
    char blocker[512];
    _snprintf_s(blocker, sizeof(blocker), _TRUNCATE, "%s\\stats\\Locked", g_root);
    CreateDirectoryA(blocker, NULL);
    strcat_s(blocker, "\\factory_lineage.v1.tmp");
    CreateDirectoryA(blocker, NULL);

    SaveFiles("Locked", GENERIC_WRITE);
    PumpReporter(); // fails, and everything behind it waits
    SaveFiles("Cased", GENERIC_WRITE);
    SaveFiles("CASED", GENERIC_READ);
    for (int i = 0; i < 5; ++i) PumpReporter();
    bool waited = PublishedContext()->loadState != g_confirmedLoadState;
    RemoveDirectoryA(blocker);
    Sleep(SAVE_ASSOCIATION_RETRY_MS + 200);
    PumpReporter();
    Check("a_slot_is_the_same_slot_in_any_case", prepared && waited && PublishedFor("CASED", 77));

    CreateDirectoryA(blocker, NULL);
    Settle(300);
    LONG dropped = g_saveLineageDropped;
    SaveFiles("Locked", GENERIC_WRITE);
    PumpReporter();
    for (int i = 1; i < SAVE_LINEAGE_EVENT_CAPACITY; ++i)
    {
        char folder[32];
        _snprintf_s(folder, sizeof(folder), _TRUNCATE, "Filler%d", i);
        SaveFiles(folder, GENERIC_WRITE);
    }
    bool full = g_saveLineageDropped == dropped;
    SaveFiles("Overflow", GENERIC_WRITE);
    full = full && g_saveLineageDropped == dropped + 1;
    SaveFiles("OVERFLOW", GENERIC_READ);
    PumpReporter();
    RemoveDirectoryA(blocker);
    Sleep(SAVE_ASSOCIATION_RETRY_MS + 200);
    for (int i = 0; i < 5; ++i) PumpReporter();
    bool fenced = g_saveLineageRead == g_saveLineageWrite &&
                  PublishedContext()->loadState != g_confirmedLoadState;
    Check("a_lost_save_is_not_read_under_its_old_link", full && fenced);
    // Saving over it again, from a republic that has a history, puts it right.
    SaveFiles("Cased", GENERIC_READ);
    Settle(300);
    SaveFiles("Overflow", GENERIC_WRITE);
    SaveFiles("Overflow", GENERIC_READ);
    PumpReporter();
    Check("a_lost_slot_recovers_when_it_is_saved_again", PublishedFor("Overflow", 77));
    memset(&g_statsRuntimeFeatures, 0, sizeof(g_statsRuntimeFeatures));
}

// Folders an earlier version named by a hash of the spelling, before case was folded.
void FoldedSlots()
{
    static const wchar_t* const same[][2] = {
        { L"Caf\x00E9", L"CAF\x00E9" }, { L"Caf\x00E9", L"caf\x00C9" },
        { L"\x0413\x043E\x0440\x043E\x0434 1", L"\x0433\x041E\x0420\x043E\x0434 1" } };
    static const wchar_t* const apart[][2] = {
        { L"Caf\x00E9", L"Caf\x00E8" }, { L"\x0131", L"i" }, { L"\x017F", L"s" } };
    char a[SAVE_FOLDER_CAPACITY], b[SAVE_FOLDER_CAPACITY];
    bool folded = true, distinct = true;
    for (int i = 0; i < 3; ++i)
    {
        folded = CopyCanonicalSavePart(same[i][0], wcslen(same[i][0]), a, sizeof(a)) &&
                 CopyCanonicalSavePart(same[i][1], wcslen(same[i][1]), b, sizeof(b)) &&
                 SameSaveSlot(a, b) && folded;
        printf("  %s = %s\n", a, b);
        distinct = CopyCanonicalSavePart(apart[i][0], wcslen(apart[i][0]), a, sizeof(a)) &&
                   CopyCanonicalSavePart(apart[i][1], wcslen(apart[i][1]), b, sizeof(b)) &&
                   !SameSaveSlot(a, b) && distinct;
    }
    CopyCanonicalSavePart(L"QUICK", 5, a, sizeof(a));
    Check("spellings_of_one_folder_are_one_slot", folded && strcmp(a, "QUICK") == 0);
    Check("two_folders_are_two_slots", distinct);

    static Town town;
    town.Init(9500.0f);
    town.Enter();
    StartWorlds();
    // Two spellings were two histories. Whichever is met first is the slot's; the other is
    // left where it is and never merged into it.
    static M1IdentitySnapshot snapshot;
    static const wchar_t* const spellings[2] = { L"Zo\x00EB", L"ZO\x00EB" };
    char old[2][SAVE_FOLDER_CAPACITY], slot[SAVE_FOLDER_CAPACITY], path[2][512];
    CopyCanonicalSavePart(spellings[0], 3, slot, sizeof(slot));
    for (int i = 0; i < 2; ++i)
    {
        CopyCanonicalSavePart(spellings[i], 3, old[i], sizeof(old[i]), false);
        strcpy_s(snapshot.folder, old[i]);
        snapshot.nextLogicalId = 8 + i;
        M1PersistIdentities(&snapshot);
        _snprintf_s(path[i], sizeof(path[i]), _TRUNCATE, "%s\\stats\\%s", g_root, old[i]);
    }
    bool prepared = GetFileAttributesA(path[0]) != INVALID_FILE_ATTRIBUTES &&
                    GetFileAttributesA(path[1]) != INVALID_FILE_ATTRIBUTES;
    ClearLog();
    SaveFilesAs(spellings[0], GENERIC_READ);
    Settle(300);
    bool followed = PublishedFor(slot, 8);
    SaveFilesAs(spellings[1], GENERIC_READ);
    Settle(300);
    char respelt[SAVE_FOLDER_CAPACITY];
    CopyCanonicalSavePart(spellings[1], 3, respelt, sizeof(respelt));
    Check("history_under_an_old_slot_name_is_kept", prepared && followed && PublishedFor(respelt, 8) &&
          GetFileAttributesA(path[0]) == INVALID_FILE_ATTRIBUTES && Logged("renamed"));
    Check("two_old_names_are_not_merged", GetFileAttributesA(path[1]) != INVALID_FILE_ATTRIBUTES &&
          Logged("the new name is in use"));
    memset(&g_statsRuntimeFeatures, 0, sizeof(g_statsRuntimeFeatures));
}

// A walk that meets a plant and cannot read it. Four ticks a day; on one of them something is
// wrong with the first plant. The second is never touched.
void WaterGaps(WaterPlant* plants, TypeDesc* definitions)
{
    static WaterRenderBuilding view;
    static TypeDesc stray;
    stray = definitions[0]; // the same, and not in the game's registry
    void* noAccess = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
    char* first = (char*)&plants[0].building;
    enum { POINTER, STRAY, FAULT, NOTHING, PAUSED };
    auto day = [&](int ordinal, int wrong, int badTick, int ticks = 4)
    {
        SetDate(ordinal);
        for (int tick = 0; tick < ticks; ++tick)
        {
            bool bad = tick == badTick || ticks > 4;
            double step = g_step;
            if (bad && (wrong == POINTER || wrong == PAUSED)) At<void*>(first, 0x318) = (void*)1;
            if (bad && wrong == PAUSED) g_step = 0.0;
            if (bad && wrong == STRAY) At<void*>(first, 0x318) = &stray;
            if (bad && wrong == FAULT) At<void*>(first, 0x318) = noAccess;
            At<void*>(g_game, g_buildingsBegin) = g_republic;
            At<void*>(g_game, g_buildingsEnd) = g_republic + g_republicCount;
            ObserveBuildings(g_game, ++g_observationTick);
            At<void*>(first, 0x318) = &definitions[0];
            g_step = step;
        }
        PumpReporter();
    };
    day(714, NOTHING, -1);
    day(715, POINTER, 2);
    day(716, STRAY, 1);
    day(717, FAULT, 3);
    day(718, NOTHING, -1);
    day(719, PAUSED, 2);
    day(720, POINTER, 0); // before the day's first good tick
    day(721, NOTHING, -1);
    day(722, POINTER, 0, 40);
    day(723, NOTHING, -1);
    day(724, NOTHING, -1);
    auto whole = [&](int plant, int ordinal)
    {
        const WaterRenderDay* found = WaterDay(&plants[plant].building, &view, ordinal);
        return found ? found->rateValid && !found->partial ? 1 : 0 : -1;
    };
    bool others = true;
    for (int ordinal = 715; ordinal <= 723; ++ordinal) others = others && whole(1, ordinal) == 1;
    printf("  gaps: pointer=%d stray=%d fault=%d clean=%d paused=%d first=%d clean=%d long=%d\n",
           whole(0, 715), whole(0, 716), whole(0, 717), whole(0, 718), whole(0, 719), whole(0, 720),
           whole(0, 721), whole(0, 722));
    Check("a_plant_whose_type_is_unreadable_has_a_gap", !whole(0, 715));
    Check("a_plant_outside_the_registry_has_a_gap", !whole(0, 716));
    Check("a_plant_that_faults_has_a_gap", !whole(0, 717));
    Check("a_gap_before_the_first_good_tick_counts", !whole(0, 720));
    Check("a_plant_unread_in_a_pause_has_no_gap", whole(0, 719) == 1);
    Check("a_skipped_plant_costs_no_other_day_or_plant", others && whole(0, 718) == 1 &&
          whole(0, 721) == 1 && whole(0, 723) == 1);
    Check("a_plant_skipped_for_long_is_still_the_same", !whole(0, 722) && view.generation == 1);
    VirtualFree(noAccess, 0, MEM_RELEASE);
}

// The whole path: the game's registries, a dispatch, a save under a new name, a load of it.
void WaterRepublic()
{
    static unsigned char registry[61][0x380];
    static TypeDesc definitions[2];
    static WaterPlant plants[2];
    static WaterRenderBuilding view;
    for (int i = 0; i < 61; ++i) strcpy_s((char*)registry[i], 64, kM1ResourceNames[i]);
    static Entry in = { registry[49], 2.6f, 0.0f }, out = { registry[48], 24.0f, 0.0f };
    for (int i = 0; i < 2; ++i)
    {
        InitType(&definitions[i], i ? "sewage_treatment_big" : "water_treatment_big", 97 + i);
        SetVector(&definitions[i], 0x898, &in, &in + 1);
        SetVector(&definitions[i], 0x8C8, &out, &out + 1);
        At<int>(&definitions[i], 0xA1C) = 10;
        plants[i].Init(i, 100.0f + i * 50.0f, &definitions[i]);
        g_republic[i] = &plants[i].building;
    }
    g_republicCount = 2;
    SetVector(g_exeBase, g_resourceVector, registry, registry + 61);
    SetVector(g_exeBase, g_descriptorVector, definitions, definitions + 2);
    StartWorlds();
    WaterLane::Init();
    g_statsRuntimeFeatures.water = 1;
    SaveFiles("Reservoir", GENERIC_READ);
    Settle(700);
    RunRepublic(701, 706);
    SaveFiles("ReservoirTwo", GENERIC_WRITE);
    RunRepublic(707, 710);
    SaveFiles("ReservoirTwo", GENERIC_READ);
    Settle(710);
    RunRepublic(711, 714);
    long long first = 0, last = 0;
    int days = 0;
    bool both = true;
    for (int i = 0; i < 2; ++i)
    {
        memset(&view, 0, sizeof(view));
        both = WaterLane::Copy(&plants[i].building, &view) && view.treatmentKind == 97 + i && both;
        SpanOf(view, &first, &last, &days);
        printf("  republic %d: id=%d first=%lld last=%lld days=%d\n", i, view.logicalId, first, last, days);
        both = both && first <= 701 && last == 713 && days >= 10 && view.generation == 1;
    }
    Check("a_treatment_plant_keeps_its_history_under_a_new_save_name", both &&
          strcmp(g_m1ActiveFolder, "ReservoirTwo") == 0 && LineageFolders("water") >= 1);
    WaterGaps(plants, definitions);

    // Another republic is saved over the slot while the lane is off. On again, it must not show
    // the plants that stood in the same places in the old one.
    SaveFiles("Dam", GENERIC_WRITE);
    RunRepublic(725, 726);
    bool old = WaterDay(&plants[0].building, &view, 712) != NULL;
    WaterHistoryConfig off = {};
    WaterHistoryInit(H, &off);
    g_statsRuntimeFeatures.water = 0;
    SaveFiles("Desert", GENERIC_READ);
    Settle(730);
    RunRepublic(731, 734);
    SaveFiles("Dam", GENERIC_WRITE);
    RunRepublic(735, 736);
    WaterLane::Init();
    g_statsRuntimeFeatures.water = 1;
    SaveFiles("Dam", GENERIC_READ);
    Settle(737);
    RunRepublic(738, 740);
    Check("water_switched_off_does_not_keep_the_slot_for_the_old_republic", old &&
          strcmp(g_m1ActiveFolder, "Dam") == 0 && !WaterDay(&plants[0].building, &view, 712) &&
          WaterDay(&plants[0].building, &view, 739) && WaterDay(&plants[0].building, &view, 739)->rateValid);
    SetVector(g_exeBase, g_resourceVector, NULL, NULL);
    SetVector(g_exeBase, g_descriptorVector, NULL, NULL);
    memset(&g_statsRuntimeFeatures, 0, sizeof(g_statsRuntimeFeatures));
}

// A train of one engine and one wagon that brings 9 t of the 10 it has room for from a plant to a shop, once a day.
struct DailyTrain
{
    static const size_t kVehicle = PF_V_TYPE + 0x10, kType = PF_VT_CAPACITY + 0x10;
    unsigned char engine[kVehicle], wagon[kVehicle], engineType[kType], wagonType[kType];
    unsigned char stops[3][PF_STOP_STRIDE];
    void *listed[1], *coupled[1], *route[3];
    Entry cargo[1];
    Building* office;

    void Init(Building* home, Building* source, Building* destination, void* good)
    {
        memset(this, 0, sizeof(*this));
        office = home;
        At<int>(engineType, PF_VT_CLASS) = PF_VT_CLASS_LOCOMOTIVE;
        At<int>(engineType, PF_VT_KIND) = PF_VT_KIND_NONE;
        At<int>(wagonType, PF_VT_CLASS) = PF_VT_CLASS_WAGON;
        At<float>(wagonType, PF_VT_CAPACITY) = 10.0f; // kind 0
        At<float>(good, PF_R_COEFFICIENT) = 1.0f;
        At<void*>(engine, PF_V_TYPE) = engineType;
        At<void*>(engine, PF_V_HOME) = home;
        At<void*>(wagon, PF_V_TYPE) = wagonType;
        At<void*>(wagon, PF_V_PARENT) = engine;
        listed[0] = engine; coupled[0] = wagon;
        SetVector(home, PF_B_MACHINES_BEGIN, listed, listed + 1);
        cargo[0] = { good, 0.0f, 1.0f };
        SetVector(wagon, PF_V_CARGO_BEGIN, cargo, cargo + 1);
        route[0] = source; route[1] = destination; route[2] = home;
        stops[0][PF_D_ACTIVE] = 1;
        stops[1][PF_D_UNLOAD + PF_D_ACTIVE] = 1;
        SetVector(engine, PF_V_ROUTE_BEGIN, route, route + 3);
        SetVector(engine, PF_V_STOPS_BEGIN, stops, stops + 3);
        Drive(0);
    }
    // On the first tick of a day it is home, on the third it is loaded, and on the last unloaded.
    void Drive(int tick)
    {
        At<void*>(engine, PF_V_STANDS_IN) = tick ? NULL : office;
        SetVector(engine, PF_V_TRAILERS_BEGIN, tick ? coupled : NULL, tick ? coupled + 1 : NULL);
        cargo[0].a = tick == 2 ? 9.0f : 0.0f;
    }
};

// Power plants, a shop, a farm, a road and a train distribution office, a container stand, technical services and
// a construction office through the whole of stats.cpp: what the transaction hook caught, the walk over the game's
// list, a save under a new name and a load of it. The job tickets of the train office go with them.
void PanelRepublic()
{
    enum { TICKETS = PANEL_FAMILIES, KINDS }; // the tickets are one lane more than the families
    static DailyTrain train;
    static DoJobTicketSnapshot jobs;
    static unsigned char registry[61][0x380];
    static TypeDesc definitions[8];
    static Building plant, idle, shop, farm, office, stand, services, yard, rail;
    static LaneRenderBuilding view;
    static Entry shelf[1], room[1], trash[1];
    static Record record, container;
    for (int i = 0; i < 61; ++i) strcpy_s((char*)registry[i], 64, kM1ResourceNames[i]);
    void* electric = registry[NativeResourceSlot("eletric")];
    void* coal = registry[NativeResourceSlot("coal")];
    At<int>(electric, 0x44) = -2;
    static Entry makes = { electric, 1400.0f, 0.0f }, burns = { coal, 24.0f, 0.0f };
    InitType(&definitions[0], "powerplant_coal", PF_POWER_PLANT);
    SetVector(&definitions[0], 0x8C8, &makes, &makes + 1);
    SetVector(&definitions[0], 0x898, &burns, &burns + 1);
    InitType(&definitions[1], "shop_grocerystore", PF_SHOP);
    At<int>(&definitions[1], 0xA1C) = 15;
    InitType(&definitions[2], "farm", PF_FARM);
    InitType(&definitions[3], "distribution_office_small", PF_DISTRIBUTION);
    InitType(&definitions[4], "bigcontainerstand", PF_TRASH_STAND);
    InitType(&definitions[5], "technical_services", PF_TECHNICAL);
    InitType(&definitions[6], "construction_office", PF_CONSTRUCTION);
    InitType(&definitions[7], "distribution_office_rail", PF_RAIL_DISTRIBUTION);
    InitBuilding(&plant, &definitions[0], 0, 10.0f, 5.0f);
    InitBuilding(&idle, &definitions[0], 1, 20.0f, 5.0f);
    InitBuilding(&shop, &definitions[1], 2, 30.0f, 5.0f);
    InitBuilding(&farm, &definitions[2], 3, 40.0f, 5.0f);
    InitBuilding(&office, &definitions[3], 4, 50.0f, 5.0f);
    InitBuilding(&stand, &definitions[4], 5, 60.0f, 5.0f);
    InitBuilding(&services, &definitions[5], 6, 70.0f, 5.0f);
    trash[0] = { registry[NativeResourceSlot("waste_bio")], 5.0f, 0.0f };
    At<float>(trash[0].resource, PF_R_COEFFICIENT + PF_S_KIND_REFUSE * PF_R_COEFFICIENT_STEP) = 1.0f;
    At<int>(&container, PF_S_KIND) = PF_S_KIND_REFUSE;
    At<float>(&container, PF_S_CAPACITY) = 52.0f;
    SetVector(&container, 0, trash, trash + 1);
    SetVector(&stand, 0x970, &container, &container + 1);
    InitBuilding(&yard, &definitions[6], 7, 80.0f, 5.0f);
    InitBuilding(&rail, &definitions[7], 8, 90.0f, 5.0f);
    train.Init(&rail, &plant, &shop, registry[NativeResourceSlot("steel")]);
    shelf[0] = { registry[NativeResourceSlot("food")], 3.0f, 0.0f };
    room[0] = { shelf[0].resource, 1.0f, 0.0f };
    SetVector(&record, 0, shelf, shelf + 1);
    SetVector(&record, 0x18, room, room + 1);
    SetVector(&shop, 0x970, &record, &record + 1);
    g_republic[0] = &plant; g_republic[1] = &idle; g_republic[2] = &shop; g_republic[3] = &farm;
    g_republic[4] = &office; g_republic[5] = &stand; g_republic[6] = &services; g_republic[7] = &yard;
    g_republic[8] = &rail;
    g_republicCount = 9;
    static_assert(sizeof(g_republic) / sizeof(g_republic[0]) == PANEL_FAMILIES + 1, "one of each family, and an idle plant");
    SetVector(g_exeBase, g_resourceVector, registry, registry + 61);
    SetVector(g_exeBase, g_descriptorVector, definitions, definitions + 8);
    StartWorlds();
    PanelFamilyConfig config = {};
    for (int family = 0; family < PANEL_FAMILIES; ++family) config.enabled[family] = 1;
    config.buildingTypeDescOffset = 0x318; config.typeDescTypeOffset = 0x368;
    config.positionXOffset = 0x3A0; config.positionZOffset = 0x3A8; config.completionOffset = 0x604;
    config.factorOffset = 0xDDC; config.workersBeginOffset = 0xBC0; config.workersEndOffset = 0xBC8;
    config.workersNeededOffset = 0xA1C; config.consumptionRecipesOffset = 0x898;
    config.productionRecipesOffset = 0x8C8; config.recipeEntrySize = 16;
    PanelFamiliesInit(H, &config);
    DoJobTicketsInit(H, true, &config);
    InterlockedExchange(&g_transactionCaptureEnabled, 1);

    enum { GOOD, FULL_FRAME, FOREIGN, CAUGHT_NOTHING };
    auto run = [&](int first, int last, int how = GOOD)
    {
        for (int day = first; day <= last; ++day)
        {
            SetDate(day);
            for (int tick = 0; tick < 4; ++tick)
            {
                ResetTransactionFrame();
                Applied both[2] = {};
                both[0].amount = 100.0f; both[0].resource = electric;
                both[1].amount = -2.0f; both[1].resource = coal;
                ApplyTransaction(&plant, both, 2);
                // What was left over, applied at the second call.
                both[0].amount = 50.0f; both[1].amount = -1.0f;
                unsigned char summary[0x20] = {};
                SetVector(summary, 8, both, both + 2);
                CaptureAppliedTransactions(summary, (BYTE*)&plant, 2);
                if (tick == 1 && how == FULL_FRAME) g_transactionFrame.incomplete = 1;
                if (tick == 1 && how == FOREIGN) g_transactionFrame.unattributed = 1;
                if (tick == 1 && how == CAUGHT_NOTHING) CaptureAppliedTransactions(NULL, (BYTE*)&plant, 1);
                CloseTransactionFrame();
                train.Drive(tick);
                ObserveBuildings(g_game, ++g_observationTick);
            }
            PumpReporter();
        }
    };
    auto value = [&](Building* building, int family, int ordinal, int metric)
    {
        if (!LaneCopyBuilding(PanelFamilyLane(family), building, &view)) return -3.0;
        for (int i = 0; i < view.history.dayCount; ++i)
            if (view.history.days[i].year * 365 + view.history.days[i].day == ordinal)
                return (double)view.history.days[i].values[metric].quantity;
        return -2.0;
    };
    // Trips of the train office's one job, 0 without any, -1 while nothing is to be said.
    auto trips = [&]()
    {
        if (!DoJobTicketsCopySnapshot(&rail, &jobs)) return -1;
        const DoJobTicket* job = &jobs.tickets[0];
        if (!jobs.ticketCount) return 0;
        return jobs.ticketCount == 1 && strcmp(job->sourceName, "powerplant_coal") == 0 && strcmp(job->destName, "shop_grocerystore") == 0 &&
               strcmp(job->resourceName, "steel") == 0 && fabs(job->totalTons - 9.0 * job->tripsCount) < 1e-3 &&
               job->fullTrips == job->tripsCount ? job->tripsCount : -2;
    };
    SaveFiles("Grid", GENERIC_READ);
    Settle(700);
    run(701, 704);
    run(705, 705, FULL_FRAME);
    run(706, 706, FOREIGN);
    run(707, 707, CAUGHT_NOTHING);
    run(708, 709);
    printf("  grid: %g MWh %g t, idle %g\n", value(&plant, 0, 702, POWER_ELECTRICITY),
           value(&plant, 0, 702, POWER_FUEL), value(&idle, 0, 702, POWER_ELECTRICITY));
    Check("both_calls_of_the_factory_tick_count", value(&plant, 0, 702, POWER_ELECTRICITY) == 600.0 &&
          value(&plant, 0, 702, POWER_FUEL) == 12.0);
    Check("a_plant_nothing_was_applied_for_made_nothing", value(&idle, 0, 702, POWER_ELECTRICITY) == 0.0 &&
          value(&idle, 0, 702, POWER_FUEL) == 0.0);
    Check("a_full_frame_makes_only_the_missing_unknown", value(&plant, 0, 705, POWER_ELECTRICITY) == 600.0 &&
          value(&idle, 0, 705, POWER_ELECTRICITY) == -1.0 && value(&idle, 0, 705, POWER_FACTOR) == 0.0);
    Check("transactions_of_nobody_leave_everybody_unknown", value(&plant, 0, 706, POWER_ELECTRICITY) == -1.0 &&
          value(&idle, 0, 706, POWER_ELECTRICITY) == -1.0);
    Check("an_unreadable_summary_is_not_idleness", value(&plant, 0, 707, POWER_ELECTRICITY) == -1.0 &&
          value(&idle, 0, 707, POWER_ELECTRICITY) == 0.0);

    // One bad pointer in the walk, and one day of the shop's is gone. Nobody else's is.
    SetDate(710);
    for (int tick = 0; tick < 4; ++tick)
    {
        // Fault the actual descriptor while the train is home: a missing destination
        // in transit would separately invalidate that day's trip.
        if (tick == 0) At<void*>(&shop, g_buildingTypeDesc) = (void*)1;
        ResetTransactionFrame();
        CloseTransactionFrame();
        train.Drive(tick);
        ObserveBuildings(g_game, ++g_observationTick);
        At<void*>(&shop, g_buildingTypeDesc) = &definitions[1];
    }
    run(711, 712);
    Check("a_shop_the_walk_cannot_read_has_a_gap", value(&shop, 1, 710, SERVICE_WAITING) == -1.0 &&
          value(&shop, 1, 711, SERVICE_WAITING) == 0.0 && value(&farm, 2, 710, FARM_MACHINES_OUT) == 0.0 &&
          value(&shop, 1, 709, SERVICE_STOCK) == 3.0);

    SaveFiles("GridTwo", GENERIC_WRITE);
    run(713, 715);
    trash[0].a = 45.0f; // the save that is loaded had more trash than the game it is loaded over
    SaveFiles("GridTwo", GENERIC_READ);
    Settle(715);
    run(716, 717);
    double most = -4.0;
    for (int day = 701; day <= 717; ++day)
    {
        const double generated = value(&stand, 4, day, STAND_GENERATED);
        if (generated > most) most = generated;
    }
    bool noTrash = most == 0.0 && value(&stand, 4, 703, STAND_STORED) == 5.0 &&
                   value(&stand, 4, 716, STAND_STORED) == 45.0 && value(&stand, 4, 716, STAND_GENERATED) == 0.0;
    Check("the_families_keep_their_history_under_a_new_save_name",
          value(&plant, 0, 702, POWER_ELECTRICITY) == 600.0 && view.logicalId >= 1 && view.generation == 1 &&
          value(&shop, 1, 703, SERVICE_STOCK) == 3.0 && value(&farm, 2, 714, FARM_MACHINES_OUT) == 0.0 &&
          value(&plant, 0, 714, POWER_ELECTRICITY) == 600.0 && strcmp(g_m1ActiveFolder, "GridTwo") == 0 &&
          LineageFolders("power") >= 1 && LineageFolders("services") >= 1 && LineageFolders("farms") >= 1 &&
          value(&office, 3, 714, OFFICE_OUT) == 0.0 && LineageFolders("distribution") >= 1 &&
          value(&services, 5, 714, TECH_OUT) == 0.0 && LineageFolders("trash") >= 1 && LineageFolders("technical") >= 1 &&
          value(&yard, 6, 714, CONSTRUCTION_OUT) == 0.0 && LineageFolders("construction") >= 1 &&
          value(&rail, PANEL_FAMILY_RAIL_OFFICE, 714, OFFICE_OUT) == 0.75 && LineageFolders("rail_office") >= 1);
    // Home on the days 702 to 714, all over when the save was made, and on 717. The trip under way in the load is lost.
    printf("  tickets: %d trips after the load\n", trips());
    Check("job_tickets_keep_their_trips_under_a_new_save_name", trips() == 14 && LineageFolders("job_tickets") >= 1);

    auto specOf = [](int kind) { return kind == TICKETS ? DoJobTicketsSpec() : PanelFamilySpec(kind); };
    auto lineage = [&](int family, const char* slot, char (&resolved)[HISTORY_PERSISTENCE_FOLDER_CAPACITY])
    {
        const LaneSpec* spec = specOf(family);
        HistoryPersistenceLane files = {};
        files.baseDir = H->baseDir;
        files.directory = files.kind = spec->directory;
        files.idPrefix = spec->idPrefix; files.lineagePrefix = spec->lineagePrefix;
        files.lineageMagic = spec->lineageMagic; files.ownerMagic = spec->ownerMagic;
        files.identityMagic = spec->identityMagic;
        return HistoryPersistenceResolveFolder(&files, slot, resolved, sizeof(resolved));
    };
    // Whether a day of the first building of a family is on disk.
    auto kept = [&](int family, int ordinal)
    {
        char folder[HISTORY_PERSISTENCE_FOLDER_CAPACITY] = {}, leaf[96], path[512], row[64];
        const LaneSpec* spec = specOf(family);
        _snprintf_s(leaf, sizeof(leaf), _TRUNCATE, "%s.jsonl", g_m1ActiveEpoch);
        _snprintf_s(row, sizeof(row), _TRUNCATE, "\"y\":%d,\"d\":%d,\"id\":\"%s0001\"", ordinal / 365,
                    ordinal % 365, spec->idPrefix);
        if (!lineage(family, g_m1ActiveFolder, folder)) return false;
        LanePath(path, sizeof(path), folder, spec->directory, leaf);
        return FileHas(path, row);
    };
    // Whether a trip that ended on a day is on disk, in a row of its own beside that of the day.
    auto ended = [&](int ordinal)
    {
        char folder[HISTORY_PERSISTENCE_FOLDER_CAPACITY] = {}, leaf[96], path[512], day[64];
        static char bytes[1 << 17];
        size_t length = 0;
        _snprintf_s(leaf, sizeof(leaf), _TRUNCATE, "%s.jsonl", g_m1ActiveEpoch);
        _snprintf_s(day, sizeof(day), _TRUNCATE, "\"y\":%d,\"d\":%d,", ordinal / 365, ordinal % 365);
        if (!lineage(TICKETS, g_m1ActiveFolder, folder)) return false;
        LanePath(path, sizeof(path), folder, "job_tickets", leaf);
        if (!ReadAll(path, bytes, sizeof(bytes) - 1, &length)) return false;
        bytes[length] = 0;
        char* next = NULL;
        for (char* line = strtok_s(bytes, "\n", &next); line; line = strtok_s(NULL, "\n", &next))
            if (strstr(line, day) && strstr(line, "\"tons:steel\"")) return true;
        return false;
    };
    // The list reads empty for one tick, and then the same republic is back.
    auto emptyTick = [&](int day, double step)
    {
        const double usual = g_step;
        SetDate(day);
        g_step = step;
        At<void*>(g_game, g_buildingsEnd) = g_republic;
        ObserveBuildings(g_game, ++g_observationTick);
        g_step = usual;
        At<void*>(g_game, g_buildingsEnd) = g_republic + g_republicCount;
        return g_pendingLoadState != 0 && value(&shop, 1, 703, SERVICE_STOCK) == -3.0 && trips() == -1;
    };
    const LONG64 republic = g_boundLoadState;
    bool hidden = emptyTick(718, g_step);
    for (int tick = 1; tick < 4; ++tick) { train.Drive(tick); ObserveBuildings(g_game, ++g_observationTick); }
    run(719, 719);
    hidden = emptyTick(720, 0.0) && hidden; // paused at midnight
    run(720, 720);
    SetDate(721);
    for (int tick = 0; tick < 3; ++tick) { train.Drive(tick); ObserveBuildings(g_game, ++g_observationTick); }
    hidden = emptyTick(721, g_step) && hidden;
    run(722, 723);
    bool midnight = hidden, evening = hidden, paused = hidden, neighbours = hidden && g_boundLoadState == republic;
    for (int family = 0; family < KINDS; ++family)
    {
        printf("  empty list, family %d: 717 %d 718 %d 719 %d 720 %d 721 %d 722 %d\n", family, kept(family, 717),
               kept(family, 718), kept(family, 719), kept(family, 720), kept(family, 721), kept(family, 722));
        midnight = midnight && !kept(family, 718);
        evening = evening && !kept(family, 721);
        paused = paused && kept(family, 720);
        neighbours = neighbours && kept(family, 717) && kept(family, 719) && kept(family, 722);
    }
    Check("a_day_that_began_with_an_empty_list_is_not_whole", midnight && value(&shop, 1, 718, SERVICE_STOCK) == -1.0);
    Check("nor_is_one_that_ended_with_it", evening && value(&shop, 1, 721, SERVICE_STOCK) == -1.0);
    Check("an_empty_list_in_a_pause_spoils_nothing", paused && value(&shop, 1, 720, SERVICE_STOCK) == 3.0);
    Check("an_empty_list_costs_no_other_day", neighbours && value(&shop, 1, 703, SERVICE_STOCK) == 3.0 &&
          value(&shop, 1, 717, SERVICE_STOCK) == 3.0);

    // A train that was on its way while nobody looked may have been anywhere. The next one counts again.
    printf("  trips ended: 717 %d 718 %d 719 %d 720 %d 721 %d 722 %d, %d in all\n", ended(717), ended(718), ended(719),
           ended(720), ended(721), ended(722), trips());
    Check("a_trip_through_an_empty_list_is_on_no_ticket", hidden && !ended(718) && !ended(719) && !ended(722));
    Check("a_trip_through_an_empty_list_in_a_pause_is", hidden && ended(720));
    Check("an_empty_list_costs_no_other_trip", ended(717) && ended(721) && trips() == 17);

    // The walk fails while a load is under way. The panels must hear of the load all the same.
    const LONG64 pending = g_pendingLoadState;
    g_pendingLoadState = g_boundLoadState + 2;
    At<void*>(g_game, g_buildingsBegin) = (void*)1;
    ObserveBuildings(g_game, ++g_observationTick);
    const bool silent = value(&shop, 1, 703, SERVICE_STOCK) == -3.0 && trips() == -1;
    g_pendingLoadState = pending;
    At<void*>(g_game, g_buildingsBegin) = g_republic;
    ObserveBuildings(g_game, ++g_observationTick);
    Check("a_failed_walk_during_a_load_shows_nothing", silent && value(&shop, 1, 703, SERVICE_STOCK) == 3.0);

    // One family, or the job tickets, are off while another republic, with the same buildings in the same places, is
    // saved over a slot. Switched on again, it must not find the old one's history there.
    static const char* const slots[KINDS] = { "OldPower", "OldServices", "OldFarms", "OldOffices",
                                                     "OldStands", "OldTechnical", "OldYards", "OldRail", "OldTickets" };
    static const char* const others[KINDS] = { "NewPower", "NewServices", "NewFarms", "NewOffices",
                                                      "NewStands", "NewTechnical", "NewYards", "NewRail", "NewTickets" };
    static const char* const claims[KINDS] = {
        "power_switched_off_does_not_keep_the_slot_for_the_old_republic",
        "services_switched_off_do_not_keep_the_slot_for_the_old_republic",
        "farms_switched_off_do_not_keep_the_slot_for_the_old_republic",
        "distribution_switched_off_does_not_keep_the_slot_for_the_old_republic",
        "trash_switched_off_does_not_keep_the_slot_for_the_old_republic",
        "technical_switched_off_do_not_keep_the_slot_for_the_old_republic",
        "construction_switched_off_does_not_keep_the_slot_for_the_old_republic",
        "rail_office_switched_off_does_not_keep_the_slot_for_the_old_republic",
        "job_tickets_switched_off_do_not_keep_the_slot_for_the_old_republic" };
    static Building* const subjects[PANEL_FAMILIES] = { &plant, &shop, &farm, &office, &stand, &services, &yard, &rail };
    static const int metrics[PANEL_FAMILIES] = { POWER_ELECTRICITY, SERVICE_STOCK, FARM_MACHINES_OUT, OFFICE_OUT,
                                                STAND_STORED, TECH_OUT, CONSTRUCTION_OUT, OFFICE_OUT };
    for (int kind = 0; kind < KINDS; ++kind) SaveFiles(slots[kind], GENERIC_WRITE);
    run(724, 725);
    // The one on 725. That on 724 was on its way during the failed walk, for nobody knows how long.
    const bool driven = trips() == 18;
    printf("  %d trips before the slots are reused\n", trips());
    for (int off = 0; off < KINDS; ++off)
    {
        const int day = 720 + off * 20;
        char before[HISTORY_PERSISTENCE_FOLDER_CAPACITY] = {}, after[HISTORY_PERSISTENCE_FOLDER_CAPACITY] = {},
             source[HISTORY_PERSISTENCE_FOLDER_CAPACITY] = {};
        bool apart = lineage(off, slots[off], before) && driven;
        PanelFamilyConfig disabled = config;
        if (off < PANEL_FAMILIES) disabled.enabled[off] = 0;
        PanelFamiliesInit(H, &disabled);
        DoJobTicketsInit(H, off != TICKETS, &config);
        shelf[0].a = 17.0f;
        SaveFiles(others[off], GENERIC_READ);
        Settle(day);
        run(day + 1, day + 4);
        SaveFiles(slots[off], GENERIC_WRITE);
        run(day + 5, day + 6);
        PumpReporter();
        apart = lineage(off, slots[off], after) && lineage(off, others[off], source) && apart &&
                strcmp(before, after) != 0 && strcmp(after, source) == 0;
        PanelFamiliesInit(H, &config);
        DoJobTicketsInit(H, true, &config);
        SaveFiles(slots[off], GENERIC_READ);
        Settle(day + 7);
        run(day + 8, day + 10);
        for (int family = 0; family < PANEL_FAMILIES; ++family)
        {
            const double old = value(subjects[family], family, 703, metrics[family]),
                         played = value(subjects[family], family, day + 3, metrics[family]),
                         now = value(subjects[family], family, day + 9, metrics[family]);
            printf("  %s off, family %d: old %g, meanwhile %g, now %g\n", slots[off] + 3, family, old, played, now);
            // Nobody recorded the days on which the family was off. The others have them.
            apart = apart && old == -2.0 && (played == -2.0) == (family == off) && now >= 0.0;
        }
        // Four trips of the new republic were over and written when the slot was loaded, and two came after.
        printf("  %s off, %d trips\n", slots[off] + 3, trips());
        apart = apart && trips() == (off == TICKETS ? 2 : 6);
        Check(claims[off], apart && strcmp(g_m1ActiveFolder, slots[off]) == 0);
    }

    // Above, the pause after the load was the first look at the stand. Here nobody can read it until
    // the game runs, so the first look comes with time that has passed, on a day that is new.
    trash[0].a = 20.0f;
    SaveFiles("GridTwo", GENERIC_READ);
    At<void*>(&stand, g_buildingTypeDesc) = (void*)1;
    Settle(900);
    At<void*>(&stand, g_buildingTypeDesc) = &definitions[4];
    run(901, 904);
    printf("  stand after a load: %g %g %g t, holds %g\n", value(&stand, 4, 901, STAND_GENERATED),
           value(&stand, 4, 902, STAND_GENERATED), value(&stand, 4, 903, STAND_GENERATED), value(&stand, 4, 903, STAND_STORED));
    for (int day = 901; day <= 903; ++day) noTrash = noTrash && value(&stand, 4, day, STAND_GENERATED) <= 0.0;
    Check("a_loaded_save_is_not_a_day_of_trash", noTrash && value(&stand, 4, 903, STAND_GENERATED) == 0.0 &&
          value(&stand, 4, 903, STAND_STORED) == 20.0 && strcmp(g_m1ActiveFolder, "GridTwo") == 0);
    PanelFamilyConfig off = config;
    memset(off.enabled, 0, sizeof(off.enabled));
    PanelFamiliesInit(H, &off);
    DoJobTicketsInit(H, false, &off);
    SetVector(g_exeBase, g_resourceVector, NULL, NULL);
    SetVector(g_exeBase, g_descriptorVector, NULL, NULL);
}

void SmallTown()
{
    static Town town, next, last;
    long long from = 0, to = 0;
    int days = 0;
    town.Init(9000.0f); next.Init(9100.0f); last.Init(9200.0f);
    town.Enter();
    StartWorlds();
    SaveFiles("Hamlet", GENERIC_READ);
    Settle(700);
    RunRepublic(701, 704);
    LONG64 bound = g_boundLoadState;
    bool loaded = strcmp(g_m1ActiveFolder, "Hamlet") == 0;
    ClearLog();
    // Two of three demolished at once, and the save written before the next dispatch.
    g_republicCount = 1;
    At<void*>(g_game, g_buildingsEnd) = g_republic + 1;
    SaveFiles("HamletSaved", GENERIC_WRITE);
    Settle(705);
    RunRepublic(705, 708);
    SaveFiles("HamletLater", GENERIC_WRITE);
    PumpReporter();
    bool visible = Visible(&town.houses[0].building, &from, &to, &days);
    printf("  hamlet: folder=%s first=%lld last=%lld days=%d\n", g_m1ActiveFolder, from, to, days);
    Check("demolishing_two_of_three_keeps_the_republic", loaded && g_boundLoadState == bound &&
          strcmp(g_m1ActiveFolder, "Hamlet") == 0 && !Logged("left without a load"));
    Check("the_surviving_building_keeps_its_history", visible && from >= 700 && from <= 701 &&
          to == 707 && days >= 7 && g_view.generation == 1);
    Check("saves_around_the_demolition_keep_the_lineage", SameLineage("Hamlet", "HamletSaved") &&
          SameLineage("Hamlet", "HamletLater"));

    // Paused: everything but one building cleared, and more than were left put up.
    town.Enter();
    RunRepublic(709, 710);
    g_republic[1] = &next.houses[0].building; g_republic[2] = &next.houses[1].building;
    g_republic[3] = &next.houses[2].building;
    g_republicCount = 4;
    RunRepublic(710, 712);
    Check("rebuilding_around_one_building_keeps_the_republic", g_boundLoadState == bound &&
          strcmp(g_m1ActiveFolder, "Hamlet") == 0 && !Logged("left without a load"));

    // One address in four now holds a building of another republic, on the same day.
    At<float>(g_republic[0], 0x3A0) = 1234.0f;
    for (int i = 0; i < 3; ++i) g_republic[1 + i] = &last.houses[i].building;
    Settle(712);
    Check("a_reused_address_is_not_the_same_building", Logged("left without a load") && Unsaved());

    // The list is freed under the reader. That is no verdict, and no lock stays held.
    void* gone = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
    bound = g_boundLoadState;
    WorldWatch untouched = g_world;
    LONG64 confirmed = g_confirmedLoadState;
    WorldVerdict verdict = ObserveWorld(&g_world, 1, 347, (void* const*)gone, 10, confirmed, bound);
    bool same = verdict == WORLD_UNCHANGED && !g_world.detached &&
                g_world.anchorCount == untouched.anchorCount;
    At<void*>(g_game, g_buildingsBegin) = gone;
    At<void*>(g_game, g_buildingsEnd) = (char*)gone + 80;
    char source[SAVE_FOLDER_CAPACITY];
    int ahead = 0;
    bool refused = !SaveSource(confirmed, source, sizeof(source), &ahead) && ahead;
    bool free = TryAcquireSRWLockExclusive(&g_worldLock) != 0;
    if (free) ReleaseSRWLockExclusive(&g_worldLock);
    RunRepublic(712, 713);
    Check("a_list_freed_while_it_is_read_changes_nothing", gone && same && refused && free &&
          g_boundLoadState == bound && Unsaved());
    VirtualFree(gone, 0, MEM_RELEASE);
    memset(&g_statsRuntimeFeatures, 0, sizeof(g_statsRuntimeFeatures));
}

// Factory controls, local water and history in a synthetic republic. The
// simulated step is 1/4 day, so a full-rate step asks for 2 m3 of water.
void FactoryDiagnostics()
{
    static Building mill;
    static BYTE water[0x380] = "water", used[0x380] = "usagewater";
    static Entry input = { water, 8.0f }, pair[2] = { {water, 9.0f}, {used, 1.0f} };
    static Record tank;
    static void* crew[10];
    InitMill(&mill, 7, 4500.0f, 0.15f);
    At<int>(&g_mill, 0xA1C) = 65;
    At<int>(&mill, 0xDEC) = 10;
    SetVector(&mill, 0xBC0, crew, crew + 10);
    SetVector(&g_mill, 0x898, &input, &input + 1);
    At<float>(&g_mill, 0x950) = 0.5f;
    SetVector(&mill, 0x970, &tank, &tank + 1);
    SetVector(&tank, 0, pair, pair + 2);
    At<int>(&tank, PF_S_KIND) = PF_S_KIND_WATER;
    At<BYTE>(&tank, 0x84) = 1;
    At<float>(&tank, PF_S_CAPACITY) = 20;
    At<int>(g_game, 0x5DC) = 1;
    At<void*>(g_game, 0xC428) = water;
    At<void*>(g_game, 0xC430) = used;
    g_republic[0] = &mill; g_republicCount = 1;
    StartWorlds();
    SaveFiles("WaterMill", GENERIC_READ);
    Settle(700);
    // Wet 90%, empty, wet 80%, empty. Only wet samples count towards quality.
    ObserveRepublic(701, 1);
    pair[0].a = pair[1].a = 0;
    ObserveRepublic(701, 1);
    pair[0].a = 8; pair[1].a = 2;
    ObserveRepublic(701, 1);
    pair[0].a = pair[1].a = 0;
    ObserveRepublic(701, 1);
    FactoryWaterRow row = {};
    auto live = [&] { return FactoryCopyWaterConsumers(&row, 1) == 1 && row.building == &mill &&
        row.year * 365 + row.day == 701 && row.lowFlowPercent == 50 && row.qualityPercent == 85; };
    const bool pulsed = live();
    g_step = 0.0;
    ObserveRepublic(701, 1);
    g_step = 15.0;
    Check("factory_live_water_survives_pause", pulsed && live() && !FactoryCopyWaterConsumers(NULL, 1) &&
          !FactoryCopyWaterConsumers(&row, 0));
    At<int>(&mill, 0xDEC) = 0;
    ObserveRepublic(702, 1);
    PumpReporter();
    StatsRenderDailyFrame frame = {};
    FactoryDays days = ReadFactoryDays(&mill, &frame);
    Check("manual_crew_prevents_false_shortage", days.count && days.last == 701 && frame.workers == 10 &&
          frame.workersNeeded == 10 && !frame.limitDays[FACTORY_LIMIT_WORKERS]);
    Check("factory_water_survives_reload", frame.waterDays == 1 && frame.waterLowFlowPercent == 50 &&
          frame.qualityDays == 1 && frame.waterQualityPercent == 85);
    Check("empty_is_not_bad_quality", FactoryCopyWaterConsumers(&row, 1) == 1 &&
          row.lowFlowPercent == 100 && row.qualityPercent == -1);
    At<int>(&mill, 0xDEC) = 10;
    ObserveRepublic(702, 1);
    Check("manual_zero_is_a_real_target", g_m1Buckets[0].ticks == 2 && g_m1Buckets[0].workersNeeded == 10 * 0.25);
    At<int>(&mill, 0xDEC) = -1;
    bool caps = StatsEffectiveCrew(&mill, 65) == 65;
    At<int>(&mill, 0xDEC) = 80;
    At<int>(&mill, 0xDF0) = 3;
    Check("staffing_fallback_and_specialists", caps && StatsEffectiveCrew(&mill, 65) == 65 &&
          StatsEffectiveCrew(&mill, 19, true) == 3);
    auto read = [&] {
        FactorySample sample = {};
        sample.building = &mill;
        sample.recipesValid = sample.consumptionCount = 1;
        sample.consumption[0].resourcePointer = (BYTE*)input.resource;
        sample.consumption[0].rate = input.a;
        ReadFactoryWater(&sample, g_game, g_mill.bytes, 0.25);
        return sample;
    };
    pair[0].a = 1.0f; pair[1].a = 0.0f;
    bool low = read().waterLow; // nearly dry
    pair[1].a = 3.0f;
    low &= read().waterLow; // too dirty
    pair[1].a = 1.0f;
    Check("tank_must_cover_demand_at_quality", low && !read().waterLow);
    At<int>(&tank, PF_S_KIND) = PF_S_KIND_SEWAGE;
    bool skipped = !read().waterObserved;
    At<int>(&tank, PF_S_KIND) = PF_S_KIND_WATER;
    At<int>(&tank, 0x88) = 20; At<BYTE>(&g_mill, 0x959) = 1;
    skipped &= !read().waterObserved;
    At<BYTE>(&g_mill, 0x959) = 0;
    skipped &= read().waterObserved;
    input.resource = used;
    skipped &= !read().waterObserved;
    input.resource = water;
    pair[1].a = NAN;
    skipped &= !read().waterObserved;
    pair[1].a = 0.0f;
    At<int>(g_game, 0x5DC) = 0;
    Check("factory_skips_nonconsumer_and_invalid_tanks", skipped && !read().waterObserved);
    StatsRenderResetHistory(0);
    Check("no_factory_water_after_load", !FactoryCopyWaterConsumers(&row, 1));

    // A pre-water schema-5 day must still be readable and must not dilute a
    // wet reading or turn a missing quality into a zero in a multi-day view.
    static M1HistoryReader reader;
    M1HistoryTestRange(&reader, 0, 199);
    for (int i = 0; i < 3; ++i)
    {
        StatsRenderDailyFrame d = {};
        d.day = i;
        d.waterDays = i != 0; d.waterLowFlowPercent = i == 1 ? 50 : 100;
        d.qualityDays = i == 1; d.waterQualityPercent = i == 1 ? 85 : -1;
        M1HistoryConsiderFrame(&reader, &d, true);
    }
    M1HistoryFinalizeFrame(&reader.factories[0], 0);
    const auto& bin = reader.factories[0].days[0].frame;
    Check("legacy_days_do_not_dilute_water", M1HistoryParserSelfTest() && bin.waterDays == 2 &&
        bin.qualityDays == 1 && bin.waterLowFlowPercent == 75 && bin.waterQualityPercent == 85);
}

// Same loader-style VirtualQuery callback for every sampler. Assert a call budget,
// not a wall-clock deadline (the latter is only for local Wine measurements).
static int probes;
static int CountProbe(const void* p, size_t n)
{
    ++probes;
    MEMORY_BASIC_INFORMATION info;
    return p && VirtualQuery(p, &info, sizeof(info)) == sizeof(info) && info.State == MEM_COMMIT &&
           !(info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
           n <= info.RegionSize - ((ULONG_PTR)p - (ULONG_PTR)info.BaseAddress);
}

// Force a wrap-around collision chain, duplicate slot ordering and overlapping
// ownership by several trackers. Erasing one owner must not hide the others.
void IndexBudget()
{
    StatsHistoryIndex<4> index = {};
    unsigned keys[4], n = 0;
    for (unsigned i = 1; n < 4; ++i)
        if (StatsIndex<4>::home(i) == StatsIndex<4>::mask) keys[n++] = i;
    for (int i = 0; i < 4; ++i) index.putKey(keys[i], i);
    index.eraseKey(keys[1], 1);
    index.eraseKey(keys[0], 0);
    index.putKey(keys[2], 1);
    index.putKey(keys[2], 0);
    bool valid = index.findKey(keys[1]) < 0 && index.findKey(keys[2]) == 0 &&
                 index.next(0) == 1 && index.next(1) == 2 && index.findKey(keys[3]) == 3;
    index.eraseKey(keys[2], 0);
    Check("collision_and_duplicate_order", valid && index.findKey(keys[2]) == 1);
    StatsTrackedIndex<4, STATS_TRACK_MINE> mine = {};
    StatsTrackedIndex<4> office = {}, jobs = {};
    mine.put(keys, 0);
    mine.put(keys, 1);
    office.put(keys, 2);
    jobs.put(keys, 3);
    office.erase(keys);
    valid = g_statsTracked.find(keys) == (STATS_TRACK_MINE | STATS_TRACK_PANEL);
    mine.clear();
    valid = valid && g_statsTracked.find(keys) == STATS_TRACK_PANEL;
    jobs.clear();
    Check("tracked_addresses_release_last_owner", valid && g_statsTracked.find(keys) < 0);
}

void SampleBudget()
{
    IndexBudget();
    static Building mills[160];
    static void* list[160];
    static BYTE water[0x380] = "water", used[0x380] = "usagewater";
    static Entry recipe = { water, 8 }, mixture[] = { {water, 9}, {used, 1} };
    static Record tanks[160];
    for (int i = 0; i < 160; ++i)
    {
        InitMill(&mills[i], i, 6000.0f + 10*i, 0.5f);
        list[i] = &mills[i];
        SetVector(list[i], 0x970, tanks + i, tanks + i + 1);
        SetVector(tanks + i, 0, mixture, mixture + 2);
        At<int>(tanks + i, PF_S_KIND) = PF_S_KIND_WATER;
        At<BYTE>(tanks + i, 0x84) = 1;
        At<float>(tanks + i, PF_S_CAPACITY) = 20;
    }
    SetVector(g_exeBase, g_descriptorVector, &g_mill, &g_mill + 1);
    SetVector(&g_mill, 0x898, &recipe, &recipe + 1);
    At<int>(g_game, 0x5DC) = 1;
    At<void*>(g_game, 0xC428) = water;
    At<void*>(g_game, 0xC430) = used;
    StartWorlds();
    SaveFiles("SampleBudget", GENERIC_READ);
    StatsElectricityProbeInit(H);
    g_statsRuntimeFeatures.electricityProbe = 1;
    g_statsRuntimeFeatures.stock = g_statsRuntimeFeatures.acceptedFlow = 1;
    InterlockedExchange(&g_transactionCaptureEnabled, 1);
    At<void*>(g_game, g_buildingsBegin) = list;
    At<void*>(g_game, g_buildingsEnd) = list + 160;
    SetDate(900);
    Applied coal = {};
    coal.amount = 1; coal.resource = g_goods[2];
    auto tick = [&] {
        ResetTransactionFrame();
        for (auto& mill : mills) ApplyTransaction(&mill, &coal, 1);
        CloseTransactionFrame();
        ObserveBuildings(g_game, ++g_observationTick);
    };
    for (int i = 0; i < 80; ++i) { tick(); if (i % 4 == 0) PumpReporter(); }
    g_testHost.readablePtr = CountProbe;
    LARGE_INTEGER start, end, frequency;
    QueryPerformanceFrequency(&frequency);
    for (int run = 0; run < 5; ++run)
    {
        probes = 0;
        QueryPerformanceCounter(&start);
        for (int i = 0; i < 32; ++i) tick();
        QueryPerformanceCounter(&end);
        printf("160 factories: %d probes/tick, %.6f ms/tick\n", probes / 32,
               1000.0 * (end.QuadPart - start.QuadPart) / (32 * frequency.QuadPart));
    }
    const auto& first = g_snapshotScratch.factories[0];
    Check("sampling_keeps_metrics", g_renderFactoryCount == 160 && first.stockComplete &&
          first.waterQualityPercent == 90 && first.inputStock[0] == 9 && first.acceptedProduction[0] == 1);
    Check("no_per_factory_queries", probes <= 32 * 32);
    ClearLog();
    LONG64 started = StatsPerfNow();
    tick();
    StatsPerfPublish(started, g_snapshotScratch.buildingCount);
    StatsPerfRender(StatsPerfNow());
    ReportPerformance();
    Check("perf_window", Logged("stats PERF ticks=1 ") && Logged("buildings=160 vehicles=0 ") &&
          Logged("renders=1 render_avg_us=") && !g_statsPerf.ticks && !g_statsPerf.renders);
    BYTE* denied = (BYTE*)VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
    if (!denied) { Check("no_access_page", false); return; }
    probes = 0;
    void* const* buildings = NULL;
    int count = 0;
    long long ordinal = 0;
    LONG owner = InterlockedExchange(&g_expectedThread, -1);
    Check("other_threads_never_probe_the_live_world", !ReadLiveWorld(&buildings, &count, &ordinal) && !probes);
    InterlockedExchange(&g_expectedThread, owner);
    StatsElectricityProbeBeginFrame(1, 1);
    StatsElectricityProbeObserve(denied, 1, 1, 1);
    Building bad = {};
    SetVector(&bad, 0x970, denied, denied + sizeof(Record));
    StatsElectricityProbeObserve(&bad, 2, 1, 1);
    Record power = {};
    At<int>(&power, 0x90) = 9;
    SetVector(&bad, 0x970, &power, &power + 1);
    StatsElectricityProbeObserve(&bad, 3, 1, 1);
    StatsElectricityProbeEndFrame();
    StatsElectricityRawSample raw = {};
    WaterPanelProbeConfig waterConfig = {1, g_buildingTypeDesc, g_typeDescType};
    WaterPanelProbeInit(H, &waterConfig);
    WaterPanelProbeObserve(denied);
    WaterPanelProbeHealth waterHealth = {};
    WaterPanelProbeGetHealth(&waterHealth);
    Check("optional_probes_are_guarded", !probes && waterHealth.faults == 1 &&
          StatsElectricityProbeCopy(&raw, 1, 1, 1) == 1 && raw.logicalId == 3);
    At<void*>(list[0], 0x10E8) = denied;
    SetVector(tanks, 0, denied, denied + sizeof(mixture));
    for (int i = 0; i < 8; ++i) tick(); // every slice has seen the unreadable inputs
    Check("unreadable_optional_metrics_are_local", !first.voltageValid && !first.waterObserved &&
          !first.stockComplete && first.acceptedProduction[0] == 1 && g_renderFactoryCount == 160 &&
          g_snapshotScratch.factories[1].stockComplete);
    coal.resource = denied;
    ResetTransactionFrame();
    ApplyTransaction(list[0], &coal, 1);
    CloseTransactionFrame();
    ObserveBuildings(g_game, ++g_observationTick);
    Check("stale_resource_is_not_accepted", !first.transactionComplete && g_transactionCaptureEnabled);

    static HeatPlant plant;
    plant.Init(41, 10.0f);
    void* heat = &plant.building;
    const char* epoch = "20261222T000000000Z-00000003-00000001-1";
    HeatLane::Init();
    Open<HeatLane>(1, "HeatBudget", epoch, 730, &heat, 1);
    probes = 0;
    HeatLane::Tick(1, "HeatBudget", epoch, 731, &heat, 1);
    SetVector(heat, PF_B_STORAGES, denied, denied + PF_S_STRIDE);
    HeatLane::Tick(1, "HeatBudget", epoch, 731, &heat, 1);
    HeatHistoryHealth health = {};
    HeatHistoryGetHealth(&health);
    Check("heat_sampling_without_queries", !probes && health.integrated >= 2 && !health.invalidSamples);

    PanelFamilyConfig config = {};
    config.buildingTypeDescOffset = g_buildingTypeDesc;
    config.typeDescTypeOffset = g_typeDescType;
    config.completionOffset = g_completion;
    PanelFamiliesInit(H, &config);
    static LaneSample sample;
    static BYTE town[0x110];
    memcpy(town + 0x10, L"Mill", sizeof(L"Mill"));
    At<void*>(list[0], 0x108) = town;
    wchar_t name[128];
    probes = 0;
    Check("identity_and_town_without_queries",
          PanelIdentify(list[0], &g_mill, FACTORY_TYPE, &sample) == LANE_SAMPLED &&
          PanelIdentify(denied, &g_mill, FACTORY_TYPE, &sample) == LANE_UNREADABLE &&
          StatsBuildingTown(list[0], name, 128) && !wcscmp(name, L"Mill") && !probes);
    VirtualFree(denied, 0, MEM_RELEASE);
}

#include "sampler_faults_test.h"

// Without a group, all scenarios except the isolated benchmark and fault injections run.
bool Selected(int argc, char** argv, const char* group)
{
    return argc < 3 || strcmp(argv[2], group) == 0;
}

} // namespace

// usage: stage1_regression_harness EMPTY_DIRECTORY [GROUP]
int main(int argc, char** argv)
{
    if (argc != 2 && argc != 3) return 2;
    g_root = argv[1];
    static const size_t imageSize = 0xB00000;
    unsigned char* image =
        (unsigned char*)VirtualAlloc(NULL, imageSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!image) return 2;
    g_testHost.apiVersion = TSM_API_VERSION;
    g_testHost.structSize = sizeof(g_testHost);
    g_testHost.exeBase = image;
    g_testHost.exeSize = imageSize;
    g_testHost.baseDir = g_root;
    g_testHost.log = Log;
    g_testHost.readablePtr = Readable;
    g_testHost.faultFilter = Filter;
    g_testHost.configInt = ConfigInt;
    g_testHost.configString = ConfigString;
    TsmBind(&g_testHost);
    // These fixtures call ObserveBuildings directly, bypassing h_BuildingDispatch.
    InterlockedExchange(&g_expectedThread, (LONG)GetCurrentThreadId());
    StatsRenderInit(H, image, (void*)1, NULL);
    // As the plugin does whatever is switched on: saves are linked for these lanes even when off.
    WaterHistoryConfig noWater = {};
    PanelFamilyConfig noPanels = {};
    WaterHistoryInit(H, &noWater);
    PanelFamiliesInit(H, &noPanels);
    DoJobTicketsInit(H, false, &noPanels);

    InitGood(0, "gravel", 0);
    At<int>(g_goods[0], 0x44) = -1; // counted, so no resource registry is needed
    InitGood(1, "heat", -5);
    InitGood(2, "coal", 0);
    InitType(&g_warehouseType, "warehouse", 5);
    InitType(&g_stopType, "bus_stop", 1);
    InitType(&g_mineType7, "coal_mine", 7);
    At<int>(&g_mineType7, 0x370) = 2;
    static Entry ore = { g_goods[2], 120.0f, 0.0f };
    SetVector(&g_mineType7, 0x8C8, &ore, &ore + 1);
    InitType(&g_heatType, "heating_plant", 70);
    static Entry heatOut = { g_goods[1], 1.0f, 0.0f }, heatIn = { g_goods[2], 0.5f, 0.0f };
    SetVector(&g_heatType, 0x8C8, &heatOut, &heatOut + 1);
    SetVector(&g_heatType, 0x898, &heatIn, &heatIn + 1);
    At<int>(&g_heatType, 0xA1C) = 5;
    At<int>(&g_person, 0x748) = 1;

    static Warehouse house, otherHouse;
    static Stop stop, otherStop;
    static Mine mine;
    static HeatPlant plant;
    static WaterPlant works;
    InitWaterTypes();
    works.Init(61, 30.0f);
    house.Init(&g_warehouseType, 12, -8.0f, 250.0f);
    otherHouse.Init(&g_warehouseType, 55, 640.0f, 7.0f);
    stop.Init(&g_stopType, 31, 3.0f);
    otherStop.Init(&g_stopType, 56, 640.0f);
    stop.SetQueue(2);
    mine.Init(77, 42.0f);
    plant.Init(41, 10.0f);

    if (argc == 3 && Selected(argc, argv, "budget")) SampleBudget();
    if (argc == 3 && Selected(argc, argv, "faults")) SampleFaults(house, stop, mine, plant, works);
    if (Selected(argc, argv, "sessions"))
    {
        MultiSession<StorageLane, StorageRenderBuilding>(&house.building);
        MultiSession<StationLane, StorageRenderBuilding>(&stop.building);
        MultiSession<MineLane, MineRenderBuilding>(&mine.building);
        MultiSession<HeatLane, HeatRenderBuilding>(&plant.building);
        MultiSession<WaterLane, WaterRenderBuilding>(&works.building);
        SourceOrder();
        BadLineCostsOnlyItself();
    }
    if (Selected(argc, argv, "caps"))
    {
        static Warehouse houses[STORAGE_MAX_BUILDINGS + 44];
        static Stop stops[STORAGE_MAX_BUILDINGS + 44];
        static Mine mines[MINE_HISTORY_MAX_BUILDINGS + 12];
        for (int i = 0; i < STORAGE_MAX_BUILDINGS + 44; ++i)
        {
            houses[i].Init(&g_warehouseType, i, i * 8.0f, 100.0f + i);
            stops[i].Init(&g_stopType, i, i * 8.0f);
            stops[i].SetQueue(1 + i % 5);
        }
        for (int i = 0; i < MINE_HISTORY_MAX_BUILDINGS + 12; ++i) mines[i].Init(i, i * 8.0f);
        Check("caps_are_generous",
              STORAGE_MAX_BUILDINGS >= 256 && MINE_HISTORY_MAX_BUILDINGS >= 128);
        OverCap<StorageLane, StorageRenderBuilding>(houses, STORAGE_MAX_BUILDINGS + 44,
                                                    STORAGE_MAX_BUILDINGS);
        OverCap<StationLane, StorageRenderBuilding>(stops, STORAGE_MAX_BUILDINGS + 44,
                                                    STORAGE_MAX_BUILDINGS);
        OverCap<MineLane, MineRenderBuilding>(mines, MINE_HISTORY_MAX_BUILDINGS + 12,
                                              MINE_HISTORY_MAX_BUILDINGS);
        DemolitionChurn();
        ReloadAtCap<StorageLane, StorageRenderBuilding>(houses, STORAGE_MAX_BUILDINGS);
        ReloadAtCap<StationLane, StorageRenderBuilding>(stops, STORAGE_MAX_BUILDINGS);
        static WaterPlant plants[WATER_HISTORY_MAX_BUILDINGS + 12];
        for (int i = 0; i < WATER_HISTORY_MAX_BUILDINGS + 12; ++i)
            plants[i].Init(i, i * 8.0f, i & 1 ? &g_sewageType : &g_waterType);
        // The first day a plant is seen is shown as a gap.
        OverCap<WaterLane, WaterRenderBuilding>(plants, WATER_HISTORY_MAX_BUILDINGS + 12,
                                                WATER_HISTORY_MAX_BUILDINGS, 4);
        ReloadAtCap<WaterLane, WaterRenderBuilding>(plants, WATER_HISTORY_MAX_BUILDINGS, 731);
    }
    if (Selected(argc, argv, "frame"))
    {
        TransactionFrameOverflow();
        FactoryFrameCounts();
    }
    if (Selected(argc, argv, "water"))
    {
        WaterSlots();
        WaterValues();
    }
    if (Selected(argc, argv, "republic")) NewRepublic();
    if (Selected(argc, argv, "flow")) ServedOrGaveUp();
    if (Selected(argc, argv, "tables"))
    {
        static const char* const labels[] = { "corrupt", "truncated", "missing" };
        for (int damage = 0; damage < 3; ++damage)
        {
            DamagedTable<StorageLane>(&house, &otherHouse, (Damage)damage, labels[damage]);
            DamagedTable<StationLane>(&stop, &otherStop, (Damage)damage, labels[damage]);
        }
        static TypeDesc bigWarehouse, bigStop;
        InitType(&bigWarehouse, "warehouse_large", 5);
        InitType(&bigStop, "bus_station", 1);
        GenerationGuard<StorageLane>(&house, &bigWarehouse);
        GenerationGuard<StationLane>(&stop, &bigStop);
        LockedTable();
        FailedSaveIsRetried();
        FactoryTable();
        FactoryIds();
    }
    if (Selected(argc, argv, "worlds"))
    {
        WorldsApart();
        SaveThenLoad();
        ManyFactories();
    }
    if (Selected(argc, argv, "slots"))
    {
        ReusedSlot("Main", L"Main", L"Main", true);
        ReusedSlot("Named", L"Named", L"Named", false);
        // One Windows folder, saved to and loaded from under two spellings.
        ReusedSlot("Accent", L"Caf\x00E9", L"CAF\x00E9", true);
        ReusedSlot("Cyrillic", L"\x0413\x043E\x0440\x043E\x0434", L"\x0433\x041E\x0440\x043E\x0434", true);
        static Warehouse nextHouse;
        static Stop nextStop;
        static Mine otherMine, nextMine;
        static HeatPlant otherPlant, nextPlant;
        nextHouse.Init(&g_warehouseType, 12, -8.0f, 75.0f); // as the old ones, to the serial
        nextStop.Init(&g_stopType, 31, 3.0f);
        otherMine.Init(79, 660.0f);
        nextMine.Init(77, 42.0f);
        otherPlant.Init(43, 660.0f);
        nextPlant.Init(41, 10.0f);
        ReusedLaneSlot<StorageLane, StorageRenderBuilding>(&house, &otherHouse, &nextHouse);
        ReusedTable<StorageLane>();
        ReusedLaneSlot<StationLane, StorageRenderBuilding>(&stop, &otherStop, &nextStop);
        ReusedTable<StationLane>();
        ReusedLaneSlot<MineLane, MineRenderBuilding>(&mine, &otherMine, &nextMine);
        ReusedLaneSlot<HeatLane, HeatRenderBuilding>(&plant, &otherPlant, &nextPlant);
        static WaterPlant otherWorks, nextWorks;
        otherWorks.Init(63, 660.0f, &g_sewageType);
        nextWorks.Init(61, 30.0f);
        ReusedLaneSlot<WaterLane, WaterRenderBuilding>(&works, &otherWorks, &nextWorks);
        FoldedSlots();
        SmallTown();
        PendingSlots();
        {
            static Warehouse staleHouse;
            static Stop staleStop;
            staleHouse.Init(&g_warehouseType, 91, 140.0f, 50.0f);
            staleStop.Init(&g_stopType, 92, 150.0f);
            staleStop.SetQueue(3);
            strcpy_s((char*)staleHouse.building.bytes + 0x4, 64, "stale_previous_building");
            strcpy_s((char*)staleStop.building.bytes + 0x4, 64, "stale_previous_station");
            void* houses[1] = { &staleHouse.building };
            void* stops[1] = { &staleStop.building };
            const char* epoch = "20261226T000000000Z-00000099-00000001-1";
            StorageLane::Init();
            Open<StorageLane>(991, "StaleSlotName", epoch, 700, houses, 1);
            PlayDays<StorageLane>(991, "StaleSlotName", epoch, 700, 701, houses, 1);
            StorageDayHealth storageHealth = {};
            StorageHistoryGetDayHealth(&storageHealth);
            memset(&g_view, 0, sizeof(g_view));
            const bool storageOk = StorageLane::Copy(&staleHouse.building, &g_view) &&
                                   strcmp(g_view.definition, "warehouse") == 0 &&
                                   storageHealth.invalidSamples == 0;
            StationLane::Init();
            Open<StationLane>(992, "StaleSlotName", epoch, 700, stops, 1);
            PlayDays<StationLane>(992, "StaleSlotName", epoch, 700, 701, stops, 1);
            StorageDayHealth stationHealth = {};
            StationHistoryGetDayHealth(&stationHealth);
            memset(&g_view, 0, sizeof(g_view));
            const bool stationOk = StationLane::Copy(&staleStop.building, &g_view) &&
                                   strcmp(g_view.definition, "bus_stop") == 0 &&
                                   stationHealth.invalidSamples == 0;
            Check("stale_serialized_name_accepted_for_station_and_storage", storageOk && stationOk);
        }
    }
    if (Selected(argc, argv, "replaced"))
    {
        static Warehouse nextHouse;
        static Stop nextStop;
        static Mine nextMine;
        static HeatPlant nextPlant;
        nextHouse.Init(&g_warehouseType, 13, -8.0f, 75.0f);
        nextStop.Init(&g_stopType, 32, 3.0f);
        nextMine.Init(77, 42.0f); // these two are told apart by nothing but the absence
        nextPlant.Init(41, 10.0f);
        Replaced<StorageLane, StorageRenderBuilding>(&house, &nextHouse);
        Replaced<StationLane, StorageRenderBuilding>(&stop, &nextStop);
        Replaced<MineLane, MineRenderBuilding>(&mine, &nextMine);
        Replaced<HeatLane, HeatRenderBuilding>(&plant, &nextPlant);
        static WaterPlant nextWorks;
        nextWorks.Init(61, 30.0f);
        Replaced<WaterLane, WaterRenderBuilding>(&works, &nextWorks);
        HeatAnchorsStayUnique(&plant);
    }
    if (Selected(argc, argv, "damage"))
    {
        static Mine otherMine;
        static HeatPlant otherPlant;
        otherMine.Init(78, 640.0f);
        otherPlant.Init(42, 640.0f);
        DamagedRanking();
        PlayOrder();
        TornArchive<MineLane, MineRenderBuilding>(&mine, &otherMine);
        TornArchive<HeatLane, HeatRenderBuilding>(&plant, &otherPlant);
        static WaterPlant otherWorks;
        otherWorks.Init(62, 640.0f, &g_sewageType);
        TornArchive<WaterLane, WaterRenderBuilding>(&works, &otherWorks);
    }

    if (Selected(argc, argv, "water")) WaterRepublic(); // last: it loads a save of its own
    if (Selected(argc, argv, "panels")) PanelRepublic(); // and so does this

    if (Selected(argc, argv, "diagnostics")) FactoryDiagnostics();
    Check("the_lists_agree_with_the_panels", !g_unlisted && (g_listed || argc == 3));
    printf("RESULT %s failures=%d\n", g_failures ? "fail" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
