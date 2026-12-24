// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Read-only MINE diagnostic probe. See mine_probe.h and MINE_STATS_RE.md
// (sections 4.1-4.3 and the V1-V15 runtime-validation list).
//
// Structure mirrors vehicle_registry_probe.cpp: feature-flagged, throttled,
// range checks + __try/faultFilter guarded, bounded, strictly read-only, touching
// no shipping collector state. It runs inside the EXISTING dispatcher post-hook
// (no new hook site, and explicitly NOT the shared extraction panel builder
// 0x7C4190). It draws nothing and writes nothing to game memory.
#include "mine_probe.h"
#include "tsm_abi.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "stats_sample_range.h"
#include "stats_index.h"
#include <stdio.h>
#include <string.h>

namespace
{
static const TsmHost* g_host = NULL;
static MineProbeConfig g_config = {};
static volatile long g_disabled = 0;      // first fault permanently disables the lane
static long long g_lastReportTick = -1;   // sim-thread only; throttle bookkeeping
static int g_summaryOnce = 0;             // one-shot "first walk" marker

// Bounded per-mine tracking so a throttled report cannot accidentally sample only
// ticks on which the mine did not produce (+0xDDC is written 0 on those ticks).
#define MINEPROBE_TRACK_CAP 64
// Reported in place of any float that is unreadable or non-finite. Never
// propagated into arithmetic -- the probe reports it and moves on.
#define MINEPROBE_FSENT (-999999.0f)
// Reported in place of any int / count that could not be read or was malformed.
#define MINEPROBE_ISENT (-999999)

struct MineTrack
{
    void* building;
    float ddcMax;        // max +0xDDC ever seen for this building (the V5 answer)
    float de0Max;        // max +0xDE0 ever seen
    long long samples;   // ticks this mine was sampled
    long long ddcNonzero;// ticks +0xDDC was a finite value > 0
    long long ddcOverOne;// ticks +0xDDC was a finite value > 1.0
    long long lastTick;
};
static MineTrack g_track[MINEPROBE_TRACK_CAP];
static long long g_trackOverflow = 0;

static bool RootReadable(const void* pointer, size_t size)
{
    return pointer && g_host && g_host->readablePtr && g_host->readablePtr(pointer, size) != 0;
}

// Finite check without <float.h>: NaN fails x==x; +/-inf fail the magnitude bound.
static bool IsFiniteF(float x) { return x == x && x <= 3.4e38f && x >= -3.4e38f; }

// Reads a NUL-terminated ASCII definition name out of a game descriptor field.
// Refuses any byte outside 32..126 (the tell of a stale pointer). Guarded.
static bool ReadName(const unsigned char* src, char* out, size_t capacity)
{
    out[0] = 0;
    if (!src || capacity < 2 || !StatsSampleRange(src, capacity)) return false;
    size_t i = 0;
    for (; i + 1 < capacity; i++)
    {
        char c = (char)src[i];
        if (c == 0) break;
        if ((unsigned char)c < 32 || (unsigned char)c > 126) { out[0] = 0; return false; }
        out[i] = c;
    }
    out[i] = 0;
    return i > 0;
}

// Guarded float read; unreadable OR non-finite both collapse to the sentinel so a
// garbage bit pattern can never propagate into a comparison or an average.
static float ReadF(const unsigned char* base, unsigned offset)
{
    if (!base || !StatsSampleRange(base + offset, sizeof(float))) return MINEPROBE_FSENT;
    float v = *(const float*)(base + offset);
    return IsFiniteF(v) ? v : MINEPROBE_FSENT;
}

static int ReadI(const unsigned char* base, unsigned offset)
{
    if (!base || !StatsSampleRange(base + offset, sizeof(int))) return MINEPROBE_ISENT;
    return *(const int*)(base + offset);
}

// std::vector<T*> element count from a begin/end pair. Returns MINEPROBE_ISENT on
// any unreadable slot, inverted pair, misalignment or an implausible cardinality.
static int VectorCount(const unsigned char* base, unsigned beginOffset, unsigned endOffset)
{
    if (!base) return MINEPROBE_ISENT;
    if (!StatsSampleRange(base + beginOffset, sizeof(void*)) ||
        !StatsSampleRange(base + endOffset, sizeof(void*)))
        return MINEPROBE_ISENT;
    unsigned char* begin = *(unsigned char**)(base + beginOffset);
    unsigned char* end   = *(unsigned char**)(base + endOffset);
    if (!begin && !end) return 0;
    if (!begin || !end) return MINEPROBE_ISENT;
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
    if (b < a || ((b - a) % sizeof(void*)) != 0) return MINEPROBE_ISENT;
    unsigned long long n = (b - a) / sizeof(void*);
    if (n > 65536) return MINEPROBE_ISENT;
    return (int)n;
}

static StatsIndex<MINEPROBE_TRACK_CAP> g_trackIndex;
static int g_trackCount;

// Slots fill in order. During a walk a refreshed slot cannot become stale,
// so even under overflow we need only one pass for replacement candidates.
static int TrackClaim(long long tick, int& cursor)
{
    if (g_trackCount < MINEPROBE_TRACK_CAP) return g_trackCount++;
    while (cursor < MINEPROBE_TRACK_CAP)
    {
        int slot = cursor++;
        if (g_track[slot].lastTick < tick - 4096)
        {
            g_trackIndex.erase(g_track[slot].building);
            return slot;
        }
    }
    return -1;
}

// Per-mine snapshot. Plain POD only: this is built inside the SEH region, so no
// C++ object with a destructor may live here.
struct MineSample
{
    char definition[64];
    char productionResource[64];
    char stockResource[64];
    int serial;
    float ddc;
    float de0;
    float quality;
    float maxRate;
    int productionEntries;
    int workers;
    int workersNeeded;
    int mechanisms;
    int mechanismsNeeded;
    int stockRecords;
    int stockEntries;
    float stockQty;
    float stockCapacity;
    int powerPointerNonNull;   // 1 non-null, 0 null, MINEPROBE_ISENT unreadable
    int depositType;
};

// Reads the single-entry production recipe: typeDesc+0x8C8 begin / +0x6C0 end,
// entry stride 0x10, entry = { Resource* +0x00, float maxRate +0x08 }.
static void ReadProduction(const unsigned char* typeDesc, MineSample* out)
{
    out->maxRate = MINEPROBE_FSENT;
    out->productionEntries = MINEPROBE_ISENT;
    out->productionResource[0] = 0;
    unsigned beginOffset = g_config.productionRecipesOffset;
    unsigned endOffset = beginOffset + (unsigned)sizeof(void*);
    if (!StatsSampleRange(typeDesc + beginOffset, sizeof(void*)) ||
        !StatsSampleRange(typeDesc + endOffset, sizeof(void*)))
        return;
    unsigned char* begin = *(unsigned char**)(typeDesc + beginOffset);
    unsigned char* end   = *(unsigned char**)(typeDesc + endOffset);
    if (!begin && !end) { out->productionEntries = 0; return; }
    if (!begin || !end) return;
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
    unsigned stride = g_config.recipeEntrySize;
    if (!stride || b < a || ((b - a) % stride) != 0) return;
    unsigned long long count = (b - a) / stride;
    if (count > 64) return;
    out->productionEntries = (int)count;
    if (count == 0) return;
    if (!StatsSampleRange(begin, (size_t)stride)) return;
    unsigned char* resource = *(unsigned char**)begin;
    float rate = *(float*)(begin + sizeof(void*));
    out->maxRate = IsFiniteF(rate) ? rate : MINEPROBE_FSENT;
    if (!ReadName(resource + g_config.typeDescNameOffset,
                  out->productionResource, sizeof(out->productionResource)))
        out->productionResource[0] = 0;
}

// On-site storage record scan: Building+0x970 begin / +0x978 end / +0x980 cap,
// record stride 0xE0, capacity float at record+0x8C, per-record entry vector at
// record+0x00/+0x08 stride 0x10 (entry = { Resource* +0x00, float amount +0x08 }).
// Identical to the factory path in stats.cpp::ReadRecipeStocks -- reused here
// verbatim so that a mismatch is an offset finding, not a code difference.
static void ReadStock(const unsigned char* building, MineSample* out)
{
    out->stockRecords = MINEPROBE_ISENT;
    out->stockEntries = MINEPROBE_ISENT;
    out->stockQty = MINEPROBE_FSENT;
    out->stockCapacity = MINEPROBE_FSENT;
    out->stockResource[0] = 0;

    unsigned vec = g_config.storageVectorOffset;
    if (!StatsSampleRange(building + vec, sizeof(void*) * 3)) return;
    unsigned char* begin = *(unsigned char**)(building + vec);
    unsigned char* end   = *(unsigned char**)(building + vec + sizeof(void*));
    unsigned char* cap   = *(unsigned char**)(building + vec + sizeof(void*) * 2);
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end, c = (ULONG_PTR)cap;
    unsigned stride = g_config.storageRecordStride;
    if (!stride) return;
    if ((!begin && (end || cap)) || a > b || b > c || ((b - a) % stride) != 0) return;
    unsigned long long records = (b - a) / stride;
    if (records > g_config.storageRecordCap) return;
    if (records && !StatsSampleRange(begin, (size_t)(b - a))) return;
    out->stockRecords = (int)records;
    if (records == 0) { out->stockEntries = 0; return; }

    // Only the FIRST record is reported (the brief's stock_qty / stock_cap), but
    // its capacity and entry vector are fully validated before either is trusted.
    unsigned char* record = begin;
    float capacity = *(float*)(record + g_config.storageCapacityOffset);
    if (IsFiniteF(capacity) && capacity >= 0.0f) out->stockCapacity = capacity;

    unsigned char* entries    = *(unsigned char**)(record + 0x00);
    unsigned char* entriesEnd = *(unsigned char**)(record + 0x08);
    unsigned char* entriesCap = *(unsigned char**)(record + 0x10);
    ULONG_PTR e0 = (ULONG_PTR)entries, e1 = (ULONG_PTR)entriesEnd, e2 = (ULONG_PTR)entriesCap;
    unsigned entryStride = g_config.storageEntryStride;
    if (!entryStride) return;
    if ((!entries && (entriesEnd || entriesCap)) || e0 > e1 || e1 > e2 ||
        ((e1 - e0) % entryStride) != 0)
        return;
    unsigned long long entryCount = (e1 - e0) / entryStride;
    if (entryCount > 256) return;
    if (entryCount && !StatsSampleRange(entries, (size_t)(e1 - e0))) return;
    out->stockEntries = (int)entryCount;

    float total = 0.0f;
    for (unsigned long long i = 0; i < entryCount; ++i)
    {
        unsigned char* entry = entries + (size_t)i * entryStride;
        unsigned char* resource = *(unsigned char**)entry;
        float amount = *(float*)(entry + sizeof(void*));
        if (!IsFiniteF(amount)) { out->stockQty = MINEPROBE_FSENT; return; }
        total += amount;
        if (i == 0 && !ReadName(resource + g_config.typeDescNameOffset,
                                out->stockResource, sizeof(out->stockResource)))
            out->stockResource[0] = 0;
    }
    out->stockQty = IsFiniteF(total) ? total : MINEPROBE_FSENT;
}

// The whole walk lives here so its enclosing __except (in Observe) contains no C++
// object unwinding. Every game dereference is range-guarded; begin/end are
// snapshotted ONCE and re-validated per element. `report` gates ALL logging: the
// tracking pass itself runs every tick.
static __declspec(noinline) void WalkMines(void* game, long long tick, bool report)
{
    if (!game) return;
    unsigned char* g = (unsigned char*)game;
    const void* beginSlot = g + g_config.buildingsBeginOffset;
    const void* endSlot   = g + g_config.buildingsEndOffset;
    if (!RootReadable(beginSlot, sizeof(void*)) || !RootReadable(endSlot, sizeof(void*)))
    {
        if (report) g_host->log("stats MINEPROBE tick=%lld state=vector_slot_unreadable", tick);
        return;
    }
    unsigned char** begin = *(unsigned char***)beginSlot;
    unsigned char** end   = *(unsigned char***)endSlot;
    if (!begin || !end)
    {
        if (report)
            g_host->log("stats MINEPROBE tick=%lld state=vector_null begin=%p end=%p",
                        tick, (void*)begin, (void*)end);
        return;
    }
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
    if (b < a || ((b - a) % sizeof(void*)) != 0)
    {
        if (report)
            g_host->log("stats MINEPROBE tick=%lld state=vector_misaligned begin=%p end=%p",
                        tick, (void*)begin, (void*)end);
        return;
    }
    unsigned long long count = (unsigned long long)((b - a) / sizeof(void*));
    if (count > g_config.countCap)
    {
        if (report)
            g_host->log("stats MINEPROBE tick=%lld state=count_over_cap count=%llu cap=%u",
                        tick, count, g_config.countCap);
        return;
    }
    if (count && !RootReadable(begin, (size_t)(b - a)))
    {
        if (report)
            g_host->log("stats MINEPROBE tick=%lld state=array_unreadable count=%llu", tick, count);
        return;
    }

    long long mines = 0;
    long long unreadable = 0;
    long long detailLines = 0;
    long long tracked = 0;
    long long minesEverOverOne = 0;
    float ddcMaxAny = MINEPROBE_FSENT;

    int staleCursor = 0;
    for (unsigned long long i = 0; i < count; ++i)
    {
        unsigned char* building = begin[i];
        if (!building || !StatsSampleRange(building + g_config.buildingTypeDescOffset, sizeof(void*)))
        { if (building) unreadable++; continue; }
        unsigned char* typeDesc = *(unsigned char**)(building + g_config.buildingTypeDescOffset);
        if (!typeDesc || !StatsSampleRange(typeDesc + g_config.typeDescTypeOffset, sizeof(int)))
        { unreadable++; continue; }
        if (*(int*)(typeDesc + g_config.typeDescTypeOffset) != (int)g_config.mineType) continue;
        mines++;

        // --- tracking pass (every tick) -------------------------------------
        float ddc = ReadF(building, g_config.rateOffset);
        float de0 = ReadF(building, g_config.smoothedRateOffset);
        int slot = g_trackIndex.find(building);
        if (slot < 0)
        {
            slot = TrackClaim(tick, staleCursor);
            if (slot < 0) { g_trackOverflow++; }
            else
            {
                g_track[slot].building = building;
                g_trackIndex.put(building, slot);
                g_track[slot].ddcMax = MINEPROBE_FSENT;
                g_track[slot].de0Max = MINEPROBE_FSENT;
                g_track[slot].samples = 0;
                g_track[slot].ddcNonzero = 0;
                g_track[slot].ddcOverOne = 0;
            }
        }
        if (slot >= 0)
        {
            MineTrack* t = &g_track[slot];
            t->lastTick = tick;
            t->samples++;
            if (ddc != MINEPROBE_FSENT)
            {
                if (t->ddcMax == MINEPROBE_FSENT || ddc > t->ddcMax) t->ddcMax = ddc;
                if (ddc > 0.0f) t->ddcNonzero++;
                if (ddc > 1.0f) t->ddcOverOne++;
            }
            if (de0 != MINEPROBE_FSENT &&
                (t->de0Max == MINEPROBE_FSENT || de0 > t->de0Max)) t->de0Max = de0;
            tracked++;
            if (t->ddcOverOne > 0) minesEverOverOne++;
            if (t->ddcMax != MINEPROBE_FSENT &&
                (ddcMaxAny == MINEPROBE_FSENT || t->ddcMax > ddcMaxAny)) ddcMaxAny = t->ddcMax;
        }

        if (!report || detailLines >= (long long)g_config.detailLineCap) continue;

        // --- reporting pass (throttled) -------------------------------------
        MineSample s;
        memset(&s, 0, sizeof(s));
        s.ddc = ddc;
        s.de0 = de0;
        s.quality = ReadF(building, g_config.qualityOffset);
        s.serial = ReadI(building, g_config.serializationIndexOffset);
        s.depositType = ReadI(typeDesc, g_config.depositTypeOffset);
        s.workers = VectorCount(building, g_config.workersBeginOffset, g_config.workersEndOffset);
        s.workersNeeded = ReadI(typeDesc, g_config.workersNeededOffset);
        s.mechanisms = VectorCount(building, g_config.mechanismsBeginOffset,
                                   g_config.mechanismsEndOffset);
        s.mechanismsNeeded = ReadI(typeDesc, g_config.mechanismsNeededOffset);
        if (!StatsSampleRange(building + g_config.powerPointerOffset, sizeof(void*)))
            s.powerPointerNonNull = MINEPROBE_ISENT;
        else
            s.powerPointerNonNull =
                *(void**)(building + g_config.powerPointerOffset) ? 1 : 0;
        ReadProduction(typeDesc, &s);
        ReadStock(building, &s);
        if (!ReadName(typeDesc + g_config.typeDescNameOffset, s.definition, sizeof(s.definition)))
            strcpy_s(s.definition, sizeof(s.definition), "?");

        float trackMax = slot >= 0 ? g_track[slot].ddcMax : MINEPROBE_FSENT;
        long long trackSamples = slot >= 0 ? g_track[slot].samples : 0;
        long long trackNonzero = slot >= 0 ? g_track[slot].ddcNonzero : 0;
        long long trackOverOne = slot >= 0 ? g_track[slot].ddcOverOne : 0;
        float trackDe0Max = slot >= 0 ? g_track[slot].de0Max : MINEPROBE_FSENT;

        g_host->log(
            "stats MINEPROBE def=\"%s\" serial=%d ddc=%.6g de0=%.6g ddc_max=%.6g de0_max=%.6g "
            "ddc_nonzero=%lld/%lld ddc_gt1=%lld maxrate=%.6g prodres=\"%s\" prod_entries=%d "
            "workers=%d workers_needed=%d mechs=%d mechs_needed=%d stock_records=%d "
            "stock_entries=%d stock_qty=%.6g stock_cap=%.6g stock_res=\"%s\" f10E8=%d "
            "deposit_type=%d quality=%.6g",
            s.definition, s.serial, s.ddc, s.de0, trackMax, trackDe0Max,
            trackNonzero, trackSamples, trackOverOne, s.maxRate,
            s.productionResource[0] ? s.productionResource : "?", s.productionEntries,
            s.workers, s.workersNeeded, s.mechanisms, s.mechanismsNeeded,
            s.stockRecords, s.stockEntries, s.stockQty, s.stockCapacity,
            s.stockResource[0] ? s.stockResource : "?", s.powerPointerNonNull,
            s.depositType, s.quality);
        detailLines++;
    }

    if (!report) return;
    g_host->log("stats MINEPROBE summary tick=%lld first=%d buildings=%llu type7=%lld tracked=%lld "
                "mines_ddc_gt1=%lld ddc_max_any=%.6g unreadable=%lld detail_lines=%lld cap=%u "
                "track_overflow=%lld",
                tick, g_summaryOnce ? 0 : 1, count, mines, tracked, minesEverOverOne,
                ddcMaxAny, unreadable, detailLines, g_config.detailLineCap, g_trackOverflow);
    g_summaryOnce = 1;
}
} // namespace

