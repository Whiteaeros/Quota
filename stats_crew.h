// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Nov 24: 0x2F22DC copies type +A1C/+A20 to the two building targets.
// The slider at 0x7A64B0 and the independent adjustments at 0x73171B and
// 0x732317 can set them to zero. Read the stored counts, not a derived ratio.
static inline int StatsEffectiveCrew(const void* building, int typeMax, bool specialist = false)
{
    if (!building || typeMax <= 0) return typeMax;
    __try
    {
        const unsigned char* bytes = (const unsigned char*)building;
        const int target = *(const int*)(bytes + (specialist ? 0xDF0 : 0xDEC));
        return target >= 0 && target < typeMax ? target : typeMax;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return typeMax;
    }
}

// A collector configured for a different layout cannot assume the targets exist.
static inline bool StatsCrewLayout(unsigned workersBeginOffset, unsigned workersNeededOffset)
{
    return workersBeginOffset == 0xBC0 && workersNeededOffset == 0xA1C;
}
