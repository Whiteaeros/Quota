// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Passenger-station panel hook. Plotting, naming and date controls are owned by
// stats_render. Cloned from storage_render.cpp; see STATION_PANEL_RE.md for the
// station-specific reverse-engineering evidence (builder RVA, type code, ABI).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <float.h>
#include <stddef.h>
#include <string.h>

#include "tsm_abi.h"
#include "stats_render.h"
#include "stats_perf.h"
#include "stats_sample_range.h"
#include "station_history.h"
#include "station_render.h"

#define P_STATION_PANEL       0x80A180
#define B_TYPEDESC            0x318
#define T_BUILDING_TYPE       0x368
#define T_BUILDING_SUBTYPE    0x36C
#define STATION_TYPE          1
#define W_HIDDEN              0x01
#define W_BUILDING            0x240
#define W_BOTTOM              0x250

typedef void (*t_StationPanel)(void*, void*);

static const TsmHost* g_host;
static unsigned char* g_exeBase;
static t_StationPanel g_originalStationPanel;
static volatile LONG g_configured;
static volatile LONG g_installed;
static volatile LONG g_renderEnabled;
static volatile LONG g_interactionConfigured;
static volatile LONG g_hookLogged;
static volatile LONG g_panelLogged;
static volatile LONG g_countsLogged;
static volatile LONG64 g_hookCalls;
static volatile LONG64 g_panelsDrawn;
static volatile LONG64 g_renderFaults;
static StorageRenderBuilding g_buildingScratch;
static volatile LONG g_rejectMask;

