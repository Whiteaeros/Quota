// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// storage_span_ring.cpp - the full-span binned history, shared by the WAREHOUSE
// and the STATION panels.
//
// WHY IT IS ITS OWN FILE
// ----------------------
// It began inside storage_history.cpp, next to the daily tail it sits beside,
// and that was wrong for a reason that only became visible when the station lane
// started calling it: station_history.cpp does not otherwise depend on the
// storage COLLECTOR at all - not its reporter thread, not its archive I/O, not
// its dispatch state - and linking the whole of it in just to reach three
// functions made the station reporter harness refuse to build. A link error is
// the honest form of "these do not belong together".
//
// So the ring lives here: the types stay in storage_history.h, which both lanes
// already share, and this file holds only the arithmetic over them. It has no
// statics, no I/O, no game memory and no threading of its own - the caller runs
// it on the reporter thread inside the seqlock bracket that already guards the
// daily ring.
//
// The rules it enforces are history_binning's, not new ones; see storage_history.h
// for the contract and the reasoning behind every one of them.

#include "storage_history.h"
#include "history_binning.h"

#include <float.h>
#include <string.h>

// --- Span ring -----------------------------------------------------------------
// Shared with the station lane, which reuses these types wholesale. See the
// contract in storage_history.h; the arithmetic rules are history_binning's.

namespace
{

long long SpanDayOrdinal(const StorageRenderDay* day)
{
    return (long long)day->year * 365 + day->day;
}

// Fold `source` into `target`. `target` is the EARLIER bucket, so it keeps its
// representative date; only the accumulators combine. Totals add because they
// are totals - this is the one line that makes an in-place rebin exact, and an
// average here instead would silently weight the two halves equally.
void SpanMergeInto(StorageSpanBucket* target, const StorageSpanBucket* source)
{
    target->observedDays += source->observedDays;
    for (int resource = 0; resource < STORAGE_MAX_TOTAL_ENTRIES; ++resource)
    {
        target->values[resource].quantityTotal += source->values[resource].quantityTotal;
        target->values[resource].capacityTotal += source->values[resource].capacityTotal;
        target->values[resource].observations += source->values[resource].observations;
        target->values[resource].emptyDays += source->values[resource].emptyDays;
        target->values[resource].fullDays += source->values[resource].fullDays;
    }
    long long targetOrdinal = (long long)target->year * 365 + target->day;
    long long sourceOrdinal = (long long)source->year * 365 + source->day;
    if (source->observedDays > 0 && sourceOrdinal < targetOrdinal)
    {
        target->year = source->year;
        target->day = source->day;
    }
    if (source->lastOrdinal > target->lastOrdinal) target->lastOrdinal = source->lastOrdinal;
}

// Double the width and merge in place. Bucket b at width w becomes bucket b/2 at
// width 2w - not an approximation, an identity, because the indices are absolute
// and the widths are powers of two. Nothing is reread and no boundary moves.
void SpanWiden(StorageRenderBuilding* building)
{
    building->spanBucketWidth *= 2;
    int out = 0;
    for (int in = 0; in < building->spanCount; ++in)
    {
        long long merged = building->span[in].bucket / 2;
        if (out > 0 && building->span[out - 1].bucket == merged)
        {
            SpanMergeInto(&building->span[out - 1], &building->span[in]);
            continue;
        }
        if (out != in) building->span[out] = building->span[in];
        building->span[out].bucket = merged;
        ++out;
    }
    for (int slot = out; slot < building->spanCount; ++slot)
        memset(&building->span[slot], 0, sizeof(building->span[slot]));
    building->spanCount = out;
}

// Widen until the ring is as coarse as the SHARED planner says a full-span view
// of this archive has to be.
//
// The width is deliberately NOT chosen from how many buckets happen to be
// occupied. Doing it that way is tempting - it keeps more detail when the
// archive has gaps in it - but it makes the resolution depend on WHERE the gaps
// are, so two saves with the same first and last day draw at different
// resolutions and neither the user nor a test can predict which. Asking
// history_binning instead makes the width a pure function of (span, budget),
// which is exactly the function the FACTORY lane already uses: four lanes
// looking at the same range now agree about how coarse it is.
//
// It also removes the only case where the ring could fill: the planner
// guarantees end/width - start/width + 1 <= budget, and the occupied buckets are
// a subset of that range, so 96 slots always suffice.
void SpanWidenToPlan(StorageRenderBuilding* building)
{
    HistoryBinningPlan plan;
    if (!HistoryBinningPlanRange(building->durableStartOrdinal, building->durableEndOrdinal,
                                 -1, -1, STORAGE_RENDER_SPAN_FRAMES, &plan))
        return;
    while (building->spanBucketWidth < plan.bucketWidth &&
           building->spanBucketWidth <= (1LL << 40))
        SpanWiden(building);
}

// The slot holding `ordinal`'s bucket, creating it if there is room. Returns -1
// only if the ring is full, which SpanWidenToPlan makes unreachable; it exists so
// a corrupted bound drops a day instead of running off the end of the array.
int SpanSlotFor(StorageRenderBuilding* building, long long ordinal)
{
    long long index = ordinal / building->spanBucketWidth;
    int insert = 0;
    while (insert < building->spanCount && building->span[insert].bucket < index) ++insert;
    if (insert < building->spanCount && building->span[insert].bucket == index) return insert;
    if (building->spanCount >= STORAGE_RENDER_SPAN_FRAMES) return -1;
    for (int slot = building->spanCount; slot > insert; --slot)
        building->span[slot] = building->span[slot - 1];
    memset(&building->span[insert], 0, sizeof(building->span[insert]));
    building->span[insert].bucket = index;
    ++building->spanCount;
    return insert;
}

} // namespace

