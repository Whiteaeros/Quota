// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <string.h>

// Side index for fixed-capacity collector arrays. Zero-initialize with the owner;
// zero is the empty key. At most half full at the declared capacity. Only the
// owner mutates this index, under the same synchronization as the source array.
template<unsigned Capacity> struct StatsIndex
{
    using Key = unsigned long long;
    static constexpr unsigned Size()
    {
        unsigned size = 2;
        while (size < 2 * Capacity) size *= 2;
        return size;
    }
    static constexpr unsigned mask = Size() - 1;
    Key keys[Size()];
    int values[Size()];

    static unsigned home(Key key)
    {
        // Fold high bits into low ones, especially for page-aligned pointers.
        key ^= key >> 32;
        key *= 0x9e3779b97f4a7c15ULL;
        return (unsigned)(key >> 32) & mask;
    }
    unsigned probe(Key key) const
    {
        unsigned slot = home(key);
        for (unsigned n = 0; n <= mask; ++n)
        {
            if (!keys[slot] || keys[slot] == key) return slot;
            slot = (slot + 1) & mask;
        }
        // A concurrent snapshot may be torn; its sequence check will reject it.
        return slot;
    }
    int findKey(Key key) const
    {
        if (!key) return -1;
        unsigned slot = probe(key);
        return keys[slot] == key ? values[slot] : -1;
    }
    void putKey(Key key, int value)
    {
        if (!key) return;
        unsigned slot = probe(key);
        keys[slot] = key;
        values[slot] = value;
    }
    void eraseKey(Key key)
    {
        if (!key) return;
        unsigned hole = probe(key);
        if (!keys[hole]) return;
        // Move only entries whose probe sequence crosses the hole. No
        // tombstones accumulate on long-running vehicle/building turnover.
        for (unsigned i = (hole + 1) & mask; keys[i]; i = (i + 1) & mask)
        {
            unsigned start = home(keys[i]);
            if (((hole - start) & mask) >= ((i - start) & mask)) continue;
            keys[hole] = keys[i];
            values[hole] = values[i];
            hole = i;
        }
        keys[hole] = 0;
    }
    void clear() { memset(keys, 0, sizeof(keys)); }
    int find(const void* key) const { return findKey((Key)key); }
    void put(const void* key, int value) { putKey((Key)key, value); }
    void erase(const void* key) { eraseKey((Key)key); }
};

// Simulation thread only. A building can be in several collectors (e.g.
// distribution + tickets). One bit per dedicated lane, then a count of the
// generic lanes. Allow 9 lanes of up to 1024 plus the dedicated collectors.
enum StatsTracker
{
    STATS_TRACK_STORAGE = 1, STATS_TRACK_STATION = 2, STATS_TRACK_MINE = 4,
    STATS_TRACK_HEAT = 8, STATS_TRACK_WATER = 16, STATS_TRACK_PANEL = 32
};
inline StatsIndex<16384> g_statsTracked;

// Sim thread: only the heavy state scan is sliced. The dispatcher still
// observes membership, time and transactional flows on every tick.
inline bool g_statsSampleDue = true;
inline bool StatsSampleDue() { return g_statsSampleDue; }

template<unsigned Capacity, StatsTracker Owner = STATS_TRACK_PANEL>
struct StatsTrackedIndex : StatsIndex<Capacity>
{
    using Key = unsigned long long;
    static void release(Key key)
    {
        int flags = g_statsTracked.findKey(key);
        if (flags > Owner) g_statsTracked.putKey(key, flags - Owner);
        else g_statsTracked.eraseKey(key);
    }
    void putKey(Key key, int value)
    {
        if (!key) return;
        if (this->findKey(key) < 0)
        {
            int flags = g_statsTracked.findKey(key);
            g_statsTracked.putKey(key, flags < 0 ? Owner : flags + Owner);
        }
        StatsIndex<Capacity>::putKey(key, value);
    }
    void eraseKey(Key key)
    {
        if (this->findKey(key) < 0) return;
        release(key);
        StatsIndex<Capacity>::eraseKey(key);
    }
    void clear()
    {
        for (Key key : this->keys) if (key) release(key);
        StatsIndex<Capacity>::clear();
    }
    void put(const void* key, int value) { putKey((Key)key, value); }
    void erase(const void* key) { eraseKey((Key)key); }
};