bool MineProbeInit(const TsmHost* host, const MineProbeConfig* config)
{
    if (!host || !config) return false;
    g_host = host;
    g_config = *config;
    if (!g_config.countCap) g_config.countCap = 100000;
    if (g_config.countCap > 1048576) g_config.countCap = 1048576;
    if (!g_config.reportEveryTicks) g_config.reportEveryTicks = 1;
    if (!g_config.detailLineCap) g_config.detailLineCap = 16;
    if (g_config.detailLineCap > 128) g_config.detailLineCap = 128;
    if (!g_config.recipeEntrySize) g_config.recipeEntrySize = 0x10;
    if (!g_config.storageRecordStride) g_config.storageRecordStride = 0xE0;
    if (!g_config.storageEntryStride) g_config.storageEntryStride = 0x10;
    if (!g_config.storageRecordCap || g_config.storageRecordCap > 1024)
        g_config.storageRecordCap = 64;
    g_disabled = 0;
    g_lastReportTick = -1;
    g_summaryOnce = 0;
    g_trackOverflow = 0;
    g_trackIndex.clear();
    g_trackCount = 0;
    memset(g_track, 0, sizeof(g_track));
    return true;
}

__declspec(noinline) void MineProbeObserve(void* game, long long tick)
{
    if (!g_config.enabled || !g_host) return;
    if (InterlockedCompareExchange(&g_disabled, 0, 0)) return;

    // The tracking pass runs EVERY tick so a per-mine max +0xDDC cannot be missed
    // between throttled reports (+0xDDC reads 0 on any tick the mine did not
    // produce, which would otherwise make the V5 answer a matter of luck).
    bool report = g_lastReportTick < 0 ||
        (unsigned long long)(tick - g_lastReportTick) >= g_config.reportEveryTicks;
    if (report) g_lastReportTick = tick;

    __try
    {
        WalkMines(game, tick, report);
    }
    __except (g_host->faultFilter("stats MINEPROBE building walk", GetExceptionInformation()))
    {
        InterlockedExchange(&g_disabled, 1);
        g_host->log("stats MINEPROBE disabled after a fault; collector unaffected");
    }
}