static bool RejectStationHook(LONG bit, const char* reason)
{
    if ((InterlockedOr(&g_rejectMask, bit) & bit) == 0 && g_host && g_host->log)
        g_host->log("stats STATION hook_reject=%s", reason);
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
    // Same checks the warehouse panel applies to the same ring on the same type.
    // The station snapshot has carried these fields since the storage commit;
    // this lane only starts reading them now, so this is where they start being
    // validated rather than trusted.
    if (building->spanCount < 0 || building->spanCount > STORAGE_RENDER_SPAN_FRAMES ||
        building->spanBucketWidth < 0)
        return false;
    for (int index = 0; index < building->spanCount; ++index)
    {
        const StorageSpanBucket* bucket = &building->span[index];
        if (bucket->bucket < 0 || bucket->observedDays < 0 ||
            bucket->year < 0 || bucket->day < 0 || bucket->day >= 365)
            return false;
        // Ascending and distinct - the renderer takes the first and last as the
        // drawn range, so an unsorted ring draws a polyline running backwards.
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

// One-shot validation log: classify the live waiting crowd and print our four
// numbers so the owner can compare them to the panel's own printed counts.
static void LogWaitingCounts(unsigned char* building, const char* displayId)
{
    if (InterlockedCompareExchange(&g_countsLogged, 1, 0) != 0 || !g_host || !g_host->log)
        return;
    int total = 0;
    int counts[STATION_CATEGORY_COUNT] = { 0, 0, 0, 0 };
    int overCap = 0;
    if (StationHistoryProbeCounts(building, &total, counts, &overCap))
        g_host->log("stats STATION counts total=%d workers=%d passengers=%d students=%d "
                    "tourists=%d over_cap=%d id=%s",
                    total, counts[STATION_CAT_WORKERS], counts[STATION_CAT_PASSENGERS],
                    counts[STATION_CAT_STUDENTS], counts[STATION_CAT_TOURISTS], overCap,
                    displayId ? displayId : "?");
    else
        g_host->log("stats STATION counts probe unavailable id=%s", displayId ? displayId : "?");
}

// Keep the game loads in the callee of the local SEH guard. A window or
// building that went away is not a fault in the renderer.
static __declspec(noinline) bool ReadPanelSubject(unsigned char* window, unsigned char*& building, float& bottom)
{
    if (!StatsSampleRange(window, W_BOTTOM + sizeof(float)) || window[W_HIDDEN])
        return RejectStationHook(0x001, "window_subject_or_bottom");
    building = *(unsigned char**)(window + W_BUILDING);
    if (!StatsSampleRange(building, B_TYPEDESC + sizeof(void*)))
        return RejectStationHook(0x002, "building_or_typedesc");
    unsigned char* typeDesc = *(unsigned char**)(building + B_TYPEDESC);
    if (!StatsSampleRange(typeDesc, T_BUILDING_SUBTYPE + sizeof(int)) ||
        *(int*)(typeDesc + T_BUILDING_TYPE) != STATION_TYPE)
        return RejectStationHook(0x004, "type");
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
    bool found = StationHistoryCopyBuildingForPointer(building, &g_buildingScratch);
    if (found && !ValidateSnapshot(&g_buildingScratch))
        return RejectStationHook(0x008, "snapshot_validation");
    LogWaitingCounts(building, found ? g_buildingScratch.displayId : NULL);
    bool drawn = StatsRenderDrawStationHistory(game, window,
        found ? &g_buildingScratch : NULL,
        InterlockedCompareExchange(&g_interactionConfigured, 0, 0) ? 1 : 0, newBottom);
    return drawn ? true : RejectStationHook(0x010, "shared_draw_returned_false");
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
        newBottom - originalBottom <= STATS_STATION_MAX_GROW)
    {
        InterlockedIncrement64(&g_panelsDrawn);
        if (InterlockedCompareExchange(&g_panelLogged, 1, 0) == 0)
            g_host->log("stats station shared chart active thread=%ld", threadId);
        *(volatile float*)(bytes + W_BOTTOM) = newBottom;
    }
    else
        RejectStationHook(0x040, "post_draw_bottom_validation");
}

static void StationPanelHook(void* game, void* window)
{
    g_originalStationPanel(game, window);
    InterlockedIncrement64(&g_hookCalls);
    if (InterlockedCompareExchange(&g_hookLogged, 1, 0) == 0)
        g_host->log("stats station passenger-panel hook fired thread=%lu", GetCurrentThreadId());
    StatsRenderNoteWindowSubject("station", window);
    if (!window || !InterlockedCompareExchange(&g_renderEnabled, 0, 0)) return;
    if (!StatsRenderClaimRenderThread())
    {
        if ((InterlockedOr(&g_rejectMask, 0x020) & 0x020) == 0)
            g_host->log("stats STATION thread_reject current=%lu owner=%lu",
                        GetCurrentThreadId(), StatsRenderThreadId());
        RejectStationHook(0x020, "shared_render_thread_owner");
        return;
    }
    const auto start = StatsPerfNow();
    __try { DrawPanel(game, window); }
    __except (g_host->faultFilter("stats station shared chart", GetExceptionInformation()))
    {
        InterlockedIncrement64(&g_renderFaults);
        InterlockedExchange(&g_renderEnabled, 0);
        g_host->log("stats station shared chart disabled after a fault; vanilla UI remains active");
    }
    StatsPerfRender(start);
}

void StationRenderInit(const TsmHost* host, unsigned char* exeBase,
                       void* printLeftUnicode, int hookEnabled,
                       int renderEnabled, int interactionEnabled)
{
    g_host = host;
    g_exeBase = exeBase;
    g_originalStationPanel = NULL;
    InterlockedExchange(&g_configured, hookEnabled && renderEnabled ? 1 : 0);
    InterlockedExchange(&g_installed, 0);
    InterlockedExchange(&g_renderEnabled, renderEnabled && printLeftUnicode ? 1 : 0);
    InterlockedExchange(&g_interactionConfigured, interactionEnabled ? 1 : 0);
    InterlockedExchange(&g_hookLogged, 0);
    InterlockedExchange(&g_panelLogged, 0);
    InterlockedExchange(&g_countsLogged, 0);
    InterlockedExchange64(&g_hookCalls, 0);
    InterlockedExchange64(&g_panelsDrawn, 0);
    InterlockedExchange64(&g_renderFaults, 0);
    InterlockedExchange(&g_rejectMask, 0);
    memset(&g_buildingScratch, 0, sizeof(g_buildingScratch));
    if (g_host)
        g_host->log("stats station shared renderer configured=%d render=%d interaction=%d",
                    hookEnabled && renderEnabled ? 1 : 0, renderEnabled ? 1 : 0,
                    interactionEnabled ? 1 : 0);
}

bool StationRenderInstall(void)
{
    if (!InterlockedCompareExchange(&g_configured, 0, 0))
    {
        if (g_host) g_host->log("stats station disabled by configuration - no hook installed");
        return false;
    }
    if (!g_host || !g_exeBase)
    {
        if (g_host) g_host->log("stats station missing shared render API - no hook installed");
        InterlockedExchange(&g_renderEnabled, 0);
        return false;
    }
    // Prologue of the passenger-station panel builder exe+0x80A180 (build 2026-11-24,
    // SHA-256 3EB4649C...). Same instruction layout as the storage builder; the
    // only difference is the frame-size displacement in the trailing LEA.
    static const unsigned char signature[] = {
        0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41,
        0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
        0x48, 0x8D, 0xA8, 0xA8, 0xF4, 0xFF, 0xFF,
    };
    if (!g_host->installInlineHook(g_exeBase + P_STATION_PANEL,
                                   (void*)StationPanelHook,
                                   (void**)&g_originalStationPanel,
                                   signature, sizeof(signature),
                                   "passenger station panel"))
    {
        InterlockedExchange(&g_renderEnabled, 0);
        g_host->log("stats station passenger-panel hook refused - collection remains active");
        return false;
    }
    InterlockedExchange(&g_installed, 1);
    g_host->log("stats station passenger-panel hook installed exe+0x%X shared_render=%ld interaction=%ld",
                P_STATION_PANEL, InterlockedCompareExchange(&g_renderEnabled, 0, 0),
                InterlockedCompareExchange(&g_interactionConfigured, 0, 0));
    return true;
}

StationRenderHealth StationRenderGetHealth(void)
{
    StationRenderHealth health = {};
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
