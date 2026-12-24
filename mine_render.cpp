// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Extraction-family panel hook (slice M-1). Plotting, naming and tooltip copy
// are owned by stats_render; this file owns the hook, the subject gate and the
// window+0x250 growth contract. Cloned from storage_render.cpp - see
// MINE_STATS_RE.md sections 1 and 3 for the reverse-engineering evidence.
//
// TWO THINGS ARE DIFFERENT FROM THE OTHER THREE PANEL HOOKS.
//
// 1. HOOK COLLISION. exe+0x7C4190 is also the site the shipped `depletion`
//    plugin hooks, with the byte-identical expect signature. TsmHost's
//    installInlineHook is a memcmp gate, not a chain: whoever installs first
//    wins and the loser's memcmp fails with "prologue mismatch - wrong game
//    build", which is a lie about the cause. Plugin load order is alphabetical,
//    so `depletion` would always win and we would always get the misleading
//    line. `depletion` is not in this deployment, but the pre-check below costs
//    six lines and turns that into an actionable log line.
//
// 2. FAMILY GATE. 0x7C4190 is the EXTRACTION-family builder, not the mine
//    builder: primary type 7 (ore, gravel AND forestry) and primary type 0x5C
//    (water wells) both route here. M-1 draws for type 7 with an ore/gravel
//    deposit type only; forestry and water are gated out rather than drawn with
//    a model that was never validated for them.
//
// Collection is unaffected by anything in this file: it rides the dispatcher
// hook at exe+0x1523B0, which `depletion` does not touch.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <float.h>
#include <stddef.h>
#include <string.h>

#include "tsm_abi.h"
#include "stats_render.h"
#include "stats_perf.h"
#include "stats_sample_range.h"
#include "mine_history.h"
#include "mine_render.h"

#define B_TYPEDESC            0x318
#define T_BUILDING_TYPE       0x368
#define W_HIDDEN              0x01
#define W_BUILDING            0x240
#define W_BOTTOM              0x250

typedef void (*t_MinePanel)(void*, void*);

// Version-pinned prologue of the extraction-family panel builder exe+0x7C4190
// (build 2026-11-24, SHA-256 3EB4649C...). Same instruction layout as the storage
// and station builders; only the frame-size displacement in the trailing LEA
// differs. Overridable from [mine] panel_expect.
static const unsigned char kDefaultMineExpect[] = {
    0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41,
    0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
    0x48, 0x8D, 0xA8, 0xF8, 0xF4, 0xFF, 0xFF,
};

static const TsmHost* g_host;
static unsigned char* g_exeBase;
static MineRenderConfig g_config;
static unsigned char g_expect[32];
static unsigned g_expectLength;
static t_MinePanel g_originalMinePanel;
static volatile LONG g_configured;
static volatile LONG g_installed;
static volatile LONG g_renderEnabled;
static volatile LONG g_interactionConfigured;
static volatile LONG g_alreadyHooked;
static volatile LONG g_hookLogged;
static volatile LONG g_panelLogged;
static volatile LONG64 g_hookCalls;
static volatile LONG64 g_panelsDrawn;
static volatile LONG64 g_renderFaults;
static volatile LONG64 g_typeRejects;
static volatile LONG g_rejectMask;
static MineRenderBuilding g_buildingScratch;

static bool RejectMineHook(LONG bit, const char* reason)
{
    if ((InterlockedOr(&g_rejectMask, bit) & bit) == 0 && g_host && g_host->log)
        g_host->log("stats MINE hook_reject=%s", reason);
    return false;
}

static bool Readable(const void* pointer, size_t size)
{
    return pointer && g_host && g_host->readablePtr && g_host->readablePtr(pointer, size) != 0;
}

static bool FixedString(const char* text, size_t capacity)
{
    return text && memchr(text, 0, capacity) != NULL;
}

