// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// Read-only vehicle-registry diagnostic probe. See vehicle_registry_probe.h and
// STATION_SERVED_ALIGHTINGS_DECISION.md / TRANSIT_NATIVE_FIELD_RECON.md sec 3.3.
//
// Structure mirrors the prior STATION_DOCKPROBE: feature-flagged, guarded reads
// via StatsSampleRange inside __try/faultFilter, periodic throttled log lines,
// strictly read-only, and it touches no shipping collector state. It runs inside
// the existing dispatcher post-hook (no new hook site) on the simulation thread.
#include "vehicle_registry_probe.h"
#include "tsm_abi.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "stats_sample_range.h"
#include "stats_index.h"
#include <stdio.h>
#include <string.h>

namespace
{
static const TsmHost* g_host = NULL;
static VehicleRegistryProbeConfig g_config = {};
static volatile long g_disabled = 0;      // first fault permanently disables the lane
static long long g_lastReportTick = -1;   // sim-thread only; throttle bookkeeping

#define VEHPROBE_MAX_SEEN_STATIONS 64
#define VEHPROBE_RAW_DUMP_CAP 12
// Byte-window scan to find the true at-station flag empirically: raw byte VALUES
// of v+0x5F0..+0x607 (24 bytes) for up to K buses associated with a type-1
// passenger station, so at-station (phase!=0) vs en-route (phase==0) samples of
// the same lines can be diffed to spot the byte that flips when a bus stops.
#define VEHPROBE_BYTESCAN_CAP 8
#define VEHPROBE_BYTESCAN_BASE 0x5F0
#define VEHPROBE_BYTESCAN_LEN 24

// Alighting-candidate dump mode: per-consist last-load tracking (keyed by vnorm),
// plus a per-report dump cap so a live load change (dload!=0) prints one line.
#define VEHPROBE_ALIGHT_TRACK_CAP 512
#define VEHPROBE_ALIGHTCAND_CAP 16
struct AlightTrack { void* vehicle; int lastLoad; long long lastTick; };
static AlightTrack g_alightTrack[VEHPROBE_ALIGHT_TRACK_CAP];
static long long g_alightTrackOverflow = 0;
static long long g_alightDumpCount = 0;
static long long g_alightDumpReportTick = -1;

static bool RootReadable(const void* pointer, size_t size)
{
    return pointer && g_host && g_host->readablePtr && g_host->readablePtr(pointer, size) != 0;
}

// Reads a NUL-terminated ASCII definition name out of a game descriptor field.
// Refuses any byte outside 32..126 (the tell of a stale pointer). Guarded.
static bool ReadName(const unsigned char* src, char* out, size_t capacity)
{
    out[0] = 0;
    if (!src || capacity < 2 || !StatsSampleRange(src, capacity)) return false;
    size_t i = 0;
    for (; i + 1 < capacity; i++)
    {
        char c = (char)src[i];
        if (c == 0) break;
        if ((unsigned char)c < 32 || (unsigned char)c > 126) { out[0] = 0; return false; }
        out[i] = c;
    }
    out[i] = 0;
    return i > 0;
}

// Diagnostic: read a building candidate's primary type code
// (building+0x318 -> typeDesc+0x368). Returns -1 if any deref is null/unreadable
// -- i.e. the candidate pointer is not landing on a valid Building*.
static int TypeCodeOf(unsigned char* building)
{
    if (!building || !StatsSampleRange(building + g_config.buildingTypeDescOffset, sizeof(void*)))
        return -1;
    unsigned char* typeDesc = *(unsigned char**)(building + g_config.buildingTypeDescOffset);
    if (!typeDesc || !StatsSampleRange(typeDesc + g_config.typeDescTypeOffset, sizeof(int)))
        return -1;
    return *(int*)(typeDesc + g_config.typeDescTypeOffset);
}

// Onboard passenger count = (v+0x4B0 - v+0x4A8)/8. Caller has already validated
// StatsSampleRange(v, span) covering both fields. Returns -1 if the vector is malformed.
static int ReadLoad(unsigned char* v)
{
    unsigned char* loadBegin = *(unsigned char**)(v + g_config.loadBeginOffset);
    unsigned char* loadEnd   = *(unsigned char**)(v + g_config.loadEndOffset);
    ULONG_PTR lb = (ULONG_PTR)loadBegin, le = (ULONG_PTR)loadEnd;
    if (loadBegin && loadEnd && le >= lb && ((le - lb) % sizeof(void*)) == 0)
    {
        unsigned long long l = (le - lb) / sizeof(void*);
        if (l <= 0x10000) return (int)l;
    }
    return -1;
}

// The whole walk lives in this function so its enclosing __except (in Observe)
// contains no C++ object unwinding. All game dereferences are range-guarded;
// begin/end are snapshotted ONCE before iterating and re-validated per element.
static __declspec(noinline) void WalkRegistry(long long tick)
{
    unsigned char* base = g_config.exeBase;

    // The RVA holds the pointer value (mov rax,[rip+disp]); read the global slot
    // then dereference, exactly like the building/descriptor vectors in stats.cpp.
    const void* beginSlot = base + g_config.registryBeginRva;
    const void* endSlot   = base + g_config.registryEndRva;
    if (!RootReadable(beginSlot, sizeof(void*)) || !RootReadable(endSlot, sizeof(void*)))
    {
        g_host->log("stats VEHPROBE tick=%lld state=registry_slot_unreadable", tick);
        return;
    }

    unsigned char** begin = *(unsigned char***)beginSlot;
    unsigned char** end   = *(unsigned char***)endSlot;
    if (!begin || !end)
    {
        g_host->log("stats VEHPROBE tick=%lld state=registry_null begin=%p end=%p",
                    tick, (void*)begin, (void*)end);
        return;
    }

    ULONG_PTR a = (ULONG_PTR)begin;
    ULONG_PTR b = (ULONG_PTR)end;
    if (b < a || ((b - a) % sizeof(void*)) != 0)
    {
        g_host->log("stats VEHPROBE tick=%lld state=registry_misaligned begin=%p end=%p",
                    tick, (void*)begin, (void*)end);
        return;
    }

    unsigned long long count = (unsigned long long)((b - a) / sizeof(void*));
    if (count > g_config.countCap)
    {
        g_host->log("stats VEHPROBE tick=%lld state=count_over_cap count=%llu cap=%u",
                    tick, count, g_config.countCap);
        return;
    }
    if (count && !RootReadable(begin, (size_t)(b - a)))
    {
        g_host->log("stats VEHPROBE tick=%lld state=array_unreadable count=%llu", tick, count);
        return;
    }

    // Conservative full-object read span for each Vehicle*.
    size_t span = (size_t)g_config.consistChildStateOffset + sizeof(int);
    if ((size_t)g_config.vehicleSize > span) span = (size_t)g_config.vehicleSize;

    long long total = (long long)count;
    long long dockedType1 = 0;
    long long invalidVeh = 0;
    long long detailLines = 0;
    StatsIndex<VEHPROBE_MAX_SEEN_STATIONS> seenStations = {};
    int seenCount = 0;

    // Per-report predicate-stage breakdown (diagnostic): shows which stage of the
    // sec-3.3 station-service predicate collapses to zero.
    long long n528 = 0;        // non-null *(v+0x528)
    long long n538 = 0;        // non-null *(v+0x538)
    long long n5E8 = 0;        // non-null *(v+0x5E8)
    long long nparent = 0;     // non-null *(v+0x398)
    long long nStationSel = 0; // sec-3.3-selected station != null (OLD +0x5E8 path, comparison)
    long long nPhysMatch = 0;  // station != null && physical == station (OLD +0x5E8 path)
    long long n5FD = 0;        // *(uint8*)(v+0x5FD) == 1 (static AT_STATION candidate; runtime-dead)
    long long rawDumped = 0;   // raw sample lines emitted this report
    long long byteScanned = 0; // bytescan lines emitted this report

    for (unsigned long long i = 0; i < count; i++)
    {
        unsigned char* v = begin[i];
        if (!v || !StatsSampleRange(v, span)) { if (v) invalidVeh++; continue; }

        // Raw v-relative candidate fields (all within the validated span read).
        unsigned char* parent  = *(unsigned char**)(v + g_config.parentOffset);          // +0x398
        unsigned char* s528    = *(unsigned char**)(v + g_config.stationFallbackOffset);  // +0x528
        unsigned char* s538    = *(unsigned char**)(v + g_config.stationPrimaryOffset);   // +0x538
        unsigned char* phys5E8 = *(unsigned char**)(v + g_config.physicalOffset);         // +0x5E8
        int childState = *(int*)(v + g_config.consistChildStateOffset);                   // +0x182C
        unsigned char atFlag = *(unsigned char*)(v + g_config.atStationFlagOffset);       // +0x5FD
        if (parent)      nparent++;
        if (s528)        n528++;
        if (s538)        n538++;
        if (phys5E8)     n5E8++;
        if (atFlag == 1) n5FD++;

        // Raw-field sample dump: first K vehicles with ANY non-null candidate,
        // with the type code each candidate pointer resolves to (or -1). This
        // reveals whether these offsets even land on station Building* pointers.
        if (rawDumped < (long long)VEHPROBE_RAW_DUMP_CAP && (s528 || s538 || phys5E8))
        {
            int phaseDump = *(int*)(v + g_config.phaseOffset);
            void* lineDump = *(void**)(v + g_config.lineOffset);
            g_host->log("stats VEHPROBE raw idx=%llu v=%p parent=%p childState=%d at5FD=%d "
                        "s528=%p s538=%p phys5E8=%p phase=%d load=%d line=%d t528=%d t538=%d t5E8=%d",
                        i, (void*)v, (void*)parent, childState, atFlag == 1 ? 1 : 0,
                        (void*)s528, (void*)s538, (void*)phys5E8, phaseDump, ReadLoad(v),
                        lineDump ? 1 : 0, TypeCodeOf(s528), TypeCodeOf(s538), TypeCodeOf(phys5E8));
            rawDumped++;
        }

        // OLD sec-3.3 +0x5E8 physical-match counters (kept ONLY for comparison; do
        // NOT gate docked_type1 -- proven wrong: +0x5E8 is enclosed-building/depot).
        {
            unsigned char* oldStation = NULL;
            unsigned char* oldPhysical = NULL;
            if (!parent)
            {
                oldStation = s538 ? s538 : s528;
                oldPhysical = phys5E8;
            }
            else if (StatsSampleRange(parent, span))
            {
                oldStation = *(unsigned char**)(parent + g_config.stationFallbackOffset);
                oldPhysical = (childState == 0)
                    ? *(unsigned char**)(parent + g_config.physicalOffset)
                    : phys5E8;
            }
            if (oldStation) nStationSel++;
            if (oldStation && oldPhysical == oldStation) nPhysMatch++;
        }

        // Consist-normalized target station (+0x528) and its descriptor/type.
        unsigned char* target = NULL;
        if (parent)
        {
            if (StatsSampleRange(parent, span))
                target = *(unsigned char**)(parent + g_config.stationFallbackOffset); // parent+0x528
        }
        else
        {
            target = s528;                                                            // v+0x528
        }
        unsigned char* typeDesc = NULL;
        int targetType = -1;
        if (target && StatsSampleRange(target + g_config.buildingTypeDescOffset, sizeof(void*)))
        {
            typeDesc = *(unsigned char**)(target + g_config.buildingTypeDescOffset);
            if (typeDesc && StatsSampleRange(typeDesc + g_config.typeDescTypeOffset, sizeof(int)))
                targetType = *(int*)(typeDesc + g_config.typeDescTypeOffset);
        }
        bool targetIsType1 = (targetType == (int)g_config.stationType);

        int phase = *(int*)(v + g_config.phaseOffset);
        int load = ReadLoad(v);
        void* line = *(void**)(v + g_config.lineOffset);

        // BYTE-WINDOW SCAN: for buses whose consist-normalized target is a type-1
        // passenger station, dump the raw byte window so at-station (phase!=0) and
        // en-route (phase==0) samples of the same lines can be diffed to find the
        // true at-station boolean (if one exists distinct from phase). b5FD_dec
        // exposes +0x5FD as a raw decimal in case it holds a non-1 value.
        if (targetIsType1 && byteScanned < (long long)VEHPROBE_BYTESCAN_CAP &&
            StatsSampleRange(v + VEHPROBE_BYTESCAN_BASE, VEHPROBE_BYTESCAN_LEN))
        {
            unsigned char* w = v + VEHPROBE_BYTESCAN_BASE;
            g_host->log("stats VEHPROBE bytescan idx=%llu atstn=%d phase=%d load=%d b5FD_dec=%d "
                        "b5F0..b607=%02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X "
                        "%02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X",
                        i, phase != 0 ? 1 : 0, phase, load, (int)atFlag,
                        w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7],
                        w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15],
                        w[16], w[17], w[18], w[19], w[20], w[21], w[22], w[23]);
            byteScanned++;
        }

