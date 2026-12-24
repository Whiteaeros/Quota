// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// time_axis_format.h - span-adaptive x-axis date labels for the history charts.
//
// WHY THIS EXISTS
// ---------------
// Once range binning shipped, the owner selected a Custom range of
// 21 June 1982 -> 16 March 1985 and got a continuous 2.7-year throughput line -
// the feature working. But the axis read:
//
//     21 Jun        15 Jan        12 Aug        9 Mar
//
// Three different years on screen and not one label saying which. "15 Jan"
// could be 1983, 1984 or 1985. The axis became actively misleading at exactly
// the moment long ranges started working, because the label format was fixed
// (day + month, no year) regardless of how much time was on screen.
//
// So label granularity is a function of the SPAN being drawn, not a constant.
//
// THE THRESHOLDS, AND WHY
// -----------------------
//   span <  365 days   "21 Jun"     day + month
//   span <  3650 days  "Jun 1982"   month + year
//   otherwise          "1982"       year only
//
// 365 is the point where month names start repeating. Below one year every
// month name appears at most once on the axis, so the year is unambiguous from
// the range the user picked and the day carries the useful precision. At or
// above one year "Jan" is ambiguous - which is precisely the reported bug - and
// the year becomes the load-bearing part.
//
// Dropping the day at that boundary costs nothing that was real: the collector
// bins by range, and a bucket wider than a day makes a labelled day a bucket
// REPRESENTATIVE rather than a date. At span 365 the bucket is already 4 days
// wide, so "21 Jun" was quietly claiming precision the series did not have.
//
// 3650 (10 years) is where month precision stops being information: with at
// most 4 ticks across a decade, adjacent labels are years apart and the month
// is noise. Year-only is also much narrower, which buys tick spacing back.
//
// NOT CHANGED: the date model. ordinal = year*365 + day, fixed 365-day years,
// fixed daysPerMonth, no leap handling - identical to FormatOrdinalDate and
// ShiftOrdinalDate in stats_render.cpp. That is the game's own calendar;
// "fixing" it here would shift the interpretation of every historical row.
// daysPerMonth is duplicated from those functions deliberately, so this header
// stays dependency-free and testable on its own.
//
// KNOWN LIMITATION, DISCLOSED NOT FIXED: the month abbreviations below are
// hardcoded English, exactly as they were before this change. The plugin ships
// a Russian localization, so this axis is English-only in both languages. See
// the note in test_time_axis_labels.py for what routing them through
// stats_localization would actually cost.

#ifndef STATS_TIME_AXIS_FORMAT_H
#define STATS_TIME_AXIS_FORMAT_H

#include <stddef.h>
#include <stdio.h>
#include <wchar.h>

enum TimeAxisGranularity
{
    TIME_AXIS_DAY_MONTH = 0, // "21 Jun"
    TIME_AXIS_MONTH_YEAR = 1, // "Jun 1982"
    TIME_AXIS_YEAR = 2  // "1982"
};

// Widest label each granularity can produce, in characters. Used for the
// no-overlap arithmetic; must stay >= the longest string TimeAxisFormatLabel
// can emit for that granularity, or labels can collide.
//   "21 Jun" = 6   "Jun 1982" = 8   "1982" = 4
static const int kTimeAxisLabelChars[3] = { 6, 8, 4 };

// Estimated glyph advance, in DPI units, for the compact axis font. There is no
// text-measurement API available to the renderer - g_printLeftUnicode draws but
// cannot measure - so this is an estimate, and it is deliberately an OVER
// estimate: too wide costs a tick, too narrow overlaps, and an overlapping axis
// is worse than a sparse one. 7.0 is calibrated against the label offsets this
// axis shipped with, which assumed ~40 DPI units for the 6-character "21 Jun"
// (6.67/char); rounding up to 7.0 keeps a margin.
#define TIME_AXIS_CHAR_ADVANCE 7.0f

// Minimum clear space between two adjacent labels, in DPI units.
#define TIME_AXIS_LABEL_GAP 10.0f

// Hard cap on ticks. 4 is what this axis has always drawn; the adaptive logic
// only ever reduces it, so a short range looks exactly as it did before.
#define TIME_AXIS_MAX_TICKS 4
#define TIME_AXIS_MIN_TICKS 2

static int TimeAxisLabelWidthChars(int granularity)
{
    if (granularity < 0 || granularity > TIME_AXIS_YEAR) granularity = TIME_AXIS_DAY_MONTH;
    return kTimeAxisLabelChars[granularity];
}

// Estimated drawn width of a label of this granularity, in pixels.
static float TimeAxisLabelWidth(int granularity, float dpi)
{
    return (float)TimeAxisLabelWidthChars(granularity) * TIME_AXIS_CHAR_ADVANCE * dpi;
}