// The published snapshot is immutable by the time it reaches us, so validate it
// once before a single value is drawn: a malformed snapshot must fail the lane,
// never reach a text primitive.
static bool ValidateSnapshot(const MineRenderBuilding* building)
{
    if (building->logicalId <= 0 || building->generation < 0 ||
        building->dayCount < 0 || building->dayCount > MINE_HISTORY_RENDER_DAYS ||
        !_finite(building->maxRate) || building->maxRate < 0.0 ||
        !_finite(building->totalExtracted) || building->totalExtracted < 0.0 ||
        !_finite(building->lastRate) || building->lastRate < 0.0 ||
        !FixedString(building->displayId, sizeof(building->displayId)) ||
        !FixedString(building->definition, sizeof(building->definition)) ||
        !FixedString(building->resource, sizeof(building->resource)) ||
        !FixedString(building->epoch, sizeof(building->epoch)))
        return false;
    for (int day = 0; day < building->dayCount; ++day)
    {
        const MineRenderDay* value = &building->days[day];
        if (value->year < 0 || value->day < 0 || value->day >= 365 ||
            !FixedString(value->epoch, sizeof(value->epoch))) return false;
        if (value->extractedValid &&
            (!_finite(value->extracted) || value->extracted < 0.0)) return false;
    }
    return true;
}

// Keep the game loads in the callee of the local SEH guard. A window or
// building that went away is not a fault in the renderer.
static __declspec(noinline) bool ReadPanelSubject(unsigned char* window, unsigned char*& building, float& bottom)
{
    if (!StatsSampleRange(window, W_BOTTOM + sizeof(float)) || window[W_HIDDEN])
        return RejectMineHook(0x001, "window_subject_or_bottom");
    building = *(unsigned char**)(window + W_BUILDING);
    if (!StatsSampleRange(building, B_TYPEDESC + sizeof(void*)))
        return RejectMineHook(0x002, "building_or_typedesc");
    unsigned char* typeDesc = *(unsigned char**)(building + B_TYPEDESC);
    if (!StatsSampleRange(typeDesc, T_BUILDING_TYPE + sizeof(int)) ||
        !StatsSampleRange(typeDesc + g_config.depositTypeOffset, sizeof(int)))
        return RejectMineHook(0x004, "typedesc_fields");
    // FAMILY GATE: type 7 only (this builder also serves type 0x5C water wells),
    // and among type 7 only ore/gravel deposits (4 is forestry, 8/9 are water
    // sources, 10+ are mod deposits). Anything else draws nothing at all.
    if (g_config.mineType != 7 || *(int*)(typeDesc + T_BUILDING_TYPE) != 7)
    {
        InterlockedIncrement64(&g_typeRejects);
        return RejectMineHook(0x008, "primary_type_not_mine");
    }
    int depositType = *(int*)(typeDesc + g_config.depositTypeOffset);
    if (depositType < 0 || depositType > 31 ||
        ((g_config.depositMask & MINE_DEPOSIT_MASK_ORE_GRAVEL) & (1u << depositType)) == 0)
    {
        InterlockedIncrement64(&g_typeRejects);
        return RejectMineHook(0x010, "deposit_type_out_of_family");
    }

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
    bool found = MineHistoryCopyBuildingForPointer(building, &g_buildingScratch);
    if (found && !ValidateSnapshot(&g_buildingScratch))
        return RejectMineHook(0x020, "snapshot_validation");
    bool drawn = StatsRenderDrawMineHistory(game, window,
        found ? &g_buildingScratch : NULL,
        g_config.tooltipsEnabled ? 1 : 0,
        InterlockedCompareExchange(&g_interactionConfigured, 0, 0) ? 1 : 0,
        newBottom);
    return drawn ? true : RejectMineHook(0x040, "shared_draw_returned_false");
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
        _finite(newBottom) && newBottom >= originalBottom &&
        newBottom - originalBottom <= 1200.0f)
    {
        InterlockedIncrement64(&g_panelsDrawn);
        if (InterlockedCompareExchange(&g_panelLogged, 1, 0) == 0)
            g_host->log("stats mine extraction lane active thread=%ld", threadId);
        // A compact-only panel uses the native header, not extra content space.
        if (newBottom > originalBottom)
            *(volatile float*)(bytes + W_BOTTOM) = newBottom;
    }
    else
        RejectMineHook(0x100, "post_draw_bottom_validation");
}

