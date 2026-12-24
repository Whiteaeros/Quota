// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#include "water_probe.h"
#include "water_history.h" // the pinned rate offset
#include "tsm_abi.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <float.h>
#include <string.h>
#include "stats_sample_range.h"

#define W_BUILDING 0x240
#define DEFINITION_CAPACITY 256

namespace
{
static const TsmHost* g_host;
static WaterPanelProbeConfig g_config;
static volatile LONG g_enabled;
static volatile LONG g_faulted;
static volatile LONG g_renderThreadId;
static volatile LONG g_logged97;
static volatile LONG g_logged98;
static volatile LONG64 g_hookCalls;
static volatile LONG64 g_type97Panels;
static volatile LONG64 g_type98Panels;
static volatile LONG64 g_attributionMismatches;
static volatile LONG64 g_invalidRates;
static volatile LONG64 g_faults;
static void* g_nativeWater;
static void* g_nativeUsageWater;

static bool ReadName(const unsigned char* source, char* out)
{
    if (!StatsSampleRange(source, DEFINITION_CAPACITY)) return false;
    const char* end = (const char*)memchr(source, 0, DEFINITION_CAPACITY);
    if (!end || end == (const char*)source) return false;
    size_t length = (size_t)(end - (const char*)source);
    for (size_t index = 0; index < length; ++index)
    {
        unsigned char value = source[index];
        if (value < 32 || value == '"' || value == '\\') return false;
    }
    memcpy(out, source, length);
    out[length] = 0;
    return true;
}

static bool RecipeContains(unsigned char* typeDesc, unsigned offset, void* expected,
                           bool* valid)
{
    *valid = false;
    if (!expected || !g_config.recipeEntrySize || g_config.recipeEntrySize > 0x100 ||
        !StatsSampleRange(typeDesc + offset, sizeof(void*) * 2))
        return false;
    unsigned char* begin = *(unsigned char**)(typeDesc + offset);
    unsigned char* end = *(unsigned char**)(typeDesc + offset + sizeof(void*));
    ULONG_PTR first = (ULONG_PTR)begin;
    ULONG_PTR last = (ULONG_PTR)end;
    if (!begin && !end) { *valid = true; return false; }
    if (!begin || !end || last < first || (last - first) % g_config.recipeEntrySize != 0 ||
        (last - first) / g_config.recipeEntrySize > 16 ||
        (last != first && !StatsSampleRange(begin, (size_t)(last - first))))
        return false;
    *valid = true;
    for (unsigned char* entry = begin; entry != end; entry += g_config.recipeEntrySize)
        if (*(void**)entry == expected) return true;
    return false;
}
}

void WaterPanelProbeInit(const TsmHost* host, const WaterPanelProbeConfig* config)
{
    g_host = host;
    memset(&g_config, 0, sizeof(g_config));
    if (config) g_config = *config;
    InterlockedExchange(&g_enabled, config && config->enabled ? 1 : 0);
    InterlockedExchange(&g_faulted, 0);
    InterlockedExchange(&g_renderThreadId, 0);
    InterlockedExchange(&g_logged97, 0);
    InterlockedExchange(&g_logged98, 0);
    InterlockedExchange64(&g_hookCalls, 0);
    InterlockedExchange64(&g_type97Panels, 0);
    InterlockedExchange64(&g_type98Panels, 0);
    InterlockedExchange64(&g_attributionMismatches, 0);
    InterlockedExchange64(&g_invalidRates, 0);
    InterlockedExchange64(&g_faults, 0);
    g_nativeWater = NULL;
    g_nativeUsageWater = NULL;
}

void WaterPanelProbeSetNativeDescriptors(void* water, void* usageWater)
{
    if (!InterlockedCompareExchange(&g_enabled, 0, 0)) return;
    InterlockedExchangePointer(&g_nativeWater, water);
    InterlockedExchangePointer(&g_nativeUsageWater, usageWater);
}

