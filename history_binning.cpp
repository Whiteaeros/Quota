// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#include "history_binning.h"

namespace
{
// Ordinals are year * 365 + dayOfYear and are never negative. Integer division
// truncates toward zero, so a negative ordinal would put day -1 and day 0 in
// the same bucket; the plan refuses negatives rather than binning them wrong.
bool ValidPlan(const HistoryBinningPlan* plan)
{
    return plan && plan->bucketWidth > 0 && plan->startOrdinal >= 0 &&
           plan->endOrdinal >= plan->startOrdinal;
}
} // namespace

bool HistoryBinningPlanRange(long long durableStart, long long durableEnd,
                             long long requestedStart, long long requestedEnd,
                             int frameBudget, HistoryBinningPlan* plan)
{
    if (!plan) return false;
    plan->startOrdinal = 0;
    plan->endOrdinal = -1;
    plan->bucketWidth = 1;
    if (frameBudget < 1) return false;
    if (durableStart < 0 || durableEnd < durableStart) return false;

    long long start = requestedStart;
    long long end = requestedEnd;
    // A caller that has no selection yet asks for everything rather than for
    // nothing, so a panel opened cold shows the whole archive instead of blank.
    if (start < 0 || end < start)
    {
        start = durableStart;
        end = durableEnd;
    }
    if (start < durableStart) start = durableStart;
    if (end > durableEnd) end = durableEnd;
    // A selection entirely outside the durable span survives the clamps above
    // as an inverted range. That is empty, not one bucket.
    if (end < start) return false;

    long long width = 1;
    // Absolute-space bucket count: end/width - start/width + 1. Doubling until
    // it fits keeps widths powers of two, so the boundaries of a wider view are
    // a subset of the boundaries of a narrower one and zooming out merges whole
    // buckets rather than resplitting them.
    while (end / width - start / width + 1 > (long long)frameBudget)
    {
        // The span is bounded by the archive, so this cannot run away in
        // practice; the guard exists so a corrupted bound cannot overflow.
        if (width > (1LL << 40)) return false;
        width *= 2;
    }

    plan->startOrdinal = start;
    plan->endOrdinal = end;
    plan->bucketWidth = width;
    return true;
}

bool HistoryBinningContains(const HistoryBinningPlan* plan, long long ordinal)
{
    return ValidPlan(plan) && ordinal >= plan->startOrdinal && ordinal <= plan->endOrdinal;
}

long long HistoryBinningBucket(const HistoryBinningPlan* plan, long long ordinal)
{
    if (!ValidPlan(plan) || ordinal < 0) return 0;
    return ordinal / plan->bucketWidth;
}

long long HistoryBinningRepresentative(const HistoryBinningPlan* plan, long long bucket)
{
    if (!ValidPlan(plan)) return 0;
    long long ordinal = bucket * plan->bucketWidth;
    return ordinal < plan->startOrdinal ? plan->startOrdinal : ordinal;
}

int HistoryBinningFrameCount(const HistoryBinningPlan* plan)
{
    if (!ValidPlan(plan)) return 0;
    return (int)(plan->endOrdinal / plan->bucketWidth -
                 plan->startOrdinal / plan->bucketWidth + 1);
}

double HistoryBinningAverage(double total, int observations, double absent)
{
    return observations > 0 ? total / (double)observations : absent;
}

float HistoryBinningAverageFloat(float total, int observations, float absent)
{
    return observations > 0 ? total / (float)observations : absent;
}

