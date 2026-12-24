// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#include "heat_history.h"
#include "history_persistence.h"
#include "tsm_abi.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

namespace
{
static const char* SAVE_FOLDER = "ColdStartSave";
static const char* EPOCH = "ColdStartEpoch";

struct Resource
{
    int type;
    int padding;
    char name[64];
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

struct TypeDescriptor
{
    int type;
    int padding;
    char name[64];
    PointerRange production;
    PointerRange consumption;
    int workersMax;
};

struct StorageEntry
{
    Resource* resource;
    float quantity;
    unsigned padding;
};

struct StorageRecord
{
    PointerRange entries;
    int kind;
    float capacity;
};

struct Building
{
    TypeDescriptor* typeDescriptor;
    int serializationIndex;
    float x;
    float z;
    float completion;
    float factor;
    void** workersBegin;
    void** workersEnd;
    PointerRange storage;
};

struct Fixture
{
    Resource heat;
    Resource fuel;
    RecipeEntry production[1];
    RecipeEntry consumption[1];
    TypeDescriptor typeDescriptor;
    StorageEntry storageEntries[1];
    StorageRecord storageRecords[1];
    void* workers[3];
    Building building;

    Fixture()
    {
        memset(this, 0, sizeof(*this));
        strcpy_s(heat.name, sizeof(heat.name), "heat");
        strcpy_s(fuel.name, sizeof(fuel.name), "coal");

        production[0].resource = &heat;
        production[0].rate = 1.0f;
        consumption[0].resource = &fuel;
        consumption[0].rate = 0.5f;

        typeDescriptor.type = 70;
        strcpy_s(typeDescriptor.name, sizeof(typeDescriptor.name), "heating_plant");
        typeDescriptor.production.begin = reinterpret_cast<unsigned char*>(production);
        typeDescriptor.production.end = reinterpret_cast<unsigned char*>(production + 1);
        typeDescriptor.production.capacity = typeDescriptor.production.end;
        typeDescriptor.consumption.begin = reinterpret_cast<unsigned char*>(consumption);
        typeDescriptor.consumption.end = reinterpret_cast<unsigned char*>(consumption + 1);
        typeDescriptor.consumption.capacity = typeDescriptor.consumption.end;
        typeDescriptor.workersMax = 5;

        storageEntries[0].resource = &fuel;
        storageEntries[0].quantity = 12.0f;
        storageRecords[0].entries.begin = reinterpret_cast<unsigned char*>(storageEntries);
        storageRecords[0].entries.end = reinterpret_cast<unsigned char*>(storageEntries + 1);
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
        building.storage.begin = reinterpret_cast<unsigned char*>(storageRecords);
        building.storage.end = reinterpret_cast<unsigned char*>(storageRecords + 1);
        building.storage.capacity = building.storage.end;
    }
};

static int ReadablePointer(const void* pointer, size_t size)
{
    return pointer && size ? 1 : 0;
}

static bool Fail(const char* message)
{
    fprintf(stderr, "heat cold-start harness: %s\n", message);
    return false;
}

static bool NearlyEqual(double left, double right)
{
    return fabs(left - right) < 1e-9;
}

static HeatHistoryConfig MakeConfig()
{
    HeatHistoryConfig config = {};
    config.enabled = 1;
    config.heatPlantType = 70;
    config.buildingTypeDescOffset = (unsigned)offsetof(Building, typeDescriptor);
    config.typeDescTypeOffset = (unsigned)offsetof(TypeDescriptor, type);
    config.typeDescNameOffset = (unsigned)offsetof(TypeDescriptor, name);
    config.serializationIndexOffset = (unsigned)offsetof(Building, serializationIndex);
    config.positionXOffset = (unsigned)offsetof(Building, x);
    config.positionZOffset = (unsigned)offsetof(Building, z);
    config.completionOffset = (unsigned)offsetof(Building, completion);
    config.factorOffset = (unsigned)offsetof(Building, factor);
    config.workersBeginOffset = (unsigned)offsetof(Building, workersBegin);
    config.workersEndOffset = (unsigned)offsetof(Building, workersEnd);
    config.workersMaxOffset = (unsigned)offsetof(TypeDescriptor, workersMax);
    config.workersCountCap = 16;
    config.consumptionRecipesOffset = (unsigned)offsetof(TypeDescriptor, consumption);
    config.productionRecipesOffset = (unsigned)offsetof(TypeDescriptor, production);
    config.recipeEntrySize = sizeof(RecipeEntry);
    config.recipeCountCap = 4;
    config.storageVectorOffset = (unsigned)offsetof(Building, storage);
    config.storageRecordStride = sizeof(StorageRecord);
    config.storageKindOffset = (unsigned)offsetof(StorageRecord, kind);
    config.storageCapacityOffset = (unsigned)offsetof(StorageRecord, capacity);
    config.storageEntryStride = sizeof(StorageEntry);
    config.storageRecordCap = 4;
    config.storageEntryCap = 4;
    config.storageTotalEntryCap = 4;
    config.heatStorageKind = 14;
    config.heatGJDisplayFactor = 0.02;
    return config;
}

static bool Initialize(const char* baseDirectory)
{
    static TsmHost host;
    memset(&host, 0, sizeof(host));
    host.apiVersion = TSM_API_VERSION;
    host.structSize = sizeof(host);
    host.baseDir = baseDirectory;
    host.readablePtr = ReadablePointer;
    HeatHistoryConfig config = MakeConfig();
    if (!HeatHistoryInit(&host, &config)) return Fail("HeatHistoryInit failed");
    HeatHistorySetTransactionHookInstalled(1);
    return true;
}

static HeatDispatchContext MakeContext(long long loadState, int day)
{
    HeatDispatchContext context = {};
    context.loadState = loadState;
    context.observationTick = day;
    context.contextSettled = 1;
    context.year = 1960;
    context.day = day;
    context.elapsedWeight = 0.5;
    strcpy_s(context.folder, sizeof(context.folder), SAVE_FOLDER);
    strcpy_s(context.epoch, sizeof(context.epoch), EPOCH);
    return context;
}

static HeatAcceptedSample MakeAccepted(Fixture* fixture, double generated, double consumed)
{
    HeatAcceptedSample accepted = {};
    accepted.hookInstalled = 1;
    accepted.observed = 1;
    accepted.complete = 1;
    accepted.applyCount = 1;
    accepted.resourceCount = 2;
    accepted.resources[0].resource = &fixture->heat;
    accepted.resources[0].produced = generated;
    accepted.resources[1].resource = &fixture->fuel;
    accepted.resources[1].consumed = consumed;
    return accepted;
}

static bool ObserveDay(Fixture* fixture, long long loadState, int day,
                       double generated, double consumed)
{
    HeatDispatchContext context = MakeContext(loadState, day);
    HeatHistoryBeginDispatch(&context);
    HeatAcceptedSample accepted = MakeAccepted(fixture, generated, consumed);
    HeatHistoryObserveBuilding(&fixture->building, &fixture->typeDescriptor, 70, &accepted);
    HeatHistoryEndDispatch();
    return true;
}

static bool CheckDay(const HeatRenderDay& day, int expectedDay, double generated,
                     double consumed, int expectedPartial)
{
    return day.year == 1960 && day.day == expectedDay && day.partial == expectedPartial &&
           day.generatedValid && day.fuelConsumedValid && day.fuelStockValid &&
           day.staffingValid && day.factorValid && NearlyEqual(day.generatedGJ, generated) &&
           NearlyEqual(day.fuelConsumed, consumed) && NearlyEqual(day.fuelStock, 12.0) &&
           NearlyEqual(day.fuelCapacity, 20.0) && NearlyEqual(day.workers, 3.0) &&
           NearlyEqual(day.workersMax, 5.0) && NearlyEqual(day.factor, 0.75);
}

static int CountLines(const char* path)
{
    FILE* file = NULL;
    if (fopen_s(&file, path, "rb") != 0 || !file) return -1;
    int lines = 0;
    for (int value = fgetc(file); value != EOF; value = fgetc(file))
        if (value == '\n') ++lines;
    fclose(file);
    return lines;
}

static int CountJsonlFiles(const char* directory)
{
    char pattern[MAX_PATH];
    if (sprintf_s(pattern, sizeof(pattern), "%s\\*.jsonl", directory) < 0) return -1;
    WIN32_FIND_DATAA found = {};
    HANDLE search = FindFirstFileA(pattern, &found);
    if (search == INVALID_HANDLE_VALUE)
    {
        DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? 0 : -1;
    }
    int count = 0;
    do
    {
        if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) ++count;
    } while (FindNextFileA(search, &found));
    FindClose(search);
    return count;
}

static bool ExistingNonemptyFile(const char* path)
{
    WIN32_FILE_ATTRIBUTE_DATA data = {};
    return GetFileAttributesExA(path, GetFileExInfoStandard, &data) &&
           !(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
           (data.nFileSizeHigh != 0 || data.nFileSizeLow != 0);
}

static bool Collect(const char* baseDirectory)
{
    char statsDirectory[MAX_PATH];
    sprintf_s(statsDirectory, sizeof(statsDirectory), "%s\\stats", baseDirectory);
    if (GetFileAttributesA(statsDirectory) != INVALID_FILE_ATTRIBUTES)
        return Fail("collect did not start with an absent stats directory");
    if (!Initialize(baseDirectory)) return false;

    Fixture fixture;
    HeatDispatchContext first = MakeContext(101, 10);
    HeatHistoryBeginDispatch(&first);
    HeatHistoryReporterPump();
    HeatHistoryBeginDispatch(&first);
    HeatAcceptedSample firstAccepted = MakeAccepted(&fixture, 1000.0, 2.0);
    HeatHistoryObserveBuilding(&fixture.building, &fixture.typeDescriptor, 70, &firstAccepted);
    HeatHistoryEndDispatch();

    HeatRenderBuilding visible = {};
    if (!HeatHistoryCopyBuildingForPointer(&fixture.building, &visible) ||
        visible.dayCount != 1 || visible.days[0].day != 10 || !visible.days[0].partial)
        return Fail("first collected day was not visible as partial");

    if (!ObserveDay(&fixture, 101, 11, 2500.0, 3.0)) return false;
    memset(&visible, 0, sizeof(visible));
    if (!HeatHistoryCopyBuildingForPointer(&fixture.building, &visible) ||
        visible.dayCount != 2 || !CheckDay(visible.days[1], 11, 100.0, 6.0, 0))
        return Fail("adjacent day did not become a complete visible day");

    HeatDispatchContext close = MakeContext(101, 12);
    HeatHistoryBeginDispatch(&close);
    HeatHistoryEndDispatch();
    HeatHistoryReporterPump();

    char heatDirectory[MAX_PATH];
    char archivePath[MAX_PATH];
    char sidecarPath[MAX_PATH];
    sprintf_s(heatDirectory, sizeof(heatDirectory), "%s\\stats\\%s\\heat",
              baseDirectory, SAVE_FOLDER);
    sprintf_s(archivePath, sizeof(archivePath), "%s\\%s.jsonl", heatDirectory, EPOCH);
    sprintf_s(sidecarPath, sizeof(sidecarPath), "%s\\identities.v1", heatDirectory);
    if (CountJsonlFiles(heatDirectory) != 1 || CountLines(archivePath) != 1)
        return Fail("collection did not write exactly one JSONL row");
    if (!ExistingNonemptyFile(sidecarPath))
        return Fail("collection did not write the identities sidecar");

    HeatHistoryHealth health = {};
    HeatHistoryGetHealth(&health);
    if (!health.archiveHealthy || health.ioErrors || health.droppedRows)
        return Fail("collection reported persistence errors");
    return true;
}

static bool Verify(const char* baseDirectory)
{
    if (!Initialize(baseDirectory)) return false;
    Fixture fixture;
    HeatDispatchContext context = MakeContext(202, 12);
    HeatHistoryBeginDispatch(&context);
    HeatHistoryReporterPump();
    HeatHistoryBeginDispatch(&context);
    HeatAcceptedSample accepted = MakeAccepted(&fixture, 500.0, 1.0);
    HeatHistoryObserveBuilding(&fixture.building, &fixture.typeDescriptor, 70, &accepted);
    HeatHistoryEndDispatch();

    HeatRenderBuilding visible = {};
    if (!HeatHistoryCopyBuildingForPointer(&fixture.building, &visible))
        return Fail("restart did not bind the persisted identity to a live pointer");
    const HeatRenderDay* persisted = NULL;
    for (int index = 0; index < visible.dayCount; ++index)
        if (visible.days[index].year == 1960 && visible.days[index].day == 11)
            persisted = &visible.days[index];
    if (!persisted) return Fail("pre-restart day was not seeded into the visible ring");
    if (!CheckDay(*persisted, 11, 100.0, 6.0, 0))
        return Fail("persisted visible metrics changed across restart");

    HeatHistoryHealth health = {};
    HeatHistoryGetHealth(&health);
    if (!health.archiveHealthy || health.ioErrors || health.droppedRows)
        return Fail("restart reported archive errors");
    return true;
}

static bool CheckOverflowSelection(const char* baseDirectory)
{
    HistoryPersistenceLane lane = {};
    lane.baseDir = baseDirectory;
    lane.directory = "heat";
    lane.kind = "heat";
    lane.idPrefix = "H";
    lane.lineagePrefix = "__heat_lineage_";
    lane.lineageMagic = "HEATLINE1\n";
    lane.ownerMagic = "HEATOWN1\n";
    lane.identityMagic = "HEATID1";
    lane.maximumUnitKind = 5; // sessions are ranked by the rows their lane can parse
    HistoryPersistenceArchiveReader reader = {};
    reader.file = INVALID_HANDLE_VALUE;
    if (!HistoryPersistenceBeginArchive(&lane, SAVE_FOLDER, &reader))
        return Fail("overflow archive selection failed");
    bool haveOriginal = false, haveOldest = false, haveNewestStale = false;
    for (int index = 0; index < reader.fileCount; ++index)
    {
        const char* path = reader.files[index];
        haveOriginal |= strstr(path, "ColdStartEpoch.jsonl") != NULL;
        haveOldest |= strstr(path, "stale-0000.jsonl") != NULL;
        haveNewestStale |= strstr(path, "stale-1023.jsonl") != NULL;
    }
    HistoryPersistenceCloseArchive(&reader);
    if (reader.fileCount != HISTORY_PERSISTENCE_FILE_CAPACITY || !reader.truncated ||
        !haveOriginal || haveOldest || !haveNewestStale)
        return Fail("overflow did not retain the exact newest bounded file set");
    return true;
}
} // namespace

int main(int argc, char** argv)
{
    if (argc != 3)
    {
        fprintf(stderr, "usage: heat_history_cold_start_harness collect|verify|overflow BASE_DIRECTORY\n");
        return 2;
    }
    bool ok = strcmp(argv[1], "collect") == 0 ? Collect(argv[2]) :
              strcmp(argv[1], "verify") == 0 ? Verify(argv[2]) :
              strcmp(argv[1], "overflow") == 0 ? CheckOverflowSelection(argv[2]) : false;
    if (!ok && strcmp(argv[1], "collect") != 0 && strcmp(argv[1], "verify") != 0 &&
        strcmp(argv[1], "overflow") != 0)
        fprintf(stderr, "heat cold-start harness: unknown mode %s\n", argv[1]);
    return ok ? 0 : 1;
}
