// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_WATER_PROBE_H
#define TESMIO_WATER_PROBE_H

struct TsmHost;

struct WaterPanelProbeConfig
{
    int enabled;
    unsigned buildingTypeDescOffset;
    unsigned typeDescTypeOffset;
    unsigned typeDescNameOffset;
    unsigned buildingDefinitionOffset;
    unsigned consumptionRecipesOffset;
    unsigned productionRecipesOffset;
    unsigned recipeEntrySize;
};

struct WaterPanelProbeHealth
{
    int enabled;
    int faulted;
    unsigned long renderThreadId;
    unsigned long long hookCalls;
    unsigned long long type97Panels;
    unsigned long long type98Panels;
    unsigned long long attributionMismatches;
    unsigned long long invalidRates;
    unsigned long long faults;
};

void WaterPanelProbeInit(const TsmHost* host, const WaterPanelProbeConfig* config);
void WaterPanelProbeSetNativeDescriptors(void* water, void* usageWater);
void WaterPanelProbeObserve(void* window);
void WaterPanelProbeRecordFault(void);
void WaterPanelProbeGetHealth(WaterPanelProbeHealth* out);

#endif