// How many ticks fit across `width` without labels colliding.
// N ticks span the axis with N-1 equal gaps, so adjacent labels are
// width/(N-1) apart and each needs labelWidth + TIME_AXIS_LABEL_GAP.
static int TimeAxisTicksThatFit(int granularity, float width, float dpi)
{
    float need = TimeAxisLabelWidth(granularity, dpi) + TIME_AXIS_LABEL_GAP * dpi;
    if (!(width > 0.0f) || !(need > 0.0f)) return TIME_AXIS_MIN_TICKS;
    int ticks = (int)(width / need) + 1;
    if (ticks > TIME_AXIS_MAX_TICKS) ticks = TIME_AXIS_MAX_TICKS;
    if (ticks < TIME_AXIS_MIN_TICKS) ticks = TIME_AXIS_MIN_TICKS;
    return ticks;
}

// Granularity from the span alone, before any fitting.
static int TimeAxisGranularityForSpan(long long spanDays)
{
    if (spanDays < 0) spanDays = 0;
    if (spanDays < 365) return TIME_AXIS_DAY_MONTH;
    if (spanDays < 3650) return TIME_AXIS_MONTH_YEAR;
    return TIME_AXIS_YEAR;
}

// Granularity actually used: the span's choice, degraded toward the narrower
// year-only form if month+year could not be drawn at even the minimum tick
// count without colliding. Day+month is never degraded - it is already the
// narrow form for its range, and widening it to month+year would defeat the
// point of the short-range case.
static int TimeAxisResolveGranularity(long long spanDays, float width, float dpi)
{
    int granularity = TimeAxisGranularityForSpan(spanDays);
    if (granularity == TIME_AXIS_MONTH_YEAR)
    {
        float need = TimeAxisLabelWidth(TIME_AXIS_MONTH_YEAR, dpi) +
                     TIME_AXIS_LABEL_GAP * dpi;
        // At TIME_AXIS_MIN_TICKS the two labels sit at the two ends, so the
        // whole axis width is the gap between them.
        if (width > 0.0f && width < need) granularity = TIME_AXIS_YEAR;
    }
    return granularity;
}

// Split an ordinal into the game's calendar. Same arithmetic as
// FormatOrdinalDate / ShiftOrdinalDate in stats_render.cpp.
static void TimeAxisSplitOrdinal(long long ordinal, int* yearOut, int* monthOut,
                                 int* dayOfMonthOut)
{
    static const int daysPerMonth[12] = { 31, 28, 31, 30, 31, 30,
                                          31, 31, 30, 31, 30, 31 };
    int year = (int)(ordinal / 365);
    int dayOfYear = (int)(ordinal % 365);
    if (dayOfYear < 0) { dayOfYear += 365; year--; }
    int month = 0;
    while (month < 11 && dayOfYear >= daysPerMonth[month])
    {
        dayOfYear -= daysPerMonth[month];
        month++;
    }
    if (yearOut) *yearOut = year;
    if (monthOut) *monthOut = month;
    if (dayOfMonthOut) *dayOfMonthOut = dayOfYear + 1;
}

static void TimeAxisFormatLabel(long long ordinal, int granularity, wchar_t* text,
                                size_t capacity)
{
    // English only, unchanged from the axis's previous behaviour. See the
    // localization note in the header comment.
    static const wchar_t* monthNames[12] = {
        L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun",
        L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"
    };
    if (!text || capacity == 0) return;
    int year = 0, month = 0, dayOfMonth = 1;
    TimeAxisSplitOrdinal(ordinal, &year, &month, &dayOfMonth);
    if (granularity == TIME_AXIS_YEAR)
        swprintf_s(text, capacity, L"%d", year);
    else if (granularity == TIME_AXIS_MONTH_YEAR)
        swprintf_s(text, capacity, L"%ls %d", monthNames[month], year);
    else
        swprintf_s(text, capacity, L"%d %ls", dayOfMonth, monthNames[month]);
}

// Horizontal offset to SUBTRACT from a tick's x so its label stays inside the
// axis: the first is left-aligned on its tick, the last right-aligned, the rest
// centred. This generalises the 0 / 20 / 40 constants the axis shipped with,
// which silently assumed a 40-unit-wide label and would have pushed a wider
// "Jun 1982" past the right edge of the plot.
static float TimeAxisLabelOffset(int tick, int tickCount, float labelWidth)
{
    if (tickCount <= 1 || tick <= 0) return 0.0f;
    if (tick >= tickCount - 1) return labelWidth;
    return labelWidth * 0.5f;
}

#endif
