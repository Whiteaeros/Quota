// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Warehouse panel hook. Plotting, naming, and date controls are owned by stats_render.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <float.h>
#include <stddef.h>
#include <string.h>

#include "tsm_abi.h"
#include "stats_render.h"
#include "stats_perf.h"
#include "stats_sample_range.h"
#include "storage_history.h"
#include "storage_render.h"

#define P_STORAGE_PANEL       0x753700
#define B_TYPEDESC            0x318
#define T_BUILDING_TYPE       0x368
#define T_BUILDING_SUBTYPE    0x36C
#define STORAGE_TYPE          5
#define VEHICLE_STORAGE       0x1D
#define W_HIDDEN              0x01
#define W_BUILDING            0x240
#define W_BOTTOM              0x250

typedef void (*t_StoragePanel)(void*, void*);

static const TsmHost* g_host;
static unsigned char* g_exeBase;
static t_StoragePanel g_originalStoragePanel;
static volatile LONG g_configured;
static volatile LONG g_installed;
static volatile LONG g_renderEnabled;
static volatile LONG g_interactionConfigured;
static volatile LONG g_hookLogged;
static volatile LONG g_panelLogged;
static volatile LONG64 g_hookCalls;
static volatile LONG64 g_panelsDrawn;
static volatile LONG64 g_renderFaults;
static StorageRenderBuilding g_buildingScratch;
static volatile LONG g_rejectMask;

static bool RejectStorageHook(LONG bit, const char* reason)
{
    if ((InterlockedOr(&g_rejectMask, bit) & bit) == 0 && g_host && g_host->log)
        g_host->log("stats STORAGE_SHARED hook_reject=%s", reason);
    return false;
}

static bool FixedString(const char* text, size_t capacity)
{
    return text && memchr(text, 0, capacity) != NULL;
}

static bool ValidateSnapshot(const StorageRenderBuilding* building)
{
    if (building->logicalId <= 0 || building->generation < 0 ||
        building->resourceCount < 0 || building->resourceCount > STORAGE_MAX_TOTAL_ENTRIES ||
        building->dayCount < 0 || building->dayCount > STORAGE_RENDER_DAYS ||
        !FixedString(building->displayId, sizeof(building->displayId)) ||
        !FixedString(building->definition, sizeof(building->definition)))
        return false;
    // The span ring is copied out of the same snapshot under the same seqlock and
    // is drawn by the same code path, so it is checked to the same standard as
    // the daily tail rather than trusted for being newer.
    if (building->spanCount < 0 || building->spanCount > STORAGE_RENDER_SPAN_FRAMES ||
        building->spanBucketWidth < 0)
        return false;
    for (int index = 0; index < building->spanCount; ++index)
    {
        const StorageSpanBucket* bucket = &building->span[index];
        if (bucket->bucket < 0 || bucket->observedDays < 0 ||
            bucket->year < 0 || bucket->day < 0 || bucket->day >= 365)
            return false;
        // Ascending and distinct: the renderer walks these in order and takes
        // the first and last as the drawn range, so an unsorted ring would draw
        // a polyline that runs backwards in time.
        if (index > 0 && bucket->bucket <= building->span[index - 1].bucket) return false;
        for (int resource = 0; resource < building->resourceCount; ++resource)
        {
            const StorageSpanValue* value = &bucket->values[resource];
            if (value->observations < 0 || value->observations > bucket->observedDays)
                return false;
            if (value->observations > 0 &&
                (!_finite(value->quantityTotal) || !_finite(value->capacityTotal) ||
                 value->quantityTotal < 0.0 || value->capacityTotal < 0.0))
                return false;
        }
    }
    for (int resource = 0; resource < building->resourceCount; ++resource)
        if (!FixedString(building->resources[resource].name,
                         sizeof(building->resources[resource].name)))
            return false;
    for (int day = 0; day < building->dayCount; ++day)
    {
        const StorageRenderDay* value = &building->days[day];
        if (value->year < 0 || value->day < 0 || value->day >= 365 ||
            !FixedString(value->epoch, sizeof(value->epoch)))
            return false;
        for (int resource = 0; resource < building->resourceCount; ++resource)
            if (value->values[resource].present &&
                (!_finite(value->values[resource].quantity) ||
                 !_finite(value->values[resource].capacity) ||
                 value->values[resource].quantity < 0.0 ||
                 value->values[resource].capacity < 0.0))
                return false;
    }
    return true;
}

