// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// stats M0.5 - read-only runtime discovery for per-factory production history.
// The simulation hook only reads game state and publishes fixed snapshots. The
// reporter owns logging and never dereferences a game pointer.

#include "tsm_plugin.h"
#include "history_persistence.h"
#include "save_context_trace.h"
#include "stats_render.h"
#include "stats_features.h"
#include "do_job_tickets.h"
#include "panel_families.h"
#include "stats_dashboard.h"
#include "electricity_probe.h"
#include "electricity_calibration.h"
#if STATS_FEAT_STORAGE_HISTORY
#include "storage_history.h"
#include "storage_render.h"
#endif
#if STATS_FEAT_STATION_HISTORY
#include "station_history.h"
#include "station_render.h"
#endif
#if STATS_FEAT_WATER
#include "water_history.h"
#include "water_probe.h"
#endif
#if STATS_FEAT_VEHICLE_REGISTRY_PROBE
#include "vehicle_registry_probe.h"
#endif
#if STATS_FEAT_MINE_PROBE
#include "mine_probe.h"
#endif
#if STATS_FEAT_HEAT_PROBE
#include "heat_probe.h"
#endif
#if STATS_FEAT_HEAT_TRANSACTION_PROBE
#include "heat_transaction_probe.h"
#endif
#if STATS_FEAT_HEAT_HISTORY
#include "heat_history.h"
#endif
#if STATS_FEAT_MINE_HISTORY
#include "mine_history.h"
#include "mine_render.h"
#endif
#if STATS_FEAT_STATION_SERVED_FLOW
#include "station_served_flow.h"
#endif
#include <float.h>
#include <intrin.h>
#include <limits.h>
#include <math.h>
#include "connected_stock.h"
#include "stats_crew.h"
#include "stats_sample_range.h"
#include "stats_history_index.h"
#include "stats_perf.h"

// Milestone-0.5 DISCOVERY logging: the read-only runtime instrumentation from
// the reverse-engineering phase. It is how the building/recipe/identity/save
// fields were found, and the Distribution Office work will want it back, so it
// stays in the source - but it must not ship to players switched on.
//
// Measured on a real 6-hour session (tesmioloader-pre-phase1-20260802-2313.log,
// 367,376 lines / 70.3 MB) these call sites alone are 81.4% of the log:
//
//     stats M0.5 (per-report census/evidence/identity)  268,825 lines  46.5 MB
//     stats M3 ELECTRIC_RAW (uncalibrated probe dump)    30,874 lines   5.7 MB
//     stats SERVEDFLOW station (per-station detail)      19,476 lines   5.1 MB
//
// The loader APPENDS across sessions, so a campaign accumulates gigabytes and
// every bug report - ours included - gets harder to read.
//
// What deliberately does NOT go behind this flag: the periodic health lines
// (M1/HEAT/MINE/STORAGE_HEALTH/STATION_HEALTH/WATER_HEALTH, TRANSACTION_SHADOW,
// ELECTRIC_CAL_HEALTH and the SERVEDFLOW tick= rollup). Those are how the
// owner's sessions get diagnosed and they are a small fraction of the volume.
// Nor do the one-shot init lines, which are ~4 lines and identify the build.
//
// This gates the WRITE, not the measurement: every counter still updates, so
// turning the flag on mid-campaign yields the same numbers it always did.
#define LogDiscovery(...) \
    do { if (g_statsRuntimeFeatures.discoveryLogging) Logf(__VA_ARGS__); } while (0)

#define DEFAULT_DISPATCH_RVA       0x1523B0
#define DEFAULT_BUILDING_TYPEDESC  0x318
#define DEFAULT_TYPEDESC_TYPE      0x368
#define DEFAULT_BUILDINGS_BEGIN    0x11BB8
#define DEFAULT_BUILDINGS_END      0x11BC0
#define DEFAULT_DAY_RVA            0xA1F4D8
#define DEFAULT_YEAR_RVA           0xA1F4DC
#define TYPE_BUCKETS               512
#define FACTORY_TYPE               6
#define MAX_FACTORIES              STATS_RENDER_FACTORY_CAPACITY
#define MAX_RECIPES                16
#define MAX_IDENTITIES             2048
#define DEFAULT_RECIPE_ENTRY_SIZE  0x10
#define CONTEXT_SETTLE_OBSERVATIONS 30
#define IDENTITY_RETIRE_OBSERVATIONS 30
#define DEFINITION_NAME_CAPACITY   256

typedef void (*t_BuildingDispatch)(void*);

enum MetricDirection { METRIC_OUTPUT, METRIC_INPUT };
struct MetricRegistration
{
    int buildingType;
    MetricDirection direction;
    int resource;
    const char* name;
    int expectedActive;
};

// Fixture resources are data. Collection below is generic over this table and
// over each type descriptor's production/consumption recipe vectors.
static const MetricRegistration kMetrics[] = {
    { FACTORY_TYPE, METRIC_OUTPUT, 38, "clothes", 2 },
    { FACTORY_TYPE, METRIC_OUTPUT, 33, "fabric",  1 }, // fabric producer output, not clothing input
    { FACTORY_TYPE, METRIC_OUTPUT, 15, "coal",    0 },
};
#define METRIC_COUNT (sizeof(kMetrics) / sizeof(kMetrics[0]))

struct RecipeSample
{
    BYTE* resourcePointer;
    int resource;
    float rate;
    unsigned long long resourceKey;
    int unitKind;
    char resourceName[64];
};
struct FactorySample
{
    void* building;
    int buildingType;
    int logicalId;
    int generation;
    int generationChanged;
    int identitySlot;
    LONG64 seenTick;
    int serializationIndex;
    int quantizedX;
    int quantizedZ;
    int descriptorIndex;
    ULONGLONG recipeSignature;
    char definition[DEFINITION_NAME_CAPACITY];
    float x;
    float z;
    float completion;
    float factor;
    float voltage;
    int voltageValid;
    int workers;
    int workersNeeded;
    int recipesValid;
    int definitionValid;
    int productionCount;
    int consumptionCount;
    RecipeSample production[MAX_RECIPES];
    RecipeSample consumption[MAX_RECIPES];
    float current[METRIC_COUNT];
    int transactionObserved;
    int transactionComplete;
    int transactionApplyCount;
    int transactionNotCaptured; // the frame overflowed before reaching this factory
    unsigned char acceptedProductionObserved[MAX_RECIPES];
    unsigned char acceptedConsumptionObserved[MAX_RECIPES];
    double acceptedProduction[MAX_RECIPES];
    double acceptedConsumption[MAX_RECIPES];
    int stockComplete;
    bool wasteFull;
    bool waterObserved;
    bool waterLow;
    bool waterQualityObserved;
    float waterQualityPercent;
    double waterRate, usableWater;
    unsigned char stockObserved[MAX_RECIPES];
    unsigned char outputStockObserved[MAX_RECIPES];
    double inputStock[MAX_RECIPES];
    double outputStock[MAX_RECIPES];
    double outputStockCapacity[MAX_RECIPES];
};

struct ProbeSnapshot
{
    LONG64 observationTick;
    LONG64 activeLoadState;
    char activeFolder[SAVE_FOLDER_CAPACITY];
    int year;
    int dayOfYear;
    int buildingCount;
    int type6Count;
    int sampleCount;
    int invalidRecipes;
    int invalidDefinitions;
    int definitionMismatches;
    LONG64 confirmedLoadState;
    LONG64 boundLoadState;
    LONG64 pendingLoadState;
    int contextSettleObservations;
    int contextSettling;
    LONG64 identityLoadSequence;
    LONG saveHooksComplete;
    LONG droppedSaveEvents;
    int identityReloadMatched;
    int identityReloadGenerationChanges;
    LONG identityGenerationChanges;
    int lastReplacedLogicalId;
    int lastChangedLogicalId;
    int lastChangedGeneration;
    LONG64 lastChangedTick;
    FactorySample factories[MAX_FACTORIES];
};

struct SnapshotSlot
{
    volatile LONG sequence;
    ProbeSnapshot value;
};

struct IdentityRecord
{
    int used;
    int active;
    int logicalId;
    int generation;
    int serializationIndex;
    int quantizedX;
    int quantizedZ;
    int type;
    int missedObservations;
    ULONGLONG recipeSignature;
    LONG64 lastSeenTick;
};

#include "m1_collector.h"

static t_BuildingDispatch o_BuildingDispatch;
static DWORD g_dispatchRva      = DEFAULT_DISPATCH_RVA;
static DWORD g_buildingTypeDesc = DEFAULT_BUILDING_TYPEDESC;
static DWORD g_typeDescType     = DEFAULT_TYPEDESC_TYPE;
static DWORD g_buildingsBegin   = DEFAULT_BUILDINGS_BEGIN;
static DWORD g_buildingsEnd     = DEFAULT_BUILDINGS_END;
static DWORD g_descriptorVector = 0xA30AF0;
static DWORD g_descriptorStride = 0xE98;
static DWORD g_descriptorName   = 0x0;
static DWORD g_buildingDefName  = 0x4;
static DWORD g_dayRva           = DEFAULT_DAY_RVA;
static DWORD g_yearRva          = DEFAULT_YEAR_RVA;
static DWORD g_completion       = 0x604;
static DWORD g_factor           = 0xDDC;
static DWORD g_workersBegin     = 0xBC0;
static DWORD g_workersEnd       = 0xBC8;
static DWORD g_workersNeeded    = 0xA1C;
static DWORD g_consumption      = 0x898;
static DWORD g_production       = 0x8C8;
static DWORD g_resourceVector   = 0xA2B270;
static DWORD g_resourceStride   = 0x380;
static DWORD g_recipeEntrySize  = DEFAULT_RECIPE_ENTRY_SIZE;
static DWORD g_serialIndex      = 0x0;
static DWORD g_positionX        = 0x3A0;
static DWORD g_positionZ        = 0x3A8;
static DWORD g_reportMs         = 5000;
static DWORD g_timerObject      = 0xA1EEF0;
static DWORD g_timerStep        = 0x951068;
static DWORD g_productionPeriod = 0x952064;
static float g_epsilon          = 0.00001f;
// Mine (extraction-family) offsets, slice M-1. All version-pinned in [mine];
// see MINE_STATS_RE.md. `type` is the PRIMARY type at typeDesc+0x368; the deposit
// type at typeDesc+0x370 is a SEPARATE numeric domain (an enum, not an amount).
static DWORD g_mineType         = 7;
static DWORD g_mineDepositType  = 0x370;
static DWORD g_mineRate         = 0xDDC;
// Passenger-station waiting-history offsets (STATION_PANEL_RE.md). Type/name/
// position/completion/demolished are shared with the storage collector.
static DWORD g_stationType       = 1;
static DWORD g_stationSubtype    = 0x36C;
static DWORD g_stationWaitingVec = 0xBC0;
static DWORD g_stationTourist    = 0x71C;
static DWORD g_stationStudent    = 0xC8;
static DWORD g_stationWorker     = 0x748;
static DWORD g_stationTrip       = 0x90;
static DWORD g_stationTripRefine = 0xA8;
// Per-day FLOW offsets (STATION_THROUGHPUT_RE.md §6). Building+0xBB0 is an
// UNVALIDATED static-recon candidate; the runtime back-pointer check scrutinizes it.
static DWORD g_stationDockedVehicle = 0xBB0; // Building -> docked Vehicle*
static DWORD g_stationVehicleBackptr = 0xC80; // Vehicle -> station building back-pointer
static DWORD g_stationVehiclePhase   = 0x594; // Vehicle unload/board/complete phase
static DWORD g_stationVehicleLoadBeg = 0x4A8; // Vehicle onboard Person* vector begin
static DWORD g_stationVehicleLoadEnd = 0x4B0; // Vehicle onboard Person* vector end
static int g_electricCalibrationEnabled;
static BYTE g_dispatchExpect[32];
static size_t g_dispatchStolen;

static volatile LONG64 g_dispatchCalls;
static volatile LONG64 g_buildingsObserved;
static volatile LONG64 g_lastBuildingCount;
static volatile LONG64 g_invalidBuildings;
static volatile LONG64 g_invalidTypes;
static volatile LONG64 g_observationFaults;
static volatile LONG64 g_buildingFaults;
static volatile LONG64 g_threadMismatches;
static volatile LONG g_expectedThread;
static volatile LONG g_lastMismatchThread;
static volatile LONG g_observationEnabled = 1;
static volatile LONG g_reporterStarted;
static volatile LONG64 g_typeHistogram[TYPE_BUCKETS];
static SnapshotSlot g_snapshots[2];
static ProbeSnapshot g_snapshotScratch;
// Scratch doubles as the simulation-thread state cache. Compact on removal,
// not on every walk: deleting one factory must not resample all its successors.
static StatsIndex<MAX_FACTORIES> g_factorySamples;
static int g_factoryExtent;
static volatile LONG g_publishedSnapshot = -1;
static LONG g_writeSnapshot;
static IdentityRecord g_identities[MAX_IDENTITIES];
static int g_nextLogicalId = 1;
static LONG64 g_observationTick;
static LONG64 g_identityProcessedLoadSequence;
static int g_identityLastReloadMatched;
static int g_identityLastReloadGenerationChanges;
static LONG g_identityGenerationChanges;
static int g_lastChangedLogicalId;
static int g_lastChangedGeneration;
static LONG64 g_lastChangedTick;
static int g_lastReplacedLogicalId;
static volatile LONG g_saveHooksComplete;
static LONG64 g_boundLoadState;
static LONG64 g_pendingLoadState;
static int g_pendingBuildingCount = -1;
static int g_contextSettleObservations;
static BYTE* g_worldGame; // the last game object dispatched; the save hooks re-read its list
static t_PowerTime g_powerTime;
StatsRuntimeFeatures g_statsRuntimeFeatures;

// Buildings that may transact in one dispatch. Factories, power plants and heating
// plants all share the frame.
#define TX_FACTORY_CAPACITY 1024
#define TX_INDEX_CAPACITY (TX_FACTORY_CAPACITY * 2)
#define TX_RESOURCE_CAPACITY 32
#define TX_ORDINARY_RECORD_CAPACITY 128
#define STOCK_RECORD_CAPACITY 16
#define STOCK_ENTRY_CAPACITY 64
#define STOCK_TOTAL_ENTRY_CAPACITY 128
#define TX_APPLY_RVA 0x193460
#define TX_CALL1_RVA 0x1ECBAE
#define TX_CALL2_RVA 0x1ECD4C

struct TransactionResource
{
    BYTE* resource;
    double produced;
    double consumed;
    double callsite1Produced;
    double callsite1Consumed;
    int callsite1Observed;
};

struct TransactionFactory
{
    BYTE* building;
    int applyCount;
    int resourceCount;
    int complete;
    int callsite1ApplyCount;
    int callsite1Complete;
    TransactionResource resources[TX_RESOURCE_CAPACITY];
};

struct TransactionFrame
{
    DWORD thread;
    volatile LONG active;
    int factoryCount;
    // Something transacted this dispatch that the frame does not hold. A building
    // without a record is then unknown; only in a complete frame is it idle.
    int incomplete;
    // And it may have been for a building that does have one, so no record is complete.
    int unattributed;
    // Open-addressed by building pointer; holds the factory slot plus one. Never more
    // than half full, so a probe always ends.
    unsigned short index[TX_INDEX_CAPACITY];
    TransactionFactory factories[TX_FACTORY_CAPACITY];
};
static_assert((TX_INDEX_CAPACITY & (TX_INDEX_CAPACITY - 1)) == 0 &&
              TX_FACTORY_CAPACITY < 0xFFFF, "transaction index must be a power of two");

typedef void (*t_ApplyTransactions)(void*, void*);
static t_ApplyTransactions g_applyTransactions;
static TransactionFrame g_transactionFrame;
static volatile LONG g_transactionCaptureEnabled;
static volatile LONG g_transactionForeign; // another thread transacted during this frame
static volatile LONG64 g_transactionApplyCalls;
static volatile LONG64 g_transactionOrdinaryRecords;
static volatile LONG64 g_transactionInvalidFrames;
static volatile LONG64 g_transactionOverflows; // buildings turned away by a full frame

static DWORD WINAPI ReporterThread(void*);

static void ResetTransactionFrame(void)
{
    // The factory records are cleared as they are claimed; see below.
    InterlockedExchange(&g_transactionFrame.active, 0);
    memset((void*)&g_transactionFrame, 0, offsetof(TransactionFrame, factories));
    g_transactionFrame.thread = GetCurrentThreadId();
    InterlockedExchange(&g_transactionForeign, 0);
    InterlockedExchange(&g_transactionFrame.active, 1);
}

static void CloseTransactionFrame(void)
{
    InterlockedExchange(&g_transactionFrame.active, 0);
    if (InterlockedExchange(&g_transactionForeign, 0))
        g_transactionFrame.incomplete = g_transactionFrame.unattributed = 1;
}

// The index cell that holds `building`, or the empty one it would go in.
static unsigned TransactionIndexCell(const BYTE* building)
{
    unsigned cell = StatsIndex<TX_FACTORY_CAPACITY>::home((ULONG_PTR)building);
    for (;; ++cell)
    {
        cell &= TX_INDEX_CAPACITY - 1;
        unsigned slot = g_transactionFrame.index[cell];
        if (!slot || g_transactionFrame.factories[slot - 1].building == building) return cell;
    }
}

static TransactionFactory* CapturedTransactionFactory(const BYTE* building)
{
    unsigned slot = g_transactionFrame.index[TransactionIndexCell(building)];
    return slot ? &g_transactionFrame.factories[slot - 1] : NULL;
}

static TransactionFactory* FindTransactionFactory(BYTE* building)
{
    unsigned cell = TransactionIndexCell(building);
    if (g_transactionFrame.index[cell])
        return &g_transactionFrame.factories[g_transactionFrame.index[cell] - 1];
    if (g_transactionFrame.factoryCount >= TX_FACTORY_CAPACITY)
    {
        g_transactionFrame.incomplete = 1;
        InterlockedIncrement64(&g_transactionOverflows);
        return NULL;
    }
    TransactionFactory* factory =
        &g_transactionFrame.factories[g_transactionFrame.factoryCount++];
    g_transactionFrame.index[cell] = (unsigned short)g_transactionFrame.factoryCount;
    // Individual resources are initialized on first use below.
    memset(factory, 0, offsetof(TransactionFactory, resources));
    factory->building = building;
    factory->complete = 1;
    factory->callsite1Complete = 1;
    return factory;
}

