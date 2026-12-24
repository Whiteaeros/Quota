// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Read-only type-70 R15/accepted-summary attribution probe. Diagnostic only:
// no product history, no rendering, no game writes, and no hook installation.
#include "heat_transaction_probe.h"
#include "tsm_abi.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

namespace
{
static const TsmHost* g_host = NULL;
static HeatTransactionProbeConfig g_config = {};
static volatile LONG g_disabled = 0;
static volatile LONG g_hookInstalled = 0;
static DWORD g_dispatchThread = 0; // sim-thread owned between Begin/End
static void* g_dispatchGame = NULL;
static long long g_dispatchTick = 0;
static volatile LONG g_dispatchActive = 0;
#define HEATTX_BUILDING_SNAPSHOT_CAP 8192
static void* g_buildingSnapshot[HEATTX_BUILDING_SNAPSHOT_CAP];
static unsigned long long g_buildingsCount = 0;
static long long g_lastReportTick = -1;

#define HEATTX_DETAIL_CAP 16
#define HEATTX_TEXT_CAP 4096
struct Detail
{
    long long tick;
    int callsite;
    int serial;
    int records;
    int expectedPositive;
    int expectedNegative;
    char definition[64];
    char summary[HEATTX_TEXT_CAP];
};
static Detail g_detail[HEATTX_DETAIL_CAP];
static int g_detailCount = 0;

enum RejectReason
{
    REJ_HOOK_UNAVAILABLE,
    REJ_BEGIN_REENTRY,
    REJ_BEGIN_GAME_NULL,
    REJ_BEGIN_GAME_UNREADABLE,
    REJ_REGISTRY_SLOTS_UNREADABLE,
    REJ_REGISTRY_NULL,
    REJ_REGISTRY_ORDER,
    REJ_REGISTRY_MISALIGNED,
    REJ_REGISTRY_OVER_CAP,
    REJ_REGISTRY_ARRAY_UNREADABLE,
    REJ_OBSERVE_INACTIVE,
    REJ_THREAD_MISMATCH,
    REJ_GAME_NULL,
    REJ_GAME_UNREADABLE,
    REJ_GAME_MISMATCH,
    REJ_CALLSITE_INVALID,
    REJ_BUILDING_NULL,
    REJ_R15_NOT_REGISTERED,
    REJ_TYPEDESC_SLOT_UNREADABLE,
    REJ_TYPEDESC_NULL,
    REJ_TYPE_UNREADABLE,
    REJ_SUMMARY_NULL,
    REJ_SUMMARY_SLOTS_UNREADABLE,
    REJ_SUMMARY_NULL_MISMATCH,
    REJ_SUMMARY_ORDER,
    REJ_SUMMARY_MISALIGNED,
    REJ_SUMMARY_OVER_CAP,
    REJ_SUMMARY_CAPACITY_MISALIGNED,
    REJ_SUMMARY_CAPACITY_OVER_CAP,
    REJ_SUMMARY_ARRAY_UNREADABLE,
    REJ_RECORD_AMOUNT_NONFINITE,
    REJ_RECORD_RESOURCE_NULL,
    REJ_RECORD_RESOURCE_UNREADABLE,
    REJ_RECORD_NAME_UNREADABLE,
    REJ_SUMMARY_TEXT_TRUNCATED,
    REJ_DEFINITION_UNREADABLE,
    REJ_SERIAL_UNREADABLE,
    REJ_END_INACTIVE,
    REJ_END_THREAD_MISMATCH,
    REJ_FAULT,
    REJ_COUNT
};
static volatile LONG64 g_reject[REJ_COUNT];
static const char* const kRejectName[REJ_COUNT] = {
    "hook_unavailable", "begin_reentry", "begin_game_null", "begin_game_unreadable",
    "registry_slots_unreadable", "registry_null", "registry_order", "registry_misaligned",
    "registry_over_cap", "registry_array_unreadable", "observe_inactive", "thread_mismatch",
    "game_null", "game_unreadable", "game_mismatch", "callsite_invalid", "building_null",
    "r15_not_registered", "typedesc_slot_unreadable",
    "typedesc_null", "type_unreadable", "summary_null", "summary_slots_unreadable",
    "summary_null_mismatch", "summary_order", "summary_misaligned", "summary_over_cap",
    "summary_capacity_misaligned", "summary_capacity_over_cap", "summary_array_unreadable",
    "record_amount_nonfinite", "record_resource_null",
    "record_resource_unreadable", "record_name_unreadable", "summary_text_truncated",
    "definition_unreadable",
    "serial_unreadable", "end_inactive", "end_thread_mismatch", "fault"
};

static volatile LONG64 g_dispatches = 0;
static volatile LONG64 g_applyCalls = 0;
static volatile LONG64 g_r15Valid = 0;
static volatile LONG64 g_nonType70Calls = 0;
static volatile LONG64 g_type70Calls = 0;
static volatile LONG64 g_callsite1 = 0;
static volatile LONG64 g_callsite2 = 0;
static volatile LONG64 g_completeSummaries = 0;
static volatile LONG64 g_records = 0;
static volatile LONG64 g_expectedPositiveRecords = 0;
static volatile LONG64 g_expectedNegativeRecords = 0;
static volatile LONG64 g_callsWithoutExpectedPositive = 0;
static volatile LONG64 g_callsWithoutExpectedNegative = 0;
static volatile LONG64 g_detailOverflow = 0;
static double g_expectedPositiveQuantity = 0.0; // sim-thread only
static double g_expectedNegativeQuantity = 0.0;

static bool Readable(const void* pointer, size_t size)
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
    if (!source || capacity < 2 || !Readable(source, capacity)) return false;
    size_t i = 0;
    for (; i + 1 < capacity; ++i)
    {
        char c = (char)source[i];
        if (!c) break;
        if ((unsigned char)c < 32 || (unsigned char)c > 126)
        { output[0] = 0; return false; }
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
    int result = _vsnprintf_s(output + used, capacity - used, _TRUNCATE, format, args);
    va_end(args);
    return result >= 0;
}

static void Reject(RejectReason reason)
{
    InterlockedIncrement64(&g_reject[reason]);
}

static void Fail(RejectReason reason, int callsite = 0, void* game = NULL,
                 void* building = NULL, void* summary = NULL)
{
    Reject(reason);
    InterlockedExchange(&g_dispatchActive, 0);
    if (InterlockedExchange(&g_disabled, 1) == 0 && g_host)
        g_host->log("stats HEATTXPROBE disabled canary=%s tick=%lld callsite=%d "
                    "thread=%lu expected_thread=%lu game=%p expected_game=%p building=%p summary=%p; "
                    "transaction shadow and vanilla game unaffected",
                    kRejectName[reason], g_dispatchTick, callsite,
                    (unsigned long)GetCurrentThreadId(), (unsigned long)g_dispatchThread,
                    game, g_dispatchGame, building, summary);
}

static LONG64 Counter(volatile LONG64* value)
{
    return InterlockedCompareExchange64(value, 0, 0);
}

static void LogRejects(long long tick)
{
    g_host->log(
        "stats HEATTXPROBE rejects tick=%lld hook=%lld begin_reentry=%lld begin_game_null=%lld "
        "begin_game_read=%lld registry_slots=%lld registry_null=%lld registry_order=%lld "
        "registry_align=%lld registry_cap=%lld registry_array=%lld inactive=%lld thread=%lld "
        "game_null=%lld game_read=%lld game_mismatch=%lld callsite=%lld building_null=%lld "
        "r15_not_registered=%lld typedesc_slot=%lld typedesc_null=%lld type_read=%lld",
        tick, Counter(&g_reject[REJ_HOOK_UNAVAILABLE]), Counter(&g_reject[REJ_BEGIN_REENTRY]),
        Counter(&g_reject[REJ_BEGIN_GAME_NULL]), Counter(&g_reject[REJ_BEGIN_GAME_UNREADABLE]),
        Counter(&g_reject[REJ_REGISTRY_SLOTS_UNREADABLE]), Counter(&g_reject[REJ_REGISTRY_NULL]),
        Counter(&g_reject[REJ_REGISTRY_ORDER]), Counter(&g_reject[REJ_REGISTRY_MISALIGNED]),
        Counter(&g_reject[REJ_REGISTRY_OVER_CAP]), Counter(&g_reject[REJ_REGISTRY_ARRAY_UNREADABLE]),
        Counter(&g_reject[REJ_OBSERVE_INACTIVE]), Counter(&g_reject[REJ_THREAD_MISMATCH]),
        Counter(&g_reject[REJ_GAME_NULL]), Counter(&g_reject[REJ_GAME_UNREADABLE]),
        Counter(&g_reject[REJ_GAME_MISMATCH]), Counter(&g_reject[REJ_CALLSITE_INVALID]),
        Counter(&g_reject[REJ_BUILDING_NULL]), Counter(&g_reject[REJ_R15_NOT_REGISTERED]),
        Counter(&g_reject[REJ_TYPEDESC_SLOT_UNREADABLE]),
        Counter(&g_reject[REJ_TYPEDESC_NULL]), Counter(&g_reject[REJ_TYPE_UNREADABLE]));
    g_host->log(
        "stats HEATTXPROBE rejects_summary tick=%lld summary_null=%lld slots=%lld null_mismatch=%lld "
        "order=%lld align=%lld cap=%lld capacity_align=%lld capacity_cap=%lld array=%lld "
        "amount=%lld resource_null=%lld resource_read=%lld "
        "resource_name=%lld text_truncated=%lld definition=%lld serial=%lld end_inactive=%lld "
        "end_thread=%lld fault=%lld",
        tick, Counter(&g_reject[REJ_SUMMARY_NULL]), Counter(&g_reject[REJ_SUMMARY_SLOTS_UNREADABLE]),
        Counter(&g_reject[REJ_SUMMARY_NULL_MISMATCH]), Counter(&g_reject[REJ_SUMMARY_ORDER]),
        Counter(&g_reject[REJ_SUMMARY_MISALIGNED]), Counter(&g_reject[REJ_SUMMARY_OVER_CAP]),
        Counter(&g_reject[REJ_SUMMARY_CAPACITY_MISALIGNED]),
        Counter(&g_reject[REJ_SUMMARY_CAPACITY_OVER_CAP]),
        Counter(&g_reject[REJ_SUMMARY_ARRAY_UNREADABLE]),
        Counter(&g_reject[REJ_RECORD_AMOUNT_NONFINITE]),
        Counter(&g_reject[REJ_RECORD_RESOURCE_NULL]),
        Counter(&g_reject[REJ_RECORD_RESOURCE_UNREADABLE]),
        Counter(&g_reject[REJ_RECORD_NAME_UNREADABLE]),
        Counter(&g_reject[REJ_SUMMARY_TEXT_TRUNCATED]),
        Counter(&g_reject[REJ_DEFINITION_UNREADABLE]), Counter(&g_reject[REJ_SERIAL_UNREADABLE]),
        Counter(&g_reject[REJ_END_INACTIVE]), Counter(&g_reject[REJ_END_THREAD_MISMATCH]),
        Counter(&g_reject[REJ_FAULT]));
}

static void ObserveGuarded(void* gamePointer, void* summaryPointer,
                           void* buildingPointer, int callsite)
{
#define FAIL_CALL(reason) do { Fail((reason), callsite, gamePointer, buildingPointer, summaryPointer); return; } while (0)
    if (!InterlockedCompareExchange(&g_dispatchActive, 0, 0)) FAIL_CALL(REJ_OBSERVE_INACTIVE);
    if (GetCurrentThreadId() != g_dispatchThread) FAIL_CALL(REJ_THREAD_MISMATCH);
    if (!gamePointer) FAIL_CALL(REJ_GAME_NULL);
    if (!Readable(gamePointer, 1)) FAIL_CALL(REJ_GAME_UNREADABLE);
    if (gamePointer != g_dispatchGame) FAIL_CALL(REJ_GAME_MISMATCH);
    if (callsite != 1 && callsite != 2) FAIL_CALL(REJ_CALLSITE_INVALID);
    if (!buildingPointer) FAIL_CALL(REJ_BUILDING_NULL);
    bool registered = false;
    for (unsigned long long i = 0; i < g_buildingsCount; ++i)
        if (g_buildingSnapshot[i] == buildingPointer) { registered = true; break; }
    if (!registered) FAIL_CALL(REJ_R15_NOT_REGISTERED);
    unsigned char* building = (unsigned char*)buildingPointer;
    if (!Readable(building + g_config.buildingTypeDescOffset, sizeof(void*)))
        FAIL_CALL(REJ_TYPEDESC_SLOT_UNREADABLE);
    unsigned char* typeDesc = *(unsigned char**)(building + g_config.buildingTypeDescOffset);
    if (!typeDesc) FAIL_CALL(REJ_TYPEDESC_NULL);
    if (!Readable(typeDesc + g_config.typeDescTypeOffset, sizeof(int)))
        FAIL_CALL(REJ_TYPE_UNREADABLE);
    int type = *(int*)(typeDesc + g_config.typeDescTypeOffset);
    InterlockedIncrement64(&g_applyCalls);
    InterlockedIncrement64(&g_r15Valid);
    if (type != (int)g_config.heatPlantType)
    { InterlockedIncrement64(&g_nonType70Calls); return; }
    InterlockedIncrement64(&g_type70Calls);
    if (callsite == 1) InterlockedIncrement64(&g_callsite1);
    else InterlockedIncrement64(&g_callsite2);

    if (!summaryPointer) FAIL_CALL(REJ_SUMMARY_NULL);
    unsigned char* summary = (unsigned char*)summaryPointer;
    unsigned offset = g_config.summaryVectorOffset;
    if (!Readable(summary + offset, sizeof(void*) * 3))
        FAIL_CALL(REJ_SUMMARY_SLOTS_UNREADABLE);
    unsigned char* begin = *(unsigned char**)(summary + offset);
    unsigned char* end = *(unsigned char**)(summary + offset + sizeof(void*));
    unsigned char* capacity = *(unsigned char**)(summary + offset + sizeof(void*) * 2);
    if (!begin && !end && !capacity)
    {
        InterlockedIncrement64(&g_completeSummaries);
        InterlockedIncrement64(&g_callsWithoutExpectedPositive);
        InterlockedIncrement64(&g_callsWithoutExpectedNegative);
        return;
    }
    if (!begin || !end || !capacity) FAIL_CALL(REJ_SUMMARY_NULL_MISMATCH);
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end, c = (ULONG_PTR)capacity;
    if (a > b || b > c) FAIL_CALL(REJ_SUMMARY_ORDER);
    unsigned stride = g_config.summaryRecordStride;
    if (!stride || ((b - a) % stride) != 0) FAIL_CALL(REJ_SUMMARY_MISALIGNED);
    unsigned long long count = (b - a) / stride;
    if (count > g_config.summaryRecordCap) FAIL_CALL(REJ_SUMMARY_OVER_CAP);
    if (((c - a) % stride) != 0) FAIL_CALL(REJ_SUMMARY_CAPACITY_MISALIGNED);
    if ((c - a) / stride > g_config.summaryRecordCap) FAIL_CALL(REJ_SUMMARY_CAPACITY_OVER_CAP);
    if (count && !Readable(begin, (size_t)(b - a)))
        FAIL_CALL(REJ_SUMMARY_ARRAY_UNREADABLE);

    Detail local = {};
    local.tick = g_dispatchTick;
    local.callsite = callsite;
    local.records = (int)count;
    if (!ReadName(typeDesc + g_config.typeDescNameOffset,
                  local.definition, sizeof(local.definition)))
        FAIL_CALL(REJ_DEFINITION_UNREADABLE);
    if (!Readable(building + g_config.serializationIndexOffset, sizeof(int)))
        FAIL_CALL(REJ_SERIAL_UNREADABLE);
    local.serial = *(int*)(building + g_config.serializationIndexOffset);
    strcpy_s(local.summary, sizeof(local.summary), "[");

    for (unsigned long long i = 0; i < count; ++i)
    {
        unsigned char* record = begin + (size_t)i * stride;
        float amount = *(float*)record;
        if (!Finite(amount)) FAIL_CALL(REJ_RECORD_AMOUNT_NONFINITE);
        unsigned char* resource = *(unsigned char**)(record + sizeof(void*));
        if (!resource) FAIL_CALL(REJ_RECORD_RESOURCE_NULL);
        if (!Readable(resource, 64)) FAIL_CALL(REJ_RECORD_RESOURCE_UNREADABLE);
        char name[64];
        if (!ReadName(resource + g_config.typeDescNameOffset, name, sizeof(name)))
            FAIL_CALL(REJ_RECORD_NAME_UNREADABLE);
        bool positiveExpected = amount > 0.0f &&
            strcmp(name, g_config.expectedPositiveResource) == 0;
        bool negativeExpected = amount < 0.0f &&
            strcmp(name, g_config.expectedNegativeResource) == 0;
        if (positiveExpected)
        {
            local.expectedPositive = 1;
            InterlockedIncrement64(&g_expectedPositiveRecords);
            g_expectedPositiveQuantity += (double)amount;
        }
        if (negativeExpected)
        {
            local.expectedNegative = 1;
            InterlockedIncrement64(&g_expectedNegativeRecords);
            g_expectedNegativeQuantity += -(double)amount;
        }
        if (!Append(local.summary, sizeof(local.summary), "%s%c%s:%.9g",
                    i ? "," : "", amount < 0.0f ? '-' : '+', name,
                    amount < 0.0f ? -amount : amount))
            FAIL_CALL(REJ_SUMMARY_TEXT_TRUNCATED);
        InterlockedIncrement64(&g_records);
    }
    if (!Append(local.summary, sizeof(local.summary), "]"))
        FAIL_CALL(REJ_SUMMARY_TEXT_TRUNCATED);
    InterlockedIncrement64(&g_completeSummaries);
    if (!local.expectedPositive) InterlockedIncrement64(&g_callsWithoutExpectedPositive);
    if (!local.expectedNegative) InterlockedIncrement64(&g_callsWithoutExpectedNegative);
    if (g_detailCount < (int)g_config.detailLineCap && g_detailCount < HEATTX_DETAIL_CAP)
        g_detail[g_detailCount++] = local;
    else
        InterlockedIncrement64(&g_detailOverflow);
#undef FAIL_CALL
}
} // namespace

