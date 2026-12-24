// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef TESMIO_HISTORY_REPORTER_H
#define TESMIO_HISTORY_REPORTER_H

#include <windows.h>
#include "history_persistence.h"

// Single producer, single reporter, power-of-two ring. No locks and no disk work
// on the simulation thread. The reporter formats directly from the slots it owns
// (or a lane's scratch row), then releases them only AFTER the batch is durable
// or its error accounted for. No path, pending write or handle survives the pump.
template<class Slot, class Row, class Complete>
void HistoryPersistenceAppendRows(const HistoryPersistenceLane& lane, Slot* ring, int capacity,
                                  volatile LONG* read, volatile LONG* write, int limit,
                                  Row row, Complete complete)
{
    while (limit > 0)
    {
        const unsigned first = (unsigned)*read;
        const unsigned available = (unsigned)InterlockedCompareExchange(write, 0, 0) - first;
        if (!available) break;
        HistoryPersistenceBatch batch = {};
        int count = 0;
        while (count < 64 && count < limit && (unsigned)count < available)
        {
            Slot& slot = ring[(first + count) & (capacity - 1)];
            if (!InterlockedCompareExchange(&slot.ready, 0, 0)) break;
            if (!HistoryPersistenceStageRow(&lane, &batch, row(slot)))
            {
                if (!count) ++count; // one malformed row; don't stall the ring or discard its neighbours
                break;
            }
            ++count;
        }
        if (!count) break;
        const bool ok = HistoryPersistenceFlushRows(&lane, &batch);
        for (int i = 0; i < count; ++i)
        {
            Slot& slot = ring[(first + i) & (capacity - 1)];
            complete(slot, ok, batch.canonical);
            InterlockedExchange(&slot.ready, 0);
        }
        InterlockedExchange(read, (LONG)(first + count));
        limit -= count;
    }
}

#endif