// Guard the game's inputs separately from the capture hook's own fault latch.
// A torn vector invalidates this building, not transaction capture forever.
static bool TransactionVector(BYTE* summary, BYTE*& begin, BYTE*& end, BYTE*& capacity)
{
    if (!StatsSampleRange(summary, 0x20)) return false;
    __try
    {
        begin = *(BYTE**)(summary + 8);
        end = *(BYTE**)(summary + 0x10);
        capacity = *(BYTE**)(summary + 0x18);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool TransactionEntry(BYTE* record, float& amount, BYTE*& resource)
{
    __try
    {
        amount = *(float*)record;
        resource = *(BYTE**)(record + 8);
        if (!_finite(amount) || !StatsSampleRange(resource, 1)) return false;
        // Keep the original one-byte readability requirement for this key.
        (void)*(const volatile BYTE*)resource;
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void CaptureAppliedTransactions(void* summaryPointer, BYTE* building, int callsite)
{
    if (!InterlockedCompareExchange(&g_transactionCaptureEnabled, 0, 0) ||
        !InterlockedCompareExchange(&g_transactionFrame.active, 0, 0))
        return;
    if (g_transactionFrame.thread != GetCurrentThreadId())
    {
        // The frame belongs to the simulation thread and is not safe to touch here. All
        // that can be said is that it no longer holds everything.
        InterlockedExchange(&g_transactionForeign, 1);
        InterlockedIncrement64(&g_transactionInvalidFrames);
        return;
    }

    __try
    {
        BYTE *begin, *end, *capacity;
        if (!building || !TransactionVector((BYTE*)summaryPointer, begin, end, capacity))
        {
            // Something was applied and we cannot say what. Leave a mark, or the
            // building would look like it did nothing.
            InterlockedIncrement64(&g_transactionInvalidFrames);
            TransactionFactory* unread = building ? FindTransactionFactory(building) : NULL;
            if (unread) unread->complete = unread->callsite1Complete = 0;
            else g_transactionFrame.incomplete = 1;
            if (!building) g_transactionFrame.unattributed = 1;
            __leave;
        }
        ULONG_PTR a = (ULONG_PTR)begin;
        ULONG_PTR b = (ULONG_PTR)end;
        ULONG_PTR c = (ULONG_PTR)capacity;
        if ((!begin && (end || capacity)) || a > b || b > c ||
            ((b - a) % 0x28) != 0 ||
            (b - a) / 0x28 > TX_ORDINARY_RECORD_CAPACITY ||
            (b > a && !StatsSampleRange(begin, (size_t)(b - a))))
        {
            InterlockedIncrement64(&g_transactionInvalidFrames);
            TransactionFactory* invalid = FindTransactionFactory(building);
            if (invalid)
            {
                invalid->complete = 0;
                if (callsite == 1) invalid->callsite1Complete = 0;
            }
            __leave;
        }

        TransactionFactory* factory = FindTransactionFactory(building);
        if (!factory)
        {
            InterlockedIncrement64(&g_transactionInvalidFrames);
            __leave;
        }
        factory->applyCount++;
        if (callsite == 1) factory->callsite1ApplyCount++;
        InterlockedIncrement64(&g_transactionApplyCalls);
        int count = (int)((b - a) / 0x28);
        for (int i = 0; i < count; i++)
        {
            BYTE* record = begin + (size_t)i * 0x28;
            float amount;
            BYTE* resource;
            if (!TransactionEntry(record, amount, resource))
            {
                factory->complete = 0;
                if (callsite == 1) factory->callsite1Complete = 0;
                InterlockedIncrement64(&g_transactionInvalidFrames);
                break;
            }
            TransactionResource* metric = NULL;
            for (int r = 0; r < factory->resourceCount; r++)
                if (factory->resources[r].resource == resource)
                { metric = &factory->resources[r]; break; }
            if (!metric)
            {
                if (factory->resourceCount >= TX_RESOURCE_CAPACITY)
                {
                    factory->complete = 0;
                    if (callsite == 1) factory->callsite1Complete = 0;
                    InterlockedIncrement64(&g_transactionInvalidFrames);
                    break;
                }
                metric = &factory->resources[factory->resourceCount++];
                memset(metric, 0, sizeof(*metric));
                metric->resource = resource;
            }
            if (amount < 0.0f) metric->consumed += -(double)amount;
            else metric->produced += (double)amount;
            if (callsite == 1)
            {
                metric->callsite1Observed = 1;
                if (amount < 0.0f) metric->callsite1Consumed += -(double)amount;
                else metric->callsite1Produced += (double)amount;
            }
            InterlockedIncrement64(&g_transactionOrdinaryRecords);
        }
    }
    __except (FaultFilter("stats transaction shadow capture", GetExceptionInformation()))
    {
        InterlockedIncrement64(&g_transactionInvalidFrames);
        g_transactionFrame.incomplete = g_transactionFrame.unattributed = 1;
        InterlockedExchange(&g_transactionCaptureEnabled, 0);
    }
}

static void TransactionApplyHook(void* game, void* summary, BYTE* building)
{
    BYTE* returnAddress = (BYTE*)_ReturnAddress();
    int callsite = returnAddress == g_exeBase + TX_CALL1_RVA + 5 ? 1 :
                   (returnAddress == g_exeBase + TX_CALL2_RVA + 5 ? 2 : 0);
    StatsElectricityCalibrationOpen calibration = {};
    bool capture = StatsElectricityCalibrationEnter(
        building, STATS_ELECTRICITY_BOUNDARY_TRANSACTION, callsite, &calibration);
    g_applyTransactions(game, summary);
    if (capture) StatsElectricityCalibrationExit(&calibration);
#if STATS_FEAT_HEAT_TRANSACTION_PROBE
    if (g_statsRuntimeFeatures.heatTransactionProbe)
        HeatTransactionProbeObserve(game, summary, building, callsite);
#endif
    CaptureAppliedTransactions(summary, building, callsite);
}

static bool InstallTransactionCallProbe(void)
{
    static const BYTE expected1[] = { 0xE8, 0xAD, 0x68, 0xFA, 0xFF };
    static const BYTE expected2[] = { 0xE8, 0x0F, 0x67, 0xFA, 0xFF };
    BYTE* sites[] = { g_exeBase + TX_CALL1_RVA, g_exeBase + TX_CALL2_RVA };
    const BYTE* expected[] = { expected1, expected2 };
    g_applyTransactions = (t_ApplyTransactions)(g_exeBase + TX_APPLY_RVA);

    for (int i = 0; i < 2; i++)
    {
        if (!H->readablePtr(sites[i], 5) || memcmp(sites[i], expected[i], 5) != 0)
            return false;
        int displacement = *(int*)(sites[i] + 1);
        if (sites[i] + 5 + displacement != (BYTE*)g_applyTransactions)
            return false;
    }

    BYTE* thunk = H->allocNear(sites[0], 16);
    if (!thunk) return false;
    BYTE code[15] = {
        0x4D, 0x8B, 0xC7,                         // mov r8,r15
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,     // mov rax,hook
        0xFF, 0xE0,                               // jmp rax
    };
    void* hook = (void*)TransactionApplyHook;
    memcpy(code + 5, &hook, sizeof(hook));
    memcpy(thunk, code, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), thunk, sizeof(code));

    BYTE patches[2][5];
    for (int i = 0; i < 2; i++)
    {
        long long delta = thunk - (sites[i] + 5);
        if (delta < INT_MIN || delta > INT_MAX) return false;
        patches[i][0] = 0xE8;
        int relative = (int)delta;
        memcpy(patches[i] + 1, &relative, sizeof(relative));
    }

    BYTE* first = sites[0];
    size_t span = (size_t)(sites[1] + 5 - first);
    DWORD oldProtect = 0;
    if (!VirtualProtect(first, span, PAGE_EXECUTE_READWRITE, &oldProtect)) return false;
    memcpy(sites[0], patches[0], 5);
    memcpy(sites[1], patches[1], 5);
    FlushInstructionCache(GetCurrentProcess(), first, span);
    DWORD ignored = 0;
    VirtualProtect(first, span, oldProtect, &ignored);
    InterlockedExchange(&g_transactionCaptureEnabled, 1);
    return true;
}

static const BYTE kDefaultDispatchExpect[] = {
    0x48, 0x8B, 0xC4, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56,
    0x41, 0x57, 0x48, 0x8D, 0xA8, 0x78, 0xFA, 0xFF, 0xFF,
};

static DWORD ConfigDword(const char* section, const char* key, DWORD fallback)
{
    char value[64];
    char fallbackText[32];
    _snprintf_s(fallbackText, sizeof(fallbackText), _TRUNCATE, "0x%lX", fallback);
    H->configString("plugins\\stats.ini", section, key, value, sizeof(value), fallbackText);
    char* end = NULL;
    unsigned long parsed = strtoul(value, &end, 0);
    return (end != value && *end == 0) ? (DWORD)parsed : fallback;
}

static float ConfigFloat(const char* section, const char* key, float fallback)
{
    char value[64];
    char fallbackText[32];
    _snprintf_s(fallbackText, sizeof(fallbackText), _TRUNCATE, "%.9g", fallback);
    H->configString("plugins\\stats.ini", section, key, value, sizeof(value), fallbackText);
    char* end = NULL;
    float parsed = strtof(value, &end);
    return (end != value && *end == 0) ? parsed : fallback;
}

static void LoadDashboardThresholds(DashboardThresholds& t)
{
    auto setting = [](const char* key, int fallback, int low, int high) {
        const int value = (int)ConfigDword("dashboard", key, fallback);
        return value >= low && value <= high ? value : fallback;
    };
    auto levels = [&](DashboardLevels& pair, const char* warn, const char* crit, int high = 100, bool lower = false) {
        pair.warn = setting(warn, pair.warn, 1, high);
        pair.crit = setting(crit, pair.crit, 1, high);
        if (lower ? pair.crit > pair.warn : pair.crit < pair.warn) pair.crit = pair.warn;
    };
    t.factoryMinProductivityPct = setting("factory_min_productivity_pct", t.factoryMinProductivityPct, 0, 100);
    t.workerMissingWarnPct = setting("worker_missing_warn_pct", t.workerMissingWarnPct, 0, 95);
    t.factoryShortMinDays = setting("factory_short_min_days", t.factoryShortMinDays, 1, 7);
    levels(t.factoryShortPct, "factory_short_warn_pct", "factory_short_crit_pct");
    levels(t.fuelRunwayDays, "fuel_runway_warn_days", "fuel_runway_crit_days", 365, true);
    levels(t.trashFullPct, "trash_full_warn_pct", "trash_full_crit_pct");
    levels(t.shopEmptyPct, "shop_empty_warn_pct", "shop_empty_crit_pct");
    levels(t.stationGaveUpPct, "station_gave_up_warn_pct", "station_gave_up_crit_pct");
    levels(t.stationGaveUpPeople, "station_gave_up_warn_people", "station_gave_up_crit_people", 100000);
    levels(t.doStockoutPct, "do_stockout_warn_pct", "do_stockout_crit_pct");
    levels(t.queuePeople, "queue_warn_people", "queue_crit_people", 100000);
    levels(t.queueCapacityPct, "queue_warn_capacity_pct", "queue_crit_capacity_pct", 1000);
    auto parked = [](const char* key, float fallback) {
        const float count = ConfigFloat("dashboard", key, fallback);
        return count >= 0.01f && count <= 1000.0f ? (int)(count * 100.0f + 0.5f) / 100.0f : fallback;
    };
    t.parkedWarn = parked("parked_warn_count", t.parkedWarn);
    t.parkedCrit = parked("parked_crit_count", t.parkedCrit);
    if (t.parkedCrit < t.parkedWarn) t.parkedCrit = t.parkedWarn;
    t.parkedCritPct = setting("parked_crit_pct", t.parkedCritPct, 1, 100);
}

static bool ParseHexBytes(const char* text, BYTE* out, size_t capacity, size_t* count)
{
    size_t used = 0;
    const char* p = text;
    while (*p)
    {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        if (used == capacity) return false;
        char* end = NULL;
        unsigned long value = strtoul(p, &end, 16);
        if (end == p || value > 0xFF) return false;
        out[used++] = (BYTE)value;
        p = end;
    }
    *count = used;
    return used >= 14;
}

static void LoadSettings(void)
{
    g_dispatchRva      = ConfigDword("hook", "dispatcher_rva", DEFAULT_DISPATCH_RVA);
    g_buildingTypeDesc = ConfigDword("layout", "building_typedesc", DEFAULT_BUILDING_TYPEDESC);
    g_typeDescType     = ConfigDword("layout", "typedesc_type", DEFAULT_TYPEDESC_TYPE);
    g_buildingsBegin   = ConfigDword("layout", "buildings_begin", DEFAULT_BUILDINGS_BEGIN);
    g_buildingsEnd     = ConfigDword("layout", "buildings_end", DEFAULT_BUILDINGS_END);
    g_descriptorVector = ConfigDword("layout", "descriptor_vector_rva", 0xA30AF0);
    g_descriptorStride = ConfigDword("layout", "descriptor_stride", 0xE98);
    g_descriptorName   = ConfigDword("layout", "descriptor_definition_name", 0x0);
    g_buildingDefName  = ConfigDword("layout", "building_definition_name", 0x4);
    g_dayRva           = ConfigDword("calendar", "day_of_year_rva", DEFAULT_DAY_RVA);
    g_yearRva          = ConfigDword("calendar", "year_rva", DEFAULT_YEAR_RVA);
    g_serialIndex      = ConfigDword("identity", "serialization_index", 0x0);
    g_positionX        = ConfigDword("identity", "position_x", 0x3A0);
    g_positionZ        = ConfigDword("identity", "position_z", 0x3A8);
    g_completion       = ConfigDword("factory", "completion", 0x604);
    g_factor           = ConfigDword("factory", "productivity", 0xDDC);
    g_workersBegin     = ConfigDword("factory", "workers_begin", 0xBC0);
    g_workersEnd       = ConfigDword("factory", "workers_end", 0xBC8);
    g_workersNeeded    = ConfigDword("factory", "workers_needed", 0xA1C);
    g_consumption      = ConfigDword("factory", "consumption_recipes", 0x898);
    g_production       = ConfigDword("factory", "production_recipes", 0x8C8);
    g_resourceVector   = ConfigDword("factory", "resource_vector_rva", 0xA2B270);
    g_resourceStride   = ConfigDword("factory", "resource_record_size", 0x380);
    g_recipeEntrySize  = ConfigDword("factory", "recipe_entry_size", DEFAULT_RECIPE_ENTRY_SIZE);
    g_reportMs         = ConfigDword("diagnostics", "report_ms", 5000);
    g_timerObject      = ConfigDword("time", "timer_object_rva", 0xA1EEF0);
    g_timerStep        = ConfigDword("time", "timer_step_rva", 0x951068);
    g_productionPeriod = ConfigDword("time", "production_period_rva", 0x952064);
    g_epsilon          = ConfigFloat("diagnostics", "epsilon", 0.00001f);
    g_mineType          = ConfigDword("mine", "type", 7);
    g_mineDepositType   = ConfigDword("mine", "deposit_type", 0x370);
    g_mineRate          = ConfigDword("mine", "rate", 0xDDC);
    g_stationType       = ConfigDword("station", "type", 1);
    g_stationSubtype    = ConfigDword("station", "subtype", 0x36C);
    g_stationWaitingVec = ConfigDword("station", "waiting_vector", 0xBC0);
    g_stationTourist    = ConfigDword("station", "person_tourist", 0x71C);
    g_stationStudent    = ConfigDword("station", "person_student", 0xC8);
    g_stationWorker     = ConfigDword("station", "person_worker", 0x748);
    g_stationTrip       = ConfigDword("station", "person_trip", 0x90);
    g_stationTripRefine = ConfigDword("station", "person_trip_refine", 0xA8);
    g_stationDockedVehicle  = ConfigDword("station", "docked_vehicle", 0xBB0);
    g_stationVehicleBackptr = ConfigDword("station", "vehicle_station_backptr", 0xC80);
    g_stationVehiclePhase   = ConfigDword("station", "vehicle_phase", 0x594);
    g_stationVehicleLoadBeg = ConfigDword("station", "vehicle_load_begin", 0x4A8);
    g_stationVehicleLoadEnd = ConfigDword("station", "vehicle_load_end", 0x4B0);
    g_statsRuntimeFeatures.fullChart = STATS_FEAT_FULL_CHART &&
        ConfigDword("features", "full_chart", 1) ? 1 : 0;
    g_statsRuntimeFeatures.epochSeam = STATS_FEAT_EPOCH_SEAM &&
        ConfigDword("features", "epoch_seam", 1) ? 1 : 0;
    g_statsRuntimeFeatures.multiselect = STATS_FEAT_MULTISELECT &&
        ConfigDword("features", "multiselect", 0) ? 1 : 0;
    g_statsRuntimeFeatures.unitAxis = STATS_FEAT_UNIT_AXIS &&
        ConfigDword("features", "unit_axis", 1) ? 1 : 0;
    g_statsRuntimeFeatures.dateControls = STATS_FEAT_DATE_CONTROLS &&
        ConfigDword("features", "date_controls", 1) ? 1 : 0;
    g_statsRuntimeFeatures.acceptedFlow = STATS_FEAT_ACCEPTED_FLOW &&
        ConfigDword("features", "accepted_flow", 1) ? 1 : 0;
    g_statsRuntimeFeatures.honestDenom = STATS_FEAT_HONEST_DENOM &&
        ConfigDword("features", "honest_denom", 1) ? 1 : 0;
    g_statsRuntimeFeatures.stock = STATS_FEAT_STOCK &&
        ConfigDword("features", "stock", 1) ? 1 : 0;
    g_statsRuntimeFeatures.electricityProbe = STATS_FEAT_ELECTRICITY_PROBE &&
        ConfigDword("features", "electricity_probe", 1) ? 1 : 0;
    g_statsRuntimeFeatures.electricityCalibration = STATS_FEAT_ELECTRICITY_CALIBRATION &&
        ConfigDword("features", "electricity_calibration", 0) ? 1 : 0;
    g_statsRuntimeFeatures.interactionProbe = STATS_FEAT_INTERACTION_PROBE &&
        ConfigDword("features", "interaction_probe", 0) ? 1 : 0;
    g_statsRuntimeFeatures.coherenceGuard = STATS_FEAT_COHERENCE_GUARD &&
        ConfigDword("features", "coherence_guard", 1) ? 1 : 0;
    g_statsRuntimeFeatures.attentionCue = STATS_FEAT_ATTENTION_CUE &&
        ConfigDword("features", "attention_cue", 0) ? 1 : 0;
    g_statsRuntimeFeatures.storageHistory = STATS_FEAT_STORAGE_HISTORY &&
        ConfigDword("features", "storage_history", 0) ? 1 : 0;
    g_statsRuntimeFeatures.storageRender = STATS_FEAT_STORAGE_HISTORY &&
        ConfigDword("features", "storage_render", 0) ? 1 : 0;
    g_statsRuntimeFeatures.storageInteraction = STATS_FEAT_STORAGE_HISTORY &&
        ConfigDword("features", "storage_interaction", 0) ? 1 : 0;
    g_statsRuntimeFeatures.stationHistory = STATS_FEAT_STATION_HISTORY &&
        ConfigDword("features", "station_history", 0) ? 1 : 0;
    g_statsRuntimeFeatures.stationRender = STATS_FEAT_STATION_HISTORY &&
        ConfigDword("features", "station_render", 0) ? 1 : 0;
    g_statsRuntimeFeatures.stationInteraction = STATS_FEAT_STATION_HISTORY &&
        ConfigDword("features", "station_interaction", 0) ? 1 : 0;
    // Per-day station FLOW metrics ride on the station history collector.
    g_statsRuntimeFeatures.stationFlow = STATS_FEAT_STATION_FLOW &&
        g_statsRuntimeFeatures.stationHistory &&
        ConfigDword("features", "station_flow", 1) ? 1 : 0;
    g_statsRuntimeFeatures.powerplant = STATS_FEAT_POWERPLANT &&
        ConfigDword("features", "powerplant", 0) ? 1 : 0;
    g_statsRuntimeFeatures.powerTooltips = g_statsRuntimeFeatures.powerplant &&
        ConfigDword("features", "power_tooltips", 1) ? 1 : 0;
    // The hook only draws. Every other family is collected without it, so switching it off
    // for a while leaves no hole in their history.
    g_statsRuntimeFeatures.universalPanelHook = STATS_FEAT_UNIVERSAL_PANELS &&
        ConfigDword("features", "universal_panel_hook", 0) ? 1 : 0;
    g_statsRuntimeFeatures.services = STATS_FEAT_SERVICES &&
        ConfigDword("features", "services", 0) ? 1 : 0;
    g_statsRuntimeFeatures.serviceTooltips = g_statsRuntimeFeatures.services &&
        ConfigDword("features", "service_tooltips", 1) ? 1 : 0;
    g_statsRuntimeFeatures.farms = STATS_FEAT_FARMS &&
        ConfigDword("features", "farms", 0) ? 1 : 0;
    g_statsRuntimeFeatures.farmTooltips = g_statsRuntimeFeatures.farms &&
        ConfigDword("features", "farm_tooltips", 1) ? 1 : 0;
    g_statsRuntimeFeatures.distributionOffice = STATS_FEAT_DISTRIBUTION &&
        ConfigDword("features", "distribution_office", 0) ? 1 : 0;
    g_statsRuntimeFeatures.distributionTooltips = g_statsRuntimeFeatures.distributionOffice &&
        ConfigDword("features", "distribution_tooltips", 1) ? 1 : 0;
    g_statsRuntimeFeatures.trashStands = STATS_FEAT_TRASH_STANDS &&
        ConfigDword("features", "trash_stands", 0) ? 1 : 0;
    g_statsRuntimeFeatures.trashTooltips = g_statsRuntimeFeatures.trashStands &&
        ConfigDword("features", "trash_tooltips", 1) ? 1 : 0;
    g_statsRuntimeFeatures.technicalServices = STATS_FEAT_TECHNICAL &&
        ConfigDword("features", "technical_services", 0) ? 1 : 0;
    g_statsRuntimeFeatures.technicalTooltips = g_statsRuntimeFeatures.technicalServices &&
        ConfigDword("features", "technical_tooltips", 1) ? 1 : 0;
    g_statsRuntimeFeatures.constructionOffice = STATS_FEAT_CONSTRUCTION &&
        ConfigDword("features", "construction_office", 0) ? 1 : 0;
    g_statsRuntimeFeatures.constructionTooltips = g_statsRuntimeFeatures.constructionOffice &&
        ConfigDword("features", "construction_tooltips", 1) ? 1 : 0;
    g_statsRuntimeFeatures.railOffice = STATS_FEAT_RAIL_OFFICE &&
        ConfigDword("features", "rail_distribution_office", 0) ? 1 : 0;
    g_statsRuntimeFeatures.railTooltips = g_statsRuntimeFeatures.railOffice &&
        ConfigDword("features", "rail_distribution_tooltips", 1) ? 1 : 0;
    // Collected on its own; the panels of the two offices only show a line of it.
    g_statsRuntimeFeatures.doJobTickets = STATS_FEAT_DO_JOB_TICKETS &&
        ConfigDword("features", "do_job_tickets", 0) ? 1 : 0;
    g_statsRuntimeFeatures.dashboard = STATS_FEAT_DASHBOARD &&
        ConfigDword("features", "dashboard", 1) ? 1 : 0;
    g_statsRuntimeFeatures.heatingplant = STATS_FEAT_HEATINGPLANT &&
        ConfigDword("features", "heatingplant", 0) ? 1 : 0;
    g_statsRuntimeFeatures.water = STATS_FEAT_WATER &&
        ConfigDword("features", "water", 0) ? 1 : 0;
    g_statsRuntimeFeatures.waterTooltips = g_statsRuntimeFeatures.water &&
        ConfigDword("features", "water_tooltips", 1) ? 1 : 0;
    g_statsRuntimeFeatures.prodline = STATS_FEAT_PRODLINE &&
        ConfigDword("features", "prodline", 0) ? 1 : 0;
    g_statsRuntimeFeatures.sewage = STATS_FEAT_SEWAGE &&
        ConfigDword("features", "sewage", 0) ? 1 : 0;
    g_statsRuntimeFeatures.vehicleRegistryProbe = STATS_FEAT_VEHICLE_REGISTRY_PROBE &&
        ConfigDword("features", "vehicle_registry_probe", 0) ? 1 : 0;
    // Milestone-0.5 RE discovery logging. No compile-time flag: the code must stay
    // reachable for the Distribution Office work, it is the runtime WRITE that is
    // off. Default 0 - see the LogDiscovery comment at the top of this file.
    g_statsRuntimeFeatures.discoveryLogging =
        ConfigDword("features", "discovery_logging", 0) ? 1 : 0;
    // Vehicle-side served/alight rides on the station-history collector's buckets.
    g_statsRuntimeFeatures.stationServedFlow = STATS_FEAT_STATION_SERVED_FLOW &&
        g_statsRuntimeFeatures.stationHistory &&
        ConfigDword("features", "station_served_flow", 1) ? 1 : 0;
    // Adjusted-workers/day rides on the served-flow collector.
    g_statsRuntimeFeatures.stationAdjustedWorkers = STATS_FEAT_STATION_ADJUSTED_WORKERS &&
        g_statsRuntimeFeatures.stationServedFlow &&
        ConfigDword("features", "station_adjusted_workers", 1) ? 1 : 0;
    // Hover tooltips on the station flow lanes.
    g_statsRuntimeFeatures.stationTooltips = STATS_FEAT_STATION_TOOLTIPS &&
        ConfigDword("features", "station_tooltips", 1) ? 1 : 0;
    // The same engine on the warehouse and factory panels. Each rides on its own
    // panel's renderer, so it is gated by that renderer's flag as well.
    // storage_tooltips is back to 1 (here AND in stats.ini). It was defaulted to 0
    // on SUSPICION after a "warehouse window will not open" report; that suspicion
    // is now EXONERATED by a controlled run with the flag ON and the per-domain
    // barrier accounting in place (build/tesmioloader.log, run started 10:48:40):
    //   'hover tooltips armed ... station=1 storage=1 factory=1'
    //   'STORAGE_HEALTH ... hook_calls=45158 panels=45158 render_faults=0 live=13'
    //   'storage tooltip hover probe ... boxes=80 barrier_ran=80 barrier_skipped=0'
    // i.e. warehouse windows opened normally, storage tooltip boxes DREW, and the
    // compositing barrier ran cleanly on the storage domain every single time.
    // See stats.ini for the full history including why the earlier bisect proved
    // nothing (it never actually ran with the flag ON).
    g_statsRuntimeFeatures.storageTooltips = STATS_FEAT_STORAGE_TOOLTIPS &&
        g_statsRuntimeFeatures.storageRender &&
        ConfigDword("features", "storage_tooltips", 1) ? 1 : 0;
    g_statsRuntimeFeatures.factoryTooltips = STATS_FEAT_FACTORY_TOOLTIPS &&
        ConfigDword("features", "factory_tooltips", 1) ? 1 : 0;
    // Warehouse lane culling. Rides on the warehouse renderer, because it is a
    // filter over that panel's lanes and nothing else. Default ON: the panel it
    // fixes is unreadable on a general-goods warehouse without it, it hides no
    // measurement (everything stays collected and archived), and it declines to
    // hide the last lane - see StorageCullSelfTest in stats_render.cpp.
    g_statsRuntimeFeatures.storageCullEmpty = STATS_FEAT_STORAGE_CULL &&
        g_statsRuntimeFeatures.storageRender &&
        ConfigDword("features", "storage_cull_empty", 1) ? 1 : 0;
    // Read-only panel-routing diagnostic. Independent of every render flag: its
    // whole job is to report panels no renderer of ours ever sees.
    g_statsRuntimeFeatures.panelSubjectProbe = STATS_FEAT_PANEL_SUBJECT_PROBE &&
        ConfigDword("features", "panel_subject_probe", 1) ? 1 : 0;
    // Avg bus fill (load factor) rides on the served-flow collector.
    g_statsRuntimeFeatures.stationBusFill = STATS_FEAT_STATION_BUS_FILL &&
        g_statsRuntimeFeatures.stationServedFlow &&
        ConfigDword("features", "station_bus_fill", 1) ? 1 : 0;
    // Carried past (aboard on arrival minus alighted here) rides on served-flow.
    g_statsRuntimeFeatures.stationCarriedThrough = STATS_FEAT_STATION_CARRIED_THROUGH &&
        g_statsRuntimeFeatures.stationServedFlow &&
        ConfigDword("features", "station_carried_through", 1) ? 1 : 0;
    // Read-only MINE offset-validation probe. Independent of every other lane and
    // OFF by default: the coordinator enables it deliberately for one run.
    g_statsRuntimeFeatures.mineProbe = STATS_FEAT_MINE_PROBE &&
        ConfigDword("features", "mine_probe", 0) ? 1 : 0;
    // Read-only type-70 offset/census probe. Independent, diagnostic, and OFF
    // until the coordinator deliberately enables one evidence run.
    g_statsRuntimeFeatures.heatProbe = STATS_FEAT_HEAT_PROBE &&
        ConfigDword("features", "heat_probe", 0) ? 1 : 0;
    g_statsRuntimeFeatures.heatTransactionProbe = STATS_FEAT_HEAT_TRANSACTION_PROBE &&
        ConfigDword("features", "heat_transaction_probe", 0) ? 1 : 0;
    g_statsRuntimeFeatures.heatHistory = STATS_FEAT_HEAT_HISTORY &&
        ConfigDword("features", "heat_history", 0) ? 1 : 0;
    g_statsRuntimeFeatures.heatRender = STATS_FEAT_HEAT_HISTORY &&
        g_statsRuntimeFeatures.heatHistory &&
        ConfigDword("features", "heat_render", 0) ? 1 : 0;
    g_statsRuntimeFeatures.heatTooltips = STATS_FEAT_HEAT_TOOLTIPS &&
        g_statsRuntimeFeatures.heatRender &&
        ConfigDword("features", "heat_tooltips", 0) ? 1 : 0;
    // Slice M-1: per-mine daily extraction. Collector and renderer are separate
    // flags, both OFF until a validated live run; the panel lane additionally
    // requires the collector, because there is nothing honest to draw without it.
    g_statsRuntimeFeatures.mineHistory = STATS_FEAT_MINE_HISTORY &&
        ConfigDword("features", "mine_history", 0) ? 1 : 0;
    g_statsRuntimeFeatures.mineRender = STATS_FEAT_MINE_HISTORY &&
        g_statsRuntimeFeatures.mineHistory &&
        ConfigDword("features", "mine_render", 0) ? 1 : 0;
    g_statsRuntimeFeatures.mineTooltips = STATS_FEAT_MINE_HISTORY &&
        g_statsRuntimeFeatures.mineRender &&
        ConfigDword("features", "mine_tooltips", 1) ? 1 : 0;
    g_statsRuntimeFeatures.mineInteraction = STATS_FEAT_MINE_HISTORY &&
        g_statsRuntimeFeatures.mineRender &&
        ConfigDword("features", "mine_interaction", 1) ? 1 : 0;
    g_electricCalibrationEnabled = g_statsRuntimeFeatures.electricityCalibration;
    if (g_reportMs < 1000) g_reportMs = 1000;
    if (g_recipeEntrySize < sizeof(void*) + sizeof(float) || g_recipeEntrySize > 0x100)
        g_recipeEntrySize = DEFAULT_RECIPE_ENTRY_SIZE;
    if (g_descriptorStride < 0x100 || g_descriptorStride > 0x10000) g_descriptorStride = 0xE98;
    if (g_descriptorName > g_descriptorStride - DEFINITION_NAME_CAPACITY) g_descriptorName = 0;
    if (g_epsilon < 0.0f) g_epsilon = 0.00001f;

    char expect[256];
    H->configString("plugins\\stats.ini", "hook", "dispatcher_expect", expect, sizeof(expect),
                    "48 8B C4 55 41 54 41 55 41 56 41 57 48 8D A8 78 FA FF FF");
    if (!ParseHexBytes(expect, g_dispatchExpect, sizeof(g_dispatchExpect), &g_dispatchStolen) ||
        g_dispatchStolen != sizeof(kDefaultDispatchExpect))
    {
        memcpy(g_dispatchExpect, kDefaultDispatchExpect, sizeof(kDefaultDispatchExpect));
        g_dispatchStolen = sizeof(kDefaultDispatchExpect);
        Logf("stats M0.5 invalid dispatcher_expect; using verified default");
    }
}

static bool ReadRawDefinitionName(const BYTE* source, char* out);
#if STATS_FEAT_STORAGE_HISTORY
static void ResolveStorageWaterDescriptors(BYTE* begin, BYTE* end)
{
    static BYTE* water;
    static BYTE* usageWater;
    if ((water && usageWater) || !begin || !end || end < begin || !g_resourceStride) return;
    size_t bytes = (size_t)(end - begin);
    if (bytes % g_resourceStride != 0 || bytes / g_resourceStride > 1024 ||
        (bytes && !ReadablePtr(begin, bytes))) return;
    int count = (int)(bytes / g_resourceStride);
    for (int index = 0; index < count && (!water || !usageWater); index++)
    {
        BYTE* descriptor = begin + (size_t)index * g_resourceStride;
        char name[DEFINITION_NAME_CAPACITY];
        if (!ReadRawDefinitionName(descriptor, name)) continue;
        if (!water && strcmp(name, "water") == 0) water = descriptor;
        else if (!usageWater && strcmp(name, "usagewater") == 0) usageWater = descriptor;
    }
    StorageHistorySetNativeWaterDescriptors(water, usageWater);
}

static void BeginStorageDispatch(const ProbeSnapshot* snapshot, LONG64 tick,
                                 bool contextReady, double elapsedWeight)
{
    StorageDispatchContext context = {};
    context.loadState = contextReady ? g_m1ActiveLoadState : 0;
    context.observationTick = tick;
    context.contextSettled = contextReady ? 1 : 0;
    context.year = snapshot ? snapshot->year : -1;
    context.day = snapshot ? snapshot->dayOfYear : -1;
    context.elapsedWeight = elapsedWeight;
    if (contextReady)
    {
        strcpy_s(context.folder, sizeof(context.folder), g_m1ActiveFolder);
        strcpy_s(context.epoch, sizeof(context.epoch), g_m1ActiveEpoch);
    }
    StorageHistoryBeginDispatch(&context);
}

static void RecordIncompleteStorageWalk(const ProbeSnapshot* snapshot, LONG64 tick)
{
    LONG64 confirmed = InterlockedCompareExchange64(&g_confirmedLoadState, 0, 0);
    bool active = g_m1ActiveLoadState != 0 && g_pendingLoadState == 0 &&
                  g_boundLoadState == g_m1ActiveLoadState && confirmed == g_boundLoadState &&
                  g_m1ActiveFolder[0] && g_m1ActiveEpoch[0];
    if (!active) return;
    BeginStorageDispatch(snapshot, tick, active, NAN);
    StorageHistoryEndDispatch();
}
#endif

#if STATS_FEAT_STATION_HISTORY
static void BeginStationDispatch(const ProbeSnapshot* snapshot, LONG64 tick,
                                 bool contextReady, double elapsedWeight)
{
    StationDispatchContext context = {};
    context.loadState = contextReady ? g_m1ActiveLoadState : 0;
    context.observationTick = tick;
    context.contextSettled = contextReady ? 1 : 0;
    context.year = snapshot ? snapshot->year : -1;
    context.day = snapshot ? snapshot->dayOfYear : -1;
    context.elapsedWeight = elapsedWeight;
    if (contextReady)
    {
        strcpy_s(context.folder, sizeof(context.folder), g_m1ActiveFolder);
        strcpy_s(context.epoch, sizeof(context.epoch), g_m1ActiveEpoch);
    }
    StationHistoryBeginDispatch(&context);
}

static void RecordIncompleteStationWalk(const ProbeSnapshot* snapshot, LONG64 tick)
{
    LONG64 confirmed = InterlockedCompareExchange64(&g_confirmedLoadState, 0, 0);
    bool active = g_m1ActiveLoadState != 0 && g_pendingLoadState == 0 &&
                  g_boundLoadState == g_m1ActiveLoadState && confirmed == g_boundLoadState &&
                  g_m1ActiveFolder[0] && g_m1ActiveEpoch[0];
    if (!active) return;
    BeginStationDispatch(snapshot, tick, active, NAN);
    StationHistoryEndDispatch();
}
#endif

#if STATS_FEAT_WATER
static void BeginWaterDispatch(const ProbeSnapshot* snapshot, LONG64 tick,
                               bool contextReady, double elapsedWeight)
{
    WaterDispatchContext context = {};
    context.loadState = contextReady ? g_m1ActiveLoadState : 0;
    context.observationTick = tick;
    context.contextSettled = contextReady ? 1 : 0;
    context.year = snapshot ? snapshot->year : -1;
    context.day = snapshot ? snapshot->dayOfYear : -1;
    context.elapsedWeight = elapsedWeight;
    if (contextReady)
    {
        strcpy_s(context.folder, sizeof(context.folder), g_m1ActiveFolder);
        strcpy_s(context.epoch, sizeof(context.epoch), g_m1ActiveEpoch);
    }
    WaterHistoryBeginDispatch(&context);
}

static void RecordIncompleteWaterWalk(const ProbeSnapshot* snapshot, LONG64 tick)
{
    LONG64 confirmed = InterlockedCompareExchange64(&g_confirmedLoadState, 0, 0);
    bool active = g_m1ActiveLoadState != 0 && g_pendingLoadState == 0 &&
                  g_boundLoadState == g_m1ActiveLoadState && confirmed == g_boundLoadState &&
                  g_m1ActiveFolder[0] && g_m1ActiveEpoch[0];
    if (!active) return;
    BeginWaterDispatch(snapshot, tick, active, NAN);
    WaterHistoryEndDispatch();
}
#endif

static void BeginPanelFamilies(const ProbeSnapshot* snapshot, bool contextReady, double elapsedWeight)
{
    LaneDispatchContext context = {};
    context.loadState = contextReady ? g_m1ActiveLoadState : 0;
    context.contextSettled = contextReady ? 1 : 0;
    context.year = snapshot->year;
    context.day = snapshot->dayOfYear;
    context.elapsedWeight = elapsedWeight;
    if (contextReady)
    {
        strcpy_s(context.folder, sizeof(context.folder), g_m1ActiveFolder);
        strcpy_s(context.epoch, sizeof(context.epoch), g_m1ActiveEpoch);
    }
    StatsPerfMeasure(PERF_PANELS, [&] { PanelFamiliesBeginDispatch(&context); });
    StatsPerfMeasure(PERF_TICKETS, [&] { DoJobTicketsBeginDispatch(&context); });
}

// The job tickets are told whatever the families are.
static void PanelsObserve(void* building, void* typeDesc, int type, const PanelTransactions* transactions)
{
    StatsPerfMeasure(PERF_PANELS, [&] { PanelFamiliesObserve(building, typeDesc, type, transactions); });
    StatsPerfMeasure(PERF_TICKETS, [&] { DoJobTicketsObserve(building, typeDesc, type); });
}

static void PanelsRecordUnread(void* building, int type)
{
    StatsPerfMeasure(PERF_PANELS, [&] { PanelFamiliesRecordUnread(building, type); });
    StatsPerfMeasure(PERF_TICKETS, [&] { DoJobTicketsRecordUnread(building, type); });
}

static void PanelsEndDispatch(void)
{
    StatsPerfMeasure(PERF_PANELS, [&] { PanelFamiliesEndDispatch(); });
    StatsPerfMeasure(PERF_TICKETS, [&] { DoJobTicketsEndDispatch(); });
}

static void RecordIncompletePanelWalk(const ProbeSnapshot* snapshot)
{
    LONG64 confirmed = InterlockedCompareExchange64(&g_confirmedLoadState, 0, 0);
    bool active = g_m1ActiveLoadState != 0 && g_pendingLoadState == 0 &&
                  g_boundLoadState == g_m1ActiveLoadState && confirmed == g_boundLoadState &&
                  g_m1ActiveFolder[0] && g_m1ActiveEpoch[0];
    BeginPanelFamilies(snapshot, active, NAN); // told of an unsettled context too, so it shows nothing
    PanelsEndDispatch();
}

#if STATS_FEAT_HEAT_HISTORY
static void BeginHeatDispatch(const ProbeSnapshot* snapshot, LONG64 tick,
                              bool contextReady, double elapsedWeight)
{
    HeatDispatchContext context = {};
    context.loadState = contextReady ? g_m1ActiveLoadState : 0;
    context.observationTick = tick;
    context.contextSettled = contextReady ? 1 : 0;
    context.year = snapshot ? snapshot->year : -1;
    context.day = snapshot ? snapshot->dayOfYear : -1;
    context.elapsedWeight = elapsedWeight;
    if (contextReady)
    {
        strcpy_s(context.folder, sizeof(context.folder), g_m1ActiveFolder);
        strcpy_s(context.epoch, sizeof(context.epoch), g_m1ActiveEpoch);
    }
    HeatHistoryBeginDispatch(&context);
}

static void RecordIncompleteHeatWalk(const ProbeSnapshot* snapshot, LONG64 tick)
{
    LONG64 confirmed = InterlockedCompareExchange64(&g_confirmedLoadState, 0, 0);
    bool active = g_m1ActiveLoadState != 0 && g_pendingLoadState == 0 &&
                   g_boundLoadState == g_m1ActiveLoadState && confirmed == g_boundLoadState &&
                   g_m1ActiveFolder[0] && g_m1ActiveEpoch[0];
    if (!active) return;
    HeatDispatchContext context = {};
    context.loadState = g_m1ActiveLoadState;
    context.observationTick = tick;
    context.contextSettled = 1;
    context.year = snapshot ? snapshot->year : -1;
    context.day = snapshot ? snapshot->dayOfYear : -1;
    context.elapsedWeight = NAN;
    strcpy_s(context.folder, sizeof(context.folder), g_m1ActiveFolder);
    strcpy_s(context.epoch, sizeof(context.epoch), g_m1ActiveEpoch);
    HeatHistoryRecordIncomplete(&context);
}
#endif

#if STATS_FEAT_MINE_HISTORY
static void BeginMineDispatch(const ProbeSnapshot* snapshot, LONG64 tick,
                              bool contextReady, double elapsedWeight)
{
    MineDispatchContext context = {};
    context.loadState = contextReady ? g_m1ActiveLoadState : 0;
    context.observationTick = tick;
    context.contextSettled = contextReady ? 1 : 0;
    context.year = snapshot ? snapshot->year : -1;
    context.day = snapshot ? snapshot->dayOfYear : -1;
    // elapsedWeight IS the tick scale: PowerTime(step) / production period (60s).
    // On a mine, building+0xDDC is already an absolute rate per workday, so
    // rate * elapsedWeight is the quantity extracted this tick. There is no
    // second multiply by the recipe rate - that is the factory's formula.
    context.elapsedWeight = elapsedWeight;
    if (contextReady)
    {
        strcpy_s(context.folder, sizeof(context.folder), g_m1ActiveFolder);
        strcpy_s(context.epoch, sizeof(context.epoch), g_m1ActiveEpoch);
    }
    MineHistoryBeginDispatch(&context);
}

static void RecordIncompleteMineWalk(const ProbeSnapshot* snapshot, LONG64 tick)
{
    LONG64 confirmed = InterlockedCompareExchange64(&g_confirmedLoadState, 0, 0);
    bool active = g_m1ActiveLoadState != 0 && g_pendingLoadState == 0 &&
                  g_boundLoadState == g_m1ActiveLoadState && confirmed == g_boundLoadState &&
                  g_m1ActiveFolder[0] && g_m1ActiveEpoch[0];
    if (!active) return;
    BeginMineDispatch(snapshot, tick, active, NAN);
    MineHistoryEndDispatch();
}
#endif

static bool ReadPointerVectorCount(BYTE* object, DWORD beginOffset, DWORD endOffset, int* count)
{
    if (!StatsSampleRange(object + beginOffset, sizeof(void*)) ||
        !StatsSampleRange(object + endOffset, sizeof(void*))) return false;
    BYTE* begin = *(BYTE**)(object + beginOffset);
    BYTE* end = *(BYTE**)(object + endOffset);
    ULONG_PTR a = (ULONG_PTR)begin;
    ULONG_PTR b = (ULONG_PTR)end;
    if ((!begin && !end)) { *count = 0; return true; }
    if (!begin || !end || b < a || ((b - a) % sizeof(void*)) != 0 || b - a > 0x100000) return false;
    *count = (int)((b - a) / sizeof(void*));
    return true;
}

static int ResourceIndex(BYTE* resource, BYTE* resourceBegin, BYTE* resourceEnd)
{
    ULONG_PTR p = (ULONG_PTR)resource;
    ULONG_PTR a = (ULONG_PTR)resourceBegin;
    ULONG_PTR b = (ULONG_PTR)resourceEnd;
    if (!resource || !resourceBegin || !resourceEnd || p < a || p >= b || !g_resourceStride) return -1;
    ULONG_PTR delta = p - a;
    if ((delta % g_resourceStride) != 0) return -1;
    return (int)(delta / g_resourceStride);
}

static bool ReadRawDefinitionName(const BYTE* source, char* out)
{
    out[0] = 0;
    if (!source || !StatsSampleRange(source, DEFINITION_NAME_CAPACITY)) return false;
    const BYTE* terminator = (const BYTE*)memchr(source, 0, DEFINITION_NAME_CAPACITY);
    if (!terminator || terminator == source) return false;
    size_t length = (size_t)(terminator - source);
    memcpy(out, source, length);
    out[length] = 0;
    return true;
}

#if STATS_FEAT_WATER
// Where the 2026-11-24 registry keeps the two water resources. Taken from the one
// table that was read out of that build, so an insertion there cannot leave these
// behind the way the literals 44/45 were left behind by the four fuels added at 29.
static constexpr bool SameResourceName(const char* left, const char* right)
{
    while (*left && *left == *right) { ++left; ++right; }
    return *left == *right;
}
static constexpr int NativeResourceSlot(const char* name)
{
    for (int i = 0; i < M1_RESOURCE_COUNT; ++i)
        if (SameResourceName(kM1ResourceNames[i], name)) return i;
    return -1;
}
static constexpr int kNativeWaterSlot = NativeResourceSlot("water");
static constexpr int kNativeUsageWaterSlot = NativeResourceSlot("usagewater");
static_assert(kNativeWaterSlot == 48 && kNativeUsageWaterSlot == 49,
              "water resource slots differ from the 2026-11-24 registry");

// Both or neither. The slot says where to look; the name has to agree.
static bool FindNativeWaterDescriptors(BYTE* begin, BYTE* end, BYTE** water, BYTE** usageWater)
{
    *water = *usageWater = NULL;
    if (!begin || !end || end < begin || !g_resourceStride) return false;
    size_t bytes = (size_t)(end - begin);
    size_t count = bytes / g_resourceStride;
    if (bytes % g_resourceStride != 0 || count <= (size_t)kNativeUsageWaterSlot ||
        count > 1024 || !ReadablePtr(begin, bytes)) return false;
    BYTE* waterCandidate = begin + (size_t)kNativeWaterSlot * g_resourceStride;
    BYTE* usageCandidate = begin + (size_t)kNativeUsageWaterSlot * g_resourceStride;
    char waterName[DEFINITION_NAME_CAPACITY];
    char usageName[DEFINITION_NAME_CAPACITY];
    if (!ReadRawDefinitionName(waterCandidate, waterName) ||
        !ReadRawDefinitionName(usageCandidate, usageName) ||
        strcmp(waterName, "water") != 0 || strcmp(usageName, "usagewater") != 0) return false;
    *water = waterCandidate;
    *usageWater = usageCandidate;
    return true;
}

static void ResolveWaterProbeDescriptors(BYTE* begin, BYTE* end)
{
    BYTE* water = NULL;
    BYTE* usageWater = NULL;
    if (g_statsRuntimeFeatures.water) FindNativeWaterDescriptors(begin, end, &water, &usageWater);
    WaterPanelProbeSetNativeDescriptors(water, usageWater);
    WaterHistorySetNativeDescriptors(water, usageWater);
}
#endif

static unsigned long long ResourceNameKey(const char* name)
{
    unsigned long long hash = 1469598103934665603ULL;
    for (size_t i = 0; name[i]; i++)
    {
        hash ^= (unsigned char)name[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

static bool ResourceNameJsonSafe(const char* name)
{
    for (size_t i = 0; name[i]; i++)
    {
        unsigned char c = (unsigned char)name[i];
        if (c < 32 || c == '"' || c == '\\') return false;
    }
    return true;
}

static int ResourceUnitKind(BYTE* resource, const char* name, int resourceIndex)
{
    if (!resource || !StatsSampleRange(resource + 0x44, sizeof(int))) return STATS_UNIT_UNKNOWN;
    int sentinel = *(int*)(resource + 0x44);
    if (sentinel == -2) return STATS_UNIT_ELECTRIC;
    if (sentinel == -5) return STATS_UNIT_HEAT;
    if (sentinel == -1 || sentinel == -3 || sentinel == -4) return STATS_UNIT_COUNT;
    if (strcmp(name, "water") == 0 || strcmp(name, "usagewater") == 0)
        return STATS_UNIT_VOLUME;
    if ((resourceIndex >= 0 && resourceIndex <= 60) ||
        strcmp(name, "waste_mixed") == 0 || strcmp(name, "service_material") == 0)
        return STATS_UNIT_MASS;
    return STATS_UNIT_UNKNOWN;
}

static int ReadRecipes(BYTE* typeDesc, DWORD offset, BYTE* resourceBegin, BYTE* resourceEnd,
                       RecipeSample* out, int* invalid)
{
    if (!StatsSampleRange(typeDesc + offset, sizeof(BYTE*) * 2)) { (*invalid)++; return 0; }
    BYTE* begin = *(BYTE**)(typeDesc + offset);
    BYTE* end = *(BYTE**)(typeDesc + offset + sizeof(BYTE*));
    ULONG_PTR a = (ULONG_PTR)begin;
    ULONG_PTR b = (ULONG_PTR)end;
    if (!begin && !end) return 0;
    if (!begin || !end || b < a || ((b - a) % g_recipeEntrySize) != 0 || b - a > 0x10000 ||
        !StatsSampleRange(begin, (size_t)(b - a)))
    {
        (*invalid)++;
        return 0;
    }

    int total = (int)((b - a) / g_recipeEntrySize);
    int stored = total < MAX_RECIPES ? total : MAX_RECIPES;
    for (int i = 0; i < stored; i++)
    {
        BYTE* entry = begin + i * g_recipeEntrySize;
        BYTE* resource = *(BYTE**)entry;
        out[i].resourcePointer = resource;
        out[i].resource = ResourceIndex(resource, resourceBegin, resourceEnd);
        out[i].rate = *(float*)(entry + sizeof(void*));
        char resourceName[DEFINITION_NAME_CAPACITY];
        if (!ReadRawDefinitionName(resource, resourceName) || !ResourceNameJsonSafe(resourceName) ||
            strlen(resourceName) >= sizeof(out[i].resourceName))
        {
            out[i].resourceName[0] = 0;
            out[i].resourceKey = 0;
            out[i].unitKind = STATS_UNIT_UNKNOWN;
            (*invalid)++;
        }
        else
        {
            strcpy_s(out[i].resourceName, sizeof(out[i].resourceName), resourceName);
            out[i].resourceKey = ResourceNameKey(resourceName);
            out[i].unitKind = ResourceUnitKind(resource, resourceName, out[i].resource);
        }
        if (out[i].resource < 0 && !out[i].resourceKey) (*invalid)++;
    }
    if (total > MAX_RECIPES) (*invalid) += total - MAX_RECIPES;
    return stored;
}

static void CopyTransactionSample(FactorySample* sample)
{
    sample->transactionComplete =
        InterlockedCompareExchange(&g_transactionCaptureEnabled, 0, 0) ? 1 : 0;
    TransactionFactory* captured = CapturedTransactionFactory((BYTE*)sample->building);
    if ((!captured && g_transactionFrame.incomplete) || g_transactionFrame.unattributed)
    {
        sample->transactionNotCaptured = 1;
        sample->transactionComplete = 0;
    }
    if (captured)
    {
        sample->transactionObserved = 1;
        sample->transactionComplete = captured->complete && !g_transactionFrame.unattributed;
        sample->transactionApplyCount = captured->applyCount;
        for (int metric = 0; metric < captured->resourceCount; metric++)
        {
            TransactionResource* resource = &captured->resources[metric];
            for (int recipe = 0; recipe < sample->productionCount; recipe++)
                if (sample->production[recipe].resourcePointer == resource->resource)
                {
                    sample->acceptedProductionObserved[recipe] = 1;
                    sample->acceptedProduction[recipe] += resource->produced;
                    break;
                }
            for (int recipe = 0; recipe < sample->consumptionCount; recipe++)
                if (sample->consumption[recipe].resourcePointer == resource->resource)
                {
                    sample->acceptedConsumptionObserved[recipe] = 1;
                    sample->acceptedConsumption[recipe] += resource->consumed;
                    break;
                }
        }
    }
}

#if STATS_FEAT_HEAT_HISTORY
static void CopyHeatAcceptedSample(BYTE* building, HeatAcceptedSample* out)
{
    memset(out, 0, sizeof(*out));
    out->hookInstalled = InterlockedCompareExchange(&g_transactionCaptureEnabled, 0, 0) ? 1 : 0;
    out->frameIncomplete = g_transactionFrame.incomplete;
    TransactionFactory* captured = CapturedTransactionFactory(building);
    if (captured)
    {
        out->observed = captured->callsite1ApplyCount > 0 ? 1 : 0;
        out->complete = captured->callsite1Complete && !g_transactionFrame.unattributed;
        out->applyCount = captured->callsite1ApplyCount;
        // Diagnostic only, and deliberately NOT call-site filtered. Attribution
        // still uses call site 1 alone; these two say whether the game applied
        // anything at all for this building this tick, so the heat collector can
        // separate an idle plant from a transaction we are not looking at.
        out->frameRecordFound = 1;
        out->totalApplyCount = captured->applyCount;
        for (int resource = 0; resource < captured->resourceCount &&
             out->resourceCount < HEAT_HISTORY_RESOURCE_CAP; ++resource)
        {
            if (!captured->resources[resource].callsite1Observed) continue;
            HeatAcceptedResource* target = &out->resources[out->resourceCount++];
            target->resource = captured->resources[resource].resource;
            target->produced = captured->resources[resource].callsite1Produced;
            target->consumed = captured->resources[resource].callsite1Consumed;
        }
    }
}
#endif

// Both call sites: the second applies what was left over when the first had to be cut down.
static_assert(PANEL_TRANSACTION_CAPACITY >= TX_RESOURCE_CAPACITY, "a plant's transactions do not fit");
static void CopyPanelTransactions(BYTE* building, PanelTransactions* out)
{
    out->count = 0;
    const TransactionFactory* captured = CapturedTransactionFactory(building);
    out->known = InterlockedCompareExchange(&g_transactionCaptureEnabled, 0, 0) &&
                 !g_transactionFrame.unattributed &&
                 (captured ? captured->complete : !g_transactionFrame.incomplete) ? 1 : 0;
    if (!out->known || !captured) return;
    for (int i = 0; i < captured->resourceCount; ++i)
    {
        out->items[out->count].resource = captured->resources[i].resource;
        out->items[out->count].produced = captured->resources[i].produced;
        out->items[out->count++].consumed = captured->resources[i].consumed;
    }
}

// The factory panel builds a temporary list of blocked outputs (0x7D7947),
// not a persistent warning byte on the building. For a waste output it tests
// sum(entries) + 0.01 t against the selected store's size (0x1940BF..194121).
// Mirror that test for on-site output candidates only. The native selector
// skips imports and workers' small/big bins (0x1B3374 -> 0x1B329C). It can
// also find room elsewhere, so this is evidence of a limit, not proof.
#define FACTORY_STORE_IMPORT 0x84
#define FACTORY_STORE_SORT   0x88
#define FACTORY_WASTE_MARGIN 0.01f

// Industrial water is a mixture, not two independent goods. Factory panel
// 7D8F70..7D9019 and simulation 1904B0..1905A4 (../verify_rvas.py).
// Compare against one step at rated demand; this is not metered pipe flow.
// The ordinary transaction vector omits water and +1310 includes sewage.
static void ReadFactoryWater(FactorySample* sample, const BYTE* game, const BYTE* type,
                             double tickScale)
{
    if (!sample->recipesValid || !sample->consumptionCount) return;
    __try
    {
        if (!StatsSampleRange(game + 0x5DC, sizeof(int)) || !*(const int*)(game + 0x5DC) ||
            !StatsSampleRange(game + 0xC428, 2 * sizeof(void*))) return;
        const BYTE* water = *(BYTE* const*)(game + 0xC428);
        const BYTE* used = *(BYTE* const*)(game + 0xC430);
        if (!water || !used || water == used) return;
        double rate = 0.0;
        for (int i = 0; i < sample->consumptionCount; ++i)
            if (sample->consumption[i].resourcePointer == water)
                rate += sample->consumption[i].rate;
        if (!(rate > 0.0) || !_finite(rate)) return; // no worker-only drinking tanks
        sample->waterRate = rate;
        const double demand = rate * tickScale;
        const BYTE* building = (const BYTE*)sample->building;
        if (!StatsSampleRange(building + 0x970, 3 * sizeof(void*)) ||
            !StatsSampleRange(type + 0x950, 0xA4C - 0x950)) return;
        const float minimum = *(const float*)(type + 0x950);
        if (!_finite(minimum) || minimum > 1.0f) return;
        const bool dedicated = type[0x959] != 0;
        const int automatic = *(const int*)(type + 0xA48);
        const ULONG_PTR* stores = (const ULONG_PTR*)(building + 0x970);
        const ULONG_PTR first = stores[0], end = stores[1];
        if (!first || first >= end || end > stores[2] || (end - first) % PF_S_STRIDE ||
            (end - first) / PF_S_STRIDE > STOCK_RECORD_CAPACITY ||
            !StatsSampleRange((const void*)first, end - first)) return;
        bool observed = false, enough = false;
        double quality = -1.0;
        for (ULONG_PTR p = first; p < end; p += PF_S_STRIDE)
        {
            const BYTE* store = (const BYTE*)p;
            if (!store[FACTORY_STORE_IMPORT] || *(const int*)(store + PF_S_KIND) != PF_S_KIND_WATER)
                continue;
            if (dedicated && (*(const int*)(store + FACTORY_STORE_SORT) == 20 ||
                (int)((p - first) / PF_S_STRIDE) == automatic)) continue;
            const float capacity = *(const float*)(store + PF_S_CAPACITY);
            const ULONG_PTR* entries = (const ULONG_PTR*)store;
            const BYTE* pair = (const BYTE*)entries[0];
            if (!_finite(capacity) || !(capacity > 0.0f) || !pair || entries[0] > entries[1] ||
                entries[1] > entries[2] || entries[1] - entries[0] != 2 * PF_S_ENTRY_STRIDE ||
                !StatsSampleRange(pair, 2 * PF_S_ENTRY_STRIDE) || *(BYTE* const*)pair != water ||
                *(BYTE* const*)(pair + PF_S_ENTRY_STRIDE) != used) return;
            const float a = *(const float*)(pair + 8), b = *(const float*)(pair + 0x18);
            if (!_finite(a) || !_finite(b) || a < 0 || b < 0 || !_finite(a + b)) return;
            observed = true;
            const float volume = a + b;
            if (!volume) continue; // the game's empty-tank default of 100% is not a measurement
            const float ratio = a / volume;
            // Match the first usable tank. If none qualifies, report quality
            // from the first wet tank so the reason for the shortage is visible.
            if (quality < 0.0) quality = ratio;
            if (ratio < minimum) continue;
            quality = ratio;
            sample->usableWater = volume;
            enough = volume >= demand;
            break;
        }
        sample->waterObserved = observed;
        sample->waterLow = !enough;
        sample->waterQualityObserved = quality >= 0.0;
        sample->waterQualityPercent = (float)(100.0 * quality);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {} // missing evidence must not cost the production day
}

static void CollectRecipeStocks(FactorySample* sample)
{
    BYTE* building = (BYTE*)sample->building;
    if (!building || !StatsSampleRange(building + 0x970, sizeof(BYTE*) * 3)) return;
    BYTE* begin = *(BYTE**)(building + 0x970);
    BYTE* end = *(BYTE**)(building + 0x978);
    BYTE* capacity = *(BYTE**)(building + 0x980);
    ULONG_PTR a = (ULONG_PTR)begin;
    ULONG_PTR b = (ULONG_PTR)end;
    ULONG_PTR c = (ULONG_PTR)capacity;
    if ((!begin && (end || capacity)) || a > b || b > c ||
        ((b - a) % 0xE0) != 0 || (b - a) / 0xE0 > STOCK_RECORD_CAPACITY ||
        (b > a && !StatsSampleRange(begin, (size_t)(b - a))))
        return;

    unsigned char matches[MAX_RECIPES] = {};
    unsigned char outputMatches[MAX_RECIPES] = {};
    bool wasteFull = false;
    int totalEntries = 0;
    int storageCount = (int)((b - a) / 0xE0);
    for (int storageIndex = 0; storageIndex < storageCount; storageIndex++)
    {
        BYTE* storage = begin + (size_t)storageIndex * 0xE0;
        float storageCapacity = *(float*)(storage + 0x8C);
        if (!_finite(storageCapacity) || storageCapacity < 0.0f) return;
        BYTE* entries = *(BYTE**)(storage + 0x00);
        BYTE* entriesEnd = *(BYTE**)(storage + 0x08);
        BYTE* entriesCapacity = *(BYTE**)(storage + 0x10);
        ULONG_PTR e0 = (ULONG_PTR)entries;
        ULONG_PTR e1 = (ULONG_PTR)entriesEnd;
        ULONG_PTR e2 = (ULONG_PTR)entriesCapacity;
        if ((!entries && (entriesEnd || entriesCapacity)) || e0 > e1 || e1 > e2 ||
            ((e1 - e0) % 0x10) != 0 || (e1 - e0) / 0x10 > STOCK_ENTRY_CAPACITY ||
            totalEntries + (int)((e1 - e0) / 0x10) > STOCK_TOTAL_ENTRY_CAPACITY ||
            (e1 > e0 && !StatsSampleRange(entries, (size_t)(e1 - e0))))
            return;
        int entryCount = (int)((e1 - e0) / 0x10);
        totalEntries += entryCount;
        const int sort = *(int*)(storage + FACTORY_STORE_SORT);
        const bool wasteOutput = *(int*)(storage + PF_S_KIND) == PF_S_KIND_REFUSE &&
            !storage[FACTORY_STORE_IMPORT] && sort != 5 && sort != 6;
        float waste = 0.0f;
        for (int entryIndex = 0; entryIndex < entryCount; entryIndex++)
        {
            BYTE* entry = entries + (size_t)entryIndex * 0x10;
            BYTE* resource = *(BYTE**)entry;
            float amount = *(float*)(entry + 8);
            if (!resource || !_finite(amount) || amount < 0.0f) return;
            if (wasteOutput) waste += amount;
            for (int recipe = 0; recipe < sample->consumptionCount; recipe++)
                if (sample->consumption[recipe].resourcePointer == resource)
                {
                    if (matches[recipe] < 255) matches[recipe]++;
                    sample->inputStock[recipe] += amount;
                }
            for (int recipe = 0; recipe < sample->productionCount; recipe++)
                if (sample->production[recipe].resourcePointer == resource)
                {
                    if (outputMatches[recipe] < 255) outputMatches[recipe]++;
                    sample->outputStock[recipe] += amount;
                    sample->outputStockCapacity[recipe] += storageCapacity;
                }
        }
        if (wasteOutput && storageCapacity > 0.0f && waste > 0.0f && _finite(waste) &&
            waste + FACTORY_WASTE_MARGIN >= storageCapacity) wasteFull = true;
    }
    sample->wasteFull = wasteFull;
    sample->stockComplete = 1;
    ConnectedStock::Graph graph;
    if (sample->consumptionCount) ConnectedStock::Collect(building, graph);
    for (int recipe = 0; recipe < sample->consumptionCount; recipe++)
    {
        if (matches[recipe] != 1) sample->inputStock[recipe] = 0.0;
        // A connected store cannot resolve ambiguous on-site stock, even if it is empty.
        if (matches[recipe] > 1) { sample->stockObserved[recipe] = 0; continue; }
        const auto supply = ConnectedStock::Read(graph, sample->consumption[recipe].resourcePointer, true);
        sample->stockObserved[recipe] = matches[recipe] == 1 || supply.found;
        sample->inputStock[recipe] += supply.quantity;
    }
    for (int recipe = 0; recipe < sample->productionCount; recipe++)
    {
        sample->outputStockObserved[recipe] = outputMatches[recipe] == 1 ? 1 : 0;
        if (outputMatches[recipe] != 1)
        {
            sample->outputStock[recipe] = 0.0;
            sample->outputStockCapacity[recipe] = 0.0;
        }
    }
}

// Optional storage and voltage can disappear independently of the factory.
// Stock flags are committed only after the entire on-site scan succeeds.
static void ReadRecipeStocks(FactorySample* sample)
{
    __try { CollectRecipeStocks(sample); }
    __except (EXCEPTION_EXECUTE_HANDLER) { sample->stockComplete = 0; }
}

static void ReadVoltage(FactorySample* sample, const BYTE* voltage)
{
    if (!StatsSampleRange(voltage, sizeof(float))) return;
    __try
    {
        sample->voltage = *(const float*)voltage;
        sample->voltageValid = _finite(sample->voltage) && sample->voltage >= 0.0f;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { sample->voltageValid = 0; }
}

static float RecipeRate(const FactorySample* sample, MetricDirection direction, int resource)
{
    const RecipeSample* recipes = direction == METRIC_OUTPUT ? sample->production : sample->consumption;
    int count = direction == METRIC_OUTPUT ? sample->productionCount : sample->consumptionCount;
    float rate = 0.0f;
    for (int i = 0; i < count; i++) if (recipes[i].resource == resource) rate += recipes[i].rate;
    return rate;
}

static constexpr ULONGLONG HashValue(ULONGLONG hash, unsigned value)
{
    for (int i = 0; i < 4; i++)
    {
        hash ^= (BYTE)(value & 0xff);
        hash *= 1099511628211ULL;
        value >>= 8;
    }
    return hash;
}

static constexpr ULONGLONG HashIndexedRecipeValue(ULONGLONG hash, unsigned resource,
                                                   unsigned rateBits)
{
    return HashValue(HashValue(hash, resource), rateBits);
}

static constexpr ULONGLONG LegacyIndexedRecipeFixture(void)
{
    ULONGLONG hash = 1469598103934665603ULL;
    hash = HashValue(hash, 0);
    hash = HashValue(hash, 1);
    hash = HashIndexedRecipeValue(hash, 5, 0x3FC00000u);
    hash = HashValue(hash, 1);
    hash = HashValue(hash, 1);
    return HashIndexedRecipeValue(hash, 3, 0x40000000u);
}

static_assert(LegacyIndexedRecipeFixture() == 0x6B68E94E5A6BE0C5ULL,
              "persisted indexed-resource recipe identity changed");

// Persisted factory identities hash the native resource INDEX. The 2026-11-24 build
// inserted kerosene/udmh/n2o4/lox at 29..32, so hash the index the resource had in
// 1.1.1.x; otherwise every factory touching fabric or later would look rebuilt and
// its archived history would be cut off. The four new resources never had an index
// and take the name-key path.
static int PersistedResourceIndex(int nativeIndex)
{
    if (nativeIndex < 29) return nativeIndex;
    return nativeIndex <= 32 ? -1 : nativeIndex - 4;
}

static ULONGLONG RecipeSignature(const FactorySample* sample)
{
    ULONGLONG hash = 1469598103934665603ULL;
    const RecipeSample* vectors[] = { sample->production, sample->consumption };
    const int counts[] = { sample->productionCount, sample->consumptionCount };
    for (int direction = 0; direction < 2; direction++)
    {
        hash = HashValue(hash, (unsigned)direction);
        hash = HashValue(hash, (unsigned)counts[direction]);
        for (int i = 0; i < counts[direction]; i++)
        {
            unsigned rateBits = 0;
            memcpy(&rateBits, &vectors[direction][i].rate, sizeof(rateBits));
            int persistedIndex = PersistedResourceIndex(vectors[direction][i].resource);
            if (persistedIndex >= 0)
            {
                hash = HashIndexedRecipeValue(hash,
                                              (unsigned)persistedIndex,
                                              rateBits);
                continue;
            }
            else
            {
                hash = HashValue(hash, 0xFFFFFFFFu);
                hash = HashValue(hash, (unsigned)vectors[direction][i].resourceKey);
                hash = HashValue(hash, (unsigned)(vectors[direction][i].resourceKey >> 32));
            }
            hash = HashValue(hash, rateBits);
        }
    }
    hash = HashValue(hash, 0x4445464E); // "DEFN" separates recipe bytes from the canonical key.
    for (size_t i = 0; sample->definition[i]; i++)
    {
        hash ^= (BYTE)sample->definition[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

static int QuantizePosition(float value)
{
    float scaled = value * 4.0f;
    return (int)(scaled >= 0.0f ? scaled + 0.5f : scaled - 0.5f);
}

// The persistent identity table is authoritative. Preserve its slot order for
// ties at the same location, the last serial match, and lowest free slot reuse.
static StatsHistoryIndex<MAX_IDENTITIES> g_factoryPosition, g_factorySerial;
static int g_factoryActive[MAX_IDENTITIES], g_factoryActiveCount, g_factoryFree;

static ULONGLONG FactorySerial(int serial) { return (ULONGLONG)(unsigned)serial + 1; }

static void IndexFactory(int index)
{
    const IdentityRecord& record = g_identities[index];
    g_factoryPosition.putPosition(record.quantizedX, record.quantizedZ, index);
    g_factorySerial.putKey(FactorySerial(record.serializationIndex), index);
    g_factoryActive[g_factoryActiveCount++] = index;
}

static void RebuildFactoryIndex()
{
    g_factoryPosition.clear();
    g_factorySerial.clear();
    g_factoryFree = g_factoryActiveCount = 0;
    for (int i = 0; i < MAX_IDENTITIES; ++i)
        if (g_identities[i].used && g_identities[i].active) IndexFactory(i);
}

static void RetireMissingFactories(LONG64 tick)
{
    for (int i = 0; i < g_factoryActiveCount; )
    {
        int slot = g_factoryActive[i];
        IdentityRecord& record = g_identities[slot];
        if (record.lastSeenTick == tick || ++record.missedObservations < IDENTITY_RETIRE_OBSERVATIONS)
        {
            ++i;
            continue;
        }
        record.active = 0;
        g_factoryPosition.erasePosition(record.quantizedX, record.quantizedZ, slot);
        g_factorySerial.eraseKey(FactorySerial(record.serializationIndex), slot);
        if (slot < g_factoryFree) g_factoryFree = slot;
        g_factoryActive[i] = g_factoryActive[--g_factoryActiveCount];
        M1IdentityDirty();
    }
}

static void AssignIdentity(FactorySample* sample, int type, LONG64 tick,
                           bool* matchedExisting, bool* generationChanged)
{
    IdentityRecord* exact = NULL;
    IdentityRecord* structural = NULL;
    IdentityRecord* indexed = NULL;
    for (int i = g_factoryPosition.findPosition(sample->quantizedX, sample->quantizedZ);
         i >= 0; i = g_factoryPosition.next(i))
    {
        IdentityRecord* candidate = &g_identities[i];
        if (candidate->quantizedX != sample->quantizedX ||
            candidate->quantizedZ != sample->quantizedZ || candidate->type != type ||
            candidate->recipeSignature != sample->recipeSignature) continue;
        if (!structural || candidate->lastSeenTick > structural->lastSeenTick) structural = candidate;
        if (candidate->serializationIndex == sample->serializationIndex)
        {
            exact = candidate;
            break;
        }
    }

    IdentityRecord* identity = exact ? exact : structural;
    *matchedExisting = identity != NULL;
    *generationChanged = false;
    if (!identity)
    {
        for (int i = g_factorySerial.findKey(FactorySerial(sample->serializationIndex));
             i >= 0; i = g_factorySerial.next(i)) indexed = &g_identities[i];
        while (g_factoryFree < MAX_IDENTITIES && g_identities[g_factoryFree].active)
            ++g_factoryFree;
        if (g_factoryFree < MAX_IDENTITIES) identity = &g_identities[g_factoryFree];
        if (!identity || g_nextLogicalId > M1_MAX_LOGICAL_ID)
        {
            sample->logicalId = -1;
            sample->generation = -1;
            return;
        }
        identity->used = 1;
        identity->active = 1;
        identity->missedObservations = 0;
        identity->logicalId = g_nextLogicalId++;
        // The id is new, so a generation that cannot grow any further still tells them apart.
        identity->generation = !indexed ? 1 :
            indexed->generation < HISTORY_PERSISTENCE_MAX_GENERATION ? indexed->generation + 1
                                                                    : indexed->generation;
        if (indexed)
        {
            g_lastReplacedLogicalId = indexed->logicalId;
            *generationChanged = true;
            g_identityGenerationChanges++;
            g_lastChangedLogicalId = identity->logicalId;
            g_lastChangedGeneration = identity->generation;
            g_lastChangedTick = tick;
        }
        M1IdentityDirty();
    }
    if (identity->serializationIndex != sample->serializationIndex ||
        identity->quantizedX != sample->quantizedX || identity->quantizedZ != sample->quantizedZ ||
        identity->type != type || identity->recipeSignature != sample->recipeSignature)
        M1IdentityDirty();
    int slot = (int)(identity - g_identities);
    if (*matchedExisting && identity->serializationIndex != sample->serializationIndex)
    {
        g_factorySerial.eraseKey(FactorySerial(identity->serializationIndex), slot);
        g_factorySerial.putKey(FactorySerial(sample->serializationIndex), slot);
    }
    identity->serializationIndex = sample->serializationIndex;
    identity->active = 1;
    identity->missedObservations = 0;
    identity->quantizedX = sample->quantizedX;
    identity->quantizedZ = sample->quantizedZ;
    identity->type = type;
    identity->recipeSignature = sample->recipeSignature;
    identity->lastSeenTick = tick;
    if (!*matchedExisting) IndexFactory(slot);
    sample->identitySlot = slot;
    sample->logicalId = identity->logicalId;
    sample->generation = identity->generation;
    sample->generationChanged = *generationChanged ? 1 : 0;
}

static void PublishSnapshot(const ProbeSnapshot* snapshot)
{
    LONG index = g_writeSnapshot++ & 1;
    SnapshotSlot* slot = &g_snapshots[index];
    InterlockedIncrement(&slot->sequence);
    // The dashboard reads only the header. The large tail is discovery-only.
    memcpy(&slot->value, snapshot, offsetof(ProbeSnapshot, factories));
    if (g_statsRuntimeFeatures.discoveryLogging)
        memcpy(slot->value.factories, snapshot->factories, snapshot->sampleCount * sizeof(FactorySample));
    else slot->value.sampleCount = 0;
    MemoryBarrier();
    InterlockedIncrement(&slot->sequence);
    InterlockedExchange(&g_publishedSnapshot, index);
}

static bool CopySnapshot(ProbeSnapshot* out)
{
    LONG index = InterlockedCompareExchange(&g_publishedSnapshot, 0, 0);
    if (index < 0 || index > 1) return false;
    SnapshotSlot* slot = &g_snapshots[index];
    for (int attempt = 0; attempt < 4; attempt++)
    {
        LONG before = InterlockedCompareExchange(&slot->sequence, 0, 0);
        if (before & 1) continue;
        memcpy(out, &slot->value, sizeof(*out));
        MemoryBarrier();
        LONG after = InterlockedCompareExchange(&slot->sequence, 0, 0);
        if (before == after && !(after & 1)) return true;
    }
    return false;
}

// Whose numbers may be on the screen, for the render thread. The last tick says it, and a load
// since then, which no tick has seen yet, takes it back.
static bool SettledContext(DashboardContext* out)
{
    memset(out, 0, sizeof(*out));
    LONG index = InterlockedCompareExchange(&g_publishedSnapshot, 0, 0);
    if (index < 0 || index > 1) return false;
    SnapshotSlot* slot = &g_snapshots[index];
    for (int attempt = 0; attempt < 64; attempt++)
    {
        LONG before = InterlockedCompareExchange(&slot->sequence, 0, 0);
        if (before & 1) { YieldProcessor(); continue; }
        LONG64 active = slot->value.activeLoadState;
        int year = slot->value.year, day = slot->value.dayOfYear;
        char folder[SAVE_FOLDER_CAPACITY];
        memcpy(folder, slot->value.activeFolder, sizeof(folder));
        MemoryBarrier();
        if (before != InterlockedCompareExchange(&slot->sequence, 0, 0)) continue;
        folder[sizeof(folder) - 1] = 0;
        if (!active || (InterlockedCompareExchange64(&g_confirmedLoadState, 0, 0) >> 1) != (active >> 1)) return false;
        out->loadState = active;
        out->year = year >= 0 && day >= 0 ? year : -1;
        out->day = day;
        if (HistoryPersistenceSafeComponent(folder, HISTORY_PERSISTENCE_FOLDER_CAPACITY))
            strcpy_s(out->folder, sizeof(out->folder), folder);
        else
            out->folder[0] = 0;
        return true;
    }
    return false;
}
static bool SettledLoad(long long* loadState)
{
    DashboardContext now;
    if (!SettledContext(&now)) return false;
    *loadState = now.loadState;
    return true;
}

// An empty list may never have been given any storage.
static bool ValidBuildingList(BYTE** begin, BYTE** end)
{
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
    if (!begin && !end) return true;
    return begin && end && b >= a && (b - a) % sizeof(BYTE*) == 0 &&
           b - a <= 8 * 1024 * 1024 && (b == a || ReadablePtr(begin, b - a));
}

static void UpdateContextSettlement(int buildingCount)
{
    LONG64 confirmed = InterlockedCompareExchange64(&g_confirmedLoadState, 0, 0);
    if ((confirmed >> 1) <= (g_boundLoadState >> 1) || WorldSuspended(&g_world))
    {
        // A republic that was left stays "pending" until something replaces it. That
        // one value is what every collection gate already checks.
        g_pendingLoadState = WorldSuspended(&g_world) ? confirmed : 0;
        g_pendingBuildingCount = -1;
        g_contextSettleObservations = 0;
        return;
    }

    if (confirmed != g_pendingLoadState)
    {
        g_pendingLoadState = confirmed;
        g_pendingBuildingCount = buildingCount;
        g_contextSettleObservations = 1;
        return;
    }

    if (buildingCount != g_pendingBuildingCount)
    {
        g_pendingBuildingCount = buildingCount;
        g_contextSettleObservations = 1;
        return;
    }

    g_contextSettleObservations++;
    if (g_contextSettleObservations >= CONTEXT_SETTLE_OBSERVATIONS &&
        InterlockedCompareExchange64(&g_confirmedLoadState, 0, 0) == g_pendingLoadState)
    {
        g_boundLoadState = g_pendingLoadState;
        g_pendingLoadState = 0;
        g_pendingBuildingCount = -1;
        g_contextSettleObservations = 0;
#if STATS_FEAT_STATION_SERVED_FLOW
        // New save context bound (reload/generation seam): drop the vehicle-side
        // tracking table so no delta can leak across the seam. Defense-in-depth --
        // the tick-continuity guard already blocks cross-seam deltas.
        if (g_statsRuntimeFeatures.stationServedFlow) StationServedFlowReset();
#endif
    }
}

static bool ReadWorldAnchor(void* building, WorldAnchor* anchor)
{
    BYTE* bytes = (BYTE*)building;
    if (!bytes || !StatsSampleRange(bytes + g_positionX, sizeof(float)) ||
        !StatsSampleRange(bytes + g_positionZ, sizeof(float)) ||
        !StatsSampleRange(bytes + g_buildingTypeDesc, sizeof(void*))) return false;
    __try
    {
        anchor->x = *(float*)(bytes + g_positionX);
        anchor->z = *(float*)(bytes + g_positionZ);
        anchor->type = *(void**)(bytes + g_buildingTypeDesc);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// The building list and the calendar as they are now, not as the last dispatch saw them.
static bool ReadLiveWorld(void* const** begin, int* count, long long* ordinal)
{
    // File detours can also run on an I/O worker. It must not inspect a
    // mutable game vector. Returning false stages the save until the next
    // simulation observation settles its lineage.
    if ((LONG)GetCurrentThreadId() != InterlockedCompareExchange(&g_expectedThread, 0, 0))
        return false;
    BYTE* game = g_worldGame;
    if (!game || !ReadablePtr(game + g_buildingsBegin, sizeof(BYTE**)) ||
        !ReadablePtr(game + g_buildingsEnd, sizeof(BYTE**)) ||
        !ReadablePtr(g_exeBase + g_dayRva, sizeof(int)) ||
        !ReadablePtr(g_exeBase + g_yearRva, sizeof(int))) return false;
    BYTE** first = NULL;
    BYTE** end = NULL;
    int day = -1, year = -1;
    __try
    {
        first = *(BYTE***)(game + g_buildingsBegin);
        end = *(BYTE***)(game + g_buildingsEnd);
        day = *(int*)(g_exeBase + g_dayRva);
        year = *(int*)(g_exeBase + g_yearRva);
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (!ValidBuildingList(first, end) || day < 0 || day >= 365 || year < 0) return false;
    *begin = (void* const*)first;
    *count = (int)(end - first);
    *ordinal = (long long)year * 365 + day;
    return true;
}

// Without this a new republic had no context until it was saved AND loaded again,
// and one started after playing another was recorded into the other's history.
static void FollowRepublic(const ProbeSnapshot* snapshot, BYTE** buildings)
{
    LONG64 confirmed = InterlockedCompareExchange64(&g_confirmedLoadState, 0, 0);
    WorldVerdict verdict = ObserveWorld(&g_world, snapshot->year, snapshot->dayOfYear,
                                        (void* const*)buildings, snapshot->buildingCount,
                                        confirmed, g_boundLoadState);
    if (verdict == WORLD_LEFT)
        Logf("stats CONTEXT sequence=%lld left without a load; its history is closed",
             confirmed >> 1);
    else if (verdict == WORLD_UNRECOGNISED)
        Logf("stats CONTEXT a save was read but its load was not recognised; nothing is "
             "recorded until a save is loaded from its own slot");
    else if (verdict == WORLD_NEEDS_CONTEXT)
    {
        // The hooks are what tell a new republic from an unseen load.
        char folder[SAVE_FOLDER_CAPACITY] = {};
        if (!InterlockedCompareExchange(&g_saveHooksComplete, 0, 0))
            Logf("stats CONTEXT new republic not recorded: save hooks are incomplete");
        else if (PublishUnsavedContext(confirmed, folder, sizeof(folder)))
            Logf("stats CONTEXT new republic, recording as \"%s\"; its first save takes over "
                 "the history", folder);
    }
}

// This dispatch transacted, and no factory will be sampled to account for it.
static void NoteUnsampledTick(const ProbeSnapshot* snapshot)
{
    if (g_transactionFrame.factoryCount || g_transactionFrame.incomplete)
        M1AcceptedGapAll(snapshot->year, snapshot->dayOfYear);
}

// What the panels can open this dispatch. Built from every factory, not from the few the
// diagnostic snapshot has room for.
static StatsRenderFactoryRef g_renderFactories[STATS_RENDER_FACTORY_CAPACITY];
static int g_renderFactoryCount;

static void AppendRenderFactory(const FactorySample* sample, const M1Bucket* today)
{
    if (!sample->building || sample->logicalId <= 0 || !M1IsRegistered(sample) ||
        sample->productionCount <= 0 || g_renderFactoryCount >= STATS_RENDER_FACTORY_CAPACITY)
        return;
    StatsRenderFactoryRef* render = &g_renderFactories[g_renderFactoryCount++];
    const bool reuse = !StatsSampleDue() && render->building == sample->building &&
        render->loadState == g_m1ActiveLoadState && render->logicalId == sample->logicalId &&
        render->generation == sample->generation;
    if (!reuse) memset(render, 0, sizeof(*render));
    render->liveWater = {};
    render->building = sample->building;
    render->loadState = g_m1ActiveLoadState;
    render->logicalId = sample->logicalId;
    render->generation = sample->generation;
    if (today && today->waterWeight && today->building == sample->building)
    {
        render->liveWater = {sample->building, render->loadState, sample->logicalId,
            sample->generation, today->year, today->day,
            M1WaterLowPercent(today), M1WaterQualityPercent(today)};
    }
    if (reuse) return;
    render->primaryOutputResource = sample->production[0].resource;
    render->primaryOutputKey = sample->production[0].resourceKey;
    render->primaryOutputUnit = sample->production[0].unitKind;
    render->outputCount = 0;
    render->inputCount = 0;
    for (int recipe = 0; recipe < sample->productionCount; recipe++)
    {
        bool duplicate = false;
        for (int existing = 0; existing < render->outputCount; existing++)
            if (render->outputs[existing].resourceKey == sample->production[recipe].resourceKey)
            {
                render->outputs[existing].nominalRate += sample->production[recipe].rate;
                duplicate = true;
                break;
            }
        if (duplicate) continue;
        StatsRenderSeriesDescriptor* descriptor = &render->outputs[render->outputCount++];
        descriptor->resource = sample->production[recipe].resource;
        descriptor->resourceKey = sample->production[recipe].resourceKey;
        descriptor->unitKind = sample->production[recipe].unitKind;
        descriptor->nominalRate = sample->production[recipe].rate;
        strcpy_s(descriptor->name, sizeof(descriptor->name),
                 sample->production[recipe].resourceName);
    }
    for (int recipe = 0; recipe < sample->consumptionCount; recipe++)
    {
        bool duplicate = false;
        for (int existing = 0; existing < render->inputCount; existing++)
            if (render->inputs[existing].resourceKey == sample->consumption[recipe].resourceKey)
            {
                render->inputs[existing].nominalRate += sample->consumption[recipe].rate;
                duplicate = true;
                break;
            }
        if (duplicate) continue;
        StatsRenderSeriesDescriptor* descriptor = &render->inputs[render->inputCount++];
        descriptor->resource = sample->consumption[recipe].resource;
        descriptor->resourceKey = sample->consumption[recipe].resourceKey;
        descriptor->unitKind = sample->consumption[recipe].unitKind;
        descriptor->nominalRate = sample->consumption[recipe].rate;
        strcpy_s(descriptor->name, sizeof(descriptor->name),
                 sample->consumption[recipe].resourceName);
    }
}

// A missing descriptor is not proof of demolition. Feed the existing unread
// path for this address only; passing NULL never dereferences the bad header.
static void UnreadTrackedHeader(BYTE* building)
{
    int tracked = g_statsTracked.find(building);
    if (tracked < 0) return;
#if STATS_FEAT_STORAGE_HISTORY
    if (tracked & STATS_TRACK_STORAGE) StorageHistoryObserveBuilding(building, NULL, 5);
#endif
#if STATS_FEAT_STATION_HISTORY
    if (tracked & STATS_TRACK_STATION) StationHistoryObserveBuilding(building, NULL, g_stationType);
#endif
#if STATS_FEAT_MINE_HISTORY
    if (tracked & STATS_TRACK_MINE) MineHistoryObserveBuilding(building, NULL, g_mineType);
#endif
#if STATS_FEAT_HEAT_HISTORY
    if (tracked & STATS_TRACK_HEAT) HeatHistoryObserveBuilding(building, NULL, 70, NULL);
#endif
}

// Keep the preceding walk, not a list of pointers to follow. A missing tick,
// load change, reused address or changed lifecycle always gets a fresh scan.
// Assign slices round-robin within each type, independently of list reordering.
struct SamplingWalk
{
    struct Stamp
    {
        BYTE* descriptor;
        int type, serial;
        float x, z, completion;
        bool demolished, suspended;
        unsigned char slice;
    };
    static constexpr int Capacity = 8192;
    StatsIndex<Capacity> index;
    Stamp stamps[Capacity];
    int count;
    LONG64 tick, load;
};
static SamplingWalk g_walks[2];
static unsigned g_nextSlice[TYPE_BUCKETS];

static __declspec(noinline) bool StateSampleDue(SamplingWalk& walk, BYTE* b, BYTE* desc, int type, bool panel)
{
    if (walk.count == SamplingWalk::Capacity ||
        !StatsSampleRange(b, panel ? PF_B_INACTIVE + 1 : PF_B_DEMOLISHED + 1) ||
        !StatsSampleRange(b + g_serialIndex, sizeof(int)) ||
        !StatsSampleRange(b + g_positionX, sizeof(float)) ||
        !StatsSampleRange(b + g_positionZ, sizeof(float)) ||
        !StatsSampleRange(b + g_completion, sizeof(float))) return true;
    SamplingWalk::Stamp& now = walk.stamps[walk.count];
    now.descriptor = desc;
    now.type = type;
    now.serial = *(int*)(b + g_serialIndex);
    now.x = *(float*)(b + g_positionX);
    now.z = *(float*)(b + g_positionZ);
    now.completion = *(float*)(b + g_completion);
    now.demolished = b[PF_B_DEMOLISHED] != 0;
    now.suspended = panel && (b[PF_B_INACTIVE] || *(void**)(b + PF_B_REBUILD_JOB));
    walk.index.put(b, walk.count++);
    const SamplingWalk& last = g_walks[(walk.tick & 1) ^ 1];
    int slot = last.tick == walk.tick - 1 && last.load == walk.load ? last.index.find(b) : -1;
    if (slot >= 0)
    {
        const SamplingWalk::Stamp& old = last.stamps[slot];
        if (old.descriptor == desc && old.type == type && old.serial == now.serial &&
            old.x == now.x && old.z == now.z && old.completion == now.completion &&
            old.demolished == now.demolished && old.suspended == now.suspended)
        {
            now.slice = old.slice;
            return now.slice == (walk.tick & 7);
        }
    }
    now.slice = (unsigned char)(g_nextSlice[type]++ & 7);
    return true;
}

static void ObserveBuildings(BYTE* game, LONG64 tick)
{
    StatsPerfTickData = {};
    ProbeSnapshot* snapshot = &g_snapshotScratch;
    memset(snapshot, 0, offsetof(ProbeSnapshot, factories));
    snapshot->year = -1;
    snapshot->dayOfYear = -1;
    LONG64 loadSequence = g_boundLoadState >> 1;
    bool newLoadObservation = loadSequence != g_identityProcessedLoadSequence;
    int reloadMatched = 0;
    int reloadGenerationChanges = 0;
    if (ReadablePtr(g_exeBase + g_dayRva, sizeof(int)) && ReadablePtr(g_exeBase + g_yearRva, sizeof(int)))
    {
        snapshot->dayOfYear = *(int*)(g_exeBase + g_dayRva);
        snapshot->year = *(int*)(g_exeBase + g_yearRva);
        if (snapshot->dayOfYear < 0 || snapshot->dayOfYear >= 365) snapshot->dayOfYear = -1;
    }

    if (!game || !ReadablePtr(game + g_buildingsBegin, sizeof(BYTE**)) ||
        !ReadablePtr(game + g_buildingsEnd, sizeof(BYTE**)))
    {
        InterlockedIncrement64(&g_invalidBuildings);
        NoteUnsampledTick(snapshot);
#if STATS_FEAT_STORAGE_HISTORY
        RecordIncompleteStorageWalk(snapshot, tick);
#endif
#if STATS_FEAT_STATION_HISTORY
        RecordIncompleteStationWalk(snapshot, tick);
#endif
#if STATS_FEAT_WATER
        RecordIncompleteWaterWalk(snapshot, tick);
#endif
#if STATS_FEAT_MINE_HISTORY
        RecordIncompleteMineWalk(snapshot, tick);
#endif
#if STATS_FEAT_HEAT_HISTORY
        RecordIncompleteHeatWalk(snapshot, tick);
#endif
        RecordIncompletePanelWalk(snapshot);
        return;
    }

    BYTE** begin = *(BYTE***)(game + g_buildingsBegin);
    BYTE** end = *(BYTE***)(game + g_buildingsEnd);
    if (!ValidBuildingList(begin, end))
    {
        InterlockedIncrement64(&g_invalidBuildings);
        NoteUnsampledTick(snapshot);
#if STATS_FEAT_STORAGE_HISTORY
        RecordIncompleteStorageWalk(snapshot, tick);
#endif
#if STATS_FEAT_STATION_HISTORY
        RecordIncompleteStationWalk(snapshot, tick);
#endif
#if STATS_FEAT_WATER
        RecordIncompleteWaterWalk(snapshot, tick);
#endif
#if STATS_FEAT_MINE_HISTORY
        RecordIncompleteMineWalk(snapshot, tick);
#endif
#if STATS_FEAT_HEAT_HISTORY
        RecordIncompleteHeatWalk(snapshot, tick);
#endif
        RecordIncompletePanelWalk(snapshot);
        return;
    }
    g_worldGame = game;
    SIZE_T bytes = (SIZE_T)((BYTE*)end - (BYTE*)begin);

    BYTE* resourceBegin = NULL;
    BYTE* resourceEnd = NULL;
    if (ReadablePtr(g_exeBase + g_resourceVector, sizeof(BYTE*) * 2))
    {
        resourceBegin = *(BYTE**)(g_exeBase + g_resourceVector);
        resourceEnd = *(BYTE**)(g_exeBase + g_resourceVector + sizeof(BYTE*));
    }
#if STATS_FEAT_STORAGE_HISTORY
    if (g_statsRuntimeFeatures.storageHistory)
        ResolveStorageWaterDescriptors(resourceBegin, resourceEnd);
#endif
#if STATS_FEAT_WATER
    ResolveWaterProbeDescriptors(resourceBegin, resourceEnd);
#endif

    BYTE* descriptorBegin = NULL;
    BYTE* descriptorEnd = NULL;
    bool descriptorVectorValid = false;
    if (ReadablePtr(g_exeBase + g_descriptorVector, sizeof(BYTE*) * 2))
    {
        descriptorBegin = *(BYTE**)(g_exeBase + g_descriptorVector);
        descriptorEnd = *(BYTE**)(g_exeBase + g_descriptorVector + sizeof(BYTE*));
        ULONG_PTR descriptorBeginAddress = (ULONG_PTR)descriptorBegin;
        ULONG_PTR descriptorEndAddress = (ULONG_PTR)descriptorEnd;
        ULONG_PTR descriptorBytes = descriptorEndAddress >= descriptorBeginAddress
            ? descriptorEndAddress - descriptorBeginAddress : ~(ULONG_PTR)0;
        descriptorVectorValid = descriptorBegin && descriptorEnd &&
                                descriptorEndAddress >= descriptorBeginAddress &&
                                descriptorBytes <= 64 * 1024 * 1024 && g_descriptorStride &&
                                (descriptorBytes % g_descriptorStride) == 0 &&
                                (!descriptorBytes || ReadablePtr(descriptorBegin, (size_t)descriptorBytes));
    }

    snapshot->buildingCount = (int)(bytes / sizeof(BYTE*));
    InterlockedExchange64(&g_lastBuildingCount, snapshot->buildingCount);
    FollowRepublic(snapshot, begin);
    UpdateContextSettlement(snapshot->buildingCount);
    LONG64 setup = StatsPhaseStart();
    LONG64 previousLoad = g_m1ActiveLoadState;
    bool contextReady = g_pendingLoadState == 0 && g_boundLoadState != 0 &&
                        M1TryAdoptContext(g_boundLoadState, g_identities, &g_nextLogicalId);
    if (contextReady && previousLoad != g_m1ActiveLoadState) RebuildFactoryIndex();
    StatsPerfFinish(PERF_M1, setup);
    snapshot->observationTick = tick;
    snapshot->activeLoadState = contextReady ? g_m1ActiveLoadState : 0;
    if (contextReady && HistoryPersistenceSafeComponent(g_m1ActiveFolder, sizeof(snapshot->activeFolder)))
        strcpy_s(snapshot->activeFolder, sizeof(snapshot->activeFolder), g_m1ActiveFolder);
    else
        snapshot->activeFolder[0] = 0;
#if STATS_FEAT_ELECTRICITY_PROBE
    if (g_statsRuntimeFeatures.electricityProbe)
        StatsElectricityProbeBeginFrame(tick, snapshot->activeLoadState);
#endif
    double tickScale = 0.0, panelWeight = NAN; // the panels tell a pause apart without a context too
    bool tickScaleValid = false;
    if (snapshot->year >= 0 && snapshot->dayOfYear >= 0 && g_powerTime &&
        ReadablePtr(g_exeBase + g_timerStep, sizeof(float)) &&
        ReadablePtr(g_exeBase + g_productionPeriod, sizeof(float)))
    {
        float timerStep = *(float*)(g_exeBase + g_timerStep);
        float period = *(float*)(g_exeBase + g_productionPeriod);
        float step = g_powerTime(g_exeBase + g_timerObject, timerStep, false, false);
        if (_finite(step) && step >= 0.0f && _finite(period) && period > 0.0f)
        {
            panelWeight = (double)step / period;
            if (contextReady)
            {
                tickScale = panelWeight;
                tickScaleValid = true;
                StatsPerfMeasure(PERF_M1, [&] { M1PrepareDay(snapshot->year, snapshot->dayOfYear); });
            }
        }
    }
#if STATS_FEAT_STORAGE_HISTORY
    StatsPerfMeasure(PERF_STORAGE, [&] { BeginStorageDispatch(snapshot, tick, contextReady, tickScaleValid ? tickScale : NAN); });
#endif
#if STATS_FEAT_STATION_HISTORY
    StatsPerfMeasure(PERF_STATION, [&] { BeginStationDispatch(snapshot, tick, contextReady, tickScaleValid ? tickScale : NAN); });
#endif
#if STATS_FEAT_WATER
    StatsPerfMeasure(PERF_WATER, [&] { BeginWaterDispatch(snapshot, tick, contextReady, tickScaleValid ? tickScale : NAN); });
#endif
#if STATS_FEAT_MINE_HISTORY
    StatsPerfMeasure(PERF_MINE, [&] { BeginMineDispatch(snapshot, tick, contextReady, tickScaleValid ? tickScale : NAN); });
#endif
#if STATS_FEAT_HEAT_HISTORY
    StatsPerfMeasure(PERF_HEAT, [&] { BeginHeatDispatch(snapshot, tick, contextReady, tickScaleValid ? tickScale : NAN); });
#endif
    BeginPanelFamilies(snapshot, contextReady, panelWeight);
    if (!contextReady || !tickScaleValid) NoteUnsampledTick(snapshot);
    SamplingWalk& walk = g_walks[tick & 1];
    walk.index.clear();
    walk.count = 0;
    walk.tick = tick;
    walk.load = snapshot->activeLoadState;
    // No need to decimate tiny republics. During a pause the slice continues
    // rotating for live views; a zero elapsed weight contributes nothing.
    const bool sliced = contextReady && tickScaleValid && snapshot->buildingCount >= 16;
    g_renderFactoryCount = 0;
    int histogram[TYPE_BUCKETS] = {}, observed = 0;
    for (BYTE** current = begin; current != end; current++)
    {
        g_statsSampleDue = true;
        BYTE* volatile faultBuilding = NULL;
        volatile int faultType = -1;
        __try
        {
        BYTE* building = faultBuilding = *current;
        // The per-building SEH boundary also covers recipes and their resources.
        // A stale descriptor must not cost the rest of the walk.
        BYTE* typeDesc = StatsSampleRange(building, (size_t)g_buildingTypeDesc + sizeof(BYTE*))
            ? *(BYTE**)(building + g_buildingTypeDesc) : NULL;
        if (!StatsSampleRange(typeDesc, (size_t)g_typeDescType + sizeof(int)))
        {
            InterlockedIncrement64(&g_invalidBuildings);
            UnreadTrackedHeader(building);
            if (tickScale > 0.0) M1AcceptedGap(building); // it may be a factory
#if STATS_FEAT_WATER
            WaterHistoryRecordUnread(building, -1); // or a treatment plant
#endif
            PanelsRecordUnread(building, -1);
            continue;
        }

        int type = *(int*)(typeDesc + g_typeDescType);
        faultType = type;
        if (type < 0 || type >= TYPE_BUCKETS)
        {
            InterlockedIncrement64(&g_invalidTypes);
            UnreadTrackedHeader(building);
#if STATS_FEAT_WATER
            WaterHistoryRecordUnread(building, -1);
#endif
            PanelsRecordUnread(building, -1);
            continue;
        }
        ++histogram[type];
        ++observed;
        // One pointer lookup also covers addresses reused by a different
        // family. Do not broadcast every flat or road to all collectors.
        const int previous = g_statsTracked.find(building);
        int route = 0;
        switch (type)
        {
        case 5: route = STATS_TRACK_STORAGE; break;
        case 70: route = STATS_TRACK_HEAT; break;
        case 97: case 98: route = STATS_TRACK_WATER; break;
        case PF_SHOP: case PF_SCHOOL: case PF_KINDERGARTEN: case PF_KINO:
        case PF_PUB: case PF_SPORT: case PF_HOSPITAL: case PF_FARM:
        case PF_DISTRIBUTION: case PF_RAIL_DISTRIBUTION: case PF_CONSTRUCTION:
        case PF_POWER_PLANT: case PF_TECHNICAL: case PF_TRASH_STAND:
            route = STATS_TRACK_PANEL; break;
        case FACTORY_TYPE: break;
        default:
            if (previous < 0 && type != (int)g_stationType && type != (int)g_mineType) continue;
            break;
        }
        // Station and mine types are configurable. Preserve the storage >
        // station > mine > heat/factory precedence even for a custom layout.
        if (type != 5)
        {
            if (type == (int)g_stationType) route |= STATS_TRACK_STATION;
            else if (type == (int)g_mineType) route |= STATS_TRACK_MINE;
        }
        if (sliced && (route || type == FACTORY_TYPE))
            g_statsSampleDue = StateSampleDue(walk, building, typeDesc, type, (route & STATS_TRACK_PANEL) != 0);
        if (previous > 0)
        {
            const int changed = previous & ~route;
#if STATS_FEAT_STORAGE_HISTORY
            if (changed & STATS_TRACK_STORAGE) StorageHistoryObserveBuildingTypeChange(building, type);
#endif
#if STATS_FEAT_STATION_HISTORY
            if (changed & STATS_TRACK_STATION) StationHistoryObserveBuildingTypeChange(building, type);
#endif
#if STATS_FEAT_MINE_HISTORY
            if (changed & STATS_TRACK_MINE) MineHistoryObserveBuildingTypeChange(building, type);
#endif
#if STATS_FEAT_HEAT_HISTORY
            if (changed & STATS_TRACK_HEAT) HeatHistoryObserveBuildingTypeChange(building, type);
#endif
#if STATS_FEAT_WATER
            if (changed & STATS_TRACK_WATER) WaterHistoryObserveBuildingTypeChange(building, type);
#endif
        }
#if STATS_FEAT_WATER
        if (route & STATS_TRACK_WATER)
        {
            LONG64 start = StatsPhaseStart();
            bool waterDescriptorValid = descriptorVectorValid &&
                (ULONG_PTR)typeDesc >= (ULONG_PTR)descriptorBegin &&
                (ULONG_PTR)typeDesc < (ULONG_PTR)descriptorEnd &&
                ((ULONG_PTR)typeDesc - (ULONG_PTR)descriptorBegin) % g_descriptorStride == 0;
            if (waterDescriptorValid)
                WaterHistoryObserveBuilding(building, typeDesc, type);
            else
                WaterHistoryRecordUnread(building, type); // its definition is not in the registry
            StatsPerfFinish(PERF_WATER, start);
        }
#endif
        if ((route & STATS_TRACK_PANEL) || previous >= STATS_TRACK_PANEL)
        {
            static PanelTransactions transactions; // simulation thread only
            if (type == PF_POWER_PLANT) CopyPanelTransactions(building, &transactions);
            PanelsObserve(building, typeDesc, type, &transactions);
        }
#if STATS_FEAT_STORAGE_HISTORY
        if (route & STATS_TRACK_STORAGE)
        {
            StatsPerfMeasure(PERF_STORAGE, [&] { StorageHistoryObserveBuilding(building, typeDesc, type); });
            continue;
        }
#endif
#if STATS_FEAT_STATION_HISTORY
        if (route & STATS_TRACK_STATION)
        {
            StatsPerfMeasure(PERF_STATION, [&] { StationHistoryObserveBuilding(building, typeDesc, type); });
            continue;
        }
#endif
#if STATS_FEAT_MINE_HISTORY
        if (route & STATS_TRACK_MINE)
        {
            StatsPerfMeasure(PERF_MINE, [&] { MineHistoryObserveBuilding(building, typeDesc, type); });
            continue;
        }
#endif
#if STATS_FEAT_HEAT_HISTORY
        if (route & STATS_TRACK_HEAT)
        {
            LONG64 start = StatsPhaseStart();
            HeatAcceptedSample accepted = {};
            CopyHeatAcceptedSample(building, &accepted);
            HeatHistoryObserveBuilding(building, typeDesc, type, &accepted);
            StatsPerfFinish(PERF_HEAT, start);
            continue;
        }
#endif
        if (type != FACTORY_TYPE) continue;
        LONG64 factoryStart = StatsPhaseStart();
        snapshot->type6Count++;
        FactorySample overflowSample;
        int slot = g_factorySamples.find(building);
        if (slot < 0 && g_factoryExtent < MAX_FACTORIES)
        {
            slot = g_factoryExtent++;
            g_factorySamples.put(building, slot);
            snapshot->factories[slot].seenTick = 0;
        }
        FactorySample* sample = slot >= 0 ? &snapshot->factories[slot] : &overflowSample;
        if (!StatsSampleDue() && slot >= 0 && sample->seenTick == tick - 1 &&
            sample->logicalId > 0 && sample->recipesValid &&
            g_identities[sample->identitySlot].logicalId == sample->logicalId)
        {
            IdentityRecord& identity = g_identities[sample->identitySlot];
            identity.lastSeenTick = tick;
            if (sample->waterObserved) sample->waterLow = sample->usableWater < sample->waterRate * tickScale;
            identity.missedObservations = 0;
            sample->generationChanged = 0;
            // Reuse levels, never transactions. The same frame completeness
            // checks apply even on an idle tick or when capture overflowed.
            if (sample->transactionObserved || sample->transactionNotCaptured)
                memset(&sample->transactionObserved, 0, offsetof(FactorySample, stockComplete) -
                       offsetof(FactorySample, transactionObserved));
            if (g_statsRuntimeFeatures.acceptedFlow) CopyTransactionSample(sample);
            else sample->transactionComplete = 0;
            const M1Bucket* today = tickScale > 0.0 ? M1Accumulate(sample, tickScale) : M1FindBucket(sample);
            AppendRenderFactory(sample, today);
            sample->seenTick = tick;
            StatsPerfFinish(PERF_M1, factoryStart);
            continue;
        }
        g_statsSampleDue = true;
        memset(sample, 0, sizeof(*sample));
        sample->building = building;
        if (!StatsSampleRange(building + g_serialIndex, sizeof(int)) ||
            !StatsSampleRange(building + g_positionX, sizeof(float)) ||
            !StatsSampleRange(building + g_positionZ, sizeof(float)) ||
            !StatsSampleRange(building + g_completion, sizeof(float)) ||
            !StatsSampleRange(building + g_factor, sizeof(float)) ||
            !StatsSampleRange(building + 0x10E8, sizeof(BYTE*)) ||
            !StatsSampleRange(typeDesc + g_workersNeeded, sizeof(int)))
        {
            InterlockedIncrement64(&g_invalidBuildings);
            if (tickScale > 0.0) M1AcceptedGap(building);
            StatsPerfFinish(PERF_M1, factoryStart);
            continue;
        }

        sample->descriptorIndex = -1;
        sample->buildingType = type;
        sample->serializationIndex = *(int*)(building + g_serialIndex);
        sample->x = *(float*)(building + g_positionX);
        sample->z = *(float*)(building + g_positionZ);
        sample->completion = *(float*)(building + g_completion);
        sample->factor = *(float*)(building + g_factor);
        ReadVoltage(sample, *(BYTE**)(building + 0x10E8));
        sample->workersNeeded = *(int*)(typeDesc + g_workersNeeded);
        if (StatsCrewLayout(g_workersBegin, g_workersNeeded))
            sample->workersNeeded = StatsEffectiveCrew(building, sample->workersNeeded);
        sample->recipesValid = 1;
        sample->definitionValid = 0;

        if (!_finite(sample->x) || !_finite(sample->z))
        {
            InterlockedIncrement64(&g_invalidBuildings);
            if (contextReady) InterlockedIncrement(&g_m1InvalidSamples);
            if (tickScale > 0.0) M1AcceptedGap(building);
            StatsPerfFinish(PERF_M1, factoryStart);
            continue;
        }

        ULONG_PTR descriptorAddress = (ULONG_PTR)typeDesc;
        ULONG_PTR descriptorBeginAddress = (ULONG_PTR)descriptorBegin;
        ULONG_PTR descriptorEndAddress = (ULONG_PTR)descriptorEnd;
        ULONG_PTR descriptorDelta = descriptorAddress - descriptorBeginAddress;
        bool descriptorValid = descriptorVectorValid && descriptorAddress >= descriptorBeginAddress &&
                               descriptorAddress < descriptorEndAddress &&
                               (descriptorDelta % g_descriptorStride) == 0;
        bool descriptorNameValid = false;
        if (descriptorValid)
        {
            sample->descriptorIndex = (int)(descriptorDelta / g_descriptorStride);
            descriptorNameValid = ReadRawDefinitionName(typeDesc + g_descriptorName,
                                                         sample->definition);
            sample->definitionValid = descriptorNameValid ? 1 : 0;
        }
        char serializedDefinition[DEFINITION_NAME_CAPACITY];
        bool serializedNameValid = ReadRawDefinitionName(building + g_buildingDefName,
                                                         serializedDefinition);
        if (!descriptorValid || !descriptorNameValid || !serializedNameValid)
            snapshot->invalidDefinitions++;
        else if (strcmp(sample->definition, serializedDefinition) != 0)
            snapshot->definitionMismatches++;

        if (!ReadPointerVectorCount(building, g_workersBegin, g_workersEnd, &sample->workers))
        {
            sample->workers = -1;
            InterlockedIncrement64(&g_invalidBuildings);
        }
        int recipeErrorsBefore = snapshot->invalidRecipes;
        sample->productionCount = ReadRecipes(typeDesc, g_production, resourceBegin, resourceEnd,
                                               sample->production, &snapshot->invalidRecipes);
        sample->consumptionCount = ReadRecipes(typeDesc, g_consumption, resourceBegin, resourceEnd,
                                                 sample->consumption, &snapshot->invalidRecipes);
        sample->recipesValid = snapshot->invalidRecipes == recipeErrorsBefore ? 1 : 0;
        ReadFactoryWater(sample, game, typeDesc, tickScale);
#if STATS_FEAT_ACCEPTED_FLOW || STATS_FEAT_ELECTRICITY_CALIBRATION
        if (g_statsRuntimeFeatures.acceptedFlow) CopyTransactionSample(sample);
#endif
#if STATS_FEAT_STOCK
        if (g_statsRuntimeFeatures.stock) ReadRecipeStocks(sample);
#endif
        sample->quantizedX = QuantizePosition(sample->x);
        sample->quantizedZ = QuantizePosition(sample->z);
        sample->recipeSignature = RecipeSignature(sample);
        bool matchedExisting = false;
        bool generationChanged = false;
        if (contextReady)
            AssignIdentity(sample, type, tick, &matchedExisting, &generationChanged);
        else
        {
            sample->logicalId = -1;
            sample->generation = -1;
        }
        if (contextReady && sample->logicalId < 0)
            InterlockedIncrement(&g_m1InvalidSamples);
#if STATS_FEAT_ELECTRICITY_PROBE
        if (contextReady && sample->logicalId > 0 && g_statsRuntimeFeatures.electricityProbe)
            StatsElectricityProbeObserve(building, sample->logicalId,
                                         sample->generation, tick);
#endif
        if (newLoadObservation)
        {
            if (matchedExisting) reloadMatched++;
            if (generationChanged) reloadGenerationChanges++;
        }
        for (size_t metric = 0; metric < METRIC_COUNT; metric++)
        {
            const MetricRegistration* registration = &kMetrics[metric];
            float nominal = registration->buildingType == type
                ? RecipeRate(sample, registration->direction, registration->resource) : 0.0f;
            sample->current[metric] = nominal * sample->factor;
        }
        if (contextReady)
        {
            // Keep the current averages visible on pause without counting paused ticks.
            const M1Bucket* today = tickScale > 0.0 ? M1Accumulate(sample, tickScale)
                : tickScaleValid ? M1FindBucket(sample) : NULL;
            AppendRenderFactory(sample, today);
        }
        sample->seenTick = tick;
        StatsPerfFinish(PERF_M1, factoryStart);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            g_statsSampleDue = true;
            walk.index.erase(faultBuilding);
            InterlockedIncrement64(&g_buildingFaults);
            if ((faultType == FACTORY_TYPE || faultType < 0) && tickScale > 0.0)
                M1AcceptedGap(faultBuilding);
#if STATS_FEAT_WATER
            if (faultType == 97 || faultType == 98 || faultType < 0)
                WaterHistoryRecordUnread(faultBuilding, faultType);
#endif
            if (faultType < 0) UnreadTrackedHeader(faultBuilding);
            PanelsRecordUnread(faultBuilding, faultType);
#if STATS_FEAT_HEAT_HISTORY
            if (faultType == 70)
            {
                HeatDispatchContext incomplete = {};
                incomplete.year = snapshot->year;
                incomplete.day = snapshot->dayOfYear;
                HeatHistoryRecordIncomplete(&incomplete);
            }
#endif
        }
    }
    g_statsSampleDue = true;
#if STATS_FEAT_STORAGE_HISTORY
    StatsPerfMeasure(PERF_STORAGE, [&] { StorageHistoryEndDispatch(); });
#endif
#if STATS_FEAT_STATION_HISTORY
    StatsPerfMeasure(PERF_STATION, [&] { StationHistoryEndDispatch(); });
#endif
#if STATS_FEAT_WATER
    StatsPerfMeasure(PERF_WATER, [&] { WaterHistoryEndDispatch(); });
#endif
#if STATS_FEAT_MINE_HISTORY
    StatsPerfMeasure(PERF_MINE, [&] { MineHistoryEndDispatch(); });
#endif
#if STATS_FEAT_HEAT_HISTORY
    StatsPerfMeasure(PERF_HEAT, [&] { HeatHistoryEndDispatch(); });
#endif
    PanelsEndDispatch();
    InterlockedAdd64(&g_buildingsObserved, observed);
    for (int i = 0; i < TYPE_BUCKETS; ++i)
        if (histogram[i]) InterlockedAdd64(&g_typeHistogram[i], histogram[i]);
    if (newLoadObservation)
    {
        g_identityProcessedLoadSequence = loadSequence;
        g_identityLastReloadMatched = reloadMatched;
        g_identityLastReloadGenerationChanges = reloadGenerationChanges;
    }
    LONG64 publish = StatsPhaseStart();
    for (int i = 0; i < g_factoryExtent; )
    {
        FactorySample& sample = snapshot->factories[i];
        if (sample.seenTick == tick) { ++i; continue; }
        g_factorySamples.erase(sample.building);
        if (i != --g_factoryExtent)
        {
            sample = snapshot->factories[g_factoryExtent];
            g_factorySamples.put(sample.building, i);
        }
    }
    snapshot->sampleCount = g_factoryExtent;
    RetireMissingFactories(tick);
    snapshot->confirmedLoadState = InterlockedCompareExchange64(&g_confirmedLoadState, 0, 0);
    snapshot->boundLoadState = g_boundLoadState;
    snapshot->pendingLoadState = g_pendingLoadState;
    snapshot->contextSettleObservations = g_contextSettleObservations;
    snapshot->contextSettling = (snapshot->confirmedLoadState >> 1) >
                                (snapshot->boundLoadState >> 1) ? 1 : 0;
    snapshot->identityLoadSequence = g_identityProcessedLoadSequence;
    snapshot->saveHooksComplete = InterlockedCompareExchange(&g_saveHooksComplete, 0, 0);
    snapshot->droppedSaveEvents = InterlockedCompareExchange(&g_saveEventDropped, 0, 0);
    snapshot->identityReloadMatched = g_identityLastReloadMatched;
    snapshot->identityReloadGenerationChanges = g_identityLastReloadGenerationChanges;
    snapshot->identityGenerationChanges = g_identityGenerationChanges;
    snapshot->lastReplacedLogicalId = g_lastReplacedLogicalId;
    snapshot->lastChangedLogicalId = g_lastChangedLogicalId;
    snapshot->lastChangedGeneration = g_lastChangedGeneration;
    snapshot->lastChangedTick = g_lastChangedTick;
    if (contextReady) M1PublishIdentitySnapshot(g_identities, g_nextLogicalId);
#if STATS_FEAT_ELECTRICITY_PROBE
    if (g_statsRuntimeFeatures.electricityProbe) StatsElectricityProbeEndFrame();
#endif

    StatsRenderPublishFactories(g_renderFactories, g_renderFactoryCount);
    if (contextReady)
    {
#if STATS_FEAT_SCHEMA_GATE
        static StatsRenderHistoryRequest pendingHistoryRequest;
        static bool historyRequestPending;
        if (historyRequestPending &&
            pendingHistoryRequest.loadState != g_m1ActiveLoadState)
            historyRequestPending = false;
        if (!historyRequestPending)
            historyRequestPending =
                StatsRenderTakeHistoryRequest(&pendingHistoryRequest);
        if (historyRequestPending &&
            M1RequestRenderHistory(&pendingHistoryRequest,
                                   snapshot->year, snapshot->dayOfYear))
            historyRequestPending = false;
        M1ConsumeRenderHistory(g_m1ActiveLoadState);
#endif
    }
    PublishSnapshot(snapshot);
    StatsPerfFinish(PERF_M1, publish);
}

static void FinishElectricityCalibrationDispatch(void)
{
    if (!g_statsRuntimeFeatures.electricityCalibration) return;
    FactorySample* target = NULL;
    int matches = 0;
    if (g_snapshotScratch.activeLoadState)
    {
        for (int index = 0; index < g_snapshotScratch.sampleCount; index++)
        {
            FactorySample* sample = &g_snapshotScratch.factories[index];
            if (sample->logicalId > 0 && sample->generation >= 0 &&
                sample->definitionValid && strcmp(sample->definition, "fabric_factory") == 0)
            {
                target = sample;
                matches++;
            }
        }
    }
    if (matches == 1)
        StatsElectricityCalibrationFinishDispatch(
            target->building, target->logicalId, target->generation,
            g_snapshotScratch.activeLoadState);
    else
        StatsElectricityCalibrationFinishDispatch(NULL, 0, 0, 0);
}

static void h_BuildingDispatch(void* game)
{
    InterlockedIncrement64(&g_dispatchCalls);
    LONG thread = (LONG)GetCurrentThreadId();
    LONG expected = InterlockedCompareExchange(&g_expectedThread, thread, 0);
    if (expected != 0 && expected != thread)
    {
        InterlockedExchange(&g_lastMismatchThread, thread);
        InterlockedIncrement64(&g_threadMismatches);
        o_BuildingDispatch(game);
        return;
    }

    LONG64 calibrationTick = g_observationTick + 1;
    StatsElectricityCalibrationBeginDispatch(calibrationTick, g_m1ActiveLoadState);
    ResetTransactionFrame();
#if STATS_FEAT_HEAT_TRANSACTION_PROBE
    if (g_statsRuntimeFeatures.heatTransactionProbe)
        HeatTransactionProbeBeginDispatch(game, calibrationTick);
#endif
    o_BuildingDispatch(game);
#if STATS_FEAT_HEAT_TRANSACTION_PROBE
    if (g_statsRuntimeFeatures.heatTransactionProbe)
        HeatTransactionProbeEndDispatch(calibrationTick);
#endif
    CloseTransactionFrame();

    if (InterlockedCompareExchange(&g_reporterStarted, 1, 0) == 0)
    {
        HANDLE reporter = CreateThread(NULL, 0, ReporterThread, NULL, 0, NULL);
        if (reporter) CloseHandle(reporter);
        else
        {
            InterlockedExchange(&g_reporterStarted, 0);
            InterlockedIncrement64(&g_observationFaults);
        }
    }

    if (!InterlockedCompareExchange(&g_observationEnabled, 0, 0))
    {
        StatsElectricityCalibrationAbortDispatch();
        return;
    }
    LONG64 tick = ++g_observationTick;
    const LONG64 observationStart = StatsPerfNow();
    __try
    {
        ObserveBuildings((BYTE*)game, tick);
        FinishElectricityCalibrationDispatch();
#if STATS_FEAT_VEHICLE_REGISTRY_PROBE
        // Read-only registry-walkability diagnostic. Self-throttled and guarded
        // by its own SEH, so a probe fault disables only the probe -- never the
        // collector caught by the outer __except below.
        if (g_statsRuntimeFeatures.vehicleRegistryProbe)
            VehicleRegistryProbeObserve(game, tick);
#endif
#if STATS_FEAT_MINE_PROBE
        // Read-only MINE offset-validation probe (MINE_STATS_RE.md V5/V6/V10/V11).
        // Same discipline: own SEH, own throttle, no hook of its own, and it never
        // touches the extraction panel builder.
        if (g_statsRuntimeFeatures.mineProbe)
            MineProbeObserve(game, tick);
#endif
#if STATS_FEAT_HEAT_PROBE
        // Read-only heating-plant census/offset diagnostic. Own SEH and throttle;
        // no hook, product history, network traversal, or transaction attribution.
        if (g_statsRuntimeFeatures.heatProbe)
            HeatProbeObserve(game, tick);
#endif
#if STATS_FEAT_STATION_SERVED_FLOW
        // Vehicle-side served/alight collector. Runs EVERY tick (deltas need
        // per-tick sampling) AFTER StationHistoryEndDispatch (ran inside
        // ObserveBuildings), so identity->building is current and the day bucket
        // open. Own SEH: a fault disables only this lane. Skipped while no context is
        // active: the station pointers it would credit belong to the last one.
        if (g_statsRuntimeFeatures.stationServedFlow && g_snapshotScratch.activeLoadState)
            StatsPerfMeasure(PERF_SERVED, [&] { StationServedFlowObserve(tick, g_snapshotScratch.dayOfYear); });
#endif
    }
    __except (FaultFilter("stats M0.5 dispatcher observation", GetExceptionInformation()))
    {
        g_statsSampleDue = true;
        g_walks[tick & 1].load = 0;
#if STATS_FEAT_ELECTRICITY_PROBE
        if (g_statsRuntimeFeatures.electricityProbe) StatsElectricityProbeAbortFrame();
#endif
        StatsElectricityCalibrationAbortDispatch();
#if STATS_FEAT_STORAGE_HISTORY
        StorageHistoryAbortDispatch();
#endif
#if STATS_FEAT_STATION_HISTORY
        StationHistoryAbortDispatch();
#endif
#if STATS_FEAT_WATER
        WaterHistoryAbortDispatch();
#endif
#if STATS_FEAT_MINE_HISTORY
        MineHistoryAbortDispatch();
#endif
#if STATS_FEAT_HEAT_HISTORY
        HeatHistoryAbortDispatch();
#endif
        PanelFamiliesAbortDispatch();
        DoJobTicketsAbortDispatch();
        InterlockedIncrement64(&g_observationFaults);
        InterlockedExchange(&g_observationEnabled, 0);
    }
    StatsPerfPublish(observationStart, g_snapshotScratch.buildingCount);
}

static void DateFromDayOfYear(int dayOfYear, int* month, int* day)
{
    static const int daysPerMonth[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int value = dayOfYear;
    *month = 1;
    while (*month <= 12 && value >= daysPerMonth[*month - 1])
    {
        value -= daysPerMonth[*month - 1];
        (*month)++;
    }
    *day = value + 1;
}

static void FormatRecipes(char* out, size_t capacity, const RecipeSample* recipes, int count)
{
    size_t used = 0;
    out[0] = 0;
    for (int i = 0; i < count && used < capacity; i++)
    {
        int wrote = _snprintf_s(out + used, capacity - used, _TRUNCATE, "%sr%d=%.6g",
                                i ? "," : "", recipes[i].resource, recipes[i].rate);
        if (wrote < 0) break;
        used += (size_t)wrote;
    }
}

static void FormatAccepted(char* out, size_t capacity, const RecipeSample* recipes,
                           const double* values, int count)
{
    size_t used = 0;
    out[0] = 0;
    for (int i = 0; i < count && used < capacity; i++)
    {
        int wrote = _snprintf_s(out + used, capacity - used, _TRUNCATE,
                                "%s%s=%.9g", i ? "," : "", recipes[i].resourceName,
                                values[i]);
        if (wrote < 0) break;
        used += (size_t)wrote;
    }
}

static void FormatStocks(char* out, size_t capacity, const RecipeSample* recipes,
                         const unsigned char* observed, const double* values, int count)
{
    size_t used = 0;
    out[0] = 0;
    for (int i = 0; i < count && used < capacity; i++)
    {
        int wrote = observed[i]
            ? _snprintf_s(out + used, capacity - used, _TRUNCATE,
                          "%s%s=%.9g", i ? "," : "", recipes[i].resourceName, values[i])
            : _snprintf_s(out + used, capacity - used, _TRUNCATE,
                          "%s%s=?", i ? "," : "", recipes[i].resourceName);
        if (wrote < 0) break;
        used += (size_t)wrote;
    }
}

static void ReportSaveEvents(LONG* consumed)
{
    LONG claimed = InterlockedCompareExchange(&g_saveEventClaims, 0, 0);
    if (claimed > SAVE_TRACE_CAPACITY) claimed = SAVE_TRACE_CAPACITY;
    while (*consumed < claimed)
    {
        SaveTraceEvent* event = &g_saveEvents[*consumed];
        if (!InterlockedCompareExchange(&event->ready, 0, 0)) break;
        LogDiscovery("stats M0.5 SAVE api=%s thread=%lu access=%s%s success=%d last_error=%lu staging=%d folder=\"%s\" leaf=%s",
             SaveApiName(event->api), event->thread,
             (event->access & GENERIC_READ) ? "R" : "-",
             (event->access & GENERIC_WRITE) ? "W" : "-",
             event->succeeded, event->lastError, event->staging, event->folder, event->leaf);
        if (event->transactionAction == 1)
            LogDiscovery("stats M0.5 SAVE_TX CANDIDATE folder=\"%s\" mask=0x%lX required=0x%X opens=%lu max_opens=%d",
                 event->folder, event->transactionMask, SAVE_SENTINEL_ALL,
                 event->transactionOpens, SAVE_TRANSACTION_MAX_OPENS);
        else if (event->transactionAction == 2)
            LogDiscovery("stats M0.5 SAVE_TX CONFIRMED folder=\"%s\" mask=0x%lX sequence=%lld smoketest=%d opens=%lu",
                 event->folder, event->transactionMask, event->confirmedState >> 1,
                 (event->confirmedState & 1) ? 1 : 0, event->transactionOpens);
        (*consumed)++;
    }
}

static void ReportElectricityCalibration(void)
{
    static StatsElectricityCalibrationBracket brackets[
        STATS_ELECTRICITY_CALIBRATION_COPY_CAPACITY];
    int count = StatsElectricityCalibrationCopy(
        brackets, STATS_ELECTRICITY_CALIBRATION_COPY_CAPACITY);
    struct EndpointToLog
    {
        const StatsElectricityCalibrationBracket* bracket;
        const StatsElectricityCalibrationEndpoint* value;
        const char* phase;
    };
    static EndpointToLog ordered[STATS_ELECTRICITY_CALIBRATION_COPY_CAPACITY * 2];
    int orderedCount = 0;
    for (int index = 0; index < count; index++)
    {
        ordered[orderedCount++] = { &brackets[index], &brackets[index].enter, "enter" };
        ordered[orderedCount++] = { &brackets[index], &brackets[index].exit, "exit" };
    }
    for (int index = 1; index < orderedCount; index++)
    {
        EndpointToLog value = ordered[index];
        int insert = index;
        while (insert > 0 &&
               ordered[insert - 1].value->sequence > value.value->sequence)
        {
            ordered[insert] = ordered[insert - 1];
            insert--;
        }
        ordered[insert] = value;
    }
    for (int index = 0; index < orderedCount; index++)
    {
        const StatsElectricityCalibrationBracket* bracket = ordered[index].bracket;
        const char* kind = bracket->boundaryKind == STATS_ELECTRICITY_BOUNDARY_UTILITY
            ? "bd4c0" : "17a740";
        const StatsElectricityCalibrationEndpoint* value = ordered[index].value;
        Logf("stats M3 ELECTRIC_CAL sequence=%llu bracket=%llu boundary=%s_%s callsite=%d tick=%lld load=%lld gap_generation=%lld logical_id=F%04d generation=%d building=%p host_cycles=%llu record=%p record_index=%d available_raw=%.9g service_raw=%.9g electric_consumption_raw=%.9g configured_maximum_raw=%.9g electric_wattage_raw=%.9g offered_snapshot_raw=%.9g factor=%.9g workers=%d needed=%d simulation_delta_valid=%d simulation_delta_raw=%.9g units=uncalibrated",
                 value->sequence, bracket->bracketId, kind, ordered[index].phase,
                 bracket->callsite, bracket->tick, bracket->loadState,
                 bracket->gapGeneration,
                 bracket->logicalId, bracket->generation, bracket->building,
                 value->hostCycles, value->record, value->recordIndex,
                 value->availableRaw, value->serviceRaw,
                 value->acceptedAccumulatorRaw, value->configuredMaximumRaw,
                 value->instantaneousWattageRaw, value->offeredSnapshotRaw,
                 value->productionFactor, value->workers, value->workersNeeded,
                 bracket->simulationDeltaValid, bracket->simulationDeltaRaw);
    }
}

// How long to leave a save association alone after it failed. A failed attempt copies the
// whole archive, and what stopped it - a scanner, a full disk - is still there 50 ms later.
#define SAVE_ASSOCIATION_RETRY_MS 5000

// Gives slots whose folder an earlier version named by spelling their present name. The
// whole folder moves or none of it does, so every lane follows at once.
static void PumpOldSlotNames(void)
{
    static ULONGLONG retryAt;
    static int attempts;
    if (!H || !H->baseDir || GetTickCount64() < retryAt) return;
    for (int i = 0; i < SAVE_OLD_SLOT_CAPACITY; ++i)
    {
        OldSlotName slot = {};
        AcquireSRWLockShared(&g_oldSlotLock);
        bool pending = i < g_oldSlotCount && !g_oldSlots[i].settled;
        if (pending) slot = g_oldSlots[i];
        ReleaseSRWLockShared(&g_oldSlotLock);
        if (!pending) continue;
        char from[MAX_PATH], to[MAX_PATH];
        const char* outcome = NULL;
        DWORD error = 0;
        if (_snprintf_s(from, sizeof(from), _TRUNCATE, "%s\\stats\\%s", H->baseDir, slot.old) < 0 ||
            _snprintf_s(to, sizeof(to), _TRUNCATE, "%s\\stats\\%s", H->baseDir, slot.folder) < 0 ||
            GetFileAttributesA(from) == INVALID_FILE_ATTRIBUTES) {} // nothing was kept there
        else if (GetFileAttributesA(to) != INVALID_FILE_ATTRIBUTES) outcome = "kept, the new name is in use";
        else if (MoveFileExA(from, to, 0)) outcome = "renamed";
        else
        {
            error = GetLastError();
            if (++attempts < 24)
            {
                retryAt = GetTickCount64() + 5000;
                return;
            }
            outcome = "kept, it cannot be renamed";
        }
        attempts = 0;
        if (outcome)
            Logf("stats SAVE_SLOT old=\"%s\" folder=\"%s\" outcome=\"%s\" error=%lu",
                 slot.old, slot.folder, outcome, error);
        AcquireSRWLockExclusive(&g_oldSlotLock);
        g_oldSlots[i].settled = 1;
        ReleaseSRWLockExclusive(&g_oldSlotLock);
    }
}

// Links every save written since the last pump to the history it was written from.
static void PumpSaveAssociations(void)
{
    static bool pendingFactoryAssociated;
    static bool pendingStorageAssociated;
    static bool pendingStationAssociated;
    static bool pendingMineAssociated;
    static bool pendingHeatAssociated;
    static bool pendingWaterAssociated;
    static bool pendingPanelAssociated[PANEL_FAMILIES];
    static bool pendingTicketsAssociated;
    static bool pendingLineageFailureLogged;
    static ULONGLONG retryAt;

    SaveLineageEvent pendingLineage = {};
    while (GetTickCount64() >= retryAt && PeekSaveLineageEvent(&pendingLineage))
    {
        if (OldSlotNamePending(pendingLineage.sourceFolder) ||
            OldSlotNamePending(pendingLineage.destinationFolder)) return;
        if (!pendingFactoryAssociated)
            pendingFactoryAssociated = M1AssociateSave(pendingLineage.sourceFolder,
                                                        pendingLineage.destinationFolder,
                                                        pendingLineage.sourceState);
#if STATS_FEAT_STORAGE_HISTORY
        if (!g_statsRuntimeFeatures.storageHistory)
            pendingStorageAssociated = true;
        else if (!pendingStorageAssociated)
            pendingStorageAssociated = StorageHistoryAssociateSave(
                pendingLineage.sourceFolder, pendingLineage.destinationFolder,
                pendingLineage.sourceState);
#else
        pendingStorageAssociated = true;
#endif
#if STATS_FEAT_STATION_HISTORY
        if (!g_statsRuntimeFeatures.stationHistory)
            pendingStationAssociated = true;
        else if (!pendingStationAssociated)
            pendingStationAssociated = StationHistoryAssociateSave(
                pendingLineage.sourceFolder, pendingLineage.destinationFolder,
                pendingLineage.sourceState);
#else
        pendingStationAssociated = true;
#endif
#if STATS_FEAT_MINE_HISTORY
        if (!g_statsRuntimeFeatures.mineHistory)
            pendingMineAssociated = true;
        else if (!pendingMineAssociated)
            pendingMineAssociated = MineHistoryAssociateSave(
                pendingLineage.sourceFolder, pendingLineage.destinationFolder,
                pendingLineage.sourceState);
#else
        pendingMineAssociated = true;
#endif
#if STATS_FEAT_HEAT_HISTORY
        if (!g_statsRuntimeFeatures.heatHistory)
            pendingHeatAssociated = true;
        else if (!pendingHeatAssociated)
            pendingHeatAssociated = HeatHistoryAssociateSave(
                pendingLineage.sourceFolder, pendingLineage.destinationFolder,
                pendingLineage.sourceState);
#else
        pendingHeatAssociated = true;
#endif
#if STATS_FEAT_WATER
        // This lane and the panels' are linked even when they are off. Switched on again, one
        // would otherwise give a republic the history of whichever its slot belonged to before.
        if (!pendingWaterAssociated)
            pendingWaterAssociated = WaterHistoryAssociateSave(
                pendingLineage.sourceFolder, pendingLineage.destinationFolder,
                pendingLineage.sourceState);
#else
        pendingWaterAssociated = true;
#endif
        bool panelsAssociated = true;
        for (int family = 0; family < PANEL_FAMILIES; ++family)
        {
            if (!pendingPanelAssociated[family])
                pendingPanelAssociated[family] = PanelFamilyAssociateSave(
                    family, pendingLineage.sourceFolder, pendingLineage.destinationFolder,
                    pendingLineage.sourceState);
            panelsAssociated = panelsAssociated && pendingPanelAssociated[family];
        }
        if (!pendingTicketsAssociated)
            pendingTicketsAssociated = DoJobTicketsAssociateSave(
                pendingLineage.sourceFolder, pendingLineage.destinationFolder, pendingLineage.sourceState);
        bool associated = pendingFactoryAssociated && pendingStorageAssociated &&
                          pendingStationAssociated && pendingMineAssociated &&
                          pendingHeatAssociated && pendingWaterAssociated && panelsAssociated &&
                          pendingTicketsAssociated;
        if (!associated)
        {
            if (!pendingLineageFailureLogged)
                Logf("stats SAVE_LINEAGE source=\"%s\" destination=\"%s\" state=%lld associated=0 retry=1 factory=%d storage=%d station=%d mine=%d heat=%d water=%d power=%d services=%d farms=%d distribution=%d trash=%d technical=%d construction=%d rail_office=%d job_tickets=%d",
                     pendingLineage.sourceFolder, pendingLineage.destinationFolder,
                     pendingLineage.sourceState, pendingFactoryAssociated ? 1 : 0,
                     pendingStorageAssociated ? 1 : 0, pendingStationAssociated ? 1 : 0,
                     pendingMineAssociated ? 1 : 0, pendingHeatAssociated ? 1 : 0,
                     pendingWaterAssociated ? 1 : 0, pendingPanelAssociated[PANEL_FAMILY_POWER] ? 1 : 0,
                     pendingPanelAssociated[PANEL_FAMILY_SERVICES] ? 1 : 0,
                     pendingPanelAssociated[PANEL_FAMILY_FARMS] ? 1 : 0,
                     pendingPanelAssociated[PANEL_FAMILY_DISTRIBUTION] ? 1 : 0,
                     pendingPanelAssociated[PANEL_FAMILY_TRASH_STANDS] ? 1 : 0,
                     pendingPanelAssociated[PANEL_FAMILY_TECHNICAL] ? 1 : 0,
                     pendingPanelAssociated[PANEL_FAMILY_CONSTRUCTION] ? 1 : 0,
                     pendingPanelAssociated[PANEL_FAMILY_RAIL_OFFICE] ? 1 : 0,
                     pendingTicketsAssociated ? 1 : 0);
            pendingLineageFailureLogged = true;
            retryAt = GetTickCount64() + SAVE_ASSOCIATION_RETRY_MS;
            return;
        }
        Logf("stats SAVE_LINEAGE source=\"%s\" destination=\"%s\" state=%lld associated=1 factory=1 storage=1 station=1 mine=1 heat=1 water=1 power=1 services=1 farms=1 distribution=1 trash=1 technical=1 construction=1 rail_office=1 job_tickets=1",
             pendingLineage.sourceFolder, pendingLineage.destinationFolder,
             pendingLineage.sourceState);
        CompleteSaveLineageEvent();
        pendingFactoryAssociated = pendingStorageAssociated = pendingStationAssociated = false;
        pendingMineAssociated = pendingHeatAssociated = pendingWaterAssociated = false;
        memset(pendingPanelAssociated, 0, sizeof(pendingPanelAssociated));
        pendingTicketsAssociated = false;
        pendingLineageFailureLogged = false;
    }
}

// Everything the reporter does for the collectors. Saves are linked first: a load of one
// may already be confirmed, and must not be read through the slot's previous link.
static void PumpReporterLanes(void)
{
    PumpOldSlotNames();
    PumpSaveAssociations();
    M1ReporterPump();
#if STATS_FEAT_STORAGE_HISTORY
    StorageHistoryReporterPump();
#endif
#if STATS_FEAT_STATION_HISTORY
    StationHistoryReporterPump();
#endif
#if STATS_FEAT_MINE_HISTORY
    MineHistoryReporterPump();
#endif
#if STATS_FEAT_HEAT_HISTORY
    HeatHistoryReporterPump();
#endif
#if STATS_FEAT_WATER
    WaterHistoryReporterPump();
#endif
    PanelFamiliesReporterPump();
    DoJobTicketsReporterPump();
}

static void ReportPerformance()
{
    AcquireSRWLockExclusive(&g_statsPerfLock);
    StatsPerfWindow window = g_statsPerf;
    g_statsPerf = {};
    ReleaseSRWLockExclusive(&g_statsPerfLock);
    LARGE_INTEGER frequency;
    if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0) return;
    const double us = 1e6 / frequency.QuadPart;
    const double perTick = window.ticks ? us / window.ticks : 0;
    const LONG64* phase = window.sum.phase;
    Logf("stats PERF ticks=%lld tick_avg_us=%.2f tick_max_us=%.2f buildings=%d vehicles=%d "
         "m1_us=%.2f storage_us=%.2f station_us=%.2f served_us=%.2f mine_us=%.2f "
         "heat_us=%.2f water_us=%.2f panels_us=%.2f tickets_us=%.2f "
         "renders=%lld render_avg_us=%.2f render_max_us=%.2f",
         window.ticks, window.total * perTick, window.maximum * us,
         window.buildings, window.sum.vehicles, phase[PERF_M1] * perTick,
         phase[PERF_STORAGE] * perTick, phase[PERF_STATION] * perTick,
         phase[PERF_SERVED] * perTick, phase[PERF_MINE] * perTick,
         phase[PERF_HEAT] * perTick, phase[PERF_WATER] * perTick,
         phase[PERF_PANELS] * perTick, phase[PERF_TICKETS] * perTick,
         window.renders, window.renders ? window.renderTotal * us / window.renders : 0,
         window.renderMaximum * us);
}

static DWORD WINAPI ReporterThread(void*)
{
    LONG64 previousCalls = 0;
    LONG64 previousBuildings = 0;
    LONG64 previousTypes[TYPE_BUCKETS] = {0};
    int previousYear = -1;
    int previousDay = -1;
    LONG consumedSaveEvents = 0;
    LONG previousDropped = 0;
    LONG64 previousIdentityLoad = 0;
    LONG64 previousConfirmedLoad = 0;
    LONG64 previousBoundLoad = 0;
    int previousSettleObservations = -1;
    LONG previousGenerationChanges = 0;
    LONG previousLineageDropped = 0;
    DWORD nextReport = GetTickCount() + g_reportMs;

    for (;;)
    {
        Sleep(50);
        PumpReporterLanes();
        ReportElectricityCalibration();
        DWORD now = GetTickCount();
        if ((LONG)(now - nextReport) < 0) continue;
        nextReport = now + g_reportMs;
        ReportPerformance();
        LONG64 calls = InterlockedCompareExchange64(&g_dispatchCalls, 0, 0);
        LONG64 buildings = InterlockedCompareExchange64(&g_buildingsObserved, 0, 0);
        LogDiscovery("stats M0.5 EVIDENCE thread=%ld ticks=%lld window_ticks=%lld buildings_per_tick=%lld observed_buildings=%lld window_buildings=%lld invalid_buildings=%lld invalid_types=%lld faults=%lld observation_enabled=%ld thread_mismatches=%lld last_mismatch_thread=%ld",
             InterlockedCompareExchange(&g_expectedThread, 0, 0), calls, calls - previousCalls,
             InterlockedCompareExchange64(&g_lastBuildingCount, 0, 0), buildings, buildings - previousBuildings,
             InterlockedCompareExchange64(&g_invalidBuildings, 0, 0),
             InterlockedCompareExchange64(&g_invalidTypes, 0, 0),
             InterlockedCompareExchange64(&g_observationFaults, 0, 0),
             InterlockedCompareExchange(&g_observationEnabled, 0, 0),
             InterlockedCompareExchange64(&g_threadMismatches, 0, 0),
             InterlockedCompareExchange(&g_lastMismatchThread, 0, 0));
        previousCalls = calls;
        previousBuildings = buildings;

        ReportSaveEvents(&consumedSaveEvents);
        LONG dropped = InterlockedCompareExchange(&g_saveEventDropped, 0, 0);
        if (dropped != previousDropped)
        {
            LogDiscovery("stats M0.5 SAVE events_dropped=%ld new_dropped=%ld capacity=%d trace_exhausted=%d",
                 dropped, dropped - previousDropped, SAVE_TRACE_CAPACITY, dropped > 0 ? 1 : 0);
            previousDropped = dropped;
        }
        LONG lineageDropped = InterlockedCompareExchange(&g_saveLineageDropped, 0, 0);
        if (lineageDropped != previousLineageDropped)
        {
            Logf("stats STORAGE_LINEAGE events_dropped=%ld new_dropped=%ld capacity=%d",
                 lineageDropped, lineageDropped - previousLineageDropped,
                 SAVE_LINEAGE_EVENT_CAPACITY);
            previousLineageDropped = lineageDropped;
        }

        for (int type = 0; type < TYPE_BUCKETS; type++)
        {
            LONG64 count = InterlockedCompareExchange64(&g_typeHistogram[type], 0, 0);
            if (count != previousTypes[type])
            {
                LogDiscovery("stats M0.5 type=%d window_observations=%lld total_observations=%lld",
                     type, count - previousTypes[type], count);
                previousTypes[type] = count;
            }
        }

        static ProbeSnapshot snapshot; // reporter only; too large for a thread stack
        if (g_statsRuntimeFeatures.discoveryLogging && CopySnapshot(&snapshot))
        {
            if (snapshot.year != previousYear || snapshot.dayOfYear != previousDay)
            {
                if (snapshot.dayOfYear >= 0)
                {
                    int month, day;
                    DateFromDayOfYear(snapshot.dayOfYear, &month, &day);
                    LogDiscovery("stats M0.5 CALENDAR year=%d day_of_year=%d local_date=%04d-%02d-%02d",
                         snapshot.year, snapshot.dayOfYear, snapshot.year, month, day);
                }
                else LogDiscovery("stats M0.5 CALENDAR invalid year=%d day_of_year=%d", snapshot.year, snapshot.dayOfYear);
                previousYear = snapshot.year;
                previousDay = snapshot.dayOfYear;
            }

            int active[METRIC_COUNT] = {0};
            int clothingDefinitions = 0;
            int canonicalClothingDefinitions = 0;
            int fabricDefinitions = 0;
            int recipeBearingFactories = 0;
            for (int i = 0; i < snapshot.sampleCount; i++)
            {
                for (size_t metric = 0; metric < METRIC_COUNT; metric++)
                    if (snapshot.factories[i].current[metric] > g_epsilon) active[metric]++;
                if (RecipeRate(&snapshot.factories[i], METRIC_OUTPUT, 38) > 0.0f)
                    clothingDefinitions++;
                if (strcmp(snapshot.factories[i].definition, "clothing_factory") == 0)
                    canonicalClothingDefinitions++;
                if (strcmp(snapshot.factories[i].definition, "fabric_factory") == 0)
                    fabricDefinitions++;
                if (M1IsRegistered(&snapshot.factories[i])) recipeBearingFactories++;
            }

            bool answersMatch = snapshot.type6Count == 11 &&
                                 snapshot.sampleCount == snapshot.type6Count &&
                                 snapshot.invalidRecipes == 0 &&
                                 snapshot.invalidDefinitions == 0 &&
                                  snapshot.definitionMismatches == 0 &&
                                  clothingDefinitions == 2 && fabricDefinitions == 1 &&
                                  recipeBearingFactories == 11;
            for (size_t metric = 0; metric < METRIC_COUNT; metric++)
                answersMatch = answersMatch && active[metric] == kMetrics[metric].expectedActive;
            LONG64 snapshotLoadSequence = snapshot.boundLoadState >> 1;
            bool snapshotSmoketestContext = (snapshot.boundLoadState & 1) != 0;
            bool gated = snapshot.contextSettling == 0 && snapshotLoadSequence > 0 &&
                         snapshot.confirmedLoadState == snapshot.boundLoadState &&
                         snapshotSmoketestContext &&
                         snapshot.saveHooksComplete == 1 && snapshot.droppedSaveEvents == 0;
            const char* answerStatus = !gated ? "NOT_GATED" :
                                       (snapshot.invalidDefinitions > 0 ? "NOT_READY" :
                                        (answersMatch ? "PASS" : "FAIL"));
            LogDiscovery("stats M0.5 KNOWN_ANSWER %s gate=%d bound_sequence=%lld bound_smoketest_context=%d confirmed_sequence=%lld settling=%d settle_observations=%d required_settle=%d save_hooks_complete=%ld dropped_events=%ld type6=%d expected_type6=11 recipe_factories=%d expected_recipe_factories=11 clothes_active=%d expected_clothes=2 fabric_output_active=%d expected_fabric=1 coal_active=%d expected_coal=0 clothes_producer_definitions=%d expected_clothes_producer_definitions=2 canonical_clothing_definitions=%d variant_clothing_definitions=%d fabric_definitions=%d expected_fabric_definitions=1 epsilon=%.6g samples=%d invalid_recipes=%d expected_invalid_recipes=0 invalid_definitions=%d expected_invalid_definitions=0 definition_mismatches=%d expected_definition_mismatches=0",
                 answerStatus, gated ? 1 : 0, snapshotLoadSequence,
                 snapshotSmoketestContext ? 1 : 0, snapshot.confirmedLoadState >> 1,
                 snapshot.contextSettling, snapshot.contextSettleObservations,
                 CONTEXT_SETTLE_OBSERVATIONS, snapshot.saveHooksComplete,
                  snapshot.droppedSaveEvents, snapshot.type6Count, recipeBearingFactories,
                  active[0], active[1], active[2],
                  clothingDefinitions, canonicalClothingDefinitions,
                  clothingDefinitions - canonicalClothingDefinitions,
                  fabricDefinitions, g_epsilon, snapshot.sampleCount,
                 snapshot.invalidRecipes, snapshot.invalidDefinitions,
                 snapshot.definitionMismatches);

            if (snapshot.confirmedLoadState != previousConfirmedLoad)
            {
                LogDiscovery("stats M0.5 CONTEXT CONFIRMED sequence=%lld smoketest=%d pending_settle=%d required_settle=%d",
                     snapshot.confirmedLoadState >> 1, (snapshot.confirmedLoadState & 1) ? 1 : 0,
                     snapshot.contextSettleObservations, CONTEXT_SETTLE_OBSERVATIONS);
                previousConfirmedLoad = snapshot.confirmedLoadState;
            }
            if (snapshot.contextSettling &&
                snapshot.contextSettleObservations != previousSettleObservations)
            {
                LogDiscovery("stats M0.5 CONTEXT SETTLING confirmed_sequence=%lld observations=%d required=%d stable_building_count=%d",
                     snapshot.confirmedLoadState >> 1, snapshot.contextSettleObservations,
                     CONTEXT_SETTLE_OBSERVATIONS, snapshot.buildingCount);
                previousSettleObservations = snapshot.contextSettleObservations;
            }
            if (snapshot.boundLoadState != previousBoundLoad)
            {
                LogDiscovery("stats M0.5 CONTEXT BOUND sequence=%lld smoketest=%d building_count=%d settle_required=%d",
                     snapshot.boundLoadState >> 1, (snapshot.boundLoadState & 1) ? 1 : 0,
                     snapshot.buildingCount, CONTEXT_SETTLE_OBSERVATIONS);
                previousBoundLoad = snapshot.boundLoadState;
                previousSettleObservations = -1;
            }

            int clothingFactories = 0;
            int distinctClothingIds = 0;
            for (int i = 0; i < snapshot.sampleCount; i++)
            {
                if (RecipeRate(&snapshot.factories[i], METRIC_OUTPUT, 38) <= 0.0f) continue;
                clothingFactories++;
                bool unique = snapshot.factories[i].logicalId >= 0;
                for (int j = 0; j < i && unique; j++)
                    if (RecipeRate(&snapshot.factories[j], METRIC_OUTPUT, 38) > 0.0f &&
                        snapshot.factories[j].logicalId == snapshot.factories[i].logicalId)
                        unique = false;
                if (unique) distinctClothingIds++;
            }
            LogDiscovery("stats M0.5 IDENTITY clothing_factories=%d distinct_logical_ids=%d distinct_two=%d generation_changes=%ld last_change_id=F%04d last_change_generation=%d last_change_tick=%lld unobserved_gap_detection=0 adjacent_observation_replacement_detection=0",
                 clothingFactories, distinctClothingIds,
                 clothingFactories == 2 && distinctClothingIds == 2 ? 1 : 0,
                 snapshot.identityGenerationChanges, snapshot.lastChangedLogicalId,
                 snapshot.lastChangedGeneration, snapshot.lastChangedTick);
            if (snapshot.identityLoadSequence != previousIdentityLoad)
            {
                LogDiscovery("stats M0.5 IDENTITY_RELOAD load_sequence=%lld matched=%d expected_matches=%d generation_changes=%d generations_stable=%d scope=observed_dispatch_continuity_only adjacent_replacement_ambiguity=undetectable",
                     snapshot.identityLoadSequence, snapshot.identityReloadMatched,
                     snapshot.type6Count, snapshot.identityReloadGenerationChanges,
                     snapshot.identityReloadMatched == snapshot.type6Count &&
                     snapshot.identityReloadGenerationChanges == 0 ? 1 : 0);
                previousIdentityLoad = snapshot.identityLoadSequence;
            }
            if (snapshot.identityGenerationChanges != previousGenerationChanges)
            {
                LogDiscovery("stats M0.5 IDENTITY_GENERATION total_changes=%ld new_changes=%ld previous_logical_id=F%04d new_logical_id=F%04d generation=%d observed_reappearance_tick=%lld",
                     snapshot.identityGenerationChanges,
                     snapshot.identityGenerationChanges - previousGenerationChanges,
                     snapshot.lastReplacedLogicalId, snapshot.lastChangedLogicalId,
                     snapshot.lastChangedGeneration,
                     snapshot.lastChangedTick);
                previousGenerationChanges = snapshot.identityGenerationChanges;
            }

            for (int i = 0; i < snapshot.sampleCount; i++)
            {
                const FactorySample* sample = &snapshot.factories[i];
                char production[256], consumption[256], acceptedOut[256], acceptedIn[256], stockIn[256];
                FormatRecipes(production, sizeof(production), sample->production, sample->productionCount);
                FormatRecipes(consumption, sizeof(consumption), sample->consumption, sample->consumptionCount);
                FormatAccepted(acceptedOut, sizeof(acceptedOut), sample->production,
                               sample->acceptedProduction, sample->productionCount);
                FormatAccepted(acceptedIn, sizeof(acceptedIn), sample->consumption,
                               sample->acceptedConsumption, sample->consumptionCount);
                FormatStocks(stockIn, sizeof(stockIn), sample->consumption,
                             sample->stockObserved, sample->inputStock,
                             sample->consumptionCount);
                LogDiscovery("stats M0.5 FACTORY logical_id=F%04d generation=%d generation_changed=%d def=\"%s\" desc_index=%d serial=%d qx=%d qz=%d recipe_sig=%016llX x=%.3f z=%.3f completion=%.6g factor=%.6g workers=%d needed=%d current_out={clothes:%.6g,fabric:%.6g,coal:%.6g} production={%s} consumption={%s} tx_observed=%d tx_complete=%d tx_applies=%d accepted_out={%s} accepted_in={%s} stock_complete=%d stock_in={%s}",
                     sample->logicalId, sample->generation, sample->generationChanged,
                     sample->definition, sample->descriptorIndex, sample->serializationIndex,
                     sample->quantizedX, sample->quantizedZ,
                     sample->recipeSignature, sample->x, sample->z, sample->completion, sample->factor,
                     sample->workers, sample->workersNeeded, sample->current[0], sample->current[1],
                     sample->current[2], production, consumption,
                     sample->transactionObserved, sample->transactionComplete,
                     sample->transactionApplyCount, acceptedOut, acceptedIn,
                      sample->stockComplete, stockIn);
            }
#if STATS_FEAT_ELECTRICITY_PROBE
            if (g_statsRuntimeFeatures.electricityProbe)
            {
                static StatsElectricityRawSample electricity[STATS_ELECTRICITY_PROBE_CAPACITY];
                int electricityCount = StatsElectricityProbeCopy(
                    electricity, STATS_ELECTRICITY_PROBE_CAPACITY,
                    snapshot.observationTick, snapshot.activeLoadState);
                for (int i = 0; i < electricityCount; i++)
                    LogDiscovery("stats M3 ELECTRIC_RAW logical_id=F%04d generation=%d tick=%lld consumed_accumulator=%.9g instantaneous_wattage=%.9g configured_maximum=%.9g units=uncalibrated",
                         electricity[i].logicalId, electricity[i].generation,
                         electricity[i].tick, electricity[i].consumedAccumulatorRaw,
                         electricity[i].instantaneousWattageRaw,
                         electricity[i].configuredMaximumRaw);
            }
#endif
        }
        else LogDiscovery("stats M0.5 SNAPSHOT unavailable_or_busy");

        LONG droppedRows = InterlockedCompareExchange(&g_m1DroppedRows, 0, 0);
        LONG ioErrors = InterlockedCompareExchange(&g_m1IoErrors, 0, 0);
        LONG pendingGap = InterlockedCompareExchange(&g_m1PendingGap, 0, 0);
        LONG invalidSamples = InterlockedCompareExchange(&g_m1InvalidSamples, 0, 0);
        LONG64 eligibleSamples = InterlockedCompareExchange64(&g_m1EligibleSamples, 0, 0);
        LONG64 integratedTicks = InterlockedCompareExchange64(&g_m1IntegratedTicks, 0, 0);
        const char* health = !g_m1ActiveLoadState ? "NOT_GATED" :
                             (droppedRows == 0 && ioErrors == 0 &&
                              invalidSamples == 0 && eligibleSamples > 0 && integratedTicks > 0 &&
                              InterlockedCompareExchange64(&g_observationFaults, 0, 0) == 0 &&
                              InterlockedCompareExchange64(&g_buildingFaults, 0, 0) == 0
                              ? "PASS" : "FAIL");
        Logf("stats M1 HEALTH %s context=%lld eligible_samples=%lld integrated_ticks=%lld rows_written=%ld ring_depth=%lld dropped_rows=%ld pending_gap=%ld io_errors=%ld invalid_samples=%ld building_faults=%lld observation_faults=%lld",
             health, g_m1ActiveLoadState >> 1,
             eligibleSamples, integratedTicks,
             InterlockedCompareExchange(&g_m1RowsWritten, 0, 0),
             InterlockedCompareExchange64(&g_m1RingHead, 0, 0) -
             InterlockedCompareExchange64(&g_m1RingTail, 0, 0),
             droppedRows, pendingGap, ioErrors, invalidSamples,
             InterlockedCompareExchange64(&g_buildingFaults, 0, 0),
             InterlockedCompareExchange64(&g_observationFaults, 0, 0));
        Logf("stats M3 TRANSACTION_SHADOW enabled=%ld apply_calls=%lld ordinary_records=%lld invalid_frames=%lld overflows=%lld",
             InterlockedCompareExchange(&g_transactionCaptureEnabled, 0, 0),
             InterlockedCompareExchange64(&g_transactionApplyCalls, 0, 0),
             InterlockedCompareExchange64(&g_transactionOrdinaryRecords, 0, 0),
             InterlockedCompareExchange64(&g_transactionInvalidFrames, 0, 0),
             InterlockedCompareExchange64(&g_transactionOverflows, 0, 0));
        StatsElectricityCalibrationHealth calibrationHealth = {};
        StatsElectricityCalibrationGetHealth(&calibrationHealth);
        Logf("stats M3 ELECTRIC_CAL_HEALTH enabled=%d published=%lld invalid_brackets=%lld dropped_brackets=%lld gap_generation=%lld ring_depth=%lld",
             g_electricCalibrationEnabled, calibrationHealth.published,
             calibrationHealth.invalidBrackets, calibrationHealth.droppedBrackets,
             calibrationHealth.gapGeneration, calibrationHealth.ringDepth);
#if STATS_FEAT_STORAGE_HISTORY
        StorageRenderHealth storageHealth = StorageRenderGetHealth();
        // live/published make hook_calls=0 readable: live=0 means no warehouse
        // exists to open at all, live>0 with hook_calls=0 means one exists but the
        // game never routed its panel to the builder we hook (cross-read with the
        // one-shot "stats PANEL_SUBJECT hook=..." lines).
        int storageLive = 0, storagePublished = 0;
        StorageHistoryGetTrackedCounts(&storageLive, &storagePublished);
        // Collection-side day accounting. The line above this one was entirely
        // render-side, so a day silently rejected by the collector was invisible.
        // days_closed must equal days_complete + days_rejected; the rejected_*
        // causes are NOT a partition and may sum higher. Diagnostic only.
        StorageDayHealth storageDays = {};
        StorageHistoryGetDayHealth(&storageDays);
        Logf("stats STORAGE_HEALTH configured=%d installed=%d render=%d interaction=%d graph=%d hook_calls=%llu panels=%llu render_faults=%llu interaction_faults=%llu graph_faults=%llu live=%d published=%d days_closed=%llu days_complete=%llu days_rejected=%llu rejected_no_weight=%llu rejected_invalid_samples=%llu rejected_scan_gap=%llu rejected_resource_math=%llu rejected_resource_gap=%llu invalid_samples=%llu overflows=%llu dropped_rows=%llu io_errors=%llu archive=%d",
             storageHealth.configured, storageHealth.installed,
             storageHealth.renderEnabled, storageHealth.interactionEnabled,
             storageHealth.graphEnabled, storageHealth.hookCalls,
             storageHealth.panelsDrawn, storageHealth.renderFaults,
             storageHealth.interactionFaults, storageHealth.graphFaults,
             storageLive, storagePublished,
             storageDays.daysClosed, storageDays.daysComplete, storageDays.daysRejected,
             storageDays.rejectedNoWeight, storageDays.rejectedInvalidSamples,
             storageDays.rejectedScanGap, storageDays.rejectedResourceMath,
             storageDays.rejectedResourceGap, storageDays.invalidSamples,
             storageDays.overflows, storageDays.droppedRows, storageDays.ioErrors,
             storageDays.archiveHealthy);
#endif
#if STATS_FEAT_STATION_HISTORY
        StationRenderHealth stationHealth = StationRenderGetHealth();
        // Collection-side day accounting, same treatment as STORAGE_HEALTH.
        // days_closed must equal days_complete + days_rejected; the rejected_*
        // causes are NOT a partition and may sum higher. Diagnostic only.
        StorageDayHealth stationDays = {};
        StationHistoryGetDayHealth(&stationDays);
        Logf("stats STATION_HEALTH configured=%d installed=%d render=%d interaction=%d graph=%d hook_calls=%llu panels=%llu render_faults=%llu interaction_faults=%llu graph_faults=%llu days_closed=%llu days_complete=%llu days_rejected=%llu rejected_no_weight=%llu rejected_invalid_samples=%llu rejected_scan_gap=%llu rejected_resource_math=%llu rejected_resource_gap=%llu invalid_samples=%llu overflows=%llu dropped_rows=%llu io_errors=%llu archive=%d",
             stationHealth.configured, stationHealth.installed,
             stationHealth.renderEnabled, stationHealth.interactionEnabled,
             stationHealth.graphEnabled, stationHealth.hookCalls,
             stationHealth.panelsDrawn, stationHealth.renderFaults,
             stationHealth.interactionFaults, stationHealth.graphFaults,
             stationDays.daysClosed, stationDays.daysComplete, stationDays.daysRejected,
             stationDays.rejectedNoWeight, stationDays.rejectedInvalidSamples,
             stationDays.rejectedScanGap, stationDays.rejectedResourceMath,
             stationDays.rejectedResourceGap, stationDays.invalidSamples,
             stationDays.overflows, stationDays.droppedRows, stationDays.ioErrors,
             stationDays.archiveHealthy);
#endif
#if STATS_FEAT_WATER
        WaterHistoryHealth waterHistory = {};
        WaterPanelProbeHealth waterPanel = {};
        WaterHistoryGetHealth(&waterHistory);
        WaterPanelProbeGetHealth(&waterPanel);
        if (g_statsRuntimeFeatures.water)
            Logf("stats WATER_HEALTH enabled=%d ready=%d live=%d archive=%d invalid_samples=%llu overflows=%llu dropped_rows=%llu io_errors=%llu render_faults=%llu panel_faulted=%d hook_calls=%llu type97_panels=%llu type98_panels=%llu attribution_mismatches=%llu invalid_rates=%llu panel_faults=%llu quality=unavailable",
                 waterHistory.enabled, waterHistory.identityReady, waterHistory.live,
                 waterHistory.archiveHealthy, waterHistory.invalidSamples, waterHistory.overflows,
                 waterHistory.droppedRows, waterHistory.ioErrors, waterHistory.renderFaults,
                 waterPanel.faulted, waterPanel.hookCalls, waterPanel.type97Panels,
                 waterPanel.type98Panels, waterPanel.attributionMismatches,
                 waterPanel.invalidRates, waterPanel.faults);
#endif
        for (int family = 0; family < PANEL_FAMILIES; ++family)
        {
            LaneHealth lane;
            LaneGetHealth(PanelFamilyLane(family), &lane);
            if (lane.enabled)
                Logf("stats PANEL_HEALTH family=%s ready=%d live=%d archive=%d invalid_samples=%llu overflows=%llu dropped_rows=%llu io_errors=%llu render_faults=%llu universal_hook=%d",
                     PanelFamilySpec(family)->tag, lane.ready, lane.live, lane.archiveHealthy,
                     lane.invalidSamples, lane.overflows, lane.droppedRows, lane.ioErrors,
                     lane.renderFaults, StatsRenderUniversalHookState());
        }
        if (g_statsRuntimeFeatures.doJobTickets)
        {
            DoJobTicketsHealth jobs;
            DoJobTicketsGetHealth(&jobs);
            Logf("stats JOB_TICKETS_HEALTH ready=%d offices=%d following=%d trips=%llu discarded=%llu archive=%d invalid_samples=%llu overflows=%llu vehicle_overflows=%llu dropped_rows=%llu dropped_days=%llu io_errors=%llu",
                 jobs.lane.ready, jobs.lane.live, jobs.following, jobs.trips, jobs.discarded,
                 jobs.lane.archiveHealthy, jobs.lane.invalidSamples, jobs.lane.overflows, jobs.overflows,
                 jobs.lane.droppedRows, jobs.droppedDays, jobs.lane.ioErrors);
        }
#if STATS_FEAT_HEAT_HISTORY
        if (g_statsRuntimeFeatures.heatHistory)
        {
            HeatHistoryHealth heat = {};
            HeatHistoryGetHealth(&heat);
            // The verdict itself lives in heat_history.cpp so it can be
            // asserted outside the game. It no longer reads the grand
            // missingTransactions total, because that total counts idle ticks
            // and an idle heating plant in July is normal play, not a fault.
            const char* heatStatus = HeatHistoryHealthFailed(&heat) ? "FAIL" : "PASS";
            Logf("stats HEAT HEALTH %s enabled=%d hook_installed=%d live=%d published=%d "
                 "observed=%llu eligible=%llu integrated=%llu missing_tx=%llu "
                 "missing_hook_down=%llu idle_ticks=%llu "
                 "missing_callsite2_only=%llu missing_record_empty=%llu missing_not_captured=%llu "
                 "idle_zero_active=%d idle_zero_intervals=%llu "
                 "incomplete_tx=%llu incomplete_walks=%llu invalid_samples=%llu "
                  "overflows=%llu render_faults=%llu archive=%d dropped_rows=%llu "
                  "io_errors=%llu canary=%s "
                 "transaction_callsite=1 output=local_generated delivered=unavailable "
                 "capacity_model=demand low_output_alert=disabled",
                 heatStatus, heat.enabled, heat.hookInstalled, heat.live, heat.published,
                 heat.observed, heat.eligible, heat.integrated, heat.missingTransactions,
                 heat.missingHookDown, heat.missingNoRecord,
                 heat.missingCallsite2Only, heat.missingRecordEmpty, heat.missingNotCaptured,
                 heat.idleZeroActive, heat.idleZeroIntervals,
                 heat.incompleteTransactions, heat.incompleteWalks, heat.invalidSamples,
                  heat.overflows, heat.renderFaults, heat.archiveHealthy,
                  heat.droppedRows, heat.ioErrors,
                 heat.canary[0] ? heat.canary : "none");
        }
#endif
#if STATS_FEAT_MINE_HISTORY
        if (g_statsRuntimeFeatures.mineHistory)
        {
            MineHistoryHealth mineHistory = {};
            MineRenderHealth mineRender = MineRenderGetHealth();
            MineHistoryGetHealth(&mineHistory);
            // PASS/FAIL is decided by the canaries, and every one of them fails
            // CLOSED (a trip freezes collection and refuses to draw):
            //   rate_model  V5 - +0xDDC must eventually exceed 1.0 on a producing
            //               mine rated above 1/workday. If it never does it is
            //               behaving like the factory's 0..1 factor and every
            //               integrated number would be wrong by the recipe rate.
            //   max_rate    V6 - the $PRODUCTION rating must be readable somewhere.
            //   stock       V10 - the on-site store at +0x970 must scan to
            //               something structurally possible.
            //   render      the panel lane must not have faulted.
            // rate_gt1=0 while rated_producing is still small is NOT a failure -
            // it is "not enough evidence yet", which is why the threshold exists.
            // An INERT collector is a failure too, and it must say so: mines were
            // handed to the sampler for a sustained period and not one was
            // admitted. Without this, "live=0" reads the same as "this republic
            // has no mines" - which is exactly how the first M-1 run lost 10,666
            // ticks to a silent uncounted rejection. The rej_* counters below
            // name the cause; obs/eligible bound it.
            bool inert = mineHistory.observed >= 256 && mineHistory.eligible == 0;
            bool persistenceFault = !mineHistory.archiveHealthy ||
                                    mineHistory.droppedRows != 0 || mineHistory.ioErrors != 0;
            const char* health = mineHistory.canaryTripped || mineRender.renderFaults ||
                                  inert || persistenceFault ? "FAIL" : "PASS";
            Logf("stats MINE HEALTH %s canary=%s inert=%d history=%d live=%d published=%d "
                 "observed=%llu eligible=%llu deposit_seen=0x%X deposit_skipped=%llu "
                 "rej_args=%llu rej_typedesc=%llu rej_type=%llu rej_deposit_read=%llu "
                 "rej_fields=%llu rej_geometry=%llu rej_descriptor_name=%llu "
                 "soft_name_unreadable=%llu soft_name_mismatch=%llu soft_demolished=%llu "
                 "samples=%llu producing=%llu rate_zero=%llu rated_producing=%llu "
                 "rate_gt1=%llu rate_over_rating=%llu maxrate_ok=%llu maxrate_bad=%llu "
                 "stock_checks=%llu stock_bad=%llu "
                  "invalid_samples=%llu overflows=%llu archive=%d dropped_rows=%llu io_errors=%llu "
                  "last_rate=%.6g last_maxrate=%.6g "
                 "configured=%d installed=%d render=%d already_hooked=%d hook_calls=%llu "
                 "panels=%llu render_faults=%llu type_rejects=%llu",
                 health, mineHistory.canaryTripped ? mineHistory.canary : "none",
                 inert ? 1 : 0,
                 mineHistory.enabled, mineHistory.live, mineHistory.published,
                 mineHistory.observed, mineHistory.eligible, mineHistory.depositSeen,
                 mineHistory.depositSkipped,
                 mineHistory.rejArgs, mineHistory.rejTypeDesc, mineHistory.rejType,
                 mineHistory.rejDepositRead, mineHistory.rejFields,
                 mineHistory.rejGeometry, mineHistory.rejDescriptorName,
                 mineHistory.softNameUnreadable, mineHistory.softNameMismatch,
                 mineHistory.softDemolished,
                 mineHistory.samples, mineHistory.producingSamples, mineHistory.rateZero,
                 mineHistory.ratedProducing, mineHistory.rateOverOne,
                 mineHistory.rateOverRating, mineHistory.maxRateReadable,
                 mineHistory.maxRateUnreadable, mineHistory.stockChecks,
                 mineHistory.stockImplausible,
                  mineHistory.invalidSamples, mineHistory.overflows,
                  mineHistory.archiveHealthy, mineHistory.droppedRows, mineHistory.ioErrors,
                 mineHistory.lastRate, mineHistory.lastMaxRate,
                 mineRender.configured, mineRender.installed, mineRender.renderEnabled,
                 mineRender.alreadyHooked, mineRender.hookCalls, mineRender.panelsDrawn,
                 mineRender.renderFaults, mineRender.typeRejects);
        }
#endif

    }
}

extern "C" __declspec(dllexport) unsigned TsmPluginApiVersion(void)
{
    return TSM_API_VERSION;
}

extern "C" __declspec(dllexport) int TsmPluginInit(const TsmHost* host, TsmPluginInfo* info)
{
    TsmBind(host);
    void** printLeftUnicode = FindIatSlot(g_exe, DLL_ENGINE,
        "?PrintLeftUnicode@C3D_FONTMANAGER@@QEAAXPEAVC3D_FONT@@MMKPEB_WZZ");
    void** getString = FindIatSlot(g_exe, DLL_ENGINE,
        "?GetString@C3D_LANGUAGE@@QEAAPEA_WH@Z");
    StatsRenderInit(host, g_exeBase, printLeftUnicode ? *printLeftUnicode : NULL,
                    getString ? *getString : NULL);
    // Travel-time unit conversion for the station "Avg travel" display.
    StatsRenderSetTravelUnits(ConfigFloat("servedflow", "p70_units_per_hour", 114.0f),
                              ConfigFloat("servedflow", "despawn_hours", 5.0f));
    info->name = "stats";
    info->version = "0.9.5-beta";
    LoadSettings();
#if STATS_FEAT_ELECTRICITY_PROBE
    if (g_statsRuntimeFeatures.electricityProbe) StatsElectricityProbeInit(host);
#endif
    StatsElectricityCalibrationInit(host, g_electricCalibrationEnabled,
        g_workersBegin, g_workersEnd, g_workersNeeded, g_factor,
        g_timerObject, g_timerStep);
#if STATS_FEAT_STORAGE_HISTORY
    StorageHistoryConfig storageConfig = {};
    storageConfig.enabled = g_statsRuntimeFeatures.storageHistory;
    storageConfig.exeBase = g_exeBase;
    storageConfig.resourceVectorRva = g_resourceVector;
    storageConfig.resourceStride = g_resourceStride;
    storageConfig.buildingTypeDescOffset = g_buildingTypeDesc;
    storageConfig.typeDescTypeOffset = g_typeDescType;
    storageConfig.typeDescNameOffset = g_descriptorName;
    storageConfig.buildingDefinitionOffset = g_buildingDefName;
    storageConfig.serializationIndexOffset = g_serialIndex;
    storageConfig.positionXOffset = g_positionX;
    storageConfig.positionZOffset = g_positionZ;
    storageConfig.completionOffset = g_completion;
    storageConfig.demolishedOffset = 0xEA8;
    storageConfig.storageVectorOffset = 0x970;
    if (!StorageHistoryInit(host, &storageConfig))
    {
        Logf("stats STORAGE FAILED initialization");
        g_statsRuntimeFeatures.storageHistory = 0;
    }
    StorageRenderInit(host, g_exeBase, printLeftUnicode ? *printLeftUnicode : NULL,
                      g_statsRuntimeFeatures.storageHistory,
                      g_statsRuntimeFeatures.storageRender,
                      g_statsRuntimeFeatures.storageInteraction);
#endif
#if STATS_FEAT_STATION_HISTORY
    StationHistoryConfig stationConfig = {};
    stationConfig.enabled = g_statsRuntimeFeatures.stationHistory;
    stationConfig.exeBase = g_exeBase;
    stationConfig.buildingTypeDescOffset = g_buildingTypeDesc;
    stationConfig.typeDescTypeOffset = g_typeDescType;
    stationConfig.typeDescSubtypeOffset = g_stationSubtype;
    stationConfig.typeDescNameOffset = g_descriptorName;
    stationConfig.buildingDefinitionOffset = g_buildingDefName;
    stationConfig.serializationIndexOffset = g_serialIndex;
    stationConfig.positionXOffset = g_positionX;
    stationConfig.positionZOffset = g_positionZ;
    stationConfig.completionOffset = g_completion;
    stationConfig.demolishedOffset = 0xEA8;
    stationConfig.waitingVectorOffset = g_stationWaitingVec;
    stationConfig.personTouristOffset = g_stationTourist;
    stationConfig.personStudentOffset = g_stationStudent;
    stationConfig.personWorkerFlagOffset = g_stationWorker;
    stationConfig.personTripMetricOffset = g_stationTrip;
    stationConfig.personTripRefineOffset = g_stationTripRefine;
    stationConfig.flowEnabled = g_statsRuntimeFeatures.stationFlow;
    stationConfig.dockedVehicleOffset = g_stationDockedVehicle;
    stationConfig.vehicleStationBackptrOffset = g_stationVehicleBackptr;
    stationConfig.vehiclePhaseOffset = g_stationVehiclePhase;
    stationConfig.vehicleLoadBeginOffset = g_stationVehicleLoadBeg;
    stationConfig.vehicleLoadEndOffset = g_stationVehicleLoadEnd;
    // When the vehicle-side collector owns SERVED/ALIGHT, gate off the dead
    // Building+0xBB0 load-delta path inside AccumulateFlow (arrivals/gaveup stay).
    stationConfig.servedFlowEnabled = g_statsRuntimeFeatures.stationServedFlow;
    stationConfig.adjustedWorkersEnabled = g_statsRuntimeFeatures.stationAdjustedWorkers;
    stationConfig.busFillEnabled = g_statsRuntimeFeatures.stationBusFill;
    stationConfig.carriedThroughEnabled = g_statsRuntimeFeatures.stationCarriedThrough;
    if (!StationHistoryInit(host, &stationConfig))
    {
        Logf("stats STATION FAILED initialization");
        g_statsRuntimeFeatures.stationHistory = 0;
        g_statsRuntimeFeatures.stationServedFlow = 0;
        g_statsRuntimeFeatures.stationBusFill = 0;
        g_statsRuntimeFeatures.stationCarriedThrough = 0;
    }
    StationRenderInit(host, g_exeBase, printLeftUnicode ? *printLeftUnicode : NULL,
                      g_statsRuntimeFeatures.stationHistory,
                      g_statsRuntimeFeatures.stationRender,
                      g_statsRuntimeFeatures.stationInteraction);
#endif
#if STATS_FEAT_STATION_SERVED_FLOW
    StationServedFlowConfig servedFlowConfig = {};
    servedFlowConfig.enabled = g_statsRuntimeFeatures.stationServedFlow;
    servedFlowConfig.exeBase = g_exeBase;
    servedFlowConfig.registryBeginRva = ConfigDword("servedflow", "registry_begin_rva", 0xA317E8);
    servedFlowConfig.registryEndRva   = ConfigDword("servedflow", "registry_end_rva", 0xA317F0);
    servedFlowConfig.vehicleSize      = ConfigDword("servedflow", "vehicle_size", 0x1C30);
    servedFlowConfig.countCap         = ConfigDword("servedflow", "count_cap", 65536);
    servedFlowConfig.reportEveryTicks = ConfigDword("servedflow", "report_every_ticks", 256);
    servedFlowConfig.parentOffset          = ConfigDword("servedflow", "parent", 0x398);
    servedFlowConfig.stationOffset         = ConfigDword("servedflow", "station", 0x528);
    servedFlowConfig.phaseOffset           = ConfigDword("servedflow", "phase", 0x594);
    servedFlowConfig.loadBeginOffset       = ConfigDword("servedflow", "load_begin", 0x4A8);
    servedFlowConfig.loadEndOffset         = ConfigDword("servedflow", "load_end", 0x4B0);
    servedFlowConfig.buildingTypeDescOffset = g_buildingTypeDesc;
    servedFlowConfig.typeDescTypeOffset     = g_typeDescType;
    servedFlowConfig.stationType            = g_stationType;
    servedFlowConfig.routeBeginOffset       = ConfigDword("servedflow", "route_begin", 0x680);
    servedFlowConfig.routeEndOffset         = ConfigDword("servedflow", "route_end", 0x688);
    servedFlowConfig.routeIndexOffset       = ConfigDword("servedflow", "route_index", 0x698);
    servedFlowConfig.adjustedWorkersEnabled = g_statsRuntimeFeatures.stationAdjustedWorkers;
    servedFlowConfig.personCommuteOffset    = ConfigDword("servedflow", "person_travel_time", 0x70);
    servedFlowConfig.personRoleFlagOffset   = ConfigDword("servedflow", "person_role", 0x748);
    // Bus fill (load factor). Offsets are version-pinned in [servedflow]; they were
    // runtime-validated by the VEHPROBE loadfactor probe before this shipped.
    servedFlowConfig.busFillEnabled          = g_statsRuntimeFeatures.stationBusFill;
    servedFlowConfig.vehTypeDescOffset       = ConfigDword("servedflow", "veh_typedesc", 0x1748);
    servedFlowConfig.transportTypeOffset     = ConfigDword("servedflow", "transport_type", 0x8650);
    servedFlowConfig.capacityOffset          = ConfigDword("servedflow", "capacity", 0x8654);
    servedFlowConfig.passengerTransportType  = ConfigDword("servedflow", "passenger_transport_type", 7);
    // Carried past: derived from values the walk already reads (onboard count +
    // the same load-decrease deltas that feed ALIGHTINGS). No new offsets to pin.
    servedFlowConfig.carriedThroughEnabled   = g_statsRuntimeFeatures.stationCarriedThrough;
    servedFlowConfig.discoveryLogging        = g_statsRuntimeFeatures.discoveryLogging;
    {
        static const float kLadderThr[8] = { 0.0f, 30.0f, 60.0f, 90.0f, 120.0f, 150.0f, 180.0f, 210.0f };
        static const float kLadderWt[8]  = { 1.0f, 1.2f, 1.5f, 2.0f, 2.5f, 3.0f, 3.5f, 4.0f };
        for (int b = 0; b < 8; ++b)
        {
            char tk[16], wk[16];
            _snprintf_s(tk, sizeof(tk), _TRUNCATE, "ladder_t%d", b);
            _snprintf_s(wk, sizeof(wk), _TRUNCATE, "ladder_w%d", b);
            servedFlowConfig.ladderThreshold[b] = ConfigFloat("servedflow", tk, kLadderThr[b]);
            servedFlowConfig.ladderWeight[b] = ConfigFloat("servedflow", wk, kLadderWt[b]);
        }
    }
    if (!StationServedFlowInit(host, &servedFlowConfig))
    {
        Logf("stats SERVEDFLOW FAILED initialization");
        g_statsRuntimeFeatures.stationServedFlow = 0;
        g_statsRuntimeFeatures.stationBusFill = 0;
        g_statsRuntimeFeatures.stationCarriedThrough = 0;
    }
    else if (g_statsRuntimeFeatures.stationServedFlow)
    {
        Logf("stats SERVEDFLOW enabled registry=exe+0x%lX..0x%lX station=+0x%lX phase=+0x%lX report_every_ticks=%lu (old 0xBB0 served path gated off)",
             servedFlowConfig.registryBeginRva, servedFlowConfig.registryEndRva,
             servedFlowConfig.stationOffset, servedFlowConfig.phaseOffset,
             servedFlowConfig.reportEveryTicks);
        if (g_statsRuntimeFeatures.stationBusFill)
            Logf("stats SERVEDFLOW bus fill enabled typedesc=+0x%lX transport_type=+0x%lX (==%lu) capacity=+0x%lX (consists skipped)",
                 servedFlowConfig.vehTypeDescOffset, servedFlowConfig.transportTypeOffset,
                 servedFlowConfig.passengerTransportType, servedFlowConfig.capacityOffset);
        if (g_statsRuntimeFeatures.stationCarriedThrough)
            Logf("stats SERVEDFLOW carried-past enabled (per visit: onboard on arrival "
                 "minus alighted here; credited when the visit closes; no new offsets)");
    }
#endif
#if STATS_FEAT_WATER
    WaterHistoryConfig waterConfig = {};
    waterConfig.enabled = g_statsRuntimeFeatures.water;
    waterConfig.buildingTypeDescOffset = g_buildingTypeDesc;
    waterConfig.typeDescTypeOffset = g_typeDescType;
    waterConfig.typeDescNameOffset = g_descriptorName;
    waterConfig.serializationIndexOffset = g_serialIndex;
    waterConfig.positionXOffset = g_positionX;
    waterConfig.positionZOffset = g_positionZ;
    waterConfig.completionOffset = g_completion;
    waterConfig.demolishedOffset = WATER_DEMOLISHED_OFFSET;
    waterConfig.processingRateOffset = WATER_PROCESSING_RATE_OFFSET;
    waterConfig.productivityOffset = g_factor;
    waterConfig.workersBeginOffset = g_workersBegin;
    waterConfig.workersEndOffset = g_workersEnd;
    waterConfig.workersNeededOffset = g_workersNeeded;
    waterConfig.consumptionRecipesOffset = g_consumption;
    waterConfig.productionRecipesOffset = g_production;
    waterConfig.recipeEntrySize = g_recipeEntrySize;
    if (!WaterHistoryInit(host, &waterConfig))
    {
        Logf("stats WATER FAILED initialization");
        g_statsRuntimeFeatures.water = 0;
    }
    WaterPanelProbeConfig waterPanelConfig = {};
    waterPanelConfig.enabled = g_statsRuntimeFeatures.water;
    waterPanelConfig.buildingTypeDescOffset = g_buildingTypeDesc;
    waterPanelConfig.typeDescTypeOffset = g_typeDescType;
    waterPanelConfig.typeDescNameOffset = g_descriptorName;
    waterPanelConfig.buildingDefinitionOffset = g_buildingDefName;
    waterPanelConfig.consumptionRecipesOffset = g_consumption;
    waterPanelConfig.productionRecipesOffset = g_production;
    waterPanelConfig.recipeEntrySize = g_recipeEntrySize;
    WaterPanelProbeInit(host, &waterPanelConfig);
#endif
    PanelFamilyConfig panelConfig = {};
    panelConfig.enabled[PANEL_FAMILY_POWER] = g_statsRuntimeFeatures.powerplant;
    panelConfig.enabled[PANEL_FAMILY_SERVICES] = g_statsRuntimeFeatures.services;
    panelConfig.enabled[PANEL_FAMILY_FARMS] = g_statsRuntimeFeatures.farms;
    panelConfig.enabled[PANEL_FAMILY_DISTRIBUTION] = g_statsRuntimeFeatures.distributionOffice;
    panelConfig.enabled[PANEL_FAMILY_TRASH_STANDS] = g_statsRuntimeFeatures.trashStands;
    panelConfig.enabled[PANEL_FAMILY_TECHNICAL] = g_statsRuntimeFeatures.technicalServices;
    panelConfig.enabled[PANEL_FAMILY_CONSTRUCTION] = g_statsRuntimeFeatures.constructionOffice;
    panelConfig.enabled[PANEL_FAMILY_RAIL_OFFICE] = g_statsRuntimeFeatures.railOffice;
    panelConfig.buildingTypeDescOffset = g_buildingTypeDesc;
    panelConfig.typeDescTypeOffset = g_typeDescType;
    panelConfig.typeDescNameOffset = g_descriptorName;
    panelConfig.positionXOffset = g_positionX;
    panelConfig.positionZOffset = g_positionZ;
    panelConfig.completionOffset = g_completion;
    panelConfig.factorOffset = g_factor;
    panelConfig.workersBeginOffset = g_workersBegin;
    panelConfig.workersEndOffset = g_workersEnd;
    panelConfig.workersNeededOffset = g_workersNeeded;
    panelConfig.consumptionRecipesOffset = g_consumption;
    panelConfig.productionRecipesOffset = g_production;
    panelConfig.recipeEntrySize = g_recipeEntrySize;
    PanelFamiliesInit(host, &panelConfig);
    g_statsRuntimeFeatures.powerplant = panelConfig.enabled[PANEL_FAMILY_POWER];
    g_statsRuntimeFeatures.services = panelConfig.enabled[PANEL_FAMILY_SERVICES];
    g_statsRuntimeFeatures.farms = panelConfig.enabled[PANEL_FAMILY_FARMS];
    g_statsRuntimeFeatures.distributionOffice = panelConfig.enabled[PANEL_FAMILY_DISTRIBUTION];
    g_statsRuntimeFeatures.trashStands = panelConfig.enabled[PANEL_FAMILY_TRASH_STANDS];
    g_statsRuntimeFeatures.technicalServices = panelConfig.enabled[PANEL_FAMILY_TECHNICAL];
    g_statsRuntimeFeatures.constructionOffice = panelConfig.enabled[PANEL_FAMILY_CONSTRUCTION];
    g_statsRuntimeFeatures.railOffice = panelConfig.enabled[PANEL_FAMILY_RAIL_OFFICE];
    g_statsRuntimeFeatures.doJobTickets =
        DoJobTicketsInit(host, g_statsRuntimeFeatures.doJobTickets != 0, &panelConfig) ? 1 : 0;
    StatsRenderSetDefinitions(g_descriptorVector, g_descriptorStride, g_descriptorName);
    StatsRenderSetSettledLoad(SettledLoad);
#if STATS_FEAT_DASHBOARD
    DashboardConfig dashboardConfig = {};
    dashboardConfig.enabled = g_statsRuntimeFeatures.dashboard;
    dashboardConfig.hotkey = (int)ConfigDword("dashboard", "hotkey_vk", VK_F8);
    dashboardConfig.maxRows = (int)ConfigDword("dashboard", "max_rows", 12);
    dashboardConfig.defaultTab = (int)ConfigDword("dashboard", "default_tab", DASHBOARD_TAB_ALERTS);
    dashboardConfig.clickToJump = ConfigDword("dashboard", "click_to_jump", 1) ? 1 : 0;
    dashboardConfig.hideConstruction = ConfigDword("dashboard", "hide_under_construction", 1) ? 1 : 0;
    dashboardConfig.buildingsBeginOffset = g_buildingsBegin;
    dashboardConfig.buildingsEndOffset = g_buildingsEnd;
    dashboardConfig.positionXOffset = g_positionX;
    dashboardConfig.context = SettledContext;
    LoadDashboardThresholds(dashboardConfig.alerts);
    DashboardInit(host, g_exeBase, &dashboardConfig);
    DashboardSetTownLookup(StatsBuildingTown);
    DashboardSetEmptyTargets(PanelFamilyCopyEmptyTargets);
    // The reporter supplies closed-day percentages. There is no volume meter.
    DashboardSetWaterConsumers(FactoryCopyWaterConsumers, nullptr);
    DashboardSetDrillDown(g_statsRuntimeFeatures.doJobTickets ? StatsJobTicketLine : NULL);
#endif
#if STATS_FEAT_VEHICLE_REGISTRY_PROBE
    VehicleRegistryProbeConfig vehProbeConfig = {};
    vehProbeConfig.enabled = g_statsRuntimeFeatures.vehicleRegistryProbe;
    vehProbeConfig.exeBase = g_exeBase;
    vehProbeConfig.registryBeginRva  = ConfigDword("vehprobe", "registry_begin_rva", 0xA317E8);
    vehProbeConfig.registryEndRva    = ConfigDword("vehprobe", "registry_end_rva", 0xA317F0);
    vehProbeConfig.vehicleSize       = ConfigDword("vehprobe", "vehicle_size", 0x1C30);
    vehProbeConfig.countCap          = ConfigDword("vehprobe", "count_cap", 65536);
    vehProbeConfig.reportEveryTicks  = ConfigDword("vehprobe", "report_every_ticks", 256);
    vehProbeConfig.detailLineCap     = ConfigDword("vehprobe", "detail_line_cap", 24);
    vehProbeConfig.parentOffset            = ConfigDword("vehprobe", "parent", 0x398);
    vehProbeConfig.stationPrimaryOffset    = ConfigDword("vehprobe", "station_primary", 0x538);
    vehProbeConfig.stationFallbackOffset   = ConfigDword("vehprobe", "station_fallback", 0x528);
    vehProbeConfig.physicalOffset          = ConfigDword("vehprobe", "physical", 0x5E8);
    vehProbeConfig.consistChildStateOffset = ConfigDword("vehprobe", "consist_child_state", 0x182C);
    vehProbeConfig.atStationFlagOffset     = ConfigDword("vehprobe", "at_station_flag_offset", 0x5FD);
    vehProbeConfig.loadBeginOffset         = ConfigDword("vehprobe", "load_begin", 0x4A8);
    vehProbeConfig.loadEndOffset           = ConfigDword("vehprobe", "load_end", 0x4B0);
    vehProbeConfig.phaseOffset             = ConfigDword("vehprobe", "phase", 0x594);
    vehProbeConfig.lineOffset              = ConfigDword("vehprobe", "line", 0x650);
    // Station identification reuses the same building-polymorphism spine the collector uses.
    vehProbeConfig.buildingTypeDescOffset   = g_buildingTypeDesc;
    vehProbeConfig.typeDescTypeOffset       = g_typeDescType;
    vehProbeConfig.typeDescNameOffset       = g_descriptorName;
    vehProbeConfig.serializationIndexOffset = g_serialIndex;
    vehProbeConfig.stationType              = g_stationType;
    vehProbeConfig.alightCandEnabled   = ConfigDword("vehprobe", "alight_cand", 1) ? 1 : 0;
    vehProbeConfig.destTargetOffset    = ConfigDword("vehprobe", "dest_target", 0x4F0);
    vehProbeConfig.homeBaseOffset      = ConfigDword("vehprobe", "home_base", 0x4F8);
    vehProbeConfig.stationBackptrOffset = ConfigDword("vehprobe", "station_backptr", 0xC80);
    vehProbeConfig.routeBeginOffset    = ConfigDword("vehprobe", "route_begin", 0x680);
    vehProbeConfig.routeEndOffset      = ConfigDword("vehprobe", "route_end", 0x688);
    vehProbeConfig.routeIndexOffset    = ConfigDword("vehprobe", "route_index", 0x698);
    vehProbeConfig.weightProbeEnabled  = ConfigDword("vehprobe", "weight_probe", 1) ? 1 : 0;
    vehProbeConfig.personCommuteOffset = ConfigDword("vehprobe", "person_commute", 0x70);
    vehProbeConfig.personRoleFlagOffset = ConfigDword("vehprobe", "person_role_flag", 0x748);
    vehProbeConfig.calibProbeEnabled   = ConfigDword("vehprobe", "calib_probe", 1) ? 1 : 0;
    vehProbeConfig.buildingsBeginOffset = g_buildingsBegin;
    vehProbeConfig.buildingsEndOffset  = g_buildingsEnd;
    vehProbeConfig.waitingVectorOffset = g_stationWaitingVec;
    vehProbeConfig.personWorkProgressOffset = ConfigDword("vehprobe", "person_work_progress", 0x90);
    vehProbeConfig.factoryType         = FACTORY_TYPE;
    vehProbeConfig.loadFactorProbeEnabled = ConfigDword("vehprobe", "loadfactor_probe", 1) ? 1 : 0;
    vehProbeConfig.vehTypeDescOffset   = ConfigDword("vehprobe", "veh_typedesc", 0x1748);
    vehProbeConfig.transportTypeOffset = ConfigDword("vehprobe", "transport_type", 0x8650);
    vehProbeConfig.capacityOffset      = ConfigDword("vehprobe", "capacity", 0x8654);
    if (!VehicleRegistryProbeInit(host, &vehProbeConfig))
    {
        Logf("stats VEHPROBE FAILED initialization");
        g_statsRuntimeFeatures.vehicleRegistryProbe = 0;
    }
    else if (g_statsRuntimeFeatures.vehicleRegistryProbe)
    {
        Logf("stats VEHPROBE enabled registry=exe+0x%lX..0x%lX vehicle_size=0x%lX count_cap=%lu report_every_ticks=%lu detail_line_cap=%lu",
             vehProbeConfig.registryBeginRva, vehProbeConfig.registryEndRva,
             vehProbeConfig.vehicleSize, vehProbeConfig.countCap,
             vehProbeConfig.reportEveryTicks, vehProbeConfig.detailLineCap);
    }
#endif
#if STATS_FEAT_MINE_PROBE
    // Read-only MINE offset-validation probe. Version-pinned [mineprobe] offsets;
    // the polymorphism-spine offsets are shared with the collector so the probe can
    // never disagree with it about what a "type 7" building is.
    MineProbeConfig mineProbeConfig = {};
    mineProbeConfig.enabled = g_statsRuntimeFeatures.mineProbe;
    mineProbeConfig.buildingsBeginOffset = g_buildingsBegin;
    mineProbeConfig.buildingsEndOffset   = g_buildingsEnd;
    mineProbeConfig.countCap             = ConfigDword("mineprobe", "count_cap", 100000);
    mineProbeConfig.reportEveryTicks     = ConfigDword("mineprobe", "report_every_ticks", 128);
    mineProbeConfig.detailLineCap        = ConfigDword("mineprobe", "detail_line_cap", 16);
    mineProbeConfig.buildingTypeDescOffset   = g_buildingTypeDesc;
    mineProbeConfig.typeDescTypeOffset       = g_typeDescType;
    mineProbeConfig.typeDescNameOffset       = g_descriptorName;
    mineProbeConfig.serializationIndexOffset = g_serialIndex;
    mineProbeConfig.mineType             = ConfigDword("mineprobe", "mine_type", 7);
    mineProbeConfig.rateOffset           = ConfigDword("mineprobe", "rate", 0xDDC);
    mineProbeConfig.smoothedRateOffset   = ConfigDword("mineprobe", "smoothed_rate", 0xDE0);
    mineProbeConfig.qualityOffset        = ConfigDword("mineprobe", "quality", 0xDF8);
    mineProbeConfig.depositTypeOffset    = ConfigDword("mineprobe", "deposit_type", 0x370);
    mineProbeConfig.productionRecipesOffset = g_production;
    mineProbeConfig.recipeEntrySize      = g_recipeEntrySize;
    mineProbeConfig.workersBeginOffset   = g_workersBegin;
    mineProbeConfig.workersEndOffset     = g_workersEnd;
    mineProbeConfig.workersNeededOffset  = g_workersNeeded;
    mineProbeConfig.mechanismsBeginOffset  = ConfigDword("mineprobe", "mechanisms_begin", 0xC70);
    mineProbeConfig.mechanismsEndOffset    = ConfigDword("mineprobe", "mechanisms_end", 0xC78);
    mineProbeConfig.mechanismsNeededOffset = ConfigDword("mineprobe", "mechanisms_needed", 0xA30);
    mineProbeConfig.storageVectorOffset   = ConfigDword("mineprobe", "storage_vector", 0x970);
    mineProbeConfig.storageRecordStride   = ConfigDword("mineprobe", "storage_record_stride", 0xE0);
    mineProbeConfig.storageCapacityOffset = ConfigDword("mineprobe", "storage_capacity", 0x8C);
    mineProbeConfig.storageEntryStride    = ConfigDword("mineprobe", "storage_entry_stride", 0x10);
    mineProbeConfig.storageRecordCap      = ConfigDword("mineprobe", "storage_record_cap", 64);
    mineProbeConfig.powerPointerOffset    = ConfigDword("mineprobe", "power_pointer", 0x10E8);
    if (!MineProbeInit(host, &mineProbeConfig))
    {
        Logf("stats MINEPROBE FAILED initialization");
        g_statsRuntimeFeatures.mineProbe = 0;
    }
    else if (g_statsRuntimeFeatures.mineProbe)
    {
        Logf("stats MINEPROBE enabled type=%lu rate=0x%lX smoothed_rate=0x%lX quality=0x%lX deposit_type=0x%lX production=0x%lX mechanisms=0x%lX..0x%lX/0x%lX storage=0x%lX stride=0x%lX power_pointer=0x%lX report_every_ticks=%lu detail_line_cap=%lu",
             mineProbeConfig.mineType, mineProbeConfig.rateOffset,
             mineProbeConfig.smoothedRateOffset, mineProbeConfig.qualityOffset,
             mineProbeConfig.depositTypeOffset, mineProbeConfig.productionRecipesOffset,
             mineProbeConfig.mechanismsBeginOffset, mineProbeConfig.mechanismsEndOffset,
             mineProbeConfig.mechanismsNeededOffset, mineProbeConfig.storageVectorOffset,
             mineProbeConfig.storageRecordStride, mineProbeConfig.powerPointerOffset,
             mineProbeConfig.reportEveryTicks, mineProbeConfig.detailLineCap);
    }
#endif
#if STATS_FEAT_HEAT_PROBE
    HeatProbeConfig heatProbeConfig = {};
    heatProbeConfig.enabled = g_statsRuntimeFeatures.heatProbe;
    heatProbeConfig.buildingsBeginOffset = g_buildingsBegin;
    heatProbeConfig.buildingsEndOffset = g_buildingsEnd;
    heatProbeConfig.countCap = ConfigDword("heatprobe", "count_cap", 100000);
    heatProbeConfig.reportEveryTicks = ConfigDword("heatprobe", "report_every_ticks", 128);
    heatProbeConfig.detailLineCap = ConfigDword("heatprobe", "detail_line_cap", 16);
    heatProbeConfig.buildingTypeDescOffset = g_buildingTypeDesc;
    heatProbeConfig.typeDescTypeOffset = g_typeDescType;
    heatProbeConfig.typeDescNameOffset = g_descriptorName;
    heatProbeConfig.serializationIndexOffset = g_serialIndex;
    heatProbeConfig.heatPlantType = ConfigDword("heatprobe", "heat_plant_type", 70);
    heatProbeConfig.heatSubstationType = ConfigDword("heatprobe", "heat_substation_type", 71);
    heatProbeConfig.heatSwitchType = ConfigDword("heatprobe", "heat_switch_type", 72);
    heatProbeConfig.factorOffset = ConfigDword("heatprobe", "factor", 0xDDC);
    heatProbeConfig.workersBeginOffset = g_workersBegin;
    heatProbeConfig.workersEndOffset = g_workersEnd;
    // Runtime-confirmed on type 70: td+0xA1C is the panel's maximum staffing,
    // not its unresolved middle requested/assigned figure.
    heatProbeConfig.workersMaxOffset = g_workersNeeded;
    heatProbeConfig.workersCountCap = ConfigDword("heatprobe", "workers_count_cap", 4096);
    heatProbeConfig.consumptionRecipesOffset = g_consumption;
    heatProbeConfig.productionRecipesOffset = g_production;
    heatProbeConfig.recipeEntrySize = g_recipeEntrySize;
    heatProbeConfig.recipeCountCap = ConfigDword("heatprobe", "recipe_count_cap", 16);
    heatProbeConfig.storageVectorOffset = ConfigDword("heatprobe", "storage_vector", 0x970);
    heatProbeConfig.storageRecordStride = ConfigDword("heatprobe", "storage_record_stride", 0xE0);
    heatProbeConfig.storageKindOffset = ConfigDword("heatprobe", "storage_kind", 0x90);
    heatProbeConfig.storageCapacityOffset = ConfigDword("heatprobe", "storage_capacity", 0x8C);
    heatProbeConfig.storageEntryStride = ConfigDword("heatprobe", "storage_entry_stride", 0x10);
    heatProbeConfig.storageRecordCap = ConfigDword("heatprobe", "storage_record_cap", 16);
    heatProbeConfig.storageEntryCap = ConfigDword("heatprobe", "storage_entry_cap", 64);
    heatProbeConfig.storageTotalEntryCap = ConfigDword("heatprobe", "storage_total_entry_cap", 128);
    heatProbeConfig.heatStorageKind = ConfigDword("heatprobe", "heat_storage_kind", 14);
    heatProbeConfig.windowBuildingOffset = ConfigDword("heatprobe", "window_building", 0x240);
    if (!HeatProbeInit(host, &heatProbeConfig))
    {
        Logf("stats HEATPROBE FAILED initialization");
        g_statsRuntimeFeatures.heatProbe = 0;
    }
    else if (g_statsRuntimeFeatures.heatProbe)
    {
        Logf("stats HEATPROBE enabled types=%lu/%lu/%lu factor=0x%lX recipes=0x%lX/0x%lX "
             "storage=0x%lX stride=0x%lX kind=0x%lX heat_kind=%lu report_every_ticks=%lu detail_line_cap=%lu",
             heatProbeConfig.heatPlantType, heatProbeConfig.heatSubstationType,
             heatProbeConfig.heatSwitchType, heatProbeConfig.factorOffset,
             heatProbeConfig.consumptionRecipesOffset, heatProbeConfig.productionRecipesOffset,
             heatProbeConfig.storageVectorOffset, heatProbeConfig.storageRecordStride,
             heatProbeConfig.storageKindOffset, heatProbeConfig.heatStorageKind,
             heatProbeConfig.reportEveryTicks, heatProbeConfig.detailLineCap);
        Logf("stats HEATPROBE gates output_can_answer=V1,V2,V7,V8,V9 "
             "output_cannot_alone=V3(single-hook ownership needs code/plugin audit),V4,V5(transaction probe deferred)");
    }
#endif
#if STATS_FEAT_HEAT_TRANSACTION_PROBE
    HeatTransactionProbeConfig heatTxConfig = {};
    heatTxConfig.enabled = g_statsRuntimeFeatures.heatTransactionProbe;
    heatTxConfig.heatPlantType = ConfigDword("heattxprobe", "heat_plant_type", 70);
    heatTxConfig.buildingsBeginOffset = g_buildingsBegin;
    heatTxConfig.buildingsEndOffset = g_buildingsEnd;
    heatTxConfig.buildingsCountCap = ConfigDword("heattxprobe", "buildings_count_cap", 8192);
    heatTxConfig.buildingTypeDescOffset = g_buildingTypeDesc;
    heatTxConfig.typeDescTypeOffset = g_typeDescType;
    heatTxConfig.typeDescNameOffset = g_descriptorName;
    heatTxConfig.serializationIndexOffset = g_serialIndex;
    heatTxConfig.summaryVectorOffset = ConfigDword("heattxprobe", "summary_vector", 0x08);
    heatTxConfig.summaryRecordStride = ConfigDword("heattxprobe", "summary_record_stride", 0x28);
    heatTxConfig.summaryRecordCap = ConfigDword("heattxprobe", "summary_record_cap", 128);
    heatTxConfig.reportEveryTicks = ConfigDword("heattxprobe", "report_every_ticks", 128);
    heatTxConfig.detailLineCap = ConfigDword("heattxprobe", "detail_line_cap", 16);
    H->configString("plugins\\stats.ini", "heattxprobe", "expected_positive_resource",
                    heatTxConfig.expectedPositiveResource,
                    sizeof(heatTxConfig.expectedPositiveResource), "heat");
    H->configString("plugins\\stats.ini", "heattxprobe", "expected_negative_resource",
                    heatTxConfig.expectedNegativeResource,
                    sizeof(heatTxConfig.expectedNegativeResource), "coal");
    if (!HeatTransactionProbeInit(host, &heatTxConfig))
    {
        Logf("stats HEATTXPROBE FAILED initialization");
        g_statsRuntimeFeatures.heatTransactionProbe = 0;
    }
    else if (g_statsRuntimeFeatures.heatTransactionProbe)
    {
        Logf("stats HEATTXPROBE configured type=%lu summary=+0x%lX stride=0x%lX cap=%lu "
             "expected=+%s/-%s report_every_ticks=%lu detail_line_cap=%lu hook=shared",
             heatTxConfig.heatPlantType, heatTxConfig.summaryVectorOffset,
             heatTxConfig.summaryRecordStride, heatTxConfig.summaryRecordCap,
             heatTxConfig.expectedPositiveResource, heatTxConfig.expectedNegativeResource,
             heatTxConfig.reportEveryTicks, heatTxConfig.detailLineCap);
    }
#endif
#if STATS_FEAT_HEAT_HISTORY
    HeatHistoryConfig heatConfig = {};
    heatConfig.enabled = g_statsRuntimeFeatures.heatHistory;
    heatConfig.heatPlantType = ConfigDword("heatprobe", "heat_plant_type", 70);
    heatConfig.buildingTypeDescOffset = g_buildingTypeDesc;
    heatConfig.typeDescTypeOffset = g_typeDescType;
    heatConfig.typeDescNameOffset = g_descriptorName;
    heatConfig.serializationIndexOffset = g_serialIndex;
    heatConfig.positionXOffset = g_positionX;
    heatConfig.positionZOffset = g_positionZ;
    heatConfig.completionOffset = g_completion;
    heatConfig.factorOffset = ConfigDword("heatprobe", "factor", 0xDDC);
    heatConfig.workersBeginOffset = g_workersBegin;
    heatConfig.workersEndOffset = g_workersEnd;
    heatConfig.workersMaxOffset = g_workersNeeded;
    heatConfig.workersCountCap = ConfigDword("heatprobe", "workers_count_cap", 4096);
    heatConfig.consumptionRecipesOffset = g_consumption;
    heatConfig.productionRecipesOffset = g_production;
    heatConfig.recipeEntrySize = g_recipeEntrySize;
    heatConfig.recipeCountCap = ConfigDword("heatprobe", "recipe_count_cap", 16);
    heatConfig.storageVectorOffset = ConfigDword("heatprobe", "storage_vector", 0x970);
    heatConfig.storageRecordStride = ConfigDword("heatprobe", "storage_record_stride", 0xE0);
    heatConfig.storageKindOffset = ConfigDword("heatprobe", "storage_kind", 0x90);
    heatConfig.storageCapacityOffset = ConfigDword("heatprobe", "storage_capacity", 0x8C);
    heatConfig.storageEntryStride = ConfigDword("heatprobe", "storage_entry_stride", 0x10);
    heatConfig.storageRecordCap = ConfigDword("heatprobe", "storage_record_cap", 16);
    heatConfig.storageEntryCap = ConfigDword("heatprobe", "storage_entry_cap", 64);
    heatConfig.storageTotalEntryCap = ConfigDword("heatprobe", "storage_total_entry_cap", 128);
    heatConfig.heatStorageKind = ConfigDword("heatprobe", "heat_storage_kind", 14);
    heatConfig.heatGJDisplayFactor = ConfigFloat("heat", "heat_gj_display_factor", 0.02f);
    if (!HeatHistoryInit(host, &heatConfig))
    {
        Logf("stats HEAT FAILED initialization");
        g_statsRuntimeFeatures.heatHistory = 0;
        g_statsRuntimeFeatures.heatRender = 0;
    }
#endif
#if STATS_FEAT_MINE_HISTORY
    MineHistoryConfig mineConfig = {};
    mineConfig.enabled = g_statsRuntimeFeatures.mineHistory;
    mineConfig.mineType = g_mineType;
    mineConfig.depositMask = ConfigDword("mine", "deposit_mask", MINE_DEPOSIT_MASK_ORE_GRAVEL);
    mineConfig.buildingTypeDescOffset = g_buildingTypeDesc;
    mineConfig.typeDescTypeOffset = g_typeDescType;
    mineConfig.typeDescNameOffset = g_descriptorName;
    mineConfig.buildingDefinitionOffset = g_buildingDefName;
    mineConfig.serializationIndexOffset = g_serialIndex;
    mineConfig.positionXOffset = g_positionX;
    mineConfig.positionZOffset = g_positionZ;
    mineConfig.completionOffset = g_completion;
    mineConfig.demolishedOffset = 0xEA8;
    mineConfig.depositTypeOffset = g_mineDepositType;
    mineConfig.rateOffset = g_mineRate;
    mineConfig.productionRecipesOffset = g_production;
    mineConfig.recipeEntrySize = g_recipeEntrySize;
    mineConfig.storageVectorOffset = ConfigDword("mine", "storage_vector", 0x970);
    mineConfig.storageRecordStride = ConfigDword("mine", "storage_record_stride", 0xE0);
    mineConfig.storageCapacityOffset = ConfigDword("mine", "storage_capacity", 0x8C);
    mineConfig.storageEntryStride = ConfigDword("mine", "storage_entry_stride", 0x10);
    mineConfig.storageRecordCap = ConfigDword("mine", "storage_record_cap", 64);
    mineConfig.resourceVectorRva = g_resourceVector;
    mineConfig.resourceStride = g_resourceStride;
    mineConfig.exeBase = g_exeBase;
    mineConfig.rateModelSamples = ConfigDword("mine", "rate_model_samples", 600);
    mineConfig.stockCanaryEveryTicks = ConfigDword("mine", "stock_canary_every_ticks", 256);
    if (!MineHistoryInit(host, &mineConfig))
    {
        Logf("stats MINE FAILED initialization");
        g_statsRuntimeFeatures.mineHistory = 0;
        g_statsRuntimeFeatures.mineRender = 0;
        g_statsRuntimeFeatures.mineTooltips = 0;
        g_statsRuntimeFeatures.mineInteraction = 0;
    }
    {
        char mineExpect[256];
        static unsigned char mineExpectBytes[32];
        size_t mineExpectLength = 0;
        H->configString("plugins\\stats.ini", "mine", "panel_expect", mineExpect,
                        sizeof(mineExpect),
                        "48 8B C4 55 56 57 41 54 41 55 41 56 41 57 48 8D A8 F8 F4 FF FF");
        if (!ParseHexBytes(mineExpect, mineExpectBytes, sizeof(mineExpectBytes),
                           &mineExpectLength) || mineExpectLength < 14)
        {
            mineExpectLength = 0;
            Logf("stats MINE invalid panel_expect; using the verified 2026-11-24 build default");
        }
        MineRenderConfig mineRenderConfig = {};
        mineRenderConfig.hookEnabled = g_statsRuntimeFeatures.mineHistory;
        mineRenderConfig.renderEnabled = g_statsRuntimeFeatures.mineRender;
        mineRenderConfig.tooltipsEnabled = g_statsRuntimeFeatures.mineTooltips;
        mineRenderConfig.interactionEnabled = g_statsRuntimeFeatures.mineInteraction;
        mineRenderConfig.panelRva = ConfigDword("mine", "panel_rva", 0x7C4190);
        mineRenderConfig.mineType = g_mineType;
        mineRenderConfig.depositTypeOffset = g_mineDepositType;
        mineRenderConfig.depositMask = mineConfig.depositMask;
        mineRenderConfig.expect = mineExpectLength ? mineExpectBytes : NULL;
        mineRenderConfig.expectLength = (unsigned)mineExpectLength;
        MineRenderInit(host, g_exeBase, printLeftUnicode ? *printLeftUnicode : NULL,
                       &mineRenderConfig);
    }
#endif
    Logf("stats M1 configured dispatcher=exe+0x%lX stolen=%zu buildings=game+0x%lX..0x%lX calendar=exe+0x%lX/+0x%lX resource_vector=exe+0x%lX stride=0x%lX recipe_entry=0x%lX descriptor_vector=exe+0x%lX descriptor_stride=0x%lX descriptor_name=0x%lX building_definition_name=0x%lX timer=exe+0x%lX step=exe+0x%lX period=exe+0x%lX report_ms=%lu epsilon=%.6g",
         g_dispatchRva, g_dispatchStolen, g_buildingsBegin, g_buildingsEnd, g_dayRva, g_yearRva,
         g_resourceVector, g_resourceStride, g_recipeEntrySize, g_descriptorVector,
          g_descriptorStride, g_descriptorName, g_buildingDefName, g_timerObject, g_timerStep,
           g_productionPeriod, g_reportMs, g_epsilon);
    Logf("stats features full_chart=%d epoch_seam=%d multiselect=%d unit_axis=%d date_controls=%d accepted_flow=%d honest_denom=%d stock=%d electricity_probe=%d electricity_calibration=%d interaction_probe=%d coherence_guard=%d attention_cue=%d storage_history=%d storage_render=%d storage_interaction=%d water=%d sewage=%d",
         g_statsRuntimeFeatures.fullChart, g_statsRuntimeFeatures.epochSeam,
         g_statsRuntimeFeatures.multiselect, g_statsRuntimeFeatures.unitAxis,
         g_statsRuntimeFeatures.dateControls, g_statsRuntimeFeatures.acceptedFlow,
         g_statsRuntimeFeatures.honestDenom, g_statsRuntimeFeatures.stock,
         g_statsRuntimeFeatures.electricityProbe,
         g_statsRuntimeFeatures.electricityCalibration,
         g_statsRuntimeFeatures.interactionProbe,
         g_statsRuntimeFeatures.coherenceGuard, g_statsRuntimeFeatures.attentionCue,
         g_statsRuntimeFeatures.storageHistory, g_statsRuntimeFeatures.storageRender,
          g_statsRuntimeFeatures.storageInteraction, g_statsRuntimeFeatures.water,
          g_statsRuntimeFeatures.sewage);
    // Always logged, and says how to get the RE instrumentation back. Without
    // this line a future reader sees a quiet log and cannot tell "nothing
    // happened" from "the discovery lines are switched off".
    Logf("stats M0.5 discovery_logging=%d%s", g_statsRuntimeFeatures.discoveryLogging,
         g_statsRuntimeFeatures.discoveryLogging
             ? " (RE discovery lines ON: expect a very large log)"
             : " (RE discovery lines suppressed; set [features] discovery_logging = 1"
               " in stats.ini for a diagnostic run. Health lines are unaffected.)");
    for (size_t i = 0; i < METRIC_COUNT; i++)
        Logf("stats M0.5 registration type=%d direction=%s resource=%d name=%s expected_active=%d",
             kMetrics[i].buildingType, kMetrics[i].direction == METRIC_OUTPUT ? "output" : "input",
              kMetrics[i].resource, kMetrics[i].name, kMetrics[i].expectedActive);
    for (size_t i = 0; i < M1_ENTITY_COUNT; i++)
        Logf("stats M1 collection registration type=%d output_resource=%s",
             kM1Entities[i].buildingType,
             kM1Entities[i].outputResource < 0 ? "any" : kM1ResourceNames[kM1Entities[i].outputResource]);
    return 0;
}

extern "C" __declspec(dllexport) int TsmPluginStart(void)
{
#if STATS_FEAT_SCHEMA_GATE
    if (!M1HistoryParserSelfTest())
    {
        Logf("stats M3 FAILED factory history parser/binning self-test");
        return 1;
    }
    Logf("stats M3 history self-test passed parser=1 bounded_binning=1 old_range_reload=1");
#endif
#if STATS_FEAT_STORAGE_HISTORY
    if (g_statsRuntimeFeatures.storageHistory && !StorageHistorySelfTest())
    {
        Logf("stats STORAGE FAILED self-test");
        return 1;
    }
    // The span ring is gated separately from the parser above because it is a
    // separate claim, and because the STATION lane draws from the same three
    // functions - one failure here means both panels would plot buckets that no
    // longer match the archive, which is worse than not plotting them.
    if (g_statsRuntimeFeatures.storageHistory && !StorageSpanRingSelfTest())
    {
        Logf("stats STORAGE FAILED span-ring self-test");
        return 1;
    }
    if (g_statsRuntimeFeatures.storageHistory)
        Logf("stats STORAGE self-test passed weighted=1 parser=1 identity=1 span_ring=1");
#endif
#if STATS_FEAT_STATION_HISTORY
    if (g_statsRuntimeFeatures.stationHistory && !StationHistorySelfTest())
    {
        Logf("stats STATION FAILED self-test");
        return 1;
    }
    if (g_statsRuntimeFeatures.stationHistory)
        Logf("stats STATION self-test passed weighted=1 parser=1 identity=1");
#endif
#if STATS_FEAT_WATER
    // The long view is kept in the heat lane's ring, so that has to hold up as well.
    if (g_statsRuntimeFeatures.water && (!WaterHistorySelfTest() || !HeatSpanRingSelfTest()))
    {
        Logf("stats WATER FAILED self-test");
        return 1;
    }
    if (g_statsRuntimeFeatures.water)
        Logf("stats WATER self-test passed weighted=1 parser=1 identity=1 span_ring=1 quality=unavailable");
#endif
#if STATS_FEAT_MINE_HISTORY
    if (g_statsRuntimeFeatures.mineHistory && !MineHistorySelfTest())
    {
        Logf("stats MINE FAILED self-test");
        return 1;
    }
    if (g_statsRuntimeFeatures.mineHistory && !MineSpanRingSelfTest())
    {
        Logf("stats MINE FAILED span-ring self-test");
        return 1;
    }
    if (g_statsRuntimeFeatures.mineHistory)
        Logf("stats MINE self-test passed integration=1 deposit_gate=1 ordinal=1 identity=1 span_ring=1");
#endif
#if STATS_FEAT_HEAT_HISTORY
    if (g_statsRuntimeFeatures.heatHistory && !HeatHistorySelfTest())
    {
        Logf("stats HEAT FAILED self-test");
        return 1;
    }
    if (g_statsRuntimeFeatures.heatHistory && !HeatSpanRingSelfTest())
    {
        Logf("stats HEAT FAILED span-ring self-test");
        return 1;
    }
    if (g_statsRuntimeFeatures.heatHistory)
        Logf("stats HEAT self-test passed callsite=1 heat_gj_display_factor=0.02 bounded_days=%d span_ring=1",
             HEAT_HISTORY_RENDER_DAYS);
#endif

    const bool drawnByHook = g_statsRuntimeFeatures.services || g_statsRuntimeFeatures.farms ||
                             g_statsRuntimeFeatures.distributionOffice ||
                             g_statsRuntimeFeatures.trashStands || g_statsRuntimeFeatures.technicalServices ||
                             g_statsRuntimeFeatures.constructionOffice || g_statsRuntimeFeatures.railOffice;
    if (g_statsRuntimeFeatures.doJobTickets && !DoJobTicketsSelfTest(H))
    {
        Logf("stats JOB_TICKETS FAILED self-test");
        return 1;
    }
    if ((g_statsRuntimeFeatures.powerplant || drawnByHook) && !PanelFamiliesSelfTest(H))
    {
        Logf("stats PANELS FAILED self-test");
        return 1;
    }
    Logf("stats PANELS power=%d services=%d farms=%d distribution=%d trash=%d technical=%d construction=%d rail_office=%d job_tickets=%d universal_panel_hook=%d self_test=%s",
         g_statsRuntimeFeatures.powerplant, g_statsRuntimeFeatures.services,
         g_statsRuntimeFeatures.farms, g_statsRuntimeFeatures.distributionOffice,
         g_statsRuntimeFeatures.trashStands, g_statsRuntimeFeatures.technicalServices,
         g_statsRuntimeFeatures.constructionOffice, g_statsRuntimeFeatures.railOffice,
         g_statsRuntimeFeatures.doJobTickets, g_statsRuntimeFeatures.universalPanelHook,
         g_statsRuntimeFeatures.powerplant || drawnByHook ? "passed" : "not_needed");
    if (drawnByHook && !g_statsRuntimeFeatures.universalPanelHook)
        Logf("stats PANELS families but power are collected and not drawn: universal_panel_hook = 0");

    void** powerTimeSlot = FindIatSlot(g_exe, DLL_ENGINE,
        "?PowerTime@C3D_TIMER@@QEAAMM_N0@Z");
    if (!powerTimeSlot)
    {
        Logf("stats M1 FAILED no import slot for C3D_TIMER::PowerTime");
        return 1;
    }
    g_powerTime = (t_PowerTime)*powerTimeSlot;

#if STATS_FEAT_ACCEPTED_FLOW || STATS_FEAT_ELECTRICITY_CALIBRATION || STATS_FEAT_HEAT_TRANSACTION_PROBE || STATS_FEAT_HEAT_HISTORY
    bool transactionRequested = g_statsRuntimeFeatures.acceptedFlow ||
        g_statsRuntimeFeatures.electricityCalibration ||
        g_statsRuntimeFeatures.heatTransactionProbe ||
        g_statsRuntimeFeatures.heatHistory || g_statsRuntimeFeatures.powerplant;
    bool transactionInstalled = transactionRequested && InstallTransactionCallProbe();
    if (transactionInstalled)
        Logf("stats M3 transaction shadow probe installed callsites=exe+0x%X,exe+0x%X apply=exe+0x%X",
             TX_CALL1_RVA, TX_CALL2_RVA, TX_APPLY_RVA);
    else if (transactionRequested)
        Logf("stats M3 transaction shadow probe unavailable - actual inputs remain hidden");
#if STATS_FEAT_HEAT_TRANSACTION_PROBE
    HeatTransactionProbeSetHookInstalled(transactionInstalled ? 1 : 0);
#endif
#if STATS_FEAT_HEAT_HISTORY
    HeatHistorySetTransactionHookInstalled(transactionInstalled ? 1 : 0);
#endif
#endif

    if (!StatsElectricityCalibrationInstall())
    {
        Logf("stats M3 FAILED electricity calibration hooks unavailable");
        return 1;
    }
    Logf("stats M3 electricity calibration hooks enabled=%d target=fabric_factory",
         g_electricCalibrationEnabled);

    if (!InstallInlineHook(g_exeBase + g_dispatchRva, (void*)h_BuildingDispatch,
                           (void**)&o_BuildingDispatch, g_dispatchExpect,
                           g_dispatchStolen, "stats dispatcher"))
        return 1;

    int saveHooks = 0;
    bool saveHooksOk = InstallSaveTraceHooks(&saveHooks);
    InterlockedExchange(&g_saveHooksComplete, saveHooksOk ? 1 : 0);
    Logf("stats M0.5 hooks installed dispatcher=1 save_hooks=%d save_hooks_complete=%d; runtime evidence pending copied-save dispatches",
         saveHooks, saveHooksOk ? 1 : 0);
    StatsRenderInstall();
#if STATS_FEAT_STORAGE_HISTORY
    Logf("stats STORAGE install attempt history=%d render=%d interaction=%d",
         g_statsRuntimeFeatures.storageHistory, g_statsRuntimeFeatures.storageRender,
         g_statsRuntimeFeatures.storageInteraction);
    if (!StorageRenderInstall() && g_statsRuntimeFeatures.storageHistory)
        Logf("stats STORAGE panel hook unavailable; collection remains active");
#endif
#if STATS_FEAT_STATION_HISTORY
    Logf("stats STATION install attempt history=%d render=%d interaction=%d",
         g_statsRuntimeFeatures.stationHistory, g_statsRuntimeFeatures.stationRender,
         g_statsRuntimeFeatures.stationInteraction);
    if (!StationRenderInstall() && g_statsRuntimeFeatures.stationHistory)
        Logf("stats STATION panel hook unavailable; collection remains active");
#endif
#if STATS_FEAT_MINE_HISTORY
    Logf("stats MINE install attempt history=%d render=%d tooltips=%d interaction=%d",
         g_statsRuntimeFeatures.mineHistory, g_statsRuntimeFeatures.mineRender,
         g_statsRuntimeFeatures.mineTooltips, g_statsRuntimeFeatures.mineInteraction);
    if (!MineRenderInstall() && g_statsRuntimeFeatures.mineHistory)
        Logf("stats MINE extraction panel hook unavailable; collection remains active");
#endif
#if STATS_FEAT_DASHBOARD
    DashboardInstall();
#endif
    return 0;
}

BOOL APIENTRY DllMain(HMODULE, DWORD, LPVOID)
{
    return TRUE;
}
