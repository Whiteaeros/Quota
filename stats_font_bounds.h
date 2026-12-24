// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_STATS_FONT_BOUNDS_H
#define TESMIO_STATS_FONT_BOUNDS_H

// Upper bounds on the game's arial.fnt advances at 64 pixels, including kerning.
// Used when CalcRect is unavailable. test_wave3.py checks against the shipped file.
namespace StatsFontBounds
{
const int kLatinAdvance[95] = {
    16, 16, 20, 32, 32, 51, 38, 11, 19, 19, 22, 33, 16, 19, 16, 16,
    32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 16, 16, 33, 33, 33, 32,
    58, 38, 38, 41, 41, 38, 35, 44, 41, 16, 28, 38, 32, 48, 41, 44,
    38, 44, 41, 38, 35, 41, 38, 54, 38, 38, 35, 16, 16, 16, 27, 32,
    19, 32, 32, 28, 32, 32, 16, 32, 32, 12, 12, 28, 12, 48, 32, 32,
    32, 32, 19, 28, 16, 32, 28, 41, 28, 28, 28, 19, 14, 19, 33,
};
const int kCyrillicAdvance[64] = {
    40, 37, 38, 31, 41, 38, 54, 34, 41, 41, 33, 37, 48, 41, 44, 41,
    38, 42, 35, 36, 43, 38, 43, 38, 52, 55, 45, 51, 37, 41, 58, 41,
    32, 33, 30, 21, 33, 32, 39, 26, 32, 32, 26, 33, 39, 31, 32, 31,
    32, 28, 28, 28, 47, 28, 33, 30, 46, 47, 36, 41, 30, 29, 43, 31,
};
const int kOtherAdvance[][2] = {
    { 0xA0, 16 }, { 0xA7, 32 }, { 0xAB, 32 }, { 0xB0, 23 }, { 0xB1, 31 }, { 0xB2, 19 }, { 0xB3, 19 }, { 0xB7, 19 }, { 0xBB, 32 },
    { 0xD7, 33 }, { 0x401, 38 }, { 0x404, 41 }, { 0x406, 16 }, { 0x407, 16 }, { 0x451, 32 }, { 0x454, 29 }, { 0x456, 12 },
    { 0x457, 15 }, { 0x490, 28 }, { 0x491, 23 },
};
// The one pair of the abbreviated units that stands much closer than its two letters are wide.
const int kPairAdvance[][3] = { { 0x442, 0x2E, -6 } }; // т.

inline int Advance(wchar_t letter, wchar_t next)
{
    int width = 64;
    if (letter >= 0x20 && letter <= 0x7E) width = kLatinAdvance[letter - 0x20];
    else if (letter >= 0x410 && letter <= 0x44F) width = kCyrillicAdvance[letter - 0x410];
    else for (const auto& other : kOtherAdvance)
        if (letter == other[0]) { width = other[1]; break; }
    for (const auto& pair : kPairAdvance)
        if (letter == pair[0] && next == pair[1]) width += pair[2];
    return width;
}
} // namespace StatsFontBounds
#endif