        // INTERIM DOCKED PREDICATE (v4): a type-1 passenger target, a servicing
        // phase (+0x594 != 0; 0 = en route), and a valid passenger vector. Phase
        // correlates perfectly with at-station servicing in the v3 data; +0x5FD is
        // runtime-dead. This confirms the naming/pipeline while the true flag is hunted.
        if (!targetIsType1) continue;
        if (phase == 0) continue;   // en route, not at a stop
        if (load < 0) continue;     // malformed passenger vector

        unsigned char* station = target;
        dockedType1++;

        // Distinct-station bookkeeping (bounded, sim-thread-local).
        if (seenCount < VEHPROBE_MAX_SEEN_STATIONS && seenStations.find(station) < 0)
            seenStations.put(station, seenCount++);

        if (detailLines < (long long)g_config.detailLineCap)
        {
            char name[64];
            if (!ReadName(typeDesc + g_config.typeDescNameOffset, name, sizeof(name)))
                strcpy_s(name, sizeof(name), "?");
            int serial = -1;
            if (StatsSampleRange(station + g_config.serializationIndexOffset, sizeof(int)))
                serial = *(int*)(station + g_config.serializationIndexOffset);
            g_host->log("stats VEHPROBE station def=\"%s\" serial=%d building=%p vehicle=%p "
                        "consist_child=%d at5FD=%d phase=%d load=%d line=%d",
                        name, serial, (void*)station, (void*)v,
                        parent ? 1 : 0, atFlag == 1 ? 1 : 0, phase, load, line ? 1 : 0);
            detailLines++;
        }
    }

    g_host->log("stats VEHPROBE tick=%lld total=%lld docked_type1=%lld stations_with_docked=%d "
                "invalid_veh=%lld detail_lines=%lld cap=%u n528=%lld n538=%lld n5E8=%lld "
                "nparent=%lld n5FD=%lld nStationSel=%lld nPhysMatch=%lld",
                tick, total, dockedType1, seenCount, invalidVeh, detailLines, g_config.countCap,
                n528, n538, n5E8, nparent, n5FD, nStationSel, nPhysMatch);
}

