// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "stats_sample_range.h"
#include <float.h>
#include <intrin.h>
#include <math.h>
#include <string.h>

#include "tsm_abi.h"
#include "electricity_calibration.h"

#define UTILITY_RVA 0x1D6680
#define STORAGE_BEGIN_OFFSET 0x970
#define STORAGE_END_OFFSET 0x978
#define STORAGE_CAPACITY_OFFSET 0x980
#define STORAGE_RECORD_STRIDE 0xE0
#define STORAGE_RECORD_LIMIT 16
#define ELECTRICITY_RECORD_TYPE 9
#define RECORD_TYPE_OFFSET 0x90
#define RECORD_CONSUMED_OFFSET 0xA8
#define RECORD_WATTAGE_OFFSET 0xB0
#define RECORD_MAXIMUM_OFFSET 0x8C
#define OFFERED_SNAPSHOT_OFFSET 0x1100
#define TYPE_DESCRIPTOR_OFFSET 0x318
#define CALIBRATION_RING_CAPACITY 2048
#define CALIBRATION_RING_MASK (CALIBRATION_RING_CAPACITY - 1)
#define CALIBRATION_STAGE_CAPACITY 32
#define ACTIVE_UTILITY_DEPTH 4

typedef void (*t_UtilityUpdate)(void*, void*);
typedef float (*t_PowerTime)(void*, float, bool, bool);

static const TsmHost* g_host;
static int g_enabled;
static unsigned long g_workersBegin;
static unsigned long g_workersEnd;
static unsigned long g_workersNeeded;
static unsigned long g_productionFactor;
static unsigned long g_timerObjectRva;
static unsigned long g_timerStepRva;
static t_UtilityUpdate g_utilityUpdate;
static t_PowerTime g_powerTime;

static void* g_targetBuilding;
static int g_targetLogicalId;
static int g_targetGeneration;
static long long g_targetLoadState;
static DWORD g_dispatchThread;
static long long g_dispatchTick;
static long long g_dispatchLoadState;
static int g_dispatchActive;
static int g_stageInvalid;
static int g_stageCount;
static StatsElectricityCalibrationBracket g_stage[CALIBRATION_STAGE_CAPACITY];
static StatsElectricityCalibrationOpen* g_activeUtility[ACTIVE_UTILITY_DEPTH];
static int g_activeUtilityCount;

static StatsElectricityCalibrationBracket g_ring[CALIBRATION_RING_CAPACITY];
static volatile LONG64 g_ringHead;
static volatile LONG64 g_ringTail;
static volatile LONG64 g_published;
static volatile LONG64 g_invalidBrackets;
static volatile LONG64 g_droppedBrackets;
static volatile LONG64 g_gapGeneration;
static unsigned long long g_nextBracketId;
static unsigned long long g_nextEndpointSequence;

static bool FiniteNonnegative(float value)
{
    return _finite(value) && value >= 0.0f;
}

