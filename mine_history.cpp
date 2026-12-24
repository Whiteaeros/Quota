// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Per-mine daily EXTRACTION collector (slice M-1).
//
// Rides the EXISTING per-tick building dispatcher (exe+0x1523B0) through
// stats.cpp's building walk - it installs no hook of its own. Read-only:
// every game dereference is range-checked and protected by local SEH,
// and nothing here allocates, blocks or touches the UI.
//
// THE ONE LOAD-BEARING FACT (MINE_STATS_RE.md section 4.2, confirmed by a live
// probe run: a coal mine read ddc=66.2 against maxrate=924):
//
//     On a MINE (primary type 7) building+0xDDC is ALREADY `factor * recipeRate`
//     - an ABSOLUTE rate in resource units per WORKDAY. It is NOT the factory's
//     0..1 productivity factor. Applying the factory formula
//     (recipeRate x 0xDDC x step/60) would overstate extraction by the whole
//     recipe rate.
//
// So the per-tick quantity is the game's own conversion, the same one
// depletion.cpp uses:
//
//     extracted_this_tick = building[0xDDC] * (PowerTime(step) / 60.0)
//
// and `PowerTime(step) / 60.0` is exactly the `tickScale` stats.cpp already
// computes once per dispatch and hands every other collector as
// `elapsedWeight`. No new time plumbing and no second clock.
//
// +0xDE0 (the 10-slot smoothed figure the vanilla panel prints) is deliberately
// NOT integrated: the probe read a woodcutting_post with ddc=63.4 while de0=0,
// so it is not always populated and integrating it would silently lose days.
//
// Every canary in MineHistoryHealth FAILS CLOSED: tripping one freezes
// collection and makes the renderer refuse to draw, rather than shipping a
// number produced by an offset that no longer means what we believe it means.
#include "mine_history.h"
#include "history_tail.h"
#include "history_binning.h"
#include "history_persistence.h"
#include "stats_render.h"   // STATS_UNIT_*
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
#include <stdlib.h>
#include <string.h>

