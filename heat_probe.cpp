// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Read-only type-70 heating-plant offset probe. No product history, no drawing,
// no game writes, and no hook installation. See HEATING_PLANT_STATS_RE.md.
#include "heat_probe.h"
#include "tsm_abi.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "stats_sample_range.h"
#include "stats_index.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

namespace
{
static const TsmHost* g_host = NULL;
static HeatProbeConfig g_config = {};
static volatile LONG g_disabled = 0;
static LONG64 g_lastReportTick = -1; // sim-thread only

#define HEATPROBE_TRACK_CAP 64
#define HEATPROBE_NAME_CAP 64
#define HEATPROBE_RECIPE_TEXT_CAP 384
#define HEATPROBE_STOCK_TEXT_CAP 2048

struct HeatTrack
{
    void* building;
    float minimum;
    float maximum;
    LONG64 samples;
    LONG64 nonzero;
    LONG64 lastTick;
    int haveRange;
};
static HeatTrack g_track[HEATPROBE_TRACK_CAP];
static volatile LONG64 g_trackOverflow = 0;
static volatile LONG64 g_panelHookCalls = 0;
static volatile LONG64 g_panelType70 = 0;
#define HEATPROBE_PANEL_SEEN_CAP 32
static void* g_panelSeen[HEATPROBE_PANEL_SEEN_CAP]; // render-thread only
static int g_panelSeenCount = 0;

enum RejectReason
{
    REJ_GAME_NULL,
    REJ_VECTOR_SLOTS_UNREADABLE,
    REJ_VECTOR_NULL,
    REJ_VECTOR_ORDER,
    REJ_VECTOR_MISALIGNED,
    REJ_VECTOR_OVER_CAP,
    REJ_VECTOR_ARRAY_UNREADABLE,
    REJ_BUILDING_NULL,
    REJ_TYPEDESC_SLOT_UNREADABLE,
    REJ_TYPEDESC_NULL,
    REJ_TYPE_UNREADABLE,
    REJ_DEFINITION_UNREADABLE,
    REJ_SERIAL_UNREADABLE,
    REJ_FACTOR_UNREADABLE,
    REJ_FACTOR_NONFINITE,
    REJ_FACTOR_NEGATIVE,
    REJ_FACTOR_ABOVE_ONE,
    REJ_WORKER_SLOTS_UNREADABLE,
    REJ_WORKER_NULL_MISMATCH,
    REJ_WORKER_ORDER,
    REJ_WORKER_MISALIGNED,
    REJ_WORKER_OVER_CAP,
    REJ_WORKERS_MAX_UNREADABLE,
    REJ_WORKERS_MAX_RANGE,
    REJ_CONS_SLOTS_UNREADABLE,
    REJ_CONS_NULL_MISMATCH,
    REJ_CONS_ORDER,
    REJ_CONS_MISALIGNED,
    REJ_CONS_OVER_CAP,
    REJ_CONS_ARRAY_UNREADABLE,
    REJ_CONS_RESOURCE_NULL,
    REJ_CONS_NAME_UNREADABLE,
    REJ_CONS_RATE_NONFINITE,
    REJ_PROD_SLOTS_UNREADABLE,
    REJ_PROD_NULL_MISMATCH,
    REJ_PROD_ORDER,
    REJ_PROD_MISALIGNED,
    REJ_PROD_OVER_CAP,
    REJ_PROD_ARRAY_UNREADABLE,
    REJ_PROD_RESOURCE_NULL,
    REJ_PROD_NAME_UNREADABLE,
    REJ_PROD_RATE_NONFINITE,
    REJ_STORAGE_SLOTS_UNREADABLE,
    REJ_STORAGE_NULL_MISMATCH,
    REJ_STORAGE_ORDER,
    REJ_STORAGE_MISALIGNED,
    REJ_STORAGE_OVER_CAP,
    REJ_STORAGE_ARRAY_UNREADABLE,
    REJ_STORAGE_CAP_NONFINITE,
    REJ_STORAGE_CAP_NEGATIVE,
    REJ_STORAGE_ENTRY_NULL_MISMATCH,
    REJ_STORAGE_ENTRY_ORDER,
    REJ_STORAGE_ENTRY_MISALIGNED,
    REJ_STORAGE_ENTRY_OVER_CAP,
    REJ_STORAGE_TOTAL_OVER_CAP,
    REJ_STORAGE_ENTRY_ARRAY_UNREADABLE,
    REJ_STORAGE_RESOURCE_NULL,
    REJ_STORAGE_NAME_UNREADABLE,
    REJ_STORAGE_QTY_NONFINITE,
    REJ_STORAGE_QTY_NEGATIVE,
    REJ_FUEL_ZERO_MATCH,
    REJ_FUEL_MULTI_MATCH,
    REJ_RECIPE_TEXT_TRUNCATED,
    REJ_STOCK_TEXT_TRUNCATED,
    REJ_PANEL_WINDOW_NULL,
    REJ_PANEL_SUBJECT_UNREADABLE,
    REJ_PANEL_BUILDING_NULL,
    REJ_PANEL_TYPEDESC_UNREADABLE,
    REJ_PANEL_TYPE_UNREADABLE,
    REJ_PANEL_TRACK_OVERFLOW,
    REJ_COUNT
};
static volatile LONG64 g_reject[REJ_COUNT];

static void Reject(RejectReason reason)
{
    InterlockedIncrement64(&g_reject[reason]);
}

static LONG64 Rejection(RejectReason reason)
{
    return InterlockedCompareExchange64(&g_reject[reason], 0, 0);
}

static bool RootReadable(const void* pointer, size_t size)
{
    return pointer && g_host && g_host->readablePtr &&
        g_host->readablePtr(pointer, size) != 0;
}

static bool Finite(float value)
{
    return value == value && value <= 3.4e38f && value >= -3.4e38f;
}

static bool ReadName(const unsigned char* source, char* output, size_t capacity)
{
    output[0] = 0;
    if (!source || capacity < 2 || !StatsSampleRange(source, capacity)) return false;
    size_t i = 0;
    for (; i + 1 < capacity; ++i)
    {
        char c = (char)source[i];
        if (!c) break;
        if ((unsigned char)c < 32 || (unsigned char)c > 126)
        {
            output[0] = 0;
            return false;
        }
        output[i] = c;
    }
    output[i] = 0;
    return i > 0;
}

static bool Append(char* output, size_t capacity, const char* format, ...)
{
    size_t used = strlen(output);
    if (used >= capacity) return false;
    va_list args;
    va_start(args, format);
    int wrote = _vsnprintf_s(output + used, capacity - used, _TRUNCATE, format, args);
    va_end(args);
    return wrote >= 0;
}

static StatsIndex<HEATPROBE_TRACK_CAP> g_trackIndex;
static int g_trackCount;

// Slots fill in order. During a walk a refreshed slot cannot become stale,
// so even under overflow we need only one pass for replacement candidates.
static int TrackClaim(LONG64 tick, int& cursor)
{
    if (g_trackCount < HEATPROBE_TRACK_CAP) return g_trackCount++;
    while (cursor < HEATPROBE_TRACK_CAP)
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

struct RecipeSet
{
    unsigned char* resource[16];
    int count;
    char text[HEATPROBE_RECIPE_TEXT_CAP];
};

static void ReadRecipes(const unsigned char* typeDesc, unsigned offset,
                        bool consumption, RecipeSet* output)
{
    memset(output, 0, sizeof(*output));
    strcpy_s(output->text, sizeof(output->text), "[]");
    RejectReason slots = consumption ? REJ_CONS_SLOTS_UNREADABLE : REJ_PROD_SLOTS_UNREADABLE;
    RejectReason nullMismatch = consumption ? REJ_CONS_NULL_MISMATCH : REJ_PROD_NULL_MISMATCH;
    RejectReason order = consumption ? REJ_CONS_ORDER : REJ_PROD_ORDER;
    RejectReason misaligned = consumption ? REJ_CONS_MISALIGNED : REJ_PROD_MISALIGNED;
    RejectReason overCap = consumption ? REJ_CONS_OVER_CAP : REJ_PROD_OVER_CAP;
    RejectReason arrayUnreadable = consumption ? REJ_CONS_ARRAY_UNREADABLE : REJ_PROD_ARRAY_UNREADABLE;
    RejectReason resourceNull = consumption ? REJ_CONS_RESOURCE_NULL : REJ_PROD_RESOURCE_NULL;
    RejectReason nameUnreadable = consumption ? REJ_CONS_NAME_UNREADABLE : REJ_PROD_NAME_UNREADABLE;
    RejectReason rateNonfinite = consumption ? REJ_CONS_RATE_NONFINITE : REJ_PROD_RATE_NONFINITE;

    if (!StatsSampleRange(typeDesc + offset, sizeof(void*) * 2)) { Reject(slots); return; }
    unsigned char* begin = *(unsigned char**)(typeDesc + offset);
    unsigned char* end = *(unsigned char**)(typeDesc + offset + sizeof(void*));
    if (!begin && !end) return;
    if (!begin || !end) { Reject(nullMismatch); return; }
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
    if (b < a) { Reject(order); return; }
    unsigned stride = g_config.recipeEntrySize;
    if (!stride || ((b - a) % stride) != 0) { Reject(misaligned); return; }
    unsigned long long count = (b - a) / stride;
    if (count > g_config.recipeCountCap || count > 16) { Reject(overCap); return; }
    if (count && !StatsSampleRange(begin, (size_t)(b - a))) { Reject(arrayUnreadable); return; }

    output->text[0] = 0;
    Append(output->text, sizeof(output->text), "[");
    for (unsigned long long i = 0; i < count; ++i)
    {
        unsigned char* entry = begin + (size_t)i * stride;
        unsigned char* resource = *(unsigned char**)entry;
        float rate = *(float*)(entry + sizeof(void*));
        char name[HEATPROBE_NAME_CAP];
        if (!resource)
        {
            Reject(resourceNull);
            strcpy_s(name, sizeof(name), "?");
        }
        else if (!ReadName(resource + g_config.typeDescNameOffset, name, sizeof(name)))
        {
            Reject(nameUnreadable);
            strcpy_s(name, sizeof(name), "?");
        }
        if (!Finite(rate)) Reject(rateNonfinite);
        if (resource) output->resource[output->count++] = resource;
        if (!Append(output->text, sizeof(output->text), "%s%s:%.6g",
                    i ? "," : "", name, Finite(rate) ? rate : -999999.0f))
            Reject(REJ_RECIPE_TEXT_TRUNCATED);
    }
    if (!Append(output->text, sizeof(output->text), "]"))
        Reject(REJ_RECIPE_TEXT_TRUNCATED);
}

static bool IsFuel(const RecipeSet* consumption, unsigned char* resource)
{
    if (!resource) return false;
    for (int i = 0; i < consumption->count; ++i)
        if (consumption->resource[i] == resource) return true;
    return false;
}

struct StorageResult
{
    int records;
    int entries;
    int heatRecordsExcluded;
    int fuelMatches;
    char text[HEATPROBE_STOCK_TEXT_CAP];
};

static void ReadStorage(const unsigned char* building, const RecipeSet* consumption,
                        StorageResult* output)
{
    memset(output, 0, sizeof(*output));
    strcpy_s(output->text, sizeof(output->text), "[]");
    unsigned offset = g_config.storageVectorOffset;
    if (!StatsSampleRange(building + offset, sizeof(void*) * 3))
    { Reject(REJ_STORAGE_SLOTS_UNREADABLE); return; }
    unsigned char* begin = *(unsigned char**)(building + offset);
    unsigned char* end = *(unsigned char**)(building + offset + sizeof(void*));
    unsigned char* capacity = *(unsigned char**)(building + offset + sizeof(void*) * 2);
    if (!begin && !end && !capacity) return;
    if (!begin || !end || !capacity) { Reject(REJ_STORAGE_NULL_MISMATCH); return; }
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end, c = (ULONG_PTR)capacity;
    if (a > b || b > c) { Reject(REJ_STORAGE_ORDER); return; }
    unsigned stride = g_config.storageRecordStride;
    if (!stride || ((b - a) % stride) != 0) { Reject(REJ_STORAGE_MISALIGNED); return; }
    unsigned long long records = (b - a) / stride;
    if (records > g_config.storageRecordCap) { Reject(REJ_STORAGE_OVER_CAP); return; }
    if (records && !StatsSampleRange(begin, (size_t)(b - a)))
    { Reject(REJ_STORAGE_ARRAY_UNREADABLE); return; }

    output->records = (int)records;
    output->text[0] = 0;
    Append(output->text, sizeof(output->text), "[");
    unsigned totalEntries = 0;
    bool first = true;
    for (unsigned long long r = 0; r < records; ++r)
    {
        unsigned char* record = begin + (size_t)r * stride;
        int kind = *(int*)(record + g_config.storageKindOffset);
        if (kind == (int)g_config.heatStorageKind)
        {
            ++output->heatRecordsExcluded;
            continue;
        }
        float recordCapacity = *(float*)(record + g_config.storageCapacityOffset);
        if (!Finite(recordCapacity)) Reject(REJ_STORAGE_CAP_NONFINITE);
        else if (recordCapacity < 0.0f) Reject(REJ_STORAGE_CAP_NEGATIVE);

        unsigned char* entries = *(unsigned char**)record;
        unsigned char* entriesEnd = *(unsigned char**)(record + sizeof(void*));
        unsigned char* entriesCap = *(unsigned char**)(record + sizeof(void*) * 2);
        if (!entries && !entriesEnd && !entriesCap) continue;
        if (!entries || !entriesEnd || !entriesCap)
        { Reject(REJ_STORAGE_ENTRY_NULL_MISMATCH); continue; }
        ULONG_PTR e0 = (ULONG_PTR)entries, e1 = (ULONG_PTR)entriesEnd, e2 = (ULONG_PTR)entriesCap;
        if (e0 > e1 || e1 > e2) { Reject(REJ_STORAGE_ENTRY_ORDER); continue; }
        unsigned entryStride = g_config.storageEntryStride;
        if (!entryStride || ((e1 - e0) % entryStride) != 0)
        { Reject(REJ_STORAGE_ENTRY_MISALIGNED); continue; }
        unsigned long long entryCount = (e1 - e0) / entryStride;
        if (entryCount > g_config.storageEntryCap)
        { Reject(REJ_STORAGE_ENTRY_OVER_CAP); continue; }
        if (totalEntries + entryCount > g_config.storageTotalEntryCap)
        { Reject(REJ_STORAGE_TOTAL_OVER_CAP); continue; }
        if (entryCount && !StatsSampleRange(entries, (size_t)(e1 - e0)))
        { Reject(REJ_STORAGE_ENTRY_ARRAY_UNREADABLE); continue; }
        totalEntries += (unsigned)entryCount;

        for (unsigned long long e = 0; e < entryCount; ++e)
        {
            unsigned char* entry = entries + (size_t)e * entryStride;
            unsigned char* resource = *(unsigned char**)entry;
            float quantity = *(float*)(entry + sizeof(void*));
            char name[HEATPROBE_NAME_CAP];
            if (!resource)
            {
                Reject(REJ_STORAGE_RESOURCE_NULL);
                strcpy_s(name, sizeof(name), "?");
            }
            else if (!ReadName(resource + g_config.typeDescNameOffset, name, sizeof(name)))
            {
                Reject(REJ_STORAGE_NAME_UNREADABLE);
                strcpy_s(name, sizeof(name), "?");
            }
            if (!Finite(quantity)) Reject(REJ_STORAGE_QTY_NONFINITE);
            else if (quantity < 0.0f) Reject(REJ_STORAGE_QTY_NEGATIVE);
            bool fuel = IsFuel(consumption, resource);
            if (fuel) ++output->fuelMatches;
            ++output->entries;
            if (!Append(output->text, sizeof(output->text),
                        "%skind=%d,res=%s,qty=%.6g,cap=%.6g,fuel=%d",
                        first ? "" : ";", kind, name,
                        Finite(quantity) ? quantity : -999999.0f,
                        Finite(recordCapacity) ? recordCapacity : -999999.0f,
                        fuel ? 1 : 0))
                Reject(REJ_STOCK_TEXT_TRUNCATED);
            first = false;
        }
    }
    if (!Append(output->text, sizeof(output->text), "]"))
        Reject(REJ_STOCK_TEXT_TRUNCATED);
}

static int WorkerCount(const unsigned char* building)
{
    if (!StatsSampleRange(building + g_config.workersBeginOffset, sizeof(void*)) ||
        !StatsSampleRange(building + g_config.workersEndOffset, sizeof(void*)))
    { Reject(REJ_WORKER_SLOTS_UNREADABLE); return -1; }
    unsigned char* begin = *(unsigned char**)(building + g_config.workersBeginOffset);
    unsigned char* end = *(unsigned char**)(building + g_config.workersEndOffset);
    if (!begin && !end) return 0;
    if (!begin || !end) { Reject(REJ_WORKER_NULL_MISMATCH); return -1; }
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
    if (b < a) { Reject(REJ_WORKER_ORDER); return -1; }
    if (((b - a) % sizeof(void*)) != 0) { Reject(REJ_WORKER_MISALIGNED); return -1; }
    unsigned long long count = (b - a) / sizeof(void*);
    if (count > g_config.workersCountCap) { Reject(REJ_WORKER_OVER_CAP); return -1; }
    return (int)count;
}

static void LogRejects(LONG64 tick)
{
    g_host->log(
        "stats HEATPROBE rejects tick=%lld game_null=%lld vector_slots=%lld vector_null=%lld "
        "vector_order=%lld vector_align=%lld vector_cap=%lld vector_array=%lld building_null=%lld "
        "typedesc_slot=%lld typedesc_null=%lld type_read=%lld def_name=%lld serial=%lld "
        "ddc_read=%lld ddc_nonfinite=%lld ddc_negative=%lld ddc_gt1=%lld "
        "worker_slots=%lld worker_null=%lld worker_order=%lld "
        "worker_align=%lld worker_cap=%lld workers_max_read=%lld workers_max_range=%lld",
        tick, Rejection(REJ_GAME_NULL), Rejection(REJ_VECTOR_SLOTS_UNREADABLE),
        Rejection(REJ_VECTOR_NULL), Rejection(REJ_VECTOR_ORDER),
        Rejection(REJ_VECTOR_MISALIGNED), Rejection(REJ_VECTOR_OVER_CAP),
        Rejection(REJ_VECTOR_ARRAY_UNREADABLE), Rejection(REJ_BUILDING_NULL),
        Rejection(REJ_TYPEDESC_SLOT_UNREADABLE), Rejection(REJ_TYPEDESC_NULL),
        Rejection(REJ_TYPE_UNREADABLE), Rejection(REJ_DEFINITION_UNREADABLE),
        Rejection(REJ_SERIAL_UNREADABLE), Rejection(REJ_FACTOR_UNREADABLE),
        Rejection(REJ_FACTOR_NONFINITE), Rejection(REJ_FACTOR_NEGATIVE),
        Rejection(REJ_FACTOR_ABOVE_ONE), Rejection(REJ_WORKER_SLOTS_UNREADABLE),
        Rejection(REJ_WORKER_NULL_MISMATCH), Rejection(REJ_WORKER_ORDER),
        Rejection(REJ_WORKER_MISALIGNED), Rejection(REJ_WORKER_OVER_CAP),
        Rejection(REJ_WORKERS_MAX_UNREADABLE), Rejection(REJ_WORKERS_MAX_RANGE));
    g_host->log(
        "stats HEATPROBE rejects_recipe tick=%lld cons_slots=%lld cons_null=%lld cons_order=%lld "
        "cons_align=%lld cons_cap=%lld cons_array=%lld cons_resnull=%lld cons_name=%lld cons_rate=%lld "
        "prod_slots=%lld prod_null=%lld prod_order=%lld prod_align=%lld prod_cap=%lld prod_array=%lld "
        "prod_resnull=%lld prod_name=%lld prod_rate=%lld text_trunc=%lld",
        tick, Rejection(REJ_CONS_SLOTS_UNREADABLE), Rejection(REJ_CONS_NULL_MISMATCH),
        Rejection(REJ_CONS_ORDER), Rejection(REJ_CONS_MISALIGNED), Rejection(REJ_CONS_OVER_CAP),
        Rejection(REJ_CONS_ARRAY_UNREADABLE), Rejection(REJ_CONS_RESOURCE_NULL),
        Rejection(REJ_CONS_NAME_UNREADABLE), Rejection(REJ_CONS_RATE_NONFINITE),
        Rejection(REJ_PROD_SLOTS_UNREADABLE), Rejection(REJ_PROD_NULL_MISMATCH),
        Rejection(REJ_PROD_ORDER), Rejection(REJ_PROD_MISALIGNED), Rejection(REJ_PROD_OVER_CAP),
        Rejection(REJ_PROD_ARRAY_UNREADABLE), Rejection(REJ_PROD_RESOURCE_NULL),
        Rejection(REJ_PROD_NAME_UNREADABLE), Rejection(REJ_PROD_RATE_NONFINITE),
        Rejection(REJ_RECIPE_TEXT_TRUNCATED));
    g_host->log(
        "stats HEATPROBE rejects_storage tick=%lld slots=%lld null=%lld order=%lld align=%lld cap=%lld "
        "array=%lld capacity_nan=%lld capacity_neg=%lld entry_null=%lld entry_order=%lld entry_align=%lld "
        "entry_cap=%lld total_cap=%lld entry_array=%lld resnull=%lld name=%lld qty_nan=%lld qty_neg=%lld "
        "fuel_zero=%lld fuel_multi=%lld text_trunc=%lld panel_window=%lld panel_subject=%lld "
        "panel_building=%lld panel_typedesc=%lld panel_type=%lld panel_track_overflow=%lld",
        tick, Rejection(REJ_STORAGE_SLOTS_UNREADABLE), Rejection(REJ_STORAGE_NULL_MISMATCH),
        Rejection(REJ_STORAGE_ORDER), Rejection(REJ_STORAGE_MISALIGNED),
        Rejection(REJ_STORAGE_OVER_CAP), Rejection(REJ_STORAGE_ARRAY_UNREADABLE),
        Rejection(REJ_STORAGE_CAP_NONFINITE), Rejection(REJ_STORAGE_CAP_NEGATIVE),
        Rejection(REJ_STORAGE_ENTRY_NULL_MISMATCH), Rejection(REJ_STORAGE_ENTRY_ORDER),
        Rejection(REJ_STORAGE_ENTRY_MISALIGNED), Rejection(REJ_STORAGE_ENTRY_OVER_CAP),
        Rejection(REJ_STORAGE_TOTAL_OVER_CAP), Rejection(REJ_STORAGE_ENTRY_ARRAY_UNREADABLE),
        Rejection(REJ_STORAGE_RESOURCE_NULL), Rejection(REJ_STORAGE_NAME_UNREADABLE),
        Rejection(REJ_STORAGE_QTY_NONFINITE), Rejection(REJ_STORAGE_QTY_NEGATIVE),
        Rejection(REJ_FUEL_ZERO_MATCH), Rejection(REJ_FUEL_MULTI_MATCH),
        Rejection(REJ_STOCK_TEXT_TRUNCATED), Rejection(REJ_PANEL_WINDOW_NULL),
        Rejection(REJ_PANEL_SUBJECT_UNREADABLE), Rejection(REJ_PANEL_BUILDING_NULL),
        Rejection(REJ_PANEL_TYPEDESC_UNREADABLE), Rejection(REJ_PANEL_TYPE_UNREADABLE),
        Rejection(REJ_PANEL_TRACK_OVERFLOW));
}

static __declspec(noinline) void Walk(void* game, LONG64 tick, bool report)
{
    if (!game) { Reject(REJ_GAME_NULL); return; }
    unsigned char* g = (unsigned char*)game;
    if (!RootReadable(g + g_config.buildingsBeginOffset, sizeof(void*)) ||
        !RootReadable(g + g_config.buildingsEndOffset, sizeof(void*)))
    { Reject(REJ_VECTOR_SLOTS_UNREADABLE); return; }
    unsigned char** begin = *(unsigned char***)(g + g_config.buildingsBeginOffset);
    unsigned char** end = *(unsigned char***)(g + g_config.buildingsEndOffset);
    if (!begin || !end) { Reject(REJ_VECTOR_NULL); return; }
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
    if (b < a) { Reject(REJ_VECTOR_ORDER); return; }
    if (((b - a) % sizeof(void*)) != 0) { Reject(REJ_VECTOR_MISALIGNED); return; }
    unsigned long long count = (b - a) / sizeof(void*);
    if (count > g_config.countCap) { Reject(REJ_VECTOR_OVER_CAP); return; }
    if (count && !RootReadable(begin, (size_t)(b - a)))
    { Reject(REJ_VECTOR_ARRAY_UNREADABLE); return; }

    LONG64 type70 = 0, type71 = 0, type72 = 0, tracked = 0, unreadable = 0, details = 0;
    LONG64 currentOverOne = 0, everOverOne = 0;
    int staleCursor = 0;
    for (unsigned long long i = 0; i < count; ++i)
    {
        unsigned char* building = begin[i];
        if (!building) { Reject(REJ_BUILDING_NULL); ++unreadable; continue; }
        if (!StatsSampleRange(building + g_config.buildingTypeDescOffset, sizeof(void*)))
        { Reject(REJ_TYPEDESC_SLOT_UNREADABLE); ++unreadable; continue; }
        unsigned char* typeDesc = *(unsigned char**)(building + g_config.buildingTypeDescOffset);
        if (!typeDesc) { Reject(REJ_TYPEDESC_NULL); ++unreadable; continue; }
        if (!StatsSampleRange(typeDesc + g_config.typeDescTypeOffset, sizeof(int)))
        { Reject(REJ_TYPE_UNREADABLE); ++unreadable; continue; }
        int type = *(int*)(typeDesc + g_config.typeDescTypeOffset);
        if (type == (int)g_config.heatSubstationType) { ++type71; continue; }
        if (type == (int)g_config.heatSwitchType) { ++type72; continue; }
        if (type != (int)g_config.heatPlantType) continue;
        ++type70;

        float factor = 0.0f;
        bool factorValid = false;
        if (!StatsSampleRange(building + g_config.factorOffset, sizeof(float)))
            Reject(REJ_FACTOR_UNREADABLE);
        else
        {
            factor = *(float*)(building + g_config.factorOffset);
            if (!Finite(factor)) Reject(REJ_FACTOR_NONFINITE);
            else
            {
                factorValid = true;
                if (factor < 0.0f) Reject(REJ_FACTOR_NEGATIVE);
                if (factor > 1.0f) { Reject(REJ_FACTOR_ABOVE_ONE); ++currentOverOne; }
            }
        }

        int slot = g_trackIndex.find(building);
        if (slot < 0)
        {
            slot = TrackClaim(tick, staleCursor);
            if (slot < 0)
            {
                InterlockedIncrement64(&g_trackOverflow);
            }
            else
            {
                memset(&g_track[slot], 0, sizeof(g_track[slot]));
                g_track[slot].building = building;
                g_trackIndex.put(building, slot);
            }
        }
        if (slot >= 0)
        {
            HeatTrack* track = &g_track[slot];
            track->lastTick = tick;
            if (factorValid)
            {
                ++track->samples;
                if (!track->haveRange)
                {
                    track->minimum = track->maximum = factor;
                    track->haveRange = 1;
                }
                else
                {
                    if (factor < track->minimum) track->minimum = factor;
                    if (factor > track->maximum) track->maximum = factor;
                }
                if (factor > 0.0f) ++track->nonzero;
            }
            if (track->haveRange && track->maximum > 1.0f) ++everOverOne;
            ++tracked;
        }

        if (!report || details >= (LONG64)g_config.detailLineCap) continue;
        char definition[HEATPROBE_NAME_CAP];
        if (!ReadName(typeDesc + g_config.typeDescNameOffset, definition, sizeof(definition)))
        { Reject(REJ_DEFINITION_UNREADABLE); strcpy_s(definition, sizeof(definition), "?"); }
        int serial = -1;
        if (!StatsSampleRange(building + g_config.serializationIndexOffset, sizeof(int)))
            Reject(REJ_SERIAL_UNREADABLE);
        else serial = *(int*)(building + g_config.serializationIndexOffset);
        int workers = WorkerCount(building);
        int workersMax = -1;
        if (!StatsSampleRange(typeDesc + g_config.workersMaxOffset, sizeof(int)))
            Reject(REJ_WORKERS_MAX_UNREADABLE);
        else
        {
            workersMax = *(int*)(typeDesc + g_config.workersMaxOffset);
            if (workersMax < 0 || (unsigned)workersMax > g_config.workersCountCap)
                Reject(REJ_WORKERS_MAX_RANGE);
        }
        RecipeSet consumption, production;
        ReadRecipes(typeDesc, g_config.consumptionRecipesOffset, true, &consumption);
        ReadRecipes(typeDesc, g_config.productionRecipesOffset, false, &production);
        StorageResult storage;
        ReadStorage(building, &consumption, &storage);
        if (storage.fuelMatches == 0) Reject(REJ_FUEL_ZERO_MATCH);
        else if (storage.fuelMatches > 1) Reject(REJ_FUEL_MULTI_MATCH);

        HeatTrack* track = slot >= 0 ? &g_track[slot] : NULL;
        g_host->log(
            "stats HEATPROBE def=\"%s\" serial=%d ddc=%.6g ddc_min=%.6g ddc_max=%.6g "
            "ddc_nonzero=%lld/%lld ddc_gt1=%d workers=%d workers_max=%d "
            "cons=%s prod=%s storage_records=%d storage_entries=%d heat14_excluded=%d "
            "fuel_matches=%d stock=%s",
            definition, serial, factorValid ? factor : -999999.0f,
            track && track->haveRange ? track->minimum : -999999.0f,
            track && track->haveRange ? track->maximum : -999999.0f,
            track ? track->nonzero : 0, track ? track->samples : 0,
            factorValid && factor > 1.0f ? 1 : 0, workers, workersMax,
            consumption.text, production.text, storage.records, storage.entries,
            storage.heatRecordsExcluded, storage.fuelMatches, storage.text);
        ++details;
    }

    if (!report) return;
    g_host->log(
        "stats HEATPROBE summary tick=%lld buildings_walked=%llu type70=%lld type71=%lld type72=%lld "
        "tracked=%lld unreadable=%lld detail_lines=%lld detail_cap=%u ddc_gt1_now=%lld "
        "plants_ever_gt1=%lld track_overflow=%lld panel_hook_calls=%lld panel_type70=%lld",
        tick, count, type70, type71, type72, tracked, unreadable, details,
        g_config.detailLineCap, currentOverOne, everOverOne,
        InterlockedCompareExchange64(&g_trackOverflow, 0, 0),
        InterlockedCompareExchange64(&g_panelHookCalls, 0, 0),
        InterlockedCompareExchange64(&g_panelType70, 0, 0));
    LogRejects(tick);
}
} // namespace

bool HeatProbeInit(const TsmHost* host, const HeatProbeConfig* config)
{
    if (!host || !config) return false;
    g_host = host;
    g_config = *config;
    if (!g_config.countCap || g_config.countCap > 1048576) g_config.countCap = 100000;
    if (!g_config.reportEveryTicks) g_config.reportEveryTicks = 128;
    if (!g_config.detailLineCap || g_config.detailLineCap > 128) g_config.detailLineCap = 16;
    if (!g_config.workersCountCap || g_config.workersCountCap > 65536) g_config.workersCountCap = 4096;
    if (!g_config.recipeEntrySize) g_config.recipeEntrySize = 0x10;
    if (!g_config.recipeCountCap || g_config.recipeCountCap > 16) g_config.recipeCountCap = 16;
    if (!g_config.storageRecordStride) g_config.storageRecordStride = 0xE0;
    if (!g_config.storageEntryStride) g_config.storageEntryStride = 0x10;
    if (!g_config.storageRecordCap || g_config.storageRecordCap > 64) g_config.storageRecordCap = 16;
    if (!g_config.storageEntryCap || g_config.storageEntryCap > 256) g_config.storageEntryCap = 64;
    if (!g_config.storageTotalEntryCap || g_config.storageTotalEntryCap > 1024)
        g_config.storageTotalEntryCap = 128;
    if (g_config.recipeEntrySize < sizeof(void*) + sizeof(float) ||
        g_config.storageEntryStride < sizeof(void*) + sizeof(float) ||
        g_config.storageRecordStride < sizeof(void*) * 3 ||
        g_config.storageKindOffset > g_config.storageRecordStride - sizeof(int) ||
        g_config.storageCapacityOffset > g_config.storageRecordStride - sizeof(float))
        return false;
    InterlockedExchange(&g_disabled, 0);
    InterlockedExchange64(&g_lastReportTick, -1);
    InterlockedExchange64(&g_trackOverflow, 0);
    InterlockedExchange64(&g_panelHookCalls, 0);
    InterlockedExchange64(&g_panelType70, 0);
    g_panelSeenCount = 0;
    memset(g_panelSeen, 0, sizeof(g_panelSeen));
    g_trackIndex.clear();
    g_trackCount = 0;
    memset(g_track, 0, sizeof(g_track));
    for (int i = 0; i < REJ_COUNT; ++i) InterlockedExchange64(&g_reject[i], 0);
    return true;
}

__declspec(noinline) void HeatProbeObserve(void* game, long long tick)
{
    if (!g_config.enabled || !g_host || InterlockedCompareExchange(&g_disabled, 0, 0)) return;
    LONG64 last = InterlockedCompareExchange64(&g_lastReportTick, 0, 0);
    bool report = last < 0 || (unsigned long long)(tick - last) >= g_config.reportEveryTicks;
    if (report) InterlockedExchange64(&g_lastReportTick, tick);
    __try
    {
        Walk(game, tick, report);
    }
    __except (g_host->faultFilter("stats HEATPROBE building walk", GetExceptionInformation()))
    {
        InterlockedExchange(&g_disabled, 1);
        g_host->log("stats HEATPROBE disabled after a fault; collector and panels unaffected");
    }
}

static __declspec(noinline) void ObservePanelUnsafe(void* windowPointer)
{
    if (!windowPointer) { Reject(REJ_PANEL_WINDOW_NULL); return; }
    unsigned char* window = (unsigned char*)windowPointer;
    if (!StatsSampleRange(window + g_config.windowBuildingOffset, sizeof(void*)))
    { Reject(REJ_PANEL_SUBJECT_UNREADABLE); return; }
    unsigned char* building = *(unsigned char**)(window + g_config.windowBuildingOffset);
    if (!building) { Reject(REJ_PANEL_BUILDING_NULL); return; }
    if (!StatsSampleRange(building + g_config.buildingTypeDescOffset, sizeof(void*)))
    { Reject(REJ_PANEL_TYPEDESC_UNREADABLE); return; }
    unsigned char* typeDesc = *(unsigned char**)(building + g_config.buildingTypeDescOffset);
    if (!typeDesc || !StatsSampleRange(typeDesc + g_config.typeDescTypeOffset, sizeof(int)))
    { Reject(REJ_PANEL_TYPE_UNREADABLE); return; }
    int type = *(int*)(typeDesc + g_config.typeDescTypeOffset);
    if (type != (int)g_config.heatPlantType) return;
    InterlockedIncrement64(&g_panelType70);
    bool seen = false;
    for (int i = 0; i < g_panelSeenCount; ++i)
        if (g_panelSeen[i] == building) { seen = true; break; }
    if (!seen)
    {
        if (g_panelSeenCount >= HEATPROBE_PANEL_SEEN_CAP)
        { Reject(REJ_PANEL_TRACK_OVERFLOW); return; }
        g_panelSeen[g_panelSeenCount++] = building;
        char definition[HEATPROBE_NAME_CAP];
        if (!ReadName(typeDesc + g_config.typeDescNameOffset, definition, sizeof(definition)))
        { Reject(REJ_DEFINITION_UNREADABLE); strcpy_s(definition, sizeof(definition), "?"); }
        int serial = -1;
        if (!StatsSampleRange(building + g_config.serializationIndexOffset, sizeof(int)))
            Reject(REJ_SERIAL_UNREADABLE);
        else serial = *(int*)(building + g_config.serializationIndexOffset);
        g_host->log("stats HEATPROBE panel existing_hook=0x7D74D0 type=70 def=\"%s\" serial=%d",
                    definition, serial);
    }
}

__declspec(noinline) void HeatProbeObservePanel(void* windowPointer)
{
    if (!g_config.enabled || !g_host || InterlockedCompareExchange(&g_disabled, 0, 0)) return;
    InterlockedIncrement64(&g_panelHookCalls);
    __try
    {
        ObservePanelUnsafe(windowPointer);
    }
    __except (g_host->faultFilter("stats HEATPROBE panel observation", GetExceptionInformation()))
    {
        InterlockedExchange(&g_disabled, 1);
        g_host->log("stats HEATPROBE disabled after a panel-observation fault; vanilla panel unaffected");
    }
}
