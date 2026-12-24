// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <float.h>
#include <string.h>

#include "tsm_abi.h"
#include "electricity_probe.h"
#include "stats_sample_range.h"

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

struct ElectricityProbeFrame
{
    volatile LONG sequence;
    long long tick;
    long long loadState;
    int count;
    StatsElectricityRawSample samples[STATS_ELECTRICITY_PROBE_CAPACITY];
};

static const TsmHost* g_host;
static ElectricityProbeFrame g_frame;
static LONG g_lastCopiedSequence;

static bool FiniteNonnegative(float value)
{
    return _finite(value) && value >= 0.0f;
}

void StatsElectricityProbeInit(const TsmHost* host)
{
    g_host = host;
    memset(&g_frame, 0, sizeof(g_frame));
    g_lastCopiedSequence = 0;
}

void StatsElectricityProbeBeginFrame(long long tick, long long loadState)
{
    InterlockedIncrement(&g_frame.sequence);
    g_frame.tick = tick;
    g_frame.loadState = loadState;
    g_frame.count = 0;
}

void StatsElectricityProbeEndFrame(void)
{
    MemoryBarrier();
    InterlockedIncrement(&g_frame.sequence);
}

void StatsElectricityProbeAbortFrame(void)
{
    g_frame.count = 0;
    MemoryBarrier();
    if (InterlockedCompareExchange(&g_frame.sequence, 0, 0) & 1)
        InterlockedIncrement(&g_frame.sequence);
}

static __declspec(noinline) void ReadElectricity(void* buildingPointer, int logicalId,
                                                int generation, long long tick)
{
    BYTE* building = (BYTE*)buildingPointer;
    if (!StatsSampleRange(building + STORAGE_BEGIN_OFFSET, sizeof(BYTE*) * 3)) return;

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
        return;

    StatsElectricityRawSample observed = {};
    observed.building = building;
    observed.tick = tick;
    observed.logicalId = logicalId;
    observed.generation = generation;
    int matches = 0;
    int count = (int)((b - a) / STORAGE_RECORD_STRIDE);
    for (int index = 0; index < count; index++)
    {
        BYTE* record = begin + (size_t)index * STORAGE_RECORD_STRIDE;
        if (*(int*)(record + RECORD_TYPE_OFFSET) != ELECTRICITY_RECORD_TYPE) continue;
        float consumed = *(float*)(record + RECORD_CONSUMED_OFFSET);
        float wattage = *(float*)(record + RECORD_WATTAGE_OFFSET);
        float maximum = *(float*)(record + RECORD_MAXIMUM_OFFSET);
        if (!FiniteNonnegative(consumed) || !FiniteNonnegative(wattage) ||
            !FiniteNonnegative(maximum))
            return;
        matches++;
        observed.consumedAccumulatorRaw = consumed;
        observed.instantaneousWattageRaw = wattage;
        observed.configuredMaximumRaw = maximum;
    }
    if (matches != 1) return;
    observed.valid = 1;
    g_frame.samples[g_frame.count++] = observed;
}

// Only commit a complete record. An unread optional diagnostic must never
// discard a factory observation or make its accepted flow look incomplete.
__declspec(noinline) void StatsElectricityProbeObserve(void* buildingPointer, int logicalId,
                                                       int generation, long long tick)
{
    if (!g_host || !buildingPointer || logicalId <= 0 || generation < 0 ||
        g_frame.count >= STATS_ELECTRICITY_PROBE_CAPACITY) return;
    __try { ReadElectricity(buildingPointer, logicalId, generation, tick); }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

int StatsElectricityProbeCopy(StatsElectricityRawSample* out, int capacity,
                              long long expectedTick, long long expectedLoadState)
{
    if (!out || capacity <= 0) return 0;
    for (int attempt = 0; attempt < 4; attempt++)
    {
        LONG before = InterlockedCompareExchange(&g_frame.sequence, 0, 0);
        if ((before & 1) || before == g_lastCopiedSequence) continue;
        long long tick = g_frame.tick;
        long long loadState = g_frame.loadState;
        int count = g_frame.count;
        if (count < 0 || count > STATS_ELECTRICITY_PROBE_CAPACITY || count > capacity)
            return 0;
        if (tick != expectedTick || loadState != expectedLoadState) return 0;
        memcpy(out, g_frame.samples, (size_t)count * sizeof(*out));
        MemoryBarrier();
        LONG after = InterlockedCompareExchange(&g_frame.sequence, 0, 0);
        if (before != after || (after & 1)) continue;
        g_lastCopiedSequence = after;
        return count;
    }
    return 0;
}
