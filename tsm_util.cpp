// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// tsm_util.cpp - see tsm_util.h for the contracts these satisfy.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string.h>

#include "tsm_util.h"

static bool IsLeadingBlank(char c)
{
    return c == ' ' || c == '\t' || c == '\r';
}

static bool IsTrailingBlank(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

void Trim(char* s)
{
    if (!s) return;

    size_t first = 0;
    while (s[first] && IsLeadingBlank(s[first])) first++;

    size_t last = first;
    while (s[last]) last++;                       // last == index of the NUL
    while (last > first && IsTrailingBlank(s[last - 1])) last--;

    size_t kept = last - first;
    if (first != 0) memmove(s, s + first, kept);
    s[kept] = '\0';
}

bool SafeReadStr(const void* p, char* out, size_t n)
{
    if (!out || n == 0) return false;
    out[0] = '\0';
    if (!p) return false;

    // How far can we read before leaving the region this pointer sits in?
    MEMORY_BASIC_INFORMATION region;
    if (VirtualQuery(p, &region, sizeof(region)) != sizeof(region)) return false;
    if (region.State != MEM_COMMIT) return false;
    if (region.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;

    const unsigned char* regionEnd =
        (const unsigned char*)region.BaseAddress + region.RegionSize;
    const unsigned char* start = (const unsigned char*)p;
    if (start >= regionEnd) return false;

    size_t inRegion = (size_t)(regionEnd - start);
    size_t budget   = n - 1;
    if (inRegion < budget) budget = inRegion;

    size_t written = 0;
    while (written < budget)
    {
        unsigned char c = start[written];
        if (c == 0) break;
        if (c < 32 || c > 126)                    // not printable ASCII: reject
        {
            out[0] = '\0';
            return false;
        }
        out[written] = (char)c;
        written++;
    }

    out[written] = '\0';
    return written > 0;
}
