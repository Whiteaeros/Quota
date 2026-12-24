// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

#include "storage_history.h"
#include "history_persistence.h"
#include "tsm_abi.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "history_reporter.h"
#include "stats_history_index.h"
#include "stats_sample_range.h"
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

namespace
{
static const unsigned kStorageStride = 0xE0;
static const unsigned kEntryStride = 0x10;
static const int kStorageTypeCount = 20;

struct ResourceSample
{
    void* descriptor;
    unsigned long long key;
    int unitKind;
    double quantity;
    double capacity;
    char name[STORAGE_RESOURCE_NAME_CAPACITY];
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
    int resourceCount;
    char definition[STORAGE_DEFINITION_CAPACITY];
    ResourceSample resources[STORAGE_MAX_TOTAL_ENTRIES];
};

struct BucketResource
{
    unsigned long long key;
    int unitKind;
    double weightedQuantity;
    double weightedCapacity;
    double presentWeight;
    unsigned presentIntervals;
    char name[STORAGE_RESOURCE_NAME_CAPACITY];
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
    int mapped;
    unsigned char bucketSlots[STORAGE_MAX_TOTAL_ENTRIES]; // indices of held resources in this day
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
    BucketResource resources[STORAGE_MAX_TOTAL_ENTRIES];
    StatsHistoryIndex<STORAGE_MAX_TOTAL_ENTRIES> resourceIndex;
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
static StorageHistoryConfig g_config;
static StorageDispatchContext g_dispatch;
static int g_dispatchOpen;
static int g_dispatchCount;
static int g_overflowLogged;
// The final slot is scratch: even at capacity we must still observe husks.
static BuildingSample g_dispatchSamples[STORAGE_MAX_SAMPLES + 1];
static Identity g_identities[STORAGE_MAX_BUILDINGS];
static StatsHistoryIndex<STORAGE_MAX_BUILDINGS,
    StatsTrackedIndex<STORAGE_MAX_BUILDINGS, STATS_TRACK_STORAGE>> g_byAddress;
static StatsHistoryIndex<STORAGE_MAX_BUILDINGS> g_byPosition;
static StatsIndex<STORAGE_MAX_BUILDINGS> g_publishedIndex;
static int g_identityCount; // used slots form a prefix; eviction reuses one in place
static bool g_noReclaimable;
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
static StatsIndex<STORAGE_MAX_BUILDINGS> g_renderIndex;
static volatile LONG g_liveSequence;
static int g_liveCount;
static LiveAssociation g_live[STORAGE_MAX_BUILDINGS];
static ContextRequest g_contextRequest;
static IdentitySeed g_identitySeed;
static long long g_nextContextRequest;
static long long g_adoptedIdentityRequest;
static int g_enabled;
static int g_identityReady;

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
static_assert(sizeof(ResourceSample) == 104, "storage sample entry layout changed");
static_assert(sizeof(BuildingSample) == 13624, "storage building sample layout changed");
static_assert(sizeof(BucketResource) == 112, "storage bucket entry layout changed");
static_assert(sizeof(ClosedResource) == 104, "storage closed entry layout changed");
static_assert(sizeof(StorageRenderResource) == 80, "render descriptor layout changed");
static_assert(sizeof(StorageRenderValue) == 24, "render value layout changed");
static_assert(sizeof(PersistedIdentity) == 288, "persisted identity layout changed");
static_assert(sizeof(SidecarHeader) == 32, "storage sidecar header layout changed");
static_assert(sizeof(IdentityEvent) == 384, "storage identity-event layout changed");
static_assert(sizeof(ClosedRow) == 13800, "storage closed-row layout changed");
static_assert(sizeof(StorageRenderDay) == 3152, "storage render-day layout changed");
static_assert(sizeof(StorageSpanValue) == 24, "storage span value layout changed");
static_assert(sizeof(StorageSpanBucket) == 3096, "storage span bucket layout changed");
static_assert(sizeof(StorageRenderBuilding) == 509520, "storage render-building layout changed");
static_assert(sizeof(((ReporterState*)0)->archive.line) == STORAGE_LINE_CAPACITY, "parser line capacity changed");
static_assert(sizeof(((ReporterState*)0)->archive.files) == STORAGE_HISTORY_FILE_CAPACITY * MAX_PATH,
               "parser file capacity changed");
// What one tracked building costs, allocated only when a building needs it:
//
//  - WHERE IT GOES. 96 buckets x 128 resource slots x 24 B = 297 KB, plus the
//    202 KB tail of 64 days. The 24 B is two doubles and a count. The STATION lane reuses this
//    exact type. At the 256-building cap that is 125 MB per lane, which is why the
//    snapshot holds pointers: a republic with 17 warehouses pays for 17.
//
//  - WHY NOT SMALLER. Narrowing the stored doubles to floats was tried and
//    REVERTED: it is sound on resolution and wrong on rendered text, because the
//    panel prints %.1f and a value within one float ULP of an x.x5 boundary tips
//    the other way. Measured 2,848 changed strings over 200,563 pairs. Totals are
//    worse than levels for this, since they accumulate up to a bucket-width of
//    days before anything divides them.
//
//  - WHY NOT FEWER FRAMES. See STORAGE_RENDER_SPAN_FRAMES: 64 frames buy the same
//    resolution as 96 today and lose it 43 in-game days from now.
//
// If a change needs more than this, it needs a different design, not a bigger number.
static_assert(sizeof(StorageRenderBuilding) < 512 * 1024, "render building exceeds fixed budget");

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
    static const unsigned char prefix[] = {'S','T','O','R','A','G','E',0,'V','1',0};
    unsigned long long hash = HashBytes(1469598103934665603ULL, prefix, sizeof(prefix));
    hash = HashBytes(hash, definition, strlen(definition));
    const unsigned char zero = 0;
    return HashBytes(hash, &zero, 1);
}

static bool ValidateStorageIdentity(const HistoryPersistenceIdentity* identity, void*)
{
    return identity->signature == StorageSignature(identity->definition);
}

static HistoryPersistenceLane StoragePersistenceLane(void)
{
    HistoryPersistenceLane lane = {};
    lane.baseDir = g_host ? g_host->baseDir : NULL;
    lane.directory = "storage";
    lane.kind = "storage";
    lane.idPrefix = "S";
    lane.lineagePrefix = "__storage_lineage_";
    lane.lineageMagic = "STORLINE1\n";
    lane.ownerMagic = "STOROWNER1\n";
    lane.identityMagic = "STORID1";
    lane.minimumUnitKind = STORAGE_UNIT_MASS;
    lane.maximumUnitKind = STORAGE_UNIT_COUNT;
    lane.validateIdentity = ValidateStorageIdentity;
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

static bool VectorCount(unsigned char* begin, unsigned char* end, unsigned char* capacity,
                        size_t stride, int maximum, int* count)
{
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end, c = (ULONG_PTR)capacity;
    if (!begin && !end && !capacity) { *count = 0; return true; }
    if (!begin || !end || !capacity || b < a || c < b ||
        (a & (sizeof(void*) - 1)) != 0 || (b & (sizeof(void*) - 1)) != 0 ||
        (c & (sizeof(void*) - 1)) != 0) return false;
    ULONG_PTR bytes = b - a;
    if (bytes % stride != 0 || bytes / stride > (ULONG_PTR)maximum) return false;
    if (bytes && !StatsSampleRange(begin, (size_t)bytes)) return false;
    *count = (int)(bytes / stride);
    return true;
}

static __declspec(noinline) int ReadResourceIndex(unsigned char* resource)
{
    if (!g_config.exeBase || !g_config.resourceVectorRva || !g_config.resourceStride ||
        !StatsSampleRange(g_config.exeBase + g_config.resourceVectorRva, sizeof(void*) * 2)) return -1;
    unsigned char* begin = *(unsigned char**)(g_config.exeBase + g_config.resourceVectorRva);
    unsigned char* end = *(unsigned char**)(g_config.exeBase + g_config.resourceVectorRva + sizeof(void*));
    ULONG_PTR p = (ULONG_PTR)resource, a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
    if (!begin || !end || b < a || p < a || p >= b || b - a > 64ULL * 1024 * 1024 ||
        (b - a) % g_config.resourceStride != 0 ||
        (a & (sizeof(void*) - 1)) != 0 || (b & (sizeof(void*) - 1)) != 0) return -1;
    ULONG_PTR delta = p - a;
    if (delta % g_config.resourceStride != 0 || !StatsSampleRange(resource, g_config.resourceStride)) return -1;
    return (int)(delta / g_config.resourceStride);
}

static __declspec(noinline) int ResourceIndex(unsigned char* resource)
{
    __try { return ReadResourceIndex(resource); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

static int UnitKind(unsigned char* resource, int resourceIndex)
{
    if (!StatsSampleRange(resource + 0x44, sizeof(int))) return STORAGE_UNIT_UNKNOWN;
    int nativeUnit = *(int*)(resource + 0x44);
    if (nativeUnit == -1 || nativeUnit == -3 || nativeUnit == -4) return STORAGE_UNIT_COUNT;
    if (nativeUnit == -2) return STORAGE_UNIT_ELECTRIC;
    if (nativeUnit == -5) return STORAGE_UNIT_HEAT;
    // Name is used only after proving this exact descriptor is a base-vector member.
    if (resource == g_config.nativeWater || resource == g_config.nativeUsageWater)
        return STORAGE_UNIT_VOLUME;
    // Utility records are excluded. Base-vector identity is required before ordinary tonnes are assumed.
    return resourceIndex >= 0 ? STORAGE_UNIT_MASS : STORAGE_UNIT_UNKNOWN;
}

static __declspec(noinline) bool ReadIdentity(void* buildingPointer, void* typeDescriptorPointer, BuildingSample* sample)
{
    memset(sample, 0, offsetof(BuildingSample, resources));
    unsigned char* building = (unsigned char*)buildingPointer;
    unsigned char* typeDesc = (unsigned char*)typeDescriptorPointer;
    sample->building = buildingPointer;
    if (!building || !typeDesc ||
        !StatsSampleRange(building + g_config.buildingTypeDescOffset, sizeof(void*)) ||
        *(void**)(building + g_config.buildingTypeDescOffset) != typeDesc ||
        !StatsSampleRange(typeDesc + g_config.typeDescTypeOffset, sizeof(int)) ||
        *(int*)(typeDesc + g_config.typeDescTypeOffset) != 5 ||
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
    char serialized[STORAGE_DEFINITION_CAPACITY];
    unsigned char* serializedSource = building + g_config.buildingDefinitionOffset;
    if (!ReadInlineName(typeDesc + g_config.typeDescNameOffset, sample->definition,
                        sizeof(sample->definition)) ||
        !StatsSampleRange(serializedSource, sizeof(serialized)) ||
        (serializedSource[0] &&
         (!ReadInlineName(serializedSource, serialized, sizeof(serialized)) ||
          strcmp(sample->definition, serialized) != 0))) return false;
    sample->serializationIndex = *(int*)(building + g_config.serializationIndexOffset);
    if (!Quantize(x, &sample->quantizedX) || !Quantize(z, &sample->quantizedZ)) return false;
    sample->signature = StorageSignature(sample->definition);
    sample->lifecycle = demolished ? 2 : (sample->completion >= 0.9999f ? 1 : 0);
    sample->operational = sample->lifecycle == 1;
    sample->validIdentity = 1;
    return true;
}

static __declspec(noinline) bool ReadStock(unsigned char* building, BuildingSample* sample)
{
    unsigned char* triple = building + g_config.storageVectorOffset;
    if (!StatsSampleRange(triple, sizeof(void*) * 3)) return false;
    unsigned char* records = *(unsigned char**)triple;
    unsigned char* recordsEnd = *(unsigned char**)(triple + sizeof(void*));
    unsigned char* recordsCapacity = *(unsigned char**)(triple + sizeof(void*) * 2);
    int recordCount = 0;
    if (!VectorCount(records, recordsEnd, recordsCapacity, kStorageStride,
                     STORAGE_MAX_RECORDS, &recordCount)) return false;
    // Reset just the scratch keys, not every resource in the sample. These
    // belong to this simulation-thread walk; no descriptor survives the tick.
    StatsIndex<STORAGE_MAX_TOTAL_ENTRIES> descriptors, names;
    descriptors.clear();
    names.clear();
    bool zeroNameKey = false;
    int totalEntries = 0;
    for (int recordIndex = 0; recordIndex < recordCount; ++recordIndex)
    {
        unsigned char* record = records + recordIndex * kStorageStride;
        if (!StatsSampleRange(record, kStorageStride)) return false;
        int storageType = *(int*)(record + 0x90);
        if (storageType < 0 || storageType >= kStorageTypeCount) return false;
        unsigned char* entries = *(unsigned char**)record;
        unsigned char* entriesEnd = *(unsigned char**)(record + sizeof(void*));
        unsigned char* entriesCapacity = *(unsigned char**)(record + sizeof(void*) * 2);
        int entryCount = 0;
        if (!VectorCount(entries, entriesEnd, entriesCapacity, kEntryStride,
                         STORAGE_MAX_ENTRIES_PER_RECORD, &entryCount) ||
            totalEntries + entryCount > STORAGE_MAX_TOTAL_ENTRIES) return false;
        totalEntries += entryCount;
        bool special = storageType == 9 || storageType == 14 || storageType == 15 || storageType == 16;
        unsigned char* allocations = *(unsigned char**)(record + 0x18);
        unsigned char* allocationsEnd = *(unsigned char**)(record + 0x20);
        unsigned char* allocationsCapacity = *(unsigned char**)(record + 0x28);
        int allocationCount = 0;
        if (!special && (!VectorCount(allocations, allocationsEnd, allocationsCapacity, kEntryStride,
                                     STORAGE_MAX_ENTRIES_PER_RECORD, &allocationCount) ||
                         allocationCount != entryCount)) return false;
        double rawCapacity = *(float*)(record + 0x8C);
        if (!special && !FiniteNonnegative(rawCapacity)) return false;
        for (int entryIndex = 0; entryIndex < entryCount; ++entryIndex)
        {
            unsigned char* entry = entries + entryIndex * kEntryStride;
            unsigned char* resource = *(unsigned char**)entry;
            double currentQuantity = *(float*)(entry + 0x08);
            if (sample->resourceCount >= STORAGE_MAX_TOTAL_ENTRIES) return false;
            ResourceSample* value = &sample->resources[sample->resourceCount];
            if (!ReadInlineName(resource, value->name, sizeof(value->name)) ||
                !StatsSampleRange(resource + 0x44, sizeof(int)) || !FiniteNonnegative(currentQuantity)) return false;
            if (special) continue;
            if (!StatsSampleRange(resource + 0xCC + storageType * 0x20, sizeof(float))) return false;
            int resourceIndex = ResourceIndex(resource);
            value->unitKind = UnitKind(resource, resourceIndex);
            if (value->unitKind == STORAGE_UNIT_UNKNOWN) return false;
            value->descriptor = resource;
            value->key = NameKey(value->name);
            value->quantity = currentQuantity;
            double coefficient = *(float*)(resource + 0xCC + storageType * 0x20);
            double share = *(float*)(allocations + entryIndex * kEntryStride + 0x08);
            double enabled = *(float*)(allocations + entryIndex * kEntryStride + 0x0C);
            if (!FiniteNonnegative(value->quantity) || !FiniteNonnegative(coefficient) ||
                !FiniteNonnegative(share) || !FiniteNonnegative(enabled)) return false;
            value->capacity = rawCapacity * coefficient;
            if (enabled > 0.5) value->capacity *= share;
            if (!FiniteNonnegative(value->capacity)) return false;
            // Duplicate names necessarily have equal keys; equal keys were
            // already rejected even for different names. Zero is reserved.
            if (descriptors.find(resource) >= 0 ||
                (value->key ? names.findKey(value->key) >= 0 : zeroNameKey)) return false;
            descriptors.put(resource, sample->resourceCount);
            if (value->key) names.putKey(value->key, sample->resourceCount);
            else zeroNameKey = true;
            ++sample->resourceCount;
        }
    }
    return true;
}

// Keep game loads in callees: Clang's optimized Windows SEH must cover a
// call site, not just an ordinary load it can move across the guard. Once
// identity is known a stock fault spoils the interval, not the association.
static __declspec(noinline) bool ReadSample(void* building, void* type, BuildingSample* sample)
{
    __try { if (!ReadIdentity(building, type, sample)) return false; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    __try { sample->scanComplete = !sample->operational || ReadStock((unsigned char*)building, sample); }
    __except (EXCEPTION_EXECUTE_HANDLER) { sample->scanComplete = 0; }
    return true;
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
    g_host->log("stats storage: a warehouse is not being tracked (limit %d, or its identity is "
                "ambiguous); the warehouses already tracked are unaffected",
                STORAGE_MAX_BUILDINGS);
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
    identity->resourceIndex.clear();
    identity->mapped = 0; // resource slots are initialized as claimed
}

// Diagnostic day accounting. Increment-only, never read by collection logic.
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
    // Non-exclusive on purpose: report every predicate that failed, not just the
    // first. See StorageDayHealth in storage_history.h.
    if (!weightOk) InterlockedIncrement64(&g_rejectedNoWeight);
    if (!samplesOk) InterlockedIncrement64(&g_rejectedInvalidSamples);
    if (!intervalsOk) InterlockedIncrement64(&g_rejectedScanGap);
    if (!resourceMathOk) InterlockedIncrement64(&g_rejectedResourceMath);
    if (!resourceIntervalsOk) InterlockedIncrement64(&g_rejectedResourceGap);
}

static void CloseBucket(Identity* identity, int forcePartial)
{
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
    for (int i = 0; i < row.resourceCount; ++i)
    {
        BucketResource* source = &identity->resources[i];
        ClosedResource* destination = &row.resources[i];
        destination->key = source->key;
        destination->unitKind = source->unitKind;
        destination->presentWeight = source->presentWeight;
        CopyFixed(source->name, destination->name, sizeof(destination->name));
        if (source->presentWeight > 0.0 &&
            (!DivideFinite(source->weightedQuantity, source->presentWeight, &destination->quantity) ||
             !DivideFinite(source->weightedCapacity, source->presentWeight, &destination->capacity)))
        { complete = false; resourceMathOk = false; }
        if (source->presentIntervals != identity->eligibleIntervals)
        { complete = false; resourceIntervalsOk = false; }
    }
    row.complete = complete ? 1 : 0;
    RecordDayOutcome(complete, weightOk, samplesOk, intervalsOk,
                     resourceMathOk, resourceIntervalsOk);
    PushRow(&row);
    ClearBucket(identity);
}

static void OpenBuckets(int year, int day, int partial)
{
    for (int i = 0; i < STORAGE_MAX_BUILDINGS; ++i)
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
        for (int i = 0; i < STORAGE_MAX_BUILDINGS; ++i)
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
        for (int i = 0; i < STORAGE_MAX_BUILDINGS; ++i)
            if (g_identities[i].bucketOpen) g_identities[i].partial = 1;
        g_pendingCalendarGap = 1;
        return;
    }
    if (nextOrdinal == currentOrdinal) return;
    int gap = nextOrdinal != currentOrdinal + 1 || g_pendingCalendarGap;
    for (int i = 0; i < STORAGE_MAX_BUILDINGS; ++i) CloseBucket(&g_identities[i], gap);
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
    for (int i = 0; i < STORAGE_MAX_BUILDINGS; ++i)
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

// The identity `sample` belongs to. With `claim`, an unknown building is given a
// free or reclaimed slot; NULL then means this one building goes untracked.
static Identity* FindIdentity(const BuildingSample* sample, bool claim, int* replacedLogicalId)
{
    if (replacedLogicalId) *replacedLogicalId = 0;
    Identity* exact = NULL;
    Identity* structural = NULL;
    int exactCount = 0, structuralCount = 0;
    for (int i = g_byPosition.findPosition(sample->quantizedX, sample->quantizedZ);
         i >= 0; i = g_byPosition.next(i))
    {
        Identity* identity = &g_identities[i];
        if (identity->serializationIndex == sample->serializationIndex &&
            identity->quantizedX == sample->quantizedX && identity->quantizedZ == sample->quantizedZ &&
            identity->signature == sample->signature)
        {
            exact = identity;
            ++exactCount;
        }
        if (identity->quantizedX == sample->quantizedX &&
            identity->quantizedZ == sample->quantizedZ && identity->signature == sample->signature)
        {
            structural = identity;
            ++structuralCount;
        }
    }
    if (exactCount == 1) return exact;
    if (exactCount > 1 || structuralCount > 1) return NULL;
    if (structuralCount == 1) return structural;
    int pointer = g_byAddress.find(sample->building);
    if (pointer >= 0) return g_byAddress.next(pointer) < 0 ? &g_identities[pointer] : NULL;
    if (!claim || g_nextLogicalId <= 0 || g_noReclaimable ||
        g_nextLogicalId > HISTORY_PERSISTENCE_MAX_LOGICAL_ID) return NULL;
    Identity* freeSlot;
    if (g_identityCount < STORAGE_MAX_BUILDINGS) freeSlot = &g_identities[g_identityCount++];
    else
    {
        freeSlot = ReclaimableIdentity();
        if (!freeSlot) { g_noReclaimable = true; return NULL; }
        if (replacedLogicalId) *replacedLogicalId = freeSlot->logicalId;
        CloseBucket(freeSlot, 1);
        int slot = (int)(freeSlot - g_identities);
        g_byAddress.erase(freeSlot->building, slot);
        g_byPosition.erasePosition(freeSlot->quantizedX, freeSlot->quantizedZ, slot);
        memset(freeSlot, 0, sizeof(*freeSlot));
    }
    freeSlot->used = 1;
    freeSlot->logicalId = g_nextLogicalId++;
    freeSlot->generation = 1;
    freeSlot->lifecycle = -1;
    return freeSlot;
}

static void PublishLiveAssociations(void)
{
    InterlockedIncrement(&g_liveSequence);
    g_publishedIndex.clear();
    g_liveCount = 0;
    for (int i = 0; i < g_identityCount; ++i)
    {
        Identity* identity = &g_identities[i];
        if (!identity->used || !identity->operational || !identity->building ||
            identity->lastSeenTick != g_dispatch.observationTick) continue;
        if (g_publishedIndex.find(identity->building) < 0)
            g_publishedIndex.put(identity->building, g_liveCount);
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

static void ResetIdentities()
{
    g_byAddress.clear();
    g_byPosition.clear();
    g_identityCount = 0;
    memset(g_identities, 0, sizeof(g_identities));
}

static void AdoptIdentitySeed(void)
{
    if (g_adoptedIdentityRequest == g_nextContextRequest) return;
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
            ResetIdentities();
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
            for (int j = 0; j < STORAGE_MAX_BUILDINGS; ++j)
                if (g_identities[j].used && g_identities[j].logicalId == source->logicalId &&
                    g_identities[j].generation < source->generation)
                    g_identities[j].generation = source->generation;
            for (int j = 0; j < STORAGE_MAX_BUILDINGS; ++j)
                if (g_identities[j].used &&
                    (g_identities[j].logicalId == source->logicalId ||
                     (g_identities[j].serializationIndex == source->serializationIndex &&
                      g_identities[j].quantizedX == source->quantizedX &&
                      g_identities[j].quantizedZ == source->quantizedZ &&
                      g_identities[j].signature == source->signature))) duplicate = 1;
            if (duplicate) continue;
            if (g_identityCount >= STORAGE_MAX_BUILDINGS) break;
            Identity* destination = &g_identities[g_identityCount];
            destination->used = 1;
            destination->logicalId = source->logicalId;
            destination->generation = source->generation;
            destination->lastSeenTick = g_dispatch.observationTick;
            destination->serializationIndex = source->serializationIndex;
            destination->quantizedX = source->quantizedX;
            destination->quantizedZ = source->quantizedZ;
            destination->signature = source->signature;
            g_byPosition.putPosition(destination->quantizedX, destination->quantizedZ, g_identityCount++);
            destination->lifecycle = -1;
            CopyFixed(source->definition, destination->definition, sizeof(destination->definition));
        }
        if (seed.nextLogicalId > g_nextLogicalId) g_nextLogicalId = seed.nextLogicalId;
        // Reloading the same save keeps the identities already in memory. Announce any
        // the table does not have, or has at an older generation: their event was still
        // in flight when the last context closed, or the table was lost since.
        for (int j = 0; j < STORAGE_MAX_BUILDINGS; ++j)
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
    }
    int slot = (int)(identity - g_identities);
    if (!identity->signature || identity->quantizedX != sample->quantizedX ||
        identity->quantizedZ != sample->quantizedZ)
    {
        g_byPosition.erasePosition(identity->quantizedX, identity->quantizedZ, slot);
        g_byPosition.putPosition(sample->quantizedX, sample->quantizedZ, slot);
    }
    if (identity->building != sample->building)
    {
        g_byAddress.erase(identity->building, slot);
        g_byAddress.put(sample->building, slot);
    }
    identity->serializationIndex = sample->serializationIndex;
    identity->quantizedX = sample->quantizedX;
    identity->quantizedZ = sample->quantizedZ;
    identity->signature = sample->signature;
    identity->lifecycle = sample->lifecycle;
    identity->operational = sample->operational;
    identity->lastSeenTick = g_dispatch.observationTick;
    identity->missedScans = 0;
    identity->building = sample->building;
    CopyFixed(sample->definition, identity->definition, sizeof(identity->definition));
    if (identity->operational && g_dateValid && !identity->bucketOpen)
    {
        identity->bucketOpen = 1;
        identity->year = g_year;
        identity->day = g_day;
        identity->partial = 1;
    }
    if (persistenceChanged) PushIdentityEvent(identity, replacedLogicalId);
}

static BucketResource* BucketValue(Identity* identity, const ResourceSample* value)
{
    // A name can reappear under a different unit during a day. Keep both,
    // and compare the full identity even on a name-hash hit.
    unsigned long long key = value->key ? value->key : 1;
    for (int i = identity->resourceIndex.findKey(key); i >= 0; i = identity->resourceIndex.next(i))
        if (identity->resources[i].key == value->key &&
            strcmp(identity->resources[i].name, value->name) == 0 &&
            identity->resources[i].unitKind == value->unitKind) return &identity->resources[i];
    if (identity->resourceCount >= STORAGE_MAX_TOTAL_ENTRIES) return NULL;
    identity->resourceIndex.putKey(key, identity->resourceCount);
    BucketResource* result = &identity->resources[identity->resourceCount++];
    *result = {};
    result->key = value->key;
    result->unitKind = value->unitKind;
    CopyFixed(value->name, result->name, sizeof(result->name));
    return result;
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
    for (int i = 0; i < sample->resourceCount; ++i)
    {
        // Slots only append within a day. Resolve names once for each reading,
        // then reuse its mapping on held ticks, even if resource order changed.
        BucketResource* target = i < identity->mapped ? &identity->resources[identity->bucketSlots[i]]
                                                      : BucketValue(identity, &sample->resources[i]);
        if (!target)
        {
            ++identity->invalidSamples;
            InterlockedIncrement64(&g_invalidSamples);
            return;
        }
        if (i == identity->mapped)
            identity->bucketSlots[identity->mapped++] = (unsigned char)(target - identity->resources);
        if (!AddProduct(target->weightedQuantity, sample->resources[i].quantity, weight,
                        &target->weightedQuantity) ||
            !AddProduct(target->weightedCapacity, sample->resources[i].capacity, weight,
                        &target->weightedCapacity) ||
            !AddFinite(target->presentWeight, weight, &target->presentWeight))
        {
            ++identity->invalidSamples;
            InterlockedIncrement64(&g_invalidSamples);
            return;
        }
        ++target->presentIntervals;
    }
}

static bool ResolveStorageFolder(const char* folder, char* resolved, size_t capacity)
{
    HistoryPersistenceLane lane = StoragePersistenceLane();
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

// A snapshot belongs to one load state; the reporter clears it on adoption.
static unsigned long long RenderKey(int logicalId, int generation)
{
    return ((unsigned long long)(unsigned)logicalId << 32) | (unsigned)generation;
}

static StorageRenderBuilding* RenderBuilding(const ClosedRow* row)
{
    unsigned long long key = RenderKey(row->logicalId, row->generation);
    int slot = g_renderIndex.findKey(key);
    if (slot >= 0 && g_render.buildings[slot]->loadState == row->loadState) return g_render.buildings[slot];
    slot = g_render.buildingCount;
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
    if (slot == g_render.buildingCount) ++g_render.buildingCount;
    else g_renderIndex.eraseKey(RenderKey(building->logicalId, building->generation));
    g_renderIndex.putKey(key, slot);
    memset(building, 0, sizeof(*building));
    building->loadState = row->loadState;
    building->logicalId = row->logicalId;
    building->generation = row->generation;
    _snprintf_s(building->displayId, sizeof(building->displayId), _TRUNCATE, "S%04d", row->logicalId);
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
            // Fed from the day the tail just wrote, never from the row again, so
            // the two rings cannot come to hold different numbers for one day.
            // The tail's other outcome - daySlot == -2, a day older than all
            // it holds - needs no branch here: such a day is by definition not
            // after the ring's last, so the ring's ascending gate refuses it for
            // the same reason the tail did.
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
    HistoryPersistenceLane lane = StoragePersistenceLane();
    return HistoryPersistenceParseSchema1Row(&lane, line, length, row);
}

static bool LoadSidecar(const char* folder, HistoryPersistenceSidecarState* state)
{
    HistoryPersistenceLane lane = StoragePersistenceLane();
    return HistoryPersistenceLoadSidecar(&lane, folder, g_reporter.identities,
        STORAGE_MAX_BUILDINGS, &g_reporter.identityCount, &g_reporter.nextLogicalId, state);
}

static bool SaveSidecar(void)
{
    HistoryPersistenceLane lane = StoragePersistenceLane();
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
    HistoryPersistenceLane lane = StoragePersistenceLane();
    if (!HistoryPersistenceBeginArchive(&lane, g_reporter.folder, &g_reporter.archive))
        return false;
    if (g_reporter.archive.orderInferred && g_host && g_host->log)
        g_host->log("stats storage: the file times of %s are not the originals; sessions from before "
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
    HistoryPersistenceLane lane = StoragePersistenceLane();
    if (!HistoryPersistenceIsolateIdentities(&lane, g_reporter.folder, state,
                                             &g_reporter.nextLogicalId)) return false;
    if ((state == HISTORY_SIDECAR_CORRUPT || g_reporter.nextLogicalId > 1) && g_host && g_host->log)
        g_host->log("stats storage: identity table for %s is %s; earlier rows are kept on disk but "
                    "not shown, new identities start at S%04d", g_reporter.folder,
                    state == HISTORY_SIDECAR_CORRUPT ? "corrupt" : "missing",
                    g_reporter.nextLogicalId);
    return true;
}

// Appends what the collector has closed.
static void WriteClosedRows(int limit)
{
    HistoryPersistenceAppendRows(StoragePersistenceLane(), g_ring, STORAGE_RING_CAPACITY,
                                 &g_ringRead, &g_ringWrite, limit,
        [](const RingSlot& slot) { return &slot.row; },
        [](const RingSlot& slot, bool ok, const char* canonical) {
            const ClosedRow& row = slot.row;
            if (!ok)
            {
                InterlockedExchange(&g_archiveHealthy, 0);
                InterlockedIncrement64(&g_ioErrors);
                if (g_host && g_host->log)
                    g_host->log("stats storage: archive write failed for %s/%s", row.folder, row.epoch);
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

bool StorageHistoryAssociateSave(const char* sourceFolder, const char* destinationFolder,
                                  long long sourceState)
{
    if (!g_enabled || !g_host || !g_host->baseDir) return false;
    HistoryPersistenceLane lane = StoragePersistenceLane();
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

bool StorageHistoryInit(const TsmHost* host, const StorageHistoryConfig* config)
{
    if (!config) return false;
    g_config = *config;
    g_enabled = config->enabled != 0;
    if (!g_enabled) return true;
    if (!host || !host->baseDir || !config->resourceStride) return false;
    g_host = host;
    StorageHistoryReset();
    return true;
}

void StorageHistorySetNativeWaterDescriptors(void* water, void* usageWater)
{
    if (!g_enabled) return;
    if (water) g_config.nativeWater = water;
    if (usageWater) g_config.nativeUsageWater = usageWater;
}

void StorageHistoryReset(void)
{
    if (!g_enabled) return;
    memset(g_dispatchSamples, 0, sizeof(g_dispatchSamples));
    ResetIdentities();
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
    g_publishedIndex.clear();
    g_liveCount = 0;
    g_nextContextRequest = 0;
    g_adoptedIdentityRequest = 0;
    g_identityReady = 0;
}

void StorageHistoryBeginDispatch(const StorageDispatchContext* context)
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
        for (int i = 0; i < STORAGE_MAX_BUILDINGS; ++i) CloseBucket(&g_identities[i], 1);
        bool sameFolder = g_activeFolder[0] && strcmp(g_activeFolder, context->folder) == 0;
        if (!sameFolder)
        {
            ResetIdentities();
            g_nextLogicalId = 1;
        }
        else
        {
            g_byAddress.clear();
            for (int i = 0; i < STORAGE_MAX_BUILDINGS; ++i)
                if (g_identities[i].used)
                {
                    g_identities[i].lifecycle = -1;
                    g_identities[i].operational = 0;
                    g_identities[i].building = NULL;
                    g_identities[i].missedScans = 0;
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
        g_publishedIndex.clear();
        g_liveCount = 0;
        memset(g_live, 0, sizeof(g_live));
        MemoryBarrier();
        InterlockedIncrement(&g_liveSequence);
        PublishContextRequest(context->folder, context->loadState, context->year, context->day);
    }
    AdoptIdentitySeed();
    PrepareDate(context->year, context->day);
    for (int i = 0; i < g_identityCount; ++i) g_identities[i].sample = NULL;
    g_dispatchOpen = g_identityReady;
}

void StorageHistoryObserveBuilding(void* building, void* guardedTypeDescriptor, int primaryType)
{
    if (!g_enabled || !g_dispatchOpen) return;
    if (primaryType != 5)
    {
        StorageHistoryObserveBuildingTypeChange(building, primaryType);
        return;
    }
    if (!StatsSampleDue() && guardedTypeDescriptor)
    {
        int slot = g_byAddress.find(building);
        Identity* known = slot >= 0 ? &g_identities[slot] : NULL;
        if (known && known->operational && known->held.building == building &&
            known->lastSeenTick == g_dispatch.observationTick - 1 &&
            g_byAddress.next(slot) < 0)
        {
            known->sample = &known->held;
            known->lastSeenTick = g_dispatch.observationTick;
            known->missedScans = 0;
            return;
        }
    }
    BuildingSample& local = g_dispatchSamples[g_dispatchCount];
    if (!ReadSample(building, guardedTypeDescriptor, &local))
    {
        InterlockedIncrement64(&g_invalidSamples);
        // It cannot be read, but it is still there.
        for (int i = g_byAddress.find(building); i >= 0; i = g_byAddress.next(i))
            if (g_identities[i].building == building)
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
    ++g_dispatchCount;
}

void StorageHistoryObserveBuildingTypeChange(void* building, int primaryType)
{
    if (!g_enabled || !g_dispatchOpen || primaryType == 5 || !building) return;
    int i = g_byAddress.find(building);
    if (i >= 0)
    {
        Identity* identity = &g_identities[i];
        g_byAddress.erase(building, i);
        CloseBucket(identity, 1);
        ++identity->generation;
        identity->operational = 0;
        identity->lifecycle = -1;
        identity->building = NULL;
    }
}

void StorageHistoryEndDispatch(void)
{
    if (!g_enabled || !g_dispatchOpen) return;
    g_dispatchOpen = 0;
    bool validDate = g_dateValid && g_year == g_dispatch.year && g_day == g_dispatch.day;
    bool paused = _finite(g_dispatch.elapsedWeight) && g_dispatch.elapsedWeight == 0.0;
    bool validWeight = _finite(g_dispatch.elapsedWeight) && g_dispatch.elapsedWeight > 0.0;
    // The claim phase only admits operational buildings. Once no slot can
    // be reclaimed the remaining newcomers need not repeat that scan.
    g_noReclaimable = false;
    for (int i = 0; i < g_dispatchCount; ++i)
    {
        BuildingSample* sample = &g_dispatchSamples[i];
        if (!sample->validIdentity) continue;
        int replacedLogicalId = 0;
        Identity* identity = FindIdentity(sample, true, &replacedLogicalId);
        if (!identity) { RecordUntracked(); continue; }
        UpdateIdentity(identity, sample, replacedLogicalId);
        identity->mapped = 0;
        memcpy(&identity->held, sample, offsetof(BuildingSample, resources) +
               sample->resourceCount * sizeof(ResourceSample));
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
            ++identity->invalidSamples;
            InterlockedIncrement64(&g_invalidSamples);
            continue;
        }
        const BuildingSample* found = identity->sample;
        if (!found && identity->missedScans >= STORAGE_IDENTITY_STALE_TICKS)
        {
            // Gone without ever being seen demolished. Stop writing empty days for it.
            CloseBucket(identity, 1);
            identity->operational = 0;
            identity->lifecycle = -1;
            g_byAddress.erase(identity->building, i);
            identity->building = NULL;
            continue;
        }
        AddInterval(identity, found, g_dispatch.elapsedWeight);
    }
    PublishLiveAssociations();
}

void StorageHistoryAbortDispatch(void)
{
    if (!g_enabled || !g_dispatchOpen) return;
    g_dispatch.elapsedWeight = NAN;
    StorageHistoryEndDispatch();
}

void StorageHistoryReporterPump(void)
{
    if (!g_enabled) return;
    ReporterAdoptContext();
    PumpArchiveSeed();
    PumpIdentityEvents();
    WriteClosedRows(STORAGE_HISTORY_LINES_PER_PUMP);
}

bool StorageHistoryCopyBuildingForPointer(void* building, StorageRenderBuilding* out)
{
    if (!g_enabled || !building || !out) return false;
    LiveAssociation association = {};
    bool associated = false;
    for (int attempt = 0; attempt < 4 && !associated; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&g_liveSequence, 0, 0);
        if (before & 1) continue;
        int i = g_publishedIndex.find(building);
        if (i >= 0 && i < g_liveCount && g_live[i].building == building)
        {
            association = g_live[i];
            associated = true;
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
        int i = g_renderIndex.findKey(RenderKey(association.logicalId, association.generation));
        const StorageRenderBuilding* source = i >= 0 && i < g_render.buildingCount ? g_render.buildings[i] : NULL;
        bool found = source && source->loadState == association.loadState &&
            source->logicalId == association.logicalId && source->generation == association.generation;
        if (found)
        {
            memcpy(out, source, sizeof(*out));
            out->building = building;
        }
        MemoryBarrier();
        LONG after = InterlockedCompareExchange(&g_renderSequence, 0, 0);
        if (before == after && !(after & 1)) return found;
    }
    return false;
}

void StorageHistoryGetTrackedCounts(int* live, int* published)
{
    // Both are plain int counters written under their own sequence locks; this is a
    // diagnostic read, so a torn-by-one value is acceptable and no game memory is
    // touched. Clamped so a mid-publish read can never print nonsense.
    if (live)
    {
        int count = g_enabled ? g_liveCount : 0;
        if (count < 0) count = 0;
        if (count > STORAGE_MAX_BUILDINGS) count = STORAGE_MAX_BUILDINGS;
        *live = count;
    }
    if (published)
    {
        int count = g_enabled ? g_render.buildingCount : 0;
        if (count < 0) count = 0;
        if (count > STORAGE_MAX_BUILDINGS) count = STORAGE_MAX_BUILDINGS;
        *published = count;
    }
}

void StorageHistoryGetDayHealth(StorageDayHealth* out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    // Every field is an interlocked counter read independently, so the set can be
    // skewed by one bucket close against a concurrent sim tick. That is acceptable
    // for a diagnostic and is why the daysClosed == daysComplete + daysRejected
    // invariant should be judged over a settled log line, not a single racing read.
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

bool StorageHistorySelfTest(void)
{
    if (!HistoryPersistenceProjectionSelfTest()) return false;
    volatile double firstValue = 10.0, firstWeight = 1.0, secondValue = 40.0, secondWeight = 3.0;
    const double weighted = (firstValue * firstWeight + secondValue * secondWeight) /
                            (firstWeight + secondWeight);
    if (weighted != 32.5 || weighted == 25.0 || weighted == 50.0) return false;
    if (StorageSignature("warehouse") != 0x274F5542B8486012ULL) return false;
    const char* good = "{\"schema\":1,\"kind\":\"storage\",\"epoch\":\"E1\",\"y\":1,\"d\":2,"
        "\"id\":\"S0001\",\"gen\":1,\"def\":\"warehouse\",\"stock\":{\"coal\":10},"
        "\"capacity\":{\"coal\":20},\"unit\":{\"coal\":1},\"samples\":2,\"weight\":4,"
        "\"complete_scan_weight\":4,\"invalid_samples\":0,\"complete\":true,\"partial\":false}";
    const char* duplicate = "{\"schema\":1,\"kind\":\"storage\",\"epoch\":\"E1\",\"y\":1,\"d\":2,"
        "\"id\":\"S0001\",\"gen\":1,\"def\":\"warehouse\",\"stock\":{\"coal\":10,\"coal\":11},"
        "\"capacity\":{\"coal\":20,\"coal\":20},\"unit\":{\"coal\":1,\"coal\":1},\"samples\":2,"
        "\"weight\":4,\"complete_scan_weight\":4,\"invalid_samples\":0,\"complete\":true,\"partial\":false}";
    const char* unequal = "{\"schema\":1,\"kind\":\"storage\",\"epoch\":\"E1\",\"y\":1,\"d\":2,"
        "\"id\":\"S0001\",\"gen\":1,\"def\":\"warehouse\",\"stock\":{\"coal\":10},"
        "\"capacity\":{\"iron\":20},\"unit\":{\"coal\":1},\"samples\":2,\"weight\":4,"
        "\"complete_scan_weight\":4,\"invalid_samples\":0,\"complete\":true,\"partial\":false}";
    const char* badUnit = "{\"schema\":1,\"kind\":\"storage\",\"epoch\":\"E1\",\"y\":1,\"d\":2,"
        "\"id\":\"S0001\",\"gen\":1,\"def\":\"warehouse\",\"stock\":{\"coal\":10},"
        "\"capacity\":{\"coal\":20},\"unit\":{\"coal\":0},\"samples\":2,\"weight\":4,"
        "\"complete_scan_weight\":4,\"invalid_samples\":0,\"complete\":true,\"partial\":false}";
    const char* empty = "{\"schema\":1,\"kind\":\"storage\",\"epoch\":\"E1\",\"y\":1,\"d\":2,"
        "\"id\":\"S0001\",\"gen\":1,\"def\":\"warehouse\",\"stock\":{},\"capacity\":{},\"unit\":{},"
        "\"samples\":2,\"weight\":4,\"complete_scan_weight\":4,\"invalid_samples\":0,"
        "\"complete\":true,\"partial\":false}";
    const char* partial = "{\"schema\":1,\"kind\":\"storage\",\"epoch\":\"E2\",\"y\":1,\"d\":3,"
        "\"id\":\"S0001\",\"gen\":1,\"def\":\"warehouse\",\"stock\":{\"coal\":2},"
        "\"capacity\":{\"coal\":10},\"unit\":{\"coal\":1},\"samples\":2,\"weight\":2,"
        "\"complete_scan_weight\":2,\"invalid_samples\":0,\"complete\":false,\"partial\":true}";
    const char* golden = "{\"schema\":1,\"kind\":\"storage\",\"epoch\":\"E1\",\"y\":1,\"d\":2,"
        "\"id\":\"S0001\",\"gen\":1,\"def\":\"warehouse\",\"stock\":{\"coal\":10},"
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
    HistoryPersistenceLane lane = StoragePersistenceLane();
    return HistoryPersistenceFormatSchema1Row(&lane, &goldenRow, formatted,
                                               sizeof(formatted), &formattedLength) &&
        formattedLength == strlen(golden) && memcmp(formatted, golden, formattedLength) == 0 &&
        HistoryPersistenceSidecarChecksum(&header, &persisted) == 0xB8194A3495D49049ULL &&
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
