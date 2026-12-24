// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_STATS_TOWN_H
#define TESMIO_STATS_TOWN_H

#include "stats_sample_range.h"

// Nov 24: the city reassignment
// pass stores the result of 0x34F2B0 at Building+0x108 (0x34ECDC). The town-only
// title branch 0x351A83 passes that pointer +0x10 to L"%ls". The constructor's
// UTF-16 copy at 0x34E0E0 is followed by the next field at +0x110.
bool StatsBuildingTown(const void* building, wchar_t* out, size_t cap)
{
    if (!out || !cap) return false;
    out[0] = 0;
    if (!building) return false;

    // Snapshot only the assigned town. Never run the game's lookup (it can
    // create cities), infer membership from coordinates, or retain game pointers.
    const size_t units = 128;
    wchar_t name[units];
    __try
    {
        const unsigned char* slot = (const unsigned char*)building + 0x108;
        const unsigned char* town;
        if (!StatsSampleRange(slot, sizeof(town))) return false;
        memcpy(&town, slot, sizeof(town));
        if (!StatsSampleRange(town, 0x10 + sizeof(name))) return false;
        memcpy(name, town + 0x10, sizeof(name));
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }

    // Keep the sort key whole. Reject a missing terminator, control characters
    // and broken UTF-16 rather than returning a partial or multi-line name.
    bool visible = false;
    for (size_t i = 0; i < units && i < cap; ++i)
    {
        const wchar_t c = name[i];
        if (!c)
        {
            if (!visible) return false;
            memcpy(out, name, (i + 1) * sizeof(wchar_t));
            return true;
        }
        if (c < 32 || (c >= 127 && c <= 159) || c == 0x2028 || c == 0x2029) return false;
        if (c >= 0xD800 && c <= 0xDFFF)
        {
            if (c >= 0xDC00 || i + 1 == units || name[i + 1] < 0xDC00 || name[i + 1] > 0xDFFF)
                return false;
            ++i;
        }
        if (c != L' ') visible = true;
    }
    return false;
}

#endif