bool HistoryBinningSelfTest(void)
{
    HistoryBinningPlan plan = {};

    // A range that fits the budget is not binned at all. If this ever regresses
    // to width 2 the panels quietly halve their resolution with no other symptom.
    if (!HistoryBinningPlanRange(0, 10000, 1000, 1095, 96, &plan) ||
        plan.bucketWidth != 1 || plan.startOrdinal != 1000 || plan.endOrdinal != 1095 ||
        HistoryBinningFrameCount(&plan) != 96)
        return false;

    // One day past the budget must widen, and exactly one doubling is enough.
    if (!HistoryBinningPlanRange(0, 10000, 1000, 1096, 96, &plan) ||
        plan.bucketWidth != 2 || HistoryBinningFrameCount(&plan) > 96)
        return false;

    // Widths are powers of two and the count always fits, across a wide sweep
    // rather than at one hand-picked span.
    for (long long span = 1; span <= 4000; span += 7)
    {
        if (!HistoryBinningPlanRange(0, 100000, 5000, 5000 + span - 1, 96, &plan))
            return false;
        if (plan.bucketWidth < 1 || (plan.bucketWidth & (plan.bucketWidth - 1)) != 0)
            return false;
        if (HistoryBinningFrameCount(&plan) > 96 || HistoryBinningFrameCount(&plan) < 1)
            return false;
        // Narrower than this width would not have fit, or the plan wasted detail.
        if (plan.bucketWidth > 1)
        {
            long long narrower = plan.bucketWidth / 2;
            if (plan.endOrdinal / narrower - plan.startOrdinal / narrower + 1 <= 96)
                return false;
        }
    }

    // GLOBAL ALIGNMENT. Extending the range must not move the bucket a given
    // day falls in, as long as the width is unchanged. This is what fails if
    // anyone reindexes relative to the selection start.
    HistoryBinningPlan narrow = {};
    HistoryBinningPlan wide = {};
    if (!HistoryBinningPlanRange(0, 100000, 1000, 1399, 96, &narrow) ||
        !HistoryBinningPlanRange(0, 100000, 900, 1399, 96, &wide) ||
        narrow.bucketWidth != wide.bucketWidth || narrow.bucketWidth != 8)
        return false;
    for (long long ordinal = 1000; ordinal <= 1399; ++ordinal)
        if (HistoryBinningBucket(&narrow, ordinal) != HistoryBinningBucket(&wide, ordinal) ||
            HistoryBinningRepresentative(&narrow, HistoryBinningBucket(&narrow, ordinal)) !=
            HistoryBinningRepresentative(&wide, HistoryBinningBucket(&wide, ordinal)))
            return false;
    // Boundaries sit on multiples of the width everywhere except the clamped
    // first bucket, which is labelled at the selection start instead.
    for (long long ordinal = 1000; ordinal <= 1399; ++ordinal)
    {
        long long representative =
            HistoryBinningRepresentative(&narrow, HistoryBinningBucket(&narrow, ordinal));
        if (representative < narrow.startOrdinal || representative > ordinal) return false;
        if (representative != narrow.startOrdinal && representative % narrow.bucketWidth)
            return false;
    }

    // Days outside the selection never reach an accumulator.
    if (!HistoryBinningPlanRange(0, 10000, 1000, 1010, 96, &plan) ||
        HistoryBinningContains(&plan, 999) || HistoryBinningContains(&plan, 1011) ||
        !HistoryBinningContains(&plan, 1000) || !HistoryBinningContains(&plan, 1010))
        return false;

    // Empty selections are refused, not silently turned into one bucket.
    if (HistoryBinningPlanRange(0, 10000, 20000, 20005, 96, &plan) ||
        HistoryBinningPlanRange(-1, 10000, -1, -1, 96, &plan) ||
        HistoryBinningPlanRange(500, 400, -1, -1, 96, &plan) ||
        HistoryBinningPlanRange(0, 10000, -1, -1, 0, &plan))
        return false;

    // A negative request means "everything durable", so a cold panel is not blank.
    if (!HistoryBinningPlanRange(700, 900, -1, -1, 96, &plan) ||
        plan.startOrdinal != 700 || plan.endOrdinal != 900 || plan.bucketWidth != 4)
        return false;

    // A request wider than the archive is clamped to the archive, never
    // extrapolated into days that were never recorded.
    if (!HistoryBinningPlanRange(700, 900, 0, 100000, 96, &plan) ||
        plan.startOrdinal != 700 || plan.endOrdinal != 900)
        return false;

    // Rule 6: no observations stays absent, for every sentinel a lane might use.
    if (HistoryBinningAverage(0.0, 0, -1.0) != -1.0 ||
        HistoryBinningAverage(1234.0, 0, -1.0) != -1.0 ||
        HistoryBinningAverageFloat(0.0f, 0, -1.0f) != -1.0f)
        return false;

    // Rule 5: divide by days observed, not by bucket width. An 8-day bucket in
    // which one day measured 80 reads 80, not 10.
    if (HistoryBinningAverage(80.0, 1, -1.0) != 80.0 ||
        HistoryBinningAverage(6.0, 2, -1.0) != 3.0 ||
        HistoryBinningAverageFloat(80.0f, 1, -1.0f) != 80.0f)
        return false;

    // A genuine zero is a measurement and survives as one, distinct from absent.
    if (HistoryBinningAverage(0.0, 4, -1.0) != 0.0 ||
        HistoryBinningAverageFloat(0.0f, 4, -1.0f) != 0.0f)
        return false;

    return true;
}