bool HeatTransactionProbeInit(const TsmHost* host,
                              const HeatTransactionProbeConfig* config)
{
    if (!host || !config) return false;
    if (config->summaryVectorOffset > 0x1000 ||
        config->summaryRecordStride < sizeof(void*) * 2 ||
        !config->summaryRecordCap || config->summaryRecordCap > 1024 ||
        !config->buildingsCountCap || config->buildingsCountCap > HEATTX_BUILDING_SNAPSHOT_CAP ||
        !config->expectedPositiveResource[0] || !config->expectedNegativeResource[0])
        return false;
    g_host = host;
    g_config = *config;
    if (!g_config.reportEveryTicks) g_config.reportEveryTicks = 128;
    if (!g_config.detailLineCap || g_config.detailLineCap > HEATTX_DETAIL_CAP)
        g_config.detailLineCap = HEATTX_DETAIL_CAP;
    InterlockedExchange(&g_disabled, 0);
    InterlockedExchange(&g_hookInstalled, 0);
    InterlockedExchange(&g_dispatchActive, 0);
    g_dispatchThread = 0;
    g_dispatchGame = NULL;
    g_dispatchTick = 0;
    g_buildingsCount = 0;
    memset(g_buildingSnapshot, 0, sizeof(g_buildingSnapshot));
    g_lastReportTick = -1;
    g_detailCount = 0;
    memset(g_detail, 0, sizeof(g_detail));
    for (int i = 0; i < REJ_COUNT; ++i) InterlockedExchange64(&g_reject[i], 0);
    return true;
}