static __declspec(noinline) void ObserveWindow(void* windowPointer)
{
    if (!InterlockedCompareExchange(&g_enabled, 0, 0) ||
        InterlockedCompareExchange(&g_faulted, 0, 0) || !windowPointer)
        return;
    InterlockedIncrement64(&g_hookCalls);
    LONG thread = (LONG)GetCurrentThreadId();
    LONG owner = InterlockedCompareExchange(&g_renderThreadId, thread, 0);
    if (owner && owner != thread) return;

    unsigned char* window = (unsigned char*)windowPointer;
    if (!StatsSampleRange(window + W_BUILDING, sizeof(void*))) return;
    unsigned char* building = *(unsigned char**)(window + W_BUILDING);
    if (!building || !StatsSampleRange(building + g_config.buildingTypeDescOffset, sizeof(void*))) return;
    unsigned char* typeDesc = *(unsigned char**)(building + g_config.buildingTypeDescOffset);
    if (!typeDesc || !StatsSampleRange(typeDesc + g_config.typeDescTypeOffset, sizeof(int))) return;
    int type = *(int*)(typeDesc + g_config.typeDescTypeOffset);
    if (type != 97 && type != 98) return;

    char descriptor[DEFINITION_CAPACITY] = {};
    char serialized[DEFINITION_CAPACITY] = {};
    // The building's own copy of the name is empty until the republic is first saved.
    bool identityValid =
        ReadName(typeDesc + g_config.typeDescNameOffset, descriptor) &&
        StatsSampleRange(building + g_config.buildingDefinitionOffset, 1) &&
        (!*(building + g_config.buildingDefinitionOffset) ||
         (ReadName(building + g_config.buildingDefinitionOffset, serialized) &&
          strcmp(descriptor, serialized) == 0));
    void* expectedDescriptor = type == 97
        ? InterlockedCompareExchangePointer(&g_nativeWater, NULL, NULL)
        : InterlockedCompareExchangePointer(&g_nativeUsageWater, NULL, NULL);
    bool inputValid = false;
    bool outputValid = false;
    bool recipeInput = RecipeContains(typeDesc, g_config.consumptionRecipesOffset,
                                      expectedDescriptor, &inputValid);
    bool recipeOutput = RecipeContains(typeDesc, g_config.productionRecipesOffset,
                                       expectedDescriptor, &outputValid);
    bool attributionValid = identityValid && inputValid && outputValid &&
                            (recipeInput || recipeOutput);
    if (!attributionValid) InterlockedIncrement64(&g_attributionMismatches);

    float rate = -1.0f;
    bool rateValid = StatsSampleRange(building + WATER_PROCESSING_RATE_OFFSET, sizeof(float));
    if (rateValid)
    {
        rate = *(float*)(building + WATER_PROCESSING_RATE_OFFSET);
        rateValid = _finite(rate) && rate >= 0.0f;
    }
    if (!rateValid) InterlockedIncrement64(&g_invalidRates);

    volatile LONG* logged = type == 97 ? &g_logged97 : &g_logged98;
    if (type == 97) InterlockedIncrement64(&g_type97Panels);
    else InterlockedIncrement64(&g_type98Panels);
    if (g_host && g_host->log && InterlockedCompareExchange(logged, 1, 0) == 0)
        g_host->log("stats WATER ordinary-panel hook fired type=%d definition=%s expected_resource=%s recipe_input=%d recipe_output=%d attribution=%s rate_m3_day=%.9g quality=unavailable",
                    type, identityValid ? descriptor : "unconfirmed",
                    type == 97 ? "water" : "usagewater", recipeInput ? 1 : 0,
                    recipeOutput ? 1 : 0,
                    attributionValid ? "pinned-native-descriptor-matched" : "unconfirmed",
                    rateValid ? rate : -1.0f);
}

__declspec(noinline) void WaterPanelProbeObserve(void* windowPointer)
{
    __try { ObserveWindow(windowPointer); }
    __except (EXCEPTION_EXECUTE_HANDLER) { WaterPanelProbeRecordFault(); }
}

void WaterPanelProbeRecordFault(void)
{
    InterlockedIncrement64(&g_faults);
    InterlockedExchange(&g_faulted, 1);
    if (g_host && g_host->log)
        g_host->log("stats WATER panel observation disabled after a fault; vanilla panel remains active");
}

void WaterPanelProbeGetHealth(WaterPanelProbeHealth* out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->enabled = InterlockedCompareExchange(&g_enabled, 0, 0);
    out->faulted = InterlockedCompareExchange(&g_faulted, 0, 0);
    out->renderThreadId = (unsigned long)InterlockedCompareExchange(&g_renderThreadId, 0, 0);
    out->hookCalls = (unsigned long long)InterlockedCompareExchange64(&g_hookCalls, 0, 0);
    out->type97Panels = (unsigned long long)InterlockedCompareExchange64(&g_type97Panels, 0, 0);
    out->type98Panels = (unsigned long long)InterlockedCompareExchange64(&g_type98Panels, 0, 0);
    out->attributionMismatches = (unsigned long long)InterlockedCompareExchange64(&g_attributionMismatches, 0, 0);
    out->invalidRates = (unsigned long long)InterlockedCompareExchange64(&g_invalidRates, 0, 0);
    out->faults = (unsigned long long)InterlockedCompareExchange64(&g_faults, 0, 0);
}