void StorageSpanRingAdd(StorageRenderBuilding* building, const StorageRenderDay* day)
{
    if (!building || !day || day->year < 0 || day->day < 0) return;
    long long ordinal = SpanDayOrdinal(day);
    if (building->spanBucketWidth < 1) building->spanBucketWidth = 1;
    // spanCount == 0 is the only honest "unset" for the durable bounds: the
    // struct is zero-initialised, so ordinal 0 and "no data" are the same bits.
    if (building->spanCount == 0)
    {
        building->durableStartOrdinal = ordinal;
        building->durableEndOrdinal = ordinal;
    }
    // STRICTLY ASCENDING, and this gate is why the ring can be a running total.
    // The daily tail can absorb the same day twice - it OVERWRITES the slot, so a
    // republished day is idempotent there. A total is not: adding the same day
    // twice would show a warehouse holding twice what it held, with nothing to
    // say which reading was wrong. There is no un-adding a day out of a merged
    // bucket either, so the ring refuses the second copy instead. Both producers
    // deliver ascending days (the archive seed reads files in rank order, the
    // collector closes one calendar day at a time), and a rewind lowers
    // durableEndOrdinal first, so the days after it are new again.
    if (building->spanCount > 0 && ordinal <= building->durableEndOrdinal) return;
    // Extend the span FIRST, so the planner is asked about the archive this day
    // is part of rather than the one before it, then coarsen to match, then
    // place the day. In that order the day lands in the bucket it belongs to at
    // the final width and is never merged a second time.
    building->durableEndOrdinal = ordinal;
    SpanWidenToPlan(building);
    int slot = SpanSlotFor(building, ordinal);
    if (slot < 0) return;

    StorageSpanBucket* bucket = &building->span[slot];
    if (bucket->observedDays == 0 ||
        ordinal < (long long)bucket->year * 365 + bucket->day)
    {
        bucket->year = day->year;
        bucket->day = day->day;
    }
    if (ordinal > bucket->lastOrdinal) bucket->lastOrdinal = (int)ordinal;
    ++bucket->observedDays;
    // Every slot, not just the ones this building has named so far: the resource
    // table grows as new goods appear, and a slot that is absent today has to
    // stay absent rather than acquire an observation it never had.
    for (int resource = 0; resource < STORAGE_MAX_TOTAL_ENTRIES; ++resource)
    {
        if (!day->values[resource].present) continue;
        bucket->values[resource].quantityTotal += day->values[resource].quantity;
        bucket->values[resource].capacityTotal += day->values[resource].capacity;
        ++bucket->values[resource].observations;
        if (StorageDayIsEmpty(day->values[resource].quantity)) ++bucket->values[resource].emptyDays;
        if (StorageDayIsFull(day->values[resource].quantity, day->values[resource].capacity))
            ++bucket->values[resource].fullDays;
    }
}

void StorageSpanRingTruncate(StorageRenderBuilding* building, long long ordinal)
{
    if (!building || ordinal < 0) return;
    if (building->spanBucketWidth < 1) building->spanBucketWidth = 1;
    long long cut = ordinal / building->spanBucketWidth;
    int keep = 0;
    while (keep < building->spanCount && building->span[keep].bucket < cut) ++keep;
    for (int slot = keep; slot < building->spanCount; ++slot)
        memset(&building->span[slot], 0, sizeof(building->span[slot]));
    building->spanCount = keep;
    if (keep == 0)
    {
        building->durableStartOrdinal = 0;
        building->durableEndOrdinal = 0;
        building->spanBucketWidth = 1;
        return;
    }
    // The archive still holds the days before the rewind even though the bucket
    // they shared with it went whole; the bound describes the archive, and the
    // hole at the end refills as those days are republished.
    if (building->durableEndOrdinal >= ordinal) building->durableEndOrdinal = ordinal - 1;
    if (building->durableEndOrdinal < building->durableStartOrdinal)
        building->durableEndOrdinal = building->durableStartOrdinal;
}