static StatsIndex<VEHPROBE_ALIGHT_TRACK_CAP> g_alightTrackIndex;
static int g_alightTrackCount;

// Slots fill in order. During a walk a refreshed slot cannot become stale,
// so even under overflow we need only one pass for replacement candidates.
static int AlightTrackClaim(long long tick, int& cursor)
{
    if (g_alightTrackCount < VEHPROBE_ALIGHT_TRACK_CAP) return g_alightTrackCount++;
    while (cursor < VEHPROBE_ALIGHT_TRACK_CAP)
    {
        int slot = cursor++;
        if (g_alightTrack[slot].lastTick < tick - 1)
        {
            g_alightTrackIndex.erase(g_alightTrack[slot].vehicle);
            return slot;
        }
    }
    return -1;
}

// Runs EVERY tick when alightCandEnabled. Tracks each consist's onboard load;
// when it changes vs last tick, dumps every current-stop candidate pointer and
// its building type code so a live drop-off (dload<0) reveals which field points
// at a type-1 station during the unload window. All game reads guarded; the
// route-vector reads are best-effort (bail to null/-1 on any unreadable).
static __declspec(noinline) void WalkAlightCand(long long tick)
{
    unsigned char* base = g_config.exeBase;
    const void* beginSlot = base + g_config.registryBeginRva;
    const void* endSlot   = base + g_config.registryEndRva;
    if (!RootReadable(beginSlot, sizeof(void*)) || !RootReadable(endSlot, sizeof(void*))) return;
    unsigned char** begin = *(unsigned char***)beginSlot;
    unsigned char** end   = *(unsigned char***)endSlot;
    if (!begin || !end) return;
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
    if (b < a || ((b - a) % sizeof(void*)) != 0) return;
    unsigned long long count = (unsigned long long)((b - a) / sizeof(void*));
    if (count > g_config.countCap) return;
    if (count && !RootReadable(begin, (size_t)(b - a))) return;

    size_t span = (size_t)g_config.consistChildStateOffset + sizeof(int);
    if ((size_t)g_config.vehicleSize > span) span = (size_t)g_config.vehicleSize;

    // Reset the per-report dump cap on each report boundary.
    if (g_alightDumpReportTick < 0 ||
        (unsigned long long)(tick - g_alightDumpReportTick) >= g_config.reportEveryTicks)
    {
        g_alightDumpCount = 0;
        g_alightDumpReportTick = tick;
    }

    int staleCursor = 0;
    for (unsigned long long i = 0; i < count; ++i)
    {
        unsigned char* v = begin[i];
        if (!v || !StatsSampleRange(v, span)) continue;
        unsigned char* parent = *(unsigned char**)(v + g_config.parentOffset);
        unsigned char* vnorm = parent ? parent : v;
        if (parent && !StatsSampleRange(parent, span)) continue;

        int load = ReadLoad(vnorm);
        if (load < 0) continue;

        int idx = g_alightTrackIndex.find(vnorm);
        if (idx >= 0 && g_alightTrack[idx].lastTick == tick) continue; // dedup consist this tick

        int dload = 0;
        bool haveDelta = false;
        if (idx >= 0)
        {
            if (g_alightTrack[idx].lastTick == tick - 1)
            {
                dload = load - g_alightTrack[idx].lastLoad;
                haveDelta = true;
            }
            g_alightTrack[idx].lastLoad = load;
            g_alightTrack[idx].lastTick = tick;
        }
        else
        {
            int slot = AlightTrackClaim(tick, staleCursor);
            if (slot < 0) { g_alightTrackOverflow++; continue; }
            g_alightTrack[slot].vehicle = vnorm;
            g_alightTrackIndex.put(vnorm, slot);
            g_alightTrack[slot].lastLoad = load;
            g_alightTrack[slot].lastTick = tick;
        }

        if (!haveDelta || dload == 0) continue;              // only on a real load change
        if (g_alightDumpCount >= VEHPROBE_ALIGHTCAND_CAP) continue;
        g_alightDumpCount++;

        // All candidate current-stop fields, read from the consist-normalized
        // vehicle (all within the validated span). Type code -1 = not a Building*.
        int phase = *(int*)(vnorm + g_config.phaseOffset);
        unsigned char* s528 = *(unsigned char**)(vnorm + g_config.stationFallbackOffset);
        unsigned char* s538 = *(unsigned char**)(vnorm + g_config.stationPrimaryOffset);
        unsigned char* s4F0 = *(unsigned char**)(vnorm + g_config.destTargetOffset);
        unsigned char* s4F8 = *(unsigned char**)(vnorm + g_config.homeBaseOffset);
        unsigned char* cC80 = *(unsigned char**)(vnorm + g_config.stationBackptrOffset);
        int ridx = *(int*)(vnorm + g_config.routeIndexOffset);
        unsigned char* rvbeg = *(unsigned char**)(vnorm + g_config.routeBeginOffset);
        unsigned char* rvend = *(unsigned char**)(vnorm + g_config.routeEndOffset);

        // Route vector: assume 8-byte Building* elements; bounds-guard before deref.
        void* rvAt = NULL; int tAt = -1; void* rvPrev = NULL; int tPrev = -1;
        ULONG_PTR rb = (ULONG_PTR)rvbeg, re = (ULONG_PTR)rvend;
        if (rvbeg && rvend && re >= rb && ((re - rb) % sizeof(void*)) == 0)
        {
            unsigned long long rvCount = (re - rb) / sizeof(void*);
            if (rvCount <= 1024)
            {
                if (ridx >= 0 && (unsigned long long)ridx < rvCount &&
                    StatsSampleRange(rvbeg + (size_t)ridx * sizeof(void*), sizeof(void*)))
                {
                    rvAt = *(void**)(rvbeg + (size_t)ridx * sizeof(void*));
                    tAt = TypeCodeOf((unsigned char*)rvAt);
                }
                if (ridx >= 1 && (unsigned long long)(ridx - 1) < rvCount &&
                    StatsSampleRange(rvbeg + (size_t)(ridx - 1) * sizeof(void*), sizeof(void*)))
                {
                    rvPrev = *(void**)(rvbeg + (size_t)(ridx - 1) * sizeof(void*));
                    tPrev = TypeCodeOf((unsigned char*)rvPrev);
                }
            }
        }

        g_host->log("stats VEHPROBE alightcand idx=%llu phase=%d load=%d dload=%d "
                    "s528=%p t528=%d s538=%p t538=%d s4F0=%p t4F0=%d s4F8=%p t4F8=%d "
                    "cC80=%p tC80=%d ridx=%d rvbeg=%p rvend=%p rv_at=%p t_at=%d "
                    "rv_prev=%p t_prev=%d",
                    i, phase, load, dload,
                    (void*)s528, TypeCodeOf(s528), (void*)s538, TypeCodeOf(s538),
                    (void*)s4F0, TypeCodeOf(s4F0), (void*)s4F8, TypeCodeOf(s4F8),
                    (void*)cC80, TypeCodeOf(cC80), ridx, (void*)rvbeg, (void*)rvend,
                    rvAt, tAt, rvPrev, tPrev);
    }
}

