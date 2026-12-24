// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#include "station_history.h"
#include "history_persistence.h"
#include "tsm_abi.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "history_reporter.h"
#include "stats_sample_range.h"
#include "stats_history_index.h"
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace
{
// Category order matches the panel's label mapping (STATION_PANEL_RE.md section 4.1).
static const char* const kStationCategoryNames[STATION_CATEGORY_COUNT] =
    { "workers", "passengers", "students", "tourists" };
// Per-day flow series, stored order = STATION_FLOW_* (STATION_THROUGHPUT_RE.md §6).
static const char* const kStationFlowNames[STATION_FLOW_COUNT] =
    { STATION_FLOW_NAME_ARRIVALS, STATION_FLOW_NAME_SERVED,
      STATION_FLOW_NAME_GAVEUP, STATION_FLOW_NAME_ALIGHT };
// Person field span covering every classification offset (max is +0x748 worker
// flag); one guarded read validates the whole record before any field access.
static const size_t kStationPersonReadSpan = 0x750;
// MEDIUM-confidence knobs (STATION_PANEL_RE.md section 4.2). Where the worker
// flag (+0x748) is not decisive, the trip metric (+0x90) refined by (+0xA8)
// splits waiting workers from passengers. The float thresholds were not
// Ghidra-confirmed; validate against the panel's four numbers and tune here.
static const float kStationWorkerTripMetricMin = 0.5f;
static const float kStationWorkerTripRefineMin = 0.0f;

// Raw per-tick FLOW inputs sampled from a passenger station (and its docked
// vehicle, if any). All reads are guarded; a bad read fails closed to "no
// vehicle docked" and never invalidates the whole building sample.
struct FlowRaw
{
    int valid;      // waiting-vector size (q) read successfully (0 for empty is valid)
    int q;          // waiting-vector element count (STOCK) this tick
    int docked;     // 1 if a vehicle is docked AND its back-pointer validates
    int backptrOk;  // 1 if Vehicle+0xC80 == building (dock validation passed)
    int phase;      // Vehicle+0x594 (0 unload, 1 board, 2 complete); -1 if unread
    int load;       // onboard passenger count (Vehicle+0x4B0-0x4A8)/8; 0 if not docked
    void* vehicle;  // docked Vehicle* identity (NULL if not docked)
};

struct BuildingSample
{
    void* building;
    int validIdentity;
    int scanComplete;
    int operational;
    int lifecycle;
    int serializationIndex;
    int quantizedX;
    int quantizedZ;
    unsigned long long signature;
    float completion;
    char definition[STORAGE_DEFINITION_CAPACITY];
    // Always the same four categories. Expand to named series only on close.
    int waiting[STATION_CATEGORY_COUNT];
    FlowRaw flow;
};

struct BucketResource
{
    double weightedQuantity;
    double presentWeight;
    unsigned presentIntervals;
};

struct Identity
{
    int used;
    int logicalId;
    int generation;
    int serializationIndex;
    int quantizedX;
    int quantizedZ;
    int lifecycle;
    int operational;
    long long lastSeenTick;
    // Complete walks of the building list in a row that did not contain it. At
    // STORAGE_IDENTITY_STALE_TICKS the building is gone from this world, and whatever
    // turns up in its place is another building.
    int missedScans;
    unsigned long long signature;
    void* building;
    const BuildingSample* sample; // NULL unless read or positively matched this tick
    BuildingSample held; // copied state only; never dereference its game pointers
    char definition[STORAGE_DEFINITION_CAPACITY];

    int bucketOpen;
    int year;
    int day;
    int partial;
    double eligibleWeight;
    double completeScanWeight;
    unsigned eligibleIntervals;
    unsigned completeIntervals;
    unsigned samples;
    unsigned invalidSamples;
    int resourceCount;
    BucketResource resources[STATION_CATEGORY_COUNT];

    // Per-day FLOW accumulators (sums, reset with the bucket at midnight/seam).
    double flowAccum[STATION_FLOW_COUNT];
    // Continuous previous-sample state for the flow deltas. This persists ACROSS
    // midnight (the flow between the last tick of one day and the first of the
    // next is real) and is invalidated ONLY at seams (load/generation/reset) and
    // real time gaps, via ResetFlowPrev.
    int flowHavePrev;
    int flowPrevQ;
    int flowPrevLoad;
    void* flowPrevVehicle;
    // This tick's evidence, waiting for StationHistorySettleFlow.
    int flowTickPending;    // flowTickDelta holds a queue change not yet settled
    int flowTickDelta;
    int flowTickBoarded;    // people the vehicle walk saw get on here
    int flowTickUnknown;    // people who may have got on without the walk seeing it
    // Boardings and queue losses that have not met their counterpart yet, by tick.
    int flowSettleSlot;
    int flowUnmatchedLoss[STATION_FLOW_SETTLE_TICKS];
    int flowUnmatchedBoard[STATION_FLOW_SETTLE_TICKS];
    // Settlements left in which what ages out still belongs to the day in g_heldDays.
    int flowHeldTicks;
    int flowHeldBase;       // where that row's flow series start

    // Adjusted-workers/day daily accumulators (vehicle-side; commute-weighted
    // alightings). Reset with the bucket at midnight/seam, exactly like flowAccum.
    // Kept OUT of flowAccum[]/the archive schema for now -- render is a separate
    // step -- so served/alight/waiting and the stored row are byte-for-byte intact.
    double adjustedWorkers; // sum of K_alighters * previous-tick avg commute weight
    double adjSamples;      // sum of K_alighters credited (confidence denominator)
    double travelWeighted;  // sum of K_alighters * previous-tick avg raw +0x70 (travel)
    double fillSum;         // sum of per-tick bus load-factor samples (0..1)
    double fillSamples;     // count of load-factor samples (ticks a bus was docked)
    double carriedSum;      // sum over closed visits of (onboard on arrival - alighted here)
    double carriedVisits;   // closed bus visits contributing to carriedSum
};

typedef HistoryPersistenceMetric ClosedResource;
typedef HistoryPersistenceRow ClosedRow;

struct RingSlot
{
    volatile LONG ready;
    ClosedRow row;
};

struct LiveAssociation
{
    void* building;
    long long loadState;
    int logicalId;
    int generation;
};

typedef HistoryPersistenceIdentity PersistedIdentity;

struct IdentityEvent
{
    long long loadState;
    PersistedIdentity identity;
    int replacedLogicalId; // the retired id whose slot this one took, or 0
    char folder[STORAGE_FOLDER_CAPACITY];
};

struct IdentityEventSlot
{
    volatile LONG ready;
    IdentityEvent event;
};

struct IdentitySeed
{
    volatile LONG sequence;
    long long request;
    int count;
    int nextLogicalId;
    char folder[STORAGE_FOLDER_CAPACITY]; // the history these belong to, not the slot
    PersistedIdentity identities[STORAGE_MAX_BUILDINGS];
};

struct ContextRequest
{
    volatile LONG sequence;
    long long request;
    long long loadState;
    int year;
    int day;
    char folder[STORAGE_FOLDER_CAPACITY];
};

static const TsmHost* g_host;
static StationHistoryConfig g_config;
static StationDispatchContext g_dispatch;
static int g_dispatchOpen;
static int g_dispatchCount;
static int g_overflowLogged;
static BuildingSample g_dispatchSamples[STORAGE_MAX_SAMPLES];
static Identity g_identities[STORAGE_MAX_BUILDINGS];
// Sim thread only. Slots are appended until full and then reclaimed in place.
static int g_identityCount;
static StatsHistoryIndex<STORAGE_MAX_BUILDINGS> g_byPosition;
static StatsHistoryIndex<STORAGE_MAX_BUILDINGS,
    StatsTrackedIndex<STORAGE_MAX_BUILDINGS, STATS_TRACK_STATION>> g_byBuilding;
static bool g_noReclaim; // within EndDispatch: newly claimed samples are all operational
// Yesterday's row of a station that still had people unaccounted for at midnight, by
// identity slot. It is pushed once they are, which takes a fraction of a second.
static ClosedRow g_heldDays[STORAGE_MAX_BUILDINGS];
static volatile LONG64 g_flowUnexplained; // people who left a queue nobody could watch
static int g_nextLogicalId = 1;
static char g_identityFolder[STORAGE_FOLDER_CAPACITY]; // the history g_identities belongs to
static long long g_activeLoadState;
static char g_activeFolder[STORAGE_FOLDER_CAPACITY];
static char g_activeEpoch[STORAGE_EPOCH_CAPACITY];
static int g_dateValid;
static int g_year;
static int g_day;
static int g_pendingCalendarGap;
static RingSlot g_ring[STORAGE_RING_CAPACITY];
static volatile LONG g_ringWrite;
static volatile LONG g_ringRead;
static IdentityEventSlot g_identityEvents[STORAGE_IDENTITY_EVENT_CAPACITY];
static volatile LONG g_identityEventWrite;
static volatile LONG g_identityEventRead;
static volatile LONG64 g_invalidSamples;
static volatile LONG64 g_overflows;
static volatile LONG64 g_droppedRows;
static volatile LONG64 g_ioErrors;
static volatile LONG g_archiveHealthy;
static volatile LONG g_renderSequence;
static StorageRenderSnapshot g_render;
static volatile LONG g_liveSequence;
static int g_liveCount;
static LiveAssociation g_live[STORAGE_MAX_BUILDINGS];
// Published inside g_liveSequence / g_renderSequence respectively. The render
// list is cleared on each new load, so (id, generation) identifies a slot.
static StatsIndex<STORAGE_MAX_BUILDINGS> g_liveIndex;
static StatsIndex<STORAGE_MAX_BUILDINGS> g_renderIndex;
static ContextRequest g_contextRequest;
static IdentitySeed g_identitySeed;
static long long g_nextContextRequest;
static long long g_adoptedIdentityRequest;
static int g_enabled;
static int g_identityReady;
// One-shot flow diagnostic: prints the first docked-vehicle observation so the
// owner can confirm Building+0xBB0 validates in-game and the flows compute.
static volatile LONG g_flowDiagLogged;
// Set once Building+0xBB0 has ever validated. Until then "no vehicle docked" is what
// every station always reports, and says nothing about why its queue shrank.
static int g_dockPointerValidated;

typedef HistoryPersistenceSidecarHeader SidecarHeader;

struct ReporterState
{
    long long request;
    long long loadState;
    char folder[STORAGE_FOLDER_CAPACITY];
    int identityCount;
    int nextLogicalId;
    PersistedIdentity identities[STORAGE_MAX_BUILDINGS];
    int archiveLoading;
    int sidecarDirty; // the table on disk is older than `identities`
    HistoryPersistenceArchiveReader archive;
    HistoryPersistenceProjection projection;
};

static ReporterState g_reporter;
// A context whose identity table could not be read is retried, not guessed at.
static ULONGLONG g_adoptRetryAt;
static long long g_adoptRetryRequest;

static_assert(STORAGE_MAX_BUILDINGS == 256, "storage building bound changed");
static_assert(STORAGE_MAX_BUILDINGS <= HISTORY_PERSISTENCE_MAX_IDENTITIES,
              "a full identity table must still be writable");
static_assert((STORAGE_IDENTITY_EVENT_CAPACITY & (STORAGE_IDENTITY_EVENT_CAPACITY - 1)) == 0,
              "storage identity-event ring must be a power of two");
static_assert(STORAGE_MAX_RECORDS == 16, "storage record bound changed");
static_assert(STORAGE_MAX_ENTRIES_PER_RECORD == 64, "storage entry bound changed");
static_assert(STORAGE_MAX_TOTAL_ENTRIES == 128, "storage total-entry bound changed");
static_assert(STORAGE_RING_CAPACITY == 1024 && (STORAGE_RING_CAPACITY & (STORAGE_RING_CAPACITY - 1)) == 0,
              "storage ring must be a 1024-slot power of two");
static_assert(STORAGE_LINE_CAPACITY == 65536, "storage line contract changed");
static_assert(sizeof(FlowRaw) == 32, "station flow-raw layout changed");
static_assert(sizeof(BuildingSample) == 360, "station building sample layout changed");
static_assert(sizeof(ClosedResource) == 104, "storage closed entry layout changed");
static_assert(sizeof(StorageRenderResource) == 80, "render descriptor layout changed");
static_assert(sizeof(StorageRenderValue) == 24, "render value layout changed");
static_assert(sizeof(PersistedIdentity) == 288, "persisted identity layout changed");
static_assert(sizeof(SidecarHeader) == 32, "storage sidecar header layout changed");
static_assert(sizeof(IdentityEvent) == 384, "storage identity-event layout changed");
static_assert(sizeof(ClosedRow) == 13800, "storage closed-row layout changed");
static_assert(sizeof(StorageRenderDay) == 3152, "storage render-day layout changed");
// This lane reuses the STORAGE render types wholesale (see g_render below); see
// storage_history.cpp for what one building costs and why it is allocated on use.
static_assert(sizeof(StorageRenderBuilding) == 509520, "storage render-building layout changed");
static_assert(sizeof(((ReporterState*)0)->archive.line) == STORAGE_LINE_CAPACITY, "parser line capacity changed");
static_assert(sizeof(((ReporterState*)0)->archive.files) == STORAGE_HISTORY_FILE_CAPACITY * MAX_PATH,
               "parser file capacity changed");

static bool FiniteNonnegative(double value)
{
    return _finite(value) != 0 && value >= 0.0;
}

static bool AddFinite(double left, double right, double* result)
{
    double value = left + right;
    if (!FiniteNonnegative(left) || !FiniteNonnegative(right) || !FiniteNonnegative(value)) return false;
    *result = value;
    return true;
}

static bool AddProduct(double sum, double value, double weight, double* result)
{
    if (!FiniteNonnegative(value) || !FiniteNonnegative(weight)) return false;
    double product = value * weight;
    return FiniteNonnegative(product) && AddFinite(sum, product, result);
}

static bool DivideFinite(double numerator, double denominator, double* result)
{
    if (!FiniteNonnegative(numerator) || !_finite(denominator) || denominator <= 0.0) return false;
    double value = numerator / denominator;
    if (!FiniteNonnegative(value)) return false;
    *result = value;
    return true;
}

static bool CopyFixed(const char* source, char* destination, size_t capacity)
{
    if (!source || !destination || capacity == 0) return false;
    size_t length = strnlen_s(source, capacity);
    if (length == 0 || length >= capacity) return false;
    memcpy(destination, source, length + 1);
    return true;
}

static bool SafeComponent(const char* text, size_t capacity)
{
    if (!text || !text[0] || strnlen_s(text, capacity) >= capacity) return false;
    for (size_t i = 0; text[i]; ++i)
    {
        unsigned char c = (unsigned char)text[i];
        if (c < 32 || c == '"' || c == '\\' || c == '/' || c == ':' || c == '*' ||
            c == '?' || c == '<' || c == '>' || c == '|') return false;
    }
    return strcmp(text, ".") != 0 && strcmp(text, "..") != 0;
}

static bool ReadInlineName(const unsigned char* source, char* out, size_t capacity)
{
    if (!source || !out || capacity < 2 || !StatsSampleRange(source, capacity)) return false;
    const unsigned char* end = (const unsigned char*)memchr(source, 0, capacity);
    if (!end || end == source || (size_t)(end - source) >= capacity) return false;
    size_t length = (size_t)(end - source);
    for (size_t i = 0; i < length; ++i)
    {
        unsigned char c = source[i];
        if (c < 32 || c == '"' || c == '\\') return false;
    }
    memcpy(out, source, length);
    out[length] = 0;
    return true;
}

static unsigned long long HashBytes(unsigned long long hash, const void* bytes, size_t count)
{
    const unsigned char* p = (const unsigned char*)bytes;
    for (size_t i = 0; i < count; ++i)
    {
        hash ^= p[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

static unsigned long long NameKey(const char* name)
{
    return HashBytes(1469598103934665603ULL, name, strlen(name));
}

static unsigned long long StorageSignature(const char* definition)
{
    static const unsigned char prefix[] = {'S','T','A','T','I','O','N',0,'V','1',0};
    unsigned long long hash = HashBytes(1469598103934665603ULL, prefix, sizeof(prefix));
    hash = HashBytes(hash, definition, strlen(definition));
    const unsigned char zero = 0;
    return HashBytes(hash, &zero, 1);
}

static bool ValidateStationIdentity(const HistoryPersistenceIdentity* identity, void*)
{
    return identity->signature == StorageSignature(identity->definition);
}

static HistoryPersistenceLane StationPersistenceLane(void)
{
    HistoryPersistenceLane lane = {};
    lane.baseDir = g_host ? g_host->baseDir : NULL;
    lane.directory = "station";
    lane.kind = "station";
    lane.idPrefix = "T";
    lane.lineagePrefix = "__station_lineage_";
    lane.lineageMagic = "STATLINE1\n";
    lane.ownerMagic = "STATOWNER1\n";
    lane.identityMagic = "STATID1";
    lane.minimumUnitKind = STORAGE_UNIT_MASS;
    lane.maximumUnitKind = STORAGE_UNIT_COUNT;
    lane.validateIdentity = ValidateStationIdentity;
    lane.loadState = g_reporter.loadState;
    return lane;
}

static bool Quantize(float value, int* out)
{
    double scaled = (double)value * 4.0;
    double rounded = scaled >= 0.0 ? scaled + 0.5 : scaled - 0.5;
    if (!_finite(rounded) || rounded < INT_MIN || rounded > INT_MAX) return false;
    *out = (int)rounded;
    return true;
}

// Classify a single waiting Person* into one of the four categories, or -1 if
// the record is not fully readable. Tests are applied in the panel's own order
// (STATION_PANEL_RE.md section 4.2): tourist flag, then student ptr, then the
// Person+0x748 flag, then the trip-metric split for the residual ambiguity.
// Runtime validation showed workers and passengers were exactly swapped versus
// our first reading: the Person+0x748 flag marks a *passenger* (not a worker),
// and the residual/trip-metric case is the *worker* side. Tourists and students
// were both correct and are left untouched.
// Keep actual game loads in non-inlined callees of the SEH wrappers. Clang
// can otherwise move a plain load outside the protected instruction range.
static __declspec(noinline) int ClassifyWaitingPerson(unsigned char* person)
{
    if (!person || !StatsSampleRange(person, kStationPersonReadSpan)) return -1;
    if (*(int*)(person + g_config.personTouristOffset) != 0) return STATION_CAT_TOURISTS;
    if (*(void**)(person + g_config.personStudentOffset) != NULL) return STATION_CAT_STUDENTS;
    if (*(int*)(person + g_config.personWorkerFlagOffset) != 0) return STATION_CAT_PASSENGERS;
    // Flag not decisive: MEDIUM-confidence trip-metric split (tunable).
    float trip = *(float*)(person + g_config.personTripMetricOffset);
    float refine = *(float*)(person + g_config.personTripRefineOffset);
    if (_finite(trip) && _finite(refine) &&
        trip > kStationWorkerTripMetricMin && refine > kStationWorkerTripRefineMin)
        return STATION_CAT_PASSENGERS;
    return STATION_CAT_WORKERS;
}

static __declspec(noinline) int ProbePerson(unsigned char* person)
{
    __try { return ClassifyWaitingPerson(person); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

// Read and classify the station's primary waiting-person vector (building+0xBC0
// .. +0xBC8, std::vector<Person*>, 8-byte elements). Returns false when the
// vector bounds are malformed or a person record cannot be read (the caller
// then marks the sample incomplete rather than latching the collector off). An
// empty station is a valid, complete zero sample. lenient==true skips unreadable
// persons instead of failing, for the diagnostic probe.
static __declspec(noinline) bool ScanWaitingRaw(unsigned char* building, int* counts,
                                               int* total, int* overCap, bool lenient, FlowRaw* flow)
{
    if (counts) counts[0] = counts[1] = counts[2] = counts[3] = 0;
    if (total) *total = 0;
    if (overCap) *overCap = 0;
    unsigned char* vector = building + g_config.waitingVectorOffset;
    if (!StatsSampleRange(vector, sizeof(void*) * 2)) return false;
    unsigned char* begin = *(unsigned char**)vector;
    unsigned char* end = *(unsigned char**)(vector + sizeof(void*));
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
    if (!begin && !end)
    {
        if (flow) flow->valid = 1; // empty waiting list, complete zero sample
        return true;
    }
    if (!begin || !end || b < a || ((b - a) % sizeof(void*)) != 0 ||
        (a & (sizeof(void*) - 1)) != 0) return false;
    ULONG_PTR elements = (b - a) / sizeof(void*);
    int scanned = (int)elements;
    if (elements > (ULONG_PTR)STATION_MAX_PERSONS)
    {
        scanned = STATION_MAX_PERSONS;
        if (overCap) *overCap = 1;
    }
    if (total) *total = scanned;
    // Stock is known even if reading a person below fails. Never discard a
    // valid queue change just because its category breakdown is missing.
    if (flow) { flow->q = scanned; flow->valid = 1; }
    if (!StatsSampleRange(begin, (size_t)scanned * sizeof(void*))) return false;
    if (!counts) return true; // flow only: no passenger classification between slices
    for (int i = 0; i < scanned; ++i)
    {
        unsigned char* person = *(unsigned char**)(begin + (size_t)i * sizeof(void*));
        int category = lenient ? ProbePerson(person) : ClassifyWaitingPerson(person);
        if (category < 0)
        {
            if (lenient) continue; // diagnostic: skip torn/bad person, keep counting
            return false;          // collector: discard the whole sample this interval
        }
        ++counts[category];
    }
    return true;
}

static __declspec(noinline) bool ScanWaiting(unsigned char* building, int* counts,
                                            int* total, int* overCap, bool lenient, FlowRaw* flow)
{
    __try { return ScanWaitingRaw(building, counts, total, overCap, lenient, flow); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// The legacy dock pointer is unvalidated. Read it only when the vehicle
// collector doesn't own this series, and don't let it spoil the queue sample.
static __declspec(noinline) void ReadDockedRaw(unsigned char* building, FlowRaw* flow)
{
    unsigned char* slot = building + g_config.dockedVehicleOffset;

    if (!StatsSampleRange(slot, sizeof(void*))) return;
    unsigned char* vehicle = *(unsigned char**)slot;
    if (!vehicle) return; // no vehicle docked
    // Dock validation: the vehicle's station back-pointer must equal this building.
    unsigned char* backptr = vehicle + g_config.vehicleStationBackptrOffset;
    if (!StatsSampleRange(backptr, sizeof(void*)) || *(unsigned char**)backptr != building)
        return; // back-pointer mismatch -> treat as NO vehicle docked (fail closed)
    flow->backptrOk = 1;
    flow->docked = 1;
    flow->vehicle = vehicle;
    unsigned char* phasePtr = vehicle + g_config.vehiclePhaseOffset;
    if (StatsSampleRange(phasePtr, sizeof(int))) flow->phase = *(int*)phasePtr;
    // Onboard passenger count = (Vehicle+0x4B0 - Vehicle+0x4A8)/8.
    unsigned char* loadBegin = vehicle + g_config.vehicleLoadBeginOffset;
    unsigned char* loadEnd = vehicle + g_config.vehicleLoadEndOffset;
    if (StatsSampleRange(loadBegin, sizeof(void*)) && StatsSampleRange(loadEnd, sizeof(void*)))
    {
        ULONG_PTR lb = *(ULONG_PTR*)loadBegin, le = *(ULONG_PTR*)loadEnd;
        if (le >= lb && ((le - lb) % sizeof(void*)) == 0)
        {
            ULONG_PTR onboard = (le - lb) / sizeof(void*);
            if (onboard > (ULONG_PTR)STATION_MAX_PERSONS) onboard = STATION_MAX_PERSONS;
            flow->load = (int)onboard;
        }
    }
}

static __declspec(noinline) void ReadDocked(unsigned char* building, FlowRaw* flow)
{
    __try { ReadDockedRaw(building, flow); }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        flow->docked = flow->backptrOk = flow->load = 0;
        flow->vehicle = NULL;
        flow->phase = -1;
    }
}

static __declspec(noinline) bool ReadSampleRaw(void* buildingPointer, void* typeDescriptorPointer,
                                              BuildingSample* sample)
{
    memset(sample, 0, sizeof(*sample));
    unsigned char* building = (unsigned char*)buildingPointer;
    unsigned char* typeDesc = (unsigned char*)typeDescriptorPointer;
    sample->building = buildingPointer;
    if (!building || !typeDesc ||
        !StatsSampleRange(building + g_config.buildingTypeDescOffset, sizeof(void*)) ||
        *(void**)(building + g_config.buildingTypeDescOffset) != typeDesc ||
        !StatsSampleRange(typeDesc + g_config.typeDescTypeOffset, sizeof(int)) ||
        *(int*)(typeDesc + g_config.typeDescTypeOffset) != 1 ||
        !StatsSampleRange(building + g_config.serializationIndexOffset, sizeof(int)) ||
        !StatsSampleRange(building + g_config.positionXOffset, sizeof(float)) ||
        !StatsSampleRange(building + g_config.positionZOffset, sizeof(float)) ||
        !StatsSampleRange(building + g_config.completionOffset, sizeof(float)) ||
        !StatsSampleRange(building + g_config.demolishedOffset, sizeof(unsigned char))) return false;

    float x = *(float*)(building + g_config.positionXOffset);
    float z = *(float*)(building + g_config.positionZOffset);
    sample->completion = *(float*)(building + g_config.completionOffset);
    int demolished = *(unsigned char*)(building + g_config.demolishedOffset) != 0;
    if (!_finite(x) || !_finite(z) || !_finite(sample->completion)) return false;
    unsigned char* serializedSource = building + g_config.buildingDefinitionOffset;
    if (!ReadInlineName(typeDesc + g_config.typeDescNameOffset, sample->definition,
                        sizeof(sample->definition)) ||
        !StatsSampleRange(serializedSource, sizeof(sample->definition)) ||
        (serializedSource[0] &&
         memcmp(serializedSource, sample->definition, strlen(sample->definition) + 1) != 0)) return false;
    sample->serializationIndex = *(int*)(building + g_config.serializationIndexOffset);
    if (!Quantize(x, &sample->quantizedX) || !Quantize(z, &sample->quantizedZ)) return false;
    sample->signature = StorageSignature(sample->definition);
    sample->lifecycle = demolished ? 2 : (sample->completion >= 0.9999f ? 1 : 0);
    sample->operational = sample->lifecycle == 1;
    sample->validIdentity = 1;
    if (!sample->operational) { sample->scanComplete = 1; return true; }

    FlowRaw* flow = g_config.flowEnabled ? &sample->flow : NULL;
    sample->scanComplete = ScanWaiting(building, sample->waiting, NULL, NULL, false, flow);
    if (flow && flow->valid && !g_config.servedFlowEnabled && g_config.dockedVehicleOffset)
    {
        flow->phase = -1;
        ReadDocked(building, flow);
    }
    return true;
}

static __declspec(noinline) bool ReadSample(void* building, void* typeDesc, BuildingSample* sample)
{
    __try { return ReadSampleRaw(building, typeDesc, sample); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static int Ordinal(int year, int day, long long* ordinal)
{
    if (year < 0 || day < 0 || day >= 365) return 0;
    long long value = (long long)year * 365 + day;
    if (value < 0 || value > 0x7fffffffLL) return 0;
    *ordinal = value;
    return 1;
}

static bool PushRow(const ClosedRow* row)
{
    LONG write = g_ringWrite;
    LONG read = InterlockedCompareExchange(&g_ringRead, 0, 0);
    if ((unsigned)(write - read) >= STORAGE_RING_CAPACITY)
    {
        InterlockedIncrement64(&g_droppedRows);
        return false;
    }
    RingSlot* slot = &g_ring[write & (STORAGE_RING_CAPACITY - 1)];
    if (InterlockedCompareExchange(&slot->ready, 0, 0))
    {
        InterlockedIncrement64(&g_droppedRows);
        return false;
    }
    slot->row = *row;
    MemoryBarrier();
    InterlockedExchange(&slot->ready, 1);
    InterlockedExchange(&g_ringWrite, write + 1);
    return true;
}

static void PushIdentityEvent(const Identity* identity, int replacedLogicalId)
{
    LONG write = g_identityEventWrite;
    LONG read = InterlockedCompareExchange(&g_identityEventRead, 0, 0);
    if ((unsigned)(write - read) >= STORAGE_IDENTITY_EVENT_CAPACITY)
    {
        InterlockedIncrement64(&g_overflows);
        return;
    }
    IdentityEventSlot* slot =
        &g_identityEvents[write & (STORAGE_IDENTITY_EVENT_CAPACITY - 1)];
    if (InterlockedCompareExchange(&slot->ready, 0, 0))
    {
        InterlockedIncrement64(&g_overflows);
        return;
    }
    IdentityEvent event = {};
    event.loadState = g_activeLoadState;
    event.replacedLogicalId = replacedLogicalId;
    event.identity.logicalId = identity->logicalId;
    event.identity.generation = identity->generation;
    event.identity.serializationIndex = identity->serializationIndex;
    event.identity.quantizedX = identity->quantizedX;
    event.identity.quantizedZ = identity->quantizedZ;
    event.identity.signature = identity->signature;
    CopyFixed(identity->definition, event.identity.definition, sizeof(event.identity.definition));
    CopyFixed(g_activeFolder, event.folder, sizeof(event.folder));
    slot->event = event;
    MemoryBarrier();
    InterlockedExchange(&slot->ready, 1);
    InterlockedExchange(&g_identityEventWrite, write + 1);
}

// One building over the cap, or one whose identity is ambiguous, goes without a
// history. Everything already tracked carries on.
static void RecordUntracked(void)
{
    InterlockedIncrement64(&g_overflows);
    if (g_overflowLogged || !g_host || !g_host->log) return;
    g_overflowLogged = 1;
    g_host->log("stats station: a passenger stop is not being tracked (limit %d, or its identity is "
                "ambiguous); the stops already tracked are unaffected",
                STORAGE_MAX_BUILDINGS);
}

static void ReleaseHeldDay(Identity* identity)
{
    if (!identity->flowHeldTicks) return;
    identity->flowHeldTicks = 0;
    PushRow(&g_heldDays[identity - g_identities]);
}

static void ClearBucket(Identity* identity)
{
    identity->bucketOpen = 0;
    identity->partial = 0;
    identity->eligibleWeight = 0.0;
    identity->completeScanWeight = 0.0;
    identity->eligibleIntervals = 0;
    identity->completeIntervals = 0;
    identity->samples = 0;
    identity->invalidSamples = 0;
    identity->resourceCount = 0;
    memset(identity->resources, 0, sizeof(identity->resources));
    // Reset the per-day flow SUMS only. The continuous prev-sample state
    // (flowHavePrev/prevQ/prevLoad/prevVehicle) intentionally survives a normal
    // midnight roll so the cross-midnight delta is real; it is cleared only at
    // seams via ResetFlowPrev.
    memset(identity->flowAccum, 0, sizeof(identity->flowAccum));
    identity->adjustedWorkers = 0.0;
    identity->adjSamples = 0.0;
    identity->travelWeighted = 0.0;
    identity->fillSum = 0.0;
    identity->fillSamples = 0.0;
    identity->carriedSum = 0.0;
    identity->carriedVisits = 0.0;
}

// Invalidate the continuous flow previous-sample state. Called at seams
// (load-state change, generation change, reset) and real time gaps so a delta is
// never computed across a discontinuity.
static void ResetFlowPrev(Identity* identity)
{
    ReleaseHeldDay(identity);
    identity->flowHavePrev = 0;
    identity->flowPrevQ = 0;
    identity->flowPrevLoad = 0;
    identity->flowPrevVehicle = NULL;
    // Whatever was still waiting for its counterpart can no longer meet it, and an
    // unexplained loss at a seam is not evidence that anybody gave up.
    identity->flowTickPending = identity->flowTickDelta = 0;
    identity->flowTickBoarded = identity->flowTickUnknown = 0;
    memset(identity->flowUnmatchedLoss, 0, sizeof(identity->flowUnmatchedLoss));
    memset(identity->flowUnmatchedBoard, 0, sizeof(identity->flowUnmatchedBoard));
}

// Diagnostic day accounting, mirroring the storage lane. Increment-only, never
// read by collection logic. See StorageDayHealth in storage_history.h for why
// the cause counters are not a partition.
static volatile LONG64 g_daysClosed;
static volatile LONG64 g_daysComplete;
static volatile LONG64 g_daysRejected;
static volatile LONG64 g_rejectedNoWeight;
static volatile LONG64 g_rejectedInvalidSamples;
static volatile LONG64 g_rejectedScanGap;
static volatile LONG64 g_rejectedResourceMath;
static volatile LONG64 g_rejectedResourceGap;

static void RecordDayOutcome(bool complete, bool weightOk, bool samplesOk, bool intervalsOk,
                             bool resourceMathOk, bool resourceIntervalsOk)
{
    InterlockedIncrement64(&g_daysClosed);
    if (complete)
    {
        InterlockedIncrement64(&g_daysComplete);
        return;
    }
    InterlockedIncrement64(&g_daysRejected);
    if (!weightOk) InterlockedIncrement64(&g_rejectedNoWeight);
    if (!samplesOk) InterlockedIncrement64(&g_rejectedInvalidSamples);
    if (!intervalsOk) InterlockedIncrement64(&g_rejectedScanGap);
    if (!resourceMathOk) InterlockedIncrement64(&g_rejectedResourceMath);
    if (!resourceIntervalsOk) InterlockedIncrement64(&g_rejectedResourceGap);
}

// `midnight`: the station carries on into the next day, so what its queue lost or its
// vehicles took on in the last few ticks can still be explained.
static void CloseBucket(Identity* identity, int forcePartial, bool midnight = false)
{
    ReleaseHeldDay(identity);
    if (!identity->bucketOpen) return;
    ClosedRow row = {};
    row.loadState = g_activeLoadState;
    row.logicalId = identity->logicalId;
    row.generation = identity->generation;
    row.year = identity->year;
    row.day = identity->day;
    row.samples = (int)identity->samples;
    row.invalidSamples = (int)identity->invalidSamples;
    row.partial = identity->partial || forcePartial;
    row.weight = identity->eligibleWeight;
    row.completeScanWeight = identity->completeScanWeight;
    row.serializationIndex = identity->serializationIndex;
    row.quantizedX = identity->quantizedX;
    row.quantizedZ = identity->quantizedZ;
    row.signature = identity->signature;
    row.resourceCount = identity->resourceCount;
    CopyFixed(g_activeFolder, row.folder, sizeof(row.folder));
    CopyFixed(g_activeEpoch, row.epoch, sizeof(row.epoch));
    CopyFixed(identity->definition, row.definition, sizeof(row.definition));
    // Same predicates, same result -- only broken out so each one can be counted.
    bool weightOk = row.weight > 0.0;
    bool samplesOk = row.invalidSamples == 0;
    bool intervalsOk = identity->eligibleIntervals == identity->completeIntervals;
    bool resourceMathOk = true;
    bool resourceIntervalsOk = true;
    bool complete = weightOk && samplesOk && intervalsOk;
    int flowBase = row.resourceCount;
    for (int i = 0; i < row.resourceCount; ++i)
    {
        BucketResource* source = &identity->resources[i];
        ClosedResource* destination = &row.resources[i];
        destination->key = NameKey(kStationCategoryNames[i]);
        destination->unitKind = STORAGE_UNIT_COUNT;
        destination->presentWeight = source->presentWeight;
        CopyFixed(kStationCategoryNames[i], destination->name, sizeof(destination->name));
        if (source->presentWeight > 0.0 &&
            !DivideFinite(source->weightedQuantity, source->presentWeight, &destination->quantity))
        { complete = false; resourceMathOk = false; }
        if (source->presentIntervals != identity->eligibleIntervals)
        { complete = false; resourceIntervalsOk = false; }
    }
    // Append the four per-day FLOW series (daily SUMS, not stock averages) as
    // extra named lanes. They ride the same storage/parse/render schema; the
    // renderer splits them out by name into the "Flow history" section. The row's
    // complete/partial flag (already set by the waiting logic and seam handling)
    // governs their present state too, so a seam-interrupted day stays partial.
    if (g_config.flowEnabled)
        for (int f = 0; f < STATION_FLOW_COUNT && row.resourceCount < STORAGE_MAX_TOTAL_ENTRIES; ++f)
        {
            ClosedResource* destination = &row.resources[row.resourceCount++];
            double value = identity->flowAccum[f];
            if (!FiniteNonnegative(value)) value = 0.0;
            destination->key = NameKey(kStationFlowNames[f]);
            destination->unitKind = STORAGE_UNIT_COUNT;
            destination->quantity = value;
            destination->capacity = 0.0;
            destination->presentWeight = row.weight;
            CopyFixed(kStationFlowNames[f], destination->name, sizeof(destination->name));
        }
    // Adjusted-workers/day as an EXTRA named series, appended when the day had at
    // least MIN_SAMPLES credited alighters (now 1 - see station_history.h for the
    // owner's reasoning: a complete line beats a strictly-sampled one). A day with
    // ZERO credited alighters still writes NO row entry, so it renders absent
    // (present=0) rather than a fabricated 0. Kept out of the flowAccum loop above
    // so the four base flow series stay byte-for-byte and the per-day presence
    // guard works (a series missing from a row renders absent).
    if (g_config.flowEnabled && g_config.adjustedWorkersEnabled &&
        identity->adjSamples >= (double)STATION_FLOW_ADJUSTED_MIN_SAMPLES &&
        row.resourceCount < STORAGE_MAX_TOTAL_ENTRIES)
    {
        double value = identity->adjustedWorkers;
        if (!FiniteNonnegative(value)) value = 0.0;
        ClosedResource* destination = &row.resources[row.resourceCount++];
        destination->key = NameKey(STATION_FLOW_NAME_ADJUSTED);
        destination->unitKind = STORAGE_UNIT_COUNT;
        destination->quantity = value;
        destination->capacity = 0.0;
        destination->presentWeight = row.weight;
        CopyFixed(STATION_FLOW_NAME_ADJUSTED, destination->name, sizeof(destination->name));

        // Avg travel time (mean raw +0x70 over the day's alighters) rides the same
        // extra-series treatment as "adjusted", but its OWN sample threshold: it is
        // a MEAN, so it needs averaging headroom the daily-weighted "adjusted" sum
        // does not. This explicit check keeps travel's presence behaviour unchanged
        // now that the enclosing "adjusted" guard was lowered to 1.
        // DELIBERATELY STORED RAW - do NOT convert to hours here. The panel shows
        // this series in hours, but the units->hours constant
        // ([servedflow] p70_units_per_hour) is an ESTIMATE; converting at COLLECT
        // time would freeze every archived day at today's estimate and make old
        // data uncorrectable. The conversion lives at render, in
        // stats_render.cpp StationTravelHours(), so the record stays lossless.
        if (identity->adjSamples >= (double)STATION_FLOW_TRAVEL_MIN_SAMPLES &&
            row.resourceCount < STORAGE_MAX_TOTAL_ENTRIES)
        {
            double avgP70 = identity->adjSamples > 0.0
                ? identity->travelWeighted / identity->adjSamples : 0.0;
            if (!FiniteNonnegative(avgP70)) avgP70 = 0.0;
            ClosedResource* travelDest = &row.resources[row.resourceCount++];
            travelDest->key = NameKey(STATION_FLOW_NAME_TRAVEL);
            travelDest->unitKind = STORAGE_UNIT_COUNT;
            travelDest->quantity = avgP70;
            travelDest->capacity = 0.0;
            travelDest->presentWeight = row.weight;
            CopyFixed(STATION_FLOW_NAME_TRAVEL, travelDest->name, sizeof(travelDest->name));
        }
    }
    // Bus fill (load factor) as an extra named series, its own sample guard. Stored
    // as a PERCENTAGE (0..100) so the render lane reads 0-100 directly.
    if (g_config.flowEnabled && g_config.busFillEnabled &&
        identity->fillSamples >= (double)STATION_FLOW_FILL_MIN_SAMPLES &&
        row.resourceCount < STORAGE_MAX_TOTAL_ENTRIES)
    {
        double pct = identity->fillSamples > 0.0
            ? (identity->fillSum / identity->fillSamples) * 100.0 : 0.0;
        if (!FiniteNonnegative(pct)) pct = 0.0;
        if (pct > 100.0) pct = 100.0;
        ClosedResource* fillDest = &row.resources[row.resourceCount++];
        fillDest->key = NameKey(STATION_FLOW_NAME_FILL);
        fillDest->unitKind = STORAGE_UNIT_COUNT;
        fillDest->quantity = pct;
        fillDest->capacity = 0.0;
        fillDest->presentWeight = row.weight;
        CopyFixed(STATION_FLOW_NAME_FILL, fillDest->name, sizeof(fillDest->name));
    }
    // Carried past (people aboard on arrival who did not get off here) as an extra
    // named series, summed over the day's CLOSED bus visits. Same treatment as the
    // three above; its presence guard is >= 1 VISIT (see station_history.h) so a
    // day nobody served renders absent instead of a misleading zero.
    if (g_config.flowEnabled && g_config.carriedThroughEnabled &&
        identity->carriedVisits >= (double)STATION_FLOW_CARRIED_MIN_SAMPLES &&
        row.resourceCount < STORAGE_MAX_TOTAL_ENTRIES)
    {
        double carried = identity->carriedSum;
        if (!FiniteNonnegative(carried)) carried = 0.0;
        ClosedResource* carriedDest = &row.resources[row.resourceCount++];
        carriedDest->key = NameKey(STATION_FLOW_NAME_CARRIED);
        carriedDest->unitKind = STORAGE_UNIT_COUNT;
        carriedDest->quantity = carried;
        carriedDest->capacity = 0.0;
        carriedDest->presentWeight = row.weight;
        CopyFixed(STATION_FLOW_NAME_CARRIED, carriedDest->name, sizeof(carriedDest->name));
    }
    row.complete = complete ? 1 : 0;
    RecordDayOutcome(complete, weightOk, samplesOk, intervalsOk,
                     resourceMathOk, resourceIntervalsOk);
    bool unsettled = false;
    for (int i = 0; midnight && g_config.flowEnabled && i < STATION_FLOW_SETTLE_TICKS; ++i)
        unsettled = unsettled || identity->flowUnmatchedLoss[i] || identity->flowUnmatchedBoard[i];
    if (unsettled)
    {
        g_heldDays[identity - g_identities] = row;
        identity->flowHeldBase = flowBase;
        identity->flowHeldTicks = STATION_FLOW_SETTLE_TICKS;
    }
    else PushRow(&row);
    ClearBucket(identity);
}

static void OpenBuckets(int year, int day, int partial)
{
    for (int i = 0; i < g_identityCount; ++i)
    {
        Identity* identity = &g_identities[i];
        if (!identity->used || !identity->operational) continue;
        identity->bucketOpen = 1;
        identity->year = year;
        identity->day = day;
        identity->partial = partial;
    }
}

static void PrepareDate(int year, int day)
{
    long long nextOrdinal = 0;
    if (!Ordinal(year, day, &nextOrdinal))
    {
        for (int i = 0; i < g_identityCount; ++i)
            if (g_identities[i].bucketOpen) g_identities[i].partial = 1;
        g_pendingCalendarGap = 1;
        return;
    }
    if (!g_dateValid)
    {
        g_dateValid = 1;
        g_year = year;
        g_day = day;
        OpenBuckets(year, day, 1);
        return;
    }
    long long currentOrdinal = 0;
    Ordinal(g_year, g_day, &currentOrdinal);
    if (nextOrdinal < currentOrdinal)
    {
        for (int i = 0; i < g_identityCount; ++i)
            if (g_identities[i].bucketOpen) g_identities[i].partial = 1;
        g_pendingCalendarGap = 1;
        return;
    }
    if (nextOrdinal == currentOrdinal) return;
    int gap = nextOrdinal != currentOrdinal + 1 || g_pendingCalendarGap;
    for (int i = 0; i < g_identityCount; ++i)
    {
        CloseBucket(&g_identities[i], gap, !gap);
        // A calendar gap (skipped/backward days) is a discontinuity: drop flow
        // continuity so no delta spans it. A normal +1-day roll keeps prev-state.
        if (gap) ResetFlowPrev(&g_identities[i]);
    }
    g_year = year;
    g_day = day;
    OpenBuckets(year, day, gap);
    g_pendingCalendarGap = 0;
}

// A slot is reusable once nothing live can still answer to it: the building was
// demolished, or it has not been seen for a while (sold, removed while the plugin
// was not running, or left over from another branch of the save). Identities are
// kept until the room is actually needed, because a demolished building comes back
// when the player reloads an older save.
static Identity* ReclaimableIdentity(void)
{
    Identity* oldest = NULL;
    for (int i = 0; i < g_identityCount; ++i)
    {
        Identity* identity = &g_identities[i];
        // Everything read from the table, or kept across a reload, starts this count at
        // zero: a newcomer that is listed first must not take the slot of a building
        // the same walk is about to reach.
        if (identity->operational ||
            (identity->lifecycle != 2 && identity->missedScans < STORAGE_IDENTITY_STALE_TICKS))
            continue;
        if (!oldest || identity->lastSeenTick < oldest->lastSeenTick) oldest = identity;
    }
    return oldest;
}

static void ClearIdentities(void)
{
    g_byBuilding.clear();
    g_byPosition.clear();
    g_identityCount = 0;
    memset(g_identities, 0, sizeof(g_identities));
}

static void BindBuilding(Identity* identity, void* building)
{
    if (identity->building == building) return;
    int slot = (int)(identity - g_identities);
    g_byBuilding.erase(identity->building, slot);
    identity->building = building;
    g_byBuilding.put(building, slot);
}

// The identity `sample` belongs to. With `claim`, an unknown building is given a
// free or reclaimed slot; NULL then means this one building goes untracked.
static Identity* FindIdentity(const BuildingSample* sample, bool claim, int* replacedLogicalId)
{
    if (replacedLogicalId) *replacedLogicalId = 0;
    Identity* exact = NULL;
    Identity* structural = NULL;
    int exactCount = 0;
    int structuralCount = 0;
    for (int i = g_byPosition.findPosition(sample->quantizedX, sample->quantizedZ);
         i >= 0; i = g_byPosition.next(i))
    {
        Identity* identity = &g_identities[i];
        if (identity->quantizedX != sample->quantizedX || identity->quantizedZ != sample->quantizedZ ||
            identity->signature != sample->signature) continue;
        structural = identity;
        ++structuralCount;
        if (identity->serializationIndex == sample->serializationIndex)
        {
            exact = identity;
            ++exactCount;
        }
    }
    if (exactCount == 1) return exact;
    if (exactCount > 1 || structuralCount > 1) return NULL;
    if (structuralCount == 1) return structural;
    int match = g_byBuilding.find(sample->building);
    if (match >= 0) return g_byBuilding.next(match) < 0 ? &g_identities[match] : NULL;
    if (!claim || g_nextLogicalId <= 0 ||
        g_nextLogicalId > HISTORY_PERSISTENCE_MAX_LOGICAL_ID) return NULL;
    Identity* freeSlot;
    if (g_identityCount < STORAGE_MAX_BUILDINGS) freeSlot = &g_identities[g_identityCount++];
    else
    {
        if (g_noReclaim) return NULL;
        freeSlot = ReclaimableIdentity();
        if (!freeSlot) { g_noReclaim = true; return NULL; }
        BindBuilding(freeSlot, NULL);
        g_byPosition.erasePosition(freeSlot->quantizedX, freeSlot->quantizedZ,
                                   (int)(freeSlot - g_identities));
        if (replacedLogicalId) *replacedLogicalId = freeSlot->logicalId;
        CloseBucket(freeSlot, 1);
        memset(freeSlot, 0, sizeof(*freeSlot));
    }
    freeSlot->used = 1;
    freeSlot->logicalId = g_nextLogicalId++;
    freeSlot->generation = 1;
    freeSlot->lifecycle = -1;
    freeSlot->quantizedX = sample->quantizedX;
    freeSlot->quantizedZ = sample->quantizedZ;
    g_byPosition.putPosition(sample->quantizedX, sample->quantizedZ, (int)(freeSlot - g_identities));
    return freeSlot;
}

static void PublishLiveAssociations(void)
{
    InterlockedIncrement(&g_liveSequence);
    g_liveCount = 0;
    g_liveIndex.clear();
    for (int i = 0; i < g_identityCount; ++i)
    {
        Identity* identity = &g_identities[i];
        if (!identity->used || !identity->operational || !identity->building ||
            identity->lastSeenTick != g_dispatch.observationTick) continue;
        if (g_liveIndex.find(identity->building) < 0) g_liveIndex.put(identity->building, g_liveCount);
        LiveAssociation* association = &g_live[g_liveCount++];
        association->building = identity->building;
        association->loadState = g_activeLoadState;
        association->logicalId = identity->logicalId;
        association->generation = identity->generation;
    }
    MemoryBarrier();
    InterlockedIncrement(&g_liveSequence);
}

static void PublishContextRequest(const char* folder, long long loadState, int year, int day)
{
    InterlockedIncrement(&g_contextRequest.sequence);
    ++g_nextContextRequest;
    g_contextRequest.request = g_nextContextRequest;
    g_contextRequest.loadState = loadState;
    g_contextRequest.year = year;
    g_contextRequest.day = day;
    CopyFixed(folder, g_contextRequest.folder, sizeof(g_contextRequest.folder));
    MemoryBarrier();
    InterlockedIncrement(&g_contextRequest.sequence);
}

static void AdoptIdentitySeed(void)
{
    static IdentitySeed seed; // sim thread only, and too large for its stack
    for (int attempt = 0; attempt < 4; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&g_identitySeed.sequence, 0, 0);
        if (before & 1) continue;
        memcpy(&seed, &g_identitySeed, sizeof(seed));
        MemoryBarrier();
        LONG after = InterlockedCompareExchange(&g_identitySeed.sequence, 0, 0);
        if (before != after || (after & 1)) continue;
        if (!seed.request || seed.request != g_nextContextRequest || seed.request == g_adoptedIdentityRequest) return;
        g_adoptedIdentityRequest = seed.request;
        if (_stricmp(g_identityFolder, seed.folder) != 0)
        {
            // The same slot, but another republic was saved over it since.
            ClearIdentities();
            g_nextLogicalId = 1;
            CopyFixed(seed.folder, g_identityFolder, sizeof(g_identityFolder));
        }
        for (int i = 0; i < seed.count; ++i)
        {
            const PersistedIdentity* source = &seed.identities[i];
            int duplicate = 0;
            for (int j = 0; j < seed.count; ++j)
                if (i != j && source->serializationIndex == seed.identities[j].serializationIndex &&
                    source->quantizedX == seed.identities[j].quantizedX &&
                    source->quantizedZ == seed.identities[j].quantizedZ &&
                    source->signature == seed.identities[j].signature) duplicate = 1;
            if (duplicate) continue;
            for (int j = 0; j < g_identityCount; ++j)
                if (g_identities[j].used && g_identities[j].logicalId == source->logicalId &&
                    g_identities[j].generation < source->generation)
                    g_identities[j].generation = source->generation;
            for (int j = 0; j < g_identityCount; ++j)
                if (g_identities[j].used &&
                    (g_identities[j].logicalId == source->logicalId ||
                     (g_identities[j].serializationIndex == source->serializationIndex &&
                      g_identities[j].quantizedX == source->quantizedX &&
                      g_identities[j].quantizedZ == source->quantizedZ &&
                      g_identities[j].signature == source->signature))) duplicate = 1;
            if (duplicate) continue;
            if (g_identityCount == STORAGE_MAX_BUILDINGS) break;
            g_byPosition.putPosition(source->quantizedX, source->quantizedZ, g_identityCount);
            Identity* destination = &g_identities[g_identityCount++];
            destination->used = 1;
            destination->logicalId = source->logicalId;
            destination->generation = source->generation;
            destination->lastSeenTick = g_dispatch.observationTick;
            destination->serializationIndex = source->serializationIndex;
            destination->quantizedX = source->quantizedX;
            destination->quantizedZ = source->quantizedZ;
            destination->signature = source->signature;
            destination->lifecycle = -1;
            CopyFixed(source->definition, destination->definition, sizeof(destination->definition));
        }
        if (seed.nextLogicalId > g_nextLogicalId) g_nextLogicalId = seed.nextLogicalId;
        // Reloading the same save keeps the identities already in memory. Announce any
        // the table does not have, or has at an older generation: their event was still
        // in flight when the last context closed, or the table was lost since.
        for (int j = 0; j < g_identityCount; ++j)
        {
            if (!g_identities[j].used || !g_identities[j].signature) continue;
            bool known = false;
            for (int i = 0; i < seed.count && !known; ++i)
                known = seed.identities[i].logicalId == g_identities[j].logicalId &&
                        seed.identities[i].generation >= g_identities[j].generation;
            if (!known) PushIdentityEvent(&g_identities[j], 0);
        }
        g_identityReady = 1;
        return;
    }
}

static void UpdateIdentity(Identity* identity, const BuildingSample* sample,
                           int replacedLogicalId)
{
    // Same place and same type is not the same building. A building keeps its address
    // while it stands, and one that was gone from a whole run of walks does not come back.
    // After a load neither says anything: there is no address yet and nothing was missed.
    bool rebuilt = identity->missedScans >= STORAGE_IDENTITY_STALE_TICKS ||
        (identity->building && identity->building != sample->building);
    bool replacement = identity->signature &&
        (rebuilt || identity->signature != sample->signature ||
         identity->quantizedX != sample->quantizedX || identity->quantizedZ != sample->quantizedZ);
    bool lifecycleSeam = identity->lifecycle >= 0 && identity->lifecycle != sample->lifecycle;
    bool persistenceChanged = identity->signature != sample->signature ||
        identity->serializationIndex != sample->serializationIndex ||
        identity->quantizedX != sample->quantizedX ||
        identity->quantizedZ != sample->quantizedZ ||
        strcmp(identity->definition, sample->definition) != 0 || lifecycleSeam || replacement;
    if (replacement || lifecycleSeam)
    {
        CloseBucket(identity, 1);
        ++identity->generation;
        ResetFlowPrev(identity); // generation/replacement seam: no cross-seam delta
    }
    if (identity->quantizedX != sample->quantizedX || identity->quantizedZ != sample->quantizedZ)
    {
        int slot = (int)(identity - g_identities);
        g_byPosition.erasePosition(identity->quantizedX, identity->quantizedZ, slot);
        g_byPosition.putPosition(sample->quantizedX, sample->quantizedZ, slot);
    }
    identity->serializationIndex = sample->serializationIndex;
    identity->quantizedX = sample->quantizedX;
    identity->quantizedZ = sample->quantizedZ;
    identity->signature = sample->signature;
    identity->lifecycle = sample->lifecycle;
    identity->operational = sample->operational;
    identity->lastSeenTick = g_dispatch.observationTick;
    identity->missedScans = 0;
    BindBuilding(identity, sample->building);
    if (persistenceChanged) CopyFixed(sample->definition, identity->definition, sizeof(identity->definition));
    if (identity->operational && g_dateValid && !identity->bucketOpen)
    {
        identity->bucketOpen = 1;
        identity->year = g_year;
        identity->day = g_day;
        identity->partial = 1;
    }
    if (persistenceChanged) PushIdentityEvent(identity, replacedLogicalId);
}

static void AddInterval(Identity* identity, const BuildingSample* sample, double weight)
{
    if (!identity->bucketOpen) return;
    if (!AddFinite(identity->eligibleWeight, weight, &identity->eligibleWeight))
    {
        ++identity->invalidSamples;
        InterlockedIncrement64(&g_invalidSamples);
        return;
    }
    ++identity->eligibleIntervals;
    ++identity->samples;
    if (!sample || !sample->scanComplete)
    {
        ++identity->invalidSamples;
        InterlockedIncrement64(&g_invalidSamples);
        return;
    }
    if (!AddFinite(identity->completeScanWeight, weight, &identity->completeScanWeight))
    {
        ++identity->invalidSamples;
        InterlockedIncrement64(&g_invalidSamples);
        return;
    }
    ++identity->completeIntervals;
    identity->resourceCount = STATION_CATEGORY_COUNT;
    for (int i = 0; i < STATION_CATEGORY_COUNT; ++i)
    {
        BucketResource* target = &identity->resources[i];
        if (!AddProduct(target->weightedQuantity, sample->waiting[i], weight,
                        &target->weightedQuantity) ||
            !AddFinite(target->presentWeight, weight, &target->presentWeight))
        {
            ++identity->invalidSamples;
            InterlockedIncrement64(&g_invalidSamples);
            return;
        }
        ++target->presentIntervals;
    }
}

// Cancel up to `amount` against what is waiting in `unmatched`, oldest first, and
// return what is left of it.
static int CancelUnmatched(int* unmatched, int nextSlot, int amount)
{
    for (int age = 0; age < STATION_FLOW_SETTLE_TICKS && amount > 0; ++age)
    {
        int* waiting = &unmatched[(nextSlot + age) % STATION_FLOW_SETTLE_TICKS];
        int matched = *waiting < amount ? *waiting : amount;
        *waiting -= matched;
        amount -= matched;
    }
    return amount;
}

// queue change = arrivals - boardings - gave up. Boardings are known, so what is
// left over is one or the other, never both, and never a boarding counted twice.
// The queue and the vehicle need not change in the same tick, so a mismatch waits a
// few ticks for its other half before it is believed.
static void SettleFlowTick(Identity* identity, bool boardingsComplete)
{
    if (!identity->flowTickPending)
    {
        // No queue sample this tick (paused). The next one spans it, so its
        // boardings still belong to that delta - unless there is no baseline.
        if (!identity->flowHavePrev) identity->flowTickBoarded = 0;
        return;
    }
    int slot = identity->flowSettleSlot;
    int boarded = identity->flowTickBoarded;
    int net = identity->flowTickDelta + boarded;
    int newLoss = 0, newBoard = 0;
    // The oldest slot still counts: its window ends with this tick, not before it.
    if (net > 0)
    {
        // Growth the queue itself showed is arrivals. The rest is boardings the
        // queue has not been seen to lose: people already missed, or walk-ons.
        int walkOn = net < boarded ? net : boarded;
        identity->flowAccum[STATION_FLOW_ARRIVALS] += (double)(net - walkOn);
        newBoard = CancelUnmatched(identity->flowUnmatchedLoss, slot, walkOn);
    }
    else if (net < 0)
        newLoss = CancelUnmatched(identity->flowUnmatchedBoard, slot, -net);

    // Somebody may have boarded unseen, so that many of the losses still waiting cannot
    // be blamed on patience. Those beyond what the unseen vehicle can hold still can.
    int unseen = boardingsComplete ? identity->flowTickUnknown : INT_MAX;
    if (unseen)
    {
        int left = CancelUnmatched(identity->flowUnmatchedLoss, slot, unseen);
        int excused = newLoss < left ? newLoss : left;
        newLoss -= excused;
        InterlockedExchangeAdd64(&g_flowUnexplained, (LONG64)(unseen - left) + excused);
    }

    // Nothing came to explain what is now a full window old. It counts for the day it
    // happened on.
    int lost = identity->flowUnmatchedLoss[slot], missed = identity->flowUnmatchedBoard[slot];
    if (identity->flowHeldTicks)
    {
        ClosedResource* flows =
            &g_heldDays[identity - g_identities].resources[identity->flowHeldBase];
        flows[STATION_FLOW_GAVEUP].quantity += (double)lost;
        flows[STATION_FLOW_ARRIVALS].quantity += (double)missed;
    }
    else
    {
        identity->flowAccum[STATION_FLOW_GAVEUP] += (double)lost;
        identity->flowAccum[STATION_FLOW_ARRIVALS] += (double)missed;
    }
    identity->flowUnmatchedLoss[slot] = newLoss;
    identity->flowUnmatchedBoard[slot] = newBoard;
    identity->flowSettleSlot = (slot + 1) % STATION_FLOW_SETTLE_TICKS;
    if (identity->flowHeldTicks)
    {
        // The slots not reused since midnight are the ones that will age out next.
        bool waiting = false;
        for (int i = 1; i < identity->flowHeldTicks; ++i)
        {
            int older = (slot + i) % STATION_FLOW_SETTLE_TICKS;
            waiting = waiting || identity->flowUnmatchedLoss[older] ||
                      identity->flowUnmatchedBoard[older];
        }
        if (waiting) --identity->flowHeldTicks;
        else ReleaseHeldDay(identity);
    }
    identity->flowTickPending = identity->flowTickDelta = 0;
    identity->flowTickBoarded = identity->flowTickUnknown = 0;
}

// Accumulate one tick's flow contributions into the station's current-day
// buckets, using the identity's previous sample. Called once per eligible
// interval per operational station. sample may be NULL (station not observed) or
// carry an invalid flow read; either invalidates the previous-sample state so no
// delta spans the gap. prevQ/prevVehicle/prevLoad are always refreshed from a
// valid sample so the next tick can diff against it (including across midnight).
static void AccumulateFlow(Identity* identity, const BuildingSample* sample)
{
    if (!g_config.flowEnabled) return;
    // The vehicle walk never reported for the previous tick.
    if (identity->flowTickPending) SettleFlowTick(identity, false);
    if (!sample || !sample->flow.valid)
    {
        // No usable q this tick: treat as a gap, do not diff across it.
        ResetFlowPrev(identity);
        return;
    }
    const FlowRaw* f = &sample->flow;
    if (identity->flowHavePrev && g_config.servedFlowEnabled)
    {
        // Who boarded is not known until the vehicle walk later this tick.
        identity->flowTickPending = 1;
        identity->flowTickDelta = f->q - identity->flowPrevQ;
    }
    else if (identity->flowHavePrev)
    {
        // No vehicle walk is configured: the dock pointer is the only evidence.
        if (f->docked) g_dockPointerValidated = 1;
        int dq = f->q - identity->flowPrevQ;
        // Load deltas are only valid when the SAME docked vehicle persisted across
        // both samples; a changed bus or null<->non-null transition invalidates them.
        int sameVehicle = f->docked && f->vehicle &&
                          f->vehicle == identity->flowPrevVehicle;
        int served = (sameVehicle && f->phase == 1)
            ? (f->load - identity->flowPrevLoad) : 0;      // boardings (phase-gated)
        if (served < 0) served = 0;
        int alight = (sameVehicle && f->phase == 0)
            ? (identity->flowPrevLoad - f->load) : 0;      // alightings (unload phase)
        if (alight < 0) alight = 0;
        int gaveup = (!f->docked && g_dockPointerValidated)
            ? (-dq) : 0;                                   // queue shrink with no bus
        if (gaveup < 0) gaveup = 0;
        int arrivals = dq + served + gaveup;               // identity residual
        if (arrivals < 0) arrivals = 0;
        identity->flowAccum[STATION_FLOW_ARRIVALS] += (double)arrivals;
        identity->flowAccum[STATION_FLOW_GAVEUP]   += (double)gaveup;
        identity->flowAccum[STATION_FLOW_SERVED] += (double)served;
        identity->flowAccum[STATION_FLOW_ALIGHT] += (double)alight;
        if (f->docked && g_host && g_host->log &&
            InterlockedCompareExchange(&g_flowDiagLogged, 1, 0) == 0)
            g_host->log("stats STATION_FLOW id=T%04d docked=1 backptr_ok=%d phase=%d "
                        "load=%d dq=%d arrivals=%d served=%d gaveup=%d alight=%d",
                        identity->logicalId, f->backptrOk, f->phase, f->load, dq,
                        arrivals, served, gaveup, alight);
    }
    // Refresh the previous sample for the next tick's delta.
    identity->flowHavePrev = 1;
    identity->flowPrevQ = f->q;
    identity->flowPrevLoad = f->docked ? f->load : 0;
    identity->flowPrevVehicle = f->docked ? f->vehicle : NULL;
}

static bool ResolveStorageFolder(const char* folder, char* resolved, size_t capacity)
{
    HistoryPersistenceLane lane = StationPersistenceLane();
    return HistoryPersistenceResolveFolder(&lane, folder, resolved, capacity);
}

// Whether (id, generation) is what a live building can resolve to. Panels look a
// building up by exactly this pair, so history under any other is unreachable.
static bool CurrentGeneration(int logicalId, int generation)
{
    for (int i = 0; i < g_reporter.identityCount; ++i)
        if (g_reporter.identities[i].logicalId == logicalId)
            return g_reporter.identities[i].generation == generation;
    return false;
}

// Forget every building but keep the allocations; see StorageRenderSnapshot.
static void ClearRender(void)
{
    g_render.loadState = 0;
    g_render.buildingCount = 0;
    g_renderIndex.clear();
    g_render.invalidSamples = g_render.overflows = 0;
    g_render.droppedRows = g_render.ioErrors = 0;
    g_render.archiveHealthy = 0;
}

static unsigned long long RenderKey(int logicalId, int generation)
{
    return ((unsigned long long)(unsigned)logicalId << 32) | (unsigned)generation;
}

static StorageRenderBuilding* FindRenderBuilding(long long loadState, int logicalId, int generation)
{
    int slot = g_renderIndex.findKey(RenderKey(logicalId, generation));
    if (slot < 0 || slot >= STORAGE_MAX_BUILDINGS || slot >= g_render.buildingCount) return NULL;
    StorageRenderBuilding* candidate = g_render.buildings[slot];
    return candidate && candidate->loadState == loadState && candidate->logicalId == logicalId &&
        candidate->generation == generation ? candidate : NULL;
}

static StorageRenderBuilding* RenderBuilding(const ClosedRow* row)
{
    StorageRenderBuilding* existing = FindRenderBuilding(row->loadState, row->logicalId, row->generation);
    if (existing) return existing;
    int slot = g_render.buildingCount;
    if (slot >= STORAGE_MAX_BUILDINGS)
    {
        // Full of generations that have since ended. Only the pair in the identity
        // table can still be asked for, and there are at most as many of those.
        for (slot = 0; slot < STORAGE_MAX_BUILDINGS; ++slot)
            if (!CurrentGeneration(g_render.buildings[slot]->logicalId,
                                   g_render.buildings[slot]->generation)) break;
        if (slot >= STORAGE_MAX_BUILDINGS) return NULL;
    }
    if (!g_render.buildings[slot])
        g_render.buildings[slot] =
            (StorageRenderBuilding*)malloc(sizeof(StorageRenderBuilding));
    StorageRenderBuilding* building = g_render.buildings[slot];
    if (!building)
    {
        InterlockedIncrement64(&g_overflows);
        return NULL;
    }
    if (slot < g_render.buildingCount)
        g_renderIndex.eraseKey(RenderKey(building->logicalId, building->generation));
    g_renderIndex.putKey(RenderKey(row->logicalId, row->generation), slot);
    memset(building, 0, sizeof(*building));
    if (slot == g_render.buildingCount) ++g_render.buildingCount;
    building->loadState = row->loadState;
    building->logicalId = row->logicalId;
    building->generation = row->generation;
    _snprintf_s(building->displayId, sizeof(building->displayId), _TRUNCATE, "T%04d", row->logicalId);
    CopyFixed(row->definition, building->definition, sizeof(building->definition));
    return building;
}

static int CompareRowToRenderDay(const ClosedRow* row, const StorageRenderDay* day)
{
    if (row->year != day->year) return row->year < day->year ? -1 : 1;
    if (row->day != day->day) return row->day < day->day ? -1 : 1;
    return 0;
}

static void TruncateRenderAt(int year, int day)
{
    InterlockedIncrement(&g_renderSequence);
    for (int b = 0; b < g_render.buildingCount; ++b)
    {
        StorageRenderBuilding* building = g_render.buildings[b];
        int keep = 0;
        while (keep < building->dayCount &&
               (building->days[keep].year < year ||
                (building->days[keep].year == year && building->days[keep].day < day)))
            ++keep;
        building->dayCount = keep;
        StorageSpanRingTruncate(building, (long long)year * 365 + day);
    }
    MemoryBarrier();
    InterlockedIncrement(&g_renderSequence);
}

static void PublishRenderRow(const ClosedRow* row)
{
    InterlockedIncrement(&g_renderSequence);
    StorageRenderBuilding* building = RenderBuilding(row);
    if (building)
    {
        for (int i = 0; i < row->resourceCount; ++i)
        {
            int slot = -1;
            for (int j = 0; j < building->resourceCount; ++j)
                if (building->resources[j].key == row->resources[i].key &&
                    building->resources[j].unitKind == row->resources[i].unitKind &&
                    strcmp(building->resources[j].name, row->resources[i].name) == 0) { slot = j; break; }
            if (slot < 0 && building->resourceCount < STORAGE_MAX_TOTAL_ENTRIES)
            {
                slot = building->resourceCount++;
                building->resources[slot].key = row->resources[i].key;
                building->resources[slot].unitKind = row->resources[i].unitKind;
                CopyFixed(row->resources[i].name, building->resources[slot].name,
                          sizeof(building->resources[slot].name));
            }
        }
        int daySlot = -1;
        for (int i = 0; i < building->dayCount; ++i)
            if (building->days[i].year == row->year && building->days[i].day == row->day &&
                strcmp(building->days[i].epoch, row->epoch) == 0)
            { daySlot = i; break; }
        if (daySlot < 0)
        {
            int insert = 0;
            while (insert < building->dayCount &&
                   CompareRowToRenderDay(row, &building->days[insert]) >= 0) ++insert;
            if (building->dayCount == STORAGE_RENDER_DAYS)
            {
                if (insert == 0) daySlot = -2;
                else
                {
                    memmove(building->days, building->days + 1,
                            sizeof(building->days[0]) * (STORAGE_RENDER_DAYS - 1));
                    --building->dayCount;
                    --insert;
                }
            }
            if (daySlot != -2)
            {
                memmove(building->days + insert + 1, building->days + insert,
                        sizeof(building->days[0]) * (building->dayCount - insert));
                daySlot = insert;
                ++building->dayCount;
            }
        }
        if (daySlot >= 0)
        {
            StorageRenderDay* day = &building->days[daySlot];
            memset(day, 0, sizeof(*day));
            day->year = row->year;
            day->day = row->day;
            CopyFixed(row->epoch, day->epoch, sizeof(day->epoch));
            day->complete = row->complete;
            for (int i = 0; i < row->resourceCount; ++i)
                for (int j = 0; j < building->resourceCount; ++j)
                    if (building->resources[j].key == row->resources[i].key &&
                        building->resources[j].unitKind == row->resources[i].unitKind &&
                        strcmp(building->resources[j].name, row->resources[i].name) == 0)
                    {
                        day->values[j].quantity = row->resources[i].quantity;
                        day->values[j].capacity = row->resources[i].capacity;
                        day->values[j].present = row->complete ? 1 : 0;
                        break;
                    }
            // Same ring the warehouse panel uses, on the same shared type, fed
            // from the day the tail just wrote. See storage_history.h - this
            // lane deliberately calls that implementation rather than growing a
            // second one, so the two panels cannot come to disagree about how a
            // range is bucketed.
            StorageSpanRingAdd(building, day);
        }
    }
    g_render.loadState = row->loadState;
    g_render.invalidSamples = (unsigned long long)InterlockedCompareExchange64(&g_invalidSamples, 0, 0);
    g_render.overflows = (unsigned long long)InterlockedCompareExchange64(&g_overflows, 0, 0);
    g_render.droppedRows = (unsigned long long)InterlockedCompareExchange64(&g_droppedRows, 0, 0);
    g_render.ioErrors = (unsigned long long)InterlockedCompareExchange64(&g_ioErrors, 0, 0);
    g_render.archiveHealthy = InterlockedCompareExchange(&g_archiveHealthy, 0, 0);
    MemoryBarrier();
    InterlockedIncrement(&g_renderSequence);
}

static bool ParseArchiveRow(const char* line, size_t length, ClosedRow* row)
{
    HistoryPersistenceLane lane = StationPersistenceLane();
    return HistoryPersistenceParseSchema1Row(&lane, line, length, row);
}

static bool LoadSidecar(const char* folder, HistoryPersistenceSidecarState* state)
{
    HistoryPersistenceLane lane = StationPersistenceLane();
    return HistoryPersistenceLoadSidecar(&lane, folder, g_reporter.identities,
        STORAGE_MAX_BUILDINGS, &g_reporter.identityCount, &g_reporter.nextLogicalId, state);
}

static bool SaveSidecar(void)
{
    HistoryPersistenceLane lane = StationPersistenceLane();
    return HistoryPersistenceSaveSidecar(&lane, g_reporter.folder, g_reporter.identities,
        g_reporter.identityCount, g_reporter.nextLogicalId);
}

// A save that fails - the file can be held by a virus scanner - is tried again on the
// next pump. Rows keep being appended meanwhile, and the table must catch up with them.
static void FlushSidecar(void)
{
    if (!g_reporter.sidecarDirty) return;
    if (SaveSidecar()) g_reporter.sidecarDirty = 0;
    else
    {
        InterlockedExchange(&g_archiveHealthy, 0);
        InterlockedIncrement64(&g_ioErrors);
    }
}

static void PumpIdentityEvents(void)
{
    for (int count = 0; count < STORAGE_HISTORY_LINES_PER_PUMP; ++count)
    {
        LONG read = g_identityEventRead;
        if (read == InterlockedCompareExchange(&g_identityEventWrite, 0, 0)) break;
        IdentityEventSlot* slot =
            &g_identityEvents[read & (STORAGE_IDENTITY_EVENT_CAPACITY - 1)];
        if (!InterlockedCompareExchange(&slot->ready, 0, 0)) break;
        IdentityEvent event = slot->event;
        char canonical[STORAGE_FOLDER_CAPACITY] = {};
        if (event.loadState == g_reporter.loadState &&
            ResolveStorageFolder(event.folder, canonical, sizeof(canonical)) &&
            strcmp(canonical, g_reporter.folder) == 0)
        {
            if (HistoryPersistenceMergeIdentity(g_reporter.identities, &g_reporter.identityCount,
                                                STORAGE_MAX_BUILDINGS,
                                                &g_reporter.nextLogicalId, &event.identity,
                                                event.replacedLogicalId))
                g_reporter.sidecarDirty = 1;
        }
        MemoryBarrier();
        InterlockedExchange(&slot->ready, 0);
        InterlockedExchange(&g_identityEventRead, read + 1);
    }
    FlushSidecar();
}

static void PublishIdentitySeed(void)
{
    InterlockedIncrement(&g_identitySeed.sequence);
    g_identitySeed.request = g_reporter.request;
    g_identitySeed.count = g_reporter.identityCount;
    g_identitySeed.nextLogicalId = g_reporter.nextLogicalId;
    CopyFixed(g_reporter.folder, g_identitySeed.folder, sizeof(g_identitySeed.folder));
    memcpy(g_identitySeed.identities, g_reporter.identities,
           sizeof(PersistedIdentity) * (size_t)g_reporter.identityCount);
    MemoryBarrier();
    InterlockedIncrement(&g_identitySeed.sequence);
}

static bool BeginArchiveSeed(void)
{
    HistoryPersistenceLane lane = StationPersistenceLane();
    if (!HistoryPersistenceBeginArchive(&lane, g_reporter.folder, &g_reporter.archive))
        return false;
    if (g_reporter.archive.orderInferred && g_host && g_host->log)
        g_host->log("stats station: the file times of %s are not the originals; sessions from before "
                    "epochs carried a date are ordered by the days they cover", g_reporter.folder);
    return true;
}

static int ReadArchiveLine(void)
{
    return HistoryPersistenceReadArchiveLine(&g_reporter.archive);
}

static void PumpArchiveSeed(void)
{
    if (!g_reporter.archiveLoading) return;
    for (int lines = 0; lines < HISTORY_PERSISTENCE_ARCHIVE_LINES_PER_PUMP; ++lines)
    {
        int result = ReadArchiveLine();
        bool survey = !g_reporter.archive.replaying;
        if (result == 0)
        {
            if (survey)
            {
                HistoryPersistenceBeginReplay(&g_reporter.archive, &g_reporter.projection);
                continue;
            }
            g_reporter.archiveLoading = 0;
            PublishIdentitySeed();
            return;
        }
        ClosedRow row;
        bool parsed = result > 0 &&
            ParseArchiveRow(g_reporter.archive.line, g_reporter.archive.lineLength, &row);
        if (!parsed)
        {
            // An unreadable file costs that file; the next call opens the one after.
            if (result < 0) HistoryPersistenceCloseArchive(&g_reporter.archive);
            if (survey)
            {
                InterlockedExchange(&g_archiveHealthy, 0);
                InterlockedIncrement64(&g_ioErrors);
            }
            continue;
        }
        bool visible = HistoryPersistenceProjectRow(&g_reporter.projection,
            g_reporter.archive.currentFileRank, row.year, row.day);
        if (survey)
        {
            if (HistoryPersistenceNoteArchivedRow(g_reporter.identities, g_reporter.identityCount,
                                                  &g_reporter.nextLogicalId, &row))
                g_reporter.sidecarDirty = 1;
        }
        else if (visible && CurrentGeneration(row.logicalId, row.generation))
        {
            row.loadState = g_reporter.loadState;
            CopyFixed(g_reporter.folder, row.folder, sizeof(row.folder));
            PublishRenderRow(&row);
        }
    }
}

static bool CopyContextRequest(ContextRequest* out)
{
    for (int attempt = 0; attempt < 4; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&g_contextRequest.sequence, 0, 0);
        if (before & 1) continue;
        memcpy(out, &g_contextRequest, sizeof(*out));
        MemoryBarrier();
        LONG after = InterlockedCompareExchange(&g_contextRequest.sequence, 0, 0);
        if (before == after && !(after & 1)) return true;
    }
    return false;
}

static bool StartIsolatedIdentities(HistoryPersistenceSidecarState state)
{
    HistoryPersistenceLane lane = StationPersistenceLane();
    if (!HistoryPersistenceIsolateIdentities(&lane, g_reporter.folder, state,
                                             &g_reporter.nextLogicalId)) return false;
    if ((state == HISTORY_SIDECAR_CORRUPT || g_reporter.nextLogicalId > 1) && g_host && g_host->log)
        g_host->log("stats station: identity table for %s is %s; earlier rows are kept on disk but "
                    "not shown, new identities start at T%04d", g_reporter.folder,
                    state == HISTORY_SIDECAR_CORRUPT ? "corrupt" : "missing",
                    g_reporter.nextLogicalId);
    return true;
}

// Appends what the collector has closed.
static void WriteClosedRows(int limit)
{
    HistoryPersistenceAppendRows(StationPersistenceLane(), g_ring, STORAGE_RING_CAPACITY,
                                 &g_ringRead, &g_ringWrite, limit,
        [](const RingSlot& slot) { return &slot.row; },
        [](const RingSlot& slot, bool ok, const char* canonical) {
            const ClosedRow& row = slot.row;
            if (!ok)
            {
                InterlockedExchange(&g_archiveHealthy, 0);
                InterlockedIncrement64(&g_ioErrors);
                if (g_host && g_host->log)
                    g_host->log("stats station: archive write failed for %s/%s", row.folder, row.epoch);
            }
            else
            {
                if (g_reporter.loadState == row.loadState &&
                    strcmp(g_reporter.folder, canonical) == 0)
                {
                    if (HistoryPersistenceMergeRowIdentity(g_reporter.identities,
                                                           &g_reporter.identityCount,
                                                           STORAGE_MAX_BUILDINGS,
                                                           &g_reporter.nextLogicalId, &row))
                    {
                        g_reporter.sidecarDirty = 1;
                    }
                }
            }
            if (g_reporter.loadState == row.loadState)
            {
                if (!g_reporter.projection.liveValid) TruncateRenderAt(row.year, row.day);
                if (HistoryPersistenceProjectRow(&g_reporter.projection, -1, row.year, row.day))
                    PublishRenderRow(&row);
            }
        });
    FlushSidecar();
}

// This context cannot be opened yet. Collection stays closed until it can.
static void RetryContext(const ContextRequest* request)
{
    InterlockedExchange(&g_archiveHealthy, 0);
    InterlockedIncrement64(&g_ioErrors);
    g_reporter.request = 0;
    g_adoptRetryAt = GetTickCount64() + 5000;
    g_adoptRetryRequest = request->request;
}

static void ReporterAdoptContext(void)
{
    ContextRequest request;
    if (!CopyContextRequest(&request) || !request.request || request.request == g_reporter.request ||
        (request.request == g_adoptRetryRequest && GetTickCount64() < g_adoptRetryAt)) return;
    // The collector closed the last context before it asked for this one. All of it goes
    // to disk first: what is read below decides which ids are free.
    PumpIdentityEvents();
    WriteClosedRows(STORAGE_RING_CAPACITY);
    HistoryPersistenceCloseArchive(&g_reporter.archive);
    memset(&g_reporter, 0, sizeof(g_reporter));
    g_reporter.archive.file = INVALID_HANDLE_VALUE;
    g_reporter.request = request.request;
    g_reporter.loadState = request.loadState;
    HistoryPersistenceInitProjection(&g_reporter.projection, request.year, request.day);
    InterlockedExchange(&g_archiveHealthy, 1); // of this context, not of the last one
    InterlockedIncrement(&g_renderSequence);
    ClearRender();
    g_render.archiveHealthy = InterlockedCompareExchange(&g_archiveHealthy, 0, 0);
    MemoryBarrier();
    InterlockedIncrement(&g_renderSequence);
    if (!ResolveStorageFolder(request.folder, g_reporter.folder, sizeof(g_reporter.folder)))
    {
        RetryContext(&request);
        return;
    }
    HistoryPersistenceSidecarState sidecar = HISTORY_SIDECAR_UNREADABLE;
    if (!LoadSidecar(g_reporter.folder, &sidecar))
    {
        InterlockedExchange(&g_archiveHealthy, 0);
        InterlockedIncrement64(&g_ioErrors);
    }
    if (sidecar != HISTORY_SIDECAR_VALID && !StartIsolatedIdentities(sidecar))
    {
        // Guessing here could overwrite a good table that is merely locked.
        RetryContext(&request);
        return;
    }
    // The seed is published when the archive has been replayed; see PumpArchiveSeed.
    if (BeginArchiveSeed()) g_reporter.archiveLoading = 1;
    else RetryContext(&request);
}
} // namespace

bool StationHistoryAssociateSave(const char* sourceFolder, const char* destinationFolder,
                                  long long sourceState)
{
    if (!g_enabled || !g_host || !g_host->baseDir) return false;
    HistoryPersistenceLane lane = StationPersistenceLane();
    char lineage[STORAGE_FOLDER_CAPACITY] = {};
    if (!HistoryPersistenceAssociateSave(&lane, sourceFolder, destinationFolder,
                                         lineage, sizeof(lineage), sourceState)) return false;
    // The open context's folder may just have been promoted. Its name may also have gone to
    // another republic, which it does not follow.
    if (g_reporter.loadState &&
        HistoryPersistenceResolveFolder(&lane, g_reporter.folder, lineage, sizeof(lineage)))
        CopyFixed(lineage, g_reporter.folder, sizeof(g_reporter.folder));
    return true;
}

bool StationHistoryInit(const TsmHost* host, const StationHistoryConfig* config)
{
    if (!config) return false;
    g_config = *config;
    g_enabled = config->enabled != 0;
    if (!g_enabled) return true;
    if (!host || !host->baseDir || !config->waitingVectorOffset) return false;
    g_host = host;
    StationHistoryReset();
    return true;
}

void StationHistoryReset(void)
{
    if (!g_enabled) return;
    memset(g_dispatchSamples, 0, sizeof(g_dispatchSamples));
    ClearIdentities();
    memset(g_ring, 0, sizeof(g_ring));
    memset(g_identityEvents, 0, sizeof(g_identityEvents));
    ClearRender();
    memset(g_live, 0, sizeof(g_live));
    memset(&g_contextRequest, 0, sizeof(g_contextRequest));
    memset(&g_identitySeed, 0, sizeof(g_identitySeed));
    memset(&g_reporter, 0, sizeof(g_reporter));
    g_reporter.archive.file = INVALID_HANDLE_VALUE;
    g_dispatchOpen = 0;
    g_overflowLogged = 0;
    g_adoptRetryAt = 0;
    g_adoptRetryRequest = 0;
    g_dispatchCount = 0;
    g_nextLogicalId = 1;
    g_activeLoadState = 0;
    g_activeFolder[0] = g_identityFolder[0] = 0;
    g_activeEpoch[0] = 0;
    g_dateValid = 0;
    g_pendingCalendarGap = 0;
    g_ringWrite = g_ringRead = 0;
    g_identityEventWrite = g_identityEventRead = 0;
    g_invalidSamples = g_overflows = g_droppedRows = 0;
    g_ioErrors = 0;
    g_daysClosed = g_daysComplete = g_daysRejected = 0;
    g_rejectedNoWeight = g_rejectedInvalidSamples = g_rejectedScanGap = 0;
    g_rejectedResourceMath = g_rejectedResourceGap = 0;
    g_archiveHealthy = 1;
    g_renderSequence = 0;
    g_liveSequence = 0;
    g_liveCount = 0;
    g_liveIndex.clear();
    g_nextContextRequest = 0;
    g_adoptedIdentityRequest = 0;
    g_identityReady = 0;
    g_flowUnexplained = 0;
    InterlockedExchange(&g_flowDiagLogged, 0);
}

void StationHistoryBeginDispatch(const StationDispatchContext* context)
{
    if (!g_enabled) return;
    g_dispatchOpen = 0;
    g_dispatchCount = 0;
    if (!context || !context->contextSettled || !context->loadState ||
        !SafeComponent(context->folder, sizeof(context->folder)) ||
        !SafeComponent(context->epoch, sizeof(context->epoch))) return;
    g_dispatch = *context;
    if (g_activeLoadState != context->loadState)
    {
        for (int i = 0; i < g_identityCount; ++i) CloseBucket(&g_identities[i], 1);
        bool sameFolder = g_activeFolder[0] && strcmp(g_activeFolder, context->folder) == 0;
        if (!sameFolder)
        {
            ClearIdentities();
            g_nextLogicalId = 1;
        }
        else
        {
            for (int i = 0; i < g_identityCount; ++i)
                if (g_identities[i].used)
                {
                    g_identities[i].lifecycle = -1;
                    g_identities[i].operational = 0;
                    BindBuilding(&g_identities[i], NULL);
                    g_identities[i].missedScans = 0;
                    ResetFlowPrev(&g_identities[i]); // load-state seam
                }
        }
        // Collection waits for the archive either way, so that no live day can land in
        // a chart ahead of the older days still being replayed into it.
        g_identityReady = 0;
        g_overflowLogged = 0;
        g_activeLoadState = context->loadState;
        CopyFixed(context->folder, g_activeFolder, sizeof(g_activeFolder));
        CopyFixed(context->epoch, g_activeEpoch, sizeof(g_activeEpoch));
        g_dateValid = 0;
        g_pendingCalendarGap = 0;
        InterlockedIncrement(&g_liveSequence);
        g_liveCount = 0;
        g_liveIndex.clear();
        memset(g_live, 0, sizeof(g_live));
        MemoryBarrier();
        InterlockedIncrement(&g_liveSequence);
        PublishContextRequest(context->folder, context->loadState, context->year, context->day);
    }
    if (!g_identityReady) AdoptIdentitySeed();
    PrepareDate(context->year, context->day);
    for (int i = 0; i < g_identityCount; ++i) g_identities[i].sample = NULL;
    g_dispatchOpen = g_identityReady;
}

void StationHistoryObserveBuilding(void* building, void* guardedTypeDescriptor, int primaryType)
{
    if (!g_enabled || !g_dispatchOpen) return;
    if (primaryType != 1)
    {
        StationHistoryObserveBuildingTypeChange(building, primaryType);
        return;
    }
    if (!StatsSampleDue() && guardedTypeDescriptor)
    {
        int slot = g_byBuilding.find(building);
        Identity* known = slot >= 0 ? &g_identities[slot] : NULL;
        if (known && known->operational && known->held.building == building &&
            known->lastSeenTick == g_dispatch.observationTick - 1 &&
            g_byBuilding.next(slot) < 0)
        {
            // Queue changes and boardings must balance on the very same tick.
            if (g_config.flowEnabled)
            {
                FlowRaw* flow = &known->held.flow;
                *flow = {};
                ScanWaiting((unsigned char*)building, NULL, NULL, NULL, false, flow);
                if (flow->valid && !g_config.servedFlowEnabled && g_config.dockedVehicleOffset)
                {
                    flow->phase = -1;
                    ReadDocked((unsigned char*)building, flow);
                }
            }
            known->sample = &known->held;
            known->lastSeenTick = g_dispatch.observationTick;
            known->missedScans = 0;
            return;
        }
    }
    BuildingSample local;
    if (!ReadSample(building, guardedTypeDescriptor, &local))
    {
        InterlockedIncrement64(&g_invalidSamples);
        // It cannot be read, but it is still there.
        for (int i = g_byBuilding.find(building); i >= 0; i = g_byBuilding.next(i))
            if (g_identities[i].used && g_identities[i].building == building)
            {
                g_identities[i].held.building = NULL;
                g_identities[i].lastSeenTick = g_dispatch.observationTick;
            }
        return;
    }
    if (!local.operational)
    {
        // Only a building that already has a history needs its slot kept current. A
        // construction site gets one when it opens, and a demolished husk never does.
        Identity* identity = FindIdentity(&local, false, NULL);
        // A husk still in the building list must not speak for the building that
        // has since replaced it on the same spot.
        if (identity && identity->building && identity->building != building &&
            (identity->operational ||
             identity->lastSeenTick == g_dispatch.observationTick)) return;
        if (identity) UpdateIdentity(identity, &local, 0);
        return;
    }
    if (g_dispatchCount >= STORAGE_MAX_SAMPLES ||
        (g_dispatchCount >= STORAGE_MAX_BUILDINGS && !FindIdentity(&local, false, NULL)))
    {
        RecordUntracked();
        return;
    }
    g_dispatchSamples[g_dispatchCount++] = local;
}

void StationHistoryObserveBuildingTypeChange(void* building, int primaryType)
{
    if (!g_enabled || !g_dispatchOpen || primaryType == 1 || !building) return;
    int slot = g_byBuilding.find(building);
    if (slot >= 0)
    {
        Identity* identity = &g_identities[slot];
        CloseBucket(identity, 1);
        ++identity->generation;
        ResetFlowPrev(identity); // type change is a seam
        identity->operational = 0;
        identity->lifecycle = -1;
        BindBuilding(identity, NULL);
    }
}

void StationHistoryEndDispatch(void)
{
    if (!g_enabled || !g_dispatchOpen) return;
    g_dispatchOpen = 0;
    bool validDate = g_dateValid && g_year == g_dispatch.year && g_day == g_dispatch.day;
    bool paused = _finite(g_dispatch.elapsedWeight) && g_dispatch.elapsedWeight == 0.0;
    bool validWeight = _finite(g_dispatch.elapsedWeight) && g_dispatch.elapsedWeight > 0.0;
    g_noReclaim = false;
    for (int i = 0; i < g_dispatchCount; ++i)
    {
        BuildingSample* sample = &g_dispatchSamples[i];
        if (!sample->validIdentity) continue;
        int replacedLogicalId = 0;
        Identity* identity = FindIdentity(sample, true, &replacedLogicalId);
        if (!identity) { RecordUntracked(); continue; }
        UpdateIdentity(identity, sample, replacedLogicalId);
        identity->held = *sample;
        identity->sample = &identity->held;
    }
    // An aborted walk is evidence of nothing.
    if (paused || validWeight)
        for (int i = 0; i < g_identityCount; ++i)
        {
            Identity* identity = &g_identities[i];
            if (identity->used && identity->lastSeenTick != g_dispatch.observationTick &&
                identity->missedScans < STORAGE_IDENTITY_STALE_TICKS) ++identity->missedScans;
        }
    if (paused || !validDate)
    {
        PublishLiveAssociations();
        return;
    }
    for (int i = 0; i < g_identityCount; ++i)
    {
        Identity* identity = &g_identities[i];
        if (!identity->used || !identity->operational || !identity->bucketOpen) continue;
        if (!validWeight)
        {
            // Non-finite/negative weight is a fault seam (e.g. AbortDispatch):
            // drop the flow continuity so no delta spans it.
            ResetFlowPrev(identity);
            ++identity->invalidSamples;
            InterlockedIncrement64(&g_invalidSamples);
            continue;
        }
        const BuildingSample* found = identity->sample;
        if (!found && identity->missedScans >= STORAGE_IDENTITY_STALE_TICKS)
        {
            // Gone without ever being seen demolished. Stop writing empty days for it.
            CloseBucket(identity, 1);
            ResetFlowPrev(identity);
            identity->operational = 0;
            identity->lifecycle = -1;
            BindBuilding(identity, NULL);
            continue;
        }
        AccumulateFlow(identity, found);
        AddInterval(identity, found, g_dispatch.elapsedWeight);
    }
    PublishLiveAssociations();
}

void StationHistoryAbortDispatch(void)
{
    if (!g_enabled || !g_dispatchOpen) return;
    g_dispatch.elapsedWeight = NAN;
    StationHistoryEndDispatch();
}

// Vehicle-side FLOW seam. Sim-thread only, called from the dispatcher post-hook
// after EndDispatch. Credits served/alight to the operational passenger station
// whose current building pointer matches, into the open day bucket.
int StationHistoryAddServedFlow(void* stationBuilding, int served, int alight)
{
    if (!g_enabled || !g_config.servedFlowEnabled || !stationBuilding) return 0;
    if (served < 0) served = 0;
    if (alight < 0) alight = 0;
    if (!served && !alight) return 0;
    for (int i = g_byBuilding.find(stationBuilding); i >= 0; i = g_byBuilding.next(i))
    {
        Identity* identity = &g_identities[i];
        if (!identity->used || !identity->operational || !identity->bucketOpen ||
            identity->building != stationBuilding) continue;
        identity->flowAccum[STATION_FLOW_SERVED] += (double)served;
        identity->flowAccum[STATION_FLOW_ALIGHT] += (double)alight;
        identity->flowTickBoarded += served;
        return 1;
    }
    return 0; // no settled/open station for this pointer: contribution dropped
}

void StationHistoryBoardingsUnknown(void* stationBuilding, int atMost)
{
    if (!g_enabled || !g_config.servedFlowEnabled || !stationBuilding || atMost <= 0) return;
    for (int i = g_byBuilding.find(stationBuilding); i >= 0; i = g_byBuilding.next(i))
        if (g_identities[i].used && g_identities[i].operational &&
            g_identities[i].building == stationBuilding)
        {
            int* unknown = &g_identities[i].flowTickUnknown;
            *unknown = atMost > INT_MAX - *unknown ? INT_MAX : *unknown + atMost;
            return;
        }
}

long long StationHistoryUnexplainedLosses(void)
{
    return InterlockedCompareExchange64(&g_flowUnexplained, 0, 0);
}

void StationHistorySettleFlow(int boardingsComplete)
{
    if (!g_enabled || !g_config.flowEnabled || !g_config.servedFlowEnabled) return;
    for (int i = 0; i < g_identityCount; ++i)
        if (g_identities[i].used && g_identities[i].operational && g_identities[i].bucketOpen)
            SettleFlowTick(&g_identities[i], boardingsComplete != 0);
}

// Vehicle-side adjusted-workers/day: commute-weighted alightings credited to the
// operational passenger station whose building pointer matches, into the open day
// bucket. Sim-thread only, called after EndDispatch. Returns 1 if matched.
int StationHistoryAddAdjustedWorkers(void* stationBuilding, double adjusted, double samples,
                                     double travelWeighted)
{
    if (!g_enabled || !g_config.adjustedWorkersEnabled || !stationBuilding) return 0;
    if (!_finite(adjusted) || !_finite(samples) || samples <= 0.0) return 0;
    if (adjusted < 0.0) adjusted = 0.0;
    if (!_finite(travelWeighted) || travelWeighted < 0.0) travelWeighted = 0.0;
    for (int i = g_byBuilding.find(stationBuilding); i >= 0; i = g_byBuilding.next(i))
    {
        Identity* identity = &g_identities[i];
        if (!identity->used || !identity->operational || !identity->bucketOpen ||
            identity->building != stationBuilding) continue;
        identity->adjustedWorkers += adjusted;
        identity->adjSamples += samples;
        identity->travelWeighted += travelWeighted;
        return 1;
    }
    return 0; // no settled/open station for this pointer: contribution dropped
}

// Read back current-day adjusted-workers total, sample count, and avg travel time
// (mean raw +0x70 = travelWeighted/samples) for the log.
int StationHistoryQueryAdjusted(void* stationBuilding, double* adjustedTodayOut,
                                double* adjSamplesOut, double* avgP70TodayOut)
{
    if (!g_enabled || !stationBuilding) return 0;
    for (int i = g_byBuilding.find(stationBuilding); i >= 0; i = g_byBuilding.next(i))
    {
        Identity* identity = &g_identities[i];
        if (!identity->used || identity->building != stationBuilding) continue;
        if (adjustedTodayOut) *adjustedTodayOut = identity->adjustedWorkers;
        if (adjSamplesOut) *adjSamplesOut = identity->adjSamples;
        if (avgP70TodayOut)
            *avgP70TodayOut = identity->adjSamples > 0.0
                ? identity->travelWeighted / identity->adjSamples : 0.0;
        return 1;
    }
    return 0;
}

// Bus fill: credit one per-tick load-factor sample (0..1) to the open day bucket.
int StationHistoryAddBusFill(void* stationBuilding, double loadFactor)
{
    if (!g_enabled || !g_config.busFillEnabled || !stationBuilding) return 0;
    if (!_finite(loadFactor)) return 0;
    if (loadFactor < 0.0) loadFactor = 0.0;
    if (loadFactor > 1.0) loadFactor = 1.0; // count >100% as full
    for (int i = g_byBuilding.find(stationBuilding); i >= 0; i = g_byBuilding.next(i))
    {
        Identity* identity = &g_identities[i];
        if (!identity->used || !identity->operational || !identity->bucketOpen ||
            identity->building != stationBuilding) continue;
        identity->fillSum += loadFactor;
        identity->fillSamples += 1.0;
        return 1;
    }
    return 0;
}

// Read back today's avg bus fill (0..1 fraction) + sample count for the log.
int StationHistoryQueryBusFill(void* stationBuilding, double* avgFillOut, double* fillSamplesOut)
{
    if (!g_enabled || !stationBuilding) return 0;
    for (int i = g_byBuilding.find(stationBuilding); i >= 0; i = g_byBuilding.next(i))
    {
        Identity* identity = &g_identities[i];
        if (!identity->used || identity->building != stationBuilding) continue;
        if (avgFillOut)
            *avgFillOut = identity->fillSamples > 0.0 ? identity->fillSum / identity->fillSamples : 0.0;
        if (fillSamplesOut) *fillSamplesOut = identity->fillSamples;
        return 1;
    }
    return 0;
}

// Carried past: credit ONE closed bus visit's carried-through count (people who
// were aboard when the bus reached this stop and did not alight here) to the open
// day bucket. `visits` is normally 1 and is the presence-guard denominator.
int StationHistoryAddCarriedThrough(void* stationBuilding, double carried, double visits)
{
    if (!g_enabled || !g_config.carriedThroughEnabled || !stationBuilding) return 0;
    if (!_finite(carried) || !_finite(visits) || visits <= 0.0) return 0;
    if (carried < 0.0) carried = 0.0;   // caller already clamps; belt-and-braces
    for (int i = g_byBuilding.find(stationBuilding); i >= 0; i = g_byBuilding.next(i))
    {
        Identity* identity = &g_identities[i];
        if (!identity->used || !identity->operational || !identity->bucketOpen ||
            identity->building != stationBuilding) continue;
        identity->carriedSum += carried;
        identity->carriedVisits += visits;
        return 1;
    }
    return 0; // no settled/open station for this pointer: contribution dropped
}

// Read back today's carried-past total + visit count for the SERVEDFLOW log.
int StationHistoryQueryCarried(void* stationBuilding, double* carriedTodayOut,
                               double* carriedVisitsOut)
{
    if (!g_enabled || !stationBuilding) return 0;
    for (int i = g_byBuilding.find(stationBuilding); i >= 0; i = g_byBuilding.next(i))
    {
        Identity* identity = &g_identities[i];
        if (!identity->used || identity->building != stationBuilding) continue;
        if (carriedTodayOut) *carriedTodayOut = identity->carriedSum;
        if (carriedVisitsOut) *carriedVisitsOut = identity->carriedVisits;
        return 1;
    }
    return 0;
}

// Read back current-day served/alight totals + identity for the SERVEDFLOW log.
int StationHistoryQueryServedFlow(void* stationBuilding, char* nameOut, int nameCap,
                                  int* serialOut, double* servedTodayOut, double* alightTodayOut)
{
    if (!g_enabled || !stationBuilding) return 0;
    for (int i = g_byBuilding.find(stationBuilding); i >= 0; i = g_byBuilding.next(i))
    {
        Identity* identity = &g_identities[i];
        if (!identity->used || identity->building != stationBuilding) continue;
        if (nameOut && nameCap > 0)
            strncpy_s(nameOut, (size_t)nameCap, identity->definition, _TRUNCATE);
        if (serialOut) *serialOut = identity->serializationIndex;
        if (servedTodayOut) *servedTodayOut = identity->flowAccum[STATION_FLOW_SERVED];
        if (alightTodayOut) *alightTodayOut = identity->flowAccum[STATION_FLOW_ALIGHT];
        return 1;
    }
    return 0;
}

void StationHistoryReporterPump(void)
{
    if (!g_enabled) return;
    ReporterAdoptContext();
    PumpArchiveSeed();
    PumpIdentityEvents();
    WriteClosedRows(STORAGE_HISTORY_LINES_PER_PUMP);
}

int StationHistoryCopyRecent(int index, StationRecentBuilding* out)
{
    if (!g_enabled || !out || index < 0 || index >= STORAGE_MAX_BUILDINGS) return 0;
    LiveAssociation association = {};
    bool stable = false, listed = false;
    for (int attempt = 0; attempt < 64 && !stable; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&g_liveSequence, 0, 0);
        if (before & 1) { YieldProcessor(); continue; }
        listed = index < g_liveCount;
        if (listed) association = g_live[index];
        MemoryBarrier();
        stable = before == InterlockedCompareExchange(&g_liveSequence, 0, 0);
    }
    if (!stable) return -1;
    if (!listed) return 0;
    memset(out, 0, sizeof(*out));
    out->building = association.building;
    out->loadState = association.loadState;
    out->logicalId = association.logicalId;
    out->generation = association.generation;
    for (int attempt = 0; attempt < 64; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&g_renderSequence, 0, 0);
        if (before & 1) { YieldProcessor(); continue; }
        const StorageRenderBuilding* source = FindRenderBuilding(
            association.loadState, association.logicalId, association.generation);
        if (source)
        {
            // Read while it may be written: every count is held to its bounds first.
            int served = -1, gaveUp = -1, fill = -1, count = source->dayCount, resources = source->resourceCount;
            int waiting[STATION_CATEGORY_COUNT];
            for (int& index : waiting) index = -1;
            if (count < 0) count = 0;
            if (count > STORAGE_RENDER_DAYS) count = STORAGE_RENDER_DAYS;
            if (resources > STORAGE_MAX_TOTAL_ENTRIES) resources = STORAGE_MAX_TOTAL_ENTRIES;
            for (int i = 0; i < resources; ++i)
            {
                const char* name = source->resources[i].name;
                if (!strncmp(name, STATION_FLOW_NAME_SERVED, STORAGE_RESOURCE_NAME_CAPACITY)) served = i;
                else if (!strncmp(name, STATION_FLOW_NAME_GAVEUP, STORAGE_RESOURCE_NAME_CAPACITY)) gaveUp = i;
                else if (!strncmp(name, STATION_FLOW_NAME_FILL, STORAGE_RESOURCE_NAME_CAPACITY)) fill = i;
                else for (int c = 0; c < STATION_CATEGORY_COUNT; ++c)
                    if (!strncmp(name, kStationCategoryNames[c], STORAGE_RESOURCE_NAME_CAPACITY)) waiting[c] = i;
            }
            memcpy(out->displayId, source->displayId, sizeof(out->displayId));
            memcpy(out->definition, source->definition, sizeof(out->definition));
            out->dayCount = count < STATION_RECENT_DAYS ? count : STATION_RECENT_DAYS;
            for (int i = 0; i < out->dayCount; ++i)
            {
                const StorageRenderDay* day = &source->days[count - out->dayCount + i];
                StationRecentDay* target = &out->days[i];
                target->year = day->year;
                target->day = day->day;
                target->served = served >= 0 && day->values[served].present ? (float)day->values[served].quantity : -1.0f;
                target->gaveUp = gaveUp >= 0 && day->values[gaveUp].present ? (float)day->values[gaveUp].quantity : -1.0f;
                target->busFillPct = fill >= 0 && day->values[fill].present ? (float)day->values[fill].quantity : -1.0f;
                target->waiting = 0.0f;
                for (int lane : waiting)
                {
                    if (lane < 0 || !day->values[lane].present) { target->waiting = -1.0f; break; }
                    target->waiting += (float)day->values[lane].quantity;
                }
            }
        }
        MemoryBarrier();
        if (before != InterlockedCompareExchange(&g_renderSequence, 0, 0)) continue;
        out->displayId[sizeof(out->displayId) - 1] = 0;
        out->definition[sizeof(out->definition) - 1] = 0;
        return source ? 1 : 2;
    }
    return -1;
}

bool StationHistoryCopyBuildingForPointer(void* building, StorageRenderBuilding* out)
{
    if (!g_enabled || !building || !out) return false;
    LiveAssociation association = {};
    bool associated = false;
    for (int attempt = 0; attempt < 4 && !associated; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&g_liveSequence, 0, 0);
        if (before & 1) continue;
        int slot = g_liveIndex.find(building);
        if (slot >= 0 && slot < STORAGE_MAX_BUILDINGS && slot < g_liveCount)
        {
            association = g_live[slot];
            associated = association.building == building;
        }
        MemoryBarrier();
        LONG after = InterlockedCompareExchange(&g_liveSequence, 0, 0);
        if (before != after || (after & 1)) associated = false;
    }
    if (!associated) return false;
    for (int attempt = 0; attempt < 4; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&g_renderSequence, 0, 0);
        if (before & 1) continue;
        const StorageRenderBuilding* source = FindRenderBuilding(
            association.loadState, association.logicalId, association.generation);
        if (source)
        {
            memcpy(out, source, sizeof(*out));
            out->building = building;
        }
        MemoryBarrier();
        LONG after = InterlockedCompareExchange(&g_renderSequence, 0, 0);
        if (before == after && !(after & 1)) return source != NULL;
    }
    return false;
}

bool StationHistoryProbeCounts(void* buildingPointer, int* total,
                               int counts[STATION_CATEGORY_COUNT], int* overCap)
{
    if (!g_enabled || !buildingPointer || !total || !counts) return false;
    // Lenient live classification for validation: skips unreadable persons so a
    // torn record does not blank the diagnostic.
    return ScanWaiting((unsigned char*)buildingPointer, counts, total, overCap, true, NULL);
}

void StationHistoryGetDayHealth(StorageDayHealth* out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    // Counters are read independently, so the set can skew by one bucket close
    // against a concurrent sim tick. Judge the days_closed invariant on a settled
    // log line rather than a single racing read.
    out->daysClosed = (unsigned long long)InterlockedCompareExchange64(&g_daysClosed, 0, 0);
    out->daysComplete = (unsigned long long)InterlockedCompareExchange64(&g_daysComplete, 0, 0);
    out->daysRejected = (unsigned long long)InterlockedCompareExchange64(&g_daysRejected, 0, 0);
    out->rejectedNoWeight =
        (unsigned long long)InterlockedCompareExchange64(&g_rejectedNoWeight, 0, 0);
    out->rejectedInvalidSamples =
        (unsigned long long)InterlockedCompareExchange64(&g_rejectedInvalidSamples, 0, 0);
    out->rejectedScanGap =
        (unsigned long long)InterlockedCompareExchange64(&g_rejectedScanGap, 0, 0);
    out->rejectedResourceMath =
        (unsigned long long)InterlockedCompareExchange64(&g_rejectedResourceMath, 0, 0);
    out->rejectedResourceGap =
        (unsigned long long)InterlockedCompareExchange64(&g_rejectedResourceGap, 0, 0);
    out->invalidSamples = (unsigned long long)InterlockedCompareExchange64(&g_invalidSamples, 0, 0);
    out->overflows = (unsigned long long)InterlockedCompareExchange64(&g_overflows, 0, 0);
    out->droppedRows = (unsigned long long)InterlockedCompareExchange64(&g_droppedRows, 0, 0);
    out->ioErrors = (unsigned long long)InterlockedCompareExchange64(&g_ioErrors, 0, 0);
    out->archiveHealthy = InterlockedCompareExchange(&g_archiveHealthy, 0, 0);
}

bool StationHistorySelfTest(void)
{
    if (!HistoryPersistenceProjectionSelfTest()) return false;
    volatile double firstValue = 10.0, firstWeight = 1.0, secondValue = 40.0, secondWeight = 3.0;
    const double weighted = (firstValue * firstWeight + secondValue * secondWeight) /
                            (firstWeight + secondWeight);
    if (weighted != 32.5 || weighted == 25.0 || weighted == 50.0) return false;
    if (StorageSignature("warehouse") != 0xB0A7E528866627EFULL) return false;
    const char* good = "{\"schema\":1,\"kind\":\"station\",\"epoch\":\"E1\",\"y\":1,\"d\":2,"
        "\"id\":\"T0001\",\"gen\":1,\"def\":\"warehouse\",\"stock\":{\"coal\":10},"
        "\"capacity\":{\"coal\":20},\"unit\":{\"coal\":1},\"samples\":2,\"weight\":4,"
        "\"complete_scan_weight\":4,\"invalid_samples\":0,\"complete\":true,\"partial\":false}";
    const char* duplicate = "{\"schema\":1,\"kind\":\"station\",\"epoch\":\"E1\",\"y\":1,\"d\":2,"
        "\"id\":\"T0001\",\"gen\":1,\"def\":\"warehouse\",\"stock\":{\"coal\":10,\"coal\":11},"
        "\"capacity\":{\"coal\":20,\"coal\":20},\"unit\":{\"coal\":1,\"coal\":1},\"samples\":2,"
        "\"weight\":4,\"complete_scan_weight\":4,\"invalid_samples\":0,\"complete\":true,\"partial\":false}";
    const char* unequal = "{\"schema\":1,\"kind\":\"station\",\"epoch\":\"E1\",\"y\":1,\"d\":2,"
        "\"id\":\"T0001\",\"gen\":1,\"def\":\"warehouse\",\"stock\":{\"coal\":10},"
        "\"capacity\":{\"iron\":20},\"unit\":{\"coal\":1},\"samples\":2,\"weight\":4,"
        "\"complete_scan_weight\":4,\"invalid_samples\":0,\"complete\":true,\"partial\":false}";
    const char* badUnit = "{\"schema\":1,\"kind\":\"station\",\"epoch\":\"E1\",\"y\":1,\"d\":2,"
        "\"id\":\"T0001\",\"gen\":1,\"def\":\"warehouse\",\"stock\":{\"coal\":10},"
        "\"capacity\":{\"coal\":20},\"unit\":{\"coal\":0},\"samples\":2,\"weight\":4,"
        "\"complete_scan_weight\":4,\"invalid_samples\":0,\"complete\":true,\"partial\":false}";
    const char* empty = "{\"schema\":1,\"kind\":\"station\",\"epoch\":\"E1\",\"y\":1,\"d\":2,"
        "\"id\":\"T0001\",\"gen\":1,\"def\":\"warehouse\",\"stock\":{},\"capacity\":{},\"unit\":{},"
        "\"samples\":2,\"weight\":4,\"complete_scan_weight\":4,\"invalid_samples\":0,"
        "\"complete\":true,\"partial\":false}";
    const char* partial = "{\"schema\":1,\"kind\":\"station\",\"epoch\":\"E2\",\"y\":1,\"d\":3,"
        "\"id\":\"T0001\",\"gen\":1,\"def\":\"warehouse\",\"stock\":{\"coal\":2},"
        "\"capacity\":{\"coal\":10},\"unit\":{\"coal\":1},\"samples\":2,\"weight\":2,"
        "\"complete_scan_weight\":2,\"invalid_samples\":0,\"complete\":false,\"partial\":true}";
    const char* golden = "{\"schema\":1,\"kind\":\"station\",\"epoch\":\"E1\",\"y\":1,\"d\":2,"
        "\"id\":\"T0001\",\"gen\":1,\"def\":\"warehouse\",\"stock\":{\"coal\":10},"
        "\"capacity\":{\"coal\":20},\"unit\":{\"coal\":1},\"samples\":2,\"weight\":4,"
        "\"complete_scan_weight\":4,\"invalid_samples\":0,\"complete\":true,\"partial\":false}\r\n";
    ClosedRow goldenRow = {};
    goldenRow.logicalId = goldenRow.generation = goldenRow.year = 1;
    goldenRow.day = 2;
    goldenRow.samples = 2;
    goldenRow.complete = 1;
    goldenRow.resourceCount = 1;
    goldenRow.weight = goldenRow.completeScanWeight = 4.0;
    strcpy_s(goldenRow.epoch, sizeof(goldenRow.epoch), "E1");
    strcpy_s(goldenRow.definition, sizeof(goldenRow.definition), "warehouse");
    strcpy_s(goldenRow.resources[0].name, sizeof(goldenRow.resources[0].name), "coal");
    goldenRow.resources[0].quantity = 10.0;
    goldenRow.resources[0].capacity = 20.0;
    goldenRow.resources[0].unitKind = STORAGE_UNIT_MASS;
    char formatted[1024] = {};
    size_t formattedLength = 0;
    SidecarHeader header = {};
    header.version = header.count = 1;
    header.nextLogicalId = 2;
    PersistedIdentity persisted = {};
    persisted.logicalId = 1;
    persisted.generation = 3;
    persisted.serializationIndex = 58;
    persisted.quantizedX = 400;
    persisted.quantizedZ = -20;
    persisted.signature = StorageSignature("warehouse");
    strcpy_s(persisted.definition, sizeof(persisted.definition), "warehouse");
    ClosedRow parsed;
    ClosedRow orderedRow = {};
    StorageRenderDay orderedDay = {};
    orderedRow.year = orderedDay.year = 1983;
    orderedRow.day = 12;
    orderedDay.day = 13;
    strcpy_s(orderedRow.epoch, sizeof(orderedRow.epoch), "E2");
    strcpy_s(orderedDay.epoch, sizeof(orderedDay.epoch), "E1");
    double result = 0.0;
    HistoryPersistenceLane lane = StationPersistenceLane();
    return HistoryPersistenceFormatSchema1Row(&lane, &goldenRow, formatted,
                                               sizeof(formatted), &formattedLength) &&
        formattedLength == strlen(golden) && memcmp(formatted, golden, formattedLength) == 0 &&
        HistoryPersistenceSidecarChecksum(&header, &persisted) == 0x6CF56980EB956A86ULL &&
        HistoryPersistenceParseSchema1Row(&lane, good, strlen(good), &parsed) &&
        parsed.resourceCount == 1 &&
        parsed.resources[0].quantity == 10.0 && parsed.resources[0].capacity == 20.0 &&
        !ParseArchiveRow(duplicate, strlen(duplicate), &parsed) &&
        !ParseArchiveRow(unequal, strlen(unequal), &parsed) &&
        !ParseArchiveRow(badUnit, strlen(badUnit), &parsed) &&
        ParseArchiveRow(empty, strlen(empty), &parsed) && parsed.resourceCount == 0 &&
        ParseArchiveRow(partial, strlen(partial), &parsed) && parsed.complete && parsed.partial &&
        CompareRowToRenderDay(&orderedRow, &orderedDay) < 0 &&
        !AddProduct(0.0, DBL_MAX, 2.0, &result) &&
        !DivideFinite(1.0, 0.0, &result);
}
