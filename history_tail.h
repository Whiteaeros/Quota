// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stddef.h>
#include <string.h>

// For short lists of heat, water and mine results. Caller holds the publication
// sequence check. Read and bound possibly changing lengths before indexing.
template <typename Building>
void HistoryCopyTail(Building* out, const Building& source, int maxDays)
{
    if (maxDays <= 0) { *out = source; return; }
    memcpy(out, &source, offsetof(Building, days));
    const int count = out->dayCount;
    const int capacity = sizeof(out->days) / sizeof(out->days[0]);
    out->span.count = 0;
    if (count < 0 || count > capacity) return; // caller rejects invalid counts
    out->dayCount = count < maxDays ? count : maxDays;
    memcpy(out->days, source.days + (count - out->dayCount), out->dayCount * sizeof(out->days[0]));
}