void HeatTransactionProbeSetHookInstalled(int installed)
{
    if (!g_config.enabled) return;
    InterlockedExchange(&g_hookInstalled, installed ? 1 : 0);
    if (!installed) Fail(REJ_HOOK_UNAVAILABLE);
}

void HeatTransactionProbeBeginDispatch(void* game, long long tick)
{
    if (!g_config.enabled || InterlockedCompareExchange(&g_disabled, 0, 0)) return;
    if (!InterlockedCompareExchange(&g_hookInstalled, 0, 0))
    { Fail(REJ_HOOK_UNAVAILABLE); return; }
    if (InterlockedCompareExchange(&g_dispatchActive, 0, 0))
    { Fail(REJ_BEGIN_REENTRY, 0, game); return; }
    g_dispatchThread = GetCurrentThreadId();
    g_dispatchGame = game;
    g_dispatchTick = tick;
    __try
    {
        if (!game) { Fail(REJ_BEGIN_GAME_NULL, 0, game); return; }
        if (!Readable(game, 1)) { Fail(REJ_BEGIN_GAME_UNREADABLE, 0, game); return; }
        unsigned char* g = (unsigned char*)game;
        if (!Readable(g + g_config.buildingsBeginOffset, sizeof(void*)) ||
            !Readable(g + g_config.buildingsEndOffset, sizeof(void*)))
        { Fail(REJ_REGISTRY_SLOTS_UNREADABLE, 0, game); return; }
        unsigned char** begin = *(unsigned char***)(g + g_config.buildingsBeginOffset);
        unsigned char** end = *(unsigned char***)(g + g_config.buildingsEndOffset);
        if (!begin || !end) { Fail(REJ_REGISTRY_NULL, 0, game); return; }
        ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
        if (b < a) { Fail(REJ_REGISTRY_ORDER, 0, game); return; }
        if (((b - a) % sizeof(void*)) != 0)
        { Fail(REJ_REGISTRY_MISALIGNED, 0, game); return; }
        unsigned long long count = (b - a) / sizeof(void*);
        if (count > g_config.buildingsCountCap)
        { Fail(REJ_REGISTRY_OVER_CAP, 0, game); return; }
        if (count && !Readable(begin, (size_t)(b - a)))
        { Fail(REJ_REGISTRY_ARRAY_UNREADABLE, 0, game); return; }
        g_buildingsCount = count;
        for (unsigned long long i = 0; i < count; ++i)
            g_buildingSnapshot[i] = begin[i];
        InterlockedExchange(&g_dispatchActive, 1);
        InterlockedIncrement64(&g_dispatches);
    }
    __except (g_host->faultFilter("stats HEATTXPROBE building-registry snapshot",
                                  GetExceptionInformation()))
    {
        Fail(REJ_FAULT, 0, game);
    }
}