// Finite check without <float.h>: NaN fails x==x; +/-inf fail the magnitude bound.
static bool IsFiniteF(float x) { return x == x && x <= 3.4e38f && x >= -3.4e38f; }

// Labor-weight ladder band from accumulated commute time (game-seconds). Pure
// in-plugin data lookup -- NOT a call to the game's mapping function. Bands map to
// weights {1.0,1.2,1.5,2.0,2.5,3.0,3.5,4.0}. Callers apply the role-flag override.
static const float kLadderWeights[8] = { 1.0f, 1.2f, 1.5f, 2.0f, 2.5f, 3.0f, 3.5f, 4.0f };
static int LadderBand(float t)
{
    if (t >= 210.0f) return 7;
    if (t >= 180.0f) return 6;
    if (t >= 150.0f) return 5;
    if (t >= 120.0f) return 4;
    if (t >= 90.0f)  return 3;
    if (t >= 60.0f)  return 2;
    if (t >= 30.0f)  return 1;
    return 0; // includes <30 and negatives
}

// Read-only distribution probe: for each bus (root vehicle) with onboard
// passengers, sample up to K persons and confirm Person+0x70 is live commute time
// (non-zero, varies, plausible range) yielding sane 1x-4x weights. Throttled with
// the summary walk. All reads guarded; nothing is written.
#define VEHPROBE_WEIGHT_SAMPLE_CAP 32
#define VEHPROBE_WEIGHT_RAW_CAP 12
#define VEHPROBE_WEIGHT_ONBOARD_CAP 256
static __declspec(noinline) void WalkWeightCheck(long long tick)
{
    unsigned char* base = g_config.exeBase;
    const void* beginSlot = base + g_config.registryBeginRva;
    const void* endSlot   = base + g_config.registryEndRva;
    if (!RootReadable(beginSlot, sizeof(void*)) || !RootReadable(endSlot, sizeof(void*))) return;
    unsigned char** begin = *(unsigned char***)beginSlot;
    unsigned char** end   = *(unsigned char***)endSlot;
    if (!begin || !end) return;
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
    if (b < a || ((b - a) % sizeof(void*)) != 0) return;
    unsigned long long count = (unsigned long long)((b - a) / sizeof(void*));
    if (count > g_config.countCap) return;
    if (count && !RootReadable(begin, (size_t)(b - a))) return;

    size_t span = (size_t)g_config.consistChildStateOffset + sizeof(int);
    if ((size_t)g_config.vehicleSize > span) span = (size_t)g_config.vehicleSize;

    long long buses = 0, sampled = 0, p70Zero = 0, role748NonZero = 0, p70Invalid = 0;
    long long rawRows = 0;
    long long wHist[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    double p70Sum = 0.0, wSum = 0.0;
    float p70Min = 0.0f, p70Max = 0.0f;
    bool haveRange = false;

    for (unsigned long long i = 0; i < count; ++i)
    {
        unsigned char* v = begin[i];
        if (!v || !StatsSampleRange(v, span)) continue;
        // Roots only (parent==null): a bus is its own consist; this also avoids
        // sampling a train's shared passenger vector once per car.
        if (*(unsigned char**)(v + g_config.parentOffset)) continue;

        unsigned char* pbegin = *(unsigned char**)(v + g_config.loadBeginOffset);
        unsigned char* pend   = *(unsigned char**)(v + g_config.loadEndOffset);
        ULONG_PTR lb = (ULONG_PTR)pbegin, le = (ULONG_PTR)pend;
        if (!pbegin || !pend || le < lb || ((le - lb) % sizeof(void*)) != 0) continue;
        unsigned long long onboard = (le - lb) / sizeof(void*);
        if (onboard == 0 || onboard > VEHPROBE_WEIGHT_ONBOARD_CAP) continue;
        if (!StatsSampleRange(pbegin, (size_t)(le - lb))) continue;

        ++buses;
        unsigned long long sampleN = onboard < VEHPROBE_WEIGHT_SAMPLE_CAP
            ? onboard : VEHPROBE_WEIGHT_SAMPLE_CAP;
        for (unsigned long long j = 0; j < sampleN; ++j)
        {
            unsigned char* person = *(unsigned char**)(pbegin + j * sizeof(void*));
            if (!person || !StatsSampleRange(person + g_config.personCommuteOffset, sizeof(float)) ||
                !StatsSampleRange(person + g_config.personRoleFlagOffset, sizeof(int)))
                continue;
            float p70 = *(float*)(person + g_config.personCommuteOffset);
            int role = *(int*)(person + g_config.personRoleFlagOffset);
            ++sampled;
            if (role != 0) ++role748NonZero;
            if (!IsFiniteF(p70)) { ++p70Invalid; continue; }
            if (p70 == 0.0f) ++p70Zero;
            if (!haveRange) { p70Min = p70Max = p70; haveRange = true; }
            else { if (p70 < p70Min) p70Min = p70; if (p70 > p70Max) p70Max = p70; }
            p70Sum += (double)p70;
            int band = role != 0 ? 0 : LadderBand(p70);
            wHist[band]++;
            wSum += (double)kLadderWeights[band];

            if (rawRows < VEHPROBE_WEIGHT_RAW_CAP)
            {
                float weight = role != 0 ? 1.0f : kLadderWeights[LadderBand(p70)];
                g_host->log("stats VEHPROBE weightraw person=%p p70=%.3f role748=%d weight=%.2f",
                            (void*)person, p70, role, weight);
                ++rawRows;
            }
        }
    }

    double p70Avg = sampled - p70Invalid > 0 ? p70Sum / (double)(sampled - p70Invalid) : 0.0;
    double wAvg = (sampled - p70Invalid) > 0 ? wSum / (double)(sampled - p70Invalid) : 0.0;
    g_host->log("stats VEHPROBE weightcheck buses=%lld persons_sampled=%lld p70_min=%.3f "
                "p70_max=%.3f p70_avg=%.3f p70_zero=%lld p70_invalid=%lld role748_nonzero=%lld "
                "w_avg=%.3f w_hist=%lld/%lld/%lld/%lld/%lld/%lld/%lld/%lld",
                buses, sampled, haveRange ? p70Min : 0.0f, haveRange ? p70Max : 0.0f,
                p70Avg, p70Zero, p70Invalid, role748NonZero, wAvg,
                wHist[0], wHist[1], wHist[2], wHist[3], wHist[4], wHist[5], wHist[6], wHist[7]);
}

static float LadderWeightOf(float t) { return kLadderWeights[LadderBand(t)]; }

// Calibration-verification probe. Walks the BUILDING vector (game+0x11BB8..0x11BC0)
// and, per type-1 station, dumps the +0x70 distribution of WAITING persons
// (wait-only, to compare against the onboard wait+ride from weight_probe); per
// type-6 factory, dumps per-worker +0x70 / +0x90 (work progress) / ladder weight.
// Read-only, bounded, throttled with the summary walk.
#define VEHPROBE_CALIB_SAMPLE 32
#define VEHPROBE_CALIB_STATION_CAP 24    // station lines per report
#define VEHPROBE_CALIB_WORK_ROWS_CAP 64  // worker rows per report (across all factories)
#define VEHPROBE_CALIB_VEC_CAP 4096      // person-vector element cap
static __declspec(noinline) void WalkCalib(void* game, long long tick)
{
    if (!game) return;
    unsigned char* g = (unsigned char*)game;
    const void* bbeg = g + g_config.buildingsBeginOffset;
    const void* bend = g + g_config.buildingsEndOffset;
    if (!RootReadable(bbeg, sizeof(void*)) || !RootReadable(bend, sizeof(void*))) return;
    unsigned char** begin = *(unsigned char***)bbeg;
    unsigned char** end   = *(unsigned char***)bend;
    if (!begin || !end) return;
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
    if (b < a || ((b - a) % sizeof(void*)) != 0) return;
    unsigned long long count = (unsigned long long)((b - a) / sizeof(void*));
    if (count > 100000) return;
    if (count && !RootReadable(begin, (size_t)(b - a))) return;

    int stationLines = 0, workRows = 0;
    for (unsigned long long i = 0; i < count; ++i)
    {
        if (stationLines >= VEHPROBE_CALIB_STATION_CAP && workRows >= VEHPROBE_CALIB_WORK_ROWS_CAP)
            break;
        unsigned char* building = begin[i];
        if (!building || !StatsSampleRange(building + g_config.buildingTypeDescOffset, sizeof(void*))) continue;
        unsigned char* typeDesc = *(unsigned char**)(building + g_config.buildingTypeDescOffset);
        if (!typeDesc || !StatsSampleRange(typeDesc + g_config.typeDescTypeOffset, sizeof(int))) continue;
        int type = *(int*)(typeDesc + g_config.typeDescTypeOffset);
        bool isStation = (type == (int)g_config.stationType);
        bool isFactory = (type == (int)g_config.factoryType);
        if (!isStation && !isFactory) continue;

        // Person vector at Building+0xBC0..+0xBC8 (waiting for a station, workers for a factory).
        unsigned char* vec = building + g_config.waitingVectorOffset;
        if (!StatsSampleRange(vec, sizeof(void*) * 2)) continue;
        unsigned char* pbegin = *(unsigned char**)vec;
        unsigned char* pend   = *(unsigned char**)(vec + sizeof(void*));
        ULONG_PTR pb = (ULONG_PTR)pbegin, pe = (ULONG_PTR)pend;
        unsigned long long pcount = 0;
        if (pbegin || pend)
        {
            if (!pbegin || !pend || pe < pb || ((pe - pb) % sizeof(void*)) != 0) continue;
            pcount = (pe - pb) / sizeof(void*);
            if (pcount > VEHPROBE_CALIB_VEC_CAP) pcount = VEHPROBE_CALIB_VEC_CAP;
            if (pcount && !StatsSampleRange(pbegin, (size_t)pcount * sizeof(void*))) continue;
        }
        int serial = -1;
        if (StatsSampleRange(building + g_config.serializationIndexOffset, sizeof(int)))
            serial = *(int*)(building + g_config.serializationIndexOffset);
        unsigned long long sampleN = pcount < VEHPROBE_CALIB_SAMPLE ? pcount : VEHPROBE_CALIB_SAMPLE;

        if (isStation)
        {
            if (stationLines >= VEHPROBE_CALIB_STATION_CAP) continue;
            int n = 0; double p70Sum = 0.0, wSum = 0.0; float p70Min = 0.0f, p70Max = 0.0f; bool haveR = false;
            for (unsigned long long j = 0; j < sampleN; ++j)
            {
                unsigned char* person = *(unsigned char**)(pbegin + j * sizeof(void*));
                if (!person || !StatsSampleRange(person + g_config.personCommuteOffset, sizeof(float)) ||
                    !StatsSampleRange(person + g_config.personRoleFlagOffset, sizeof(int)))
                    continue;
                float p70 = *(float*)(person + g_config.personCommuteOffset);
                int role = *(int*)(person + g_config.personRoleFlagOffset);
                if (!IsFiniteF(p70)) continue;
                float w = role != 0 ? kLadderWeights[0] : LadderWeightOf(p70);
                if (!haveR) { p70Min = p70Max = p70; haveR = true; }
                else { if (p70 < p70Min) p70Min = p70; if (p70 > p70Max) p70Max = p70; }
                p70Sum += (double)p70; wSum += (double)w; ++n;
            }
            g_host->log("stats VEHPROBE calibwait station_serial=%d waiting=%d sampled=%d "
                        "p70_min=%.2f p70_avg=%.2f p70_max=%.2f w_avg=%.3f",
                        serial, (int)pcount, n, haveR ? p70Min : 0.0f,
                        n > 0 ? p70Sum / (double)n : 0.0, haveR ? p70Max : 0.0f,
                        n > 0 ? wSum / (double)n : 0.0);
            ++stationLines;
        }
        else // factory
        {
            int n = 0; double p70Sum = 0.0, p90Sum = 0.0, wSum = 0.0;
            for (unsigned long long j = 0; j < sampleN && workRows < VEHPROBE_CALIB_WORK_ROWS_CAP; ++j)
            {
                unsigned char* person = *(unsigned char**)(pbegin + j * sizeof(void*));
                if (!person || !StatsSampleRange(person + g_config.personCommuteOffset, sizeof(float)) ||
                    !StatsSampleRange(person + g_config.personRoleFlagOffset, sizeof(int)))
                    continue;
                float p70 = *(float*)(person + g_config.personCommuteOffset);
                int role = *(int*)(person + g_config.personRoleFlagOffset);
                float p90 = 0.0f; bool haveP90 = false;
                if (StatsSampleRange(person + g_config.personWorkProgressOffset, sizeof(float)))
                { p90 = *(float*)(person + g_config.personWorkProgressOffset); haveP90 = true; }
                float w = (role != 0 || !IsFiniteF(p70)) ? kLadderWeights[0] : LadderWeightOf(p70);
                g_host->log("stats VEHPROBE calibwork factory_serial=%d person=%p p70=%.2f p90=%.2f "
                            "role748=%d weight=%.2f",
                            serial, (void*)person, IsFiniteF(p70) ? p70 : 0.0f,
                            (haveP90 && IsFiniteF(p90)) ? p90 : -1.0f, role, w);
                ++workRows;
                if (IsFiniteF(p70)) { p70Sum += (double)p70; wSum += (double)w; ++n;
                    if (haveP90 && IsFiniteF(p90)) p90Sum += (double)p90; }
            }
            if (n > 0)
                g_host->log("stats VEHPROBE calibwork_summary factory_serial=%d workers=%d sampled=%d "
                            "p70_avg=%.2f p90_avg=%.2f w_avg=%.3f",
                            serial, (int)pcount, n, p70Sum / (double)n, p90Sum / (double)n,
                            wSum / (double)n);
        }
    }
}

// Load-factor validation probe. Per registry vehicle: td = *(void**)(v+0x1748);
// transport_type = *(int*)(td+0x8650) (7 = passenger); capacity =
// (int)*(float*)(td+0x8654); load factor = onboard/max(1,capacity). Confirms the
// single-RE-track capacity offsets give sane seat counts before any feature is
// built. Read-only, bounded, throttled with the summary walk.
#define VEHPROBE_LF_RAW_CAP 16
static __declspec(noinline) void WalkLoadFactor(long long tick)
{
    unsigned char* base = g_config.exeBase;
    const void* beginSlot = base + g_config.registryBeginRva;
    const void* endSlot   = base + g_config.registryEndRva;
    if (!RootReadable(beginSlot, sizeof(void*)) || !RootReadable(endSlot, sizeof(void*))) return;
    unsigned char** begin = *(unsigned char***)beginSlot;
    unsigned char** end   = *(unsigned char***)endSlot;
    if (!begin || !end) return;
    ULONG_PTR a = (ULONG_PTR)begin, b = (ULONG_PTR)end;
    if (b < a || ((b - a) % sizeof(void*)) != 0) return;
    unsigned long long count = (unsigned long long)((b - a) / sizeof(void*));
    if (count > g_config.countCap) return;
    if (count && !RootReadable(begin, (size_t)(b - a))) return;

    size_t span = (size_t)g_config.vehTypeDescOffset + sizeof(void*);
    if ((size_t)g_config.vehicleSize > span) span = (size_t)g_config.vehicleSize;

    long long buses = 0, type7 = 0, nonpassenger = 0, tdUnreadable = 0, capInvalid = 0, rawRows = 0;
    long long lfHist[6] = { 0, 0, 0, 0, 0, 0 };
    double capSum = 0.0, onboardSum = 0.0, lfSum = 0.0;
    int capMin = 0, capMax = 0; bool haveCap = false;

    for (unsigned long long i = 0; i < count; ++i)
    {
        unsigned char* v = begin[i];
        if (!v || !StatsSampleRange(v, span)) continue;
        unsigned char* td = *(unsigned char**)(v + g_config.vehTypeDescOffset);
        if (!td || !StatsSampleRange(td + g_config.transportTypeOffset, sizeof(int))) { ++tdUnreadable; continue; }
        int ttype = *(int*)(td + g_config.transportTypeOffset);
        if (ttype != 7) { ++nonpassenger; continue; }
        ++type7;

        float capF = 0.0f; bool capOk = false;
        if (StatsSampleRange(td + g_config.capacityOffset, sizeof(float)))
        { capF = *(float*)(td + g_config.capacityOffset); capOk = IsFiniteF(capF); }
        if (!capOk) { ++capInvalid; continue; }
        int cap = (int)capF;

        int onboard = -1;
        unsigned char* lb = *(unsigned char**)(v + g_config.loadBeginOffset);
        unsigned char* le = *(unsigned char**)(v + g_config.loadEndOffset);
        ULONG_PTR pb = (ULONG_PTR)lb, pe = (ULONG_PTR)le;
        if (lb && le && pe >= pb && ((pe - pb) % sizeof(void*)) == 0)
        {
            unsigned long long o = (pe - pb) / sizeof(void*);
            if (o <= 0x10000) onboard = (int)o;
        }
        if (onboard < 0) continue;

        ++buses;
        int capDen = cap > 0 ? cap : 1;
        double lf = (double)onboard / (double)capDen;
        capSum += (double)cap; onboardSum += (double)onboard; lfSum += lf;
        if (!haveCap) { capMin = capMax = cap; haveCap = true; }
        else { if (cap < capMin) capMin = cap; if (cap > capMax) capMax = cap; }
        int bucket = lf > 1.0 ? 5 : lf >= 0.8 ? 4 : lf >= 0.6 ? 3 : lf >= 0.4 ? 2 : lf >= 0.2 ? 1 : 0;
        lfHist[bucket]++;

        if (rawRows < VEHPROBE_LF_RAW_CAP)
        {
            g_host->log("stats VEHPROBE lfraw veh=%p ttype=%d cap=%d onboard=%d lf=%.3f",
                        (void*)v, ttype, cap, onboard, lf);
            ++rawRows;
        }
    }

    g_host->log("stats VEHPROBE loadfactor buses=%lld cap_min=%d cap_avg=%.2f cap_max=%d "
                "onboard_avg=%.2f lf_avg=%.3f lf_hist=%lld/%lld/%lld/%lld/%lld/%lld "
                "type7=%lld nonpassenger=%lld td_unreadable=%lld cap_invalid=%lld",
                buses, haveCap ? capMin : 0, buses > 0 ? capSum / (double)buses : 0.0,
                haveCap ? capMax : 0, buses > 0 ? onboardSum / (double)buses : 0.0,
                buses > 0 ? lfSum / (double)buses : 0.0,
                lfHist[0], lfHist[1], lfHist[2], lfHist[3], lfHist[4], lfHist[5],
                type7, nonpassenger, tdUnreadable, capInvalid);
}
} // namespace

