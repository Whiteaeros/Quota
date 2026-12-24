// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// QPC ticks until the health report. No timing lock around game reads,
// rendering, the original game dispatch or any part of logging.
enum StatsPhase
{
    PERF_M1, PERF_STORAGE, PERF_STATION, PERF_SERVED, PERF_MINE,
    PERF_HEAT, PERF_WATER, PERF_PANELS, PERF_TICKETS, PERF_PHASES
};
struct StatsPerfTick
{
    LONG64 phase[PERF_PHASES];
    int vehicles;
};
struct StatsPerfWindow
{
    StatsPerfTick sum;
    int buildings;
    LONG64 ticks, total, maximum;
    LONG64 renders, renderTotal, renderMaximum;
};
inline StatsPerfTick StatsPerfTickData; // simulation thread only
inline StatsPerfWindow g_statsPerf;
inline SRWLOCK g_statsPerfLock = SRWLOCK_INIT;

inline LONG64 StatsPerfNow()
{
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}
// Per-phase timing is a diagnostic build option, not part of normal sampling.
inline LONG64 StatsPhaseStart()
{
#if STATS_PERF_DETAIL
    return StatsPerfNow();
#else
    return 0;
#endif
}
inline void StatsPerfFinish(StatsPhase phase, LONG64 start)
{
#if STATS_PERF_DETAIL
    StatsPerfTickData.phase[phase] += StatsPerfNow() - start;
#else
    (void)phase; (void)start;
#endif
}
template<class Operation>
inline void StatsPerfMeasure(StatsPhase phase, Operation run)
{
    LONG64 start = StatsPhaseStart();
    run();
    StatsPerfFinish(phase, start);
}
inline void StatsPerfRender(LONG64 start)
{
    LONG64 elapsed = StatsPerfNow() - start;
    AcquireSRWLockExclusive(&g_statsPerfLock);
    ++g_statsPerf.renders;
    g_statsPerf.renderTotal += elapsed;
    if (elapsed > g_statsPerf.renderMaximum) g_statsPerf.renderMaximum = elapsed;
    ReleaseSRWLockExclusive(&g_statsPerfLock);
}
inline void StatsPerfPublish(LONG64 start, int buildings)
{
    LONG64 elapsed = StatsPerfNow() - start;
    AcquireSRWLockExclusive(&g_statsPerfLock);
    ++g_statsPerf.ticks;
    g_statsPerf.total += elapsed;
    if (elapsed > g_statsPerf.maximum) g_statsPerf.maximum = elapsed;
    g_statsPerf.buildings = buildings;
    g_statsPerf.sum.vehicles = StatsPerfTickData.vehicles;
    for (int i = 0; i < PERF_PHASES; ++i) g_statsPerf.sum.phase[i] += StatsPerfTickData.phase[i];
    ReleaseSRWLockExclusive(&g_statsPerfLock);
}
