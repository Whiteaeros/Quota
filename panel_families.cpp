// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// See panel_families.h. Runs on the simulation thread, after the game's own pass over the
// buildings, so what it reads is what that pass left behind.
#include "panel_families.h"
#include "stats_render.h"
#include "stats_localization.h"
#include "tsm_abi.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "stats_crew.h"
#include "stats_sample_range.h"
#include "stats_history_index.h"
#include <float.h>
#include <limits.h>
#include <math.h>
#include "connected_stock.h"
#include <algorithm>
#include <intrin.h>
#include <string.h>

const char* const kServiceGoods[SERVICE_GOODS] = { "food", "meat", "clothes", "eletronics", "alcohol" };

namespace
{
const TsmHost* g_host;
PanelFamilyConfig g_config;
BuildingLane* g_lanes[PANEL_FAMILIES];
double g_weight; // workdays that passed on this tick

#define PEOPLE_LIMIT 4096
#define STORAGE_LIMIT 64 // containerstorage_big.ini has 30
#define ENTRY_LIMIT 64
#define FIELD_LIMIT 512
#define MACHINE_LIMIT 1024
#define TRAILER_LIMIT 64
#define SKILL_LIMIT 64
#define ASSIGNMENT_LIMIT 1024
#define OFFICE_GOODS_LIMIT 128
#define YARD_LIMIT 4096

const LaneMetric kPowerMetrics[POWER_METRICS] = {
    { "electricity_mwh", STATS_UNIT_ELECTRIC }, { "fuel_burned", STATS_UNIT_MASS },
    { "fuel_stock", STATS_UNIT_MASS },          { "staff", STATS_UNIT_COUNT },
    { "engineers", STATS_UNIT_COUNT },          { "factor", STATS_UNIT_UNKNOWN },
};
const LaneMetric kServiceMetrics[SERVICE_METRICS] = {
    { "staff", STATS_UNIT_COUNT },       { "specialists", STATS_UNIT_COUNT },
    { "served", STATS_UNIT_COUNT },      { "waiting", STATS_UNIT_COUNT },
    { "stock_food", STATS_UNIT_MASS },   { "stock_meat", STATS_UNIT_MASS },
    { "stock_clothes", STATS_UNIT_MASS },{ "stock_eletronics", STATS_UNIT_MASS },
    { "stock_alcohol", STATS_UNIT_MASS },
    { "empty_food", STATS_UNIT_UNKNOWN },    { "empty_meat", STATS_UNIT_UNKNOWN },
    { "empty_clothes", STATS_UNIT_UNKNOWN }, { "empty_eletronics", STATS_UNIT_UNKNOWN },
    { "empty_alcohol", STATS_UNIT_UNKNOWN },
};
const LaneMetric kFarmMetrics[FARM_METRICS] = {
    { "crops_store", STATS_UNIT_MASS },    { "crops_in_fields", STATS_UNIT_MASS },
    { "machines_out", STATS_UNIT_COUNT },  { "field_workers", STATS_UNIT_COUNT },
    { "field_growth", STATS_UNIT_UNKNOWN },
};
const LaneMetric kOfficeMetrics[OFFICE_METRICS] = {
    { "vehicles_out", STATS_UNIT_COUNT },  { "out_with_cargo", STATS_UNIT_COUNT },
    { "load", STATS_UNIT_UNKNOWN },        { "parked_with_cargo", STATS_UNIT_COUNT },
    { "goods_gone", STATS_UNIT_COUNT },    { "any_gone", STATS_UNIT_UNKNOWN },
    { "full_loads", STATS_UNIT_COUNT },    { "part_loads", STATS_UNIT_COUNT },
};
const LaneMetric kConstructionMetrics[CONSTRUCTION_METRICS] = {
    { "vehicles_out", STATS_UNIT_COUNT },  { "haulers_with_cargo", STATS_UNIT_COUNT },
    { "hauler_load", STATS_UNIT_UNKNOWN }, { "full_loads", STATS_UNIT_COUNT },
    { "part_loads", STATS_UNIT_COUNT },    { "bus_riders", STATS_UNIT_COUNT },
    { "mechanisms_out", STATS_UNIT_COUNT },
};
const LaneMetric kStandMetrics[STAND_METRICS] = {
    { "generated", STATS_UNIT_MASS },      { "collected", STATS_UNIT_MASS },
    { "stored", STATS_UNIT_MASS },         { "all_full", STATS_UNIT_UNKNOWN },
    { "some_full", STATS_UNIT_UNKNOWN },
};
const LaneMetric kTechnicalMetrics[TECH_METRICS] = {
    { "vehicles_out", STATS_UNIT_COUNT },  { "out_with_load", STATS_UNIT_COUNT },
    { "parked_with_waste", STATS_UNIT_COUNT },
};
static_assert(SERVICE_METRICS <= LANE_MAX_METRICS, "a service has more metrics than a lane holds");

bool IsPower(int type) { return PanelFamilyOfType(type) == PANEL_FAMILY_POWER; }
bool IsService(int type) { return PanelFamilyOfType(type) == PANEL_FAMILY_SERVICES; }
bool IsFarm(int type) { return PanelFamilyOfType(type) == PANEL_FAMILY_FARMS; }
bool IsOffice(int type) { return PanelFamilyOfType(type) == PANEL_FAMILY_DISTRIBUTION; }
bool IsStand(int type) { return PanelFamilyOfType(type) == PANEL_FAMILY_TRASH_STANDS; }
bool IsTechnical(int type) { return PanelFamilyOfType(type) == PANEL_FAMILY_TECHNICAL; }
bool IsConstruction(int type) { return PanelFamilyOfType(type) == PANEL_FAMILY_CONSTRUCTION; }
bool IsRailOffice(int type) { return PanelFamilyOfType(type) == PANEL_FAMILY_RAIL_OFFICE; }
bool PowerRow(const HistoryPersistenceRow* row)
{ return LaneRowIsValid(PanelFamilySpec(PANEL_FAMILY_POWER), row); }
bool ServiceRow(const HistoryPersistenceRow* row)
{ return LaneRowIsValid(PanelFamilySpec(PANEL_FAMILY_SERVICES), row); }
bool FarmRow(const HistoryPersistenceRow* row)
{ return LaneRowIsValid(PanelFamilySpec(PANEL_FAMILY_FARMS), row); }
bool OfficeRow(const HistoryPersistenceRow* row)
{ return LaneRowIsValid(PanelFamilySpec(PANEL_FAMILY_DISTRIBUTION), row); }
bool StandRow(const HistoryPersistenceRow* row)
{ return LaneRowIsValid(PanelFamilySpec(PANEL_FAMILY_TRASH_STANDS), row); }
bool TechnicalRow(const HistoryPersistenceRow* row)
{ return LaneRowIsValid(PanelFamilySpec(PANEL_FAMILY_TECHNICAL), row); }
bool ConstructionRow(const HistoryPersistenceRow* row)
{ return LaneRowIsValid(PanelFamilySpec(PANEL_FAMILY_CONSTRUCTION), row); }
bool RailOfficeRow(const HistoryPersistenceRow* row)
{ return LaneRowIsValid(PanelFamilySpec(PANEL_FAMILY_RAIL_OFFICE), row); }

const LaneSpec kSpecs[PANEL_FAMILIES] = {
    { "power", "power", "P", "__power_lineage_", "POWRLINE1\n", "POWROWN1\n", "POWRID1",
      128, POWER_METRICS, kPowerMetrics, IsPower, PowerRow },
    { "services", "services", "V", "__services_lineage_", "SERVLINE1\n", "SERVOWN1\n", "SERVID1",
      1024, SERVICE_METRICS, kServiceMetrics, IsService, ServiceRow },
    { "farms", "farms", "A", "__farms_lineage_", "FARMLINE1\n", "FARMOWN1\n", "FARMID1",
      128, FARM_METRICS, kFarmMetrics, IsFarm, FarmRow },
    { "distribution", "distribution", "D", "__distribution_lineage_", "DISTLINE1\n", "DISTOWN1\n", "DISTID2",
      PANEL_ROAD_OFFICES, OFFICE_METRICS, kOfficeMetrics, IsOffice, OfficeRow },
    { "trash", "trash", "G", "__trash_lineage_", "TRSHLINE1\n", "TRSHOWN1\n", "TRSHID2",
      1024, STAND_METRICS, kStandMetrics, IsStand, StandRow, STAND_GENERATED, STAND_COLLECTED },
    { "technical", "technical", "K", "__technical_lineage_", "TECHLINE1\n", "TECHOWN1\n", "TECHID2",
      PANEL_TECHNICAL_OFFICES, TECH_METRICS, kTechnicalMetrics, IsTechnical, TechnicalRow },
    { "construction", "construction", "C", "__construction_lineage_", "CONSLINE1\n", "CONSOWN1\n", "CONSID2",
      256, CONSTRUCTION_METRICS, kConstructionMetrics, IsConstruction, ConstructionRow },
    // An office records the same whether it sends trucks or trains.
    { "rail_office", "rail_office", "R", "__rail_office_lineage_", "RDO_LINE1\n", "RDO_OWN1\n", "RDO_ID2",
      PANEL_RAIL_OFFICES, OFFICE_METRICS, kOfficeMetrics, IsRailOffice, RailOfficeRow },
};

template <typename T> const T& At(const void* object, size_t offset)
{ return *(const T*)((const unsigned char*)object + offset); }

bool FiniteNonnegative(double value) { return _finite(value) != 0 && value >= 0.0; }

void Measure(LaneSample* sample, int metric, double quantity, double capacity = 0.0)
{
    sample->values[metric].quantity = quantity;
    sample->values[metric].capacity = capacity;
    sample->values[metric].measured = true;
}

// A std::vector's first two pointers. Check shape and optionally the user
// address range; the enclosing sample handles faults on the actual loads.
bool ReadVector(const void* object, size_t offset, size_t stride, size_t limit,
                const unsigned char** begin, int* count, bool ask = true)
{
    const ULONG_PTR first = At<ULONG_PTR>(object, offset);
    const ULONG_PTR last = At<ULONG_PTR>(object, offset + sizeof(void*));
    *begin = (const unsigned char*)first;
    *count = 0;
    if (last < first || (!first && last) || (last - first) % stride != 0 ||
        (last - first) / stride > limit) return false;
    *count = (int)((last - first) / stride);
    return !*count || !ask || StatsSampleRange(*begin, (size_t)(last - first));
}

bool ReadName(const unsigned char* source, char* out, size_t capacity)
{
    if (!StatsSampleRange(source, capacity)) return false;
    const unsigned char* end = (const unsigned char*)memchr(source, 0, capacity);
    if (!end || end == source) return false;
    for (const unsigned char* at = source; at < end; ++at)
        if (*at < 32 || *at == '"' || *at == '\\') return false;
    memcpy(out, source, (size_t)(end - source) + 1);
    return true;
}

// The name is the first field of a resource. Compare only short literals
// inside the guarded sample, never beyond the PF_R_UNIT field.
bool ResourceIs(const void* resource, const char* name)
{ return memcmp(resource, name, strlen(name) + 1) == 0; }

// How many in a list of people hold a specialist's post. False when one cannot be read. A list
// is walked without asking about each person first: there can be thousands a tick.
bool CountSpecialists(const void* const* people, int count, int* specialists)
{
    int found = 0;
    __try
    {
        for (int i = 0; i < count; ++i)
            if (At<unsigned char>(people[i], PF_P_SPECIALIST)) ++found;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    *specialists = found;
    return true;
}

// Ordinary and specialist posts. The game fills them from one list and tells them apart by the
// person (0x1962BB, 0x76592E); a building type without specialist posts has only the one kind.
bool ReadStaff(const void* building, const void* typeDesc, bool split, LaneSample* sample,
               int staffMetric, int specialistMetric)
{
    const unsigned char* people;
    int count = 0, specialists = 0;
    if (!ReadVector(building, g_config.workersBeginOffset, sizeof(void*), PEOPLE_LIMIT, &people, &count))
        return false;
    const int needed = At<int>(typeDesc, g_config.workersNeededOffset);
    const int needSpecialists = split ? At<int>(typeDesc, PF_T_SPECIALISTS) : 0;
    if (needed < 0 || needed > PEOPLE_LIMIT || needSpecialists < 0 || needSpecialists > PEOPLE_LIMIT)
        return false;
    if (needSpecialists && !CountSpecialists((const void* const*)people, count, &specialists)) return false;
    // Count posts by type even when one limit is zero: those still on shift do not change roles.
    const bool limits = StatsCrewLayout(g_config.workersBeginOffset, g_config.workersNeededOffset);
    if (needed) Measure(sample, staffMetric, count - specialists,
                        limits ? StatsEffectiveCrew(building, needed) : needed);
    if (needSpecialists) Measure(sample, specialistMetric, specialists,
                                 limits ? StatsEffectiveCrew(building, needSpecialists, true) : needSpecialists);
    return true;
}

// Calls visit(resource, quantity, capacity) for every good on a building's shelves that the
// player has not switched off. Water and sewage tanks are no shelves, and refuse is one only to
// whoever wants it.
template <typename Visit>
bool WalkShelves(const void* building, bool ask, bool refuse, Visit visit)
{
    const unsigned char* records;
    int recordCount = 0;
    if (!ReadVector(building, PF_B_STORAGES, PF_S_STRIDE, STORAGE_LIMIT, &records, &recordCount, ask))
        return false;
    for (int r = 0; r < recordCount; ++r)
    {
        const unsigned char* record = records + (size_t)r * PF_S_STRIDE;
        const int kind = At<int>(record, PF_S_KIND);
        if (kind < 0 || kind >= PF_S_KIND_COUNT) return false;
        if (kind == PF_S_KIND_WATER || kind == PF_S_KIND_SEWAGE) continue;
        if (kind == PF_S_KIND_REFUSE && !refuse) continue;
        const unsigned char* entries;
        const unsigned char* allocations;
        int count = 0, allocated = 0;
        // A store without allocations has an empty vector. One that makes no sense is not the same:
        // it may have said that a good is switched off here.
        if (!ReadVector(record, 0, PF_S_ENTRY_STRIDE, ENTRY_LIMIT, &entries, &count, ask) ||
            !ReadVector(record, PF_S_ALLOCATIONS, PF_S_ENTRY_STRIDE, ENTRY_LIMIT, &allocations, &allocated, ask))
            return false;
        const double room = At<float>(record, PF_S_CAPACITY);
        for (int e = 0; e < count; ++e)
        {
            const unsigned char* entry = entries + (size_t)e * PF_S_ENTRY_STRIDE;
            const unsigned char* resource = At<const unsigned char*>(entry, 0);
            const size_t coefficient = PF_R_COEFFICIENT + (size_t)kind * PF_R_COEFFICIENT_STEP;
            double quantity = At<float>(entry, 8);
            if (!_finite(quantity) || (ask && !StatsSampleRange(resource, coefficient + sizeof(float)))) return false;
            // The shop tick takes the last of a good without stopping at zero (0x18B3DD).
            if (quantity < 0.0) quantity = 0.0;
            double capacity = room * At<float>(resource, coefficient);
            if (allocated == count)
            {
                const unsigned char* allocation = allocations + (size_t)e * PF_S_ENTRY_STRIDE;
                const double share = At<float>(allocation, 8), limited = At<float>(allocation, 12);
                if (limited > 0.5 && !(share > 0.0)) continue; // switched off here
                if (limited > 0.5) capacity *= share;
            }
            visit(resource, quantity, FiniteNonnegative(capacity) ? capacity : 0.0);
        }
    }
    return true;
}

template <typename Visit>
bool ReadShelves(const void* building, Visit visit) { return WalkShelves(building, true, true, visit); }

double ReadCrops(const void* building, double* capacity, bool* ok)
{
    double quantity = 0.0, room = 0.0;
    *ok = ReadShelves(building, [&](const void* resource, double amount, double space) {
        if (!ResourceIs(resource, "plants")) return;
        quantity += amount;
        room += space;
    });
    if (capacity) *capacity = room;
    return quantity;
}

// The entry of a recipe that `accept` takes, or NULL.
template <typename Accept>
bool FindInRecipe(const void* typeDesc, size_t offset, const void** found, Accept accept)
{
    const unsigned char* entries;
    int count = 0;
    *found = NULL;
    if (!ReadVector(typeDesc, offset, g_config.recipeEntrySize, ENTRY_LIMIT, &entries, &count)) return false;
    for (int i = 0; i < count && !*found; ++i)
    {
        const void* resource = At<const void*>(entries, (size_t)i * g_config.recipeEntrySize);
        if (!StatsSampleRange(resource, PF_R_UNIT + sizeof(int))) return false;
        if (accept(resource)) *found = resource;
    }
    return true;
}

// A held recipe is only a pair of resource keys. Never reuse a previous
// tick's amounts, including a measured zero when this tick was unknown.
void ReadTransactions(LaneSample* sample, const PanelTransactions* transactions)
{
    const void* electricity = sample->product;
    const void* fuel = sample->fuel;
    sample->values[POWER_ELECTRICITY].measured = sample->values[POWER_FUEL].measured = false;
    if (transactions && transactions->known && g_weight > 0.0)
    {
        double made = 0.0, burned = 0.0;
        for (int i = 0; i < transactions->count; ++i)
        {
            if (transactions->items[i].resource == electricity) made += transactions->items[i].produced;
            if (fuel && transactions->items[i].resource == fuel) burned += transactions->items[i].consumed;
        }
        Measure(sample, POWER_ELECTRICITY, made / g_weight);
        // Power out of nothing means the fuel went by unseen. That is not a measured zero.
        if (fuel && (burned > 0.0 || !(made > 0.0))) Measure(sample, POWER_FUEL, burned / g_weight);
    }
}

LaneOutcome ReadPower(const void* building, const void* typeDesc, LaneSample* sample,
                      const PanelTransactions* transactions)
{
    const void* electricity = NULL;
    const void* fuel = NULL;
    if (!FindInRecipe(typeDesc, g_config.productionRecipesOffset, &electricity, [](const void* resource) {
            return At<int>(resource, PF_R_UNIT) == PF_R_UNIT_ELECTRIC && ResourceIs(resource, "eletric"); }) ||
        // A reactor's recipe also lists its cooling water and the containers its fuel comes in.
        !FindInRecipe(typeDesc, g_config.consumptionRecipesOffset, &fuel, [](const void* resource) {
            return At<int>(resource, PF_R_UNIT) >= 0 && !ResourceIs(resource, "water") &&
                   !ResourceIs(resource, "usagewater") && !ResourceIs(resource, "vehicles"); }))
        return LANE_UNREADABLE;
    if (!electricity) return LANE_NOT_ELIGIBLE;
    // `waste` stands for whatever mix the incinerator is fed. Neither what is burned nor what is
    // in stock goes by that name, so nothing is claimed about its fuel.
    if (fuel && ResourceIs(fuel, "waste")) fuel = NULL;

    sample->product = electricity;
    sample->fuel = fuel;
    ReadTransactions(sample, transactions);
    if (!ReadStaff(building, typeDesc, true, sample, POWER_STAFF, POWER_ENGINEERS)) return LANE_UNREADABLE;
    const double factor = At<float>(building, g_config.factorOffset);
    if (!FiniteNonnegative(factor)) return LANE_UNREADABLE;
    Measure(sample, POWER_FACTOR, factor);
    if (fuel)
    {
        double stock = 0.0;
        if (!ReadShelves(building, [&](const void* resource, double quantity, double) {
                if (resource == fuel) stock += quantity; })) return LANE_UNREADABLE;
        stock += ConnectedStock::Read(building, fuel, false, stock).quantity;
        Measure(sample, POWER_FUEL_STOCK, stock);
    }
    return LANE_SAMPLED;
}

LaneOutcome ReadService(const void* building, const void* typeDesc, LaneSample* sample)
{
    const bool split = sample->type == PF_SCHOOL || sample->type == PF_HOSPITAL;
    if (!ReadStaff(building, typeDesc, split, sample, SERVICE_STAFF, SERVICE_SPECIALISTS))
        return LANE_UNREADABLE;
    const unsigned char* people;
    int visitors = 0;
    const double raw = At<float>(building, PF_B_SERVICE_PLACES);
    if (!ReadVector(building, PF_B_VISITORS_BEGIN, sizeof(void*), PEOPLE_LIMIT, &people, &visitors) ||
        !_finite(raw) || raw > 1e6) return LANE_UNREADABLE;
    // The game compares positions in the list with this number cut to a whole one (0x18AFE0).
    const int places = raw > 0.0 ? (int)raw : 0;
    Measure(sample, SERVICE_SERVED, visitors < places ? visitors : places, places);
    Measure(sample, SERVICE_WAITING, visitors > places ? visitors - places : 0);
    if (sample->type != PF_SHOP && sample->type != PF_PUB) return LANE_SAMPLED;

    double stock[SERVICE_GOODS] = {};
    bool sold[SERVICE_GOODS] = {};
    if (!ReadShelves(building, [&](const void* resource, double quantity, double) {
            for (int good = 0; good < SERVICE_GOODS; ++good)
                if (ResourceIs(resource, kServiceGoods[good]))
                {
                    stock[good] += quantity;
                    sold[good] = true;
                    return;
                }
        })) return LANE_UNREADABLE;
    for (int good = 0; good < SERVICE_GOODS; ++good)
        if (sold[good])
        {
            Measure(sample, SERVICE_STOCK + good, stock[good]);
            // A customer is served while there is any at all (0x18B0CA).
            Measure(sample, SERVICE_EMPTY + good, stock[good] > 0.0 ? 0.0 : 1.0, 1.0);
        }
    return LANE_SAMPLED;
}

// How many machines have this farm for their home, and how many of them are on a job. One that
// is at the farm, or on its way back there, has the farm itself for its destination.
bool CountMachines(const void* const* machines, int count, const void* farm, int* total, int* out)
{
    int home = 0, working = 0;
    __try
    {
        for (int i = 0; i < count; ++i)
        {
            const void* machine = machines[i];
            if (!machine || At<const void*>(machine, PF_V_PARENT) ||
                At<const void*>(machine, PF_V_HOME) != farm) continue;
            ++home;
            const void* destination = At<const void*>(machine, PF_V_DESTINATION);
            if (!destination)
            {
                // Between two legs the next stop is the first of its route (0x1888CF).
                const void* const* route = At<const void* const*>(machine, PF_V_ROUTE_BEGIN);
                if (route != At<const void* const*>(machine, PF_V_ROUTE_END)) destination = *route;
            }
            if (destination && destination != farm) ++working;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    *total = home;
    *out = working;
    return true;
}

LaneOutcome ReadFarm(const void* building, LaneSample* sample)
{
    bool ok = false;
    double capacity = 0.0;
    const double store = ReadCrops(building, &capacity, &ok);
    if (!ok) return LANE_UNREADABLE;
    Measure(sample, FARM_STORE, store, capacity);

    const unsigned char* list;
    int count = 0, total = 0, out = 0;
    if (!ReadVector(building, PF_B_MACHINES_BEGIN, sizeof(void*), MACHINE_LIMIT, &list, &count) ||
        !CountMachines((const void* const*)list, count, building, &total, &out)) return LANE_UNREADABLE;
    Measure(sample, FARM_MACHINES_OUT, out, total);

    if (!ReadVector(building, PF_B_FARM_FIELDS_BEGIN, sizeof(void*), FIELD_LIMIT, &list, &count))
        return LANE_UNREADABLE;
    double crops = 0.0, growth = 0.0;
    int fields = 0, workers = 0;
    for (int i = 0; i < count; ++i)
    {
        const void* field = ((const void* const*)list)[i];
        const void* typeDesc = StatsSampleRange(field, PF_B_FIELD_GROWTH + sizeof(float))
            ? At<const void*>(field, g_config.buildingTypeDescOffset) : NULL;
        if (!StatsSampleRange(typeDesc, g_config.typeDescTypeOffset + sizeof(int))) return LANE_UNREADABLE;
        if (At<int>(typeDesc, g_config.typeDescTypeOffset) != PF_FIELD ||
            !(At<float>(field, g_config.completionOffset) >= 0.999f)) continue;
        const unsigned char* people;
        int present = 0;
        const double grown = At<float>(field, PF_B_FIELD_GROWTH);
        crops += ReadCrops(field, NULL, &ok);
        if (!ok || !_finite(grown) ||
            !ReadVector(field, g_config.workersBeginOffset, sizeof(void*), PEOPLE_LIMIT, &people, &present))
            return LANE_UNREADABLE;
        growth += grown < 0.0 ? 0.0 : grown > 1.0 ? 1.0 : grown;
        workers += present;
        ++fields;
    }
    if (!fields) return LANE_SAMPLED; // a farm without fields has no growth, not a growth of 0
    Measure(sample, FARM_IN_FIELDS, crops);
    Measure(sample, FARM_FIELD_WORKERS, workers);
    Measure(sample, FARM_GROWTH, growth / fields);
    return LANE_SAMPLED;
}

bool HoldsGoods(int kind) { return kind >= 0 && kind < PF_S_KIND_COUNT && kind != PF_S_KIND_PEOPLE; }

// Whether a vehicle and its trailers carry any goods, and how full of them they are, 0 to 1. The
// room is counted as the game counts it before it loads (0x6F1E00). -1 when nobody can say:
// refuse is a mix, two goods at once share the room in a way that is not known, and a load is no
// share of the room of only some of the units. An empty vehicle has a band only if it would have
// had one with a load: a type, a room for goods in every unit made for them, and none for refuse.
// `whole`: the room of the whole unit, whatever share of it the order is for; see the header on trains.
bool ReadLoad(const void* vehicle, bool whole, PanelLoad* load)
{
    const unsigned char* trailers;
    int count = 0;
    if (!ReadVector(vehicle, PF_V_TRAILERS_BEGIN, sizeof(void*), TRAILER_LIMIT, &trailers, &count, false))
        return false;
    const void* good = NULL;
    double amount = 0.0, room = 0.0;
    bool unknown = false, holds = false, roomless = false, refuse = false, other = false, mixed = false;
    for (int pass = 0; pass < 2 && (!pass || good); ++pass)
        for (int i = -1; i < count; ++i)
        {
            const void* unit = i < 0 ? vehicle : ((const void* const*)trailers)[i];
            const void* type = At<const void*>(unit, PF_V_TYPE);
            const int kind = type ? At<int>(type, PF_VT_KIND) : -1;
            if (kind < 0 || kind > PF_VT_KIND_NONE) unknown = true;
            if (HoldsGoods(kind))
            {
                const double size = At<float>(type, PF_VT_CAPACITY);
                if (FiniteNonnegative(size) && size > 0.0) holds = true;
                else roomless = true;
                if (kind == PF_S_KIND_REFUSE) refuse = true;
            }
            if (At<const void*>(unit, PF_V_CARRIED_BEGIN) != At<const void*>(unit, PF_V_CARRIED_END)) other = true;
            const unsigned char* cargo;
            int entries = 0;
            if (!ReadVector(unit, PF_V_CARGO_BEGIN, PF_S_ENTRY_STRIDE, ENTRY_LIMIT, &cargo, &entries, false))
                return false;
            for (int e = 0; e < entries; ++e)
            {
                const unsigned char* entry = cargo + (size_t)e * PF_S_ENTRY_STRIDE;
                const void* resource = At<const void*>(entry, 0);
                const double carried = At<float>(entry, 8);
                if (!resource || !_finite(carried)) return false;
                if (At<int>(resource, PF_R_UNIT) < 0 && carried > 0.0) other = true;
                if (At<int>(resource, PF_R_UNIT) < 0) continue; // no goods; the panel skips them too
                if (!pass && carried >= PF_CARGO_NONE)
                {
                    if (kind == PF_S_KIND_REFUSE || (good && good != resource)) mixed = true;
                    if (!good) good = resource;
                }
                if (!pass || resource != good) continue;
                double space = 0.0;
                const double share = whole ? 1.0 : At<float>(entry, 12);
                if (kind >= 0 && kind < PF_S_KIND_COUNT)
                    space = (double)At<float>(type, PF_VT_CAPACITY) * share *
                            At<float>(resource, PF_R_COEFFICIENT + (size_t)kind * PF_R_COEFFICIENT_STEP);
                if (!FiniteNonnegative(space) || (carried > 0.0 && !(space > 0.0))) unknown = true;
                amount += carried;
                room += space;
            }
        }
    unknown = unknown || mixed;
    load->good = good;
    load->amount = amount;
    load->mixed = mixed;
    load->laden = good != NULL;
    load->fill = good && !unknown && room > 0.0 ? amount / room : -1.0;
    load->hauler = holds && !refuse;
    load->other = other;
    if (unknown || !holds || roomless || refuse || other || (good && load->fill < 0.0)) load->band = LOAD_UNKNOWN;
    else if (!good) load->band = LOAD_EMPTY;
    else load->band = (float)load->fill >= PF_FULL_LOAD_THRESHOLD ? LOAD_FULL : LOAD_PART;
    return true;
}

// Unlike the daily counts, this list only describes the last complete dispatch. Keep
// the work in progress private to the simulation thread. Swap the two tables under
// a short lock: readers never follow a vehicle pointer or see a partial walk.
struct EmptyTarget
{
    wchar_t custom[128];
    char definition[LANE_DEFINITION_CAPACITY];
    char resource[64];
    bool sourcesHadStock;
};
struct StuckOffice
{
    void* building;
    int family, count;
    PanelStuckVehicle vehicles[PANEL_STUCK_LIMIT];
    int typeName[PANEL_STUCK_LIMIT]; // translation on demand, not on the simulation thread
    int emptyCount;
    bool sourcesHadStock;
    EmptyTarget empty[PANEL_EMPTY_LIMIT];
};
// Live details from one complete building walk, including shared fuel runways.
struct SharedFuel
{
    int count;
    StatsIndex<ConnectedStock::MAX_PLANTS> index;
    double days[ConnectedStock::MAX_PLANTS];
};
struct StuckFrame
{
    SharedFuel fuel;
    char epoch[LANE_EPOCH_CAPACITY];
    long long loadState;
    int count;
    static constexpr int limit = PANEL_ROAD_OFFICES + PANEL_RAIL_OFFICES + PANEL_TECHNICAL_OFFICES;
    StatsHistoryIndex<limit> index;
    StuckOffice offices[limit];
};
StuckFrame g_stuckFrames[2];
StuckFrame* g_writing = &g_stuckFrames[0];
StuckFrame* g_published = &g_stuckFrames[1];
bool g_sameLoad; // simulation thread, between BeginDispatch and PublishStuck
SRWLOCK g_stuckLock = SRWLOCK_INIT;
bool (*g_stuckLoad)(long long*);
const void* g_seenVehicles[PANEL_STUCK_LIMIT]; // for just this office on the simulation thread

StuckOffice* NextOffice()
{
    return g_writing->count < (int)_countof(g_writing->offices) ? &g_writing->offices[g_writing->count] : NULL;
}

// The simulation thread cannot swap frames until the end of this dispatch.
// Carry only populated tooltip rows, not a whole 8 KB office per skipped tick.
void HoldOffice(StuckOffice* office, void* building, int family)
{
    int i = g_published->index.find(building);
    if (i < 0 || !g_sameLoad) return;
    const StuckOffice& last = g_published->offices[i];
    if (last.family != family) return;
    office->count = last.count;
    office->emptyCount = last.emptyCount;
    office->sourcesHadStock = last.sourcesHadStock;
    memcpy(office->vehicles, last.vehicles, last.count * sizeof(last.vehicles[0]));
    memcpy(office->typeName, last.typeName, last.count * sizeof(last.typeName[0]));
    memcpy(office->empty, last.empty, last.emptyCount * sizeof(last.empty[0]));
}

void SharedRunways()
{
    using namespace ConnectedStock;
    SharedFuel& result = g_writing->fuel;
    if (result.count) result.index.clear();
    result.count = 0;
    if (!g_writing->loadState) return;
    // A pause takes no heat samples. Keep the estimate from this same load.
    if (g_weight == 0.0 && g_sameLoad)
    {
        result = g_published->fuel;
        return;
    }
    Remember(); // also keep a lone plant; a second may be built on its off-tick
    if (!(_finite(g_weight) && g_weight > 0.0) || walk.count < 2) return;
    // Heat supplied its rates when publishing. Power days are available after LaneEndDispatch.
    BuildingLane* power = PanelFamilyLane(PANEL_FAMILY_POWER);
    for (int i = 0; power && i < walk.count; ++i)
    {
        Plant* plant = &walk.plants[i];
        const LaneHistory* history = LanePublishedHistory(power, plant->building, g_writing->loadState);
        if (history)
            RecordBurn(*history, [](const LaneDay& day) { return day.values[POWER_FUEL].quantity; },
                       plant, LANE_RECENT_DAYS);
    }

    // Only this store's consumers compete for its stock. Local and private stores
    // last at the plant's own rate; neither is divided by a neighbour's burn.
    for (int i = 0; i < walk.count; ++i)
    {
        Plant& plant = walk.plants[i];
        if (plant.burn > 0.0) plant.days = plant.local / plant.burn;
    }
    std::sort(walk.draws, walk.draws + walk.used, [](const Draw& a, const Draw& b) {
        if (a.supplier != b.supplier) return (ULONG_PTR)a.supplier < (ULONG_PTR)b.supplier;
        return (ULONG_PTR)a.fuel < (ULONG_PTR)b.fuel;
    });
    for (int first = 0; first < walk.used; )
    {
        int end = first;
        double burn = 0.0;
        while (end < walk.used && walk.draws[end].supplier == walk.draws[first].supplier &&
               walk.draws[end].fuel == walk.draws[first].fuel)
            burn += walk.draws[end++].plant->burn;
        for (int i = first; i < end; ++i)
        {
            Plant& plant = *walk.draws[i].plant;
            if (plant.burn <= 0.0) continue;
            plant.days += walk.draws[i].quantity / burn;
            if (burn > plant.burn) plant.shared = true;
        }
        first = end;
    }
    for (int i = 0; i < walk.count; ++i)
    {
        const Plant& plant = walk.plants[i];
        if (!plant.shared || !_finite(plant.days)) continue;
        result.index.put(plant.building, result.count);
        result.days[result.count++] = plant.days;
    }
}

// The tickets are sampled immediately after the office on the simulation thread.
// Keep just that one successful observation, never pointers to game-owned arrays.
bool g_shareFleet;
const void* g_fleetOffice;
const void* g_fleetDescriptor;
LaneSample g_sample;
PanelVehicle g_fleet[MACHINE_LIMIT];

void PublishStuck(bool complete)
{
    g_fleetOffice = NULL;
    if (complete) SharedRunways();
    else
    {
        ConnectedStock::held.index.clear();
        if (g_writing->fuel.count) g_writing->fuel.index.clear();
        if (g_writing->count) g_writing->index.clear();
        g_writing->fuel.count = g_writing->count = 0;
    }
    AcquireSRWLockExclusive(&g_stuckLock);
    StuckFrame* old = g_published;
    g_published = g_writing;
    g_writing = old;
    ReleaseSRWLockExclusive(&g_stuckLock);
}

// The callback copies only snapshot data. Resolve names after dropping the lock.
template <typename Copy>
int CopyOfficeDetail(int family, void* building, Copy copy)
{
    long long now = 0;
    if (!building || !PanelFamilyLane(family) || !g_stuckLoad || !g_stuckLoad(&now) || !now) return 0;
    int count = 0;
    AcquireSRWLockShared(&g_stuckLock);
    if (now == g_published->loadState)
    {
        for (int i = g_published->index.find(building); i >= 0; i = g_published->index.next(i))
        {
            const StuckOffice* office = &g_published->offices[i];
            if (office->family != family) continue;
            count = copy(office);
            break;
        }
    }
    ReleaseSRWLockShared(&g_stuckLock);
    return count;
}

// Don't let a bad name spoil the measurements, or turn one tooltip row into several.
template <size_t N>
__declspec(noinline) bool CopyLiveName(const wchar_t* text, wchar_t (&name)[N])
{
    if (!text) return false;
    __try
    {
        wchar_t copy[N];
        bool high = false;
        for (size_t i = 0; i < N; ++i)
        {
            const wchar_t c = copy[i] = ((const volatile wchar_t*)text)[i];
            if (high != (c >= 0xDC00 && c <= 0xDFFF)) return false;
            high = c >= 0xD800 && c <= 0xDBFF;
            if (!c && i)
            {
                memcpy(name, copy, (i + 1) * sizeof(wchar_t));
                return true;
            }
            if (c < L' ' || (c >= 127 && c <= 159) || c == 0x2028 || c == 0x2029) return false;
        }
        return false;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void NoteStuck(const void* vehicle, const void* resource, double tons, bool mixedWaste = false)
{
    StuckOffice* office = NextOffice();
    if (!office || office->count >= PANEL_STUCK_LIMIT || !(tons >= PF_CARGO_NONE) || !_finite(tons)) return;
    const int next = office->count;
    for (int i = 0; i < next; ++i) if (g_seenVehicles[i] == vehicle) return;
    __try
    {
        PanelStuckVehicle* row = &office->vehicles[next];
        memset(row, 0, sizeof(*row));
        if (mixedWaste) strcpy_s(row->resourceName, sizeof(row->resourceName), "waste");
        else if (!ReadName((const unsigned char*)resource, row->resourceName, sizeof(row->resourceName))) return;
        row->tons = tons;
        office->typeName[next] = 0;
        if (!At<unsigned char>(vehicle, PF_V_NAMED) ||
            !CopyLiveName((const wchar_t*)((const unsigned char*)vehicle + PF_V_NAME), row->vehicleName))
        {
            const unsigned char* type = At<const unsigned char*>(vehicle, PF_V_TYPE);
            if (!type) return;
            office->typeName[next] = At<int>(type, PF_VT_NAME_ID);
            char definition[PF_VT_NAME_ID - PF_VT_DEFINITION];
            if (ReadName(type + PF_VT_DEFINITION, definition, sizeof(definition)))
                MultiByteToWideChar(CP_UTF8, 0, definition, -1, row->vehicleName, PF_V_NAME_CAPACITY);
        }
        g_seenVehicles[next] = vehicle;
        ++office->count;
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// `banded` are those that are full, part loaded or empty, and nobody can say of the others.
struct Fleet { int home, out, laden, weighed, parkedLaden, banded, full, part; double fill; };

// Of a train office, its locomotives. Its wagons can be in the same list.
bool IsLocomotive(const void* vehicle)
{
    const void* type = At<const void*>(vehicle, PF_V_TYPE);
    return type && At<int>(type, PF_VT_CLASS) == PF_VT_CLASS_LOCOMOTIVE;
}

// The vehicles that have this office for their home, as its panel counts them (0x77A79E, for trains
// 0x77E420). The list also holds whoever is visiting.
bool ReadFleet(const void* const* vehicles, int count, const void* office, bool trains, Fleet* fleet)
{
    Fleet found = {};
    __try
    {
        for (int i = 0; i < count; ++i)
        {
            const void* vehicle = vehicles[i];
            if (!vehicle || At<const void*>(vehicle, PF_V_PARENT) ||
                At<const void*>(vehicle, PF_V_HOME) != office) continue;
            if (trains && !IsLocomotive(vehicle)) continue;
            PanelLoad load = {};
            if (!ReadLoad(vehicle, trains, &load)) return false;
            if (g_shareFleet) g_fleet[found.home] = { vehicle, false, load };
            ++found.home;
            if (At<const void*>(vehicle, PF_V_STANDS_IN) == office)
            {
                if (g_shareFleet) g_fleet[found.home - 1].home = true;
                if (load.laden) ++found.parkedLaden;
                if (!trains && load.laden) NoteStuck(vehicle, load.good, load.amount);
                continue;
            }
            ++found.out;
            if (load.laden) ++found.laden;
            if (load.fill >= 0.0) { ++found.weighed; found.fill += load.fill; }
            if (load.band != LOAD_UNKNOWN) ++found.banded;
            if (load.band == LOAD_FULL) ++found.full;
            if (load.band == LOAD_PART) ++found.part;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    *fleet = found;
    return true;
}

// Whether a vehicle does work of its own on a site: it has no room for anything, and one of the
// skills the game sends for. A snow plough or a harvester has another skill.
bool ReadMechanism(const void* vehicle, bool* mechanism)
{
    const void* type = At<const void*>(vehicle, PF_V_TYPE);
    *mechanism = false;
    if (!type || At<int>(type, PF_VT_KIND) != PF_VT_KIND_NONE) return true;
    const unsigned char* skills;
    int count = 0;
    if (!ReadVector(type, PF_VT_SKILLS_BEGIN, PF_VT_SKILL_STRIDE, SKILL_LIMIT, &skills, &count, false))
        return false;
    for (int i = 0; i < count; ++i)
        switch (At<int>(skills, (size_t)i * PF_VT_SKILL_STRIDE))
        {
        case PF_SKILL_EXCAVATOR: case PF_SKILL_CRANE: case PF_SKILL_BULLDOZER: case PF_SKILL_ASPHALT:
        case PF_SKILL_ROLLING: *mechanism = true;
        }
    return true;
}

// The people on board of a vehicle and its trailers, and the seats there are, in whole people as
// the game lets them in (0x872A55). No seats in what is no bus.
bool ReadRiders(const void* vehicle, double* riders, double* seats)
{
    const unsigned char* trailers;
    int count = 0;
    if (!ReadVector(vehicle, PF_V_TRAILERS_BEGIN, sizeof(void*), TRAILER_LIMIT, &trailers, &count, false))
        return false;
    *riders = *seats = 0.0;
    for (int i = -1; i < count; ++i)
    {
        const void* unit = i < 0 ? vehicle : ((const void* const*)trailers)[i];
        const void* type = At<const void*>(unit, PF_V_TYPE);
        if (!type || At<int>(type, PF_VT_KIND) != PF_S_KIND_PEOPLE) continue;
        const unsigned char* people;
        int aboard = 0;
        const double places = At<float>(type, PF_VT_CAPACITY);
        if (!FiniteNonnegative(places) || places > PEOPLE_LIMIT) continue; // of so many seats nobody knows
        if (!ReadVector(unit, PF_V_PEOPLE_BEGIN, sizeof(void*), PEOPLE_LIMIT, &people, &aboard, false))
            return false;
        *riders += aboard;
        *seats += floor(places);
    }
    if (*riders > *seats) *riders = *seats;
    return true;
}

struct Crew
{
    int home, out, haulersOut, laden, weighed, banded, full, part, mechanisms, mechanismsOut;
    double fill, riders, seats;
};

// The vehicles of a construction office, told apart as its tick tells them (0x16FADF): one with no
// room is a mechanism, one with seats a bus, and one with room for goods hauls material. Whatever
// is none of them is only counted as a vehicle.
bool ReadCrew(const void* const* vehicles, int count, const void* office, Crew* crew)
{
    Crew found = {};
    __try
    {
        for (int i = 0; i < count; ++i)
        {
            const void* member = vehicles[i];
            if (!member || At<const void*>(member, PF_V_PARENT)) continue;
            if (At<const void*>(member, PF_V_HOME) != office) continue;
            PanelLoad load = {};
            bool mechanism = false;
            double riders = 0.0, seats = 0.0;
            if (!ReadLoad(member, false, &load) || !ReadMechanism(member, &mechanism) ||
                !ReadRiders(member, &riders, &seats)) return false;
            // An excavator on a flatbed is wherever the flatbed is.
            const void* carrier = At<const void*>(member, PF_V_CARRIER);
            const bool out = At<const void*>(carrier ? carrier : member, PF_V_STANDS_IN) != office;
            ++found.home;
            if (out) ++found.out;
            if (load.hauler)
            {
                if (!out) continue;
                ++found.haulersOut;
                if (load.laden || load.other) ++found.laden;
                if (load.fill >= 0.0) { ++found.weighed; found.fill += load.fill; }
                if (load.band != LOAD_UNKNOWN) ++found.banded;
                if (load.band == LOAD_FULL) ++found.full;
                if (load.band == LOAD_PART) ++found.part;
            }
            else if (mechanism)
            {
                ++found.mechanisms;
                if (out) ++found.mechanismsOut;
            }
            else if (out) { found.riders += riders; found.seats += seats; }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    *crew = found;
    return true;
}

// Whether an assignment is about `resource`. With nothing ticked it is about all the building
// stores, but not about taking its raw materials away or bringing it its own products.
struct AssignmentIndex
{
    StatsIndex<OFFICE_GOODS_LIMIT> entries;
    int examined;
};

bool IsAssigned(const unsigned char* goods, int ticked, const void* typeDesc, size_t recipe,
                const void* resource, AssignmentIndex& index)
{
    size_t stride = PF_S_ENTRY_STRIDE;
    const bool any = !ticked;
    if (any)
    {
        stride = g_config.recipeEntrySize;
        if (!ReadVector(typeDesc, recipe, stride, ENTRY_LIMIT, &goods, &ticked, false)) return false;
    }
    // Index long lists lazily. A malformed tail after the last needed entry
    // must not fault a sample that the original short-circuit search could read.
    if (ticked > 8)
    {
        if (!index.examined) index.entries.clear();
        else if (index.entries.find(resource) >= 0) return !any;
        while (index.examined < ticked)
        {
            const void* entry = At<const void*>(goods, (size_t)index.examined++ * stride);
            index.entries.put(entry, 0);
            if (entry == resource) return !any;
        }
        return any;
    }
    for (int i = 0; i < ticked; ++i)
        if (At<const void*>(goods, (size_t)i * stride) == resource) return !any;
    return any;
}

// Whether a building can be one end of a delivery. The same is asked of both ends: it stands, is
// finished, and is neither being rebuilt nor inactive. The last three are what the window asks
// before it shows the usual page (0x720A20), down to the exact 1.0. That such buildings are left
// out is this plugin's choice, not a rule read out of the game's dispatch: the code from
// 0x1FCE00 on tests none of the four fields. Goods in or for such a building say nothing about how
// the office does.
bool IsInOperation(const void* building)
{
    return !At<unsigned char>(building, PF_B_DEMOLISHED) &&
           At<float>(building, g_config.completionOffset) >= 1.0f &&
           !At<const void*>(building, PF_B_REBUILD_JOB) && !At<unsigned char>(building, PF_B_INACTIVE);
}

// Copy names, not addresses. A bad or generated title leaves the type as the fallback.
void NoteEmpty(EmptyTarget* row, const void* building, const void* typeDesc, const void* resource, bool stocked)
{
    memset(row, 0, sizeof(*row));
    row->sourcesHadStock = stocked;
    __try
    {
        ReadName((const unsigned char*)resource, row->resource, sizeof(row->resource));
        if (!CopyLiveName((const wchar_t*)((const unsigned char*)building + PF_B_NAME), row->custom) ||
            !wcsncmp(row->custom, L"Building ", 9) || !row->custom[wcsspn(row->custom, L" ")])
        {
            row->custom[0] = 0;
            ReadName((const unsigned char*)typeDesc + g_config.typeDescNameOffset, row->definition,
                     sizeof(row->definition));
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// How many goods this office is to bring to its destinations, and how many of them are gone
// there. The pairs are those the game makes its own list of tasks from (0x1FCE00): a source and
// another building as destination, both valid, both about the good, and both with a store for it.
__declspec(noinline) bool CollectDestinations(const void* office, int* goods, int* gone)
{
    // Simulation-only scratch. One table per office, one per assignment.
    static StatsIndex<OFFICE_GOODS_LIMIT> offeredIndex;
    static AssignmentIndex assignmentIndex;
    const void* offered[OFFICE_GOODS_LIMIT];
    int from[OFFICE_GOODS_LIMIT]; // the one source of it, or -1 for several
    double stock[OFFICE_GOODS_LIMIT]; // total on the shelves of this one assignment
    bool stocked[OFFICE_GOODS_LIMIT] = {}; // at least one source with enough of this good
    StuckOffice* detail = NextOffice();
    int offers = 0, emptyCount = 0;
    bool anyStock = false;
    *goods = *gone = 0;
    {
        const unsigned char* list;
        int count = 0;
        if (!ReadVector(office, PF_B_ASSIGNMENTS_BEGIN, sizeof(void*), ASSIGNMENT_LIMIT, &list, &count, false))
            return false;
        if (count) offeredIndex.clear();
        for (int unload = 0; unload < 2; ++unload)
            for (int i = 0; i < count; ++i)
            {
                const void* assignment = ((const void* const*)list)[i];
                if (!At<unsigned char>(assignment, PF_A_VALID)) continue; // before anything it points to
                const void* building = At<const void*>(assignment, PF_A_BUILDING);
                const unsigned char* station = At<const unsigned char*>(assignment, PF_A_STATION);
                if (!building || !station) continue;
                if (unload) station += PF_D_UNLOAD;
                const void* typeDesc = At<const void*>(building, g_config.buildingTypeDescOffset);
                if (!At<unsigned char>(station, PF_D_ACTIVE) || !typeDesc) continue;
                if (!IsInOperation(building)) continue;
                // What lies at the border is not used up there.
                if (unload && At<int>(typeDesc, g_config.typeDescTypeOffset) == PF_BORDER) continue;
                const unsigned char* ticks;
                int ticked = 0;
                if (!ReadVector(station, PF_D_GOODS, PF_S_ENTRY_STRIDE, OFFICE_GOODS_LIMIT, &ticks, &ticked, false))
                    return false;
                const size_t recipe = unload ? g_config.productionRecipesOffset : g_config.consumptionRecipesOffset;
                assignmentIndex.examined = 0;
                // Preserve the order in which the office offered its goods, without
                // clearing and scanning all of them for every single assignment.
                unsigned long long present[(OFFICE_GOODS_LIMIT + 63) / 64] = {};
                if (!WalkShelves(building, false, false, [&](const void* resource, double quantity, double capacity) {
                        if (!(capacity > 0.0) ||
                            !IsAssigned(ticks, ticked, typeDesc, recipe, resource, assignmentIndex)) return;
                        int good = offeredIndex.find(resource);
                        if (good < 0) good = offers;
                        if (unload)
                        {
                            if (good == offers || from[good] == i) return;
                        }
                        else if (good == offers)
                        {
                            if (offers >= OFFICE_GOODS_LIMIT) return;
                            offeredIndex.put(resource, good);
                            offered[offers++] = resource;
                            from[good] = i;
                        }
                        else if (from[good] != i) from[good] = -1;
                        auto& bits = present[good / 64];
                        const auto bit = 1ULL << (good % 64);
                        stock[good] = (bits & bit ? stock[good] : 0.0) + quantity;
                        bits |= bit;
                        if (!unload && stock[good] >= PF_STOCK_NONE) stocked[good] = true;
                    })) return false;
                if (!unload) continue;
                for (int word = 0; word < (int)_countof(present); ++word)
                for (auto bits = present[word]; bits; bits &= bits - 1)
                {
                    unsigned long bit;
                    _BitScanForward64(&bit, bits);
                    int good = word * 64 + (int)bit;
                    ++*goods;
                    if (stock[good] < PF_STOCK_NONE)
                    {
                        ++*gone;
                        anyStock = anyStock || stocked[good];
                        if (detail && emptyCount < PANEL_EMPTY_LIMIT)
                            NoteEmpty(&detail->empty[emptyCount++], building, typeDesc, offered[good], stocked[good]);
                    }
                }
            }
    }
    // A fault in the last assignment invalidates even the first detail, but not the fleet.
    if (detail)
    {
        detail->emptyCount = emptyCount;
        detail->sourcesHadStock = anyStock;
    }
    return true;
}

__declspec(noinline) bool ReadDestinations(const void* office, int* goods, int* gone)
{
    __try { return CollectDestinations(office, goods, gone); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

struct Yard { int wagons, laden; };

// The wagons waiting in the yard of a train office, as the game lists them (0x419D60), and as its
// tick leaves out again those that are part of a train (0x1E1E43). Each has its own cargo.
bool ReadYard(const void* office, Yard* yard)
{
    Yard found = {};
    __try
    {
        const unsigned char* records;
        int recordCount = 0;
        if (!ReadVector(office, PF_B_STORAGES, PF_S_STRIDE, STORAGE_LIMIT, &records, &recordCount, false))
            return false;
        for (int r = 0; r < recordCount; ++r)
        {
            const void* parked = At<const void*>(records, (size_t)r * PF_S_STRIDE + PF_S_YARD);
            if (!parked) continue; // fuel, for one
            const unsigned char* entries;
            int count = 0;
            if (!ReadVector(parked, PF_Y_ENTRIES_BEGIN, PF_Y_ENTRY_STRIDE, YARD_LIMIT, &entries, &count, false))
                return false;
            for (int i = 0; i < count; ++i)
            {
                const void* wagon = At<const void*>(entries, (size_t)i * PF_Y_ENTRY_STRIDE + PF_Y_ENTRY_VEHICLE);
                if (!wagon || At<const void*>(wagon, PF_V_PARENT)) continue;
                const void* type = At<const void*>(wagon, PF_V_TYPE);
                if (!type || At<int>(type, PF_VT_CLASS) != PF_VT_CLASS_WAGON) continue;
                PanelLoad load = {};
                if (!ReadLoad(wagon, true, &load)) return false;
                ++found.wagons;
                if (load.laden) ++found.laden;
                if (load.laden) NoteStuck(wagon, load.good, load.amount);
            }
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    *yard = found;
    return true;
}

LaneOutcome ReadOffice(const void* building, bool trains, LaneSample* sample)
{
    const unsigned char* list;
    int count = 0, goods = 0, gone = 0;
    Fleet fleet;
    if (!ReadVector(building, PF_B_MACHINES_BEGIN, sizeof(void*), MACHINE_LIMIT, &list, &count) ||
        !ReadFleet((const void* const*)list, count, building, trains, &fleet)) return LANE_UNREADABLE;
    Yard yard = { fleet.home, fleet.parkedLaden };
    if (trains && !ReadYard(building, &yard)) return LANE_UNREADABLE;
    Measure(sample, OFFICE_OUT, fleet.out, fleet.home);
    Measure(sample, OFFICE_LADEN, fleet.laden, fleet.out);
    Measure(sample, OFFICE_LOAD, fleet.fill, fleet.weighed);
    Measure(sample, OFFICE_PARKED_LADEN, yard.laden, yard.wagons);
    Measure(sample, OFFICE_FULL, fleet.full, fleet.banded);
    Measure(sample, OFFICE_PART, fleet.part, fleet.banded);
    // What cannot be read of its destinations is a gap in theirs. The vehicles were counted.
    if (!ReadDestinations(building, &goods, &gone)) return LANE_SAMPLED;
    if (!goods) return LANE_SAMPLED; // nothing to bring anybody is not everybody well supplied
    Measure(sample, OFFICE_GONE, gone, goods);
    Measure(sample, OFFICE_ANY_GONE, gone ? 1.0 : 0.0, 1.0);
    return LANE_SAMPLED;
}

struct Containers { double stored, capacity; int count, full; };

// The refuse containers of a stand, as its panel and its warnings count them. The panel adds up
// tonnes and compares them with the size as it stands (0x7CBB15, 0x7CBB23). A container is full at
// a fill of 1.0 in the game's own sum of shares (0x44CC60, 0x14F670), which for every waste the
// game has is the same thing.
bool ReadContainers(const void* building, Containers* out)
{
    Containers found = {};
    __try
    {
        const unsigned char* records;
        int recordCount = 0;
        if (!ReadVector(building, PF_B_STORAGES, PF_S_STRIDE, STORAGE_LIMIT, &records, &recordCount, false))
            return false;
        for (int r = 0; r < recordCount; ++r)
        {
            const unsigned char* record = records + (size_t)r * PF_S_STRIDE;
            if (At<int>(record, PF_S_KIND) != PF_S_KIND_REFUSE) continue;
            const unsigned char* entries;
            int count = 0;
            const float size = At<float>(record, PF_S_CAPACITY);
            if (!FiniteNonnegative(size) ||
                !ReadVector(record, 0, PF_S_ENTRY_STRIDE, ENTRY_LIMIT, &entries, &count, false)) return false;
            float fill = 0.0f;
            for (int e = 0; e < count; ++e)
            {
                const unsigned char* entry = entries + (size_t)e * PF_S_ENTRY_STRIDE;
                const float amount = At<float>(entry, 8);
                if (!_finite(amount)) return false;
                if (amount > 0.0f) found.stored += amount;
                const float room = size * At<float>(At<const void*>(entry, 0), PF_R_COEFFICIENT +
                                                    PF_S_KIND_REFUSE * PF_R_COEFFICIENT_STEP);
                if (room != 0.0f) fill += amount / room;
            }
            found.capacity += size;
            if (size < PF_CONTAINER_NONE) continue;
            ++found.count;
            if (fill >= 1.0f) ++found.full;
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    *out = found;
    return true;
}

LaneOutcome ReadStand(const void* building, LaneSample* sample)
{
    Containers containers;
    if (!ReadContainers(building, &containers)) return LANE_UNREADABLE;
    sample->hasLevel = true;
    sample->level = containers.stored;
    Measure(sample, STAND_STORED, containers.stored, containers.capacity);
    if (!containers.count) return LANE_SAMPLED; // no container is not one that is never full
    Measure(sample, STAND_FULL, containers.full == containers.count ? 1.0 : 0.0, 1.0);
    if (containers.count > 1) Measure(sample, STAND_SOME_FULL, containers.full ? 1.0 : 0.0, 1.0);
    return LANE_SAMPLED;
}

struct Hold
{
    bool any, waste, mixed; // `waste`: for sewage or refuse
    double load, wasteLoad;
    const void* good;
};

// What a vehicle and its trailers have room for and carry, of the three kinds the office's tick
// sends out for a load (0x1DDA46, 0x1DDAE8, 0x1DDB91). A snowplough has none of them. All a tank
// or a refuse truck holds is one load, however many sorts of waste it is.
bool ReadHold(const void* vehicle, Hold* out)
{
    const unsigned char* trailers;
    int count = 0;
    Hold found = {};
    if (!ReadVector(vehicle, PF_V_TRAILERS_BEGIN, sizeof(void*), TRAILER_LIMIT, &trailers, &count, false))
        return false;
    for (int i = -1; i < count; ++i)
    {
        const void* unit = i < 0 ? vehicle : ((const void* const*)trailers)[i];
        const void* type = At<const void*>(unit, PF_V_TYPE);
        const int kind = type ? At<int>(type, PF_VT_KIND) : PF_VT_KIND_NONE;
        if (kind != PF_S_KIND_WATER && kind != PF_S_KIND_SEWAGE && kind != PF_S_KIND_REFUSE) continue;
        const bool waste = kind != PF_S_KIND_WATER;
        const unsigned char* cargo;
        int entries = 0;
        if (!ReadVector(unit, PF_V_CARGO_BEGIN, PF_S_ENTRY_STRIDE, ENTRY_LIMIT, &cargo, &entries, false))
            return false;
        found.any = true;
        found.waste = found.waste || waste;
        for (int e = 0; e < entries; ++e)
        {
            const float carried = At<float>(cargo + (size_t)e * PF_S_ENTRY_STRIDE, 8);
            if (!_finite(carried)) return false;
            found.load += carried;
            if (waste) found.wasteLoad += carried;
            if (waste && carried > 0.0f)
            {
                const void* good = At<const void*>(cargo, (size_t)e * PF_S_ENTRY_STRIDE);
                if (found.good && found.good != good) found.mixed = true;
                found.good = good;
            }
        }
    }
    *out = found;
    return true;
}

LaneOutcome ReadTechnical(const void* building, LaneSample* sample)
{
    const unsigned char* list;
    int count = 0, home = 0, out = 0, carriers = 0, laden = 0, collectors = 0, parked = 0;
    if (!ReadVector(building, PF_B_MACHINES_BEGIN, sizeof(void*), MACHINE_LIMIT, &list, &count))
        return LANE_UNREADABLE;
    __try
    {
        for (int i = 0; i < count; ++i)
        {
            // Counted as the office's panel does (0x785C69).
            const void* vehicle = ((const void* const*)list)[i];
            if (!vehicle) continue;
            if (At<const void*>(vehicle, PF_V_PARENT)) continue; // its trailers are looked at with it
            if (At<const void*>(vehicle, PF_V_HOME) != building) continue;
            Hold hold;
            if (!ReadHold(vehicle, &hold)) return LANE_UNREADABLE;
            const bool here = At<const void*>(vehicle, PF_V_STANDS_IN) == building;
            ++home;
            if (!here) ++out;
            if (!here && hold.any) ++carriers;
            if (!here && hold.load >= PF_CARGO_NONE) ++laden;
            if (hold.waste) ++collectors;
            if (here && hold.wasteLoad >= PF_CARGO_NONE) ++parked;
            if (here && hold.waste) NoteStuck(vehicle, hold.good, hold.wasteLoad, hold.mixed);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER) { return LANE_UNREADABLE; }
    Measure(sample, TECH_OUT, out, home);
    Measure(sample, TECH_LADEN, laden, carriers);
    Measure(sample, TECH_PARKED_LADEN, parked, collectors);
    return LANE_SAMPLED;
}

// Where there is none of a kind, or none of it is out, the capacity is 0. A helicopter is a bus on
// one job and hauls on the next, so leaving such a tick out would leave out most days.
LaneOutcome ReadConstruction(const void* building, LaneSample* sample)
{
    const unsigned char* list;
    int count = 0;
    Crew crew;
    if (!ReadVector(building, PF_B_MACHINES_BEGIN, sizeof(void*), MACHINE_LIMIT, &list, &count) ||
        !ReadCrew((const void* const*)list, count, building, &crew)) return LANE_UNREADABLE;
    Measure(sample, CONSTRUCTION_OUT, crew.out, crew.home);
    Measure(sample, CONSTRUCTION_LADEN, crew.laden, crew.haulersOut);
    Measure(sample, CONSTRUCTION_LOAD, crew.fill, crew.weighed);
    Measure(sample, CONSTRUCTION_FULL, crew.full, crew.banded);
    Measure(sample, CONSTRUCTION_PART, crew.part, crew.banded);
    Measure(sample, CONSTRUCTION_BUS_FILL, crew.riders, crew.seats);
    Measure(sample, CONSTRUCTION_MECHANISMS_OUT, crew.mechanismsOut, crew.mechanisms);
    return LANE_SAMPLED;
}

__declspec(noinline) LaneOutcome Identify(const void* building, const void* typeDesc, int type, LaneSample* sample)
{
    memset(sample, 0, sizeof(*sample));
    // Every direct field read below, and of an office or a plant, lies inside these two blocks.
    if (!StatsSampleRange(building, PF_B_INACTIVE + 1) || !StatsSampleRange(typeDesc, PF_T_SPECIALISTS + sizeof(int)) ||
        At<const void*>(building, g_config.buildingTypeDescOffset) != typeDesc ||
        At<int>(typeDesc, g_config.typeDescTypeOffset) != type) return LANE_UNREADABLE;
    const double x = floor(At<float>(building, g_config.positionXOffset) * 4.0 + 0.5);
    const double z = floor(At<float>(building, g_config.positionZOffset) * 4.0 + 0.5);
    // Without a definition the sample is nobody's.
    const bool identified = fabs(x) < INT_MAX && fabs(z) < INT_MAX &&
        ReadName((const unsigned char*)typeDesc + g_config.typeDescNameOffset, sample->definition,
                 sizeof(sample->definition));
    if (identified)
    {
        sample->type = type;
        sample->qx = (int)x;
        sample->qz = (int)z;
    }
    if (At<unsigned char>(building, PF_B_DEMOLISHED)) return LANE_DEMOLISHED;
    const float completion = At<float>(building, g_config.completionOffset);
    if (!_finite(completion)) return LANE_UNREADABLE;
    if (completion < 0.999f) return LANE_NOT_ELIGIBLE;
    if (!identified) return LANE_UNREADABLE;
    if (At<const void*>(building, PF_B_REBUILD_JOB) || At<unsigned char>(building, PF_B_INACTIVE))
        return LANE_SUSPENDED;
    return LANE_SAMPLED;
}

__declspec(noinline) LaneOutcome ReadBuilding(const void* building, const void* typeDesc, int type, LaneSample* sample,
                         const PanelTransactions* transactions)
{
    const LaneOutcome identified = Identify(building, typeDesc, type, sample);
    if (identified != LANE_SAMPLED) return identified;
    switch (PanelFamilyOfType(type))
    {
    case PANEL_FAMILY_POWER: return ReadPower(building, typeDesc, sample, transactions);
    case PANEL_FAMILY_SERVICES: return ReadService(building, typeDesc, sample);
    case PANEL_FAMILY_DISTRIBUTION: return ReadOffice(building, false, sample);
    case PANEL_FAMILY_RAIL_OFFICE: return ReadOffice(building, true, sample);
    case PANEL_FAMILY_TRASH_STANDS: return ReadStand(building, sample);
    case PANEL_FAMILY_TECHNICAL: return ReadTechnical(building, sample);
    case PANEL_FAMILY_CONSTRUCTION: return ReadConstruction(building, sample);
    default: return ReadFarm(building, sample);
    }
}
} // namespace

int PanelFamilyOfType(int type)
{
    switch (type)
    {
    case PF_POWER_PLANT: return PANEL_FAMILY_POWER;
    case PF_SHOP: case PF_SCHOOL: case PF_KINDERGARTEN: case PF_KINO: case PF_PUB: case PF_SPORT:
    case PF_HOSPITAL: return PANEL_FAMILY_SERVICES;
    case PF_FARM: return PANEL_FAMILY_FARMS;
    case PF_DISTRIBUTION: return PANEL_FAMILY_DISTRIBUTION;
    case PF_RAIL_DISTRIBUTION: return PANEL_FAMILY_RAIL_OFFICE;
    case PF_TRASH_STAND: return PANEL_FAMILY_TRASH_STANDS;
    case PF_TECHNICAL: return PANEL_FAMILY_TECHNICAL;
    case PF_CONSTRUCTION: return PANEL_FAMILY_CONSTRUCTION;
    default: return -1;
    }
}

const LaneSpec* PanelFamilySpec(int family) { return &kSpecs[family]; }

void PanelFamiliesInit(const TsmHost* host, PanelFamilyConfig* config)
{
    g_host = host;
    const bool usable = host && host->readablePtr && config->recipeEntrySize >= 12 &&
        config->recipeEntrySize <= 0x100 && config->workersNeededOffset < PF_T_SPECIALISTS + 1 &&
        config->typeDescTypeOffset < PF_T_SPECIALISTS && config->productionRecipesOffset < PF_T_SPECIALISTS - 8 &&
        config->consumptionRecipesOffset < PF_T_SPECIALISTS - 8 &&
        config->factorOffset < PF_B_INACTIVE - 4 && config->completionOffset < PF_B_INACTIVE - 4 &&
        config->positionXOffset < PF_B_INACTIVE - 4 && config->positionZOffset < PF_B_INACTIVE - 4 &&
        config->buildingTypeDescOffset < PF_B_INACTIVE - 8 && config->workersBeginOffset < PF_B_INACTIVE - 16 &&
        config->workersEndOffset == config->workersBeginOffset + sizeof(void*);
    for (int family = 0; family < PANEL_FAMILIES; ++family)
    {
        if (!g_lanes[family] && usable && config->enabled[family])
            g_lanes[family] = LaneCreate(host, &kSpecs[family]);
        if (!g_lanes[family] && config->enabled[family] && host && host->log)
            host->log("stats %s FAILED initialization - this family is off", kSpecs[family].tag);
        config->enabled[family] = config->enabled[family] && g_lanes[family] ? 1 : 0;
    }
    g_config = *config;
}

BuildingLane* PanelFamilyLane(int family)
{
    return family >= 0 && family < PANEL_FAMILIES && g_config.enabled[family] ? g_lanes[family] : NULL;
}

void PanelFamilySetSettledLoad(bool (*settledLoad)(long long*)) { g_stuckLoad = settledLoad; }

int PanelFamilyCopyStuckVehicles(int family, void* building, PanelStuckVehicle* out, int maxOut)
{
    if (!out || maxOut <= 0) return 0;
    int ids[PANEL_STUCK_LIMIT];
    const int count = CopyOfficeDetail(family, building, [&](const StuckOffice* office) {
        const int n = office->count < maxOut ? office->count : maxOut;
        memcpy(out, office->vehicles, n * sizeof(*out));
        memcpy(ids, office->typeName, n * sizeof(*ids));
        return n;
    });
    for (int i = 0; i < count; ++i)
    {
        if (ids[i]) CopyLiveName(StatsGameText(ids[i]), out[i].vehicleName);
        if (!out[i].vehicleName[0]) wcscpy_s(out[i].vehicleName, PF_V_NAME_CAPACITY, L"?");
    }
    return count;
}

int PanelFamilyCopyEmptyTargets(int family, void* building, PanelEmptyTarget* out, int maxOut,
                                int* outSourcesHadStock)
{
    if (outSourcesHadStock) *outSourcesHadStock = 0;
    if (!out || maxOut <= 0) return 0;
    EmptyTarget rows[PANEL_EMPTY_LIMIT];
    const int count = CopyOfficeDetail(family, building, [&](const StuckOffice* office) {
        const int n = office->emptyCount < maxOut ? office->emptyCount : maxOut;
        memcpy(rows, office->empty, n * sizeof(*rows));
        if (outSourcesHadStock) *outSourcesHadStock = office->sourcesHadStock;
        return n;
    });
    for (int i = 0; i < count; ++i)
    {
        PanelEmptyTarget& row = out[i];
        row.sourcesHadStock = rows[i].sourcesHadStock;
        if (rows[i].custom[0]) wcscpy_s(row.targetBuildingName, _countof(row.targetBuildingName), rows[i].custom);
        else StatsBuildingLabel(rows[i].definition, row.targetBuildingName, _countof(row.targetBuildingName));
        StatsResourceLabel(rows[i].resource, row.resourceName, _countof(row.resourceName));
        if (!row.targetBuildingName[0]) wcscpy_s(row.targetBuildingName, _countof(row.targetBuildingName), L"?");
        if (!row.resourceName[0]) wcscpy_s(row.resourceName, _countof(row.resourceName), L"?");
    }
    return count;
}

void PanelFamiliesBeginDispatch(const LaneDispatchContext* context)
{
    g_fleetOffice = NULL;
    ConnectedStock::walk.Reset();
    if (g_writing->count) g_writing->index.clear();
    g_writing->count = 0;
    g_writing->loadState = context->contextSettled ? context->loadState : 0;
    memcpy(g_writing->epoch, context->epoch, sizeof(g_writing->epoch));
    g_sameLoad = g_writing->loadState && g_writing->loadState == g_published->loadState &&
                 !strncmp(g_writing->epoch, g_published->epoch, sizeof(g_writing->epoch));
    if (!g_sameLoad) ConnectedStock::held.index.clear();
    g_weight = context->elapsedWeight;
    for (int family = 0; family < PANEL_FAMILIES; ++family)
        LaneBeginDispatch(PanelFamilyLane(family), context);
}

__declspec(noinline) void PanelFamiliesObserve(void* building, void* typeDescriptor, int type,
                          const PanelTransactions* transactions)
{
    g_fleetOffice = NULL;
    const int mine = PanelFamilyOfType(type);
    // The dispatcher always samples new, reused or reclassified addresses.
    if (StatsSampleDue())
        for (int family = 0; family < PANEL_FAMILIES; ++family)
            if (family != mine) LaneObserveOther(PanelFamilyLane(family), building);
    BuildingLane* lane = PanelFamilyLane(mine);
    if (!LaneOpen(lane)) return;
    StuckOffice* office = mine == PANEL_FAMILY_DISTRIBUTION || mine == PANEL_FAMILY_RAIL_OFFICE ||
                          mine == PANEL_FAMILY_TECHNICAL ? NextOffice() : NULL;
    if (office)
    {
        office->count = office->emptyCount = 0;
        office->sourcesHadStock = false;
    }
    LaneSample* sample = StatsSampleDue() ? NULL : LaneHeldSample(lane, building, type);
    LaneOutcome outcome = LANE_SAMPLED;
    if (sample)
    {
        if (mine == PANEL_FAMILY_POWER)
        {
            ReadTransactions(sample, transactions);
            ConnectedStock::Replay(building);
        }
        if (office) HoldOffice(office, building, mine);
    }
    else
    {
        sample = &g_sample; // simulation thread only
        __try { outcome = ReadBuilding(building, typeDescriptor, type, sample, transactions); }
        __except (EXCEPTION_EXECUTE_HANDLER) { outcome = LANE_UNREADABLE; }
    }
    LaneObserve(lane, building, outcome, sample);
    if (g_shareFleet && sample == &g_sample && outcome == LANE_SAMPLED &&
        (mine == PANEL_FAMILY_DISTRIBUTION || mine == PANEL_FAMILY_RAIL_OFFICE))
    {
        g_fleetOffice = building;
        g_fleetDescriptor = typeDescriptor;
    }
    if (outcome == LANE_SAMPLED && office && (office->count || office->emptyCount))
    {
        office->building = building;
        office->family = mine;
        g_writing->index.put(building, g_writing->count);
        ++g_writing->count;
    }
}

void PanelFamiliesRecordUnread(void* building, int type)
{
    g_fleetOffice = NULL;
    const int mine = PanelFamilyOfType(type);
    for (int family = 0; family < PANEL_FAMILIES; ++family)
        if (type < 0 || family == mine) LaneRecordUnread(PanelFamilyLane(family), building, family == mine);
}

void PanelFamiliesEndDispatch(void)
{
    for (int family = 0; family < PANEL_FAMILIES; ++family) LaneEndDispatch(PanelFamilyLane(family));
    PublishStuck(true);
}

void PanelFamiliesAbortDispatch(void)
{
    for (int family = 0; family < PANEL_FAMILIES; ++family) LaneAbortDispatch(PanelFamilyLane(family));
    PublishStuck(false);
}

double PanelSharedRunway(const void* building, long long loadState)
{
    long long settled = 0;
    if (!building || !loadState || !g_stuckLoad || !g_stuckLoad(&settled) || settled != loadState) return -1.0;
    double days = -1.0;
    AcquireSRWLockShared(&g_stuckLock);
    if (loadState == g_published->loadState)
    {
        int i = g_published->fuel.index.find(building);
        if (i >= 0) days = g_published->fuel.days[i];
    }
    ReleaseSRWLockShared(&g_stuckLock);
    return days;
}

void PanelFamiliesReporterPump(void)
{
    for (int family = 0; family < PANEL_FAMILIES; ++family) LaneReporterPump(PanelFamilyLane(family));
}

bool PanelFamilyAssociateSave(int family, const char* sourceFolder, const char* destinationFolder,
                              long long sourceState)
{
    return family >= 0 && family < PANEL_FAMILIES &&
           LaneAssociateSave(g_host, &kSpecs[family], g_lanes[family], sourceFolder, destinationFolder,
                             sourceState);
}

bool PanelFamiliesSelfTest(const TsmHost* host)
{
    for (int family = 0; family < PANEL_FAMILIES; ++family)
        if (!LaneSelfTest(host, &kSpecs[family])) return false;
    // The metric of a good and the good itself are found by the same index.
    for (int good = 0; good < SERVICE_GOODS; ++good)
        if (strcmp(kServiceMetrics[SERVICE_STOCK + good].name + 6, kServiceGoods[good]) != 0 ||
            strcmp(kServiceMetrics[SERVICE_EMPTY + good].name + 6, kServiceGoods[good]) != 0) return false;
    // The types other panels of this plugin draw belong to nobody here.
    static const int taken[] = { 1, 5, 6, 7, 70, 92, 97, 98 };
    for (size_t i = 0; i < sizeof(taken) / sizeof(taken[0]); ++i)
        if (PanelFamilyOfType(taken[i]) >= 0) return false;
    return PanelFamilyOfType(PF_POWER_PLANT) == PANEL_FAMILY_POWER &&
           PanelFamilyOfType(PF_DISTRIBUTION) == PANEL_FAMILY_DISTRIBUTION &&
           PanelFamilyOfType(PF_TRASH_STAND) == PANEL_FAMILY_TRASH_STANDS &&
           PanelFamilyOfType(PF_TECHNICAL) == PANEL_FAMILY_TECHNICAL &&
           PanelFamilyOfType(PF_CONSTRUCTION) == PANEL_FAMILY_CONSTRUCTION &&
           PanelFamilyOfType(PF_RAIL_DISTRIBUTION) == PANEL_FAMILY_RAIL_OFFICE &&
           PanelFamilyOfType(28) < 0 &&
           PanelFamilyOfType(PF_FIELD) < 0 && PanelFamilyOfType(-1) < 0;
}

__declspec(noinline) LaneOutcome PanelIdentify(const void* building, const void* typeDescriptor, int type, LaneSample* sample)
{
    __try { return Identify(building, typeDescriptor, type, sample); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return LANE_UNREADABLE; }
}

void PanelShareFleet(bool enabled)
{
    g_shareFleet = enabled;
    g_fleetOffice = NULL;
}

// A disabled office panel or a bad load/yard must not suppress valid trips.
// In that case read only the list and home flags before following vehicles.
static __declspec(noinline) bool ReadOfficeVehicles(const void* office, int type, int* count, int* out)
{
    const unsigned char* list;
    int listed = 0;
    *count = *out = 0;
    if (!ReadVector(office, PF_B_MACHINES_BEGIN, sizeof(void*), MACHINE_LIMIT, &list, &listed)) return false;
    for (int i = 0; i < listed; ++i)
    {
        const void* vehicle = ((const void* const*)list)[i];
        if (!vehicle || At<const void*>(vehicle, PF_V_PARENT) || At<const void*>(vehicle, PF_V_HOME) != office ||
            (type == PF_RAIL_DISTRIBUTION && !IsLocomotive(vehicle))) continue;
        PanelVehicle& entry = g_fleet[(*count)++];
        entry.vehicle = vehicle;
        entry.home = At<const void*>(vehicle, PF_V_STANDS_IN) == office;
        if (!entry.home) ++*out;
    }
    return true;
}

__declspec(noinline) LaneOutcome PanelTicketOffice(const void* office, const void* typeDescriptor, int type,
                                                   LaneSample* sample, const PanelVehicle** vehicles,
                                                   int* count, int* out, bool* loadsKnown)
{
    *vehicles = g_fleet;
    *loadsKnown = office && g_fleetOffice == office && g_fleetDescriptor == typeDescriptor && g_sample.type == type;
    g_fleetOffice = NULL;
    if (*loadsKnown)
    {
        sample->type = type;
        sample->serial = g_sample.serial;
        sample->hasLevel = false;
        sample->level = 0.0;
        sample->qx = g_sample.qx;
        sample->qz = g_sample.qz;
        memcpy(sample->definition, g_sample.definition, sizeof(sample->definition));
        *count = (int)g_sample.values[OFFICE_OUT].capacity;
        *out = (int)g_sample.values[OFFICE_OUT].quantity;
        return LANE_SAMPLED;
    }
    LaneOutcome outcome = PanelIdentify(office, typeDescriptor, type, sample);
    if (outcome != LANE_SAMPLED) return outcome;
    __try { return ReadOfficeVehicles(office, type, count, out) ? LANE_SAMPLED : LANE_UNREADABLE; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return LANE_UNREADABLE; }
}

bool PanelReadLoad(const void* vehicle, int officeType, PanelLoad* load)
{
    return ReadLoad(vehicle, officeType == PF_RAIL_DISTRIBUTION, load);
}

bool PanelReadPlace(const void* building, char (&definition)[LANE_DEFINITION_CAPACITY], int* qx, int* qz)
{
    const void* typeDesc = At<const void*>(building, g_config.buildingTypeDescOffset);
    const double x = floor(At<float>(building, g_config.positionXOffset) * 4.0 + 0.5);
    const double z = floor(At<float>(building, g_config.positionZOffset) * 4.0 + 0.5);
    if (!typeDesc || !(fabs(x) < INT_MAX) || !(fabs(z) < INT_MAX) ||
        !ReadName((const unsigned char*)typeDesc + g_config.typeDescNameOffset, definition, sizeof(definition)))
        return false;
    *qx = (int)x;
    *qz = (int)z;
    return true;
}