// Keep the game loads in the callee of the local SEH guard. A window or
// building that went away is not a fault in the renderer.
static __declspec(noinline) bool ReadPanelSubject(unsigned char* window, unsigned char*& building, float& bottom)
{
    if (!StatsSampleRange(window, W_BOTTOM + sizeof(float)) || window[W_HIDDEN])
        return RejectStorageHook(0x001, "window_subject_or_bottom");
    building = *(unsigned char**)(window + W_BUILDING);
    if (!StatsSampleRange(building, B_TYPEDESC + sizeof(void*)))
        return RejectStorageHook(0x002, "building_or_typedesc");
    unsigned char* typeDesc = *(unsigned char**)(building + B_TYPEDESC);
    if (!StatsSampleRange(typeDesc, T_BUILDING_SUBTYPE + sizeof(int)) ||
        *(int*)(typeDesc + T_BUILDING_TYPE) != STORAGE_TYPE ||
        *(int*)(typeDesc + T_BUILDING_SUBTYPE) == VEHICLE_STORAGE)
        return RejectStorageHook(0x004, "type_or_subtype");
    bottom = *(float*)(window + W_BOTTOM);
    return true;
}

static __declspec(noinline) bool PanelSubject(unsigned char* window, unsigned char*& building, float& bottom)
{
    __try { return ReadPanelSubject(window, building, bottom); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool BuildAndDraw(void* game, unsigned char* window, unsigned char* building, float* newBottom)
{
    bool found = StorageHistoryCopyBuildingForPointer(building, &g_buildingScratch);
    if (found && !ValidateSnapshot(&g_buildingScratch))
        return RejectStorageHook(0x008, "snapshot_validation");
    bool drawn = StatsRenderDrawStorageHistory(game, window,
        found ? &g_buildingScratch : NULL,
        InterlockedCompareExchange(&g_interactionConfigured, 0, 0) ? 1 : 0, newBottom);
    return drawn ? true : RejectStorageHook(0x010, "shared_draw_returned_false");
}

// Keep the first load and the final write in the SEH-protected call, not in
// the hook's own frame where an optimizer can move a load before __try.
static __declspec(noinline) void DrawPanel(void* game, void* window)
{
    LONG threadId = (LONG)GetCurrentThreadId();
    float newBottom = 0.0f;
    unsigned char* bytes = (unsigned char*)window;
    unsigned char* building;
    float originalBottom;
    if (!PanelSubject(bytes, building, originalBottom)) return;
    if (BuildAndDraw(game, bytes, building, &newBottom) &&
        _finite(originalBottom) &&
        _finite(newBottom) && newBottom > originalBottom &&
        newBottom - originalBottom <= 1200.0f)
    {
        InterlockedIncrement64(&g_panelsDrawn);
        if (InterlockedCompareExchange(&g_panelLogged, 1, 0) == 0)
            g_host->log("stats storage shared chart active thread=%ld", threadId);
        *(volatile float*)(bytes + W_BOTTOM) = newBottom;
    }
    else
        RejectStorageHook(0x040, "post_draw_bottom_validation");
}

static void StoragePanelHook(void* game, void* window)
{
    g_originalStoragePanel(game, window);
    InterlockedIncrement64(&g_hookCalls);
    if (InterlockedCompareExchange(&g_hookLogged, 1, 0) == 0)
        g_host->log("stats storage ordinary-panel hook fired thread=%lu", GetCurrentThreadId());
    // Routing evidence: which building the game actually handed this builder.
    // See StatsRenderNoteWindowSubject - it is how "the warehouse window will not
    // open" gets separated from "the warehouse is drawn by a builder we do not hook".
    StatsRenderNoteWindowSubject("storage", window);
    if (!window || !InterlockedCompareExchange(&g_renderEnabled, 0, 0)) return;
    if (!StatsRenderClaimRenderThread())
    {
        if ((InterlockedOr(&g_rejectMask, 0x020) & 0x020) == 0)
            g_host->log("stats STORAGE_SHARED thread_reject current=%lu owner=%lu",
                        GetCurrentThreadId(), StatsRenderThreadId());
        RejectStorageHook(0x020, "shared_render_thread_owner");
        return;
    }
    const auto start = StatsPerfNow();
    __try { DrawPanel(game, window); }
    __except (g_host->faultFilter("stats storage shared chart", GetExceptionInformation()))
    {
        InterlockedIncrement64(&g_renderFaults);
        InterlockedExchange(&g_renderEnabled, 0);
        g_host->log("stats storage shared chart disabled after a fault; vanilla UI remains active");
    }
    StatsPerfRender(start);
}

void StorageRenderInit(const TsmHost* host, unsigned char* exeBase,
                       void* printLeftUnicode, int hookEnabled,
                       int renderEnabled, int interactionEnabled)
{
    g_host = host;
    g_exeBase = exeBase;
    g_originalStoragePanel = NULL;
    InterlockedExchange(&g_configured, hookEnabled && renderEnabled ? 1 : 0);
    InterlockedExchange(&g_installed, 0);
    InterlockedExchange(&g_renderEnabled, renderEnabled && printLeftUnicode ? 1 : 0);
    InterlockedExchange(&g_interactionConfigured, interactionEnabled ? 1 : 0);
    InterlockedExchange(&g_hookLogged, 0);
    InterlockedExchange(&g_panelLogged, 0);
    InterlockedExchange64(&g_hookCalls, 0);
    InterlockedExchange64(&g_panelsDrawn, 0);
    InterlockedExchange64(&g_renderFaults, 0);
    InterlockedExchange(&g_rejectMask, 0);
    memset(&g_buildingScratch, 0, sizeof(g_buildingScratch));
    if (g_host)
        g_host->log("stats storage shared renderer configured=%d render=%d interaction=%d",
                    hookEnabled && renderEnabled ? 1 : 0, renderEnabled ? 1 : 0,
                    interactionEnabled ? 1 : 0);
}

bool StorageRenderInstall(void)
{
    if (!InterlockedCompareExchange(&g_configured, 0, 0))
    {
        if (g_host) g_host->log("stats storage disabled by configuration - no hook installed");
        return false;
    }
    if (!g_host || !g_exeBase)
    {
        if (g_host) g_host->log("stats storage missing shared render API - no hook installed");
        InterlockedExchange(&g_renderEnabled, 0);
        return false;
    }
    static const unsigned char signature[] = {
        0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41,
        0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
        0x48, 0x8D, 0xA8, 0x48, 0xF7, 0xFF, 0xFF,
    };
    if (!g_host->installInlineHook(g_exeBase + P_STORAGE_PANEL,
                                   (void*)StoragePanelHook,
                                   (void**)&g_originalStoragePanel,
                                   signature, sizeof(signature),
                                   "ordinary storage panel"))
    {
        InterlockedExchange(&g_renderEnabled, 0);
        g_host->log("stats storage ordinary-panel hook refused - collection remains active");
        return false;
    }
    InterlockedExchange(&g_installed, 1);
    g_host->log("stats storage ordinary-panel hook installed exe+0x%X shared_render=%ld interaction=%ld",
                P_STORAGE_PANEL, InterlockedCompareExchange(&g_renderEnabled, 0, 0),
                InterlockedCompareExchange(&g_interactionConfigured, 0, 0));
    return true;
}

StorageRenderHealth StorageRenderGetHealth(void)
{
    StorageRenderHealth health = {};
    health.configured = (int)InterlockedCompareExchange(&g_configured, 0, 0);
    health.installed = (int)InterlockedCompareExchange(&g_installed, 0, 0);
    health.renderEnabled = (int)InterlockedCompareExchange(&g_renderEnabled, 0, 0);
    health.interactionEnabled = InterlockedCompareExchange(&g_interactionConfigured, 0, 0)
        && StatsRenderInteractionState() > 0 ? 1 : 0;
    health.graphEnabled = StatsRenderGraphState();
    health.renderThreadId = StatsRenderThreadId();
    health.hookCalls = (unsigned long long)InterlockedCompareExchange64(&g_hookCalls, 0, 0);
    health.panelsDrawn = (unsigned long long)InterlockedCompareExchange64(&g_panelsDrawn, 0, 0);
    health.renderFaults = (unsigned long long)InterlockedCompareExchange64(&g_renderFaults, 0, 0);
    health.interactionFaults = InterlockedCompareExchange(&g_interactionConfigured, 0, 0) &&
        StatsRenderInteractionState() < 0 ? 1 : 0;
    health.graphFaults = StatsRenderGraphState() < 0 ? 1 : 0;
    return health;
}