bool StorageSpanRingValue(const StorageSpanBucket* bucket, int resource,
                          double* quantity, double* capacity)
{
    if (!bucket || resource < 0 || resource >= STORAGE_MAX_TOTAL_ENTRIES) return false;
    const StorageSpanValue* value = &bucket->values[resource];
    if (value->observations <= 0) return false;
    double averageQuantity = HistoryBinningAverage(value->quantityTotal,
                                                   value->observations, -1.0);
    double averageCapacity = HistoryBinningAverage(value->capacityTotal,
                                                   value->observations, -1.0);
    if (!_finite(averageQuantity) || !_finite(averageCapacity) ||
        averageQuantity < 0.0 || averageCapacity < 0.0)
        return false;
    if (quantity) *quantity = averageQuantity;
    if (capacity) *capacity = averageCapacity;
    return true;
}

namespace
{

// Deterministic fixture day. Every quantity is a small integer, so every sum is
// exact in double and the incremental ring and the reference can be compared
// with ==. If they were compared with a tolerance, a merge that lost a whole day
// could hide inside it.
//
//   resource 0  present every day          - the ordinary series
//   resource 1  present on ONE day only     - proves the divisor
//   resource 2  present on even ordinals     - proves a partial bucket
//   resource 3  never present                - proves absence stays absence
void SpanFixtureDay(StorageRenderDay* day, long long ordinal, long long soloOrdinal)
{
    memset(day, 0, sizeof(*day));
    day->year = (int)(ordinal / 365);
    day->day = (int)(ordinal % 365);
    day->complete = 1;
    day->values[0].present = 1;
    day->values[0].quantity = (double)(ordinal % 97);
    day->values[0].capacity = 1024.0;
    if (ordinal == soloOrdinal)
    {
        day->values[1].present = 1;
        day->values[1].quantity = 40.0;
        day->values[1].capacity = 64.0;
    }
    if ((ordinal % 2) == 0)
    {
        day->values[2].present = 1;
        day->values[2].quantity = 8.0;
        day->values[2].capacity = 16.0;
    }
}

bool SpanFixtureSkipped(long long ordinal)
{
    return ordinal >= 900 && ordinal <= 959;
}

} // namespace

