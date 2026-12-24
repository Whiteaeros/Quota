// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_HEAT_TRANSACTION_PROBE_H
#define TESMIO_HEAT_TRANSACTION_PROBE_H

#include <stddef.h>

struct TsmHost;

// Read-only V4/V5 attribution probe. It observes the one existing transaction
// call-site patch and installs no hook of its own. Any attribution/summary canary
// failure permanently disables only this diagnostic lane.
struct HeatTransactionProbeConfig
{
    int enabled;
    unsigned heatPlantType;
    unsigned buildingsBeginOffset;
    unsigned buildingsEndOffset;
    unsigned buildingsCountCap;
    unsigned buildingTypeDescOffset;
    unsigned typeDescTypeOffset;
    unsigned typeDescNameOffset;
    unsigned serializationIndexOffset;
    unsigned summaryVectorOffset;
    unsigned summaryRecordStride;
    unsigned summaryRecordCap;
    unsigned reportEveryTicks;
    unsigned detailLineCap;
    char expectedPositiveResource[64];
    char expectedNegativeResource[64];
};

bool HeatTransactionProbeInit(const TsmHost* host,
                              const HeatTransactionProbeConfig* config);
void HeatTransactionProbeSetHookInstalled(int installed);
void HeatTransactionProbeBeginDispatch(void* game, long long tick);
void HeatTransactionProbeObserve(void* game, void* summary, void* r15Building,
                                 int callsite);
void HeatTransactionProbeEndDispatch(long long tick);

#endif
