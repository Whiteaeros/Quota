// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef TESMIO_STATS_WRAP_H
#define TESMIO_STATS_WRAP_H

// CJK text need not have spaces. Treat an ideograph (or full-width mark)
// as its own word, including at either edge of an embedded Latin word.
// Both renderers still measure runs with their own font and width limits.
inline bool StatsCjk(wchar_t c)
{
    return (c >= 0x3000 && c <= 0x9FFF) || (c >= 0xAC00 && c <= 0xD7AF) ||
           (c >= 0xF900 && c <= 0xFAFF) || (c >= 0xFF00 && c <= 0xFFEF);
}

inline bool StatsWordBreak(wchar_t left, wchar_t right)
{
    return !right || right == L' ' || right == L'\n' || StatsCjk(left) || StatsCjk(right);
}
#endif