bool StorageSpanRingSelfTest(void)
{
    // 500 KB; a stack this size is not available on the thread that runs the
    // activation chain, and the self-test runs once, single-threaded.
    static StorageRenderBuilding building;
    const long long kFirst = 730;
    const long long kLast = 1129;
    const long long kSolo = 1000;

    memset(&building, 0, sizeof(building));
    building.resourceCount = 4;

    StorageRenderDay day;
    for (long long ordinal = kFirst; ordinal <= kLast; ++ordinal)
    {
        if (SpanFixtureSkipped(ordinal)) continue;
        SpanFixtureDay(&day, ordinal, kSolo);
        StorageSpanRingAdd(&building, &day);
    }

    // A 400-day span cannot fit in 96 frames at width 4, so the ring must have
    // widened to 8 - four times, in place, without ever rereading a day.
    if (building.spanBucketWidth != 8) return false;
    if (building.durableStartOrdinal != kFirst || building.durableEndOrdinal != kLast)
        return false;

    // THE LOAD-BEARING CHECK. Rebuild every bucket from scratch AT THE FINAL
    // WIDTH and require the incrementally-merged ring to equal it exactly. This
    // is the property the whole design rests on: that folding days in as they
    // arrive and doubling the width when full lands in the same place as binning
    // the finished archive once. A bucket index computed relative to the
    // selection start, or a merge that averaged instead of summing, produces
    // plausible-looking buckets that fail here.
    int expectedBuckets = 0;
    for (long long bucket = kFirst / 8; bucket <= kLast / 8; ++bucket)
    {
        double quantityTotal[4] = {};
        double capacityTotal[4] = {};
        int observations[4] = {};
        int observedDays = 0;
        long long firstOrdinal = -1, lastOrdinal = -1;
        for (long long ordinal = bucket * 8; ordinal < (bucket + 1) * 8; ++ordinal)
        {
            if (ordinal < kFirst || ordinal > kLast || SpanFixtureSkipped(ordinal)) continue;
            SpanFixtureDay(&day, ordinal, kSolo);
            ++observedDays;
            if (firstOrdinal < 0) firstOrdinal = ordinal;
            lastOrdinal = ordinal;
            for (int resource = 0; resource < 4; ++resource)
                if (day.values[resource].present)
                {
                    quantityTotal[resource] += day.values[resource].quantity;
                    capacityTotal[resource] += day.values[resource].capacity;
                    ++observations[resource];
                }
        }
        // Rule 6: a bucket no day landed in is ABSENT, not a zero-valued slot.
        if (observedDays == 0)
        {
            for (int slot = 0; slot < building.spanCount; ++slot)
                if (building.span[slot].bucket == bucket) return false;
            continue;
        }
        ++expectedBuckets;
        const StorageSpanBucket* found = NULL;
        for (int slot = 0; slot < building.spanCount; ++slot)
            if (building.span[slot].bucket == bucket) { found = &building.span[slot]; break; }
        if (!found || found->observedDays != observedDays) return false;
        if ((long long)found->year * 365 + found->day != firstOrdinal ||
            found->lastOrdinal != lastOrdinal) return false;
        for (int resource = 0; resource < 4; ++resource)
        {
            if (found->values[resource].observations != observations[resource]) return false;
            if (found->values[resource].quantityTotal != quantityTotal[resource]) return false;
            if (found->values[resource].capacityTotal != capacityTotal[resource]) return false;
        }
    }
    if (building.spanCount != expectedBuckets) return false;
    // Buckets stay sorted by absolute index; the renderer walks them in order.
    for (int slot = 1; slot < building.spanCount; ++slot)
        if (building.span[slot].bucket <= building.span[slot - 1].bucket) return false;

    // Rule 5: the divisor is the OBSERVATIONS of that series, never the bucket
    // width and never the bucket's day count. Resource 1 was measured on exactly
    // one day of an eight-day bucket, so its average is that day's reading -
    // dividing by 8 would report a full warehouse as one-eighth full.
    const StorageSpanBucket* soloBucket = NULL;
    for (int slot = 0; slot < building.spanCount; ++slot)
        if (building.span[slot].bucket == kSolo / 8) { soloBucket = &building.span[slot]; break; }
    if (!soloBucket || soloBucket->observedDays < 2) return false;
    double quantity = 0.0;
    double capacity = 0.0;
    if (!StorageSpanRingValue(soloBucket, 1, &quantity, &capacity) ||
        quantity != 40.0 || capacity != 64.0)
        return false;
    // Rule 6 again, at the series level: never measured is not measured zero.
    if (StorageSpanRingValue(soloBucket, 3, &quantity, &capacity)) return false;
    // Resource 2 was measured on the four even days of that bucket.
    if (!StorageSpanRingValue(soloBucket, 2, &quantity, &capacity) ||
        quantity != 8.0 || capacity != 16.0)
        return false;

    // A day already folded in cannot be folded in twice. The daily tail absorbs
    // a republished day by overwriting; a running total would double it.
    int beforeCount = building.spanCount;
    int beforeDays = building.span[building.spanCount - 1].observedDays;
    double beforeTotal = building.span[building.spanCount - 1].values[0].quantityTotal;
    SpanFixtureDay(&day, kLast, kSolo);
    StorageSpanRingAdd(&building, &day);
    if (building.spanCount != beforeCount ||
        building.span[building.spanCount - 1].observedDays != beforeDays ||
        building.span[building.spanCount - 1].values[0].quantityTotal != beforeTotal)
        return false;

    // A branch rewind drops the bucket the rewind point falls INSIDE, whole -
    // its total cannot be un-merged back into the days that made it. Everything
    // strictly before that bucket survives untouched.
    const long long kRewind = 1003;          // bucket 125, which covers 1000..1007
    long long survivingBucket = kRewind / 8 - 1;
    StorageSpanRingTruncate(&building, kRewind);
    for (int slot = 0; slot < building.spanCount; ++slot)
        if (building.span[slot].bucket >= kRewind / 8) return false;
    if (building.spanCount <= 0 ||
        building.span[building.spanCount - 1].bucket != survivingBucket) return false;
    if (building.durableEndOrdinal != kRewind - 1) return false;
    // ...and the rewind point itself is new again, so the bucket rebuilds from
    // the days that follow rather than staying permanently missing.
    SpanFixtureDay(&day, kRewind, kSolo);
    StorageSpanRingAdd(&building, &day);
    if (building.span[building.spanCount - 1].bucket != kRewind / 8 ||
        building.span[building.spanCount - 1].observedDays != 1)
        return false;

    return true;
}