void HeatTransactionProbeObserve(void* game, void* summary, void* r15Building,
                                 int callsite)
{
    if (!g_config.enabled || InterlockedCompareExchange(&g_disabled, 0, 0)) return;
    __try
    {
        ObserveGuarded(game, summary, r15Building, callsite);
    }
    __except (g_host->faultFilter("stats HEATTXPROBE call-site observation",
                                  GetExceptionInformation()))
    {
        Fail(REJ_FAULT, callsite, game, r15Building, summary);
    }
}

void HeatTransactionProbeEndDispatch(long long tick)
{
    if (!g_config.enabled || InterlockedCompareExchange(&g_disabled, 0, 0)) return;
    if (!InterlockedCompareExchange(&g_dispatchActive, 0, 0)) { Fail(REJ_END_INACTIVE); return; }
    if (GetCurrentThreadId() != g_dispatchThread)
    { Fail(REJ_END_THREAD_MISMATCH); return; }
    InterlockedExchange(&g_dispatchActive, 0);
    g_dispatchGame = NULL;
    g_buildingsCount = 0;
    memset(g_buildingSnapshot, 0, sizeof(g_buildingSnapshot));
    bool report = g_lastReportTick < 0 ||
        (unsigned long long)(tick - g_lastReportTick) >= g_config.reportEveryTicks;
    if (!report) return;
    g_lastReportTick = tick;
    for (int i = 0; i < g_detailCount; ++i)
    {
        const Detail* detail = &g_detail[i];
        g_host->log("stats HEATTXPROBE def=\"%s\" serial=%d tick=%lld callsite=%d records=%d "
                    "expected_positive=%d expected_negative=%d summary=%s",
                    detail->definition, detail->serial, detail->tick, detail->callsite,
                    detail->records, detail->expectedPositive, detail->expectedNegative,
                    detail->summary);
    }
    g_host->log(
        "stats HEATTXPROBE summary tick=%lld enabled=1 installed=%ld disabled=%ld dispatches=%lld "
        "apply_calls=%lld r15_valid=%lld non_type70=%lld type70_calls=%lld callsite1=%lld "
        "callsite2=%lld complete=%lld records=%lld positive_%s=%lld positive_qty_raw=%.9g "
        "negative_%s=%lld negative_qty_raw=%.9g missing_positive=%lld missing_negative=%lld "
        "detail_lines=%d detail_overflow=%lld",
        tick, InterlockedCompareExchange(&g_hookInstalled, 0, 0),
        InterlockedCompareExchange(&g_disabled, 0, 0), Counter(&g_dispatches),
        Counter(&g_applyCalls), Counter(&g_r15Valid), Counter(&g_nonType70Calls),
        Counter(&g_type70Calls), Counter(&g_callsite1), Counter(&g_callsite2),
        Counter(&g_completeSummaries), Counter(&g_records),
        g_config.expectedPositiveResource, Counter(&g_expectedPositiveRecords),
        g_expectedPositiveQuantity, g_config.expectedNegativeResource,
        Counter(&g_expectedNegativeRecords), g_expectedNegativeQuantity,
        Counter(&g_callsWithoutExpectedPositive), Counter(&g_callsWithoutExpectedNegative),
        g_detailCount, Counter(&g_detailOverflow));
    LogRejects(tick);
    g_detailCount = 0;
    memset(g_detail, 0, sizeof(g_detail));
}