static void MinePanelHook(void* game, void* window)
{
    g_originalMinePanel(game, window);
    InterlockedIncrement64(&g_hookCalls);
    if (InterlockedCompareExchange(&g_hookLogged, 1, 0) == 0)
        g_host->log("stats mine extraction-panel hook fired thread=%lu", GetCurrentThreadId());
    StatsRenderNoteWindowSubject("mine", window);
    if (!window || !InterlockedCompareExchange(&g_renderEnabled, 0, 0)) return;
    // A tripped collector canary means an offset stopped meaning what it meant.
    // Nothing may be drawn from data produced under that assumption.
    if (MineHistoryCanaryTripped()) return;
    if (!StatsRenderClaimRenderThread())
    {
        if ((InterlockedOr(&g_rejectMask, 0x080) & 0x080) == 0)
            g_host->log("stats MINE thread_reject current=%lu owner=%lu",
                        GetCurrentThreadId(), StatsRenderThreadId());
        RejectMineHook(0x080, "shared_render_thread_owner");
        return;
    }
    const auto start = StatsPerfNow();
    __try { DrawPanel(game, window); }
    __except (g_host->faultFilter("stats mine extraction lane", GetExceptionInformation()))
    {
        InterlockedIncrement64(&g_renderFaults);
        InterlockedExchange(&g_renderEnabled, 0);
        g_host->log("stats mine extraction lane disabled after a fault; vanilla UI remains active");
    }
    StatsPerfRender(start);
}

void MineRenderInit(const TsmHost* host, unsigned char* exeBase,
                    void* printLeftUnicode, const MineRenderConfig* config)
{
    g_host = host;
    g_exeBase = exeBase;
    g_originalMinePanel = NULL;
    memset(&g_config, 0, sizeof(g_config));
    if (config) g_config = *config;
    if (!g_config.panelRva) g_config.panelRva = 0x7C4190;
    if (!g_config.mineType) g_config.mineType = 7;
    if (!g_config.depositTypeOffset) g_config.depositTypeOffset = 0x370;
    if (!g_config.depositMask) g_config.depositMask = MINE_DEPOSIT_MASK_ORE_GRAVEL;
    g_expectLength = 0;
    if (config && config->expect && config->expectLength >= 14 &&
        config->expectLength <= sizeof(g_expect))
    {
        memcpy(g_expect, config->expect, config->expectLength);
        g_expectLength = config->expectLength;
    }
    if (!g_expectLength)
    {
        memcpy(g_expect, kDefaultMineExpect, sizeof(kDefaultMineExpect));
        g_expectLength = (unsigned)sizeof(kDefaultMineExpect);
    }
    g_config.expect = g_expect;
    g_config.expectLength = g_expectLength;
    InterlockedExchange(&g_configured,
                        g_config.hookEnabled && g_config.renderEnabled ? 1 : 0);
    InterlockedExchange(&g_installed, 0);
    InterlockedExchange(&g_renderEnabled,
                        g_config.renderEnabled && printLeftUnicode ? 1 : 0);
    InterlockedExchange(&g_interactionConfigured,
                        g_config.interactionEnabled ? 1 : 0);
    InterlockedExchange(&g_alreadyHooked, 0);
    InterlockedExchange(&g_hookLogged, 0);
    InterlockedExchange(&g_panelLogged, 0);
    InterlockedExchange64(&g_hookCalls, 0);
    InterlockedExchange64(&g_panelsDrawn, 0);
    InterlockedExchange64(&g_renderFaults, 0);
    InterlockedExchange64(&g_typeRejects, 0);
    InterlockedExchange(&g_rejectMask, 0);
    memset(&g_buildingScratch, 0, sizeof(g_buildingScratch));
    if (g_host)
        g_host->log("stats mine renderer configured=%ld render=%ld tooltips=%d interaction=%ld panel=exe+0x%X "
                    "type=%u deposit_mask=0x%X expect_bytes=%u",
                    InterlockedCompareExchange(&g_configured, 0, 0),
                    InterlockedCompareExchange(&g_renderEnabled, 0, 0),
                    g_config.tooltipsEnabled ? 1 : 0,
                    InterlockedCompareExchange(&g_interactionConfigured, 0, 0),
                    g_config.panelRva,
                    g_config.mineType, g_config.depositMask, g_expectLength);
}

