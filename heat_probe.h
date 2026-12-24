// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_HEAT_PROBE_H
#define TESMIO_HEAT_PROBE_H

#include <stddef.h>

struct TsmHost;

// Read-only type-70 heating-plant diagnostic. It rides the existing building
// dispatcher and factory-family panel hooks, installs no hook, draws nothing,
// and never writes game memory. All offsets are version-pinned in [heatprobe].
struct HeatProbeConfig
{
    int enabled;
    unsigned buildingsBeginOffset;
    unsigned buildingsEndOffset;
    unsigned countCap;
    unsigned reportEveryTicks;
    unsigned detailLineCap;

    unsigned buildingTypeDescOffset;
    unsigned typeDescTypeOffset;
    unsigned typeDescNameOffset;
    unsigned serializationIndexOffset;
    unsigned heatPlantType;
    unsigned heatSubstationType;
    unsigned heatSwitchType;
    unsigned factorOffset;

    unsigned workersBeginOffset;
    unsigned workersEndOffset;
    unsigned workersMaxOffset;       // td+0xA1C: panel "max.", NOT middle requirement
    unsigned workersCountCap;

    unsigned consumptionRecipesOffset;
    unsigned productionRecipesOffset;
    unsigned recipeEntrySize;
    unsigned recipeCountCap;

    unsigned storageVectorOffset;
    unsigned storageRecordStride;
    unsigned storageKindOffset;
    unsigned storageCapacityOffset;
    unsigned storageEntryStride;
    unsigned storageRecordCap;
    unsigned storageEntryCap;
    unsigned storageTotalEntryCap;
    unsigned heatStorageKind;

    unsigned windowBuildingOffset;
};

bool HeatProbeInit(const TsmHost* host, const HeatProbeConfig* config);

// Sim-thread only, after the existing 0x1523B0 dispatcher returns.
void HeatProbeObserve(void* game, long long tick);

// Render-thread diagnostic called from the existing 0x7D74D0 post-hook. It does
// not install or own a hook; it only proves that the shared hook sees type 70.
void HeatProbeObservePanel(void* window);

#endif
