// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The simulation thread only. See verify_rvas.py: 1EC7B0 -> 18FCA0 -> 4485F0 -> 446DF0.
// Read the lasting links, never the game's scratch lists (game+14530/+14548/+14560).
// No recursion through buildings: a store shared by two plants is available to each,
// not an extra store owned by either. No changes to storage histories or transactions.
#include "panel_families.h"
#include "stats_index.h"

#define CS_PORTS          0xA10
#define CS_PORT_STRIDE    0x60
#define CS_INPUT          0x04
#define CS_LINK           0x28
#define CS_NODE           0x30
#define CS_ENABLED        0x40
#define CS_LINK_A         0x20
#define CS_LINK_B         0x28
#define CS_LINK_ACTIVE    0x141
#define CS_DIRECTION      0x1BC
#define CS_NODE_NEIGHBORS 0x10
#define CS_NODE_LINKS     0x28
#define CS_NODE_BUILDINGS 0x70
#define CS_DESC           0x318
#define CS_TYPE           0x368
#define CS_COMPLETE       0x604
#define CS_DEMOLISHED     0xEA8
#define CS_PRODUCTION     0x8C8
#define CS_STORAGE        5
#define CS_FACTORY        6
#define CS_FACTORY_LINK   3
#define CS_PIPE           4
#define CS_CONVEYOR       6
#define CS_DRY_BULK       16

namespace ConnectedStock
{
using Ptr = const unsigned char*;
const int MAX_PORTS = 64;
struct Stock { double quantity, capacity; bool found; };

// One simulation walk, shared by heat and power. These addresses are only keys;
// neither the graph nor a division of physical stock belongs in the archive.
const int MAX_PLANTS = 128 + 128; // power lane + HEAT_HISTORY_MAX_BUILDINGS
struct Plant
{
    const void* building;
    double local, burn, days;
    bool shared;
};
struct Draw
{
    const void* supplier;
    const void* fuel;
    Plant* plant;
    double quantity;
};
struct FuelWalk
{
    Plant plants[MAX_PLANTS];
    Draw draws[MAX_PLANTS * MAX_PORTS];
    int count, used;

    StatsIndex<MAX_PLANTS> index;

    void Reset()
    {
        if (count) index.clear();
        count = used = 0;
    }