static __declspec(noinline) bool CaptureEndpointUnsafe(void* buildingPointer,
                                  StatsElectricityCalibrationEndpoint* endpoint)
{
    if (!g_host || !buildingPointer || !endpoint) return false;
    BYTE* building = (BYTE*)buildingPointer;
    if (!StatsSampleRange(building + STORAGE_BEGIN_OFFSET, sizeof(BYTE*) * 3) ||
        !StatsSampleRange(building + TYPE_DESCRIPTOR_OFFSET, sizeof(BYTE*)) ||
        !StatsSampleRange(building + g_productionFactor, sizeof(float)) ||
        !StatsSampleRange(building + g_workersBegin, sizeof(BYTE*)) ||
        !StatsSampleRange(building + g_workersEnd, sizeof(BYTE*)) ||
        !StatsSampleRange(building + OFFERED_SNAPSHOT_OFFSET, sizeof(float)))
        return false;

    BYTE* typeDescriptor = *(BYTE**)(building + TYPE_DESCRIPTOR_OFFSET);
    if (!typeDescriptor || !StatsSampleRange(typeDescriptor + g_workersNeeded, sizeof(int)))
        return false;
    BYTE** workersBegin = *(BYTE***)(building + g_workersBegin);
    BYTE** workersEnd = *(BYTE***)(building + g_workersEnd);
    ULONG_PTR workerA = (ULONG_PTR)workersBegin;
    ULONG_PTR workerB = (ULONG_PTR)workersEnd;
    if ((!workersBegin && workersEnd) || workerB < workerA ||
        ((workerB - workerA) % sizeof(BYTE*)) != 0 ||
        (workerB - workerA) / sizeof(BYTE*) > 4096)
        return false;

    BYTE* begin = *(BYTE**)(building + STORAGE_BEGIN_OFFSET);
    BYTE* end = *(BYTE**)(building + STORAGE_END_OFFSET);
    BYTE* capacity = *(BYTE**)(building + STORAGE_CAPACITY_OFFSET);
    ULONG_PTR a = (ULONG_PTR)begin;
    ULONG_PTR b = (ULONG_PTR)end;
    ULONG_PTR c = (ULONG_PTR)capacity;
    if ((!begin && (end || capacity)) || a > b || b > c ||
        ((b - a) % STORAGE_RECORD_STRIDE) != 0 ||
        (b - a) / STORAGE_RECORD_STRIDE > STORAGE_RECORD_LIMIT ||
        (b > a && !StatsSampleRange(begin, (size_t)(b - a))))
        return false;

    BYTE* matchedRecord = NULL;
    int matchedIndex = -1;
    int matches = 0;
    int recordCount = (int)((b - a) / STORAGE_RECORD_STRIDE);
    for (int index = 0; index < recordCount; index++)
    {
        BYTE* record = begin + (size_t)index * STORAGE_RECORD_STRIDE;
        if (*(int*)(record + RECORD_TYPE_OFFSET) != ELECTRICITY_RECORD_TYPE) continue;
        matches++;
        matchedRecord = record;
        matchedIndex = index;
    }
    if (matches != 1 || !StatsSampleRange(matchedRecord, STORAGE_RECORD_STRIDE))
        return false;

    BYTE* entries = *(BYTE**)matchedRecord;
    BYTE* entriesEnd = *(BYTE**)(matchedRecord + sizeof(BYTE*));
    if (!entries || !entriesEnd || entriesEnd < entries ||
        (size_t)(entriesEnd - entries) < 0x10 || !StatsSampleRange(entries, 0x10))
        return false;

    float available = *(float*)(entries + 8);
    float service = *(float*)(entries + 0xC);
    float accepted = *(float*)(matchedRecord + RECORD_CONSUMED_OFFSET);
    float maximum = *(float*)(matchedRecord + RECORD_MAXIMUM_OFFSET);
    float wattage = *(float*)(matchedRecord + RECORD_WATTAGE_OFFSET);
    float offered = *(float*)(building + OFFERED_SNAPSHOT_OFFSET);
    float factor = *(float*)(building + g_productionFactor);
    if (!FiniteNonnegative(available) || !FiniteNonnegative(service) ||
        !FiniteNonnegative(accepted) || !FiniteNonnegative(maximum) ||
        !FiniteNonnegative(wattage) || !FiniteNonnegative(offered) ||
        !FiniteNonnegative(factor))
        return false;

    memset(endpoint, 0, sizeof(*endpoint));
    endpoint->sequence = ++g_nextEndpointSequence;
    endpoint->hostCycles = __rdtsc();
    endpoint->record = matchedRecord;
    endpoint->recordIndex = matchedIndex;
    endpoint->availableRaw = available;
    endpoint->serviceRaw = service;
    endpoint->acceptedAccumulatorRaw = accepted;
    endpoint->configuredMaximumRaw = maximum;
    endpoint->instantaneousWattageRaw = wattage;
    endpoint->offeredSnapshotRaw = offered;
    endpoint->productionFactor = factor;
    endpoint->workers = (int)((workerB - workerA) / sizeof(BYTE*));
    endpoint->workersNeeded = *(int*)(typeDescriptor + g_workersNeeded);
    return endpoint->workersNeeded >= 0;
}

