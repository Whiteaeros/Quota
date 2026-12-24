// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// time_axis_harness.cpp - drives the span-adaptive x-axis label logic.
//
// The bug this covers is visual: at a 2.7-year Custom range the axis read
// "21 Jun / 15 Jan / 12 Aug / 9 Mar" - three years on screen, no label saying
// which. What is mechanically checkable is everything EXCEPT how it looks:
// which granularity a span selects, what each label reads, and whether the
// chosen tick count can physically fit without labels overlapping.
//
// It includes only time_axis_format.h, which is dependency-free by design, so
// this builds in about a second rather than compiling the whole plugin.
//
// WHAT THIS CANNOT TELL YOU: whether the axis LOOKS right. The glyph advance is
// an estimate (the renderer has no text-measurement API), the real font is the
// game's compact axis font, and nothing here draws. Overlap is proven against
// the estimate, not against pixels. The panel still needs eyes on it.

#include "time_axis_format.h"

#include <stdio.h>
#include <string.h>

static int g_failures;

static void Fail(const char* what)
{
    printf("FAIL %s\n", what);
    ++g_failures;
}

static long long Ordinal(int year, int month, int dayOfMonth)
{
    static const int daysPerMonth[12] = { 31, 28, 31, 30, 31, 30,
                                          31, 31, 30, 31, 30, 31 };
    int dayOfYear = dayOfMonth - 1;
    for (int i = 0; i < month; ++i) dayOfYear += daysPerMonth[i];
    return (long long)year * 365 + dayOfYear;
}

static void CheckLabel(long long ordinal, int granularity, const wchar_t* expected)
{
    wchar_t text[16] = {};
    TimeAxisFormatLabel(ordinal, granularity, text, 16);
    printf("LABEL granularity=%d text=%ls\n", granularity, text);
    if (wcscmp(text, expected) != 0) Fail("label text");
}

static void CheckGranularity(long long span, int expected, const char* what)
{
    int actual = TimeAxisGranularityForSpan(span);
    printf("GRANULARITY span=%lld -> %d\n", span, actual);
    if (actual != expected) Fail(what);
}

// The property that matters for constraint 1: at the chosen tick count, the
// distance between adjacent labels must be at least the label width plus the
// minimum gap. Checked across every axis width the panels actually pass to
// DrawTimeAxis, and a range of narrower ones.
static void CheckNoOverlap(int granularity, float width, float dpi)
{
    int ticks = TimeAxisTicksThatFit(granularity, width, dpi);
    float labelWidth = TimeAxisLabelWidth(granularity, dpi);
    printf("FIT granularity=%d width=%.1f dpi=%.2f ticks=%d label_w=%.1f\n",
           granularity, width, dpi, ticks, labelWidth);
    if (ticks < TIME_AXIS_MIN_TICKS || ticks > TIME_AXIS_MAX_TICKS)
        Fail("tick count out of range");
    if (ticks > 1)
    {
        float spacing = width / (float)(ticks - 1);
        // MIN_TICKS is a floor we accept even on an axis too narrow to honour
        // the gap - two labels pinned to the ends is the least-bad option, and
        // the clamp in DrawTimeAxis keeps them inside the plot. Above the
        // floor, the gap must hold.
        if (ticks > TIME_AXIS_MIN_TICKS &&
            spacing < labelWidth + TIME_AXIS_LABEL_GAP * dpi)
            Fail("adjacent labels would overlap");
    }
    // Every label must land inside [0, width] once its offset is applied.
    for (int tick = 0; tick < ticks; ++tick)
    {
        float tickX = width * (float)tick / (float)(ticks - 1);
        float labelX = tickX - TimeAxisLabelOffset(tick, ticks, labelWidth);
        if (labelX < -0.01f) Fail("first label starts left of the axis");
        if (labelX + labelWidth > width + 0.01f)
            Fail("label runs past the right edge of the axis");
    }
}

