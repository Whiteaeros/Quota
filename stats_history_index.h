// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "stats_index.h"

// Simulation-thread side index over a fixed array of identities. A reused
// address may still belong to a stale identity; a footprint can have multiple
// candidates. Keep *all* matching slots in array order so first-match and
// ambiguity rules stay with the lane. Each slot is in at most one chain per
// index. Unlink before changing a key or reusing its slot.
template<unsigned Capacity, class Index = StatsIndex<Capacity>>
struct StatsHistoryIndex
{
    using Key = unsigned long long;
    Index heads;
    int links[Capacity];

    void clear() { heads.clear(); } // links are overwritten on insertion
    int next(int slot) const { return links[slot]; }

    int findKey(Key key) const { return heads.findKey(key); }
    void putKey(Key key, int slot) { insert(key, slot); }
    void eraseKey(Key key, int slot) { remove(key, slot); }

    int find(const void* address) const { return heads.find(address); }
    void put(const void* address, int slot) { insert((Key)address, slot); }
    void erase(const void* address, int slot) { remove((Key)address, slot); }

    // The all-zero position shares a chain with (0, 1). Always compare both
    // coordinates (and the lane's other anchor fields) on a hit.
    static Key position(int x, int z)
    {
        Key key = ((Key)(unsigned)x << 32) | (unsigned)z;
        return key ? key : 1;
    }
    int findPosition(int x, int z) const { return heads.findKey(position(x, z)); }
    void putPosition(int x, int z, int slot) { insert(position(x, z), slot); }
    void erasePosition(int x, int z, int slot) { remove(position(x, z), slot); }

private:
    void insert(Key key, int slot)
    {
        if (!key) return;
        int previous = -1, current = heads.findKey(key);
        while (current >= 0 && current < slot)
        {
            previous = current;
            current = next(current);
        }
        if (current == slot) return;
        links[slot] = current;
        if (previous < 0) heads.putKey(key, slot);
        else links[previous] = slot;
    }
    void remove(Key key, int slot)
    {
        int previous = -1, current = heads.findKey(key);
        while (current >= 0 && current < slot)
        {
            previous = current;
            current = next(current);
        }
        if (current != slot) return;
        if (previous >= 0) links[previous] = next(slot);
        else if (next(slot) >= 0) heads.putKey(key, next(slot));
        else heads.eraseKey(key);
    }
};
