// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_STATS_ELECTRICITY_PROBE_H
#define TESMIO_STATS_ELECTRICITY_PROBE_H

struct TsmHost;

#define STATS_ELECTRICITY_PROBE_CAPACITY 64

struct StatsElectricityRawSample
{
    void* building;
    long long tick;
    int logicalId;
    int generation;
    int valid;
    float consumedAccumulatorRaw;
    float instantaneousWattageRaw;
    float configuredMaximumRaw;
};

void StatsElectricityProbeInit(const TsmHost* host);
void StatsElectricityProbeBeginFrame(long long tick, long long loadState);
void StatsElectricityProbeObserve(void* building, int logicalId, int generation,
                                   long long tick);
void StatsElectricityProbeEndFrame(void);
void StatsElectricityProbeAbortFrame(void);
int StatsElectricityProbeCopy(StatsElectricityRawSample* out, int capacity,
                              long long expectedTick, long long expectedLoadState);

#endif