int main(void)
{
    // --- granularity thresholds ----------------------------------------------
    CheckGranularity(0, TIME_AXIS_DAY_MONTH, "zero span should be day+month");
    CheckGranularity(30, TIME_AXIS_DAY_MONTH, "one month should be day+month");
    CheckGranularity(364, TIME_AXIS_DAY_MONTH, "just under a year is day+month");
    // At exactly one year a month name can appear twice - the reported bug.
    CheckGranularity(365, TIME_AXIS_MONTH_YEAR, "one year must carry the year");
    CheckGranularity(1000, TIME_AXIS_MONTH_YEAR, "2.7 years must carry the year");
    CheckGranularity(3649, TIME_AXIS_MONTH_YEAR, "just under 10y is month+year");
    CheckGranularity(3650, TIME_AXIS_YEAR, "10 years is year-only");
    CheckGranularity(36500, TIME_AXIS_YEAR, "a century is year-only");

    // --- the owner's actual range --------------------------------------------
    // 21 June 1982 -> 16 March 1985. This is the range that produced
    // "21 Jun / 15 Jan / 12 Aug / 9 Mar" with no year anywhere.
    long long first = Ordinal(1982, 5, 21);
    long long last = Ordinal(1985, 2, 16);
    long long span = last - first;
    printf("OWNER_RANGE span=%lld granularity=%d\n", span,
           TimeAxisGranularityForSpan(span));
    if (TimeAxisGranularityForSpan(span) != TIME_AXIS_MONTH_YEAR)
        Fail("the owner's reported range must not use day+month");
    // Every tick of that range must now name a year.
    {
        int ticks = TimeAxisTicksThatFit(TIME_AXIS_MONTH_YEAR, 464.0f, 1.0f);
        for (int tick = 0; tick < ticks; ++tick)
        {
            long long ordinal = first + (last - first) * tick / (ticks - 1);
            wchar_t text[16] = {};
            TimeAxisFormatLabel(ordinal, TIME_AXIS_MONTH_YEAR, text, 16);
            printf("OWNER_TICK %d %ls\n", tick, text);
            if (!wcsstr(text, L"198")) Fail("a tick label carries no year");
        }
    }

    // --- label text ----------------------------------------------------------
    CheckLabel(Ordinal(1982, 5, 21), TIME_AXIS_DAY_MONTH, L"21 Jun");
    CheckLabel(Ordinal(1982, 5, 21), TIME_AXIS_MONTH_YEAR, L"Jun 1982");
    CheckLabel(Ordinal(1982, 5, 21), TIME_AXIS_YEAR, L"1982");
    CheckLabel(Ordinal(1985, 2, 16), TIME_AXIS_MONTH_YEAR, L"Mar 1985");
    CheckLabel(Ordinal(1983, 0, 15), TIME_AXIS_MONTH_YEAR, L"Jan 1983");
    // Boundaries of the fixed 365-day calendar, unchanged by this work.
    CheckLabel(Ordinal(1982, 0, 1), TIME_AXIS_DAY_MONTH, L"1 Jan");
    CheckLabel(Ordinal(1982, 11, 31), TIME_AXIS_DAY_MONTH, L"31 Dec");
    CheckLabel(Ordinal(1982, 11, 31), TIME_AXIS_YEAR, L"1982");

    // No label may exceed the width its granularity claims, or the no-overlap
    // arithmetic is built on a lie.
    for (int granularity = 0; granularity <= TIME_AXIS_YEAR; ++granularity)
        for (long long day = 0; day < 365; ++day)
        {
            wchar_t text[16] = {};
            TimeAxisFormatLabel((long long)1982 * 365 + day, granularity, text, 16);
            if ((int)wcslen(text) > TimeAxisLabelWidthChars(granularity))
            {
                printf("OVERLONG granularity=%d text=%ls\n", granularity, text);
                Fail("label longer than its declared width");
            }
        }

    // --- no-overlap arithmetic ----------------------------------------------
    // 464 and 522 are the widths the panels really pass; the rest probe narrower
    // axes so the logic is not merely tuned to today's layout.
    {
        const float widths[] = { 522.0f, 464.0f, 300.0f, 200.0f, 130.0f, 60.0f };
        const float dpis[] = { 1.0f, 1.25f, 1.5f, 2.0f };
        for (size_t w = 0; w < sizeof(widths) / sizeof(widths[0]); ++w)
            for (size_t d = 0; d < sizeof(dpis) / sizeof(dpis[0]); ++d)
                for (int g = 0; g <= TIME_AXIS_YEAR; ++g)
                    CheckNoOverlap(g, widths[w] * dpis[d], dpis[d]);
    }

    // The shipped panels are wide enough to keep all four ticks at month+year;
    // if that ever stops being true the label count silently drops, so pin it.
    if (TimeAxisTicksThatFit(TIME_AXIS_MONTH_YEAR, 464.0f, 1.0f) != TIME_AXIS_MAX_TICKS)
        Fail("month+year lost a tick at the 464-unit panel width");
    if (TimeAxisTicksThatFit(TIME_AXIS_DAY_MONTH, 464.0f, 1.0f) != TIME_AXIS_MAX_TICKS)
        Fail("day+month lost a tick at the 464-unit panel width");

    // A genuinely cramped axis must degrade rather than overlap.
    if (TimeAxisResolveGranularity(1000, 50.0f, 1.0f) != TIME_AXIS_YEAR)
        Fail("month+year should degrade to year-only on a very narrow axis");
    if (TimeAxisResolveGranularity(1000, 464.0f, 1.0f) != TIME_AXIS_MONTH_YEAR)
        Fail("month+year should survive at the real panel width");

    printf("RESULT %s failures=%d\n", g_failures ? "fail" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