// The six-line pre-check. TsmHost's installInlineHook writes a 14-byte absolute
// `jmp qword ptr [rip+0]` (FF 25 00 00 00 00 <addr64>) over the prologue, so a
// site another plugin already claimed starts with FF 25 rather than the builder's
// own 48 8B C4. Other hook libraries leave E9/EB (relative jmp) or 48 B8 (mov
// rax, imm64; jmp rax). Any of those means "already hooked", NOT "wrong build".
static bool LooksRedirected(const unsigned char* site)
{
    if (site[0] == 0xFF && site[1] == 0x25) return true;   // TsmHost / IAT-style thunk
    if (site[0] == 0xE9 || site[0] == 0xEB) return true;   // relative jmp
    if (site[0] == 0x48 && site[1] == 0xB8) return true;   // mov rax, imm64 (+ jmp rax)
    if (site[0] == 0x68) return true;                      // push imm32; ret
    return false;
}

bool MineRenderInstall(void)
{
    if (!InterlockedCompareExchange(&g_configured, 0, 0))
    {
        if (g_host) g_host->log("stats mine disabled by configuration - no hook installed");
        return false;
    }
    if (!g_host || !g_exeBase)
    {
        if (g_host) g_host->log("stats mine missing shared render API - no hook installed");
        InterlockedExchange(&g_renderEnabled, 0);
        return false;
    }
    unsigned char* target = g_exeBase + g_config.panelRva;
    if (!Readable(target, g_expectLength))
    {
        InterlockedExchange(&g_renderEnabled, 0);
        g_host->log("stats mine extraction-panel site exe+0x%X unreadable - no hook installed",
                    g_config.panelRva);
        return false;
    }
    if (memcmp(target, g_expect, g_expectLength) != 0)
    {
        InterlockedExchange(&g_renderEnabled, 0);
        if (LooksRedirected(target))
        {
            InterlockedExchange(&g_alreadyHooked, 1);
            g_host->log("stats mine extraction-panel hook refused - target exe+0x%X already "
                        "hooked by another plugin (likely 'depletion', which hooks the same "
                        "builder and loads first alphabetically). This is NOT a game-version "
                        "mismatch. Extraction COLLECTION is unaffected - it rides the "
                        "dispatcher hook, which depletion does not touch.",
                        g_config.panelRva);
        }
        else
            g_host->log("stats mine extraction-panel hook refused - prologue at exe+0x%X does "
                        "not match the pinned 2026-11-24 build signature; collection remains active",
                        g_config.panelRva);
        return false;
    }
    if (!g_host->installInlineHook(target, (void*)MinePanelHook,
                                   (void**)&g_originalMinePanel,
                                   g_expect, g_expectLength,
                                   "mine extraction panel"))
    {
        InterlockedExchange(&g_renderEnabled, 0);
        g_host->log("stats mine extraction-panel hook refused - collection remains active");
        return false;
    }
    InterlockedExchange(&g_installed, 1);
    g_host->log("stats mine extraction-panel hook installed exe+0x%X render=%ld",
                g_config.panelRva, InterlockedCompareExchange(&g_renderEnabled, 0, 0));
    return true;
}

MineRenderHealth MineRenderGetHealth(void)
{
    MineRenderHealth health = {};
    health.configured = (int)InterlockedCompareExchange(&g_configured, 0, 0);
    health.installed = (int)InterlockedCompareExchange(&g_installed, 0, 0);
    health.renderEnabled = (int)InterlockedCompareExchange(&g_renderEnabled, 0, 0);
    health.interactionEnabled = (int)InterlockedCompareExchange(&g_interactionConfigured, 0, 0);
    health.alreadyHooked = (int)InterlockedCompareExchange(&g_alreadyHooked, 0, 0);
    health.canaryTripped = MineHistoryCanaryTripped();
    health.renderThreadId = StatsRenderThreadId();
    health.hookCalls = (unsigned long long)InterlockedCompareExchange64(&g_hookCalls, 0, 0);
    health.panelsDrawn = (unsigned long long)InterlockedCompareExchange64(&g_panelsDrawn, 0, 0);
    health.renderFaults = (unsigned long long)InterlockedCompareExchange64(&g_renderFaults, 0, 0);
    health.typeRejects = (unsigned long long)InterlockedCompareExchange64(&g_typeRejects, 0, 0);
    return health;
}
