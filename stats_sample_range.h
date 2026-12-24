// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Windows x64 user address space. NOT proof of readability: only use inside
// a sampler with SEH around the actual loads. Reject low/sentinel addresses
// and spans crossing the user limit without a VirtualQuery per field or a
// stale page cache. Keep host validation on dispatch roots and hook targets.
static inline bool StatsSampleRange(const void* p, size_t bytes)
{
    const ULONG_PTR start = (ULONG_PTR)p, limit = 1ULL << 47;
    return start >= 0x10000 && start < limit && bytes <= limit - start;
}