namespace
{
struct Sample
{
    void* building;
    int operational;
    int lifecycle;              // 0 under construction, 1 complete, 2 demolished
    int depositType;
    int unitKind;
    int serializationIndex;
    int quantizedX;
    int quantizedZ;
    unsigned long long signature;
    double rate;                // building+0xDDC, resource units per workday
    double maxRate;             // $PRODUCTION rating, resource units per workday
    unsigned char rateValid;
    unsigned char maxRateValid;
    char definition[MINE_DEFINITION_CAPACITY];
    char resource[MINE_RESOURCE_CAPACITY];
};

struct Identity
{
    int used;
    int logicalId;
    int generation;
    int lifecycle;
    int operational;
    int retired;
    int serializationIndex;
    int quantizedX;
    int quantizedZ;
    int depositType;
    int unitKind;
    int firstYear;
    int firstDay;
    int firstSeen;
    int totalPartial;
    long long lastSeenTick;
    int missedScans; // complete walks in a row that did not contain it
    unsigned long long signature;
    void* building;
    double maxRate;
    double totalExtracted;
    double lastRate;
    char definition[MINE_DEFINITION_CAPACITY];
    char resource[MINE_RESOURCE_CAPACITY];
    // The open daily bucket.
    int bucketOpen;
    int year;
    int day;
    int partial;
    unsigned bucketIntervals;
    unsigned bucketInvalid;
    double bucketExtracted;
    double bucketWeight;
    // Published per-day history for this identity (newest last).
    int dayCount;
    MineRenderDay days[MINE_HISTORY_RENDER_DAYS];
    MineSpanRing span;
    int liveBound;
    bool historyDirty;
    const Sample* sample; // NULL unless read or positively matched this tick
    Sample held; // copied state only; never dereference its game pointers
};

// Both hold several dispatches in which every tracked mine has something to say.
#define MINE_PERSISTENCE_RING_CAPACITY 1024
#define MINE_IDENTITY_EVENT_CAPACITY 512
#define MINE_ARCHIVE_ROW_CAPACITY (MINE_HISTORY_MAX_BUILDINGS * MINE_HISTORY_RENDER_DAYS)

struct PersistenceRowSlot
{
    volatile LONG ready;
    HistoryPersistenceRow row;
};

struct IdentityEvent
{
    long long loadState;
    HistoryPersistenceIdentity identity;
    int replacedLogicalId; // the retired id whose slot this one took, or 0
    char folder[MINE_FOLDER_CAPACITY];
};

struct IdentityEventSlot
{
    volatile LONG ready;
    IdentityEvent event;
};

struct ContextRequest
{
    volatile LONG sequence;
    long long request;
    long long loadState;
    int year;
    int day;
    char folder[MINE_FOLDER_CAPACITY];
};

struct IdentitySeed
{
    volatile LONG sequence;
    long long request;
    int count;
    int nextLogicalId;
    HistoryPersistenceIdentity identities[MINE_HISTORY_MAX_BUILDINGS];
};

struct ArchivedRow
{
    int logicalId;
    int generation;
    int year;
    int day;
    int complete;
    int partial;
    int unitKind;
    double extracted;
    double maxRate;
    char epoch[MINE_EPOCH_CAPACITY];
    char definition[MINE_DEFINITION_CAPACITY];
    char resource[MINE_RESOURCE_CAPACITY];
};

struct ArchivedSummary
{
    int logicalId;
    int generation;
    int firstYear;
    int firstDay;
    int firstSeen;
    int totalPartial;
    int partialRows;
    int sourceValid;
    int sourceRank;
    long long lastOrdinal;
    int lastPartial;
    double lastExtracted;
    double totalExtracted;
    // Built from EVERY archived row, not from those the seed keeps for the
    // daily tail. That distinction is the whole reason this lives on the
    // summary: rows older than the tail are dropped a few lines below,
    // and they are exactly the rows the long view is made of.
    MineSpanRing span;
};

struct ArchiveSeed
{
    volatile LONG sequence;
    long long request;
    int count;
    int summaryCount;
    ArchivedRow rows[MINE_ARCHIVE_ROW_CAPACITY];
    ArchivedSummary summaries[MINE_HISTORY_MAX_BUILDINGS];
};

struct ReporterState
{
    long long request;
    long long loadState;
    char folder[MINE_FOLDER_CAPACITY];
    int identityCount;
    int nextLogicalId;
    HistoryPersistenceIdentity identities[MINE_HISTORY_MAX_BUILDINGS];
    HistoryPersistenceArchiveReader archive;
    int archiveLoading;
    int sidecarDirty; // the table on disk is older than `identities`
    HistoryPersistenceProjection projection;
};

static const TsmHost* g_host;
static MineHistoryConfig g_config;
static MineDispatchContext g_dispatch;
static int g_enabled;
static volatile LONG g_dispatchOpen;
static int g_dispatchCount;
static int g_overflowLogged;
static Sample g_samples[MINE_HISTORY_MAX_SAMPLES];
static Identity g_identities[MINE_HISTORY_MAX_BUILDINGS];
static StatsHistoryIndex<MINE_HISTORY_MAX_BUILDINGS,
    StatsTrackedIndex<MINE_HISTORY_MAX_BUILDINGS, STATS_TRACK_MINE>> g_byAddress;
static StatsHistoryIndex<MINE_HISTORY_MAX_BUILDINGS> g_byPosition;
static StatsIndex<MINE_HISTORY_MAX_BUILDINGS> g_publishedIndex;
static int g_identityCount; // used slots form a prefix; eviction reuses one in place
static bool g_noReclaimable;
static int g_nextLogicalId;
static long long g_activeLoadState;
static char g_activeFolder[MINE_FOLDER_CAPACITY];
static char g_activeEpoch[MINE_EPOCH_CAPACITY];
static int g_dateValid;
static int g_year;
static int g_day;
static int g_pendingGap;

// Published snapshot. Single writer (the sim thread, at EndDispatch), many
// readers (the render thread). Seqlock: odd sequence = a write is in flight.
static volatile LONG g_renderSequence;
static int g_renderCount;
static MineRenderBuilding g_render[MINE_HISTORY_MAX_BUILDINGS];

// Health / canary counters.
static volatile LONG g_canaryTripped;
static char g_canary[MINE_CANARY_CAPACITY];
static volatile LONG g_canaryLogged;
static volatile LONG64 g_samplesIntegrated;
static volatile LONG64 g_producingSamples;
static volatile LONG64 g_ratedProducing;
static volatile LONG64 g_rateOverOne;
static volatile LONG64 g_rateOverRating;
static volatile LONG64 g_maxRateReadable;
static volatile LONG64 g_maxRateUnreadable;
static volatile LONG64 g_stockChecks;
static volatile LONG64 g_stockImplausible;
static volatile LONG64 g_depositSkipped;
static volatile LONG64 g_invalidSamples;
static volatile LONG64 g_overflows;
static volatile LONG64 g_rateZero;
static volatile LONG g_depositSeen;      // bitmask of deposit types actually observed

// Why a building was not admitted. A `return false` with no counter is how a
// collector goes inert without saying so; these make the health line name its
// own cause. Order matches the checks in ReadSample.
enum RejectReason
{
    REJ_ARGS = 0,          // null pointer or the caller's primary type is not a mine
    REJ_TYPEDESC,          // typeDesc unreadable, or disagrees with the caller's
    REJ_TYPE,              // typeDesc+0x368 unreadable or not the mine type
    REJ_DEPOSIT_READ,      // typeDesc+0x370 unreadable
    REJ_FIELDS,            // serial / position / completion unreadable
    REJ_GEOMETRY,          // non-finite position or completion, or quantize failed
    REJ_DESCRIPTOR_NAME,   // typeDesc+0x000 unreadable - the identity anchor
    REJ_COUNT
};
static const char* const kRejectNames[REJ_COUNT] = {
    "args", "typedesc", "type", "deposit_read", "fields", "geometry", "descriptor_name"
};
static volatile LONG64 g_reject[REJ_COUNT];
static volatile LONG g_rejectLogged[REJ_COUNT];
static volatile LONG64 g_observed;
static volatile LONG64 g_eligible;
static volatile LONG64 g_softNameUnreadable;
static volatile LONG64 g_softNameMismatch;
static volatile LONG64 g_softDemolished;
static double g_lastRate;
static double g_lastMaxRate;
static long long g_stockCanaryTick;
static int g_liveCount;
static PersistenceRowSlot g_persistenceRing[MINE_PERSISTENCE_RING_CAPACITY];
static volatile LONG g_persistenceWrite;
static volatile LONG g_persistenceRead;
static IdentityEventSlot g_identityEvents[MINE_IDENTITY_EVENT_CAPACITY];
static volatile LONG g_identityEventWrite;
static volatile LONG g_identityEventRead;
static ContextRequest g_contextRequest;
static IdentitySeed g_identitySeed;
static ArchiveSeed g_archiveSeed;
static ReporterState g_reporter;
// A context whose identity table could not be read is retried, not guessed at.
static ULONGLONG g_adoptRetryAt;
static long long g_adoptRetryRequest;
static long long g_nextContextRequest;
static long long g_adoptedIdentityRequest;
static long long g_adoptedArchiveRequest;
static int g_identityReady;
static int g_archiveReady;
static volatile LONG64 g_droppedRows;
static volatile LONG64 g_ioErrors;
static volatile LONG g_archiveHealthy;

static_assert(MINE_HISTORY_MAX_BUILDINGS == 256, "mine building bound changed");
static_assert(MINE_HISTORY_MAX_BUILDINGS <= HISTORY_PERSISTENCE_MAX_IDENTITIES,
              "a full identity table must still be writable");
static_assert((MINE_IDENTITY_EVENT_CAPACITY & (MINE_IDENTITY_EVENT_CAPACITY - 1)) == 0,
              "mine identity-event ring must be a power of two");
static_assert((MINE_PERSISTENCE_RING_CAPACITY & (MINE_PERSISTENCE_RING_CAPACITY - 1)) == 0,
              "mine persistence ring must be a power of two");
static_assert(sizeof(g_render) < 4 * 1024 * 1024, "mine render budget exceeded");

// --- small guarded helpers ----------------------------------------------------

static bool FiniteNonnegative(double value)
{
    return _finite(value) != 0 && value >= 0.0;
}

static bool AddFinite(double left, double right, double* out)
{
    double value = left + right;
    if (!FiniteNonnegative(left) || !FiniteNonnegative(right) ||
        !FiniteNonnegative(value)) return false;
    *out = value;
    return true;
}

static bool CopyFixed(const char* source, char* destination, size_t capacity)
{
    if (!source || !destination || capacity < 2) return false;
    size_t length = strnlen_s(source, capacity);
    if (!length || length >= capacity) return false;
    memcpy(destination, source, length + 1);
    return true;
}

static bool SafeComponent(const char* text, size_t capacity)
{
    if (!text || !text[0] || strnlen_s(text, capacity) >= capacity) return false;
    for (size_t i = 0; text[i]; ++i)
    {
        unsigned char c = (unsigned char)text[i];
        if (c < 32 || strchr("\"\\/:*?<>|", c)) return false;
    }
    return strcmp(text, ".") != 0 && strcmp(text, "..") != 0;
}

// Reads a NUL-terminated inline ASCII name out of a game struct. Any byte
// outside the printable range is the tell of a stale pointer, and refuses.
static __declspec(noinline) bool ReadInlineNameFields(const unsigned char* source, char* out, size_t capacity)
{
    if (!source || !out || capacity < 2 || !StatsSampleRange(source, capacity)) return false;
    const unsigned char* end = (const unsigned char*)memchr(source, 0, capacity);
    if (!end || end == source) return false;
    size_t length = (size_t)(end - source);
    for (size_t i = 0; i < length; ++i)
        if (source[i] < 32 || source[i] > 126 || source[i] == '"' || source[i] == '\\')
            return false;
    memcpy(out, source, length);
    out[length] = 0;
    return true;
}

static __declspec(noinline) bool ReadInlineName(const unsigned char* source, char* out, size_t capacity)
{
    __try { return ReadInlineNameFields(source, out, capacity); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static unsigned long long HashBytes(unsigned long long hash, const void* bytes, size_t count)
{
    const unsigned char* p = (const unsigned char*)bytes;
    for (size_t i = 0; i < count; ++i) { hash ^= p[i]; hash *= 1099511628211ULL; }
    return hash;
}

// Identity fingerprint: the descriptor definition name plus the deposit type and
// the produced resource. Never a pointer and never a vector ordinal - both are
// process-local and both are rewritten on load.
static unsigned long long MineSignature(const char* definition, int depositType,
                                        const char* resource)
{
    static const unsigned char prefix[] = { 'M','I','N','E',0,'V','1',0 };
    unsigned long long hash = HashBytes(1469598103934665603ULL, prefix, sizeof(prefix));
    hash = HashBytes(hash, &depositType, sizeof(depositType));
    hash = HashBytes(hash, definition, strlen(definition));
    const unsigned char zero = 0;
    hash = HashBytes(hash, &zero, 1);
    hash = HashBytes(hash, resource, strlen(resource));
    return HashBytes(hash, &zero, 1);
}

static bool EncodeIdentityDefinition(const char* definition, int depositType,
                                     const char* resource, char* out, size_t capacity)
{
    return definition && resource &&
        _snprintf_s(out, capacity, _TRUNCATE, "%d\n%s\n%s", depositType,
                    definition, resource) >= 0;
}

static bool DecodeIdentityDefinition(const char* encoded, int* depositType,
                                     char* definition, size_t definitionCapacity,
                                     char* resource, size_t resourceCapacity)
{
    if (!encoded || !depositType || !definition || !resource) return false;
    char* end = NULL;
    errno = 0;
    long deposit = strtol(encoded, &end, 10);
    if (errno == ERANGE || !end || *end != '\n' || deposit < 0 || deposit > 31) return false;
    const char* definitionStart = end + 1;
    const char* separator = strchr(definitionStart, '\n');
    if (!separator || separator == definitionStart || !separator[1]) return false;
    size_t definitionLength = (size_t)(separator - definitionStart);
    size_t resourceLength = strlen(separator + 1);
    if (definitionLength >= definitionCapacity || resourceLength >= resourceCapacity) return false;
    memcpy(definition, definitionStart, definitionLength);
    definition[definitionLength] = 0;
    memcpy(resource, separator + 1, resourceLength + 1);
    *depositType = (int)deposit;
    return true;
}

static bool ValidateMineIdentity(const HistoryPersistenceIdentity* identity, void*)
{
    int depositType = 0;
    char definition[MINE_DEFINITION_CAPACITY], resource[MINE_RESOURCE_CAPACITY];
    return DecodeIdentityDefinition(identity->definition, &depositType,
                                    definition, sizeof(definition),
                                    resource, sizeof(resource)) &&
           identity->signature == MineSignature(definition, depositType, resource);
}

static bool ValidArchivedRow(const HistoryPersistenceRow* row);

static HistoryPersistenceLane MinePersistenceLane(void)
{
    HistoryPersistenceLane lane = {};
    lane.baseDir = g_host ? g_host->baseDir : NULL;
    lane.directory = "mine";
    lane.kind = "mine";
    lane.idPrefix = "M";
    lane.lineagePrefix = "__mine_lineage_";
    lane.lineageMagic = "MINELINE1\n";
    lane.ownerMagic = "MINEOWN1\n";
    lane.identityMagic = "MINEID1";
    lane.minimumUnitKind = STATS_UNIT_UNKNOWN;
    lane.maximumUnitKind = STATS_UNIT_COUNT;
    lane.validateIdentity = ValidateMineIdentity;
    lane.validateRow = ValidArchivedRow;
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

static int Ordinal(int year, int day, long long* out)
{
    if (year < 0 || day < 0 || day >= 365) return 0;
    long long value = (long long)year * 365 + day;
    if (value < 0 || value > 0x7fffffffLL) return 0;
    *out = value;
    return 1;
}

// --- canaries -----------------------------------------------------------------
//
// A tripped canary is permanent for the process: it freezes collection and the
// renderer refuses to draw. That is the only honest response to "the field we
// integrate no longer means what the RE said it means".
static void TripCanary(const char* which)
{
    if (InterlockedCompareExchange(&g_canaryTripped, 1, 0) != 0) return;
    strncpy_s(g_canary, sizeof(g_canary), which ? which : "unknown", _TRUNCATE);
    if (g_host && g_host->log &&
        InterlockedCompareExchange(&g_canaryLogged, 1, 0) == 0)
        g_host->log("stats MINE canary=%s TRIPPED - extraction collection frozen and "
                    "the mine panel lane will not draw (fail closed)", g_canary);
}

// Counts a rejection and, the FIRST time each reason fires, logs it with the
// building's descriptor name if that much can still be read. `false` is returned
// so callers can write `return Reject(...)`.
static bool Reject(int reason, const unsigned char* typeDesc)
{
    if (reason < 0 || reason >= REJ_COUNT) return false;
    InterlockedIncrement64(&g_reject[reason]);
    if (!g_host || !g_host->log ||
        InterlockedCompareExchange(&g_rejectLogged[reason], 1, 0) != 0)
        return false;
    char name[MINE_DEFINITION_CAPACITY];
    if (!typeDesc || !ReadInlineName(typeDesc + g_config.typeDescNameOffset,
                                     name, sizeof(name)))
        strcpy_s(name, sizeof(name), "?");
    g_host->log("stats MINE sample rejected reason=%s def=\"%s\" - this building will "
                "not appear in the extraction history until the cause clears",
                kRejectNames[reason], name);
    return false;
}

// --- resource identity --------------------------------------------------------
//
// Unit kind mirrors stats.cpp::ResourceUnitKind exactly (resource+0x44 sentinel,
// then the native-registry index rule), so a tonne on a mine panel is the same
// tonne the factory and warehouse panels print. Unknown stays UNKNOWN - the
// renderer prints "units", it does not guess tonnes.
static __declspec(noinline) int ResourceUnitKindFields(const unsigned char* resource, const char* name)
{
    if (!resource || !StatsSampleRange(resource + 0x44, sizeof(int))) return STATS_UNIT_UNKNOWN;
    int sentinel = *(const int*)(resource + 0x44);
    if (sentinel == -2) return STATS_UNIT_ELECTRIC;
    if (sentinel == -5) return STATS_UNIT_HEAT;
    if (sentinel == -1 || sentinel == -3 || sentinel == -4) return STATS_UNIT_COUNT;
    if (strcmp(name, "water") == 0 || strcmp(name, "usagewater") == 0)
        return STATS_UNIT_VOLUME;
    if (!g_config.exeBase || !g_config.resourceVectorRva || !g_config.resourceStride)
        return STATS_UNIT_UNKNOWN;
    const unsigned char* slot = g_config.exeBase + g_config.resourceVectorRva;
    if (!StatsSampleRange(slot, sizeof(void*) * 2)) return STATS_UNIT_UNKNOWN;
    const unsigned char* begin = *(const unsigned char* const*)slot;
    const unsigned char* end = *(const unsigned char* const*)(slot + sizeof(void*));
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end, r = (ULONG_PTR)resource;
    if (!begin || !end || b < a || ((b - a) % g_config.resourceStride) != 0 ||
        (b - a) / g_config.resourceStride > 1024 || r < a || r >= b ||
        ((r - a) % g_config.resourceStride) != 0)
        return STATS_UNIT_UNKNOWN;
    unsigned long long index = (r - a) / g_config.resourceStride;
    return index <= 60 ? STATS_UNIT_MASS : STATS_UNIT_UNKNOWN;
}

static __declspec(noinline) int ResourceUnitKind(const unsigned char* resource, const char* name)
{
    __try { return ResourceUnitKindFields(resource, name); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return STATS_UNIT_UNKNOWN; }
}

// Reads the single-entry production recipe: typeDesc+0x8C8 begin / +0x6C0 end,
// entry stride 0x10, entry = { Resource* +0x00, float ratePerWorkday +0x08 }.
static __declspec(noinline) bool ReadProductionFields(const unsigned char* typeDesc, Sample* sample)
{
    unsigned beginOffset = g_config.productionRecipesOffset;
    unsigned stride = g_config.recipeEntrySize;
    if (!stride || !StatsSampleRange(typeDesc + beginOffset, sizeof(void*) * 2)) return false;
    const unsigned char* begin = *(const unsigned char* const*)(typeDesc + beginOffset);
    const unsigned char* end =
        *(const unsigned char* const*)(typeDesc + beginOffset + sizeof(void*));
    if (!begin && !end) return false;
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
    if (!begin || !end || b < a || ((b - a) % stride) != 0) return false;
    unsigned long long count = (b - a) / stride;
    if (count == 0 || count > 16 || !StatsSampleRange(begin, (size_t)(b - a))) return false;
    // A mine has exactly one production entry; the first is the extracted good.
    const unsigned char* resource = *(const unsigned char* const*)begin;
    float rate = *(const float*)(begin + sizeof(void*));
    if (!resource || !ReadInlineName(resource + g_config.typeDescNameOffset,
                        sample->resource, sizeof(sample->resource)))
        return false;
    if (!_finite(rate) || rate <= 0.0f) return false;
    sample->maxRate = (double)rate;
    sample->maxRateValid = 1;
    sample->unitKind = ResourceUnitKind(resource, sample->resource);
    return true;
}

static __declspec(noinline) bool ReadProduction(const unsigned char* typeDesc, Sample* sample)
{
    __try { return ReadProductionFields(typeDesc, sample); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// V10 canary only. The on-site output store at building+0x970 is NOT drawn in
// M-1; this walk exists purely so that a struct-layout surprise on the mine
// object is caught before the extraction number is believed. It counts only
// STRUCTURALLY IMPOSSIBLE results, never merely surprising ones.
static __declspec(noinline) bool StockPlausibleFields(const unsigned char* building)
{
    unsigned vec = g_config.storageVectorOffset;
    unsigned stride = g_config.storageRecordStride;
    unsigned entryStride = g_config.storageEntryStride;
    if (!vec || !stride || !entryStride) return true;
    if (!StatsSampleRange(building + vec, sizeof(void*) * 3)) return true;  // unknown, not wrong
    const unsigned char* begin = *(const unsigned char* const*)(building + vec);
    const unsigned char* end =
        *(const unsigned char* const*)(building + vec + sizeof(void*));
    const unsigned char* cap =
        *(const unsigned char* const*)(building + vec + sizeof(void*) * 2);
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end, c = (ULONG_PTR)cap;
    if (!begin && !end && !cap) return true;
    if (!begin || !end || !cap || a > b || b > c || ((b - a) % stride) != 0) return false;
    unsigned long long records = (b - a) / stride;
    if (records > g_config.storageRecordCap) return false;
    if (records == 0) return true;
    if (!StatsSampleRange(begin, (size_t)(b - a))) return true;
    for (unsigned long long i = 0; i < records; ++i)
    {
        const unsigned char* record = begin + (size_t)i * stride;
        float capacity = *(const float*)(record + g_config.storageCapacityOffset);
        if (!_finite(capacity) || capacity < 0.0f) return false;
        const unsigned char* entries = *(const unsigned char* const*)(record + 0x00);
        const unsigned char* entriesEnd = *(const unsigned char* const*)(record + 0x08);
        const unsigned char* entriesCap = *(const unsigned char* const*)(record + 0x10);
        ULONG_PTR e0 = (ULONG_PTR)entries, e1 = (ULONG_PTR)entriesEnd,
                  e2 = (ULONG_PTR)entriesCap;
        if (!entries && !entriesEnd && !entriesCap) continue;
        if (!entries || !entriesEnd || !entriesCap || e0 > e1 || e1 > e2 ||
            ((e1 - e0) % entryStride) != 0) return false;
        unsigned long long entryCount = (e1 - e0) / entryStride;
        if (entryCount > 256) return false;
        if (!entryCount) continue;
        if (!StatsSampleRange(entries, (size_t)(e1 - e0))) return true;
        double total = 0.0;
        for (unsigned long long j = 0; j < entryCount; ++j)
        {
            float amount = *(const float*)(entries + (size_t)j * entryStride + sizeof(void*));
            if (!_finite(amount) || amount < 0.0f) return false;
            total += (double)amount;
        }
        // A store cannot hold materially more than its own capacity. The 5% +1
        // slack absorbs float rounding and any in-flight delivery accounting.
        if (capacity > 0.0f && total > (double)capacity * 1.05 + 1.0) return false;
    }
    return true;
}

static __declspec(noinline) bool StockPlausible(const unsigned char* building)
{
    __try { return StockPlausibleFields(building); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return true; }
}

// --- sampling -----------------------------------------------------------------

// Keep raw loads in non-inlined callees of the SEH wrappers. Individual
// fields have different failure policies: a stale rate is not a demolition,
// and neither an unreadable optional store nor a missing name trips a canary.
template<class T> static __declspec(noinline) T LoadField(const unsigned char* address)
{
    return *(const volatile T*)address;
}

template<class T> static __declspec(noinline) bool ReadField(const unsigned char* address, T* out)
{
    if (!StatsSampleRange(address, sizeof(T))) return false;
    __try { *out = LoadField<T>(address); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool ReadSample(void* buildingPointer, void* typeDescriptorPointer,
                       int primaryType, Sample* sample)
{
    memset(sample, 0, sizeof(*sample));
    sample->building = buildingPointer;
    const unsigned char* building = (const unsigned char*)buildingPointer;
    const unsigned char* typeDesc = (const unsigned char*)typeDescriptorPointer;
    InterlockedIncrement64(&g_observed);
    if (!building || !typeDesc || primaryType != (int)g_config.mineType)
        return Reject(REJ_ARGS, NULL);
    const void* actualType;
    int type, depositType;
    if (!ReadField(building + g_config.buildingTypeDescOffset, &actualType) || actualType != typeDesc)
        return Reject(REJ_TYPEDESC, NULL);
    if (!ReadField(typeDesc + g_config.typeDescTypeOffset, &type) || type != primaryType)
        return Reject(REJ_TYPE, typeDesc);
    if (!ReadField(typeDesc + g_config.depositTypeOffset, &depositType))
        return Reject(REJ_DEPOSIT_READ, typeDesc);
    float x, z, completion;
    if (!ReadField(building + g_config.serializationIndexOffset, &sample->serializationIndex) ||
        !ReadField(building + g_config.positionXOffset, &x) ||
        !ReadField(building + g_config.positionZOffset, &z) ||
        !ReadField(building + g_config.completionOffset, &completion))
        return Reject(REJ_FIELDS, typeDesc);

    // FAMILY GATE. Primary type 7 covers ore, gravel AND forestry (deposit type
    // 4); the same panel builder additionally serves type 0x5C water wells.
    // M-1 collects ore/gravel only - everything else is skipped rather than
    // measured with a model that was never validated for it.
    if (depositType >= 0 && depositType <= 31)
        InterlockedOr(&g_depositSeen, (LONG)(1u << depositType));
    if (depositType < 0 || depositType > 31 ||
        ((g_config.depositMask >> depositType) & 1u) == 0)
    {
        InterlockedIncrement64(&g_depositSkipped);
        return false;
    }
    sample->depositType = depositType;

    if (!_finite(x) || !_finite(z) || !_finite(completion) ||
        !Quantize(x, &sample->quantizedX) || !Quantize(z, &sample->quantizedZ))
        return Reject(REJ_GEOMETRY, typeDesc);

    // The DESCRIPTOR name (typeDesc+0x000) is the identity anchor and is always
    // populated, so it stays a hard requirement.
    if (!ReadInlineName(typeDesc + g_config.typeDescNameOffset,
                        sample->definition, sizeof(sample->definition)))
        return Reject(REJ_DESCRIPTOR_NAME, NULL);

    // The SERIALIZED name at building+0x004 is a cross-check, NOT a gate.
    //
    // This is the M-1 inert-collector bug, and it cost a whole validation run:
    // building+0x004 is written when the game SERIALIZES a building, so for a
    // building placed since the last save it reads as an empty string. Treating
    // that as a rejection silently excluded four of the five mines on the dev
    // map for 10,666 consecutive ticks - and they all began collecting on the
    // exact tick the game wrote autosave5. Nothing counted the rejection, so the
    // health line could only report live=0.
    //
    // Two standing project laws say this must never have been a gate:
    // "detect by recipe, never by def-name string" (mirrors legitimately carry
    // MIRRORZ_ - the only producing ore mine on the dev map is
    // MIRRORZ_coal_mine), and "unknown is not zero" - an unwritten serialized
    // name is unknown, not disqualifying. Identity is anchored on the descriptor
    // name + deposit type + produced resource + quantized footprint, none of
    // which come from this field. So: observe it, count it, never reject on it.
    char serialized[MINE_DEFINITION_CAPACITY];
    if (!ReadInlineName(building + g_config.buildingDefinitionOffset,
                        serialized, sizeof(serialized)))
        InterlockedIncrement64(&g_softNameUnreadable);
    else if (strcmp(sample->definition, serialized) != 0)
        InterlockedIncrement64(&g_softNameMismatch);

    // Likewise the demolished byte: if it cannot be read, that is unknown, and
    // "unknown" must not silently delete the building from the history. Count it
    // and fall back to the completion scalar, which is corroborated for type 7.
    unsigned char demolished = 0;
    if (!ReadField(building + g_config.demolishedOffset, &demolished))
        InterlockedIncrement64(&g_softDemolished);
    sample->lifecycle = demolished ? 2 : (completion >= 0.9999f ? 1 : 0);
    sample->operational = sample->lifecycle == 1;
    InterlockedIncrement64(&g_eligible);

    // V6: the $PRODUCTION rating. Without it we have no honest denominator and
    // no way to sanity-check the rate, so an unreadable recipe is counted.
    if (ReadProduction(typeDesc, sample)) InterlockedIncrement64(&g_maxRateReadable);
    else if (InterlockedIncrement64(&g_maxRateUnreadable) >= 256 &&
             InterlockedCompareExchange64(&g_maxRateReadable, 0, 0) == 0)
        // V6, FAIL CLOSED: no mine anywhere has a readable $PRODUCTION rating, so
        // typeDesc+0x8C8 is not the production recipe vector on this build. The
        // rate we would integrate has no rating to be sanity-checked against.
        TripCanary("production_rating_unreadable");
    sample->signature = MineSignature(sample->definition, depositType, sample->resource);
    if (!sample->operational) return true;

    float rate;
    if (ReadField(building + g_config.rateOffset, &rate) && _finite(rate) && rate >= 0.0f)
    {
        sample->rate = (double)rate;
        sample->rateValid = 1;
    }
    return true;
}

// --- daily buckets ------------------------------------------------------------

static bool ExactAnchor(const Identity* identity, int serializationIndex,
                        int quantizedX, int quantizedZ, unsigned long long signature)
{
    return identity->serializationIndex == serializationIndex &&
           identity->quantizedX == quantizedX && identity->quantizedZ == quantizedZ &&
           identity->signature == signature;
}

static bool PushPersistenceRow(const HistoryPersistenceRow* row)
{
    LONG write = g_persistenceWrite;
    LONG read = InterlockedCompareExchange(&g_persistenceRead, 0, 0);
    if ((unsigned)(write - read) >= MINE_PERSISTENCE_RING_CAPACITY)
    {
        InterlockedIncrement64(&g_droppedRows);
        return false;
    }
    PersistenceRowSlot* slot = &g_persistenceRing[write & (MINE_PERSISTENCE_RING_CAPACITY - 1)];
    if (InterlockedCompareExchange(&slot->ready, 0, 0))
    {
        InterlockedIncrement64(&g_droppedRows);
        return false;
    }
    slot->row = *row;
    MemoryBarrier();
    InterlockedExchange(&slot->ready, 1);
    InterlockedExchange(&g_persistenceWrite, write + 1);
    return true;
}

static bool FillPersistedIdentity(const Identity* identity, HistoryPersistenceIdentity* out)
{
    memset(out, 0, sizeof(*out));
    out->logicalId = identity->logicalId;
    out->generation = identity->generation;
    out->serializationIndex = identity->serializationIndex;
    out->quantizedX = identity->quantizedX;
    out->quantizedZ = identity->quantizedZ;
    out->signature = identity->signature;
    return EncodeIdentityDefinition(identity->definition, identity->depositType,
                                    identity->resource, out->definition,
                                    sizeof(out->definition));
}

static void PushIdentityEvent(const Identity* identity, int replacedLogicalId)
{
    HistoryPersistenceIdentity persisted;
    if (!identity->signature || !FillPersistedIdentity(identity, &persisted))
    {
        InterlockedIncrement64(&g_overflows);
        return;
    }
    LONG write = g_identityEventWrite;
    LONG read = InterlockedCompareExchange(&g_identityEventRead, 0, 0);
    if ((unsigned)(write - read) >= MINE_IDENTITY_EVENT_CAPACITY)
    {
        InterlockedIncrement64(&g_overflows);
        return;
    }
    IdentityEventSlot* slot = &g_identityEvents[write & (MINE_IDENTITY_EVENT_CAPACITY - 1)];
    if (InterlockedCompareExchange(&slot->ready, 0, 0))
    {
        InterlockedIncrement64(&g_overflows);
        return;
    }
    IdentityEvent event = {};
    event.loadState = g_activeLoadState;
    event.identity = persisted;
    event.replacedLogicalId = replacedLogicalId;
    CopyFixed(g_activeFolder, event.folder, sizeof(event.folder));
    slot->event = event;
    MemoryBarrier();
    InterlockedExchange(&slot->ready, 1);
    InterlockedExchange(&g_identityEventWrite, write + 1);
}

static void PublishContextRequest(const char* folder, long long loadState, int year, int day)
{
    InterlockedIncrement(&g_contextRequest.sequence);
    g_contextRequest.request = ++g_nextContextRequest;
    g_contextRequest.loadState = loadState;
    g_contextRequest.year = year;
    g_contextRequest.day = day;
    CopyFixed(folder, g_contextRequest.folder, sizeof(g_contextRequest.folder));
    MemoryBarrier();
    InterlockedIncrement(&g_contextRequest.sequence);
}

static bool HasDay(const Identity* identity, int year, int day, const char* epoch)
{
    for (int i = 0; i < identity->dayCount; ++i)
        if (identity->days[i].year == year && identity->days[i].day == day &&
            strcmp(identity->days[i].epoch, epoch) == 0) return true;
    return false;
}

static int CompareDay(int year, int day, const char* epoch, const MineRenderDay* existing)
{
    if (year != existing->year) return year < existing->year ? -1 : 1;
    if (day != existing->day) return day < existing->day ? -1 : 1;
    return strcmp(epoch, existing->epoch);
}

static void PushDay(Identity* identity, const MineRenderDay* day)
{
    int slot = -1;
    for (int i = 0; i < identity->dayCount; ++i)
        if (identity->days[i].year == day->year && identity->days[i].day == day->day &&
            strcmp(identity->days[i].epoch, day->epoch) == 0) { slot = i; break; }
    if (slot < 0)
    {
        int insert = 0;
        while (insert < identity->dayCount &&
               CompareDay(day->year, day->day, day->epoch, &identity->days[insert]) >= 0)
            ++insert;
        if (identity->dayCount == MINE_HISTORY_RENDER_DAYS)
        {
            if (insert == 0) return;
            memmove(identity->days, identity->days + 1,
                    sizeof(identity->days[0]) * (MINE_HISTORY_RENDER_DAYS - 1));
            --identity->dayCount;
            --insert;
        }
        memmove(identity->days + insert + 1, identity->days + insert,
                sizeof(identity->days[0]) * (identity->dayCount - insert));
        slot = insert;
        ++identity->dayCount;
    }
    identity->days[slot] = *day;
    identity->historyDirty = true;
}

static void ClearBucket(Identity* identity)
{
    identity->bucketOpen = 0;
    identity->partial = 0;
    identity->bucketIntervals = 0;
    identity->bucketInvalid = 0;
    identity->bucketExtracted = 0.0;
    identity->bucketWeight = 0.0;
}

static void CloseBucket(Identity* identity, int forcePartial)
{
    if (!identity->bucketOpen) return;
    MineRenderDay day;
    memset(&day, 0, sizeof(day));
    day.year = identity->year;
    day.day = identity->day;
    day.partial = identity->partial || forcePartial;
    day.extracted = identity->bucketExtracted;
    // A day with no valid interval is NOT zero extraction - it is unknown. Only
    // a bucket with at least one integrated interval and no invalid sample
    // publishes a value at all.
    day.extractedValid = identity->bucketIntervals > 0 && identity->bucketInvalid == 0 &&
                         FiniteNonnegative(identity->bucketExtracted) ? 1 : 0;
    day.complete = !day.partial && day.extractedValid && identity->bucketWeight > 0.0;
    CopyFixed(g_activeEpoch, day.epoch, sizeof(day.epoch));
    if (day.extractedValid)
    {
        HistoryPersistenceRow row = {};
        row.loadState = g_activeLoadState;
        row.logicalId = identity->logicalId;
        row.generation = identity->generation;
        row.year = day.year;
        row.day = day.day;
        row.samples = (int)identity->bucketIntervals;
        row.partial = day.partial;
        row.complete = day.complete;
        row.resourceCount = 1;
        row.weight = identity->bucketWeight;
        row.completeScanWeight = identity->bucketWeight;
        row.serializationIndex = identity->serializationIndex;
        row.quantizedX = identity->quantizedX;
        row.quantizedZ = identity->quantizedZ;
        row.signature = identity->signature;
        CopyFixed(g_activeFolder, row.folder, sizeof(row.folder));
        CopyFixed(day.epoch, row.epoch, sizeof(row.epoch));
        CopyFixed(identity->definition, row.definition, sizeof(row.definition));
        row.resources[0].key = HashBytes(1469598103934665603ULL,
                                         identity->resource, strlen(identity->resource));
        row.resources[0].unitKind = identity->unitKind;
        row.resources[0].quantity = day.extracted;
        row.resources[0].capacity = identity->maxRate;
        row.resources[0].presentWeight = identity->bucketWeight;
        CopyFixed(identity->resource, row.resources[0].name,
                  sizeof(row.resources[0].name));
        PushPersistenceRow(&row);
        PushDay(identity, &day);
        // Into the long view too. The tail keeps the newest; this keeps all of
        // them, binned. Both are fed from the SAME closed day, so they cannot
        // report different numbers for it.
        MineSpanRingAdd(&identity->span, day.year, day.day,
                        day.extractedValid, day.extracted);
    }
    if (day.partial || !day.extractedValid) identity->totalPartial = 1;
    ClearBucket(identity);
}

static void OpenBuckets(int year, int day, int partial)
{
    for (int i = 0; i < MINE_HISTORY_MAX_BUILDINGS; ++i)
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
    long long next = 0;
    if (!Ordinal(year, day, &next))
    {
        for (int i = 0; i < MINE_HISTORY_MAX_BUILDINGS; ++i)
            if (g_identities[i].bucketOpen) g_identities[i].partial = 1;
        g_pendingGap = 1;
        return;
    }
    if (!g_dateValid)
    {
        g_dateValid = 1; g_year = year; g_day = day;
        OpenBuckets(year, day, 1);   // the first day we watch is always partial
        return;
    }
    long long current = 0;
    Ordinal(g_year, g_day, &current);
    if (next < current)
    {
        for (int i = 0; i < MINE_HISTORY_MAX_BUILDINGS; ++i)
            if (g_identities[i].bucketOpen) g_identities[i].partial = 1;
        g_pendingGap = 1;
        return;
    }
    if (next == current) return;
    int gap = next != current + 1 || g_pendingGap;
    for (int i = 0; i < MINE_HISTORY_MAX_BUILDINGS; ++i) CloseBucket(&g_identities[i], gap);
    g_year = year; g_day = day;
    OpenBuckets(year, day, gap);
    g_pendingGap = 0;
}

// --- identity -----------------------------------------------------------------

// One mine over the cap, or one whose identity is ambiguous, goes without a
// history. Everything already tracked carries on.
static void RecordUntracked(void)
{
    InterlockedIncrement64(&g_overflows);
    if (g_overflowLogged || !g_host || !g_host->log) return;
    g_overflowLogged = 1;
    g_host->log("stats mine: a mine is not being tracked (limit %d, or its identity is "
                "ambiguous); the mines already tracked are unaffected",
                MINE_HISTORY_MAX_BUILDINGS);
}

// The identity `sample` belongs to. With `claim`, an unknown mine is given a free or
// reclaimed slot; NULL then means this one mine goes untracked.
static Identity* FindIdentity(const Sample* sample, bool claim, int* replacedLogicalId)
{
    if (replacedLogicalId) *replacedLogicalId = 0;
    Identity* exact = NULL; Identity* pointer = NULL;
    Identity* unboundReplacement = NULL;
    int exactCount = 0, pointerCount = 0;
    for (int i = g_byPosition.findPosition(sample->quantizedX, sample->quantizedZ);
         i >= 0; i = g_byPosition.next(i))
    {
        Identity* identity = &g_identities[i];
        if (!identity->liveBound && !identity->building &&
            identity->quantizedX == sample->quantizedX &&
            identity->quantizedZ == sample->quantizedZ)
            unboundReplacement = identity;
        if (identity->liveBound && identity->building == sample->building &&
            identity->quantizedX == sample->quantizedX &&
            identity->quantizedZ == sample->quantizedZ &&
            identity->signature == sample->signature)
        { pointer = identity; ++pointerCount; }
        if (ExactAnchor(identity, sample->serializationIndex, sample->quantizedX,
                        sample->quantizedZ, sample->signature))
        { exact = identity; ++exactCount; }
    }
    if (exactCount == 1) return exact;
    if (exactCount > 1) return NULL;
    if (pointerCount == 1) return pointer;
    if (pointerCount > 1) return NULL;
    if (!claim || g_nextLogicalId <= 0 ||
        g_nextLogicalId > HISTORY_PERSISTENCE_MAX_LOGICAL_ID) return NULL;
    Identity* freeSlot = NULL;
    if (g_identityCount < MINE_HISTORY_MAX_BUILDINGS) freeSlot = &g_identities[g_identityCount++];
    else
    {
        freeSlot = unboundReplacement;
        if (!freeSlot && !g_noReclaimable)
        {
            // Wait for a full run of missed scans before evicting an unseen
            // seed: this dispatch might still reach it later in the walk.
            for (int i = 0; i < g_identityCount; ++i)
            {
                Identity* candidate = &g_identities[i];
                bool stale = !candidate->operational && candidate->missedScans >= MINE_IDENTITY_STALE_TICKS;
                if ((candidate->retired || stale) &&
                    (!freeSlot || candidate->lastSeenTick < freeSlot->lastSeenTick)) freeSlot = candidate;
            }
            if (!freeSlot) g_noReclaimable = true;
        }
        if (!freeSlot) return NULL;
        if (replacedLogicalId) *replacedLogicalId = freeSlot->logicalId;
        CloseBucket(freeSlot, 1);
        int slot = (int)(freeSlot - g_identities);
        g_byAddress.erase(freeSlot->building, slot);
        g_byPosition.erasePosition(freeSlot->quantizedX, freeSlot->quantizedZ, slot);
    }
    memset(freeSlot, 0, sizeof(*freeSlot));
    freeSlot->logicalId = g_nextLogicalId++;
    freeSlot->generation = 1;
    freeSlot->used = 1;
    freeSlot->lifecycle = -1;
    return freeSlot;
}

static void UpdateIdentity(Identity* identity, const Sample* sample, int replacedLogicalId)
{
    // A replacement on the same footprint or a lifecycle change is a SEAM: the
    // open bucket closes partial, the generation advances, and the cumulative
    // total restarts. A delta must never cross a seam.
    // A mine keeps its address while it stands, and one that was gone from a whole run of
    // walks does not come back: what stands there now is another, even with its number.
    bool rebuilt = identity->missedScans >= MINE_IDENTITY_STALE_TICKS ||
        (identity->building && identity->building != sample->building);
    bool replacement = identity->signature &&
        (rebuilt || identity->signature != sample->signature ||
         identity->quantizedX != sample->quantizedX ||
         identity->quantizedZ != sample->quantizedZ);
    bool lifecycleSeam = identity->lifecycle >= 0 && identity->lifecycle != sample->lifecycle;
    bool persistenceChanged = identity->signature != sample->signature ||
        identity->serializationIndex != sample->serializationIndex ||
        identity->quantizedX != sample->quantizedX ||
        identity->quantizedZ != sample->quantizedZ || lifecycleSeam || replacement;
    if (replacement || lifecycleSeam)
    {
        CloseBucket(identity, 1);
        ++identity->generation;
        identity->dayCount = 0;
        identity->totalExtracted = 0.0;
        memset(&identity->span, 0, sizeof(identity->span));
        identity->totalPartial = 0;
        identity->firstSeen = 0;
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
    identity->depositType = sample->depositType;
    identity->lifecycle = sample->lifecycle;
    identity->operational = sample->operational;
    identity->retired = sample->lifecycle == 2 ? 1 : 0;
    identity->lastSeenTick = g_dispatch.observationTick;
    identity->missedScans = 0;
    identity->building = sample->building;
    identity->liveBound = 1;
    if (sample->maxRateValid)
    {
        identity->maxRate = sample->maxRate;
        identity->unitKind = sample->unitKind;
        CopyFixed(sample->resource, identity->resource, sizeof(identity->resource));
    }
    CopyFixed(sample->definition, identity->definition, sizeof(identity->definition));
    if (identity->operational && g_dateValid && !identity->bucketOpen)
    {
        identity->bucketOpen = 1;
        identity->year = g_year;
        identity->day = g_day;
        identity->partial = 1;
    }
    if (identity->operational && g_dateValid && !identity->firstSeen)
    {
        identity->firstSeen = 1;
        identity->firstYear = g_year;
        identity->firstDay = g_day;
        // One line per mine, the first time it starts collecting. Bounded by the
        // identity table, and it is the answer to "which buildings did the
        // collector actually admit, and how did it classify them" without
        // needing a probe run.
        if (g_host && g_host->log)
            g_host->log("stats MINE admitted id=M%04d gen=%d def=\"%s\" deposit=%d "
                        "resource=\"%s\" maxrate=%.6g unit=%d watching_from=%d/%d",
                        identity->logicalId, identity->generation, identity->definition,
                        identity->depositType,
                        identity->resource[0] ? identity->resource : "?",
                        identity->maxRate, identity->unitKind,
                         identity->firstYear, identity->firstDay);
    }
    if (persistenceChanged) PushIdentityEvent(identity, replacedLogicalId);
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
    static IdentitySeed seed; // sim thread only, and large for its stack
    for (int attempt = 0; attempt < 4; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&g_identitySeed.sequence, 0, 0);
        if (before & 1) continue;
        memcpy(&seed, &g_identitySeed, sizeof(seed));
        MemoryBarrier();
        LONG after = InterlockedCompareExchange(&g_identitySeed.sequence, 0, 0);
        if (before != after || (after & 1)) continue;
        if (!seed.request || seed.request != g_nextContextRequest ||
            seed.request == g_adoptedIdentityRequest) return;
        g_adoptedIdentityRequest = seed.request;
        for (int i = 0; i < seed.count; ++i)
        {
            const HistoryPersistenceIdentity* source = &seed.identities[i];
            bool duplicate = false;
            for (int j = 0; j < MINE_HISTORY_MAX_BUILDINGS; ++j)
                if (g_identities[j].used &&
                    (g_identities[j].logicalId == source->logicalId ||
                     ExactAnchor(&g_identities[j], source->serializationIndex,
                                 source->quantizedX, source->quantizedZ,
                                 source->signature))) duplicate = true;
            if (duplicate) continue;
            if (g_identityCount >= MINE_HISTORY_MAX_BUILDINGS) break;
            Identity* destination = &g_identities[g_identityCount];
            int depositType = 0;
            char definition[MINE_DEFINITION_CAPACITY], resource[MINE_RESOURCE_CAPACITY];
            if (!DecodeIdentityDefinition(source->definition, &depositType,
                                          definition, sizeof(definition),
                                          resource, sizeof(resource))) continue;
            memset(destination, 0, sizeof(*destination));
            destination->used = 1;
            destination->logicalId = source->logicalId;
            destination->generation = source->generation;
            destination->serializationIndex = source->serializationIndex;
            destination->quantizedX = source->quantizedX;
            destination->quantizedZ = source->quantizedZ;
            destination->signature = source->signature;
            g_byPosition.putPosition(destination->quantizedX, destination->quantizedZ, g_identityCount++);
            destination->depositType = depositType;
            destination->lifecycle = -1;
            destination->lastSeenTick = g_dispatch.observationTick;
            CopyFixed(definition, destination->definition, sizeof(destination->definition));
            CopyFixed(resource, destination->resource, sizeof(destination->resource));
        }
        if (seed.nextLogicalId > g_nextLogicalId) g_nextLogicalId = seed.nextLogicalId;
        g_identityReady = 1;
        return;
    }
}

static void AdoptArchiveSeed(void)
{
    LONG before = InterlockedCompareExchange(&g_archiveSeed.sequence, 0, 0);
    if ((before & 1) || !g_archiveSeed.request ||
        g_archiveSeed.request != g_nextContextRequest ||
        g_archiveSeed.request == g_adoptedArchiveRequest) return;
    int count = g_archiveSeed.count;
    int summaryCount = g_archiveSeed.summaryCount;
    if (count < 0 || count > MINE_ARCHIVE_ROW_CAPACITY || summaryCount < 0 ||
        summaryCount > MINE_HISTORY_MAX_BUILDINGS) return;
    for (int i = 0; i < summaryCount; ++i)
    {
        const ArchivedSummary* summary = &g_archiveSeed.summaries[i];
        for (int j = 0; j < MINE_HISTORY_MAX_BUILDINGS; ++j)
        {
            Identity* identity = &g_identities[j];
            if (!identity->used || identity->logicalId != summary->logicalId ||
                identity->generation != summary->generation) continue;
            identity->totalExtracted = summary->totalExtracted;
            identity->span = summary->span;
            identity->historyDirty = true;
            identity->totalPartial = summary->totalPartial;
            identity->firstSeen = summary->firstSeen;
            identity->firstYear = summary->firstYear;
            identity->firstDay = summary->firstDay;
            break;
        }
    }
    for (int i = 0; i < count; ++i)
    {
        ArchivedRow row = g_archiveSeed.rows[i];
        Identity* identity = NULL;
        for (int j = 0; j < MINE_HISTORY_MAX_BUILDINGS; ++j)
            if (g_identities[j].used && g_identities[j].logicalId == row.logicalId &&
                g_identities[j].generation == row.generation)
            { identity = &g_identities[j]; break; }
        if (!identity || HasDay(identity, row.year, row.day, row.epoch)) continue;
        MineRenderDay day = {};
        day.year = row.year;
        day.day = row.day;
        day.complete = row.complete;
        day.partial = row.partial;
        day.extracted = row.extracted;
        day.extractedValid = 1;
        CopyFixed(row.epoch, day.epoch, sizeof(day.epoch));
        PushDay(identity, &day);
        if (!identity->liveBound)
        {
            identity->unitKind = row.unitKind;
            identity->maxRate = row.maxRate;
            CopyFixed(row.definition, identity->definition, sizeof(identity->definition));
            CopyFixed(row.resource, identity->resource, sizeof(identity->resource));
        }
    }
    MemoryBarrier();
    LONG after = InterlockedCompareExchange(&g_archiveSeed.sequence, 0, 0);
    if (before == after && !(after & 1))
    {
        g_adoptedArchiveRequest = g_archiveSeed.request;
        g_archiveReady = 1;
    }
}

// --- integration + canaries ---------------------------------------------------

static void AddInterval(Identity* identity, const Sample* sample, double weight)
{
    if (!identity->bucketOpen) return;
    if (!FiniteNonnegative(weight) ||
        !AddFinite(identity->bucketWeight, weight, &identity->bucketWeight))
    {
        ++identity->bucketInvalid;
        InterlockedIncrement64(&g_invalidSamples);
        return;
    }
    ++identity->bucketIntervals;
    if (!sample || !sample->rateValid)
    {
        ++identity->bucketInvalid;
        InterlockedIncrement64(&g_invalidSamples);
        return;
    }

    double rate = sample->rate;
    g_lastRate = rate;
    if (sample->maxRateValid) g_lastMaxRate = sample->maxRate;
    InterlockedIncrement64(&g_samplesIntegrated);
    if (rate > 0.0)
    {
        InterlockedIncrement64(&g_producingSamples);
        if (sample->maxRateValid && sample->maxRate > 1.0)
        {
            InterlockedIncrement64(&g_ratedProducing);
            if (rate > 1.0) InterlockedIncrement64(&g_rateOverOne);
        }
    }
    else
        // An idle tick. Counting it is what separates "this mine is stalled -
        // no workers, or its output store is full" from "we are reading the
        // wrong field": rate_zero climbing while samples climbs is a working
        // read of a stopped mine, whereas rate_zero == samples == 0 would mean
        // we never got a reading at all.
        InterlockedIncrement64(&g_rateZero);
    // V5, FAIL CLOSED. building+0xDDC on a mine is an absolute rate, so on a mine
    // rated well above 1 unit/workday a producing tick must eventually read above
    // 1.0. If it never does, the field is behaving like the factory's 0..1 factor
    // and every number we would draw is wrong by the recipe rate.
    if (g_config.rateModelSamples &&
        (unsigned long long)InterlockedCompareExchange64(&g_ratedProducing, 0, 0) >=
            g_config.rateModelSamples &&
        InterlockedCompareExchange64(&g_rateOverOne, 0, 0) == 0)
        TripCanary("rate_model_looks_like_0_1_factor");
    // The theoretical envelope is (mechanismFactor + workerFactor) * quality, i.e.
    // at most ~2x the rating. Anything far past that is not this field.
    if (sample->maxRateValid && rate > sample->maxRate * 2.5 + 1.0)
    {
        if (InterlockedIncrement64(&g_rateOverRating) >= 8)
            TripCanary("rate_exceeds_production_rating");
        ++identity->bucketInvalid;
        InterlockedIncrement64(&g_invalidSamples);
        return;
    }

    // THE integration. rate is per WORKDAY, weight is the fraction of a workday
    // this tick simulated, so the product is in resource units.
    double extracted = rate * weight;
    if (!FiniteNonnegative(extracted) ||
        !AddFinite(identity->bucketExtracted, extracted, &identity->bucketExtracted))
    {
        ++identity->bucketInvalid;
        InterlockedIncrement64(&g_invalidSamples);
        return;
    }
    if (!AddFinite(identity->totalExtracted, extracted, &identity->totalExtracted))
    {
        identity->totalPartial = 1;
        InterlockedIncrement64(&g_invalidSamples);
    }
    identity->lastRate = rate;
}

// --- publication --------------------------------------------------------------

static void PublishRender(void)
{
    InterlockedIncrement(&g_renderSequence);
    g_publishedIndex.clear();
    int count = 0;
    for (int i = 0; i < g_identityCount; ++i)
    {
        Identity* identity = &g_identities[i];
        if (!identity->used || !identity->operational || !identity->building) continue;
        if (g_publishedIndex.find(identity->building) < 0)
            g_publishedIndex.put(identity->building, count);
        MineRenderBuilding* out = &g_render[count++];
        // The span and daily tail change at day close or archive adoption,
        // not with the live rate. A moved/reused slot always gets a full copy.
        bool refresh = identity->historyDirty || out->building != identity->building ||
            out->loadState != g_activeLoadState || out->logicalId != identity->logicalId ||
            out->generation != identity->generation;
        out->totalExtracted = identity->totalExtracted;
        out->lastRate = identity->lastRate;
        out->totalPartial = identity->totalPartial;
        if (!refresh && out->unitKind == identity->unitKind && out->maxRate == identity->maxRate &&
            out->firstYear == identity->firstYear && out->firstDay == identity->firstDay) continue;
        identity->historyDirty = false;
        out->building = identity->building;
        out->loadState = g_activeLoadState;
        out->logicalId = identity->logicalId;
        out->generation = identity->generation;
        out->depositType = identity->depositType;
        out->unitKind = identity->unitKind;
        out->firstYear = identity->firstYear;
        out->firstDay = identity->firstDay;
        out->maxRate = identity->maxRate;
        _snprintf_s(out->displayId, sizeof(out->displayId), _TRUNCATE, "M%04d",
                    identity->logicalId);
        CopyFixed(identity->definition, out->definition, sizeof(out->definition));
        CopyFixed(identity->resource, out->resource, sizeof(out->resource));
        CopyFixed(g_activeEpoch, out->epoch, sizeof(out->epoch));
        int dayCount = identity->dayCount;
        if (dayCount < 0) dayCount = 0;
        if (dayCount > MINE_HISTORY_RENDER_DAYS) dayCount = MINE_HISTORY_RENDER_DAYS;
        out->dayCount = dayCount;
        for (int d = 0; d < dayCount; ++d) out->days[d] = identity->days[d];
        out->span = identity->span;
    }
    g_renderCount = count;
    MemoryBarrier();
    InterlockedIncrement(&g_renderSequence);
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

static void PublishIdentitySeed(void)
{
    InterlockedIncrement(&g_identitySeed.sequence);
    g_identitySeed.request = g_reporter.request;
    g_identitySeed.count = g_reporter.identityCount;
    g_identitySeed.nextLogicalId = g_reporter.nextLogicalId;
    memcpy(g_identitySeed.identities, g_reporter.identities,
           sizeof(g_reporter.identities[0]) * (size_t)g_reporter.identityCount);
    MemoryBarrier();
    InterlockedIncrement(&g_identitySeed.sequence);
}

static bool BeginArchiveSeed(void)
{
    HistoryPersistenceLane lane = MinePersistenceLane();
    if (!HistoryPersistenceBeginArchive(&lane, g_reporter.folder, &g_reporter.archive))
        return false;
    if (g_reporter.archive.orderInferred && g_host && g_host->log)
        g_host->log("stats mine: the file times of %s are not the originals; sessions from before "
                    "epochs carried a date are ordered by the days they cover", g_reporter.folder);
    InterlockedIncrement(&g_archiveSeed.sequence);
    g_archiveSeed.request = g_reporter.request;
    g_archiveSeed.count = 0;
    g_archiveSeed.summaryCount = 0;
    g_reporter.archiveLoading = 1;
    return true;
}

static void FinishArchiveSeed(void)
{
    if (!g_reporter.archiveLoading) return;
    g_reporter.archiveLoading = 0;
    MemoryBarrier();
    InterlockedIncrement(&g_archiveSeed.sequence);
}

static int CompareArchivedRows(const ArchivedRow* left, const ArchivedRow* right)
{
    if (left->year != right->year) return left->year < right->year ? -1 : 1;
    if (left->day != right->day) return left->day < right->day ? -1 : 1;
    return strcmp(left->epoch, right->epoch);
}

static bool BuildArchivedRow(const HistoryPersistenceRow* source, ArchivedRow* row)
{
    if (!source || !row || source->resourceCount != 1) return false;
    memset(row, 0, sizeof(*row));
    row->logicalId = source->logicalId;
    row->generation = source->generation;
    row->year = source->year;
    row->day = source->day;
    // The shared parser promotes accepted partial rows to complete for the
    // storage/station render contract. Mine retains the persisted partial flag.
    row->complete = source->partial ? 0 : source->complete;
    row->partial = source->partial;
    row->unitKind = source->resources[0].unitKind;
    row->extracted = source->resources[0].quantity;
    row->maxRate = source->resources[0].capacity;
    return CopyFixed(source->epoch, row->epoch, sizeof(row->epoch)) &&
           CopyFixed(source->definition, row->definition, sizeof(row->definition)) &&
           CopyFixed(source->resources[0].name, row->resource, sizeof(row->resource));
}

static bool ValidArchivedRow(const HistoryPersistenceRow* row)
{
    ArchivedRow unused;
    return BuildArchivedRow(row, &unused);
}

static bool AddArchiveRow(const HistoryPersistenceRow* source, int sourceRank)
{
    ArchivedRow candidate;
    if (!BuildArchivedRow(source, &candidate)) return false;
    if (!HistoryPersistenceProjectRow(&g_reporter.projection, sourceRank,
                                      candidate.year, candidate.day)) return true;
    // The survey only settles which session owns which day.
    if (!g_reporter.archive.replaying) return true;
    const HistoryPersistenceIdentity* currentIdentity = NULL;
    for (int i = 0; i < g_reporter.identityCount; ++i)
        if (g_reporter.identities[i].logicalId == source->logicalId &&
            g_reporter.identities[i].generation == source->generation)
        { currentIdentity = &g_reporter.identities[i]; break; }
    // Old generations remain in append-only JSONL files but cannot be adopted
    // by the current exact identity sidecar.
    if (!currentIdentity) return true;
    int depositType = 0;
    char definition[MINE_DEFINITION_CAPACITY], resource[MINE_RESOURCE_CAPACITY];
    if (!DecodeIdentityDefinition(currentIdentity->definition, &depositType,
                                  definition, sizeof(definition),
                                  resource, sizeof(resource)) ||
        strcmp(candidate.definition, definition) != 0 ||
        strcmp(candidate.resource, resource) != 0)
        return false;
    int duplicate = -1;
    for (int i = 0; i < g_archiveSeed.count; ++i)
        if (g_archiveSeed.rows[i].logicalId == source->logicalId &&
            g_archiveSeed.rows[i].generation == source->generation &&
            g_archiveSeed.rows[i].year == source->year &&
            g_archiveSeed.rows[i].day == source->day &&
            strcmp(g_archiveSeed.rows[i].epoch, source->epoch) == 0)
        { duplicate = i; break; }
    ArchivedSummary* summary = NULL;
    for (int i = 0; i < g_archiveSeed.summaryCount; ++i)
        if (g_archiveSeed.summaries[i].logicalId == source->logicalId &&
            g_archiveSeed.summaries[i].generation == source->generation)
        { summary = &g_archiveSeed.summaries[i]; break; }
    if (!summary)
    {
        if (g_archiveSeed.summaryCount >= MINE_HISTORY_MAX_BUILDINGS) return false;
        summary = &g_archiveSeed.summaries[g_archiveSeed.summaryCount++];
        memset(summary, 0, sizeof(*summary));
        summary->logicalId = source->logicalId;
        summary->generation = source->generation;
    }
    long long incoming = 0;
    if (!Ordinal(candidate.year, candidate.day, &incoming)) return false;
    if (!summary->sourceValid || sourceRank != summary->sourceRank)
    {
        // The replay runs from the oldest session to the newest, so ranks fall.
        if (summary->sourceValid && sourceRank > summary->sourceRank) return false;
        summary->sourceValid = 1;
        summary->sourceRank = sourceRank;
        summary->lastOrdinal = -1;
    }
    else if (incoming < summary->lastOrdinal)
        return false;
    if (incoming == summary->lastOrdinal)
    {
        double withoutDuplicate = summary->totalExtracted -
            summary->lastExtracted;
        if (!FiniteNonnegative(withoutDuplicate) ||
            !AddFinite(withoutDuplicate, candidate.extracted, &summary->totalExtracted))
            return false;
        summary->partialRows += candidate.partial - summary->lastPartial;
        if (summary->partialRows < 0) return false;
        summary->totalPartial = summary->partialRows != 0;
        summary->lastExtracted = candidate.extracted;
        summary->lastPartial = candidate.partial;
        if (duplicate >= 0) g_archiveSeed.rows[duplicate] = candidate;
        return true;
    }
    if (!AddFinite(summary->totalExtracted, candidate.extracted, &summary->totalExtracted))
        return false;
    summary->partialRows += candidate.partial;
    summary->totalPartial = summary->partialRows != 0;
    summary->lastOrdinal = incoming;
    summary->lastExtracted = candidate.extracted;
    summary->lastPartial = candidate.partial;
    long long current = 0;
    if (!summary->firstSeen ||
        (Ordinal(candidate.year, candidate.day, &incoming) &&
         Ordinal(summary->firstYear, summary->firstDay, &current) && incoming < current))
    {
        summary->firstSeen = 1;
        summary->firstYear = candidate.year;
        summary->firstDay = candidate.day;
    }
    // EVERY projected archive row reaches the ring - including the ones the
    // retention just below is about to drop, which are precisely the rows
    // the long view is made of. `valid` is 1 for the same reason the seed's own
    // replay sets extractedValid = 1: a row only got persisted because the day
    // produced a value, so an archived row is by construction a measured day.
    MineSpanRingAdd(&summary->span, candidate.year, candidate.day, 1,
                    candidate.extracted);
    int retained = 0;
    int oldest = -1;
    for (int i = 0; i < g_archiveSeed.count; ++i)
        if (g_archiveSeed.rows[i].logicalId == source->logicalId &&
            g_archiveSeed.rows[i].generation == source->generation)
        {
            ++retained;
            if (oldest < 0 || CompareArchivedRows(&g_archiveSeed.rows[i],
                                                   &g_archiveSeed.rows[oldest]) < 0)
                oldest = i;
        }
    if (retained < MINE_HISTORY_RENDER_DAYS)
    {
        if (g_archiveSeed.count >= MINE_ARCHIVE_ROW_CAPACITY) return false;
        g_archiveSeed.rows[g_archiveSeed.count++] = candidate;
    }
    else if (oldest >= 0 && CompareArchivedRows(&candidate, &g_archiveSeed.rows[oldest]) > 0)
        g_archiveSeed.rows[oldest] = candidate;
    return true;
}

static void PumpArchiveSeed(void)
{
    if (!g_reporter.archiveLoading) return;
    HistoryPersistenceLane lane = MinePersistenceLane();
    for (int lines = 0; lines < HISTORY_PERSISTENCE_ARCHIVE_LINES_PER_PUMP; ++lines)
    {
        int result = HistoryPersistenceReadArchiveLine(&g_reporter.archive);
        bool survey = !g_reporter.archive.replaying;
        if (result == 0)
        {
            if (g_reporter.archive.replaying) { PublishIdentitySeed(); FinishArchiveSeed(); return; }
            HistoryPersistenceBeginReplay(&g_reporter.archive, &g_reporter.projection);
            continue;
        }
        // A row that is torn or makes no sense costs that row, and a file that cannot be
        // read costs that file. Whose rows they are is settled by the identity table,
        // which was checked before any of them was opened.
        HistoryPersistenceRow row;
        bool parsed = result > 0 &&
            HistoryPersistenceParseSchema1Row(&lane, g_reporter.archive.line,
                                              g_reporter.archive.lineLength, &row);
        if (result < 0) HistoryPersistenceCloseArchive(&g_reporter.archive);
        if (parsed && survey &&
            HistoryPersistenceNoteArchivedRow(g_reporter.identities, g_reporter.identityCount,
                                              &g_reporter.nextLogicalId, &row))
            g_reporter.sidecarDirty = 1;
        if ((!parsed || !AddArchiveRow(&row, g_reporter.archive.currentFileRank)) && survey)
        {
            InterlockedExchange(&g_archiveHealthy, 0);
            InterlockedIncrement64(&g_ioErrors);
        }
    }
}

// Retried on every pump until it succeeds: rows go on being appended meanwhile, and the
// table must catch up with them.
static void FlushSidecar(void)
{
    if (!g_reporter.sidecarDirty) return;
    HistoryPersistenceLane lane = MinePersistenceLane();
    if (HistoryPersistenceSaveSidecar(&lane, g_reporter.folder, g_reporter.identities,
                                      g_reporter.identityCount, g_reporter.nextLogicalId))
        g_reporter.sidecarDirty = 0;
    else
    {
        InterlockedExchange(&g_archiveHealthy, 0);
        InterlockedIncrement64(&g_ioErrors);
    }
}

static void PumpIdentityEvents(void)
{
    HistoryPersistenceLane lane = MinePersistenceLane();
    for (int count = 0; count < 512; ++count)
    {
        LONG read = g_identityEventRead;
        if (read == InterlockedCompareExchange(&g_identityEventWrite, 0, 0)) break;
        IdentityEventSlot* slot = &g_identityEvents[read & (MINE_IDENTITY_EVENT_CAPACITY - 1)];
        if (!InterlockedCompareExchange(&slot->ready, 0, 0)) break;
        IdentityEvent event = slot->event;
        char canonical[MINE_FOLDER_CAPACITY] = {};
        if (event.loadState == g_reporter.loadState &&
            HistoryPersistenceResolveFolder(&lane, event.folder, canonical, sizeof(canonical)) &&
            strcmp(canonical, g_reporter.folder) == 0)
        {
            if (HistoryPersistenceMergeIdentity(g_reporter.identities, &g_reporter.identityCount,
                                                MINE_HISTORY_MAX_BUILDINGS,
                                                &g_reporter.nextLogicalId, &event.identity,
                                                event.replacedLogicalId)) g_reporter.sidecarDirty = 1;
        }
        MemoryBarrier();
        InterlockedExchange(&slot->ready, 0);
        InterlockedExchange(&g_identityEventRead, read + 1);
    }
    FlushSidecar();
}

// Appends what the collector has closed.
static void WriteClosedRows(int limit)
{
    HistoryPersistenceAppendRows(MinePersistenceLane(), g_persistenceRing, MINE_PERSISTENCE_RING_CAPACITY,
                                 &g_persistenceRead, &g_persistenceWrite, limit,
        [](const PersistenceRowSlot& slot) { return &slot.row; },
        [](const PersistenceRowSlot& slot, bool ok, const char*) {
            if (!ok)
            {
                InterlockedExchange(&g_archiveHealthy, 0);
                InterlockedIncrement64(&g_ioErrors);
                if (g_host && g_host->log)
                    g_host->log("stats mine: archive write failed for %s/%s",
                                slot.row.folder, slot.row.epoch);
            }
        });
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
    if (!CopyContextRequest(&request) || !request.request ||
        request.request == g_reporter.request ||
        (request.request == g_adoptRetryRequest && GetTickCount64() < g_adoptRetryAt)) return;
    HistoryPersistenceLane lane = MinePersistenceLane();
    // The collector closed the last context before it asked for this one. All of it goes
    // to disk first: what is read below decides which ids are free.
    PumpIdentityEvents();
    WriteClosedRows(MINE_PERSISTENCE_RING_CAPACITY);
    HistoryPersistenceCloseArchive(&g_reporter.archive);
    FinishArchiveSeed();
    memset(&g_reporter, 0, sizeof(g_reporter));
    g_reporter.archive.file = INVALID_HANDLE_VALUE;
    g_reporter.request = request.request;
    g_reporter.loadState = lane.loadState = request.loadState;
    HistoryPersistenceInitProjection(&g_reporter.projection, request.year, request.day);
    InterlockedExchange(&g_archiveHealthy, 1); // of this context, not of the last one
    if (!HistoryPersistenceResolveFolder(&lane, request.folder,
                                         g_reporter.folder, sizeof(g_reporter.folder)))
    {
        RetryContext(&request);
        return;
    }
    HistoryPersistenceSidecarState sidecar = HISTORY_SIDECAR_UNREADABLE;
    if (!HistoryPersistenceLoadSidecar(&lane, g_reporter.folder, g_reporter.identities,
                                       MINE_HISTORY_MAX_BUILDINGS,
                                       &g_reporter.identityCount,
                                       &g_reporter.nextLogicalId, &sidecar))
    {
        InterlockedExchange(&g_archiveHealthy, 0);
        InterlockedIncrement64(&g_ioErrors);
    }
    if (sidecar != HISTORY_SIDECAR_VALID)
    {
        if (!HistoryPersistenceIsolateIdentities(&lane, g_reporter.folder, sidecar,
                                                 &g_reporter.nextLogicalId))
        {
            RetryContext(&request);
            return;
        }
        if ((sidecar == HISTORY_SIDECAR_CORRUPT || g_reporter.nextLogicalId > 1) &&
            g_host && g_host->log)
            g_host->log("stats mine: identity table for %s is %s; earlier rows are kept on disk but "
                        "not shown, new identities start at M%04d", g_reporter.folder,
                        sidecar == HISTORY_SIDECAR_CORRUPT ? "corrupt" : "missing",
                        g_reporter.nextLogicalId);
    }
    // Both seeds are published when the archive has been replayed; see PumpArchiveSeed.
    if (!BeginArchiveSeed()) RetryContext(&request);
}
} // namespace

// --- public API ---------------------------------------------------------------

// --- Span ring -----------------------------------------------------------------
// The mine lane's full-span binned history. Structurally the same as the
// warehouse ring in storage_span_ring.cpp and deliberately NOT shared with it:
// that one carries 128 resource series per bucket and this one carries a single
// scalar, so reusing it would spend 3096 bytes a frame to store 32 bytes of
// data. The two rules that could actually DRIFT between lanes - which bucket
// width a span gets, and what an average divides by - are not duplicated here.
// Both come from history_binning, the same functions the warehouse, station and
// factory lanes call, so all four agree how coarse a given range is.

namespace
{

void MineSpanMergeInto(MineSpanBucket* target, const MineSpanBucket* source)
{
    target->observedDays += source->observedDays;
    target->observations += source->observations;
    target->extractedTotal += source->extractedTotal;
    long long targetOrdinal = (long long)target->year * 365 + target->day;
    long long sourceOrdinal = (long long)source->year * 365 + source->day;
    if (source->observedDays > 0 && sourceOrdinal < targetOrdinal)
    {
        target->year = source->year;
        target->day = source->day;
    }
    if (source->lastOrdinal > target->lastOrdinal) target->lastOrdinal = source->lastOrdinal;
}

// Double the width and merge in place: bucket b becomes bucket b/2. Absolute
// indices and power-of-two widths make that an identity, not an approximation,
// which is why this ring never has to reread the archive to get coarser.
void MineSpanWiden(MineSpanRing* ring)
{
    ring->bucketWidth *= 2;
    int out = 0;
    for (int in = 0; in < ring->count; ++in)
    {
        long long merged = ring->buckets[in].bucket / 2;
        if (out > 0 && ring->buckets[out - 1].bucket == merged)
        {
            MineSpanMergeInto(&ring->buckets[out - 1], &ring->buckets[in]);
            continue;
        }
        if (out != in) ring->buckets[out] = ring->buckets[in];
        ring->buckets[out].bucket = merged;
        ++out;
    }
    for (int slot = out; slot < ring->count; ++slot)
        memset(&ring->buckets[slot], 0, sizeof(ring->buckets[slot]));
    ring->count = out;
}

// Coarsen to whatever the SHARED planner says a full-span view of this archive
// needs. Choosing the width from how many buckets happen to be OCCUPIED would
// keep more detail on a gappy archive and make the resolution depend on where
// the gaps are, so two mines with the same first and last day would draw at
// different resolutions and nobody could predict which. It also guarantees the
// ring cannot fill, because the planner bounds the bucket count by the budget.
void MineSpanWidenToPlan(MineSpanRing* ring)
{
    HistoryBinningPlan plan;
    if (!HistoryBinningPlanRange(ring->durableStartOrdinal, ring->durableEndOrdinal,
                                 -1, -1, MINE_HISTORY_SPAN_FRAMES, &plan))
        return;
    while (ring->bucketWidth < plan.bucketWidth && ring->bucketWidth <= (1LL << 40))
        MineSpanWiden(ring);
}

int MineSpanSlotFor(MineSpanRing* ring, long long ordinal)
{
    long long index = ordinal / ring->bucketWidth;
    int insert = 0;
    while (insert < ring->count && ring->buckets[insert].bucket < index) ++insert;
    if (insert < ring->count && ring->buckets[insert].bucket == index) return insert;
    if (ring->count >= MINE_HISTORY_SPAN_FRAMES) return -1;
    for (int slot = ring->count; slot > insert; --slot)
        ring->buckets[slot] = ring->buckets[slot - 1];
    memset(&ring->buckets[insert], 0, sizeof(ring->buckets[insert]));
    ring->buckets[insert].bucket = index;
    ++ring->count;
    return insert;
}

} // namespace

void MineSpanRingAdd(MineSpanRing* ring, int year, int day, int valid, double extracted)
{
    if (!ring || year < 0 || day < 0) return;
    long long ordinal = (long long)year * 365 + day;
    if (ring->bucketWidth < 1) ring->bucketWidth = 1;
    if (ring->count == 0)
    {
        ring->durableStartOrdinal = ordinal;
        ring->durableEndOrdinal = ordinal;
    }
    else if (ordinal <= ring->durableEndOrdinal) return;   // see the header
    ring->durableEndOrdinal = ordinal;
    MineSpanWidenToPlan(ring);
    int slot = MineSpanSlotFor(ring, ordinal);
    if (slot < 0) return;
    MineSpanBucket* bucket = &ring->buckets[slot];
    if (bucket->observedDays == 0 || ordinal < (long long)bucket->year * 365 + bucket->day)
    {
        bucket->year = year;
        bucket->day = day;
    }
    if (ordinal > bucket->lastOrdinal) bucket->lastOrdinal = (int)ordinal;
    ++bucket->observedDays;
    // UNKNOWN IS NOT ZERO. A day the collector could not integrate counts toward
    // the days the bucket COVERS and toward nothing else, so the average stays an
    // average over the days actually measured. Averaging it in as a zero would
    // read as "the mine stopped", which is a different claim from "we were not
    // watching" and the one thing a mine chart must not confuse.
    if (!valid || !FiniteNonnegative(extracted)) return;
    ++bucket->observations;
    bucket->extractedTotal += extracted;
}

bool MineSpanRingValue(const MineSpanBucket* bucket, double* extracted)
{
    if (!bucket || bucket->observations <= 0) return false;
    double average = HistoryBinningAverage(bucket->extractedTotal,
                                           bucket->observations, -1.0);
    if (!FiniteNonnegative(average)) return false;
    if (extracted) *extracted = average;
    return true;
}

bool MineSpanRingSelfTest(void)
{
    static MineSpanRing ring;
    const long long kFirst = 730;
    const long long kLast = 1129;
    memset(&ring, 0, sizeof(ring));

    // Every third day is UNMEASURED (the collector could not integrate it) and
    // days 900..959 are missing entirely, so the fixture exercises both "covered
    // but not measured" and "no day landed here at all".
    for (long long ordinal = kFirst; ordinal <= kLast; ++ordinal)
    {
        if (ordinal >= 900 && ordinal <= 959) continue;
        int valid = (ordinal % 3) != 0 ? 1 : 0;
        MineSpanRingAdd(&ring, (int)(ordinal / 365), (int)(ordinal % 365), valid,
                        (double)(ordinal % 97));
    }
    if (ring.bucketWidth != 8) return false;
    if (ring.durableStartOrdinal != kFirst || ring.durableEndOrdinal != kLast) return false;

    // THE LOAD-BEARING CHECK: rebuild every bucket from scratch AT THE FINAL
    // WIDTH and require the incrementally-merged ring to equal it EXACTLY.
    // Fixture values are small integers so the sums are exact in double and no
    // tolerance can hide a day that went missing in a merge.
    int expected = 0;
    for (long long bucket = kFirst / 8; bucket <= kLast / 8; ++bucket)
    {
        double total = 0.0;
        int observations = 0;
        int observedDays = 0;
        long long firstOrdinal = -1;
        for (long long ordinal = bucket * 8; ordinal < (bucket + 1) * 8; ++ordinal)
        {
            if (ordinal < kFirst || ordinal > kLast) continue;
            if (ordinal >= 900 && ordinal <= 959) continue;
            ++observedDays;
            if (firstOrdinal < 0) firstOrdinal = ordinal;
            if ((ordinal % 3) == 0) continue;
            ++observations;
            total += (double)(ordinal % 97);
        }
        const MineSpanBucket* found = NULL;
        for (int slot = 0; slot < ring.count; ++slot)
            if (ring.buckets[slot].bucket == bucket) { found = &ring.buckets[slot]; break; }
        // Rule 6: a bucket nothing landed in is ABSENT, not an empty slot.
        if (observedDays == 0) { if (found) return false; continue; }
        ++expected;
        if (!found || found->observedDays != observedDays ||
            found->observations != observations ||
            found->extractedTotal != total) return false;
        if ((long long)found->year * 365 + found->day != firstOrdinal) return false;
        // Rule 5: the divisor is the days OBSERVED, never the days covered and
        // never the bucket width. A third of these days were unmeasured, so
        // dividing by observedDays would under-report every mine by a third.
        double average = 0.0;
        if (observations > 0)
        {
            if (!MineSpanRingValue(found, &average)) return false;
            if (average != total / (double)observations) return false;
        }
        else if (MineSpanRingValue(found, &average)) return false;
    }
    if (ring.count != expected) return false;
    for (int slot = 1; slot < ring.count; ++slot)
        if (ring.buckets[slot].bucket <= ring.buckets[slot - 1].bucket) return false;

    // A day already folded in cannot be folded in twice.
    int beforeDays = ring.buckets[ring.count - 1].observedDays;
    double beforeTotal = ring.buckets[ring.count - 1].extractedTotal;
    MineSpanRingAdd(&ring, (int)(kLast / 365), (int)(kLast % 365), 1, 5.0);
    if (ring.buckets[ring.count - 1].observedDays != beforeDays ||
        ring.buckets[ring.count - 1].extractedTotal != beforeTotal) return false;

    // A bucket whose every day was unmeasured stays absent rather than claiming
    // a mine that extracted nothing.
    memset(&ring, 0, sizeof(ring));
    for (long long ordinal = 0; ordinal < 4; ++ordinal)
        MineSpanRingAdd(&ring, 0, (int)ordinal, 0, 0.0);
    if (ring.count != 4) return false;
    double unused = 0.0;
    for (int slot = 0; slot < ring.count; ++slot)
        if (MineSpanRingValue(&ring.buckets[slot], &unused)) return false;
    return true;
}


bool MineHistoryAssociateSave(const char* sourceFolder, const char* destinationFolder,
                               long long sourceState)
{
    if (!g_enabled || !g_host || !g_host->baseDir) return false;
    HistoryPersistenceLane lane = MinePersistenceLane();
    char lineage[MINE_FOLDER_CAPACITY] = {};
    if (!HistoryPersistenceAssociateSave(&lane, sourceFolder, destinationFolder,
                                         lineage, sizeof(lineage), sourceState)) return false;
    // The open context's folder may just have been promoted. Its name may also have gone to
    // another republic, which it does not follow.
    if (g_reporter.loadState &&
        HistoryPersistenceResolveFolder(&lane, g_reporter.folder, lineage, sizeof(lineage)))
        CopyFixed(lineage, g_reporter.folder, sizeof(g_reporter.folder));
    return true;
}

void MineHistoryReporterPump(void)
{
    if (!g_enabled) return;
    ReporterAdoptContext();
    PumpArchiveSeed();
    PumpIdentityEvents();
    WriteClosedRows(512);
}

bool MineHistoryInit(const TsmHost* host, const MineHistoryConfig* config)
{
    if (!config) return false;
    g_config = *config;
    g_enabled = config->enabled != 0;
    if (!g_enabled) return true;
    if (!host || !host->baseDir) return false;
    g_host = host;
    if (!g_config.mineType) g_config.mineType = 7;
    if (!g_config.depositMask) g_config.depositMask = MINE_DEPOSIT_MASK_ORE_GRAVEL;
    if (!g_config.recipeEntrySize || g_config.recipeEntrySize > 0x100)
        g_config.recipeEntrySize = 0x10;
    if (!g_config.storageRecordStride) g_config.storageRecordStride = 0xE0;
    if (!g_config.storageEntryStride) g_config.storageEntryStride = 0x10;
    if (!g_config.storageRecordCap || g_config.storageRecordCap > 1024)
        g_config.storageRecordCap = 64;
    if (!g_config.rateModelSamples) g_config.rateModelSamples = 600;
    MineHistoryReset();
    return true;
}

void MineHistoryReset(void)
{
    if (!g_enabled) return;
    HistoryPersistenceCloseArchive(&g_reporter.archive);
    memset(g_samples, 0, sizeof(g_samples));
    ResetIdentities();
    memset(g_render, 0, sizeof(g_render));
    memset(&g_dispatch, 0, sizeof(g_dispatch));
    memset(g_persistenceRing, 0, sizeof(g_persistenceRing));
    memset(g_identityEvents, 0, sizeof(g_identityEvents));
    memset(&g_contextRequest, 0, sizeof(g_contextRequest));
    memset(&g_identitySeed, 0, sizeof(g_identitySeed));
    memset(&g_archiveSeed, 0, sizeof(g_archiveSeed));
    memset(&g_reporter, 0, sizeof(g_reporter));
    g_reporter.archive.file = INVALID_HANDLE_VALUE;
    g_dispatchOpen = 0;
    g_dispatchCount = 0;
    g_overflowLogged = 0;
    g_publishedIndex.clear();
    g_renderCount = 0;
    g_renderSequence = 0;
    g_nextLogicalId = 1;
    g_persistenceWrite = g_persistenceRead = 0;
    g_identityEventWrite = g_identityEventRead = 0;
    g_nextContextRequest = 0;
    g_adoptedIdentityRequest = 0;
    g_adoptedArchiveRequest = 0;
    g_adoptRetryAt = 0;
    g_adoptRetryRequest = 0;
    g_identityReady = 0;
    g_archiveReady = 0;
    g_droppedRows = g_ioErrors = 0;
    g_archiveHealthy = 1;
    g_activeLoadState = 0;
    g_activeFolder[0] = g_activeEpoch[0] = 0;
    g_dateValid = g_pendingGap = 0;
    g_year = g_day = 0;
    g_liveCount = 0;
    g_stockCanaryTick = 0;
    g_lastRate = g_lastMaxRate = 0.0;
    // Canary counters deliberately survive a reset: a tripped canary is a
    // process-lifetime verdict about the offsets, not about one save.
}

void MineHistoryBeginDispatch(const MineDispatchContext* context)
{
    if (!g_enabled) return;
    g_dispatchOpen = 0;
    g_dispatchCount = 0;
    if (InterlockedCompareExchange(&g_canaryTripped, 0, 0)) return;
    if (!context || !context->contextSettled || !context->loadState ||
        !SafeComponent(context->folder, sizeof(context->folder)) ||
        !SafeComponent(context->epoch, sizeof(context->epoch))) return;
    g_dispatch = *context;
    bool loadChanged = g_activeLoadState != context->loadState;
    bool epochChanged = g_activeEpoch[0] && strcmp(g_activeEpoch, context->epoch) != 0;
    if (loadChanged || epochChanged)
    {
        // Save reload / rebuild seam. Everything in flight closes partial; archive
        // adoption then restores the selected branch prefix before live collection.
        for (int i = 0; i < MINE_HISTORY_MAX_BUILDINGS; ++i) CloseBucket(&g_identities[i], 1);
        ResetIdentities();
        g_nextLogicalId = 1;
        g_identityReady = 0;
        g_archiveReady = 0;
        g_overflowLogged = 0;
        g_activeLoadState = context->loadState;
        CopyFixed(context->folder, g_activeFolder, sizeof(g_activeFolder));
        CopyFixed(context->epoch, g_activeEpoch, sizeof(g_activeEpoch));
        g_dateValid = g_pendingGap = 0;
        InterlockedIncrement(&g_renderSequence);
        g_publishedIndex.clear();
        g_renderCount = 0;
        MemoryBarrier();
        InterlockedIncrement(&g_renderSequence);
        PublishContextRequest(context->folder, context->loadState, context->year, context->day);
    }
    AdoptIdentitySeed();
    AdoptArchiveSeed();
    if (!g_identityReady || !g_archiveReady) return;
    PrepareDate(context->year, context->day);
    for (int i = 0; i < g_identityCount; ++i) g_identities[i].sample = NULL;
    g_liveCount = 0;
    g_dispatchOpen = 1;
}

void MineHistoryObserveBuilding(void* building, void* guardedTypeDescriptor, int primaryType)
{
    if (!g_enabled || !InterlockedCompareExchange(&g_dispatchOpen, 0, 0)) return;
    if (primaryType != (int)g_config.mineType)
    {
        MineHistoryObserveBuildingTypeChange(building, primaryType);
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
            ++g_liveCount;
            known->sample = &known->held;
            known->lastSeenTick = g_dispatch.observationTick;
            known->missedScans = 0;
            return;
        }
    }
    Sample local;
    if (!ReadSample(building, guardedTypeDescriptor, primaryType, &local))
    {
        // It cannot be read, but it is still there.
        for (int i = g_byAddress.find(building); i >= 0; i = g_byAddress.next(i))
            if (g_identities[i].building == building)
            {
                g_identities[i].held.building = NULL;
                g_identities[i].lastSeenTick = g_dispatch.observationTick;
            }
        return;
    }

    // V10 canary, throttled: one mine's on-site store checked every N ticks.
    if (g_config.stockCanaryEveryTicks && local.operational &&
        g_dispatch.observationTick - g_stockCanaryTick >=
            (long long)g_config.stockCanaryEveryTicks)
    {
        g_stockCanaryTick = g_dispatch.observationTick;
        InterlockedIncrement64(&g_stockChecks);
        if (!StockPlausible((const unsigned char*)building) &&
            InterlockedIncrement64(&g_stockImplausible) >= 8)
            TripCanary("on_site_store_scan_implausible");
    }

    if (!local.operational)
    {
        // Only a mine that already has a history needs its slot kept current. A
        // construction site gets one when it opens, and a demolished husk never does.
        Identity* identity = FindIdentity(&local, false, NULL);
        // A husk still in the building list must not speak for the mine that has since
        // replaced it on the same spot.
        if (identity && identity->building && identity->building != building &&
            (identity->operational ||
             identity->lastSeenTick == g_dispatch.observationTick)) return;
        if (identity) UpdateIdentity(identity, &local, 0);
        return;
    }
    if (g_dispatchCount >= MINE_HISTORY_MAX_SAMPLES ||
        (g_dispatchCount >= MINE_HISTORY_MAX_BUILDINGS && !FindIdentity(&local, false, NULL)))
    {
        RecordUntracked();
        return;
    }
    g_samples[g_dispatchCount++] = local;
}

void MineHistoryObserveBuildingTypeChange(void* building, int primaryType)
{
    if (!g_enabled || !InterlockedCompareExchange(&g_dispatchOpen, 0, 0) ||
        primaryType == (int)g_config.mineType || !building) return;
    int i = g_byAddress.find(building);
    if (i >= 0)
    {
        Identity* identity = &g_identities[i];
        g_byAddress.erase(building, i);
        CloseBucket(identity, 1);
        ++identity->generation;
        identity->dayCount = 0;
        identity->totalExtracted = 0.0;
        memset(&identity->span, 0, sizeof(identity->span));
        identity->totalPartial = 0;
        identity->firstSeen = 0;
        identity->operational = 0;
        identity->retired = 1;
        identity->lifecycle = -1;
        identity->building = NULL;
        identity->liveBound = 0;
        PushIdentityEvent(identity, 0);
    }
}

void MineHistoryEndDispatch(void)
{
    if (!g_enabled || !InterlockedCompareExchange(&g_dispatchOpen, 0, 0)) return;
    g_dispatchOpen = 0;
    bool validDate = g_dateValid && g_year == g_dispatch.year && g_day == g_dispatch.day;
    bool paused = _finite(g_dispatch.elapsedWeight) && g_dispatch.elapsedWeight == 0.0;
    bool validWeight = _finite(g_dispatch.elapsedWeight) && g_dispatch.elapsedWeight > 0.0;
    // The claim phase only admits operational buildings. Once no slot can
    // be reclaimed the remaining newcomers need not repeat that scan.
    g_noReclaimable = false;
    for (int i = 0; i < g_dispatchCount; ++i)
    {
        int replacedLogicalId = 0;
        Identity* identity = FindIdentity(&g_samples[i], true, &replacedLogicalId);
        if (!identity) { RecordUntracked(); continue; }
        UpdateIdentity(identity, &g_samples[i], replacedLogicalId);
        identity->held = g_samples[i];
        identity->sample = &identity->held;
    }
    g_liveCount += g_dispatchCount;
    // An aborted walk is evidence of nothing.
    if (paused || validWeight)
        for (int i = 0; i < g_identityCount; ++i)
        {
            Identity* identity = &g_identities[i];
            if (identity->used && identity->lastSeenTick != g_dispatch.observationTick &&
                identity->missedScans < MINE_IDENTITY_STALE_TICKS) ++identity->missedScans;
        }
    if (paused || !validDate) { PublishRender(); return; }
    for (int i = 0; i < g_identityCount; ++i)
    {
        Identity* identity = &g_identities[i];
        if (!identity->used || !identity->operational || !identity->bucketOpen) continue;
        if (!validWeight)
        {
            ++identity->bucketInvalid;
            InterlockedIncrement64(&g_invalidSamples);
            continue;
        }
        const Sample* found = identity->sample;
        AddInterval(identity, found, g_dispatch.elapsedWeight);
        if (!found && identity->missedScans >= MINE_IDENTITY_STALE_TICKS)
        {
            CloseBucket(identity, 1);
            identity->operational = 0;
            identity->retired = 1;
            g_byAddress.erase(identity->building, i);
            identity->building = NULL;
        }
    }
    PublishRender();
}

void MineHistoryAbortDispatch(void)
{
    if (!g_enabled || !InterlockedCompareExchange(&g_dispatchOpen, 0, 0)) return;
    g_dispatch.elapsedWeight = NAN;
    MineHistoryEndDispatch();
}

int MineHistoryCopyBuildingAt(int index, MineRenderBuilding* out, int maxDays)
{
    if (!g_enabled || InterlockedCompareExchange(&g_canaryTripped, 0, 0) || index < 0 || index >= MINE_HISTORY_MAX_BUILDINGS || !out) return 0;
    for (int attempt = 0; attempt < 64; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&g_renderSequence, 0, 0);
        if (before & 1) { YieldProcessor(); continue; }
        const bool found = index < g_renderCount && g_render[index].building;
        if (found) HistoryCopyTail(out, g_render[index], maxDays);
        MemoryBarrier();
        if (before == InterlockedCompareExchange(&g_renderSequence, 0, 0)) return found ? 1 : 0;
    }
    return -1;
}

bool MineHistoryCopyBuildingForPointer(void* building, MineRenderBuilding* out)
{
    if (!g_enabled || !building || !out) return false;
    if (InterlockedCompareExchange(&g_canaryTripped, 0, 0)) return false;
    for (int attempt = 0; attempt < 4; ++attempt)
    {
        LONG before = InterlockedCompareExchange(&g_renderSequence, 0, 0);
        if (before & 1) continue;
        int i = g_publishedIndex.find(building);
        bool found = i >= 0 && i < g_renderCount && g_render[i].building == building;
        if (found) memcpy(out, &g_render[i], sizeof(*out));
        MemoryBarrier();
        LONG after = InterlockedCompareExchange(&g_renderSequence, 0, 0);
        if (before == after && !(after & 1)) return found;
    }
    return false;
}

void MineHistoryGetHealth(MineHistoryHealth* out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->enabled = g_enabled;
    out->dispatchOpen = InterlockedCompareExchange(&g_dispatchOpen, 0, 0);
    out->canaryTripped = InterlockedCompareExchange(&g_canaryTripped, 0, 0);
    out->live = g_liveCount;
    out->published = g_renderCount;
    out->observed = (unsigned long long)InterlockedCompareExchange64(&g_observed, 0, 0);
    out->eligible = (unsigned long long)InterlockedCompareExchange64(&g_eligible, 0, 0);
    out->rejArgs = (unsigned long long)InterlockedCompareExchange64(&g_reject[REJ_ARGS], 0, 0);
    out->rejTypeDesc = (unsigned long long)InterlockedCompareExchange64(&g_reject[REJ_TYPEDESC], 0, 0);
    out->rejType = (unsigned long long)InterlockedCompareExchange64(&g_reject[REJ_TYPE], 0, 0);
    out->rejDepositRead = (unsigned long long)InterlockedCompareExchange64(&g_reject[REJ_DEPOSIT_READ], 0, 0);
    out->rejFields = (unsigned long long)InterlockedCompareExchange64(&g_reject[REJ_FIELDS], 0, 0);
    out->rejGeometry = (unsigned long long)InterlockedCompareExchange64(&g_reject[REJ_GEOMETRY], 0, 0);
    out->rejDescriptorName = (unsigned long long)InterlockedCompareExchange64(&g_reject[REJ_DESCRIPTOR_NAME], 0, 0);
    out->softNameUnreadable = (unsigned long long)InterlockedCompareExchange64(&g_softNameUnreadable, 0, 0);
    out->softNameMismatch = (unsigned long long)InterlockedCompareExchange64(&g_softNameMismatch, 0, 0);
    out->softDemolished = (unsigned long long)InterlockedCompareExchange64(&g_softDemolished, 0, 0);
    out->rateZero = (unsigned long long)InterlockedCompareExchange64(&g_rateZero, 0, 0);
    out->depositSeen = (unsigned)InterlockedCompareExchange(&g_depositSeen, 0, 0);
    out->samples = (unsigned long long)InterlockedCompareExchange64(&g_samplesIntegrated, 0, 0);
    out->producingSamples = (unsigned long long)InterlockedCompareExchange64(&g_producingSamples, 0, 0);
    out->ratedProducing = (unsigned long long)InterlockedCompareExchange64(&g_ratedProducing, 0, 0);
    out->rateOverOne = (unsigned long long)InterlockedCompareExchange64(&g_rateOverOne, 0, 0);
    out->rateOverRating = (unsigned long long)InterlockedCompareExchange64(&g_rateOverRating, 0, 0);
    out->maxRateReadable = (unsigned long long)InterlockedCompareExchange64(&g_maxRateReadable, 0, 0);
    out->maxRateUnreadable = (unsigned long long)InterlockedCompareExchange64(&g_maxRateUnreadable, 0, 0);
    out->stockChecks = (unsigned long long)InterlockedCompareExchange64(&g_stockChecks, 0, 0);
    out->stockImplausible = (unsigned long long)InterlockedCompareExchange64(&g_stockImplausible, 0, 0);
    out->depositSkipped = (unsigned long long)InterlockedCompareExchange64(&g_depositSkipped, 0, 0);
    out->invalidSamples = (unsigned long long)InterlockedCompareExchange64(&g_invalidSamples, 0, 0);
    out->overflows = (unsigned long long)InterlockedCompareExchange64(&g_overflows, 0, 0);
    out->droppedRows = (unsigned long long)InterlockedCompareExchange64(&g_droppedRows, 0, 0);
    out->ioErrors = (unsigned long long)InterlockedCompareExchange64(&g_ioErrors, 0, 0);
    out->archiveHealthy = InterlockedCompareExchange(&g_archiveHealthy, 0, 0);
    out->lastRate = g_lastRate;
    out->lastMaxRate = g_lastMaxRate;
    strncpy_s(out->canary, sizeof(out->canary),
              out->canaryTripped ? g_canary : "", _TRUNCATE);
}

int MineHistoryCanaryTripped(void)
{
    return (int)InterlockedCompareExchange(&g_canaryTripped, 0, 0);
}

bool MineHistorySelfTest(void)
{
    if (!HistoryPersistenceProjectionSelfTest()) return false;
    // Integration arithmetic: an absolute rate times a tick weight, never a
    // second multiply by the recipe rate.
    double bucket = 0.0;
    if (!AddFinite(bucket, 4.2 * 0.5, &bucket) || bucket != 2.1) return false;
    if (!AddFinite(bucket, 4.2 * 0.5, &bucket) || bucket != 4.2) return false;
    // Overflow and NaN must both be refused rather than poisoning a bucket.
    double poisoned = DBL_MAX;
    if (AddFinite(poisoned, DBL_MAX, &poisoned)) return false;
    double negative = 0.0;
    if (AddFinite(negative, -1.0, &negative)) return false;
    // The family gate: ore and gravel in, forestry and water and mod deposits out.
    unsigned mask = MINE_DEPOSIT_MASK_ORE_GRAVEL;
    for (int allowed = 0; allowed <= 3; ++allowed)
        if (((mask >> allowed) & 1u) == 0) return false;
    if (((mask >> 6) & 1u) == 0 || ((mask >> 7) & 1u) == 0) return false;
    if (((mask >> 4) & 1u) != 0 || ((mask >> 8) & 1u) != 0 ||
        ((mask >> 9) & 1u) != 0 || ((mask >> 10) & 1u) != 0) return false;
    // Ordinal / day rollover, so a gap is a gap and not a silent zero.
    long long a = 0, b = 0;
    if (!Ordinal(3, 364, &a) || !Ordinal(4, 0, &b) || b != a + 1) return false;
    if (Ordinal(1, 365, &a) || Ordinal(-1, 0, &a)) return false;
    // The M-1 inert-collector regression, pinned. An EMPTY inline name reads as
    // "unreadable" - and that is exactly what building+0x004 (the SERIALIZED
    // definition name) looks like for a building placed since the last save.
    // ReadSample must count that and carry on; it must never be a rejection.
    // The fixture documents the trigger so the gate cannot quietly come back.
    char probe[MINE_DEFINITION_CAPACITY];
    char decoded[MINE_DEFINITION_CAPACITY];
    memset(probe, 0, sizeof(probe));
    if (ReadInlineName((const unsigned char*)probe, decoded, sizeof(decoded))) return false;
    memcpy(probe, "MIRRORZ_coal_mine", sizeof("MIRRORZ_coal_mine"));
    if (!ReadInlineName((const unsigned char*)probe, decoded, sizeof(decoded)) ||
        strcmp(decoded, "MIRRORZ_coal_mine") != 0) return false;
    // Signatures separate the numeric domains they are built from.
    if (MineSignature("coal_mine", 2, "rawcoal") ==
        MineSignature("coal_mine", 1, "rawcoal")) return false;
    if (MineSignature("coal_mine", 2, "rawcoal") ==
        MineSignature("iron_mine", 2, "rawcoal")) return false;
    Identity exactOnly = {};
    exactOnly.serializationIndex = 58;
    exactOnly.quantizedX = 400;
    exactOnly.quantizedZ = -20;
    exactOnly.signature = MineSignature("coal_mine", 2, "rawcoal");
    if (!ExactAnchor(&exactOnly, 58, 400, -20, exactOnly.signature) ||
        ExactAnchor(&exactOnly, 59, 400, -20, exactOnly.signature)) return false;
    HistoryPersistenceIdentity persisted = {};
    persisted.logicalId = persisted.generation = 1;
    persisted.serializationIndex = 58;
    persisted.quantizedX = 400;
    persisted.quantizedZ = -20;
    persisted.signature = exactOnly.signature;
    if (!EncodeIdentityDefinition("coal_mine", 2, "rawcoal", persisted.definition,
                                  sizeof(persisted.definition)) ||
        !ValidateMineIdentity(&persisted, NULL)) return false;
    HistoryPersistenceRow row = {};
    row.logicalId = row.generation = row.year = 1;
    row.day = 2;
    row.samples = 3;
    row.partial = 1;
    row.resourceCount = 1;
    row.weight = row.completeScanWeight = 4.0;
    strcpy_s(row.epoch, sizeof(row.epoch), "E1");
    strcpy_s(row.definition, sizeof(row.definition), "coal_mine");
    strcpy_s(row.resources[0].name, sizeof(row.resources[0].name), "rawcoal");
    row.resources[0].quantity = 12.5;
    row.resources[0].capacity = 924.0;
    row.resources[0].unitKind = STATS_UNIT_MASS;
    char line[1024] = {};
    size_t lineLength = 0;
    HistoryPersistenceRow parsed = {};
    HistoryPersistenceLane lane = MinePersistenceLane();
    if (!HistoryPersistenceFormatSchema1Row(&lane, &row, line, sizeof(line), &lineLength) ||
        !HistoryPersistenceParseSchema1Row(&lane, line, lineLength, &parsed) ||
        parsed.resourceCount != 1 || parsed.resources[0].quantity != 12.5 ||
        parsed.resources[0].capacity != 924.0 || parsed.resources[0].unitKind != STATS_UNIT_MASS)
        return false;
    ArchivedRow archivedPartial = {};
    if (!BuildArchivedRow(&parsed, &archivedPartial) || archivedPartial.complete ||
        !archivedPartial.partial) return false;
    Identity archiveRing = {};
    MineRenderDay archivedDay = {};
    archivedDay.year = 1;
    archivedDay.day = 2;
    archivedDay.partial = 1;
    archivedDay.extracted = 12.5;
    archivedDay.extractedValid = 1;
    strcpy_s(archivedDay.epoch, sizeof(archivedDay.epoch), "E1");
    PushDay(&archiveRing, &archivedDay);
    PushDay(&archiveRing, &archivedDay);
    if (archiveRing.dayCount != 1 || !HasDay(&archiveRing, 1, 2, "E1")) return false;
    for (int day = MINE_HISTORY_RENDER_DAYS + 1; day >= 1; --day)
    {
        archivedDay.day = day;
        PushDay(&archiveRing, &archivedDay);
    }
    if (archiveRing.dayCount != MINE_HISTORY_RENDER_DAYS || archiveRing.days[0].day != 2 ||
        archiveRing.days[MINE_HISTORY_RENDER_DAYS - 1].day != MINE_HISTORY_RENDER_DAYS + 1)
        return false;
    return true;
}
