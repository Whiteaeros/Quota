// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_HISTORY_BINNING_H
#define TESMIO_HISTORY_BINNING_H

// ONE implementation of range-driven history binning, for every lane.
//
// WHY THIS FILE EXISTS
// --------------------
// The daily JSONL archive on disk is the record and is never rewritten. A panel
// can only draw a bounded number of frames, so a range wider than that budget
// has to be reduced for DISPLAY. The factory lane solved that first; the other
// lanes need exactly the same reduction, and four private copies of these rules
// would drift apart silently - the charts would disagree about the same day and
// nobody would be able to say which one was right.
//
// So the rules live here once, they are pure arithmetic, and they are proved by
// HistoryBinningSelfTest rather than by four lanes each hoping.
//
// THE RULES, and why each one is the way it is
// --------------------------------------------
// 1. Bin width is a function of the SELECTED RANGE, not of the archive. A user
//    who narrows the range back to something that fits the budget must get
//    daily detail back; nothing on disk changed, so nothing is lost.
//
// 2. Widths are powers of two and buckets are indexed in ABSOLUTE ordinal space
//    (`ordinal / width`), never relative to the start of the selection. This is
//    the load-bearing detail. Relative indexing - `(ordinal - start) / width` -
//    looks equivalent and is not: every bucket boundary then moves whenever the
//    range is extended or panned, so the same day lands in a different bucket
//    with different neighbours and a value the user watched yesterday changes
//    for no reason they can see. Absolute indexing keeps boundaries pinned to
//    multiples of the width, so extending a range only ADDS buckets.
//
// 3. A range that already fits the budget stays width 1, i.e. exactly the daily
//    data. Binning must never be lossy when it does not have to be.
//
// 4. Everything AVERAGES; nothing sums. Every lane's axis is per-day, so a
//    two-day bucket that summed would double the reading. This includes STOCK:
//    a stored quantity is a LEVEL, already recorded as a daily average, and
//    "last sample in the bucket" would make the drawn value depend on where an
//    arbitrary bucket edge happened to fall.
//
// 5. Averages divide by the days actually OBSERVED, never by the bucket width.
//    Dividing by the width silently halves a reading that sits next to a day
//    the collector never recorded.
//
// 6. A bucket with no observations stays ABSENT. It must not become a zero: a
//    zero is a measurement, and averaging fabricated zeros into real ones drags
//    a lane's whole history down and cannot be distinguished from a genuine
//    idle period afterwards.
//
// Pure arithmetic only - no I/O, no game memory, no threading. Safe to call
// from the simulation thread, the reporter thread, the render thread and the
// startup self-test chain alike.

struct HistoryBinningPlan
{
    long long startOrdinal;  // first day of the selection, inclusive
    long long endOrdinal;    // last day of the selection, inclusive
    long long bucketWidth;   // days per rendered frame; always a power of two
};

// Clamps a requested range to what the archive durably holds and chooses the
// narrowest power-of-two width whose bucket count fits `frameBudget`.
// A negative `requestedStart`, or an inverted requested range, asks for the
// complete durable span. Returns false - leaving `plan` empty - when there is
// nothing to draw, so a caller cannot mistake an empty selection for a valid
// one-bucket selection.
bool HistoryBinningPlanRange(long long durableStart, long long durableEnd,
                             long long requestedStart, long long requestedEnd,
                             int frameBudget, HistoryBinningPlan* plan);

// True when `ordinal` falls inside the selection. Days outside it are not
// merely invisible: they must not reach an accumulator at all, or they would
// pull the edge buckets toward values from outside the range the user picked.
bool HistoryBinningContains(const HistoryBinningPlan* plan, long long ordinal);

// Absolute bucket index. See rule 2 above before changing this.
long long HistoryBinningBucket(const HistoryBinningPlan* plan, long long ordinal);

// The ordinal a bucket is drawn and labelled at: its first day, except that the
// first bucket is labelled at the selection start rather than at a day before
// the range the user asked for.
long long HistoryBinningRepresentative(const HistoryBinningPlan* plan, long long bucket);

// How many frames the plan yields, INCLUDING buckets no day landed in. Callers
// size buffers with this; they must not treat it as the number of frames that
// will actually carry data (rule 6).
int HistoryBinningFrameCount(const HistoryBinningPlan* plan);

// Rules 5 and 6 made executable. `absent` is the lane's own not-measured
// sentinel, returned unchanged when nothing was observed.
double HistoryBinningAverage(double total, int observations, double absent);
float HistoryBinningAverageFloat(float total, int observations, float absent);

bool HistoryBinningSelfTest(void);

#endif
