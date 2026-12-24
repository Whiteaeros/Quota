// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_STATS_ELECTRICITY_CALIBRATION_H
#define TESMIO_STATS_ELECTRICITY_CALIBRATION_H

struct TsmHost;

#define STATS_ELECTRICITY_CALIBRATION_COPY_CAPACITY 2048

enum StatsElectricityBoundaryKind
{
    STATS_ELECTRICITY_BOUNDARY_UTILITY = 1,
    STATS_ELECTRICITY_BOUNDARY_TRANSACTION = 2,
};

struct StatsElectricityCalibrationEndpoint
{
    unsigned long long sequence;
    unsigned long long hostCycles;
    void* record;
    int recordIndex;
    float availableRaw;
    float serviceRaw;
    float acceptedAccumulatorRaw;
    float configuredMaximumRaw;
    float instantaneousWattageRaw;
    float offeredSnapshotRaw;
    float productionFactor;
    int workers;
    int workersNeeded;
};

struct StatsElectricityCalibrationBracket
{
    unsigned long long bracketId;
    long long tick;
    long long loadState;
    long long gapGeneration;
    void* building;
    int logicalId;
    int generation;
    int boundaryKind;
    int callsite;
    int simulationDeltaValid;
    float simulationDeltaRaw;
    StatsElectricityCalibrationEndpoint enter;
    StatsElectricityCalibrationEndpoint exit;
};

struct StatsElectricityCalibrationOpen
{
    void* building;
    int boundaryKind;
    int callsite;
    int valid;
    int simulationDeltaValid;
    float simulationDeltaRaw;
    StatsElectricityCalibrationEndpoint enter;
};

struct StatsElectricityCalibrationHealth
{
    long long published;
    long long invalidBrackets;
    long long droppedBrackets;
    long long gapGeneration;
    long long ringDepth;
};

void StatsElectricityCalibrationInit(const TsmHost* host, int enabled,
                                     unsigned long workersBegin,
                                     unsigned long workersEnd,
                                     unsigned long workersNeeded,
                                     unsigned long productionFactor,
                                     unsigned long timerObjectRva,
                                     unsigned long timerStepRva);
bool StatsElectricityCalibrationInstall(void);
void StatsElectricityCalibrationBeginDispatch(long long tick, long long loadState);
void StatsElectricityCalibrationAbortDispatch(void);
void StatsElectricityCalibrationFinishDispatch(void* targetBuilding, int logicalId,
                                               int generation, long long loadState);
bool StatsElectricityCalibrationEnter(void* building, int boundaryKind, int callsite,
                                     StatsElectricityCalibrationOpen* open);
void StatsElectricityCalibrationExit(StatsElectricityCalibrationOpen* open);
int StatsElectricityCalibrationCopy(StatsElectricityCalibrationBracket* out, int capacity);
void StatsElectricityCalibrationGetHealth(StatsElectricityCalibrationHealth* out);

#endif