bool VehicleRegistryProbeInit(const TsmHost* host, const VehicleRegistryProbeConfig* config)
{
    if (!host || !config) return false;
    g_host = host;
    g_config = *config;
    if (!g_config.countCap) g_config.countCap = 65536;
    if (g_config.countCap > 1048576) g_config.countCap = 1048576;
    if (!g_config.reportEveryTicks) g_config.reportEveryTicks = 1;
    if (!g_config.detailLineCap) g_config.detailLineCap = 24;
    if (g_config.detailLineCap > 256) g_config.detailLineCap = 256;
    if (!g_config.vehicleSize) g_config.vehicleSize = 0x1C30;
    if (!g_config.atStationFlagOffset) g_config.atStationFlagOffset = 0x5FD;
    g_disabled = 0;
    g_lastReportTick = -1;
    g_alightDumpReportTick = -1;
    g_alightDumpCount = 0;
    g_alightTrackOverflow = 0;
    g_alightTrackIndex.clear();
    g_alightTrackCount = 0;
    memset(g_alightTrack, 0, sizeof(g_alightTrack));
    return true;
}

__declspec(noinline) void VehicleRegistryProbeObserve(void* game, long long tick)
{
    if (!g_config.enabled || !g_host) return;
    if (InterlockedCompareExchange(&g_disabled, 0, 0)) return;

    // The alight-candidate scan (when enabled) needs per-tick load deltas, so it
    // runs EVERY tick; the summary walk stays throttled to reportEveryTicks.
    bool doSummary = g_lastReportTick < 0 ||
        (unsigned long long)(tick - g_lastReportTick) >= g_config.reportEveryTicks;
    if (doSummary) g_lastReportTick = tick;
    if (!doSummary && !g_config.alightCandEnabled) return;

    __try
    {
        if (g_config.alightCandEnabled) WalkAlightCand(tick);
        if (doSummary) WalkRegistry(tick);
        if (doSummary && g_config.weightProbeEnabled) WalkWeightCheck(tick);
        if (doSummary && g_config.calibProbeEnabled) WalkCalib(game, tick);
        if (doSummary && g_config.loadFactorProbeEnabled) WalkLoadFactor(tick);
    }
    __except (g_host->faultFilter("stats VEHPROBE registry walk", GetExceptionInformation()))
    {
        InterlockedExchange(&g_disabled, 1);
        g_host->log("stats VEHPROBE disabled after a fault; collector unaffected");
    }
}
