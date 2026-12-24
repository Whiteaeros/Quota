// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// See do_job_tickets.h.
#include "do_job_tickets.h"
#include "stats_index.h"
#include "panel_families.h"
#include "stats_render.h"
#include "tsm_abi.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace
{
constexpr int kOffices = PANEL_ROAD_OFFICES + PANEL_RAIL_OFFICES;
#define JOB_STOP_LIMIT 64
#define JOB_GOOD_PREFIX "tons:"
#define JOB_SEPARATOR '|'
// Positions are kept as numbers from 0 up, the only ones an archive takes.
#define JOB_PLACE_OFFSET 16777216.0

struct Place
{
    int qx, qz;
    char definition[LANE_DEFINITION_CAPACITY];
};

// The trips that make up a ticket, or a day of one.
struct Tally
{
    int trips, samples, full, timed;
    double tons, ratios, workdays;
};

// Still one row per source, destination, good and day, as in v0.9.0. A ticket can now
// contribute several rows. Keep their actual sources, not just the last one seen.
struct Pending
{
    int slot;
    Place source;
    Tally tally;
    long long ordinal;
};

struct Annex
{
    DoJobTicket tickets[JOB_TICKETS_PER_OFFICE]; // the published prefix
    int count, pendingCount;
    unsigned long long instance; // simulation only; a reused office address starts new trips
    Pending pending[2 * JOB_TICKETS_PER_OFFICE];
    // Bounded like the ticket list. Only the count needs this set of fingerprints;
    // totals, latest source and archive rows always use the full anchors.
    unsigned long long sources[JOB_TICKETS_PER_OFFICE][48];
};

enum Phase
{
    PHASE_LOST, // on its way, and not seen from the start
    PHASE_HOME,
    PHASE_OUT
};

struct Trip
{
    const void* vehicle;
    unsigned long long office;
    Phase phase;
    int seen; // whether lastSeen is valid (dispatch zero is a real dispatch)
    unsigned long long lastSeen;
    Place source, destination;
    const void* good;
    char goodName[JOB_GOOD_CAPACITY];
    double carried;    // at the start
    double peak;       // the most it had on board
    double fill;       // then; -1 when nobody can say
    double last;       // on the last look
    double workdays;   // NaN when some tick did not say how long it was
};

const TsmHost* g_host;
bool g_enabled;
unsigned g_typeDescOffset, g_typeOffset;
BuildingLane* g_lane;
Trip* g_trips; // JOB_VEHICLES of them
int g_tripCount;
StatsIndex<JOB_VEHICLES> g_vehicles;
unsigned long long g_nextInstance;
StatsIndex<kOffices> g_heldOffices; // office instances intentionally not polled this tick
bool g_anyHeld;
int g_seenCount;
unsigned long long g_dispatch;
LaneDispatchContext g_context;
long long g_tripLoad;     // whose vehicles these are
volatile LONG g_following;
volatile LONG64 g_today = -1, g_counted, g_discarded, g_overflows, g_droppedDays;

template <typename T> const T& At(const void* object, size_t offset)
{ return *(const T*)((const unsigned char*)object + offset); }

bool IsOffice(int type) { return type == PF_DISTRIBUTION || type == PF_RAIL_DISTRIBUTION; }

// --- Tickets --------------------------------------------------------------------------------------

void AddTally(Tally* total, const Tally* more)
{
    total->trips += more->trips;
    total->samples += more->samples;
    total->full += more->full;
    total->timed += more->timed;
    total->tons += more->tons;
    total->ratios += more->ratios;
    total->workdays += more->workdays;
}

int FindTicket(const Annex* annex, const Place* destination, const char* good)
{
    for (int i = 0; i < annex->count; ++i)
    {
        const DoJobTicket* ticket = &annex->tickets[i];
        // Another building on the same plot is another destination.
        if (ticket->destX == destination->qx && ticket->destZ == destination->qz &&
            strcmp(ticket->resourceName, good) == 0 &&
            strcmp(ticket->destName, destination->definition) == 0) return i;
    }
    return -1;
}

// Leave older rows at the front for retry and preserve last-delivery order.
void RemovePending(Annex* annex, int at)
{
    if (at < --annex->pendingCount)
        memmove(annex->pending + at, annex->pending + at + 1, (annex->pendingCount - at) * sizeof(Pending));
}

// The slot of a job that has none yet: a free one, or that of the job longest without a trip.
int ClaimTicket(Annex* annex, const Place* destination, const char* good)
{
    int slot = 0;
    if (annex->count < JOB_TICKETS_PER_OFFICE) slot = annex->count++;
    else
        for (int i = 1; i < annex->count; ++i)
            if (annex->tickets[i].lastDeliveredOrdinal < annex->tickets[slot].lastDeliveredOrdinal) slot = i;
    for (int i = annex->pendingCount - 1; i >= 0; --i)
        if (annex->pending[i].slot == slot)
        {
            RemovePending(annex, i);
            InterlockedIncrement64(&g_droppedDays);
        }
    DoJobTicket* ticket = &annex->tickets[slot];
    memset(ticket, 0, sizeof(*ticket));
    strcpy_s(ticket->destName, sizeof(ticket->destName), destination->definition);
    strcpy_s(ticket->resourceName, sizeof(ticket->resourceName), good);
    ticket->destX = destination->qx;
    ticket->destZ = destination->qz;
    ticket->avgLoadRatio = -1.0;
    return slot;
}

int AddTrips(Annex* annex, const Place* source, const Place* destination, const char* good,
             const Tally* tally, long long ordinal)
{
    int slot = FindTicket(annex, destination, good);
    if (slot < 0) slot = ClaimTicket(annex, destination, good);
    DoJobTicket* ticket = &annex->tickets[slot];
    unsigned long long key = 14695981039346656037ULL;
    for (const char* at = source->definition; *at; ++at) key = (key ^ (unsigned char)*at) * 1099511628211ULL;
    key = (key ^ (unsigned)source->qx) * 1099511628211ULL ^ (unsigned)source->qz;
    int i = 0;
    while (i < ticket->sourceCount && annex->sources[slot][i] != key) ++i;
    if (i == ticket->sourceCount)
    {
        if (i == _countof(annex->sources[slot])) ticket->moreSources = true;
        else annex->sources[slot][ticket->sourceCount++] = key;
    }
    if (ordinal >= ticket->lastDeliveredOrdinal)
    {
        ticket->sourceX = source->qx;
        ticket->sourceZ = source->qz;
        strcpy_s(ticket->sourceName, sizeof(ticket->sourceName), source->definition);
        ticket->lastDeliveredOrdinal = ordinal;
    }
    ticket->tripsCount += tally->trips;
    ticket->totalTons += tally->tons;
    ticket->loadRatioSum += tally->ratios;
    ticket->loadSamples += tally->samples;
    ticket->fullTrips += tally->full;
    ticket->partTrips = ticket->loadSamples - ticket->fullTrips;
    ticket->avgLoadRatio = ticket->loadSamples ? ticket->loadRatioSum / ticket->loadSamples : -1.0;
    ticket->totalRoundTripWorkdays += tally->workdays;
    ticket->timedTrips += tally->timed;
    return slot;
}

// --- The rows of the archive ------------------------------------------------------------------------
// One per source of a ticket on each day it was driven. The two buildings are the row's definition, the
// good is in the name of its tonnes.

enum { ROW_FROM, ROW_TO, ROW_TONS, ROW_TRIPS, ROW_LOADS, ROW_WORKDAYS, ROW_METRICS };
const char* const kRowNames[ROW_METRICS] = { "from", "to", JOB_GOOD_PREFIX, "trips", "loads", "workdays" };
const int kRowUnits[ROW_METRICS] = { STATS_UNIT_UNKNOWN, STATS_UNIT_UNKNOWN, STATS_UNIT_MASS,
                                     STATS_UNIT_COUNT, STATS_UNIT_UNKNOWN, STATS_UNIT_UNKNOWN };
static_assert(ROW_METRICS <= LANE_EVENT_METRICS, "an event does not hold a ticket");
static_assert(sizeof(JOB_GOOD_PREFIX) - 1 + JOB_GOOD_CAPACITY <= HISTORY_PERSISTENCE_METRIC_NAME_CAPACITY,
              "a good's name does not fit into a metric's");
static_assert(2 * LANE_DEFINITION_CAPACITY <= HISTORY_PERSISTENCE_DEFINITION_CAPACITY,
              "two buildings do not fit into a row's definition");

bool FillEvent(const DoJobTicket* ticket, const Place* source, const Tally* tally, long long ordinal, LaneEvent* event)
{
    memset(event, 0, sizeof(*event));
    event->year = (int)(ordinal / 365);
    event->day = (int)(ordinal % 365);
    event->samples = tally->trips;
    event->metricCount = ROW_METRICS;
    const double values[ROW_METRICS][2] = {
        { source->qx + JOB_PLACE_OFFSET, source->qz + JOB_PLACE_OFFSET },
        { ticket->destX + JOB_PLACE_OFFSET, ticket->destZ + JOB_PLACE_OFFSET },
        { tally->tons, 0.0 }, { (double)tally->trips, (double)tally->full },
        { tally->ratios, (double)tally->samples }, { tally->workdays, (double)tally->timed } };
    for (int i = 0; i < ROW_METRICS; ++i)
    {
        HistoryPersistenceMetric* metric = &event->metrics[i];
        _snprintf_s(metric->name, sizeof(metric->name), _TRUNCATE, "%s%s", kRowNames[i],
                    i == ROW_TONS ? ticket->resourceName : "");
        metric->unitKind = kRowUnits[i];
        metric->quantity = values[i][0];
        metric->capacity = values[i][1];
    }
    return _snprintf_s(event->definition, sizeof(event->definition), _TRUNCATE, "%s%c%s",
                       source->definition, JOB_SEPARATOR, ticket->destName) > 0;
}

// A whole number from 0 to `limit`.
bool Whole(double value, double limit, int* out)
{
    if (!(value >= 0.0) || !(value <= limit) || value != floor(value)) return false;
    *out = (int)value;
    return true;
}

bool ReadPosition(const HistoryPersistenceMetric* metric, Place* place)
{
    int x = 0, z = 0;
    if (!Whole(metric->quantity, 2.0 * JOB_PLACE_OFFSET, &x) || !Whole(metric->capacity, 2.0 * JOB_PLACE_OFFSET, &z))
        return false;
    place->qx = x - (int)JOB_PLACE_OFFSET;
    place->qz = z - (int)JOB_PLACE_OFFSET;
    return true;
}

bool ReadEvent(const HistoryPersistenceRow* row, Place* source, Place* destination, const char** good, Tally* tally)
{
    if (!row || row->resourceCount != ROW_METRICS || row->partial) return false;
    const HistoryPersistenceMetric* metrics = row->resources;
    for (int i = 0; i < ROW_METRICS; ++i)
        if ((i == ROW_TONS ? strncmp(metrics[i].name, kRowNames[i], strlen(kRowNames[i])) : strcmp(metrics[i].name, kRowNames[i])) != 0 ||
            metrics[i].unitKind != kRowUnits[i] || !_finite(metrics[i].quantity) || !_finite(metrics[i].capacity) ||
            metrics[i].quantity < 0.0 || metrics[i].capacity < 0.0) return false;
    *good = metrics[ROW_TONS].name + strlen(JOB_GOOD_PREFIX);
    const size_t named = strlen(*good);
    const char* separator = strchr(row->definition, JOB_SEPARATOR);
    if (!named || named >= JOB_GOOD_CAPACITY || !separator || strchr(separator + 1, JOB_SEPARATOR)) return false;
    const size_t first = (size_t)(separator - row->definition), second = strlen(separator + 1);
    if (!first || first >= sizeof(source->definition) || !second || second >= sizeof(destination->definition)) return false;
    memcpy(source->definition, row->definition, first);
    source->definition[first] = 0;
    memcpy(destination->definition, separator + 1, second + 1);
    tally->tons = metrics[ROW_TONS].quantity;
    tally->ratios = metrics[ROW_LOADS].quantity;
    tally->workdays = metrics[ROW_WORKDAYS].quantity;
    return ReadPosition(&metrics[ROW_FROM], source) && ReadPosition(&metrics[ROW_TO], destination) &&
           Whole(metrics[ROW_TRIPS].quantity, 1e6, &tally->trips) && tally->trips > 0 &&
           Whole(metrics[ROW_LOADS].capacity, tally->trips, &tally->samples) &&
           Whole(metrics[ROW_TRIPS].capacity, tally->samples, &tally->full) &&
           Whole(metrics[ROW_WORKDAYS].capacity, tally->trips, &tally->timed) &&
           tally->ratios <= tally->samples + 1e-6;
}

bool AnnexRow(void* annex, const HistoryPersistenceRow* row)
{
    static Place source, destination; // reporter thread, and the self-test before there is one
    const char* good = NULL;
    Tally tally = {};
    if (!ReadEvent(row, &source, &destination, &good, &tally)) return false;
    if (annex) AddTrips((Annex*)annex, &source, &destination, good, &tally, (long long)row->year * 365 + row->day);
    return true;
}

// The day itself: without it, a day on which nothing was delivered would not be known to be over,
// and after going back to an older save the trips of the one given up would stay.
const LaneMetric kMetrics[] = { { "vehicles", STATS_UNIT_COUNT }, { "vehicles_out", STATS_UNIT_COUNT } };
bool JobRow(const HistoryPersistenceRow* row);
size_t TicketBytes(const void* annex)
{
    return (size_t)((const Annex*)annex)->count * sizeof(DoJobTicket);
}
const LaneSpec kSpec = {
    "job_tickets", "job_tickets", "J", "__job_tickets_lineage_", "JOBSLINE1\n", "JOBSOWN1\n", "JOBSID1",
    kOffices, 2, kMetrics, IsOffice, JobRow, 0, 0, sizeof(Annex), AnnexRow, sizeof(Annex::tickets), TicketBytes };
bool JobRow(const HistoryPersistenceRow* row) { return LaneRowIsValid(&kSpec, row) || AnnexRow(NULL, row); }

// --- Vehicles -------------------------------------------------------------------------------------------

Trip* FindTrip(const void* vehicle)
{
    int slot = g_vehicles.find(vehicle);
    return slot >= 0 ? &g_trips[slot] : NULL;
}

Trip* AddVehicle(const void* vehicle, unsigned long long office)
{
    if (g_tripCount >= JOB_VEHICLES)
    {
        InterlockedIncrement64(&g_overflows);
        return NULL;
    }
    Trip* trip = &g_trips[g_tripCount];
    memset(trip, 0, sizeof(*trip));
    trip->vehicle = vehicle;
    trip->office = office;
    g_vehicles.put(vehicle, g_tripCount++);
    return trip;
}

void ForgetVehicles(bool onlyUnseen)
{
    if (!onlyUnseen || (!g_seenCount && !g_anyHeld))
    {
        if (g_tripCount) g_vehicles.clear();
        g_tripCount = 0;
        return;
    }
    if (g_seenCount == g_tripCount) return;
    const double elapsed = g_context.elapsedWeight < 0.0 ? NAN : g_context.elapsedWeight;
    // Trips are followed in game-list order, not slot order. Move one tail
    // record per removal rather than compacting and reindexing the whole fleet.
    for (int i = 0; i < g_tripCount; )
    {
        if (g_trips[i].seen && g_trips[i].lastSeen == g_dispatch) { ++i; continue; }
        // The held office day and its trips cover exactly the same elapsed
        // time. Removed, unread and genuinely missed offices never get here.
        if (g_anyHeld && g_heldOffices.findKey(g_trips[i].office) >= 0)
        {
            if (g_trips[i].phase == PHASE_OUT) g_trips[i].workdays += elapsed;
            ++i;
            continue;
        }
        g_vehicles.erase(g_trips[i].vehicle);
        if (i == --g_tripCount) break;
        g_trips[i] = g_trips[g_tripCount];
        g_vehicles.put(g_trips[i].vehicle, i);
    }
}

bool ReadStops(const void* vehicle, const void* const** buildings, const unsigned char** stops, int* count)
{
    const ULONG_PTR first = At<ULONG_PTR>(vehicle, PF_V_ROUTE_BEGIN), last = At<ULONG_PTR>(vehicle, PF_V_ROUTE_END);
    const ULONG_PTR begin = At<ULONG_PTR>(vehicle, PF_V_STOPS_BEGIN), end = At<ULONG_PTR>(vehicle, PF_V_STOPS_END);
    if (!first || !begin || last < first || end < begin || (last - first) % sizeof(void*) ||
        (end - begin) % PF_STOP_STRIDE || (last - first) / sizeof(void*) != (end - begin) / PF_STOP_STRIDE ||
        (last - first) / sizeof(void*) > JOB_STOP_LIMIT) return false;
    *buildings = (const void* const*)first;
    *stops = (const unsigned char*)begin;
    *count = (int)((last - first) / sizeof(void*));
    return true;
}

// Where the vehicle is to load, and where after that to unload.
bool ReadJob(const void* vehicle, const void* office, Place* source, Place* destination)
{
    const void* const* buildings;
    const unsigned char* stops;
    int count = 0;
    if (!ReadStops(vehicle, &buildings, &stops, &count)) return false;
    const void *from = NULL, *to = NULL;
    for (int i = 0; i < count && !to; ++i)
    {
        const unsigned char* stop = stops + (size_t)i * PF_STOP_STRIDE;
        if (!buildings[i] || buildings[i] == office) continue;
        if (!from && stop[PF_D_ACTIVE]) from = buildings[i];
        else if (from && stop[PF_D_UNLOAD + PF_D_ACTIVE]) to = buildings[i];
    }
    return from && to && from != to && PanelReadPlace(from, source->definition, &source->qx, &source->qz) &&
           PanelReadPlace(to, destination->definition, &destination->qx, &destination->qz) &&
           !strchr(source->definition, JOB_SEPARATOR) && !strchr(destination->definition, JOB_SEPARATOR);
}

// Whether the vehicle has stops of one half, to load at (0) or to unload at (PF_D_UNLOAD), and none of them
// is `expected`. No stops at all say nothing: the game takes them away as it goes.
bool SentElsewhere(const void* vehicle, const Place* expected, size_t half)
{
    const void* const* buildings;
    const unsigned char* stops;
    int count = 0;
    bool elsewhere = false;
    if (!ReadStops(vehicle, &buildings, &stops, &count)) return false;
    static Place place;
    for (int i = 0; i < count; ++i)
    {
        if (!buildings[i] || !stops[(size_t)i * PF_STOP_STRIDE + half + PF_D_ACTIVE]) continue;
        if (PanelReadPlace(buildings[i], place.definition, &place.qx, &place.qz) && place.qx == expected->qx &&
            place.qz == expected->qz && strcmp(place.definition, expected->definition) == 0) return false;
        elsewhere = true;
    }
    return elsewhere;
}

// Whether its stops are now of another job than the one it left for: the source until it has loaded and
// whenever it takes on more, the destination while it carries anything and when that gets less.
bool Rerouted(const Trip* trip, double amount)
{
    return ((!trip->good || amount > trip->last) && SentElsewhere(trip->vehicle, &trip->source, 0)) ||
           ((amount > 0.0 || amount < trip->last) && SentElsewhere(trip->vehicle, &trip->destination, PF_D_UNLOAD));
}

void CountTrip(const Trip* trip, void* office)
{
    const double delivered = trip->peak - trip->last;
    Annex* annex = (Annex*)LaneAnnex(g_lane, office);
    // It left with something and nothing was added to it: then that is not from this source.
    if (!annex || !trip->good || delivered < PF_CARGO_NONE || trip->peak - trip->carried < PF_CARGO_NONE)
    {
        InterlockedIncrement64(&g_discarded);
        return;
    }
    Tally tally = {};
    tally.trips = 1;
    tally.tons = delivered;
    if (trip->fill >= 0.0)
    {
        tally.samples = 1;
        tally.ratios = trip->fill > 1.0 ? 1.0 : trip->fill;
        tally.full = (float)trip->fill >= PF_FULL_LOAD_THRESHOLD ? 1 : 0;
    }
    if (_finite(trip->workdays)) { tally.timed = 1; tally.workdays = trip->workdays; }
    const long long today = (long long)g_context.year * 365 + g_context.day;
    const int slot = AddTrips(annex, &trip->source, &trip->destination, trip->goodName, &tally, today);
    // Keep the most recent source last on replay too (A, B, A writes B then A).
    int i = 0;
    for (; i < annex->pendingCount; ++i)
    {
        const Pending* row = &annex->pending[i];
        if (row->slot == slot && row->source.qx == trip->source.qx && row->source.qz == trip->source.qz &&
            !strcmp(row->source.definition, trip->source.definition)) break;
    }
    if (i < annex->pendingCount)
    {
        if (annex->pending[i].ordinal == today) AddTally(&tally, &annex->pending[i].tally);
        else InterlockedIncrement64(&g_droppedDays);
        RemovePending(annex, i);
    }
    if (annex->pendingCount < _countof(annex->pending))
        annex->pending[annex->pendingCount++] = { slot, trip->source, tally, today };
    else InterlockedIncrement64(&g_droppedDays);
    InterlockedIncrement64(&g_counted);
    LaneAnnexChanged(g_lane, office);
}

// One vehicle on one tick. False when it cannot be read.
__declspec(noinline) bool Follow(Trip* trip, void* office, int type, const PanelVehicle& observation, bool loadsKnown)
{
    const void* vehicle = trip->vehicle;
    if (observation.home)
    {
        if (trip->phase == PHASE_OUT) CountTrip(trip, office);
        trip->phase = PHASE_HOME;
        return true;
    }
    if (trip->phase == PHASE_LOST) return true;
    PanelLoad load = {};
    if (loadsKnown) load = observation.load;
    else if (!PanelReadLoad(vehicle, type, &load)) return false;
    const double amount = load.laden ? load.amount : 0.0;
    if (trip->phase == PHASE_HOME)
    {
        trip->good = NULL;
        trip->peak = trip->workdays = 0.0;
        trip->fill = -1.0;
        trip->last = trip->carried = amount;
        if (!ReadJob(vehicle, office, &trip->source, &trip->destination)) { trip->phase = PHASE_LOST; return true; }
        trip->phase = PHASE_OUT;
    }
    trip->workdays += g_context.elapsedWeight >= 0.0 ? g_context.elapsedWeight : NAN;
    if (load.mixed || (load.laden && trip->good && trip->good != load.good) ||
        Rerouted(trip, amount))
    {
        trip->phase = PHASE_LOST;
        InterlockedIncrement64(&g_discarded);
        return true;
    }
    if (load.laden && !trip->good)
    {
        const char* name = (const char*)load.good;
        const size_t length = strnlen(name, sizeof(trip->goodName));
        if (!length || length >= sizeof(trip->goodName) || strpbrk(name, "\"\\")) return false;
        memcpy(trip->goodName, name, length + 1);
        trip->good = load.good;
    }
    if (amount > trip->peak)
    {
        trip->peak = amount;
        trip->fill = load.band == LOAD_FULL || load.band == LOAD_PART ? load.fill : -1.0;
    }
    trip->last = amount;
    return true;
}

__declspec(noinline) bool TryFollow(Trip* trip, void* office, int type, const PanelVehicle& observation, bool loadsKnown)
{
    __try { return Follow(trip, office, type, observation, loadsKnown); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// Days that are over go to the reporter, as soon as it has room for them.
void FlushDays(void* office)
{
    Annex* annex = (Annex*)LaneAnnex(g_lane, office);
    const long long today = (long long)g_context.year * 365 + g_context.day;
    static LaneEvent event;
    if (!annex || !annex->pendingCount || annex->pending[0].ordinal == today) return;
    int sent = 0;
    for (; sent < annex->pendingCount; ++sent)
    {
        const Pending* row = &annex->pending[sent];
        if (row->ordinal == today || !FillEvent(&annex->tickets[row->slot], &row->source, &row->tally, row->ordinal, &event) ||
            !LanePushEvent(g_lane, office, &event)) break;
    }
    annex->pendingCount -= sent;
    if (sent && annex->pendingCount) memmove(annex->pending, annex->pending + sent, annex->pendingCount * sizeof(Pending));
}
} // namespace

const LaneSpec* DoJobTicketsSpec(void) { return &kSpec; }
bool DoJobTicketsEnabled(void) { return g_enabled; }

bool DoJobTicketsInit(const TsmHost* host, bool enabled, const PanelFamilyConfig* config)
{
    g_host = host;
    g_typeDescOffset = config->buildingTypeDescOffset;
    g_typeOffset = config->typeDescTypeOffset;
    if (enabled && !g_lane) g_lane = LaneCreate(host, &kSpec);
    if (enabled && !g_trips) g_trips = (Trip*)calloc(JOB_VEHICLES, sizeof(Trip));
    g_enabled = enabled && g_lane && g_trips;
    PanelShareFleet(g_enabled);
    ForgetVehicles(false);
    if (enabled && !g_enabled && host && host->log) host->log("stats job_tickets FAILED initialization - they are off");
    return g_enabled;
}

void DoJobTicketsBeginDispatch(const LaneDispatchContext* context)
{
    if (!g_enabled) return;
    g_context = *context;
    // The vehicles of the last game are not those of this one, whatever their addresses.
    const long long load = context->contextSettled ? context->loadState : 0;
    if (load && load != g_tripLoad) ForgetVehicles(false);
    if (load) g_tripLoad = load;
    // Most ticks see the whole fleet. Stamp those trips in place instead of
    // visiting every record once to reset it and again to check for absences.
    g_dispatch = g_tripCount ? g_dispatch + 1 : 0;
    g_seenCount = 0;
    if (g_anyHeld) g_heldOffices.clear();
    g_anyHeld = false;
    LaneBeginDispatch(g_lane, context);
    if (LaneOpen(g_lane)) InterlockedExchange64(&g_today, (long long)context->year * 365 + context->day);
}

void DoJobTicketsObserve(void* building, void* typeDescriptor, int type)
{
    if (!g_enabled) return;
    if (!IsOffice(type)) { if (StatsSampleDue()) LaneObserveOther(g_lane, building); return; }
    if (!LaneOpen(g_lane)) return;
    static LaneSample sample; // simulation thread only
    const PanelVehicle* vehicles = NULL;
    bool loadsKnown = false;
    int count = 0, out = 0;
    LaneSample* held = StatsSampleDue() ? NULL : LaneHeldSample(g_lane, building, type);
    LaneOutcome outcome = held ? LANE_SAMPLED :
        PanelTicketOffice(building, typeDescriptor, type, &sample, &vehicles, &count, &out, &loadsKnown);
    if (!held && outcome == LANE_SAMPLED)
    {
        sample.values[0] = { (double)count, 0.0, true };
        sample.values[1] = { (double)out, (double)count, true };
    }
    LaneObserve(g_lane, building, outcome, held ? held : &sample);
    if (outcome != LANE_SAMPLED) return; // its vehicles were not seen on this tick
    Annex* annex = (Annex*)LaneAnnex(g_lane, building);
    if (!annex) return;
    if (!annex->instance) annex->instance = ++g_nextInstance;
    FlushDays(building); // before a trip that ends now begins the new day of its ticket
    if (held)
    {
        g_heldOffices.putKey(annex->instance, 1);
        g_anyHeld = true;
        return;
    }
    for (int i = 0; i < count; ++i)
    {
        Trip* trip = FindTrip(vehicles[i].vehicle);
        if (!trip && !(trip = AddVehicle(vehicles[i].vehicle, annex->instance))) continue;
        if (trip->office != annex->instance) { trip->office = annex->instance; trip->phase = PHASE_LOST; }
        const bool read = TryFollow(trip, building, type, vehicles[i], loadsKnown);
        if (!trip->seen || trip->lastSeen != g_dispatch) ++g_seenCount;
        trip->lastSeen = g_dispatch;
        if (!read && trip->phase == PHASE_OUT) InterlockedIncrement64(&g_discarded);
        if (!read) trip->phase = PHASE_LOST;
        trip->seen = 1;
    }
}

void DoJobTicketsRecordUnread(void* building, int type)
{
    if (g_enabled && (type < 0 || IsOffice(type))) LaneRecordUnread(g_lane, building, IsOffice(type));
}

void DoJobTicketsEndDispatch(void)
{
    if (!g_enabled) return;
    LaneEndDispatch(g_lane);
    // Time passed that nobody watched them in. In a pause there is none.
    if (g_context.elapsedWeight != 0.0) ForgetVehicles(true);
    InterlockedExchange(&g_following, g_tripCount);
}

void DoJobTicketsAbortDispatch(void)
{
    if (!g_enabled) return;
    LaneAbortDispatch(g_lane);
    ForgetVehicles(false);
}

void DoJobTicketsReporterPump(void) { if (g_enabled) LaneReporterPump(g_lane); }

bool DoJobTicketsAssociateSave(const char* sourceFolder, const char* destinationFolder, long long sourceState)
{
    return LaneAssociateSave(g_host, &kSpec, g_lane, sourceFolder, destinationFolder, sourceState);
}

bool DoJobTicketsCopySnapshot(void* officeBuilding, DoJobTicketSnapshot* out)
{
    if (!g_enabled || !officeBuilding || !out) return false;
    LaneAnnexOwner owner;
    if (!LaneCopyAnnex(g_lane, officeBuilding, &owner, out->tickets, sizeof(out->tickets))) return false;
    out->officeBuilding = officeBuilding;
    out->loadState = owner.loadState;
    out->logicalId = owner.logicalId;
    out->generation = owner.generation;
    out->officeType = owner.type;
    memcpy(out->officeName, owner.definition, sizeof(out->officeName));
    out->todayOrdinal = InterlockedCompareExchange64(&g_today, 0, 0);
    out->ticketCount = (int)(owner.bytes / sizeof(DoJobTicket));
    return true;
}

int DoJobTicketsListActive(DoJobTicketSummary* out, int maxOut)
{
    if (!g_enabled || !out || maxOut < 1) return 0;
    static SRWLOCK lock = SRWLOCK_INIT;
    static DoJobTicketSnapshot office;
    void* buildings[kOffices];
    int count = 0;
    AcquireSRWLockExclusive(&lock);
    const int listed = LaneListBuildings(g_lane, buildings, kOffices);
    for (int i = 0; i < listed && count < maxOut; ++i)
    {
        if (!DoJobTicketsCopySnapshot(buildings[i], &office) || !office.ticketCount) continue;
        DoJobTicketSummary* summary = &out[count++];
        memset(summary, 0, sizeof(*summary));
        summary->officeBuilding = office.officeBuilding;
        summary->logicalId = office.logicalId;
        summary->officeType = office.officeType;
        memcpy(summary->officeName, office.officeName, sizeof(summary->officeName));
        summary->ticketCount = office.ticketCount;
        double ratios = 0.0;
        for (int t = 0; t < office.ticketCount; ++t)
        {
            const DoJobTicket* ticket = &office.tickets[t];
            if (DoJobTicketIsRecent(ticket, office.todayOrdinal)) ++summary->recentCount;
            summary->tripsCount += ticket->tripsCount;
            summary->totalTons += ticket->totalTons;
            summary->loadSamples += ticket->loadSamples;
            summary->fullTrips += ticket->fullTrips;
            summary->partTrips += ticket->partTrips;
            ratios += ticket->loadRatioSum;
            if (ticket->lastDeliveredOrdinal > summary->lastDeliveredOrdinal)
                summary->lastDeliveredOrdinal = ticket->lastDeliveredOrdinal;
        }
        summary->avgLoadRatio = summary->loadSamples ? ratios / summary->loadSamples : -1.0;
    }
    ReleaseSRWLockExclusive(&lock);
    return count;
}

void DoJobTicketsGetHealth(DoJobTicketsHealth* out)
{
    memset(out, 0, sizeof(*out));
    if (!g_enabled) return;
    LaneGetHealth(g_lane, &out->lane);
    out->following = InterlockedCompareExchange(&g_following, 0, 0);
    out->trips = (unsigned long long)InterlockedCompareExchange64(&g_counted, 0, 0);
    out->discarded = (unsigned long long)InterlockedCompareExchange64(&g_discarded, 0, 0);
    out->overflows = (unsigned long long)InterlockedCompareExchange64(&g_overflows, 0, 0);
    out->droppedDays = (unsigned long long)InterlockedCompareExchange64(&g_droppedDays, 0, 0);
}

bool DoJobTicketIsRecent(const DoJobTicket* ticket, long long todayOrdinal)
{
    return todayOrdinal - ticket->lastDeliveredOrdinal < JOB_RECENT_DAYS;
}

bool DoJobTicketsSelfTest(const TsmHost* host)
{
    if (!LaneSelfTest(host, &kSpec)) return false;
    // A day of a ticket through a row and back, with a place left of and above the middle of the map.
    static Annex annex;
    static LaneEvent event;
    static HistoryPersistenceRow row, parsed;
    static Place source, destination;
    memset(&annex, 0, sizeof(annex));
    source.qx = -4001; source.qz = 17;
    destination.qx = 9; destination.qz = -80000;
    strcpy_s(source.definition, sizeof(source.definition), "silo_grain");
    strcpy_s(destination.definition, sizeof(destination.definition), "3012345678/food_factory");
    const Tally day = { 3, 2, 1, 3, 25.5, 1.25, 0.75 };
    if (AddTrips(&annex, &source, &destination, "plants", &day, 700) != 0 ||
        !FillEvent(&annex.tickets[0], &source, &day, 700, &event)) return false;
    HistoryPersistenceLane files = {};
    files.baseDir = "";
    files.directory = files.kind = kSpec.directory;
    files.idPrefix = kSpec.idPrefix;
    files.lineagePrefix = kSpec.lineagePrefix;
    files.lineageMagic = kSpec.lineageMagic;
    files.ownerMagic = kSpec.ownerMagic;
    files.identityMagic = kSpec.identityMagic;
    files.maximumUnitKind = STATS_UNIT_COUNT;
    files.validateRow = JobRow;
    memset(&row, 0, sizeof(row));
    row.logicalId = row.generation = row.complete = 1;
    row.samples = event.samples;
    row.weight = row.completeScanWeight = 1.0;
    row.year = event.year;
    row.day = event.day;
    row.resourceCount = event.metricCount;
    memcpy(row.resources, event.metrics, sizeof(event.metrics));
    memcpy(row.definition, event.definition, sizeof(row.definition));
    strcpy_s(row.epoch, sizeof(row.epoch), "E1");
    char line[2048];
    size_t length = 0;
    if (!HistoryPersistenceFormatSchema1Row(&files, &row, line, sizeof(line), &length) ||
        !HistoryPersistenceParseSchema1Row(&files, line, length, &parsed)) return false;
    static Annex again;
    memset(&again, 0, sizeof(again));
    if (!AnnexRow(&again, &parsed) || again.count != 1 ||
        memcmp(&again.tickets[0], &annex.tickets[0], sizeof(annex.tickets[0])) != 0 ||
        again.tickets[0].avgLoadRatio != 0.625 || again.tickets[0].partTrips != 1) return false;
    // More full trips than there were is no row, and neither is a row of the days.
    parsed.resources[ROW_TRIPS].capacity = 3.0;
    if (AnnexRow(NULL, &parsed) || LaneRowIsValid(&kSpec, &row)) return false;
    // One job more than there is room for replaces the one longest without a trip.
    memset(&annex, 0, sizeof(annex));
    for (int i = 0; i <= JOB_TICKETS_PER_OFFICE; ++i)
    {
        destination.qx = i;
        AddTrips(&annex, &source, &destination, "plants", &day, i == 5 ? 100 : 700 + i);
    }
    return annex.count == JOB_TICKETS_PER_OFFICE && FindTicket(&annex, &destination, "plants") == 5;
}