    Plant* Find(const void* building)
    {
        int i = index.find(building);
        return i >= 0 ? &plants[i] : NULL;
    }
};
inline FuelWalk walk; // reset by PanelFamiliesBeginDispatch, finished after HeatHistoryEndDispatch

// Before sorting, a plant's draws are contiguous. Keep their values and keys,
// not links into game memory. Recompute burn and contention on the new walk.
struct HeldSupply
{
    StatsIndex<MAX_PLANTS> index;
    struct { double local; int first, end; } plants[MAX_PLANTS];
    Draw draws[MAX_PLANTS * MAX_PORTS];
};
inline HeldSupply held;

inline void Remember()
{
    held.index.clear();
    int end = 0;
    for (int i = 0; i < walk.count; ++i)
    {
        Plant& plant = walk.plants[i];
        int first = end;
        while (end < walk.used && walk.draws[end].plant == &plant) ++end;
        held.index.put(plant.building, i);
        held.plants[i] = { plant.local, first, end };
    }
    memcpy(held.draws, walk.draws, walk.used * sizeof(Draw));
}

inline void Replay(const void* building)
{
    int i = held.index.find(building);
    if (i < 0 || walk.count >= MAX_PLANTS || walk.Find(building)) return;
    const auto& supply = held.plants[i];
    walk.index.put(building, walk.count);
    Plant* plant = &walk.plants[walk.count++];
    *plant = { building, supply.local };
    for (int j = supply.first; j < supply.end; ++j)
    {
        Draw& draw = walk.draws[walk.used++];
        draw = held.draws[j];
        draw.plant = plant;
    }
}

// As in the panel, an idle day is a zero; an unmeasured day is not.
template<class History, class Burn>
static void RecordBurn(const History& history, Burn burn, Plant* plant, int maxDays)
{
    if (!plant) return;
    double total = 0.0;
    int count = 0;
    const int first = history.dayCount > maxDays ? history.dayCount - maxDays : 0;
    for (int i = history.dayCount - 1; i >= first && count < 7; --i)
    {
        const double value = burn(history.days[i]);
        if (!_finite(value) || value < 0.0) continue;
        total += value;
        ++count;
    }
    if (count && _finite(total)) plant->burn = total / count;
}

template<class History, class Burn>
static void RecordBurn(const History& history, Burn burn)
{
    RecordBurn(history, burn, walk.Find(history.building), history.dayCount);
}

template<class T> static T Get(Ptr p, size_t offset) { return *(const T*)(p + offset); }

// Each vector is checked before following even its first pointer. Reject torn ranges.
static int Vector(Ptr p, size_t offset, size_t stride, int limit, Ptr& begin)
{
    begin = Get<Ptr>(p, offset);
    const ULONG_PTR a = (ULONG_PTR)begin, b = Get<ULONG_PTR>(p, offset + 8),
                    c = Get<ULONG_PTR>(p, offset + 16);
    if ((!a && c) || a > b || b > c || (b - a) % stride || (b - a) / stride > (size_t)limit)
        return -1;
    return (int)((b - a) / stride);
}

static Ptr Occupant(Ptr node)
{
    Ptr list;
    return node && Vector(node, CS_NODE_BUILDINGS, 8, 64, list) > 0 ? Get<Ptr>(list, 0) : NULL;
}

// A single oil pipe can consist of several segments. Follow only degree-two bends,
// never a junction or a pump. Validate each segment against the node it leaves.
static Ptr PipeSource(Ptr port, Ptr link)
{
    Ptr node = Get<Ptr>(port, CS_NODE);
    for (int step = 0; node && link && step < 64; ++step)
    {
        Ptr links;
        const int degree = Vector(node, CS_NODE_LINKS, 8, 2, links);
        if (degree == 1)
        {
            if (step) return Occupant(node);
            Ptr a = Get<Ptr>(link, CS_LINK_A), b = Get<Ptr>(link, CS_LINK_B);
            node = node == a ? b : node == b ? a : NULL;
        }
        else if (degree == 2 && step)
        {
            Ptr neighbors;
            if (Vector(node, CS_NODE_NEIGHBORS, 8, 2, neighbors) != 2) break;
            int next = Get<Ptr>(links, 0) == link ? 8 : 0;
            if (Get<Ptr>(links, 8 - next) != link) break;
            link = Get<Ptr>(links, next);
            if (!link || !link[CS_LINK_ACTIVE]) break;
            node = Get<Ptr>(neighbors, next);
        }
        else break;
    }
    return NULL;
}

static Ptr Supplier(Ptr building, Ptr port, int kind)
{
    if (kind != CS_FACTORY_LINK && kind != CS_PIPE && kind != CS_CONVEYOR && kind != CS_DRY_BULK)
        return NULL;
    Ptr link = Get<Ptr>(port, CS_LINK);
    if (!link || !link[CS_LINK_ACTIVE]) return NULL;
    if (kind != CS_FACTORY_LINK && (!port[CS_INPUT] || !port[CS_ENABLED])) return NULL;
    if (kind == CS_PIPE) return PipeSource(port, link);
    Ptr a = Occupant(Get<Ptr>(link, CS_LINK_A)), b = Occupant(Get<Ptr>(link, CS_LINK_B));
    if (!a || !b || (a != building && b != building)) return NULL;
    if (kind == CS_FACTORY_LINK)
    {
        // 446F39: 0 = bidirectional; 1 = A to B; 2 = B to A.
        const int direction = Get<int>(link, CS_DIRECTION);
        if (direction && direction != (a == building ? 2 : 1)) return NULL;
    }
    return a == building ? b : a;
}

static bool Carries(unsigned modes, int kind)
{
    // 4488FB..4489F3: transport kind of the supplier's store, NOT of the building.
    switch (kind)
    {
    case 0: case 1: case 5: case 6: case 11: return (modes & (1u << CS_FACTORY_LINK)) != 0;
    case 2: return (modes & (1u << CS_CONVEYOR)) != 0;
    case 3: case 18: case 19: return (modes & (1u << CS_PIPE)) != 0;
    case 4: return (modes & ((1u << CS_DRY_BULK) | (1u << CS_FACTORY_LINK))) != 0;
    default: return false; // no water, heat, utilities, refuse or vehicle yards
    }
}

static bool Produces(Ptr desc, Ptr resource)
{
    Ptr recipe;
    int count = Vector(desc, CS_PRODUCTION, 16, 64, recipe);
    for (int i = 0; i < count; ++i)
        if (Get<Ptr>(recipe, 16 * i) == resource) return true;
    return false;
}

static void Add(Ptr supplier, unsigned modes, Ptr resource, bool factories, Stock& total)
{
    const float completion = Get<float>(supplier, CS_COMPLETE);
    if (supplier[CS_DEMOLISHED] || !_finite(completion) || completion < 1.0f) return;
    Ptr desc = Get<Ptr>(supplier, CS_DESC);
    if (!desc) return;
    int type = Get<int>(desc, CS_TYPE);
    if (type != CS_STORAGE && !(factories && type == CS_FACTORY && Produces(desc, resource))) return;
    Ptr records;
    int count = Vector(supplier, PF_B_STORAGES, PF_S_STRIDE, 64, records);
    for (int i = 0; i < count; ++i)
    {
        Ptr record = records + i * PF_S_STRIDE;
        int kind = Get<int>(record, PF_S_KIND);
        if (!Carries(modes, kind)) continue;
        Ptr entries;
        int n = Vector(record, 0, PF_S_ENTRY_STRIDE, 64, entries);
        for (int j = 0; j < n; ++j)
        {
            Ptr entry = entries + j * PF_S_ENTRY_STRIDE;
            if (Get<Ptr>(entry, 0) != resource) continue;
            double quantity = Get<float>(entry, 8);
            double capacity = (double)Get<float>(record, PF_S_CAPACITY) *
                Get<float>(resource, PF_R_COEFFICIENT + kind * PF_R_COEFFICIENT_STEP);
            if (!_finite(quantity) || quantity < 0 || !_finite(capacity) || capacity < 0) continue;
            total.quantity += quantity;
            total.capacity += capacity;
            total.found = true;
            break;
        }
    }
}

// Local to one building sample. The physical routes are the same for all inputs;
// supplier eligibility, quantities, and faults in supplier records are per resource.
struct Graph
{
    struct Source { Ptr supplier; unsigned modes; } sources[MAX_PORTS];
    int used;
};

static __declspec(noinline) int CollectRoutes(Ptr building, Graph& graph)
{
    Ptr ports;
    int count = Vector(building, CS_PORTS, CS_PORT_STRIDE, MAX_PORTS, ports);
    if (count <= 0) return 0;
    // Most buildings have at most a few links. Avoid clearing a hash table
    // in that case, but never linearly search a long list of suppliers.
    StatsIndex<MAX_PORTS> index;
    const bool indexed = count > 8;
    if (indexed) index.clear();
    int used = 0;
    for (int i = 0; i < count; ++i)
    {
        Ptr port = ports + i * CS_PORT_STRIDE;
        int kind = Get<int>(port, 0);
        Ptr supplier = Supplier(building, port, kind);
        if (!supplier || supplier == building) continue;
        int j = indexed ? index.find(supplier) : 0;
        if (!indexed) while (j < used && graph.sources[j].supplier != supplier) ++j;
        if (j < 0 || j == used)
        {
            j = used++;
            graph.sources[j] = { supplier, 0 };
            if (indexed) index.put(supplier, j);
        }
        // The first route may not carry this good. Merge parallel routes before
        // testing storage kinds, and never count the same supplier twice.
        graph.sources[j].modes |= 1u << kind;
    }
    return used;
}

// Keep real game reads in non-inlined callees of the SEH frames, even at -O2.
static __declspec(noinline) void Collect(const void* owner, Graph& graph)
{
    __try { graph.used = owner ? CollectRoutes((Ptr)owner, graph) : 0; }
    __except (EXCEPTION_EXECUTE_HANDLER) { graph.used = 0; }
}

static __declspec(noinline) Stock ReadSources(const Graph& graph, Ptr resource, bool factories,
                                              Ptr building, double localFuel)
{
    Stock total = {};
    Stock stocks[MAX_PORTS];
    for (int i = 0; i < graph.used; ++i)
    {
        const Graph::Source& source = graph.sources[i];
        Stock& stock = stocks[i];
        stock = {};
        Add(source.supplier, source.modes, resource, factories, stock);
        total.quantity += stock.quantity;
        total.capacity += stock.capacity;
        total.found |= stock.found;
    }
    // Register only after the entire link walk succeeded. No partial claim on a fault.
    if (localFuel >= 0.0 && total.found && walk.count < MAX_PLANTS && !walk.Find(building) &&
        Get<float>(building, CS_COMPLETE) >= 1.0f && !building[CS_DEMOLISHED] &&
        !building[PF_B_INACTIVE] && !Get<Ptr>(building, PF_B_REBUILD_JOB))
    {
        walk.index.put(building, walk.count);
        Plant* plant = &walk.plants[walk.count++];
        *plant = { building, localFuel };
        for (int i = 0; i < graph.used; ++i)
            if (stocks[i].found)
                walk.draws[walk.used++] = { graph.sources[i].supplier, resource, plant, stocks[i].quantity };
    }
    return total;
}

static __declspec(noinline) Stock Read(const Graph& graph, const void* resource, bool factories,
                                      const void* owner = NULL, double localFuel = -1.0)
{
    if (!resource || !graph.used) return {};
    __try { return ReadSources(graph, (Ptr)resource, factories, (Ptr)owner, localFuel); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return {}; }
}

static Stock Read(const void* owner, const void* resource, bool factories, double localFuel = -1.0)
{
    if (!owner || !resource) return {};
    Graph graph;
    Collect(owner, graph);
    return Read(graph, resource, factories, owner, localFuel);
}
}