static __declspec(noinline) bool CaptureEndpoint(void* buildingPointer,
                            StatsElectricityCalibrationEndpoint* endpoint)
{
    __try { return CaptureEndpointUnsafe(buildingPointer, endpoint); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void MarkInvalid(void)
{
    g_stageInvalid = 1;
    InterlockedIncrement64(&g_invalidBrackets);
    InterlockedIncrement64(&g_gapGeneration);
}

static __declspec(noinline) bool MatchesTimerStep(const volatile float* step, float amount)
{
    return StatsSampleRange((const void*)step, sizeof(float)) && *step == amount;
}

static __declspec(noinline) bool ExpectedAmount(float amount)
{
    __try { return MatchesTimerStep((const float*)(g_host->exeBase + g_timerStepRva), amount); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static float h_PowerTime(void* timer, float amount, bool flag1, bool flag2)
{
    float result = g_powerTime(timer, amount, flag1, flag2);
    if (!g_enabled || !g_dispatchActive ||
        GetCurrentThreadId() != g_dispatchThread || g_activeUtilityCount <= 0)
        return result;
    if (g_host && timer == g_host->exeBase + g_timerObjectRva &&
        !flag1 && !flag2 && ExpectedAmount(amount))
    {
        StatsElectricityCalibrationOpen* open = g_activeUtility[g_activeUtilityCount - 1];
        if (!_finite(result) || result < 0.0f)
            open->valid = 0;
        else if (!open->simulationDeltaValid)
        {
            open->simulationDeltaRaw = result;
            open->simulationDeltaValid = 1;
        }
        else if (fabsf(open->simulationDeltaRaw - result) > 0.0000001f)
            open->valid = 0;
    }
    return result;
}

static void h_UtilityUpdate(void* game, void* building)
{
    StatsElectricityCalibrationOpen open = {};
    bool capture = StatsElectricityCalibrationEnter(
        building, STATS_ELECTRICITY_BOUNDARY_UTILITY, 0, &open);
    g_utilityUpdate(game, building);
    if (capture) StatsElectricityCalibrationExit(&open);
}

void StatsElectricityCalibrationInit(const TsmHost* host, int enabled,
                                     unsigned long workersBegin,
                                     unsigned long workersEnd,
                                     unsigned long workersNeeded,
                                     unsigned long productionFactor,
                                     unsigned long timerObjectRva,
                                     unsigned long timerStepRva)
{
    g_host = host;
    g_enabled = enabled;
    g_workersBegin = workersBegin;
    g_workersEnd = workersEnd;
    g_workersNeeded = workersNeeded;
    g_productionFactor = productionFactor;
    g_timerObjectRva = timerObjectRva;
    g_timerStepRva = timerStepRva;
}

bool StatsElectricityCalibrationInstall(void)
{
    if (!g_enabled) return true;
    static const BYTE expected[] = {
        0x40, 0x53, 0x57, 0x48, 0x81, 0xEC, 0xB8, 0x00, 0x00,
        0x00, 0x83, 0xB9, 0xD8, 0x05, 0x00, 0x00, 0x00,
    };
    if (!g_host->patchIat(g_host->exeModule, "C3DDLL64.dll",
            "?PowerTime@C3D_TIMER@@QEAAMM_N0@Z", (void*)h_PowerTime,
            (void**)&g_powerTime, "stats calibration PowerTime"))
    {
        g_enabled = 0;
        return false;
    }
    bool installed = g_host->installInlineHook(g_host->exeBase + UTILITY_RVA,
        (void*)h_UtilityUpdate, (void**)&g_utilityUpdate, expected, sizeof(expected),
        "stats electricity utility") != 0;
    if (!installed) g_enabled = 0;
    return installed;
}

void StatsElectricityCalibrationBeginDispatch(long long tick, long long loadState)
{
    if (!g_enabled) return;
    g_dispatchThread = GetCurrentThreadId();
    g_dispatchTick = tick;
    g_dispatchLoadState = loadState;
    g_stageCount = 0;
    g_stageInvalid = 0;
    g_activeUtilityCount = 0;
    g_dispatchActive = 1;
}

void StatsElectricityCalibrationAbortDispatch(void)
{
    if (!g_enabled) return;
    g_dispatchActive = 0;
    g_stageCount = 0;
    g_activeUtilityCount = 0;
}

bool StatsElectricityCalibrationEnter(void* building, int boundaryKind, int callsite,
                                     StatsElectricityCalibrationOpen* open)
{
    if (!g_enabled || !open || !g_dispatchActive ||
        GetCurrentThreadId() != g_dispatchThread || building != g_targetBuilding ||
        g_dispatchLoadState != g_targetLoadState)
        return false;
    memset(open, 0, sizeof(*open));
    open->building = building;
    open->boundaryKind = boundaryKind;
    open->callsite = callsite;
    open->valid = CaptureEndpoint(building, &open->enter) ? 1 : 0;
    if (boundaryKind == STATS_ELECTRICITY_BOUNDARY_UTILITY)
    {
        if (g_activeUtilityCount >= ACTIVE_UTILITY_DEPTH)
        {
            open->valid = 0;
            MarkInvalid();
        }
        else g_activeUtility[g_activeUtilityCount++] = open;
    }
    return true;
}

void StatsElectricityCalibrationExit(StatsElectricityCalibrationOpen* open)
{
    if (!open || !g_enabled) return;
    if (open->boundaryKind == STATS_ELECTRICITY_BOUNDARY_UTILITY)
    {
        if (g_activeUtilityCount <= 0 ||
            g_activeUtility[g_activeUtilityCount - 1] != open)
        {
            MarkInvalid();
            g_activeUtilityCount = 0;
            return;
        }
        g_activeUtilityCount--;
    }
    StatsElectricityCalibrationEndpoint exit = {};
    if (!open->valid || !CaptureEndpoint(open->building, &exit) ||
        exit.record != open->enter.record || exit.recordIndex != open->enter.recordIndex)
    {
        MarkInvalid();
        return;
    }
    if (g_stageCount >= CALIBRATION_STAGE_CAPACITY)
    {
        MarkInvalid();
        return;
    }
    StatsElectricityCalibrationBracket* bracket = &g_stage[g_stageCount++];
    memset(bracket, 0, sizeof(*bracket));
    bracket->tick = g_dispatchTick;
    bracket->loadState = g_dispatchLoadState;
    bracket->building = open->building;
    bracket->boundaryKind = open->boundaryKind;
    bracket->callsite = open->callsite;
    bracket->simulationDeltaValid = open->simulationDeltaValid;
    bracket->simulationDeltaRaw = open->simulationDeltaRaw;
    bracket->enter = open->enter;
    bracket->exit = exit;
}

void StatsElectricityCalibrationFinishDispatch(void* targetBuilding, int logicalId,
                                               int generation, long long loadState)
{
    if (!g_enabled) return;
    g_dispatchActive = 0;
    bool sameTarget = targetBuilding && targetBuilding == g_targetBuilding &&
                      logicalId == g_targetLogicalId && generation == g_targetGeneration &&
                      loadState == g_targetLoadState && loadState == g_dispatchLoadState;
    if (g_targetBuilding && targetBuilding != g_targetBuilding)
        InterlockedIncrement64(&g_gapGeneration);
    if (g_stageCount > 0 && (!sameTarget || g_stageInvalid))
    {
        InterlockedAdd64(&g_droppedBrackets, g_stageCount);
        InterlockedIncrement64(&g_gapGeneration);
    }
    else if (g_stageCount > 0)
    {
        LONG64 head = InterlockedCompareExchange64(&g_ringHead, 0, 0);
        LONG64 tail = InterlockedCompareExchange64(&g_ringTail, 0, 0);
        if (head - tail + g_stageCount > CALIBRATION_RING_CAPACITY)
        {
            InterlockedAdd64(&g_droppedBrackets, g_stageCount);
            InterlockedIncrement64(&g_gapGeneration);
        }
        else
        {
            for (int index = 0; index < g_stageCount; index++)
            {
                StatsElectricityCalibrationBracket bracket = g_stage[index];
                bracket.bracketId = ++g_nextBracketId;
                bracket.logicalId = logicalId;
                bracket.generation = generation;
                bracket.gapGeneration =
                    InterlockedCompareExchange64(&g_gapGeneration, 0, 0);
                g_ring[(head + index) & CALIBRATION_RING_MASK] = bracket;
            }
            MemoryBarrier();
            InterlockedExchange64(&g_ringHead, head + g_stageCount);
            InterlockedAdd64(&g_published, g_stageCount);
        }
    }
    g_stageCount = 0;
    g_activeUtilityCount = 0;
    g_targetBuilding = targetBuilding;
    g_targetLogicalId = targetBuilding ? logicalId : 0;
    g_targetGeneration = targetBuilding ? generation : 0;
    g_targetLoadState = targetBuilding ? loadState : 0;
}

int StatsElectricityCalibrationCopy(StatsElectricityCalibrationBracket* out, int capacity)
{
    if (!g_enabled || !out || capacity <= 0) return 0;
    LONG64 tail = InterlockedCompareExchange64(&g_ringTail, 0, 0);
    LONG64 head = InterlockedCompareExchange64(&g_ringHead, 0, 0);
    LONG64 available = head - tail;
    int count = available < capacity ? (int)available : capacity;
    for (int index = 0; index < count; index++)
        out[index] = g_ring[(tail + index) & CALIBRATION_RING_MASK];
    MemoryBarrier();
    if (count > 0) InterlockedExchange64(&g_ringTail, tail + count);
    return count;
}

void StatsElectricityCalibrationGetHealth(StatsElectricityCalibrationHealth* out)
{
    if (!out) return;
    out->published = InterlockedCompareExchange64(&g_published, 0, 0);
    out->invalidBrackets = InterlockedCompareExchange64(&g_invalidBrackets, 0, 0);
    out->droppedBrackets = InterlockedCompareExchange64(&g_droppedBrackets, 0, 0);
    out->gapGeneration = InterlockedCompareExchange64(&g_gapGeneration, 0, 0);
    out->ringDepth = InterlockedCompareExchange64(&g_ringHead, 0, 0) -
                     InterlockedCompareExchange64(&g_ringTail, 0, 0);
}
