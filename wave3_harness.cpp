// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// wave3_harness.cpp - power plants, services, farms, road and train distribution offices and their
// job tickets, container stands, technical services, construction offices and the hook that draws all
// but the first.
//
// Buildings are laid out in memory as the 2026-11-24 build lays them out, and played through
// the real collectors (building_lane.cpp, panel_families.cpp, do_job_tickets.cpp), their real files and the real
// stats_render.cpp. The call every window's draw ends in is there too: its own 62 bytes, at its
// own offset, patched by the real installer and then executed.
//
// What it does NOT cover: whether those offsets mean what they are read for (verify_rvas.py,
// against the game's own instructions), and anything about pixels.
//
// usage: wave3_harness DIRECTORY_WITH_plugins\stats_strings.ini en|ru SCRATCH_DIRECTORY [DUMP_FILE]

#include "heat_history.h"
static HeatRenderBuilding g_sparkHeat;
static bool SparkHeatCopy(void* building, HeatRenderBuilding* out)
{
    if (building != g_sparkHeat.building) return HeatHistoryCopyBuildingForPointer(building, out);
    *out = g_sparkHeat;
    return true;
}
#define HeatHistoryCopyBuildingForPointer SparkHeatCopy
#include "stats_render.cpp" // deliberate: reach the panels' and the installer's static functions
#undef HeatHistoryCopyBuildingForPointer
#include "stats_dashboard.cpp" // and the window the panels of the offices open

#include <math.h>
#include <stdarg.h>

StatsRuntimeFeatures g_statsRuntimeFeatures;

namespace
{
#include "panel_harness_game.h"

// --- memory that can really be unreadable ----------------------------------------------------

bool g_trustEverything; // a loader whose check says yes to a page that then faults
int Readable3(const void* pointer, size_t size)
{
    if (!pointer) return 0;
    if (g_trustEverything) return 1;
    const char* at = (const char*)pointer;
    const char* end = at + size;
    while (at < end)
    {
        MEMORY_BASIC_INFORMATION page;
        if (!VirtualQuery(at, &page, sizeof(page)) || page.State != MEM_COMMIT || !page.Protect ||
            (page.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return 0;
        at = (const char*)page.BaseAddress + page.RegionSize;
    }
    return 1;
}
int g_filtered;
long CountFault(const char*, void*) { ++g_filtered; return EXCEPTION_EXECUTE_HANDLER; }
unsigned char* AllocNear(unsigned char* anchor, size_t size)
{
    for (size_t distance = 0x1000000; distance < 0x70000000; distance += 0x10000)
    {
        void* page = VirtualAlloc((void*)(((ULONG_PTR)anchor + distance) & ~(ULONG_PTR)0xFFFF), size,
                                  MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (page) return (unsigned char*)page;
    }
    return NULL;
}
TsmHost g_testHost;

// --- a republic ------------------------------------------------------------------------------

struct Resource { unsigned char bytes[0x380]; };
struct Entry { void* resource; float a, b; };
struct Record { unsigned char bytes[PF_S_STRIDE]; };
struct Person { unsigned char bytes[0x800]; };
struct Machine { unsigned char bytes[0x1C30]; };
struct Type { unsigned char bytes[0xE98]; };
struct House
{
    unsigned char bytes[0x1400];
    Record records[4];
    Entry entries[4][8], allocations[4][8];
    void* people[64];
    void* visitors[64];
    void* machines[16];
    void* fields[4];
    void* assignments[12];
};

enum { FOOD, MEAT, CLOTHES, ELECTRONICS, ALCOHOL, PLANTS, WATER, COAL, OIL, NUCLEAR, VEHICLES, WASTE,
       ELECTRIC, SEWAGE, BIO, STEEL, RESOURCES };
const char* const kNames[RESOURCES] = { "food", "meat", "clothes", "eletronics", "alcohol", "plants",
    "water", "coal", "oil", "nuclearfuel", "vehicles", "waste", "eletric", "usagewater", "waste_bio", "waste_steel" };
Resource g_goods[RESOURCES];
Person g_workers[64], g_teachers[64], g_public[64];
Machine g_machines[8];

void SetVector(void* object, size_t offset, void* begin, int count, size_t stride)
{
    At<void*>(object, offset) = count ? begin : NULL;
    At<void*>(object, offset + 8) = At<void*>(object, offset + 16) =
        count ? (unsigned char*)begin + (size_t)count * stride : NULL;
}

void InitResources()
{
    for (int i = 0; i < RESOURCES; ++i)
    {
        strcpy_s((char*)g_goods[i].bytes, 64, kNames[i]);
        At<int>(&g_goods[i], PF_R_UNIT) = i == ELECTRIC ? -2 : i == VEHICLES ? -1 : 0;
        for (int kind = 0; kind < PF_S_KIND_COUNT; ++kind)
            At<float>(&g_goods[i], PF_R_COEFFICIENT + kind * PF_R_COEFFICIENT_STEP) = 1.0f;
    }
    for (int i = 0; i < 64; ++i) g_teachers[i].bytes[PF_P_SPECIALIST] = 1;
}

void InitType(Type* type, const char* name, int primary, int workers, int specialists)
{
    memset(type, 0, sizeof(*type));
    strcpy_s((char*)type->bytes, 128, name);
    At<int>(type, 0x368) = primary;
    At<int>(type, 0xA1C) = workers;
    At<int>(type, PF_T_SPECIALISTS) = specialists;
}

void Place(House* house, Type* type, float x)
{
    memset(house, 0, sizeof(*house));
    At<void*>(house, 0x318) = type;
    At<int>(house, 0xDEC) = At<int>(house, 0xDF0) = -1; // no player limit
    At<float>(house, 0x3A0) = x;
    At<float>(house, 0x3A8) = 7.0f;
    At<float>(house, 0x604) = 1.0f;
}

void Staff(House* house, int workers, int teachers)
{
    for (int i = 0; i < workers; ++i) house->people[i] = &g_workers[i];
    for (int i = 0; i < teachers; ++i) house->people[workers + i] = &g_teachers[i];
    SetVector(house, 0xBC0, house->people, workers + teachers, 8);
}

void Visitors(House* house, int count, float places)
{
    for (int i = 0; i < count; ++i) house->visitors[i] = &g_public[i];
    SetVector(house, PF_B_VISITORS_BEGIN, house->visitors, count, 8);
    At<float>(house, PF_B_SERVICE_PLACES) = places;
}

// A store of `kind` with room for `capacity` of each of its goods.
void Shelf(House* house, int slot, int kind, float capacity)
{
    Record* record = &house->records[slot];
    memset(record, 0, sizeof(*record));
    At<int>(record, PF_S_KIND) = kind;
    At<float>(record, PF_S_CAPACITY) = capacity;
    SetVector(house, PF_B_STORAGES, house->records, slot + 1, sizeof(Record));
}
Entry* Stock(House* house, int slot, int good, float amount)
{
    Record* record = &house->records[slot];
    int count = (int)((At<unsigned char*>(record, 8) - At<unsigned char*>(record, 0)) / 16);
    house->entries[slot][count] = { &g_goods[good], amount, 0.0f };
    house->allocations[slot][count] = { &g_goods[good], 1.0f, 0.0f };
    SetVector(record, 0, house->entries[slot], count + 1, 16);
    SetVector(record, PF_S_ALLOCATIONS, house->allocations[slot], count + 1, 16);
    return &house->entries[slot][count];
}

// --- playing it ------------------------------------------------------------------------------

// unreadable: 1 not even its type, 2 its type is known, 3 a hole in the list where it stood
struct Actor { House* house; const PanelTransactions* transactions; int unreadable; };
Actor g_actors[400];
int g_actorCount;
char g_folder[64] = "Town", g_epoch[64] = "E1";
long long g_load = 2;
bool g_settled = true; // false: a load is under way
long long g_loadAhead; // a load that no tick has seen yet, so that the lanes still have the one before
bool SettledLoad(long long* loadState) { *loadState = g_load + g_loadAhead; return g_settled; }
const int YEAR = 1984;
PanelFamilyConfig g_familyConfig;
void TellUnread(void* building, int type) { PanelFamiliesRecordUnread(building, type); DoJobTicketsRecordUnread(building, type); }

Actor* Add(House* house, const PanelTransactions* transactions = NULL)
{
    g_actors[g_actorCount] = { house, transactions, 0 };
    return &g_actors[g_actorCount++];
}

void Tick(long long ordinal, double weight)
{
    LaneDispatchContext context = {};
    context.loadState = g_settled ? g_load : 0;
    context.contextSettled = g_settled;
    context.year = (int)(ordinal / 365);
    context.day = (int)(ordinal % 365);
    context.elapsedWeight = weight;
    strcpy_s(context.folder, sizeof(context.folder), g_folder);
    strcpy_s(context.epoch, sizeof(context.epoch), g_epoch);
    PanelFamiliesBeginDispatch(&context);
    DoJobTicketsBeginDispatch(&context);
    for (int i = 0; i < g_actorCount; ++i)
    {
        House* house = g_actors[i].house;
        At<int>(house, 0) = i; // the game numbers its list again on every tick
        Type* type = At<Type*>(house, 0x318);
        if (g_actors[i].unreadable == 3) TellUnread(NULL, -1);
        else if (g_actors[i].unreadable) TellUnread(house, g_actors[i].unreadable == 1 ? -1 : At<int>(type, 0x368));
        else
        {
            PanelFamiliesObserve(house, type, At<int>(type, 0x368), g_actors[i].transactions);
            DoJobTicketsObserve(house, type, At<int>(type, 0x368));
        }
    }
    PanelFamiliesEndDispatch();
    DoJobTicketsEndDispatch();
}

void Pump() { for (int i = 0; i < 3; ++i) { PanelFamiliesReporterPump(); DoJobTicketsReporterPump(); } }

// Opens the context: the reporter has to have read the archive before anything is collected.
void Open(long long ordinal)
{
    for (int i = 0; i < 4; ++i) { Tick(ordinal, 0.0); Pump(); }
}

// Whole days of four ticks. `each` is called before every tick with the day and 0 to 3.
template <typename Each>
void Days(long long first, long long last, Each each)
{
    for (long long ordinal = first; ordinal <= last; ++ordinal)
        for (int part = 0; part < 4; ++part)
        {
            each(ordinal, part);
            Tick(ordinal, 0.25);
        }
}
void Days(long long first, long long last) { Days(first, last, [](long long, int) {}); }

LaneRenderBuilding g_view;
int FamilyOf(House* house) { return PanelFamilyOfType(At<int>(At<void*>(house, 0x318), 0x368)); }
bool View(House* house) { return LaneCopyBuilding(PanelFamilyLane(FamilyOf(house)), house, &g_view); }

// The day `ordinal` of `house`, or NULL.
const LaneDay* DayOf(House* house, long long ordinal)
{
    if (!View(house)) return NULL;
    for (int i = 0; i < g_view.history.dayCount; ++i)
        if ((long long)g_view.history.days[i].year * 365 + g_view.history.days[i].day == ordinal)
            return &g_view.history.days[i];
    return NULL;
}
bool Is(const LaneDay* day, int metric, double quantity, double capacity = 0.0)
{
    if (!day) return false;
    const bool same = fabs(day->values[metric].quantity - quantity) < 1e-4 &&
                      fabs(day->values[metric].capacity - capacity) < 1e-4;
    if (!same) printf("  metric %d: %g of %g\n", metric, day->values[metric].quantity, day->values[metric].capacity);
    return same;
}
bool Missing(const LaneDay* day, int metric) { return day && day->values[metric].quantity < 0.0f; }

void NewTown(const char* folder)
{
    // Rows of the last town still waiting for the disk go nowhere: each would be flushed on its
    // own, and only Reload() reads any back.
    const char* directory = g_testHost.baseDir;
    g_testHost.baseDir = "Z:\\no\\such\\place";
    for (int i = 0; i < 20; ++i) { PanelFamiliesReporterPump(); DoJobTicketsReporterPump(); }
    g_testHost.baseDir = directory;
    strcpy_s(g_folder, folder);
    g_load += 2;
    g_actorCount = 0;
}

const long long START = 1983 * 365 + 100;

// --- what a day says ---------------------------------------------------------------------------

void ServiceValues()
{
    static Type shopType, schoolType, clinicType, gardenType, kinoType, pubType, pitchType;
    static House shop, school, clinic, garden, kino, pub, pitch;
    NewTown("Services");
    InitType(&shopType, "shop_grocerystore", PF_SHOP, 15, 0);
    InitType(&schoolType, "school", PF_SCHOOL, 10, 15);
    InitType(&clinicType, "hospital", PF_HOSPITAL, 50, 50);
    InitType(&gardenType, "kindergarten", PF_KINDERGARTEN, 20, 0);
    InitType(&kinoType, "kino", PF_KINO, 5, 0);
    InitType(&pubType, "pub", PF_PUB, 5, 0);
    InitType(&pitchType, "playground_football", PF_SPORT, 1, 0);
    Place(&shop, &shopType, 1.0f); Place(&school, &schoolType, 2.0f); Place(&clinic, &clinicType, 3.0f);
    Place(&garden, &gardenType, 4.0f); Place(&kino, &kinoType, 5.0f); Place(&pub, &pubType, 6.0f);
    Place(&pitch, &pitchType, 7.0f);

    Shelf(&shop, 0, 0, 20.0f);
    Entry* food = Stock(&shop, 0, FOOD, 8.0f);
    Entry* clothes = Stock(&shop, 0, CLOTHES, 5.0f);
    Stock(&shop, 0, ELECTRONICS, 0.0f);
    shop.allocations[0][2] = { &g_goods[ELECTRONICS], 0.0f, 1.0f }; // the player wants none here
    Stock(&shop, 0, OIL, 3.0f);                                      // nothing a shop sells
    Shelf(&shop, 1, 5, 4.0f);
    Stock(&shop, 1, MEAT, 2.0f);
    Shelf(&shop, 2, PF_S_KIND_WATER, 10.0f);
    Stock(&shop, 2, FOOD, 99.0f); // whatever is in a water tank is not on a shelf
    Staff(&shop, 9, 0);
    Visitors(&shop, 50, 40.9f); // forty places, and the forty-first is not open

    Staff(&school, 6, 4); Visitors(&school, 30, 48.0f);
    Staff(&clinic, 20, 10); Visitors(&clinic, 12, 3.2f);
    Staff(&garden, 8, 0); Visitors(&garden, 25, 32.0f);
    Staff(&kino, 5, 0); Visitors(&kino, 0, 0.0f);
    Staff(&pub, 0, 0); Visitors(&pub, 7, 0.0f);
    Shelf(&pub, 0, 0, 15.0f); Stock(&pub, 0, ALCOHOL, 0.0f);
    Staff(&pitch, 1, 0); Visitors(&pitch, 22, 22.0f);
    Add(&shop); Add(&school); Add(&clinic); Add(&garden); Add(&kino); Add(&pub); Add(&pitch);

    Open(START);
    Days(START, START + 3, [&](long long, int part) {
        // The food is gone for one tick in four. What the tills leave behind can be below zero.
        food->a = part == 2 ? -0.003f : 8.0f;
        clothes->a = 5.0f;
    });
    const LaneDay* day = DayOf(&shop, START + 1);
    Check("shop_people_are_served_up_to_the_open_places",
          Is(day, SERVICE_SERVED, 40, 40) && Is(day, SERVICE_WAITING, 10) && Is(day, SERVICE_STAFF, 9, 15) &&
          Missing(day, SERVICE_SPECIALISTS));
    Check("shop_stock_and_share_of_the_day_without_it",
          Is(day, SERVICE_STOCK + FOOD, 6.0) && Is(day, SERVICE_EMPTY + FOOD, 0.25, 1) &&
          Is(day, SERVICE_STOCK + MEAT, 2) && Is(day, SERVICE_EMPTY + MEAT, 0, 1) &&
          Is(day, SERVICE_STOCK + CLOTHES, 5) && Is(day, SERVICE_EMPTY + CLOTHES, 0, 1));
    Check("shop_goods_it_does_not_sell_are_not_sold_out",
          Missing(day, SERVICE_STOCK + ELECTRONICS) && Missing(day, SERVICE_EMPTY + ELECTRONICS) &&
          Missing(day, SERVICE_STOCK + ALCOHOL) && Missing(day, SERVICE_EMPTY + ALCOHOL));
    const LaneDay* first = DayOf(&shop, START);
    Check("first_day_seen_is_not_a_whole_one", Missing(first, SERVICE_SERVED) && Missing(first, SERVICE_STOCK));
    day = DayOf(&school, START + 1);
    bool taught = Is(day, SERVICE_STAFF, 6, 10) && Is(day, SERVICE_SPECIALISTS, 4, 15) &&
                  Is(day, SERVICE_SERVED, 30, 48) && Is(day, SERVICE_WAITING, 0) && Missing(day, SERVICE_STOCK);
    day = DayOf(&clinic, START + 1);
    Check("teachers_and_doctors_are_told_from_the_staff", taught && Is(day, SERVICE_STAFF, 20, 50) &&
          Is(day, SERVICE_SPECIALISTS, 10, 50) && Is(day, SERVICE_SERVED, 3, 3) && Is(day, SERVICE_WAITING, 9));
    day = DayOf(&garden, START + 1);
    bool others = Is(day, SERVICE_STAFF, 8, 20) && Is(day, SERVICE_SERVED, 25, 32);
    day = DayOf(&kino, START + 1);
    others = others && Is(day, SERVICE_SERVED, 0, 0) && Is(day, SERVICE_WAITING, 0) && Is(day, SERVICE_STAFF, 5, 5);
    day = DayOf(&pitch, START + 1);
    others = others && Is(day, SERVICE_SERVED, 22, 22);
    day = DayOf(&pub, START + 1);
    Check("an_idle_house_has_measured_zeros", others && Is(day, SERVICE_STAFF, 0, 5) &&
          Is(day, SERVICE_WAITING, 7) && Is(day, SERVICE_EMPTY + ALCOHOL, 1, 1) && Is(day, SERVICE_STOCK + ALCOHOL, 0));
}

void SetTransactions(PanelTransactions* out, int known, int makes, double produced, int burns, double consumed)
{
    memset(out, 0, sizeof(*out));
    out->known = known;
    if (makes >= 0) { out->items[out->count].resource = &g_goods[makes]; out->items[out->count++].produced = produced; }
    if (burns >= 0) { out->items[out->count].resource = &g_goods[burns]; out->items[out->count++].consumed = consumed; }
}

struct Recipe { Entry made[4], used[4]; };
void SetRecipe(Type* type, Recipe* recipe, int madeCount, const int* made, int usedCount, const int* used)
{
    for (int i = 0; i < madeCount; ++i) recipe->made[i] = { &g_goods[made[i]], 1.0f, 0.0f };
    for (int i = 0; i < usedCount; ++i) recipe->used[i] = { &g_goods[used[i]], 1.0f, 0.0f };
    SetVector(type, 0x8C8, recipe->made, madeCount, 16);
    SetVector(type, 0x898, recipe->used, usedCount, 16);
}

// The plant has no local stock. Two parallel conveyors lead to one usable store;
// every other connection would give an incorrect runway if it were counted.
void ConnectedFuel()
{
    NewTown("ConnectedFuel");
    static Type plantType, storeType;
    static House plant, stores[6];
    static Recipe recipe;
    static PanelTransactions made;
    static const int electricity[] = { ELECTRIC }, coal[] = { COAL };
    InitType(&plantType, "powerplant_coal", PF_POWER_PLANT, 20, 0);
    SetRecipe(&plantType, &recipe, 1, electricity, 1, coal);
    Place(&plant, &plantType, 10.0f);
    Shelf(&plant, 0, 2, 100); Stock(&plant, 0, COAL, 0);
    Staff(&plant, 10, 0);
    InitType(&storeType, "storage_rumble_small", 5, 0, 0);
    static unsigned char ports[7][0x60], links[7][0x200], nodes[7][2][0xA0];
    static void* buildings[7][2];
    for (int i = 0; i < 7; ++i)
    {
        House* store = &stores[i == 6 ? 0 : i];
        Place(store, &storeType, i + 1.0f);
        Shelf(store, 0, 2, 870); Stock(store, 0, COAL, 48);
        At<int>(ports[i], 0) = 6;
        ports[i][4] = i != 3; ports[i][0x40] = i != 4;
        At<void*>(ports[i], 0x28) = links[i];
        links[i][0x141] = i != 5;
        for (int side = 0; side <= 1; ++side)
        {
            buildings[i][side] = (i & 1) == side ? &plant : store;
            At<void*>(links[i], 0x20 + 8 * side) = nodes[i][side];
            SetVector(nodes[i][side], 0x70, &buildings[i][side], 1, 8);
        }
    }
    stores[1].bytes[0xEA8] = 1;
    At<float>(&stores[2], 0x604) = 0.99999f;
    SetVector(&plant, 0xA10, ports, 7, 0x60);
    SetTransactions(&made, 1, ELECTRIC, 60, COAL, 2);
    Add(&plant, &made);
    Open(START); Days(START, START + 3);
    wchar_t summary[SUMMARY_CAPACITY] = {};
    Check("conveyors_give_power_six_workdays_once", Is(DayOf(&plant, START + 1), POWER_FUEL_STOCK, 48) &&
          !PowerSummary(&g_view, summary) && wcsstr(summary, L"6.0 days"));

    // Run the same physical layout through the heating collector, including its
    // transaction denominator, daily publication and the panel's own calculation.
    static Resource heat;
    strcpy_s((char*)heat.bytes, 64, "heat");
    InitType(&plantType, "heating_plant_big", 70, 20, 0);
    recipe.made[0].resource = &heat;
    SetVector(&plantType, 0x8C8, recipe.made, 1, 16);
    SetVector(&plantType, 0x898, recipe.used, 1, 16);
    HeatHistoryConfig cfg = { 1, 70, 0x318, 0x368, 0, 0, 0x3A0, 0x3A8, 0x604, 0xDDC,
        0xBC0, 0xBC8, 0xA1C, 64, 0x898, 0x8C8, 16, 4, 0x970, 0xE0, 0x90, 0x8C, 16, 4, 4, 4, 14, 0.02 };
    bool ok = HeatHistoryInit(&g_testHost, &cfg);
    HeatHistorySetTransactionHookInstalled(1);
    HeatDispatchContext context = {};
    context.contextSettled = 1; context.loadState = g_load; context.year = YEAR;
    context.elapsedWeight = 0.25; context.day = 10;
    strcpy_s(context.folder, g_folder); strcpy_s(context.epoch, g_epoch);
    HeatHistoryBeginDispatch(&context); HeatHistoryReporterPump();
    HeatAcceptedSample accepted = {};
    accepted.hookInstalled = accepted.observed = accepted.complete = accepted.applyCount = 1;
    accepted.resourceCount = 2;
    accepted.resources[0].resource = &heat; accepted.resources[0].produced = 100;
    accepted.resources[1].resource = &g_goods[COAL]; accepted.resources[1].consumed = 2;
    for (; context.day <= 11; ++context.day)
    {
        context.observationTick = context.day;
        HeatHistoryBeginDispatch(&context);
        HeatHistoryObserveBuilding(&plant, &plantType, 70, &accepted);
        HeatHistoryEndDispatch();
    }
    static HeatRenderBuilding visible;
    ok = ok && HeatHistoryCopyBuildingForPointer(&plant, &visible) && visible.dayCount == 2;
    const auto runway = HeatFuelRunway(&visible);
    Check("conveyors_give_heat_six_workdays_once", ok && visible.days[1].fuelCapacity == 970 &&
          runway.known && runway.stock == 48 && runway.workdays == 6);

    // A live heat plant and a live power plant, 40 t/day each, sharing 100 t.
    // Port 6 is still a duplicate. A third plant uses another fuel from this same store.
    NewTown("SharedFuel");
    static House power, other;
    static Type powerType, otherType;
    static Recipe powerRecipe, otherRecipe;
    static const int oil[] = { OIL };
    InitType(&powerType, "power_coal", PF_POWER_PLANT, 20, 0);
    InitType(&otherType, "power_oil", PF_POWER_PLANT, 20, 0);
    SetRecipe(&powerType, &powerRecipe, 1, electricity, 1, coal);
    SetRecipe(&otherType, &otherRecipe, 1, electricity, 1, oil);
    Place(&power, &powerType, 11.0f); Place(&other, &otherType, 12.0f);
    stores[0].entries[0][0].a = 100;
    Stock(&stores[0], 0, OIL, 200);
    buildings[1][0] = buildings[2][1] = &stores[0];
    buildings[1][1] = &power; buildings[2][0] = &other;
    SetVector(&power, 0xA10, ports[1], 1, 0x60);
    SetVector(&other, 0xA10, ports[2], 1, 0x60);
    Shelf(&power, 0, 2, 100); Stock(&power, 0, COAL, 0);
    Shelf(&other, 0, 2, 100); Stock(&other, 0, OIL, 0);
    Staff(&power, 10, 0); Staff(&other, 10, 0);
    PanelTransactions oilBurn;
    SetTransactions(&made, 1, ELECTRIC, 60, COAL, 10);
    SetTransactions(&oilBurn, 1, ELECTRIC, 60, OIL, 10);
    accepted.resources[1].consumed = 10;
    context.loadState = g_load;
    strcpy_s(context.folder, g_folder);
    const long long first = YEAR * 365 + context.day;
    Open(first);
    HeatHistoryBeginDispatch(&context); HeatHistoryReporterPump();
    LaneDispatchContext lane = {};
    lane.contextSettled = 1; lane.loadState = g_load; lane.year = YEAR;
    lane.elapsedWeight = context.elapsedWeight;
    strcpy_s(lane.folder, g_folder); strcpy_s(lane.epoch, g_epoch);
    auto dispatch = [&](int day) {
        context.day = lane.day = day;
        ++context.observationTick;
        HeatHistoryBeginDispatch(&context);
        PanelFamiliesBeginDispatch(&lane);
        PanelFamiliesObserve(&power, &powerType, PF_POWER_PLANT, &made);
        HeatHistoryObserveBuilding(&plant, &plantType, 70, &accepted);
        PanelFamiliesObserve(&other, &otherType, PF_POWER_PLANT, &oilBurn);
        HeatHistoryEndDispatch();
        PanelFamiliesEndDispatch();
    };
    for (int day = 12; day <= 15; ++day) dispatch(day);
    const bool hot = HeatHistoryCopyBuildingForPointer(&plant, &visible) &&
        HeatFuelRunway(&visible).workdays == 1.25 && HeatFuelRunway(&visible).stock == 100;
    Check("two_plants_share_one_fuel_supply", hot && Is(DayOf(&power, first + 1), POWER_FUEL_STOCK, 100) &&
          PowerSummary(&g_view, summary) && wcsstr(summary, L"1.25 days (shared)") &&
          PanelSharedRunway(&other, g_load) < 0 && PanelSharedRunway(&power, g_load + 1) < 0);

    const DashboardContext oldContext = Dash::g_context;
    Dash::Table* oldTable = Dash::g_build;
    Dash::Table alerts = {};
    Dash::Row row = {};
    alerts.tab = DASHBOARD_TAB_ALERTS; alerts.rows = &row;
    Dash::g_build = &alerts; Dash::g_context = { g_load, YEAR, context.day };
    Dash::Building of = { &power, STATS_TEXT_DASH_TYPE_POWER };
    Dash::Fuel(&of, NULL, 100, 40);
    Check("shared_fuel_is_critical_before_two_days", alerts.count == 1 && row.tones[0] == Dash::TONE_CRITICAL &&
          wcsstr(row.cells[1], L"1.25 days (shared)") && wcsstr(Dash::RowHint(&row), L"1.25 days (shared)"));
    Dash::g_build = oldTable; Dash::g_context = oldContext;

    // A plant's own 40 t give it another day, not half a day for both plants.
    power.entries[0][0].a = 40;
    dispatch(15);
    const bool local = PanelSharedRunway(&power, g_load) == 2.25 && PanelSharedRunway(&plant, g_load) == 1.25;
    power.bytes[PF_B_INACTIVE] = 1;
    dispatch(15);
    Check("private_fuel_and_inactive_neighbours", local && PanelSharedRunway(&plant, g_load) < 0);

    // 120 / (80 + 40) at the shared store; only heat can draw the other 48 t.
    power.bytes[PF_B_INACTIVE] = 0;
    power.entries[0][0].a = 0;
    ports[3][4] = 1;
    stores[0].entries[0][0].a = 120;
    accepted.resources[1].consumed = 20;
    for (int day = 16; day <= 23; ++day) dispatch(day);
    Check("only_the_same_store_shares_unequal_burn", PanelSharedRunway(&plant, g_load) == 1.6 &&
          PanelSharedRunway(&power, g_load) == 1.0);
    lane.elapsedWeight = 0;
    PanelFamiliesBeginDispatch(&lane); PanelFamiliesEndDispatch();
    const bool paused = PanelSharedRunway(&plant, g_load) == 1.6;
    g_loadAhead = 2;
    const bool loading = PanelSharedRunway(&plant, g_load) < 0;
    g_loadAhead = 0;
    strcpy_s(lane.epoch, "E2");
    PanelFamiliesBeginDispatch(&lane); PanelFamiliesEndDispatch();
    Check("shared_fuel_waits_for_a_settled_walk", paused && loading && PanelSharedRunway(&plant, g_load) < 0);
}

void PowerValues()
{
    static Type coalType, reactorType, windType, burnerType, oddType;
    static Recipe coalRecipe, reactorRecipe, windRecipe, burnerRecipe, oddRecipe;
    static House coal, reactor, wind, burner, odd;
    static PanelTransactions coalMade, reactorMade, windMade, burnerMade;
    NewTown("Power");
    InitType(&coalType, "powerplant_coal", PF_POWER_PLANT, 20, 0);
    InitType(&reactorType, "powerplant_nuclear_single", PF_POWER_PLANT, 40, 20);
    InitType(&windType, "powerplant_wind2", PF_POWER_PLANT, 0, 0);
    InitType(&burnerType, "incinerator_powerplant", PF_POWER_PLANT, 20, 0);
    InitType(&oddType, "makes_no_power", PF_POWER_PLANT, 20, 0);
    static const int electric[] = { ELECTRIC }, coals[] = { COAL }, wastes[] = { WASTE };
    static const int reactorMakes[] = { VEHICLES, ELECTRIC }, reactorUses[] = { VEHICLES, WATER, NUCLEAR };
    SetRecipe(&coalType, &coalRecipe, 1, electric, 1, coals);
    SetRecipe(&reactorType, &reactorRecipe, 2, reactorMakes, 3, reactorUses);
    SetRecipe(&windType, &windRecipe, 1, electric, 0, NULL);
    SetRecipe(&burnerType, &burnerRecipe, 1, electric, 1, wastes);
    SetRecipe(&oddType, &oddRecipe, 1, coals, 0, NULL);
    Place(&coal, &coalType, 1.0f); Place(&reactor, &reactorType, 2.0f); Place(&wind, &windType, 3.0f);
    Place(&burner, &burnerType, 4.0f); Place(&odd, &oddType, 5.0f);
    Staff(&coal, 12, 0); At<float>(&coal, 0xDDC) = 0.6f;
    Shelf(&coal, 0, 4, 100.0f); Stock(&coal, 0, COAL, 60.0f);
    Shelf(&coal, 1, 9, 10.0f); Stock(&coal, 1, ELECTRIC, 3.0f);
    Staff(&reactor, 30, 15); At<float>(&reactor, 0xDDC) = 0.75f;
    Shelf(&reactor, 0, 4, 3.0f); Stock(&reactor, 0, NUCLEAR, 0.5f);
    Shelf(&reactor, 1, PF_S_KIND_WATER, 50.0f); Stock(&reactor, 1, WATER, 40.0f);
    At<float>(&wind, 0xDDC) = 0.4f;
    Staff(&burner, 20, 0); At<float>(&burner, 0xDDC) = 1.0f;
    Shelf(&burner, 0, 4, 30.0f); Stock(&burner, 0, WASTE, 5.0f);
    Add(&coal, &coalMade); Add(&reactor, &reactorMade); Add(&wind, &windMade); Add(&burner, &burnerMade); Add(&odd);

    Open(START);
    Days(START, START + 5, [&](long long ordinal, int part) {
        const long long day = ordinal - START;
        // Day 2: nothing at all, and that is known. Day 3: the capture missed one tick. Day 4:
        // power came out of it on one tick, and what it burned did not show.
        if (day == 2) SetTransactions(&coalMade, 1, -1, 0, -1, 0);
        else SetTransactions(&coalMade, day == 3 && part == 1 ? 0 : 1, ELECTRIC, part ? 200.0 : 100.0,
                             day == 4 && part == 1 ? -1 : COAL, part ? 4.0 : 2.0);
        SetTransactions(&reactorMade, 1, ELECTRIC, 1170.0, NUCLEAR, 0.01);
        SetTransactions(&windMade, 1, ELECTRIC, 7.0, -1, 0);
        SetTransactions(&burnerMade, 1, ELECTRIC, 80.0, -1, 0);
    });
    const LaneDay* day = DayOf(&coal, START + 1);
    Check("power_is_the_accepted_amount_per_workday", Is(day, POWER_ELECTRICITY, 700) &&
          Is(day, POWER_FUEL, 14) && Is(day, POWER_FUEL_STOCK, 60) && Is(day, POWER_STAFF, 12, 20) &&
          Missing(day, POWER_ENGINEERS) && Is(day, POWER_FACTOR, 0.6));
    day = DayOf(&coal, START + 2);
    Check("an_idle_plant_made_zero", Is(day, POWER_ELECTRICITY, 0) && Is(day, POWER_FUEL, 0));
    day = DayOf(&coal, START + 3);
    Check("a_missed_transaction_is_not_a_zero", Missing(day, POWER_ELECTRICITY) && Missing(day, POWER_FUEL) &&
          Is(day, POWER_FUEL_STOCK, 60) && Is(day, POWER_FACTOR, 0.6));
    day = DayOf(&coal, START + 4);
    Check("power_without_seen_fuel_leaves_the_fuel_unknown", Is(day, POWER_ELECTRICITY, 700) && Missing(day, POWER_FUEL));
    day = DayOf(&reactor, START + 1);
    Check("a_reactor_burns_nuclear_fuel_not_water", Is(day, POWER_ELECTRICITY, 4680) && Is(day, POWER_FUEL, 0.04) &&
          Is(day, POWER_FUEL_STOCK, 0.5) && Is(day, POWER_STAFF, 30, 40) && Is(day, POWER_ENGINEERS, 15, 20));
    day = DayOf(&wind, START + 1);
    bool windy = Is(day, POWER_ELECTRICITY, 28) && Missing(day, POWER_FUEL) && Missing(day, POWER_FUEL_STOCK) &&
                 Missing(day, POWER_STAFF) && Is(day, POWER_FACTOR, 0.4);
    day = DayOf(&burner, START + 1);
    Check("no_fuel_is_claimed_where_none_is_known", windy && Is(day, POWER_ELECTRICITY, 320) &&
          Missing(day, POWER_FUEL) && Missing(day, POWER_FUEL_STOCK) && Is(day, POWER_STAFF, 20, 20));
    Check("a_plant_that_makes_no_power_is_left_alone", !View(&odd));
}

void FarmValues()
{
    static Type farmType, fieldType;
    static House farm, bare, fields[3];
    NewTown("Farms");
    InitType(&farmType, "farm", PF_FARM, 0, 0);
    InitType(&fieldType, "field_big", PF_FIELD, 250, 0);
    Place(&farm, &farmType, 1.0f); Place(&bare, &farmType, 2.0f);
    static const float growth[3] = { 0.001f, 0.999f, 1.0f };
    for (int i = 0; i < 3; ++i)
    {
        Place(&fields[i], &fieldType, 10.0f + i);
        At<float>(&fields[i], PF_B_FIELD_GROWTH) = growth[i];
        Shelf(&fields[i], 0, 0, 500.0f); Stock(&fields[i], 0, PLANTS, i == 2 ? 30.0f : 0.0f);
        Staff(&fields[i], i * 5, 0);
        farm.fields[i] = &fields[i];
    }
    At<float>(&fields[0], 0x604) = 0.5f; // still being laid out, so not a field yet
    SetVector(&farm, PF_B_FARM_FIELDS_BEGIN, farm.fields, 3, 8);
    Shelf(&farm, 0, 0, 170.0f); Stock(&farm, 0, PLANTS, 45.0f);
    Shelf(&farm, 1, 4, 30.0f); Stock(&farm, 1, OIL, 12.0f);
    // 0 at home; 1 sent to a field; 2 between two legs of its route; 3 a trailer; 4 of another
    // farm; 5 without a destination or a route.
    static void* route[1] = { &fields[2] };
    for (int i = 0; i < 6; ++i)
    {
        memset(&g_machines[i], 0, sizeof(g_machines[i]));
        At<void*>(&g_machines[i], PF_V_HOME) = i == 4 ? (void*)&bare : (void*)&farm;
        farm.machines[i] = &g_machines[i];
    }
    At<void*>(&g_machines[0], PF_V_DESTINATION) = &farm;
    At<void*>(&g_machines[1], PF_V_DESTINATION) = &fields[1];
    SetVector(&g_machines[2], PF_V_ROUTE_BEGIN, route, 1, 8);
    At<void*>(&g_machines[3], PF_V_PARENT) = &g_machines[1];
    At<void*>(&g_machines[3], PF_V_DESTINATION) = At<void*>(&g_machines[4], PF_V_DESTINATION) = &fields[1];
    SetVector(&farm, PF_B_MACHINES_BEGIN, farm.machines, 6, 8);
    Shelf(&bare, 0, 0, 170.0f); Stock(&bare, 0, PLANTS, 0.0f);
    Add(&farm); Add(&bare);
    for (int i = 0; i < 3; ++i) Add(&fields[i]);

    Open(START);
    Days(START, START + 2);
    const LaneDay* day = DayOf(&farm, START + 1);
    Check("farm_crops_in_store_and_in_the_fields", Is(day, FARM_STORE, 45, 170) && Is(day, FARM_IN_FIELDS, 30));
    Check("farm_machines_on_a_job", Is(day, FARM_MACHINES_OUT, 2, 4));
    Check("farm_fields_are_averaged_when_they_exist", Is(day, FARM_GROWTH, 0.9995) && Is(day, FARM_FIELD_WORKERS, 15));
    day = DayOf(&bare, START + 1);
    Check("a_farm_without_fields_has_no_growth", Missing(day, FARM_GROWTH) && Missing(day, FARM_IN_FIELDS) &&
          Is(day, FARM_STORE, 0, 170) && Is(day, FARM_MACHINES_OUT, 0, 0) && !View(&fields[1]));
}

// What an office is to load at a building, and what to unload there.
struct Assignment { unsigned char bytes[0x18]; unsigned char stations[2 * PF_D_UNLOAD + 8]; Entry ticks[2][4]; };
void Assign(House* office, int slot, Assignment* assignment, House* building, bool load, bool unload,
            int loads = -1, int unloads = -1)
{
    memset(assignment, 0, sizeof(*assignment));
    assignment->bytes[PF_A_VALID] = 1;
    At<void*>(assignment, PF_A_BUILDING) = building;
    At<void*>(assignment, PF_A_STATION) = assignment->stations;
    for (int half = 0; half < 2; ++half)
    {
        unsigned char* station = assignment->stations + half * PF_D_UNLOAD;
        const int good = half ? unloads : loads;
        station[PF_D_ACTIVE] = half ? unload : load;
        if (good >= 0) assignment->ticks[half][0] = { &g_goods[good], 0.0f, 0.0f };
        SetVector(station, PF_D_GOODS, assignment->ticks[half], good >= 0 ? 1 : 0, 16);
    }
    office->assignments[slot] = assignment;
    SetVector(office, PF_B_ASSIGNMENTS_BEGIN, office->assignments, slot + 1, 8);
}

struct TruckType { unsigned char bytes[0x8660]; };
struct Truck
{
    unsigned char bytes[0x1C30];
    Entry cargo[4];
    void* trailers[2];
    void* route[4];
    unsigned char stops[4][PF_STOP_STRIDE];
};
void InitTruckType(TruckType* type, int kind, float capacity)
{
    At<int>(type, PF_VT_KIND) = kind;
    At<float>(type, PF_VT_CAPACITY) = capacity;
}
// `at` is where it stands, NULL on the road.
void Drive(House* office, int slot, Truck* truck, TruckType* type, House* home, House* at)
{
    memset(truck, 0, sizeof(*truck));
    At<void*>(truck, PF_V_TYPE) = type;
    At<void*>(truck, PF_V_HOME) = home;
    At<void*>(truck, PF_V_STANDS_IN) = at;
    office->machines[slot] = truck;
    SetVector(office, PF_B_MACHINES_BEGIN, office->machines, slot + 1, 8);
}
Entry* Load(Truck* truck, int good, float amount, float share = 1.0f)
{
    int count = (int)((At<unsigned char*>(truck, PF_V_CARGO_END) - At<unsigned char*>(truck, PF_V_CARGO_BEGIN)) / 16);
    truck->cargo[count] = { &g_goods[good], amount, share };
    SetVector(truck, PF_V_CARGO_BEGIN, truck->cargo, count + 1, 16);
    return &truck->cargo[count];
}

void NameVehicle(Truck* truck, const wchar_t* name)
{
    truck->bytes[PF_V_NAMED] = 1;
    wcscpy_s((wchar_t*)(truck->bytes + PF_V_NAME), PF_V_NAME_CAPACITY, name);
}

bool StuckIs(const PanelStuckVehicle& row, const wchar_t* name, const char* good, double tons)
{
    return !wcscmp(row.vehicleName, name) && !strcmp(row.resourceName, good) && fabs(row.tons - tons) < 1e-5;
}

void StuckVehicles()
{
    NewTown("Stuck");
    static Type type;
    static House office;
    static TruckType lorry, other;
    static Truck trucks[10];
    InitType(&type, "distribution_office_small", PF_DISTRIBUTION, 0, 0);
    Place(&office, &type, 1.0f);
    InitTruckType(&lorry, 0, 12.0f);
    InitTruckType(&other, 0, 10.0f);
    At<int>(&lorry, PF_VT_NAME_ID) = 6004;
    strcpy_s((char*)&lorry.bytes[PF_VT_DEFINITION], 128, "skz_lorry");
    strcpy_s((char*)&other.bytes[PF_VT_DEFINITION], 128, "mod_van");
    for (int i = 0; i < 10; ++i)
    {
        Drive(&office, i, &trucks[i], i == 3 ? &other : &lorry, &office, &office);
        Load(&trucks[i], FOOD, i ? (float)i : 0.1f);
    }
    office.machines[1] = &trucks[0]; // same pointer twice; a different vehicle of the same type still counts
    NameVehicle(&trucks[0], L"Почта 5%");
    NameVehicle(&trucks[2], L"Old name");
    trucks[2].bytes[PF_V_NAMED] = 0;
    Add(&office);
    Open(START);
    static PanelStuckVehicle rows[10];
    const int family = PANEL_FAMILY_DISTRIBUTION;
    NameVehicle(&trucks[0], L"Changed since"); // the snapshot owns its names
    const int count = PanelFamilyCopyStuckVehicles(family, &office, rows, 10);
    Check("road_names_are_custom_then_localized_then_definition", count >= 3 &&
          StuckIs(rows[0], L"Почта 5%", "food", 0.1) && StuckIs(rows[1], L"SkZ 706", "food", 2.0) &&
          StuckIs(rows[2], L"mod_van", "food", 3.0));
    rows[1].tons = -1.0;
    Check("only_eight_distinct_parked_vehicles_and_only_what_fits", count == 8 && rows[7].tons == 8.0 &&
          PanelFamilyCopyStuckVehicles(family, &office, rows, 1) == 1 && rows[1].tons == -1.0 &&
          !PanelFamilyCopyStuckVehicles(family, &office, rows, 0) &&
          !PanelFamilyCopyStuckVehicles(PANEL_FAMILY_RAIL_OFFICE, &office, rows, 1));
    g_loadAhead = 2;
    Check("stuck_names_do_not_cross_a_load", !PanelFamilyCopyStuckVehicles(family, &office, rows, 1));
    g_loadAhead = 0;
    office.machines[9] = (void*)0x1234; // read most of the list before the fault
    Tick(START, 0.0);
    Check("no_partial_list_from_a_bad_vehicle", !PanelFamilyCopyStuckVehicles(family, &office, rows, 1));
    office.machines[9] = &trucks[9];
    Tick(START, 0.0);
    const bool back = PanelFamilyCopyStuckVehicles(family, &office, rows, 1) == 1;
    for (int i = 0; i < 10; ++i) trucks[i].cargo[0].a = 0.09f;
    Tick(START, 0.0);
    Check("the_parked_list_clears_after_unloading", back && !PanelFamilyCopyStuckVehicles(family, &office, rows, 1));
}

void OfficeValues()
{
    static Type officeType, trainType, storeType, shopType, borderType, worksType;
    static Recipe storeRecipe, worksRecipe;
    static House office, idle, train, store, shop, corner, border, site, depot, works, unused;
    static Assignment assignments[8];
    static TruckType lorry, refuse, puller, broken;
    static Truck trucks[9];
    NewTown("Offices");
    InitType(&officeType, "distribution_office_small", PF_DISTRIBUTION, 0, 0);
    InitType(&trainType, "distribution_office_rail", 52, 0, 0);
    InitType(&storeType, "storage_big", 5, 0, 0);
    InitType(&shopType, "shop", PF_SHOP, 0, 0);
    InitType(&borderType, "customhouse", PF_BORDER, 0, 0);
    InitType(&worksType, "clothing_factory", 6, 0, 0);
    static const int plants[] = { PLANTS }, food[] = { FOOD };
    SetRecipe(&storeType, &storeRecipe, 0, NULL, 1, plants);
    SetRecipe(&worksType, &worksRecipe, 1, food, 0, NULL);
    House* const houses[] = { &office, &idle, &train, &store, &shop, &corner, &border, &site, &depot, &works, &unused };
    Type* const types[] = { &officeType, &officeType, &trainType, &storeType, &shopType, &shopType, &borderType,
                            &storeType, &storeType, &worksType, &shopType };
    for (int i = 0; i < 11; ++i) Place(houses[i], types[i], 1.0f + i);

    // 0 home and empty; 1 on the road with half a load; 2 out with a trailer that carries it all;
    // 3 home with a load nobody took; 4 loading, only crumbs so far; 5 refuse; 6 of another office,
    // on a visit; 7 home, with something that is no goods; 8 is the trailer of 2.
    InitTruckType(&lorry, 0, 10.0f); InitTruckType(&refuse, PF_S_KIND_REFUSE, 8.0f);
    InitTruckType(&puller, PF_VT_KIND_NONE, 0.0f); InitTruckType(&broken, 0, 0.0f);
    static House* const homes[9] = { &office, &office, &office, &office, &office, &office, &idle, &office, &office };
    static House* const at[9] = { &office, NULL, NULL, &office, &store, NULL, &office, &office, NULL };
    for (int i = 0; i < 9; ++i) Drive(&office, i, &trucks[i], i == 5 ? &refuse : &lorry, homes[i], at[i]);
    float& meat = At<float>(&g_goods[MEAT], PF_R_COEFFICIENT);
    meat = 0.5f;
    Load(&trucks[0], FOOD, 0.0f);
    Entry* second = Load(&trucks[1], CLOTHES, 0.0f); Load(&trucks[1], FOOD, 5.0f);
    Entry* pulled = Load(&trucks[2], MEAT, 0.0f, 0.5f); Entry* trailed = Load(&trucks[8], MEAT, 3.0f); // room for 2.5 and for 5 t
    trucks[2].trailers[0] = &trucks[8]; SetVector(&trucks[2], PF_V_TRAILERS_BEGIN, trucks[2].trailers, 1, 8);
    At<void*>(&trucks[8], PF_V_PARENT) = &trucks[2];
    Load(&trucks[3], CLOTHES, 2.0f);
    Load(&trucks[4], FOOD, 0.05f);
    Load(&trucks[5], WASTE, 3.0f);
    Load(&trucks[6], FOOD, 9.0f);
    Load(&trucks[7], VEHICLES, 1.0f);

    Shelf(&store, 0, 0, 100.0f);
    Stock(&store, 0, FOOD, 50.0f); Stock(&store, 0, CLOTHES, 0.0f);
    Stock(&store, 0, PLANTS, 9.0f); // its raw material, which nobody ticked
    Shelf(&shop, 0, 0, 20.0f);
    Entry* bread = Stock(&shop, 0, FOOD, 0.0f);
    Stock(&shop, 0, CLOTHES, 5.0f); Stock(&shop, 0, ALCOHOL, 0.0f); // no source has any drink
    Stock(&shop, 0, PLANTS, 0.0f);
    Shelf(&corner, 0, 0, 20.0f); Stock(&corner, 0, FOOD, 3.0f); Stock(&corner, 0, CLOTHES, 0.0f); // only food is ticked
    Shelf(&border, 0, 0, 100.0f); Stock(&border, 0, FOOD, 0.0f);
    Shelf(&site, 0, 0, 100.0f); Stock(&site, 0, FOOD, 0.0f); At<float>(&site, 0x604) = 0.5f;
    Shelf(&depot, 0, 0, 100.0f); Stock(&depot, 0, COAL, 0.0f); // the only source of its own coal
    Shelf(&works, 0, 0, 10.0f); Stock(&works, 0, FOOD, 0.0f); // its own product
    Entry* cloth = Stock(&works, 0, CLOTHES, 0.0f);
    Shelf(&works, 1, 1, 10.0f); Stock(&works, 1, CLOTHES, 0.03f);
    Shelf(&works, 2, PF_S_KIND_REFUSE, 10.0f); Stock(&works, 2, CLOTHES, 4.0f);
    Shelf(&unused, 0, 0, 20.0f); Stock(&unused, 0, FOOD, 0.0f);
    Assign(&office, 0, &assignments[0], &store, true, false);
    Assign(&office, 1, &assignments[1], &shop, false, true);
    Assign(&office, 2, &assignments[2], &corner, false, true, -1, FOOD);
    Assign(&office, 3, &assignments[3], &border, false, true);
    Assign(&office, 4, &assignments[4], &site, false, true);
    Assign(&office, 5, &assignments[5], &depot, true, true, COAL, COAL);
    Assign(&office, 6, &assignments[6], &works, false, true);
    Assign(&office, 7, &assignments[7], &unused, false, false);
    Add(&office); Add(&idle); Add(&train);

    Open(START);
    Days(START, START + 12, [&](long long ordinal, int part) {
        const long long day = ordinal - START;
        // The trailer of 2 is of no known type, then without the room it needs. Then 2 has no room
        // of its own. On the last day it has all the cargo, and the trailer no type again.
        pulled->a = day == 11 ? 2.0f : 0.0f; trailed->a = day == 11 ? 0.0f : 3.0f;
        At<void*>(&trucks[8], PF_V_TYPE) = day == 7 || day == 11 ? NULL : day == 8 ? &broken : &lorry;
        At<void*>(&trucks[2], PF_V_TYPE) = day == 9 ? &puller : &lorry;
        second->a = day == 10 ? 1.0f : 0.0f;
        bread->a = cloth->a = day == 2 && part < 2 ? 8.0f : 0.0f;
        SetVector(&office, PF_B_ASSIGNMENTS_BEGIN, office.assignments, day == 3 ? 0 : 8, 8);
        At<void*>(&assignments[1], PF_A_BUILDING) = day == 4 && part == 1 ? (void*)0x1234 : (void*)&shop;
        office.machines[4] = day == 5 && part == 1 ? (void*)0x1234 : (void*)&trucks[4];
    });
    const LaneDay* day = DayOf(&office, START + 1);
    Check("vehicles_out_are_those_not_standing_at_home", Is(day, OFFICE_OUT, 4, 7));
    Check("crumbs_are_no_cargo", Is(day, OFFICE_LADEN, 3, 4));
    Check("a_load_is_of_what_can_be_taken_of_that_good", Is(day, OFFICE_LOAD, 0.9, 2)); // 5 of 10, 3 of 7.5
    Check("a_vehicle_parked_with_cargo_is_seen", Is(day, OFFICE_PARKED_LADEN, 1, 7));
    Check("goods_gone_are_those_it_is_to_bring", Is(day, OFFICE_GONE, 2, 4) && Is(day, OFFICE_ANY_GONE, 1, 1));
    day = DayOf(&office, START + 2);
    Check("a_shortage_counts_for_as_long_as_it_lasts", Is(day, OFFICE_GONE, 1, 4) && Is(day, OFFICE_ANY_GONE, 0.5, 1));
    day = DayOf(&office, START + 3);
    Check("no_destinations_is_not_well_supplied", Missing(day, OFFICE_GONE) && Missing(day, OFFICE_ANY_GONE) &&
          Is(day, OFFICE_OUT, 4, 7));
    Check("a_wild_vehicle_costs_an_office_its_day", Missing(DayOf(&office, START + 5), OFFICE_OUT) &&
          Missing(DayOf(&office, START + 5), OFFICE_GONE) && Is(DayOf(&office, START + 6), OFFICE_OUT, 4, 7) &&
          Is(DayOf(&idle, START + 5), OFFICE_OUT, 0, 0));
    day = DayOf(&office, START + 4);
    Check("a_wild_assignment_costs_only_the_destinations", Missing(day, OFFICE_GONE) && Missing(day, OFFICE_ANY_GONE) &&
          Is(day, OFFICE_OUT, 4, 7) && Is(day, OFFICE_LADEN, 3, 4) && Is(day, OFFICE_LOAD, 0.9, 2) &&
          Is(day, OFFICE_PARKED_LADEN, 1, 7) && Is(DayOf(&office, START + 6), OFFICE_GONE, 2, 4));
    // What cannot be weighed still counts as a vehicle with cargo.
    day = DayOf(&office, START + 7);
    Check("a_trailer_of_no_type_has_an_unknown_load", Is(day, OFFICE_LOAD, 0.5, 1) && Is(day, OFFICE_LADEN, 3, 4));
    day = DayOf(&office, START + 11);
    Check("even_if_it_is_empty", Is(day, OFFICE_LOAD, 0.5, 1) && Is(day, OFFICE_LADEN, 3, 4));
    day = DayOf(&office, START + 8);
    Check("a_trailer_of_no_known_capacity_has_an_unknown_load", Is(day, OFFICE_LOAD, 0.5, 1) &&
          Is(day, OFFICE_LADEN, 3, 4));
    Check("a_tractor_without_room_is_no_unknown", Is(DayOf(&office, START + 9), OFFICE_LOAD, 1.1, 2)); // 3 of 5
    day = DayOf(&office, START + 10);
    Check("two_goods_at_once_are_not_one_load", Is(day, OFFICE_LOAD, 0.4, 1) && Is(day, OFFICE_LADEN, 3, 4));
    day = DayOf(&idle, START + 1);
    Check("an_office_without_vehicles_has_measured_zeros", Is(day, OFFICE_OUT, 0, 0) && Is(day, OFFICE_LADEN, 0, 0) &&
          Is(day, OFFICE_LOAD, 0, 0) && Is(day, OFFICE_PARKED_LADEN, 0, 0) && Missing(day, OFFICE_GONE));
    meat = 1.0f;
}

// The yard behind a store for vehicles, and who is parked in it.
struct YardBox { unsigned char bytes[0x60]; unsigned char entries[16][PF_Y_ENTRY_STRIDE]; };
void Park(House* office, YardBox* yard, int count, void* const* vehicles)
{
    memset(yard, 0, sizeof(*yard));
    for (int i = 0; i < count; ++i) At<void*>(yard->entries[i], PF_Y_ENTRY_VEHICLE) = vehicles[i];
    SetVector(yard, PF_Y_ENTRIES_BEGIN, yard->entries, count, PF_Y_ENTRY_STRIDE);
    Shelf(office, 0, 10, 150.0f);
    At<void*>(&office->records[0], PF_S_YARD) = yard;
    Shelf(office, 1, 4, 50.0f); Stock(office, 1, OIL, 9.0f); // its own fuel, which nobody brings and no yard is behind
}
void InitTrainType(TruckType* type, int cls, int kind, float capacity)
{
    InitTruckType(type, kind, capacity);
    At<int>(type, PF_VT_CLASS) = cls;
}
void Couple(Truck* engine, int count, Truck* first, Truck* second = NULL)
{
    Truck* const wagons[2] = { first, second };
    for (int i = 0; i < 2; ++i) if (wagons[i]) At<void*>(wagons[i], PF_V_PARENT) = i < count ? engine : NULL;
    for (int i = 0; i < 2; ++i) engine->trailers[i] = wagons[i];
    SetVector(engine, PF_V_TRAILERS_BEGIN, engine->trailers, count, 8);
}

// A train office: engines in its list, wagons in its yard or behind an engine.
void RailValues()
{
    static Type officeType, storeType, shopType;
    static House office, other, store, shop;
    static Assignment assignments[2];
    static TruckType engine, wagon, small, lorry;
    static Truck engines[7], wagons[13];
    static YardBox yard;
    NewTown("Rails");
    InitType(&officeType, "distribution_office_rail", PF_RAIL_DISTRIBUTION, 0, 0);
    InitType(&storeType, "storage_big", 5, 0, 0);
    InitType(&shopType, "shop", PF_SHOP, 0, 0);
    Place(&office, &officeType, 1.0f); Place(&other, &officeType, 2.0f);
    Place(&store, &storeType, 3.0f); Place(&shop, &shopType, 4.0f);
    Shelf(&store, 0, 0, 100.0f); Stock(&store, 0, FOOD, 50.0f);
    Shelf(&shop, 0, 0, 20.0f); Entry* bread = Stock(&shop, 0, FOOD, 0.0f);
    Assign(&office, 0, &assignments[0], &store, true, false);
    Assign(&office, 1, &assignments[1], &shop, false, true);
    InitTrainType(&engine, PF_VT_CLASS_LOCOMOTIVE, PF_VT_KIND_NONE, 0.0f);
    InitTrainType(&wagon, PF_VT_CLASS_WAGON, 0, 60.0f);
    InitTrainType(&small, PF_VT_CLASS_WAGON, 0, 40.0f);
    InitTrainType(&lorry, 1, 0, 10.0f);
    // 0 pulls 90 t in two wagons of 60, the second ordered for half of its room; 1 has 51 t in one of 60;
    // 2 is on its way with an empty one; 3 has two goods; 4 is at home and as empty as it always is there;
    // 5 is of another office; 6 is a wagon that is in the list as well.
    for (int i = 0; i < 7; ++i)
        Drive(&office, i, &engines[i], i == 6 ? &wagon : &engine, i == 5 ? &other : &office, i >= 4 ? &office : NULL);
    for (Truck& one : wagons)
    {
        memset(&one, 0, sizeof(one));
        At<void*>(&one, PF_V_TYPE) = &wagon;
    }
    Load(&wagons[0], FOOD, 60.0f, 1.0f); Entry* half = Load(&wagons[1], FOOD, 30.0f, 0.5f); Couple(&engines[0], 2, &wagons[0], &wagons[1]);
    Entry* most = Load(&wagons[2], FOOD, 51.0f); Couple(&engines[1], 1, &wagons[2]);
    Load(&wagons[3], FOOD, 0.0f); Couple(&engines[2], 1, &wagons[3]);
    Load(&wagons[4], FOOD, 10.0f); Load(&wagons[5], CLOTHES, 10.0f); Couple(&engines[3], 2, &wagons[4], &wagons[5]);
    // The yard: 6 has 7 t left, 7 crumbs, 8 nothing, 9 is behind an engine by now, 10 is a lorry with cargo,
    // 11 has 2 t of refuse left, and one place is empty.
    NameVehicle(&wagons[6], L"Boxcar 5");
    NameVehicle(&wagons[11], L"Hopper 17");
    Entry* left = Load(&wagons[6], CLOTHES, 7.0f, 0.0f);
    Load(&wagons[7], FOOD, 0.05f); Load(&wagons[8], FOOD, 0.0f);
    Load(&wagons[9], FOOD, 60.0f); At<void*>(&wagons[9], PF_V_PARENT) = &engines[2];
    Load(&wagons[10], FOOD, 5.0f); At<void*>(&wagons[10], PF_V_TYPE) = &lorry;
    Load(&wagons[11], WASTE, 2.0f);
    void* parked[7] = { &wagons[6], &wagons[7], &wagons[8], &wagons[9], &wagons[10], &wagons[11], NULL };
    Park(&office, &yard, 7, parked);
    Add(&office); Add(&other);
    enum { PLAIN = 1, UNDER, EMPTIED, NOBODY, WILD, AFTER, INVALID, STOCKED, UNEQUAL, LAST };
    Open(START);
    Days(START, START + LAST + 1, [&](long long ordinal, int part) {
        const long long day = ordinal - START;
        most->a = day == UNDER ? 50.9f : 51.0f;
        left->a = day == EMPTIED && part >= 2 ? 0.0f : 7.0f;
        SetVector(&yard, PF_Y_ENTRIES_BEGIN, yard.entries, day == NOBODY ? 0 : 7, PF_Y_ENTRY_STRIDE);
        if (day == WILD && part == 1) At<void*>(&yard, PF_Y_ENTRIES_BEGIN) = (void*)(yard.entries[0] + 3);
        assignments[0].bytes[PF_A_VALID] = day != INVALID;
        bread->a = day == STOCKED ? 5.0f : 0.0f;
        At<void*>(&wagons[1], PF_V_TYPE) = day == UNEQUAL ? &small : &wagon;
        half->a = 30.0f;
    });
    PanelStuckVehicle rows[3];
    Check("only_pooled_wagons_are_named", PanelFamilyCopyStuckVehicles(PANEL_FAMILY_RAIL_OFFICE, &office, rows, 3) == 2 &&
          StuckIs(rows[0], L"Boxcar 5", "clothes", 7.0) && StuckIs(rows[1], L"Hopper 17", "waste", 2.0));
    const LaneDay* day = DayOf(&office, START + PLAIN);
    Check("trains_out_are_engines_not_standing_at_home", Is(day, OFFICE_OUT, 4, 5) && Is(day, OFFICE_LADEN, 3, 4) &&
          Is(DayOf(&other, START + PLAIN), OFFICE_OUT, 0, 0));
    day = DayOf(&office, START + PLAIN);
    Check("a_train_is_as_full_as_all_of_its_wagons", Is(day, OFFICE_LOAD, 0.75 + 0.85, 2) &&
          Is(DayOf(&office, START + UNEQUAL), OFFICE_LOAD, 0.9 + 0.85, 2));
    day = DayOf(&office, START + PLAIN);
    Check("trains_run_full_part_loaded_or_empty", Is(day, OFFICE_FULL, 1, 3) && Is(day, OFFICE_PART, 1, 3) &&
          Is(DayOf(&office, START + UNDER), OFFICE_FULL, 0, 3) && Is(DayOf(&office, START + UNDER), OFFICE_PART, 2, 3));
    day = DayOf(&office, START + PLAIN);
    Check("cargo_is_found_in_the_wagons_of_the_yard", Is(day, OFFICE_PARKED_LADEN, 2, 4) &&
          Is(DayOf(&office, START + EMPTIED), OFFICE_PARKED_LADEN, 1.5, 4) &&
          Is(DayOf(&other, START + PLAIN), OFFICE_PARKED_LADEN, 0, 0));
    Check("a_yard_with_every_wagon_out_has_none_of_none", Is(DayOf(&office, START + NOBODY), OFFICE_PARKED_LADEN, 0, 0) &&
          Is(DayOf(&office, START + NOBODY), OFFICE_OUT, 4, 5));
    Check("a_wild_yard_costs_a_train_office_its_day", Missing(DayOf(&office, START + WILD), OFFICE_OUT) &&
          Missing(DayOf(&office, START + WILD), OFFICE_PARKED_LADEN) && Is(DayOf(&office, START + AFTER), OFFICE_PARKED_LADEN, 2, 4) &&
          Is(DayOf(&other, START + WILD), OFFICE_OUT, 0, 0));
    day = DayOf(&office, START + PLAIN);
    Check("goods_gone_at_the_end_of_a_railway", Is(day, OFFICE_GONE, 1, 1) && Is(day, OFFICE_ANY_GONE, 1, 1) &&
          Is(DayOf(&office, START + STOCKED), OFFICE_GONE, 0, 1) && Missing(DayOf(&office, START + INVALID), OFFICE_GONE) &&
          Is(DayOf(&office, START + INVALID), OFFICE_OUT, 4, 5));
}

// --- job tickets ---------------------------------------------------------------------------------

void Load(const char* epoch); // below: another load of the game
int CountRows(const char* folder, const char* family, const char* part); // below as well

struct Goods { int good; float amount; };
// Two offices' worth of the same: a road office with trucks of 10 t, or a train office whose engines
// pull two wagons of 5 t, each ordered for half of its room, and leave them in the yard.
struct Haulage
{
    bool trains;
    Type officeType, siloType, shopType, depotType;
    House office, spare, silo, shop, depot;
    TruckType engine, body, broken;
    Truck engines[3], wagons[3][2];
    YardBox yard;
    int time; // quarters of a workday since START

    void Build(const char* name, bool rails)
    {
        trains = rails;
        time = 0;
        NewTown(name);
        InitType(&officeType, rails ? "distribution_office_rail" : "distribution_office_small",
                 rails ? PF_RAIL_DISTRIBUTION : PF_DISTRIBUTION, 0, 0);
        InitType(&siloType, "silo_grain", 5, 0, 0);
        InitType(&shopType, "shop_grocerystore", PF_SHOP, 0, 0);
        InitType(&depotType, "storage_harbour", 5, 0, 0);
        Place(&office, &officeType, 1.0f); Place(&spare, &officeType, 2.0f);
        Place(&silo, &siloType, -300.0f); Place(&shop, &shopType, 4.0f); Place(&depot, &depotType, 5.0f);
        InitTrainType(&engine, PF_VT_CLASS_LOCOMOTIVE, PF_VT_KIND_NONE, 0.0f);
        InitTrainType(&body, rails ? PF_VT_CLASS_WAGON : 1, 0, rails ? 5.0f : 10.0f);
        InitTrainType(&broken, rails ? PF_VT_CLASS_WAGON : 1, 0, 0.0f);
        void* parked[6];
        for (int i = 0; i < 3; ++i)
        {
            Drive(&office, i, &engines[i], rails ? &engine : &body, &office, &office);
            for (int w = 0; w < 2; ++w)
            {
                memset(&wagons[i][w], 0, sizeof(Truck));
                At<void*>(&wagons[i][w], PF_V_TYPE) = &body;
                parked[i * 2 + w] = &wagons[i][w];
            }
            Fill(i, { FOOD, 0.0f });
        }
        if (rails) Park(&office, &yard, 6, parked);
        Add(&office); Add(&spare);
        Open(START);
        Run(4);
    }
    // One good, or two; in a train one in each wagon.
    void Fill(int i, Goods first, Goods second = { -1, 0.0f })
    {
        if (!trains)
        {
            SetVector(&engines[i], PF_V_CARGO_BEGIN, NULL, 0, 16);
            Load(&engines[i], first.good, first.amount);
            if (second.good >= 0) Load(&engines[i], second.good, second.amount);
            return;
        }
        for (int w = 0; w < 2; ++w)
        {
            SetVector(&wagons[i][w], PF_V_CARGO_BEGIN, NULL, 0, 16);
            if (second.good < 0) Load(&wagons[i][w], first.good, first.amount / 2, 0.5f);
            else Load(&wagons[i][w], w ? second.good : first.good, w ? second.amount : first.amount, 0.5f);
        }
    }
    void Stop(int i, int slot, House* building, bool load, bool unload)
    {
        engines[i].route[slot] = building;
        memset(engines[i].stops[slot], 0, PF_STOP_STRIDE);
        engines[i].stops[slot][PF_D_ACTIVE] = load;
        engines[i].stops[slot][PF_D_UNLOAD + PF_D_ACTIVE] = unload;
        SetVector(&engines[i], PF_V_ROUTE_BEGIN, engines[i].route, slot + 1, 8);
        SetVector(&engines[i], PF_V_STOPS_BEGIN, engines[i].stops, slot + 1, PF_STOP_STRIDE);
    }
    // As the game's dispatch leaves it: source, destination, and the office with neither half active.
    void Send(int i, House* from, House* to)
    {
        int slot = 0;
        if (from) Stop(i, slot++, from, true, false);
        Stop(i, slot++, to, false, true);
        Stop(i, slot, &office, false, false);
        At<void*>(&engines[i], PF_V_STANDS_IN) = NULL;
        if (trains) Couple(&engines[i], 2, &wagons[i][0], &wagons[i][1]);
    }
    void Home(int i)
    {
        At<void*>(&engines[i], PF_V_STANDS_IN) = &office;
        if (trains) Couple(&engines[i], 0, &wagons[i][0], &wagons[i][1]); // the wagons are gone on the same tick
    }
    long long Today() { return START + time / 4; }
    void Run(int ticks, double weight = 0.25)
    {
        for (; ticks > 0; --ticks, ++time) Tick(Today(), weight);
    }
    void Still(double weight) { Tick(Today(), weight); } // a look that belongs to no quarter
    // Ten quarters on the way, the last of them empty, or with `rest` still on board.
    void Trip(int i, House* from, House* to, int good, float amount, float rest = 0.0f)
    {
        Send(i, from, to); Fill(i, { good, 0.0f }); Run(2);
        Fill(i, { good, amount / 3 }); Run(1);
        Fill(i, { good, amount * 2 / 3 }); Run(1);
        Fill(i, { good, amount }); Run(3);
        Fill(i, { good, (amount + rest) / 2 }); Run(1);
        Fill(i, { good, rest }); Run(2);
        Home(i); Run(1);
    }
    void NextDay() { Run(4 - time % 4); Run(1); Pump(); }
};
Haulage g_haulage;
DoJobTicketSnapshot g_jobs;

const DoJobTicket* TicketOf(House* office, House* from, House* to, int good)
{
    if (!DoJobTicketsCopySnapshot(office, &g_jobs)) return NULL;
    for (int i = 0; i < g_jobs.ticketCount; ++i)
    {
        const DoJobTicket* ticket = &g_jobs.tickets[i];
        if (!strcmp(ticket->sourceName, (const char*)At<void*>(from, 0x318)) && ticket->sourceX == (int)(At<float>(from, 0x3A0) * 4) &&
            !strcmp(ticket->destName, (const char*)At<void*>(to, 0x318)) && ticket->destX == (int)(At<float>(to, 0x3A0) * 4) &&
            ticket->sourceZ == 28 && ticket->destZ == 28 && !strcmp(ticket->resourceName, kNames[good])) return ticket;
    }
    return NULL;
}
int Tickets(House* office) { return DoJobTicketsCopySnapshot(office, &g_jobs) ? g_jobs.ticketCount : -1; }
bool Says(const DoJobTicket* ticket, int trips, double tons, int full, int part, double load, double workdays)
{
    if (!ticket) { printf("  no ticket\n"); return false; }
    const bool same = ticket->tripsCount == trips && fabs(ticket->totalTons - tons) < 1e-4 && ticket->fullTrips == full &&
        ticket->partTrips == part && ticket->loadSamples == full + part && fabs(ticket->avgLoadRatio - load) < 1e-4 &&
        fabs(ticket->totalRoundTripWorkdays - workdays) < 1e-4;
    if (!same) printf("  %d trips %g t, %d full %d part, %g on average, %g workdays\n", ticket->tripsCount, ticket->totalTons,
                      ticket->fullTrips, ticket->partTrips, ticket->avgLoadRatio, ticket->totalRoundTripWorkdays);
    return same;
}
void CheckOf(const char* format, bool trains, bool ok)
{
    char name[128];
    sprintf_s(name, format, trains ? "train" : "truck");
    Check(name, ok);
}

void JobTrips(bool trains)
{
    Haulage& h = g_haulage;
    h.Build(trains ? "JobsRail" : "JobsRoad", trains);
    auto line = [&] { return TicketOf(&h.office, &h.silo, &h.shop, FOOD); };

    // From the office to the silo, to the shop and back. Until it is home there is nothing to tell.
    bool early = Tickets(&h.office) == 0;
    h.Send(0, &h.silo, &h.shop); h.Fill(0, { FOOD, 0.0f }); h.Run(2);
    h.Fill(0, { FOOD, 3.0f }); h.Run(1);
    h.Fill(0, { FOOD, 9.0f }); h.Run(3);
    h.Fill(0, { FOOD, 0.0f }); h.Run(1);
    early = early && Tickets(&h.office) == 0;
    h.Home(0); h.Run(1);
    const DoJobTicket* ticket = line();
    CheckOf("a_%s_trip_from_the_office_and_back_is_a_ticket", trains, early && Says(ticket, 1, 9.0, 1, 0, 0.9, 1.75) &&
            ticket->sourceCount == 1 && ticket->timedTrips == 1 && ticket->lastDeliveredOrdinal == h.Today() - (h.time % 4 ? 0 : 1) &&
            g_jobs.ticketCount == 1 && g_jobs.officeType == (trains ? 52 : 43) && Tickets(&h.spare) == 0);

    h.Trip(0, &h.silo, &h.shop, FOOD, 8.49f);
    h.Trip(1, &h.silo, &h.shop, FOOD, 8.5f);
    CheckOf("full_and_part_%s_trips_are_told_apart", trains, Says(line(), 3, 25.99, 2, 1, 25.99 / 30, 1.75 + 5.0));
    h.Trip(0, &h.silo, &h.shop, CLOTHES, 4.0f);
    h.Trip(0, &h.silo, &h.depot, FOOD, 4.0f);
    h.Trip(0, &h.depot, &h.shop, STEEL, 4.0f);
    CheckOf("each_destination_and_good_of_a_%s_has_its_own_ticket", trains, Tickets(&h.office) == 4 &&
            Says(TicketOf(&h.office, &h.silo, &h.shop, CLOTHES), 1, 4.0, 0, 1, 0.4, 2.5) &&
            Says(TicketOf(&h.office, &h.silo, &h.depot, FOOD), 1, 4.0, 0, 1, 0.4, 2.5) &&
            Says(TicketOf(&h.office, &h.depot, &h.shop, STEEL), 1, 4.0, 0, 1, 0.4, 2.5) && line()->tripsCount == 3);

    // The destination took 6 of 9 t. What it did not take was not delivered, however full it was sent.
    h.Trip(2, &h.silo, &h.shop, FOOD, 9.0f, 3.0f);
    h.Fill(2, { FOOD, 0.0f });
    CheckOf("only_what_a_%s_unloaded_was_delivered", trains, Says(line(), 4, 31.99, 3, 1, 34.99 / 40, 9.25));

    // From here on nothing may be counted.
    auto same = [&] { return Tickets(&h.office) == 4 && Says(line(), 4, 31.99, 3, 1, 34.99 / 40, 9.25); };
    h.Trip(0, &h.silo, &h.shop, FOOD, 9.0f, 9.0f);
    h.Fill(0, { FOOD, 0.0f });
    CheckOf("a_%s_that_comes_home_laden_delivered_nothing", trains, same());
    h.Trip(0, &h.silo, &h.shop, FOOD, 0.0f);
    CheckOf("a_%s_that_never_loaded_delivered_nothing", trains, same());

    // One tick in which it, or its office, or the whole game cannot be read, while it is loading.
    bool unread = true;
    for (int how = 0; how < 4; ++how)
    {
        h.Send(0, &h.silo, &h.shop); h.Fill(0, { FOOD, 0.0f }); h.Run(1);
        h.Fill(0, { FOOD, 3.0f }); h.Run(1);
        void*& cargo = At<void*>(trains ? &h.wagons[0][1] : &h.engines[0], PF_V_CARGO_BEGIN);
        void* const real = cargo;
        if (how == 0) cargo = (void*)((ULONG_PTR)real - 0x7000000000ULL);
        if (how == 1) g_actors[0].unreadable = 2;
        if (how == 2) g_settled = false;
        if (how == 3) h.office.bytes[PF_B_INACTIVE] = 1;
        h.Run(1);
        cargo = real; g_actors[0].unreadable = 0; g_settled = true; h.office.bytes[PF_B_INACTIVE] = 0;
        h.Run(1); // seen again before the rest is loaded
        h.Fill(0, { FOOD, 9.0f }); h.Run(2);
        h.Fill(0, { FOOD, 0.0f }); h.Run(1);
        h.Home(0); h.Run(1);
        if (!same()) { printf("  unread %d\n", how); unread = false; }
    }
    CheckOf("a_%s_not_seen_all_the_way_is_no_trip", trains, unread);

    // Both begin empty: what is on board when it leaves is not from the source, and on no ticket for that.
    h.Send(0, &h.silo, &h.shop); h.Fill(0, { FOOD, 0.0f }); h.Run(1); h.Fill(0, { FOOD, 5.0f }, { CLOTHES, 4.0f }); h.Run(2);
    h.Fill(0, { FOOD, 0.0f }); h.Run(1); h.Home(0); h.Run(1);
    bool pure = same();
    h.Send(0, &h.silo, &h.shop); h.Fill(0, { FOOD, 0.0f }); h.Run(1); h.Fill(0, { FOOD, 5.0f }); h.Run(2);
    h.Fill(0, { FOOD, 0.0f }); h.Run(1); h.Fill(0, { CLOTHES, 5.0f }); h.Run(1);
    h.Fill(0, { FOOD, 0.0f }); h.Run(1); h.Home(0); h.Run(1);
    CheckOf("a_%s_with_two_goods_is_on_no_ticket", trains, pure && same());
    At<int>(&h.body, PF_VT_KIND) = PF_S_KIND_REFUSE;
    h.Trip(0, &h.silo, &h.shop, WASTE, 8.0f);
    At<int>(&h.body, PF_VT_KIND) = 0;
    CheckOf("refuse_in_a_%s_is_on_no_ticket", trains, same());

    // Told on the way to unload somewhere else. That it has no stops any more says nothing.
    h.Send(0, &h.silo, &h.shop); h.Fill(0, { FOOD, 0.0f }); h.Run(1); h.Fill(0, { FOOD, 9.0f }); h.Run(1);
    h.Stop(0, 1, &h.depot, false, true); h.Fill(0, { FOOD, 0.0f }); h.Run(1); h.Home(0); h.Run(1);
    CheckOf("a_%s_sent_elsewhere_on_its_way_is_on_no_ticket", trains, same());

    // Told so while it is still full, or before it has loaded. When it unloads its stops are gone.
    auto finish = [&] {
        SetVector(&h.engines[0], PF_V_ROUTE_BEGIN, NULL, 0, 8); SetVector(&h.engines[0], PF_V_STOPS_BEGIN, NULL, 0, 1);
        h.Fill(0, { FOOD, 0.0f }); h.Run(1); h.Home(0); h.Run(1);
        return same() && Says(TicketOf(&h.office, &h.depot, &h.shop, STEEL), 1, 4.0, 0, 1, 0.4, 2.5) &&
               Says(TicketOf(&h.office, &h.silo, &h.depot, FOOD), 1, 4.0, 0, 1, 0.4, 2.5);
    };
    h.Send(0, &h.silo, &h.shop); h.Fill(0, { FOOD, 0.0f }); h.Run(1); h.Fill(0, { FOOD, 9.0f }); h.Run(1);
    h.Stop(0, 1, &h.depot, false, true); h.Stop(0, 2, &h.office, false, false); h.Run(3);
    CheckOf("a_%s_given_another_destination_is_on_no_ticket", trains, finish());
    bool source = true;
    for (int how = 0; how < 3; ++how) // seen empty with the new source, not seen so, and with some of the old on board
    {
        h.Send(0, &h.silo, &h.shop); h.Fill(0, { FOOD, 0.0f }); h.Run(1);
        if (how == 2) { h.Fill(0, { FOOD, 3.0f }); h.Run(1); }
        h.Stop(0, 0, &h.depot, true, false); h.Stop(0, 1, &h.shop, false, true); h.Stop(0, 2, &h.office, false, false);
        if (how == 0) h.Run(1);
        h.Fill(0, { FOOD, 9.0f }); h.Run(3);
        if (!finish()) { source = false; printf("  source %d\n", how); }
    }
    CheckOf("a_%s_given_another_source_is_on_no_ticket", trains, source);

    // Cargo it left the office with, from whoever it was, and stops that name no source.
    h.Send(0, &h.silo, &h.shop); h.Fill(0, { FOOD, 5.0f }); h.Run(3); h.Fill(0, { FOOD, 0.0f }); h.Run(1); h.Home(0); h.Run(1);
    bool leftover = same();
    h.Trip(0, NULL, &h.shop, FOOD, 5.0f);
    CheckOf("what_a_%s_brought_along_is_not_from_the_source", trains, leftover && same());

    // On the road when watching begins, as after a load.
    h.Send(0, &h.silo, &h.shop); h.Fill(0, { FOOD, 0.0f }); h.Run(1);
    DoJobTicketsInit(&g_testHost, true, &g_familyConfig);
    h.Run(1); h.Fill(0, { FOOD, 9.0f }); h.Run(1); h.Fill(0, { FOOD, 0.0f }); h.Run(1); h.Home(0); h.Run(1);
    CheckOf("a_%s_already_on_its_way_is_no_trip", trains, same());

    // A pause adds nothing; a tick of no known length costs the trip its time and nothing else.
    h.Send(0, &h.silo, &h.shop); h.Fill(0, { FOOD, 0.0f }); h.Run(1); h.Fill(0, { FOOD, 9.0f }); h.Run(1);
    for (int i = 0; i < 40; ++i) h.Still(0.0);
    g_actors[0].unreadable = 2; h.Still(0.0); g_actors[0].unreadable = 0;
    SetVector(&h.engines[0], PF_V_ROUTE_BEGIN, NULL, 0, 8); SetVector(&h.engines[0], PF_V_STOPS_BEGIN, NULL, 0, 1);
    h.Fill(0, { FOOD, 0.0f }); h.Run(1); h.Home(0); h.Run(1);
    CheckOf("a_pause_adds_no_time_to_a_%s_trip", trains, Says(line(), 5, 40.99, 4, 1, 43.99 / 50, 10.0));
    h.Send(0, &h.silo, &h.shop); h.Fill(0, { FOOD, 0.0f }); h.Run(1); h.Fill(0, { FOOD, 9.0f }); h.Still(NAN); h.Run(1);
    h.Fill(0, { FOOD, 0.0f }); h.Run(1); h.Home(0); h.Run(1);
    CheckOf("a_%s_trip_of_unknown_length_has_no_time", trains, Says(line(), 6, 49.99, 5, 1, 52.99 / 60, 10.0) && line()->timedTrips == 5);

    // Of a room that is not known nobody can say how full it was. It was driven all the same.
    At<void*>(trains ? &h.wagons[0][1] : &h.engines[0], PF_V_TYPE) = &h.broken;
    h.Trip(0, &h.depot, &h.silo, CLOTHES, 4.0f);
    At<void*>(trains ? &h.wagons[0][1] : &h.engines[0], PF_V_TYPE) = &h.body;
    CheckOf("a_%s_trip_of_unknown_room_has_no_load", trains, Says(TicketOf(&h.office, &h.depot, &h.silo, CLOTHES), 1, 4.0, 0, 0, -1.0, 2.5));
    CheckOf("a_sold_%s_takes_its_trip_with_it", trains, [&] {
        h.Send(1, &h.silo, &h.shop); h.Fill(1, { FOOD, 0.0f }); h.Run(1); h.Fill(1, { FOOD, 9.0f }); h.Run(1); h.Fill(1, { FOOD, 0.0f }); h.Run(1);
        void* const sold = h.office.machines[1];
        h.office.machines[1] = NULL; h.Run(1);
        h.office.machines[1] = sold; h.Home(1); h.Run(1); // another one at the same address
        return Says(line(), 6, 49.99, 5, 1, 52.99 / 60, 10.0);
    }());
}

// Three vehicles come home together, in source order A, B, A. The archive still
// contains the two separate source rows a v0.9.0 player has on disk.
void JobSources(bool trains)
{
    Haulage& h = g_haulage;
    const char* folder = trains ? "SourcesRail" : "SourcesRoad";
    h.Build(folder, trains);
    for (int i = 0; i < 3; ++i)
    {
        h.Send(i, i == 1 ? &h.depot : &h.silo, &h.shop);
        h.Fill(i, { FOOD, 0.0f });
    }
    h.Run(1);
    for (int i = 0; i < 3; ++i) h.Fill(i, { FOOD, i == 1 ? 4.0f : 9.0f });
    h.Run(1);
    for (int i = 0; i < 3; ++i) h.Fill(i, { FOOD, 0.0f });
    h.Run(1);
    const long long delivered = h.Today();
    for (int i = 0; i < 3; ++i) h.Home(i);
    h.Run(1);
    auto merged = [&] {
        const DoJobTicket* job = TicketOf(&h.office, &h.silo, &h.shop, FOOD);
        return g_jobs.ticketCount == 1 && Says(job, 3, 22, 2, 1, 22.0 / 30, 2.25) && job->sourceCount == 2 &&
               job->timedTrips == 3 && job->lastDeliveredOrdinal == delivered;
    };
    CheckOf("several_sources_make_one_%s_job", trains, merged());
    h.NextDay(); h.NextDay();
    const bool rows = CountRows(folder, "job_tickets", "silo_grain|shop_grocerystore") == 1 &&
                      CountRows(folder, "job_tickets", "storage_harbour|shop_grocerystore") == 1;
    Load("Sources2"); Open(h.Today());
    CheckOf("legacy_%s_source_rows_fold_on_reload", trains, rows && merged());
    h.Trip(0, &h.depot, &h.shop, FOOD, 5.0f);
    const DoJobTicket* next = TicketOf(&h.office, &h.depot, &h.shop, FOOD);
    CheckOf("revisiting_a_%s_source_changes_only_the_latest", trains, Says(next, 4, 27, 2, 2, 27.0 / 40, 4.75) &&
            next->sourceCount == 2 && next->lastDeliveredOrdinal > delivered);
}

// The same tickets after loads, copies and reused slots. What an office carried on a day is written
// when that day is over.
void JobHistory(bool trains)
{
    Haulage& h = g_haulage;
    char saved[32], copy[32], stranger[32];
    sprintf_s(saved, "JobSave%d", trains); sprintf_s(copy, "JobCopy%d", trains); sprintf_s(stranger, "JobOther%d", trains);
    strcpy_s(g_epoch, "J1");
    h.Build(saved, trains);
    auto food = [&] { return TicketOf(&h.office, &h.silo, &h.shop, FOOD); };
    auto cloth = [&] { return TicketOf(&h.office, &h.silo, &h.shop, CLOTHES); };
    auto reload = [&](const char* folder, const char* epoch) { strcpy_s(g_folder, folder); Load(epoch); Open(h.Today()); };

    // Two trips of one ticket, over on the last tick of a day and on the first of the next.
    h.Run(1);
    for (int i = 0; i < 2; ++i) { h.Send(i, &h.silo, &h.shop); h.Fill(i, { FOOD, 0.0f }); }
    h.Run(1);
    h.Fill(0, { FOOD, 9.0f }); h.Fill(1, { FOOD, 5.0f }); h.Run(1);
    h.Fill(0, { FOOD, 0.0f }); h.Fill(1, { FOOD, 0.0f }); h.Run(8);
    h.Home(0); h.Run(1);
    bool midnight = h.time == 16 && Says(food(), 1, 9.0, 1, 0, 0.9, 2.5);
    h.Home(1); h.Run(1);
    h.Trip(0, &h.silo, &h.depot, CLOTHES, 4.0f);
    h.NextDay(); h.NextDay();
    midnight = midnight && Says(food(), 2, 14.0, 1, 1, 0.7, 5.25) && CountRows(saved, "job_tickets", "\"tons:food\"") == 2;
    reload(saved, "J2");
    CheckOf("%s_tickets_come_back_with_the_save", trains, midnight && Tickets(&h.office) == 2 && Says(food(), 2, 14.0, 1, 1, 0.7, 5.25) &&
            Says(TicketOf(&h.office, &h.silo, &h.depot, CLOTHES), 1, 4.0, 0, 1, 0.4, 2.5) && food()->lastDeliveredOrdinal == START + 4);

    // Played on for two days with a trip, given up, and the older save played on without one.
    const int older = h.time;
    h.NextDay();
    h.Trip(0, &h.silo, &h.shop, FOOD, 9.0f);
    h.NextDay(); h.NextDay();
    bool branch = Says(food(), 3, 23.0, 2, 1, 23.0 / 30, 7.75);
    h.time = older;
    reload(saved, "J3");
    branch = branch && Says(food(), 2, 14.0, 1, 1, 0.7, 5.25);
    for (int i = 0; i < 7; ++i) h.NextDay();
    reload(saved, "J4");
    CheckOf("%s_trips_of_a_save_given_up_are_gone_for_good", trains, branch && Says(food(), 2, 14.0, 1, 1, 0.7, 5.25));

    // Saved under another name and played on there. The original does not hear of it.
    const int apartFrom = h.time;
    bool linked = DoJobTicketsAssociateSave(saved, copy, g_load);
    reload(copy, "J5");
    h.Trip(0, &h.silo, &h.shop, CLOTHES, 9.0f);
    h.NextDay();
    reload(copy, "J6");
    linked = linked && Says(food(), 2, 14.0, 1, 1, 0.7, 5.25) && Says(cloth(), 1, 9.0, 1, 0, 0.9, 2.5);
    h.time = apartFrom; // a save is always loaded on the day it was made
    reload(saved, "J7");
    CheckOf("a_copied_save_goes_its_own_way_with_its_%s_tickets", trains, linked && food() && !cloth());

    // Another republic, with the same buildings in the same places, is saved over the slot: once
    // while the tickets are on, and once while they are off.
    bool apart = true;
    for (int off = 0; off < 2; ++off)
    {
        char other[40], epoch[8];
        sprintf_s(other, "%s%d", stranger, off);
        reload(other, off ? "K3" : "K1");
        h.Trip(0, &h.depot, &h.shop, STEEL, 9.0f);
        h.NextDay();
        apart = apart && Tickets(&h.office) == 1 && !food();
        if (off) DoJobTicketsInit(&g_testHost, false, &g_familyConfig);
        apart = DoJobTicketsAssociateSave(other, off ? copy : saved, g_load) && apart && (!off || Tickets(&h.office) == -1);
        if (off) DoJobTicketsInit(&g_testHost, true, &g_familyConfig);
        sprintf_s(epoch, "K%d", off ? 4 : 2);
        reload(off ? copy : saved, epoch);
        const bool own = Tickets(&h.office) == 1 && Says(TicketOf(&h.office, &h.depot, &h.shop, STEEL), 1, 9.0, 1, 0, 0.9, 2.5) && !food();
        if (!own) printf("  off %d: %d tickets\n", off, Tickets(&h.office));
        apart = apart && own;
        if (!off) CheckOf("a_reused_slot_has_no_%s_tickets_of_the_republic_before", trains, apart);
    }
    CheckOf("nor_when_%s_tickets_were_off_meanwhile", trains, apart);

    // Told apart from what loads: nothing is said while nobody knows whose it is.
    g_settled = false; h.Still(0.0);
    DoJobTicketSummary list[4];
    const bool silent = Tickets(&h.office) == -1 && DoJobTicketsListActive(list, 4) == 0;
    g_settled = true; h.Still(0.0);
    const int listed = DoJobTicketsListActive(list, 4);
    CheckOf("only_%s_offices_with_tickets_are_listed", trains, silent && listed == 1 && list[0].officeBuilding == &h.office &&
            list[0].ticketCount == 1 && list[0].tripsCount == 1 && list[0].recentCount == 1 && list[0].fullTrips == 1 &&
            fabs(list[0].avgLoadRatio - 0.9) < 1e-4 && fabs(list[0].totalTons - 9.0) < 1e-4 && list[0].officeType == (trains ? 52 : 43));

    // Torn down on the first look after a load. The next office on the plot starts with nothing.
    const long long today = h.Today();
    h.office.bytes[PF_B_DEMOLISHED] = 1;
    reload(copy, "K5");
    bool gone = Tickets(&h.office) == -1 && !View(&h.office);
    static House rebuilt;
    rebuilt = h.office;
    rebuilt.bytes[PF_B_DEMOLISHED] = 0;
    SetVector(&rebuilt, PF_B_MACHINES_BEGIN, NULL, 0, 8);
    g_actors[0].house = &rebuilt;
    h.Run(8);
    gone = gone && Tickets(&rebuilt) == 0 && g_jobs.generation == 2 && View(&rebuilt) && g_view.generation == 2 && today <= h.Today();
    Pump();
    reload(copy, "K6");
    CheckOf("a_%s_office_torn_down_at_first_sight_leaves_no_tickets", trains, gone && Tickets(&rebuilt) == 0);
    strcpy_s(g_epoch, "E1");
}

// Which assignments and which buildings count, on one good that two shops have none of.
void OfficePairs()
{
    static Type officeType, storeType, shopType;
    static House office, store, spare, shop, corner, dump;
    static Assignment assignments[5];
    static Record bins[30];
    NewTown("Pairs");
    InitType(&officeType, "distribution_office_small", PF_DISTRIBUTION, 0, 0);
    InitType(&storeType, "storage_big", 5, 0, 0);
    InitType(&shopType, "shop", PF_SHOP, 0, 0);
    Place(&office, &officeType, 1.0f); Place(&store, &storeType, 2.0f); Place(&spare, &storeType, 3.0f);
    Place(&shop, &shopType, 4.0f); Place(&corner, &shopType, 5.0f); Place(&dump, &storeType, 6.0f);
    Shelf(&store, 0, 0, 100.0f); Stock(&store, 0, FOOD, 50.0f);
    Shelf(&spare, 0, 0, 100.0f); Stock(&spare, 0, FOOD, 50.0f);
    Shelf(&shop, 0, 0, 20.0f); Stock(&shop, 0, FOOD, 0.0f);
    Shelf(&corner, 0, 0, 20.0f); Stock(&corner, 0, FOOD, 0.0f);
    // As in containerstorage_big.ini. What a refuse bin holds is nobody's business here.
    for (int i = 0; i < 30; ++i) At<int>(&bins[i], PF_S_KIND) = PF_S_KIND_REFUSE;
    At<size_t>(&bins[7], 0) = 0x20; At<size_t>(&bins[7], 8) = 0x10;
    SetVector(&dump, PF_B_STORAGES, bins, 30, sizeof(Record));
    Assign(&office, 0, &assignments[0], &store, true, false, FOOD);
    Assign(&office, 1, &assignments[1], &shop, false, true, -1, FOOD);
    Assign(&office, 2, &assignments[2], &corner, false, true, -1, FOOD);
    Assign(&office, 3, &assignments[3], &spare, true, false, FOOD);
    Assign(&office, 4, &assignments[4], &dump, true, true);
    Add(&office);

    enum { PLAIN = 1, NO_SOURCE, NO_SHOP, BACK, COVERED, UNREAD, BINS, SOURCE_FIRST,
           SHOP_FIRST = SOURCE_FIRST + 5, OFF = SHOP_FIRST + 5, BACKWARDS, CROOKED, TOO_LONG, ABSENT, LAST };
    // Demolished, a site, nearly finished, being rebuilt, inactive.
    auto spoil = [](House* house, long long how) {
        house->bytes[PF_B_DEMOLISHED] = how == 0;
        At<float>(house, 0x604) = how == 1 ? 0.2f : how == 2 ? 0.9995f : 1.0f;
        At<void*>(house, PF_B_REBUILD_JOB) = how == 3 ? house : NULL;
        house->bytes[PF_B_INACTIVE] = how == 4;
    };
    Open(START);
    Days(START, START + LAST + 1, [&](long long ordinal, int) {
        const long long day = ordinal - START;
        assignments[0].bytes[PF_A_VALID] = day != NO_SOURCE && day != COVERED;
        assignments[1].bytes[PF_A_VALID] = day != NO_SHOP && day != UNREAD;
        assignments[3].bytes[PF_A_VALID] = day == COVERED;
        At<void*>(&assignments[1], PF_A_BUILDING) = day == UNREAD ? (void*)0x1234 : (void*)&shop;
        At<void*>(&assignments[1], PF_A_STATION) = day == UNREAD ? (void*)0x1234 : (void*)assignments[1].stations;
        SetVector(&office, PF_B_ASSIGNMENTS_BEGIN, office.assignments, day == BINS ? 5 : 4, 8);
        spoil(&store, day - SOURCE_FIRST);
        spoil(&shop, day - SHOP_FIRST);
        // The shop wants no food, and then the range that says so is no range.
        shop.allocations[0][0] = { &g_goods[FOOD], 0.0f, day >= OFF && day <= ABSENT ? 1.0f : 0.0f };
        const size_t first = (size_t)shop.allocations[0];
        At<size_t>(&shop.records[0], PF_S_ALLOCATIONS) = day == ABSENT ? 0 : first;
        At<size_t>(&shop.records[0], PF_S_ALLOCATIONS + 8) = day == ABSENT ? 0 : day == BACKWARDS ? first - 16
            : day == CROOKED ? first + 24 : day == TOO_LONG ? first + 65 * 16 : first + 16;
    });
    auto gone = [&](int day, int count) {
        const LaneDay* seen = DayOf(&office, START + day);
        return count ? Is(seen, OFFICE_GONE, count, count) && Is(seen, OFFICE_ANY_GONE, 1, 1)
                     : Missing(seen, OFFICE_GONE) && Missing(seen, OFFICE_ANY_GONE) && Is(seen, OFFICE_OUT, 0, 0);
    };
    Check("an_invalid_assignment_is_no_source", gone(PLAIN, 2) && gone(NO_SOURCE, 0));
    Check("an_invalid_assignment_is_no_destination", gone(NO_SHOP, 1));
    Check("an_assignment_counts_again_once_valid", gone(BACK, 2));
    Check("a_second_source_covers_for_an_invalid_one", gone(COVERED, 2));
    Check("nothing_is_read_through_an_invalid_assignment", gone(UNREAD, 1));
    Check("thirty_refuse_bins_are_no_obstacle", gone(BINS, 2));
    static const char* const states[5] = { "demolished", "unfinished", "nearly_finished", "rebuilt", "inactive" };
    for (int i = 0; i < 5; ++i)
    {
        char name[64];
        sprintf_s(name, "a_source_that_is_%s_offers_nothing", states[i]);
        Check(name, gone(SOURCE_FIRST + i, 0));
        sprintf_s(name, "a_destination_that_is_%s_lacks_nothing", states[i]);
        Check(name, gone(SHOP_FIRST + i, 1));
    }
    Check("a_good_switched_off_at_a_destination_is_not_gone", gone(OFF, 1));
    Check("a_corrupt_allocation_is_not_an_absent_one", gone(BACKWARDS, 0) && gone(CROOKED, 0) && gone(TOO_LONG, 0));
    Check("a_store_without_allocations_can_be_read", gone(ABSENT, 2) && gone(LAST, 2));
}

void Load(const char* epoch); // below: another load of the game

// Where a load counts as full, and whose load counts at all. All of them are out.
void LoadBands()
{
    static Type officeType;
    static House office;
    static TruckType lorry, refuse, broken;
    static Truck trucks[12];
    NewTown("Bands");
    InitType(&officeType, "distribution_office_small", PF_DISTRIBUTION, 0, 0);
    Place(&office, &officeType, 1.0f);
    InitTruckType(&lorry, 0, 10.0f); InitTruckType(&refuse, PF_S_KIND_REFUSE, 10.0f); InitTruckType(&broken, 0, 0.0f);
    // 0 is weighed; 1 is empty; 2 and 3 are for refuse, empty and not; 4 has two goods; 5 has no known
    // room and 6 no type, both empty; 7 pulls 8; 9 has a vehicle on it; 10 has crumbs; 11 is a visitor.
    for (int i = 0; i < 12; ++i)
        Drive(&office, i, &trucks[i], i == 2 || i == 3 ? &refuse : i == 5 ? &broken : i == 6 ? NULL : &lorry,
              i == 11 ? (House*)&officeType : &office, NULL);
    Entry* weighed = Load(&trucks[0], FOOD, 0.0f);
    Load(&trucks[1], FOOD, 0.0f); Load(&trucks[2], WASTE, 0.0f); Load(&trucks[3], WASTE, 10.0f);
    Load(&trucks[4], FOOD, 5.0f); Load(&trucks[4], CLOTHES, 5.0f);
    Load(&trucks[5], FOOD, 0.0f);
    Load(&trucks[7], FOOD, 10.0f); Entry* trailed = Load(&trucks[8], FOOD, 7.0f);
    trucks[7].trailers[0] = &trucks[8]; SetVector(&trucks[7], PF_V_TRAILERS_BEGIN, trucks[7].trailers, 1, 8);
    At<void*>(&trucks[8], PF_V_PARENT) = &trucks[7];
    static void* carried[1] = { &trucks[1] };
    SetVector(&trucks[9], PF_V_CARRIED_BEGIN, carried, 1, 8);
    Load(&trucks[10], FOOD, 0.05f);
    Load(&trucks[11], FOOD, 10.0f);
    Add(&office);
    enum { UNDER = 1, AT, BRIM, TRAILER, HALF_A_DAY, ROOMLESS, LAST };
    Open(START);
    Days(START, START + LAST + 1, [&](long long ordinal, int part) {
        const long long day = ordinal - START;
        weighed->a = day == UNDER ? 8.49f : day == BRIM ? 10.0f : day == HALF_A_DAY && part < 2 ? 4.0f : 8.5f;
        trailed->a = day == TRAILER ? 6.9f : day == ROOMLESS ? 0.0f : 7.0f; // 16.9 and 17 of 20 t
        At<void*>(&trucks[8], PF_V_TYPE) = day == ROOMLESS ? &broken : &lorry;
    });
    auto bands = [&](int day, double full, double part) {
        const LaneDay* seen = DayOf(&office, START + day);
        return Is(seen, OFFICE_FULL, full, 4) && Is(seen, OFFICE_PART, part, 4);
    };
    Check("eighty_five_percent_is_where_a_full_load_begins", bands(UNDER, 1, 1) && bands(AT, 2, 0) && bands(BRIM, 2, 0));
    Check("a_load_is_that_of_the_whole_consist", bands(TRAILER, 1, 1));
    Check("bands_are_shares_of_the_time", bands(HALF_A_DAY, 1.5, 0.5));
    // The truck is full, but of the empty trailer nobody knows what it could take.
    const LaneDay* half = DayOf(&office, START + ROOMLESS);
    Check("a_consist_of_partly_known_room_has_no_band", Is(half, OFFICE_FULL, 1, 3) && Is(half, OFFICE_PART, 0, 3) &&
          Is(half, OFFICE_LADEN, 4, 10));
    // Refuse, two goods, no known room, no type and a vehicle on board: in no band, and not empty.
    const LaneDay* day = DayOf(&office, START + AT);
    Check("what_cannot_be_told_has_no_band", bands(AT, 2, 0) && Is(day, OFFICE_OUT, 10, 10) &&
          Is(day, OFFICE_LADEN, 4, 10) && Is(day, OFFICE_LOAD, 1.7, 2));
}

void Skills(TruckType* type, Entry* skills, int first, int second = -1)
{
    InitTruckType(type, PF_VT_KIND_NONE, 0.0f);
    memset(skills, 0, 2 * sizeof(Entry));
    At<int>(&skills[0], 0) = first; At<int>(&skills[1], 0) = second;
    SetVector(type, PF_VT_SKILLS_BEGIN, skills, first < 0 ? 0 : second < 0 ? 1 : 2, PF_VT_SKILL_STRIDE);
}
void Board(Truck* bus, int people)
{
    static void* riders[64];
    for (int i = 0; i < 64; ++i) riders[i] = &g_workers[i];
    SetVector(bus, PF_V_PEOPLE_BEGIN, riders, people, 8);
}

void ConstructionValues()
{
    static Type officeType, railType, siteType;
    static House office, other, bare, site;
    static TruckType dumper, mixer, flatbed, coach, crane, digger, dozer, plough, refuse;
    static Entry skills[4][2];
    static Truck trucks[12], lone;
    NewTown("Builders");
    InitType(&officeType, "construction_office", PF_CONSTRUCTION, 0, 0);
    InitType(&railType, "rail_construction_office", 28, 0, 0);
    InitType(&siteType, "flat", 2, 0, 0);
    Place(&office, &officeType, 1.0f); Place(&other, &officeType, 2.0f); Place(&bare, &officeType, 3.0f);
    Place(&site, &siteType, 4.0f);
    InitTruckType(&dumper, 2, 10.0f); InitTruckType(&mixer, 8, 6.0f); InitTruckType(&flatbed, 1, 17.0f);
    InitTruckType(&coach, PF_S_KIND_PEOPLE, 40.5f); InitTruckType(&refuse, PF_S_KIND_REFUSE, 9.0f);
    Skills(&crane, skills[0], PF_SKILL_CRANE); Skills(&digger, skills[1], PF_SKILL_EXCAVATOR, 19);
    Skills(&dozer, skills[2], PF_SKILL_BULLDOZER); Skills(&plough, skills[3], 35);
    // 0 a dumper with a trailer; 1 a mixer, empty; 2 a dumper at home with cargo; 3 a bus out and 4 one
    // at home; 5 a crane on a site; 6 an excavator on the flatbed 7; 8 a bulldozer at home; 9 a snow
    // plough; 10 the trailer of 0; 11 a dumper of another office on a visit.
    TruckType* const types[12] = { &dumper, &mixer, &dumper, &coach, &coach, &crane, &digger, &flatbed, &dozer,
                                   &plough, &dumper, &dumper };
    for (int i = 0; i < 12; ++i)
        Drive(&office, i, &trucks[i], types[i], i == 11 ? &other : &office,
              i == 2 || i == 4 || i == 8 || i == 11 ? &office : i == 5 ? &site : NULL);
    Entry* gravel = Load(&trucks[0], COAL, 9.0f); Entry* more = Load(&trucks[10], COAL, 5.0f);
    trucks[0].trailers[0] = &trucks[10]; SetVector(&trucks[0], PF_V_TRAILERS_BEGIN, trucks[0].trailers, 1, 8);
    At<void*>(&trucks[10], PF_V_PARENT) = &trucks[0];
    Load(&trucks[1], COAL, 0.0f); Load(&trucks[2], COAL, 5.0f); Load(&trucks[11], COAL, 10.0f);
    static void* carried[1] = { &trucks[6] };
    SetVector(&trucks[7], PF_V_CARRIED_BEGIN, carried, 1, 8);
    At<void*>(&trucks[6], PF_V_CARRIER) = &trucks[7];
    Board(&trucks[4], 10);
    Drive(&other, 0, &lone, &refuse, &other, NULL); // all it has, and it does nothing here
    Load(&lone, WASTE, 9.0f);
    Add(&office); Add(&other); Add(&bare);
    enum { USUAL = 1, FILLED, UNLOADED, NO_BUS, WILD, CROWDED, BAD_SKILLS, NO_SEATS, LAST };
    Open(START);
    Days(START, START + LAST + 1, [&](long long ordinal, int part) {
        const long long day = ordinal - START;
        gravel->a = day == FILLED ? 10.0f : 9.0f; more->a = day == FILLED ? 7.0f : 5.0f;
        At<void*>(&trucks[7], PF_V_STANDS_IN) = day == UNLOADED ? &office : NULL; // back, and still loaded
        At<void*>(&trucks[3], PF_V_STANDS_IN) = day == NO_BUS ? &office : NULL;
        Board(&trucks[3], day == CROWDED ? 50 : 30);
        At<float>(&coach, PF_VT_CAPACITY) = day == NO_SEATS ? NAN : 40.5f;
        office.machines[1] = day == WILD && part == 1 ? (void*)0x1234 : (void*)&trucks[1];
        At<size_t>(&crane, PF_VT_SKILLS_END) = (size_t)skills[0] + (day == BAD_SKILLS && part == 1 ? 7 : PF_VT_SKILL_STRIDE);
    });
    const LaneDay* day = DayOf(&office, START + USUAL);
    Check("a_construction_office_counts_its_own_vehicles", Is(day, CONSTRUCTION_OUT, 7, 10));
    Check("haulers_are_what_has_room_for_material", Is(day, CONSTRUCTION_LADEN, 2, 3) && Is(day, CONSTRUCTION_LOAD, 0.7, 1));
    Check("haulers_run_full_part_loaded_or_empty", Is(day, CONSTRUCTION_FULL, 0, 2) && Is(day, CONSTRUCTION_PART, 1, 2) &&
          Is(DayOf(&office, START + FILLED), CONSTRUCTION_FULL, 1, 2) && Is(DayOf(&office, START + FILLED), CONSTRUCTION_PART, 0, 2));
    day = DayOf(&office, START + USUAL);
    Check("a_bus_is_as_full_as_its_seats_are_taken", Is(day, CONSTRUCTION_BUS_FILL, 30, 40) &&
          Is(DayOf(&office, START + CROWDED), CONSTRUCTION_BUS_FILL, 40, 40));
    day = DayOf(&office, START + USUAL);
    Check("mechanisms_are_told_by_their_skill", Is(day, CONSTRUCTION_MECHANISMS_OUT, 2, 3));
    day = DayOf(&office, START + UNLOADED);
    Check("a_mechanism_is_where_its_flatbed_is", Is(day, CONSTRUCTION_OUT, 5, 10) && Is(day, CONSTRUCTION_MECHANISMS_OUT, 1, 3) &&
          Is(day, CONSTRUCTION_LADEN, 1, 2));
    day = DayOf(&office, START + NO_BUS);
    Check("a_bus_of_unknown_seats_costs_only_itself", Is(DayOf(&office, START + NO_SEATS), CONSTRUCTION_BUS_FILL, 0, 0) &&
          Is(DayOf(&office, START + NO_SEATS), CONSTRUCTION_OUT, 7, 10));
    day = DayOf(&office, START + NO_BUS);
    Check("no_bus_out_is_no_share", Is(day, CONSTRUCTION_BUS_FILL, 0, 0) && Is(day, CONSTRUCTION_OUT, 6, 10));
    Check("a_wild_vehicle_costs_a_construction_office_its_day", Missing(DayOf(&office, START + WILD), CONSTRUCTION_OUT) &&
          Missing(DayOf(&office, START + WILD), CONSTRUCTION_MECHANISMS_OUT) &&
          Missing(DayOf(&office, START + BAD_SKILLS), CONSTRUCTION_MECHANISMS_OUT) &&
          Is(DayOf(&office, START + LAST), CONSTRUCTION_OUT, 7, 10) && Is(DayOf(&bare, START + WILD), CONSTRUCTION_OUT, 0, 0));
    day = DayOf(&other, START + USUAL);
    bool none = Is(day, CONSTRUCTION_OUT, 1, 1);
    for (int i = 0; i < 2; ++i, day = DayOf(&bare, START + USUAL))
        for (int metric = CONSTRUCTION_LADEN; metric < CONSTRUCTION_METRICS; ++metric) none = none && Is(day, metric, 0, 0);
    Check("what_an_office_has_not_is_nothing_of_nothing", none);
    Check("rail_and_demolition_offices_are_left_alone", PanelFamilyOfType(28) < 0 && PanelFamilyOfType(106) < 0);
}

// Four construction offices through a load: one torn down before anybody had met it, one not being
// run, one being rebuilt, and one that only stands there.
void ConstructionLife()
{
    static Type type;
    static TruckType dumper;
    static House offices[4], built;
    static Truck trucks[4];
    NewTown("Yards");
    InitType(&type, "construction_office_helicopter", PF_CONSTRUCTION, 0, 0);
    InitTruckType(&dumper, 2, 10.0f);
    for (int i = 0; i < 4; ++i)
    {
        Place(&offices[i], &type, 1.0f + i);
        Drive(&offices[i], 0, &trucks[i], &dumper, &offices[i], NULL);
        Load(&trucks[i], COAL, 2.0f + 2.0f * i);
        Add(&offices[i]);
    }
    strcpy_s(g_epoch, "Y1");
    Open(START);
    Days(START, START + 4);
    Tick(START + 5, 0.25);
    Pump();
    Load("Y2");
    offices[0].bytes[PF_B_DEMOLISHED] = 1;
    offices[1].bytes[PF_B_INACTIVE] = 1;
    At<void*>(&offices[2], PF_B_REBUILD_JOB) = &offices[2];
    Open(START + 6);
    Tick(START + 6, 0.25);
    Place(&built, &type, 1.0f);
    g_actors[0].house = &built;
    for (int i = 0; i < 31; ++i) Tick(START + 6, 0.01);
    offices[1].bytes[PF_B_INACTIVE] = 0;
    At<void*>(&offices[2], PF_B_REBUILD_JOB) = NULL;
    Tick(START + 6, 0.25);
    Days(START + 7, START + 8);
    Check("a_construction_office_torn_down_at_first_sight_leaves_nothing", View(&built) && g_view.logicalId == 1 &&
          g_view.generation == 2 && !DayOf(&built, START + 1) && Is(DayOf(&built, START + 7), CONSTRUCTION_OUT, 0, 0));
    bool kept = true;
    for (int i = 1; i < 4; ++i)
        kept = kept && View(&offices[i]) && g_view.logicalId == i + 1 && g_view.generation == 1 &&
               Is(DayOf(&offices[i], START + 1), CONSTRUCTION_LOAD, 0.2 + 0.2 * i, 1) &&
               Is(DayOf(&offices[i], START + 7), CONSTRUCTION_LOAD, 0.2 + 0.2 * i, 1) &&
               Missing(DayOf(&offices[i], START + 6), CONSTRUCTION_OUT);
    Check("construction_offices_that_are_not_run_keep_their_chart", kept);
}

// --- gaps, and who is who ------------------------------------------------------------------------

// --- container stands and technical services -----------------------------------------------------

// What a stand holds of each container, and what the lane makes of its changes.
void StandValues()
{
    static Type bigType, smallType;
    static House big, small, wild;
    NewTown("Stands");
    InitType(&bigType, "containerstand_big", PF_TRASH_STAND, 0, 0);
    InitType(&smallType, "containerstand_small", PF_TRASH_STAND, 0, 0);
    Place(&big, &bigType, 1.0f); Place(&small, &smallType, 2.0f); Place(&wild, &smallType, 3.0f);
    // Mixed waste in two sorts, then bio waste, then a container the player took down with 0.5 t left.
    Shelf(&big, 0, PF_S_KIND_REFUSE, 10.0f);
    Entry* mixed = Stock(&big, 0, WASTE, 0.0f); Stock(&big, 0, STEEL, 1.0f);
    Shelf(&big, 1, PF_S_KIND_REFUSE, 2.0f); Entry* bio = Stock(&big, 1, BIO, 0.0f);
    Shelf(&big, 2, PF_S_KIND_REFUSE, 0.0f); Stock(&big, 2, STEEL, 0.5f);
    Shelf(&big, 3, 0, 50.0f); Stock(&big, 3, FOOD, 40.0f); // no container
    Shelf(&small, 0, PF_S_KIND_REFUSE, 0.72f); Entry* bin = Stock(&small, 0, WASTE, 0.0f);
    Shelf(&wild, 0, PF_S_KIND_REFUSE, 0.72f); Entry* lost = Stock(&wild, 0, WASTE, 0.1f);
    Add(&big); Add(&small); Add(&wild);

    double held = 5.0, sorted = 0.0; // 5 t were there before anybody looked
    mixed->a = (float)held;
    Open(START);
    Days(START, START + 9, [&](long long ordinal, int part) {
        const long long day = ordinal - START;
        if (day == 1 || day == 2) { held += 0.25; sorted += 0.125; }
        if (day == 2 && part == 2) { held -= 2.25; sorted -= 0.125; } // emptied, and 0.0 net in the bio container
        if (day == 3 && part == 1) held += 0.5;  // one lot of waste goes in
        if (day == 3 && part == 3) held -= 0.5;  // and is fetched
        if (day == 4 && part == 1) { held += 0.5; sorted -= 0.25; } // both at once: 0.25 is all that shows
        if (day == 5) sorted = part < 2 ? 2.0 : 0.0;                 // bio full, the other not
        if (day == 6) { held = part == 3 ? 12.0 : 1.0; sorted = 2.0; } // everything full, one beyond its size
        if (day == 7) { held = 1.0; sorted = 0.0; }
        mixed->a = (float)held; bio->a = (float)sorted;
        bin->a = day == 1 ? (part == 0 ? 0.72f : 0.7199f) : day == 2 ? -0.001f : 0.36f;
        lost->resource = day == 3 && part == 1 ? (void*)0x1234 : (void*)&g_goods[WASTE];
    });
    const LaneDay* day = DayOf(&big, START + 1);
    Check("trash_generated_is_what_came_in_per_workday", Is(day, STAND_GENERATED, 1.5) && Is(day, STAND_COLLECTED, 0));
    Check("what_was_there_before_is_not_new", Missing(DayOf(&big, START), STAND_GENERATED) &&
          Missing(DayOf(&big, START), STAND_STORED));
    day = DayOf(&big, START + 2);
    Check("a_pickup_is_collected_and_not_negative_trash", Is(day, STAND_GENERATED, 1.125) && Is(day, STAND_COLLECTED, 2.0));
    day = DayOf(&big, START + 3);
    Check("trash_that_comes_and_goes_counts_both_ways", Is(day, STAND_GENERATED, 0.5) && Is(day, STAND_COLLECTED, 0.5));
    day = DayOf(&big, START + 4);
    Check("within_one_tick_only_the_difference_shows", Is(day, STAND_GENERATED, 0.25) && Is(day, STAND_COLLECTED, 0));
    // 5 + 1 + 0.5 t, and then a quarter day each at 0.375, 0.75, 1.125 and 1.5 t more. Room for 12.
    Check("every_container_counts_and_nothing_else", Is(DayOf(&big, START + 1), STAND_STORED, 7.4375, 12));
    day = DayOf(&big, START + 5);
    Check("one_full_container_is_not_a_full_stand", Is(day, STAND_FULL, 0, 1) && Is(day, STAND_SOME_FULL, 0.5, 1));
    day = DayOf(&big, START + 6);
    Check("a_stand_is_full_when_every_container_is", Is(day, STAND_FULL, 0.25, 1) && Is(day, STAND_SOME_FULL, 1, 1));
    day = DayOf(&small, START + 1);
    Check("full_is_full_to_the_last_kilogram", Is(day, STAND_FULL, 0.25, 1) && Missing(day, STAND_SOME_FULL) &&
          Is(DayOf(&small, START + 2), STAND_STORED, 0, 0.72));
    Check("a_wild_container_costs_a_stand_its_day", Missing(DayOf(&wild, START + 3), STAND_STORED) &&
          Is(DayOf(&wild, START + 4), STAND_GENERATED, 0) && Is(DayOf(&small, START + 4), STAND_GENERATED, 0));

    // A short day: 0.3 t in 0.4 of a workday is 0.75 t a workday.
    held = 1.0; mixed->a = (float)held;
    for (int part = 0; part < 4; ++part)
    {
        held += part == 1 ? 0.25 : part == 2 ? 0.05 : 0.0; mixed->a = (float)held;
        Tick(START + 10, 0.1);
    }
    Days(START + 11, START + 11);
    Check("a_rate_is_per_workday_whatever_the_day", Is(DayOf(&big, START + 10), STAND_GENERATED, 0.75));
}

// Where counting starts again: nothing that came unseen may show up as one day's trash.
void StandGaps()
{
    static Type type, otherType;
    static House stand;
    NewTown("StandGaps");
    InitType(&type, "bigcontainerstand", PF_TRASH_STAND, 0, 0);
    InitType(&otherType, "bigcontainerstand_big", PF_TRASH_STAND, 0, 0);
    Place(&stand, &type, 1.0f);
    Shelf(&stand, 0, PF_S_KIND_REFUSE, 52.0f); Entry* trash = Stock(&stand, 0, WASTE, 20.0f);
    Actor* actor = Add(&stand);
    enum { UNREAD = 2, UNMET = 5, UNMEASURED = 8, UNSETTLED = 11, REBUILT = 14, PAUSED = 17, MIDNIGHT = 19, LAST = 22 };
    double held = 20.0;
    Open(START);
    for (long long ordinal = START; ordinal <= START + LAST; ++ordinal)
        for (int part = 0; part < 4; ++part)
        {
            const long long day = ordinal - START;
            held += 0.125;
            if (day == PAUSED && part == 1)
            {
                // The game stands still. What the last tick left behind shows now, and one look fails.
                trash->a = (float)held; Tick(ordinal, 0.0);
                actor->unreadable = 1; Tick(ordinal, 0.0);
                actor->unreadable = 3; Tick(ordinal, 0.0);
                actor->unreadable = 0;
            }
            if (day == MIDNIGHT && !part) { actor->unreadable = 1; Tick(ordinal, 0.0); actor->unreadable = 0; }
            // 9 t arrive on the last tick of a day, and nobody can say so.
            const bool missed = part == 3 && (day == UNREAD || day == UNMET || day == UNMEASURED || day == UNSETTLED);
            if (missed) held += 9.0;
            actor->unreadable = missed && day == UNREAD ? 2 : missed && day == UNMET ? 3 : 0;
            g_settled = !(missed && day == UNSETTLED);
            stand.bytes[PF_B_REBUILD_JOB] = day == REBUILT && part == 3;
            if (day == REBUILT && part == 3) held += 9.0;
            trash->a = (float)held;
            Tick(ordinal, missed && day == UNMEASURED ? NAN : 0.25);
        }
    g_settled = true;
    auto fresh = [&](int day) { return Is(DayOf(&stand, START + day), STAND_GENERATED, 0.5); };
    auto unknown = [&](int day) // no trash, but the rest of that day
    { const LaneDay* seen = DayOf(&stand, START + day); return Missing(seen, STAND_GENERATED) &&
             Missing(seen, STAND_COLLECTED) && seen->values[STAND_STORED].quantity > 0.0f; };
    Check("counting_starts_over_after_an_unread_tick", unknown(UNREAD + 1) && fresh(UNREAD + 2) &&
          Missing(DayOf(&stand, START + UNREAD), STAND_STORED));
    Check("counting_starts_over_when_it_was_not_met", unknown(UNMET + 1) && fresh(UNMET + 2));
    Check("counting_starts_where_an_unmeasured_tick_ended", fresh(UNMEASURED + 1) && fresh(UNMEASURED + 2));
    Check("counting_starts_over_after_an_unsettled_context", unknown(UNSETTLED + 1) && fresh(UNSETTLED + 2));
    Check("counting_starts_over_after_a_rebuild", unknown(REBUILT + 1) && fresh(REBUILT + 2));
    Check("a_pause_neither_loses_nor_adds_trash", fresh(PAUSED) && fresh(PAUSED + 1) && fresh(MIDNIGHT) && fresh(1));

    // Torn down at midnight. What is put up in its place, at its address, holds 40 t from the start.
    stand.bytes[PF_B_DEMOLISHED] = 1;
    Tick(START + LAST + 1, 0.0);
    const bool gone = !View(&stand);
    stand.bytes[PF_B_DEMOLISHED] = 0;
    At<void*>(&stand, 0x318) = &otherType;
    trash->a = 40.0f;
    Days(START + LAST + 1, START + LAST + 3);
    Check("a_new_stand_starts_with_what_it_holds", gone && View(&stand) && g_view.history.dayCount == 2 &&
          Missing(DayOf(&stand, START + LAST + 1), STAND_GENERATED) && Is(DayOf(&stand, START + LAST + 2), STAND_GENERATED, 0));
}

// Time that did not pass, and time that hardly did.
void StandWalks()
{
    static Type type;
    static House stand;
    const long long days = 3;
    auto town = [&](const char* name) // 20 t for some days
    {
        NewTown(name);
        InitType(&type, "bigcontainerstand", PF_TRASH_STAND, 0, 0);
        Place(&stand, &type, 1.0f);
        Shelf(&stand, 0, PF_S_KIND_REFUSE, 52.0f);
        Entry* trash = Stock(&stand, 0, WASTE, 20.0f);
        Add(&stand);
        Open(START);
        Days(START, START + days - 1);
        return trash;
    };
    Entry* trash = town("PausedWalks");
    trash->a = 16.0f; Tick(START + days, 0.125);
    trash->a = 22.0f; Tick(START + days, 0.375);
    g_actorCount = 0; // the game stands still, and its list is empty every time somebody looks
    for (int i = 0; i < 30; ++i) Tick(START + days, 0.0);
    Add(&stand);
    trash->a = 23.0f; Tick(START + days, 0.5);
    Tick(START + days + 1, 0.0);
    const LaneDay* day = DayOf(&stand, START + days);
    Check("nothing_goes_stale_in_a_pause", View(&stand) && g_view.logicalId == 1 && g_view.generation == 1 &&
          DayOf(&stand, START + 1) && Is(day, STAND_GENERATED, 7) && Is(day, STAND_COLLECTED, 4) &&
          Is(day, STAND_STORED, 21.75, 52));
    // Time that does pass still takes it off the list, and a demolition does so at once, paused or not.
    g_actorCount = 0;
    for (int i = 0; i < 30; ++i) Tick(START + days + 1, 0.001);
    bool left = !View(&stand);
    trash = town("PausedDemolition");
    stand.bytes[PF_B_DEMOLISHED] = 1;
    Tick(START + days, 0.0);
    left = left && !View(&stand);
    stand.bytes[PF_B_DEMOLISHED] = 0;
    Check("what_is_gone_still_leaves", left);

    // The last tick of a day cannot be read. The first of the next is next to nothing long.
    trash = town("TinyTick");
    for (int part = 0; part < 4; ++part)
    {
        g_actors[0].unreadable = part == 3 ? 2 : 0;
        Tick(START + days, 0.25);
    }
    g_actors[0].unreadable = 0;
    trash->a = 51.0f; Tick(START + days + 1, 1e-7);
    trash->a = 52.0f; Tick(START + days + 1, 0.75);
    Tick(START + days + 2, 0.0);
    day = DayOf(&stand, START + days + 1);
    Check("a_tick_without_a_level_before_it_counts_however_short", Missing(day, STAND_GENERATED) &&
          Missing(day, STAND_COLLECTED) && Is(day, STAND_STORED, 52, 52));
}

void TechnicalValues()
{
    static Type type;
    static House office, idle, ploughs, dump;
    static TruckType refuse, sewer, water, plough, gritter, tractor;
    static Truck trucks[12], trailer, loose, clearing;
    NewTown("Technical");
    InitType(&type, "technical_services", PF_TECHNICAL, 0, 0);
    Place(&office, &type, 1.0f); Place(&idle, &type, 2.0f); Place(&ploughs, &type, 3.0f); Place(&dump, &type, 4.0f);
    InitTruckType(&refuse, PF_S_KIND_REFUSE, 8.0f); InitTruckType(&sewer, PF_S_KIND_SEWAGE, 10.0f);
    InitTruckType(&water, PF_S_KIND_WATER, 10.0f); InitTruckType(&plough, PF_VT_KIND_NONE, 1.0f);
    InitTruckType(&gritter, 2, 5.0f); InitTruckType(&tractor, PF_VT_KIND_NONE, 1.0f);
    // On the road: 0 with four sorts of waste of 50 kg each, 1 a sewage truck with nothing, 2 water, 3 a
    // plough, 4 one with gravel. At the dump: 5 with crumbs. At home: 6 full of waste, 7 with crumbs, 8 with
    // water, 9 a tractor whose trailer has sewage, 10 an empty sewage truck. 11 is of another office.
    TruckType* const types[12] = { &refuse, &sewer, &water, &plough, &gritter, &refuse, &refuse, &refuse, &water,
                                   &tractor, &sewer, &refuse };
    for (int i = 0; i < 12; ++i)
        Drive(&office, i, &trucks[i], types[i], i == 11 ? &idle : &office, i < 5 ? NULL : i == 5 ? &dump : &office);
    Load(&trucks[0], WASTE, 0.05f); Load(&trucks[0], STEEL, 0.05f); Load(&trucks[0], BIO, 0.05f); Load(&trucks[0], FOOD, 0.05f);
    Load(&trucks[1], SEWAGE, 0.0f); Load(&trucks[2], WATER, 6.0f); Load(&trucks[4], COAL, 3.0f);
    Load(&trucks[5], WASTE, 0.05f); Entry* stuck = Load(&trucks[6], WASTE, 7.0f); Load(&trucks[7], BIO, 0.09f);
    NameVehicle(&trucks[6], L"Dump truck");
    NameVehicle(&trucks[9], L"Sewer tractor");
    Load(&trucks[8], WATER, 9.0f); Load(&trucks[10], SEWAGE, 0.0f); Load(&trucks[11], WASTE, 8.0f);
    Drive(&office, 12, &trailer, &sewer, &office, &office); // the list holds trailers too
    At<void*>(&trailer, PF_V_PARENT) = &trucks[9];
    Load(&trailer, SEWAGE, 3.0f);
    trucks[9].trailers[0] = &trailer; SetVector(&trucks[9], PF_V_TRAILERS_BEGIN, trucks[9].trailers, 1, 8);
    Drive(&ploughs, 0, &loose, &plough, &ploughs, NULL); Drive(&ploughs, 1, &clearing, &plough, &ploughs, &ploughs);
    Add(&office); Add(&idle); Add(&ploughs);
    Open(START);
    Days(START, START + 4, [&](long long ordinal, int part) {
        const long long day = ordinal - START;
        stuck->a = day == 2 && part > 0 ? 0.0f : 7.0f; // its dump has room again after the first tick
        office.machines[1] = day == 3 && part == 1 ? (void*)0x1234 : (void*)&trucks[1];
    });
    const LaneDay* day = DayOf(&office, START + 1);
    PanelStuckVehicle rows[3];
    Check("technical_names_waste_and_sewage_not_water", PanelFamilyCopyStuckVehicles(PANEL_FAMILY_TECHNICAL, &office, rows, 3) == 2 &&
          StuckIs(rows[0], L"Dump truck", "waste", 7.0) && StuckIs(rows[1], L"Sewer tractor", "usagewater", 3.0));
    Check("technical_vehicles_out_of_all_it_has", Is(day, TECH_OUT, 6, 11));
    Check("a_mixed_load_is_weighed_as_one", Is(day, TECH_LADEN, 2, 4)); // of 0, 1, 2 and 5
    Check("stuck_trucks_hold_sewage_or_waste", Is(day, TECH_PARKED_LADEN, 2, 7)); // 6 and 9 of 0, 1, 5, 6, 7, 9 and 10
    Check("a_truck_is_stuck_for_as_long_as_it_stands_there", Is(DayOf(&office, START + 2), TECH_PARKED_LADEN, 1.25, 7));
    Check("a_wild_truck_costs_the_office_its_day", Missing(DayOf(&office, START + 3), TECH_OUT) &&
          Is(DayOf(&office, START + 2), TECH_OUT, 6, 11) && Is(DayOf(&idle, START + 3), TECH_OUT, 0, 0));
    day = DayOf(&ploughs, START + 1);
    Check("ploughs_carry_nothing_and_break_nothing", Is(day, TECH_OUT, 1, 2) && Is(day, TECH_LADEN, 0, 0) &&
          Is(day, TECH_PARKED_LADEN, 0, 0));
}

void Gaps()
{
    static Type shopType, fieldType;
    static House shop, other, rebuilt;
    static House* const both[2] = { &shop, &other };
    NewTown("Gaps");
    InitType(&shopType, "shop_lipa", PF_SHOP, 15, 0);
    InitType(&fieldType, "field_big", PF_FIELD, 1, 0);
    for (int i = 0; i < 2; ++i) { Place(both[i], &shopType, 1.0f + i); Staff(both[i], 3, 0); Visitors(both[i], 5, 10); }
    Actor* actor = Add(&shop);
    Add(&other);
    Open(START);
    Days(START, START + 20, [&](long long ordinal, int part) {
        const long long day = ordinal - START;
        actor->unreadable = part == 1 ? (day == 2 ? 1 : day == 3 ? 2 : 0) : 0;
        At<void*>(&shop, PF_B_REBUILD_JOB) = day == 5 && part == 1 ? &shop : NULL;
        shop.bytes[PF_B_INACTIVE] = day == 7 && part == 1;
        At<float>(&shop, PF_B_SERVICE_PLACES) = day == 9 && part == 1 ? NAN : 10.0f;
        SetVector(&shop, 0xBC0, day == 11 && part == 1 ? (void*)1 : shop.people, 3, 8);
        // Pauses in which it cannot be read, and in which it is not there.
        if (day == 13 && part == 1) { actor->unreadable = 1; Tick(ordinal, 0.0); actor->unreadable = 0; }
    });
    bool gaps = true, kept = true;
    static const int spoiled[] = { 2, 3, 5, 7, 9, 11 };
    for (int i = 0; i < 6; ++i)
        gaps = gaps && Missing(DayOf(&shop, START + spoiled[i]), SERVICE_SERVED) &&
               (spoiled[i] == 2 || Is(DayOf(&shop, START + spoiled[i] + 1), SERVICE_SERVED, 5, 10));
    Check("a_tick_that_could_not_be_read_spoils_that_day_only", gaps);
    Check("a_pause_spoils_nothing", Is(DayOf(&shop, START + 13), SERVICE_SERVED, 5, 10));
    for (int day = 1; day <= 19; ++day) kept = kept && Is(DayOf(&other, START + day), SERVICE_SERVED, 5, 10);
    Check("a_gap_is_nobody_elses", kept);

    // A hole in the game's list: which building it was is not known, so it is whoever was not met.
    Tick(START + 21, 0.25);
    {
        LaneDispatchContext context = {};
        context.loadState = g_load; context.contextSettled = 1; context.elapsedWeight = 0.25;
        context.year = (int)((START + 21) / 365); context.day = (int)((START + 21) % 365);
        strcpy_s(context.folder, sizeof(context.folder), g_folder); strcpy_s(context.epoch, sizeof(context.epoch), g_epoch);
        PanelFamiliesBeginDispatch(&context);
        PanelFamiliesObserve(&other, &shopType, PF_SHOP, NULL);
        PanelFamiliesRecordUnread(NULL, -1);
        PanelFamiliesEndDispatch();
    }
    Days(START + 22, START + 23);
    Check("a_building_that_was_not_met_has_a_gap", Missing(DayOf(&shop, START + 21), SERVICE_SERVED) &&
          Is(DayOf(&shop, START + 22), SERVICE_SERVED, 5, 10));

    // Something older is demolished and the list closes up: everybody has another number now.
    const int id = View(&other) ? g_view.logicalId : 0, days = g_view.history.dayCount;
    shop.bytes[PF_B_DEMOLISHED] = 1;
    Tick(START + 24, 0.25);
    const bool gone = !View(&shop);
    g_actorCount = 0;
    Add(&other);
    Days(START + 24, START + 25);
    Check("another_place_in_the_list_is_the_same_building", id > 0 && View(&other) && g_view.logicalId == id &&
          g_view.generation == 1 && g_view.history.dayCount > days);

    // A new one on the same plot, at another address, has an empty chart.
    Place(&rebuilt, &shopType, 1.0f);
    Staff(&rebuilt, 1, 0); Visitors(&rebuilt, 1, 1);
    Add(&rebuilt);
    Days(START + 26, START + 28);
    Check("a_new_building_on_the_plot_starts_empty", gone && View(&rebuilt) && g_view.generation == 2 &&
          g_view.history.dayCount == 2 && Is(DayOf(&rebuilt, START + 27), SERVICE_SERVED, 1, 1));

    // And an address that now belongs to something else.
    At<void*>(&rebuilt, 0x318) = &fieldType;
    Tick(START + 29, 0.25);
    At<void*>(&rebuilt, 0x318) = &shopType;
    Check("another_type_at_the_address_is_another_building", !View(&rebuilt));

    // A day skipped by the calendar, and a length that is no number.
    Days(START + 31, START + 32);
    Tick(START + 33, 0.25); Tick(START + 33, NAN); Tick(START + 33, 0.25);
    Days(START + 34, START + 35);
    Check("skipped_and_unmeasured_time_is_a_gap", Missing(DayOf(&other, START + 31), SERVICE_SERVED) &&
          Is(DayOf(&other, START + 32), SERVICE_SERVED, 5, 10) &&
          Missing(DayOf(&other, START + 33), SERVICE_SERVED) && Is(DayOf(&other, START + 34), SERVICE_SERVED, 5, 10));

    // Unreadable for ten days, first as a known type and then as nothing known: not demolished.
    const int before = View(&other) ? g_view.logicalId : 0;
    Actor* lost = &g_actors[0];
    Days(START + 36, START + 45, [&](long long ordinal, int) { lost->unreadable = ordinal < START + 41 ? 2 : 1; });
    lost->unreadable = 0;
    Days(START + 46, START + 47);
    Check("unreadable_for_long_is_still_the_same_building", g_actors[0].house == &other && before &&
          View(&other) && g_view.logicalId == before && g_view.generation == 1 &&
          Missing(DayOf(&other, START + 40), SERVICE_SERVED) &&
          Is(DayOf(&other, START + 46), SERVICE_SERVED, 5, 10));
}

void OverCap()
{
    static Type type;
    static House houses[260];
    NewTown("Crowd");
    InitType(&type, "kino", PF_KINO, 5, 0);
    for (int i = 0; i < 260; ++i)
    {
        Place(&houses[i], &type, 10.0f + i);
        Staff(&houses[i], 5, 0); Visitors(&houses[i], i % 50, 50);
        Add(&houses[i]);
    }
    Open(START);
    Days(START, START + 2);
    int tracked = 0, right = 0;
    for (int i = 0; i < 260; ++i)
        if (View(&houses[i])) { ++tracked; right += Is(DayOf(&houses[i], START + 1), SERVICE_SERVED, i % 50, 50); }
    Check("past_the_cap_only_the_extra_ones_go_without", tracked == 256 && right == 256 && !View(&houses[259]));
}

// --- files -------------------------------------------------------------------------------------

// Rows on disk, or those that hold `part`.
int CountRows(const char* folder, const char* family, const char* part = "")
{
    char pattern[MAX_PATH], path[MAX_PATH];
    int rows = 0;
    sprintf_s(pattern, "%s\\stats\\%s\\%s\\*.jsonl", g_testHost.baseDir, folder, family);
    WIN32_FIND_DATAA found;
    HANDLE search = FindFirstFileA(pattern, &found);
    if (search == INVALID_HANDLE_VALUE) return 0;
    do
    {
        sprintf_s(path, "%s\\stats\\%s\\%s\\%s", g_testHost.baseDir, folder, family, found.cFileName);
        FILE* file = NULL;
        if (fopen_s(&file, path, "rb") || !file) continue;
        static char line[8192];
        while (fgets(line, sizeof(line), file)) rows += strstr(line, part) != NULL;
        fclose(file);
    } while (FindNextFileA(search, &found));
    FindClose(search);
    return rows;
}

void Reload()
{
    static Type shopType, farmType, plantType;
    static Recipe recipe;
    static House shop, farm, plant;
    static PanelTransactions made;
    static const int electric[] = { ELECTRIC }, coals[] = { COAL };
    NewTown("Saved");
    InitType(&shopType, "shop_prior", PF_SHOP, 45, 0);
    InitType(&farmType, "farm_small", PF_FARM, 0, 0);
    InitType(&plantType, "powerplant_coal_v2", PF_POWER_PLANT, 20, 0);
    SetRecipe(&plantType, &recipe, 1, electric, 1, coals);
    Place(&shop, &shopType, 1.0f); Place(&farm, &farmType, 2.0f); Place(&plant, &plantType, 3.0f);
    Shelf(&shop, 0, 0, 20.0f); Entry* food = Stock(&shop, 0, FOOD, 1.0f);
    Staff(&shop, 9, 0); Visitors(&shop, 5, 10);
    Shelf(&farm, 0, 0, 170.0f); Entry* crops = Stock(&farm, 0, PLANTS, 0.0f);
    Staff(&plant, 10, 0); Shelf(&plant, 0, 4, 100.0f); Stock(&plant, 0, COAL, 50.0f);
    SetTransactions(&made, 1, ELECTRIC, 100.0, COAL, 1.0);
    Add(&shop); Add(&farm); Add(&plant, &made);
    auto play = [&](long long first, long long last) {
        for (long long day = first; day <= last; ++day)
        {
            Days(day, day, [&](long long ordinal, int) {
                food->a = (float)(ordinal % 5); crops->a = (float)(ordinal % 100); });
            Pump();
        }
    };
    Open(START);
    play(START, START + 90);
    const bool written = CountRows("Saved", "services") == 89 && CountRows("Saved", "farms") == 89 &&
                         CountRows("Saved", "power") == 89;
    // Saved under another name, played on there, and both loaded again.
    bool linked = true;
    for (int family = 0; family < PANEL_FAMILIES; ++family)
        linked = PanelFamilyAssociateSave(family, "Saved", "Copy", g_load) && linked;
    play(START + 91, START + 95);

    g_load += 2;
    strcpy_s(g_epoch, "E2");
    strcpy_s(g_folder, "Copy");
    static House shop2, farm2, plant2; // a load puts everything somewhere else
    shop2 = shop; farm2 = farm; plant2 = plant;
    SetVector(&shop2, PF_B_STORAGES, shop.records, 1, sizeof(Record));
    g_actorCount = 0;
    Add(&plant2, &made); Add(&farm2); Add(&shop2); // and in another order
    Open(START + 91);
    Tick(START + 91, 0.25);
    const LaneDay* day = DayOf(&shop2, START + 89);
    bool same = Is(day, SERVICE_STOCK + FOOD, (double)((START + 89) % 5)) &&
                Is(day, SERVICE_EMPTY + FOOD, (START + 89) % 5 ? 0 : 1, 1) && Is(day, SERVICE_STAFF, 9, 45) &&
                g_view.logicalId == 1 && g_view.generation == 1 &&
                g_view.history.dayCount == LANE_RENDER_DAYS && g_view.history.span.count &&
                g_view.history.span.firstOrdinal == START + 1 && g_view.history.span.lastOrdinal == START + 90;
    Check("a_reload_brings_back_every_day_and_its_building", written && linked && same &&
          Is(DayOf(&farm2, START + 80), FARM_STORE, (double)((START + 80) % 100), 170) &&
          Is(DayOf(&plant2, START + 80), POWER_ELECTRICITY, 400) && Is(DayOf(&plant2, START + 80), POWER_FUEL, 4));
    // The save it was copied from does not follow the copy.
    Days(START + 91, START + 93, [&](long long, int) { food->a = 44.0f; });
    Pump();
    g_load += 2;
    strcpy_s(g_epoch, "E3");
    strcpy_s(g_folder, "Saved");
    Open(START + 100);
    Tick(START + 100, 0.25);
    bool apart = View(&shop2) && g_view.history.span.lastOrdinal == START + 94;
    day = DayOf(&shop2, START + 92);
    Check("a_copy_and_its_original_go_their_own_ways", apart && Is(day, SERVICE_STOCK + FOOD, (double)((START + 92) % 5)));
}

// The same save loaded again, and another one: the stand holds something else then.
void StandReload()
{
    static Type type;
    static House stand, again;
    NewTown("Dump");
    InitType(&type, "bigcontainerstand", PF_TRASH_STAND, 0, 0);
    Place(&stand, &type, 1.0f);
    Shelf(&stand, 0, PF_S_KIND_REFUSE, 52.0f); Entry* trash = Stock(&stand, 0, WASTE, 4.0f);
    Add(&stand);
    float held = 4.0f;
    auto play = [&](long long first, long long last) {
        Days(first, last, [&](long long, int) { held += 0.25f; trash->a = held; }); Pump(); };
    Open(START);
    play(START, START + 5);
    again = stand;
    SetVector(&again, PF_B_STORAGES, stand.records, 1, sizeof(Record));
    g_actorCount = 0;
    Add(&again);
    bool calm = true;
    for (int load = 0; load < 2; ++load)
    {
        g_load += 2;
        strcpy_s(g_epoch, load ? "E3" : "E2");
        if (load) strcpy_s(g_folder, "Elsewhere");
        held = load ? 50.0f : 30.0f; trash->a = held;
        const long long first = START + 6 + load * 6;
        Open(first);
        play(first, first + 4);
        const LaneDay* day = DayOf(&again, first);
        calm = calm && Missing(day, STAND_GENERATED) && Missing(day, STAND_COLLECTED) &&
               Is(DayOf(&again, first + 1), STAND_GENERATED, 1) && Is(DayOf(&again, first + 1), STAND_COLLECTED, 0);
        for (int i = 0; i < g_view.history.dayCount; ++i)
            calm = calm && g_view.history.days[i].values[STAND_GENERATED].quantity <= 1.0f;
        if (!load) calm = calm && Is(DayOf(&again, START + 2), STAND_GENERATED, 1); // from the archive
    }
    Check("a_load_is_no_trash", calm && CountRows("Dump", "trash", "\"generated\"") >= 4);
    strcpy_s(g_epoch, "E1");
}

// Four shops on one street, told apart by how many people each serves.
struct Street
{
    Type type;
    House shops[4];
    void Build(const char* name)
    {
        NewTown(name);
        InitType(&type, "shop_prior", PF_SHOP, 45, 0);
        for (int i = 0; i < 4; ++i)
        {
            Place(&shops[i], &type, 1.0f + i);
            Visitors(&shops[i], 3 + i, 10);
            Add(&shops[i]);
        }
    }
};

void Load(const char* epoch) { g_load += 2; strcpy_s(g_epoch, epoch); }

// A save loaded while two of four shops are not being run, for longer than an absence may last.
void SuspendedOnLoad()
{
    static Street street;
    House* shops = street.shops;
    street.Build("Review");
    strcpy_s(g_epoch, "R1");
    Open(START);
    Days(START, START + 4);
    Tick(START + 5, 0.25);
    Pump();
    Load("R2");
    shops[1].bytes[PF_B_INACTIVE] = 1;
    At<void*>(&shops[2], PF_B_REBUILD_JOB) = &shops[2];
    Open(START + 6);
    for (int i = 0; i < 31; ++i) Tick(START + 6, 0.01);
    shops[1].bytes[PF_B_INACTIVE] = 0;
    At<void*>(&shops[2], PF_B_REBUILD_JOB) = NULL;
    Tick(START + 6, 0.25);
    Pump();
    bool kept = true;
    for (int i = 0; i < 4; ++i)
    {
        const bool shown = View(&shops[i]);
        printf("  shop %d: id %d gen %d days %d\n", i + 1, g_view.logicalId, g_view.generation, g_view.history.dayCount);
        kept = kept && shown && g_view.logicalId == i + 1 && g_view.generation == 1 &&
               g_view.history.dayCount == 4;
        for (int day = 1; day <= 4; ++day) kept = kept && Is(DayOf(&shops[i], START + day), SERVICE_SERVED, 3 + i, 10);
    }
    Check("a_load_while_a_shop_is_not_run_keeps_its_chart", kept);

    // The day it stood still has a gap. What came after belongs to the same chart, as does all
    // of it after another load.
    Days(START + 7, START + 9);
    const bool gap = Missing(DayOf(&shops[1], START + 6), SERVICE_SERVED) &&
                     Missing(DayOf(&shops[2], START + 6), SERVICE_SERVED);
    Pump();
    Load("R3");
    Open(START + 10);
    Tick(START + 10, 0.25);
    kept = gap;
    for (int i = 0; i < 4; ++i)
        kept = kept && View(&shops[i]) && g_view.logicalId == i + 1 && g_view.generation == 1 &&
               g_view.history.dayCount == 6 && Is(DayOf(&shops[i], START + 1), SERVICE_SERVED, 3 + i, 10) &&
               Is(DayOf(&shops[i], START + 8), SERVICE_SERVED, 3 + i, 10);
    Check("and_after_the_next_load_too", kept);

    // Whoever comes to the plot of one that is gone, or is something else, takes over nothing,
    // even if it is not being run when it is first seen.
    static House newcomer, stranger;
    static Type other;
    shops[0].bytes[PF_B_DEMOLISHED] = 1;
    Tick(START + 10, 0.25);
    Place(&newcomer, &street.type, 1.0f);
    newcomer.bytes[PF_B_INACTIVE] = 1;
    g_actors[0].house = &newcomer;
    Tick(START + 10, 0.25);
    const bool gone = !View(&newcomer);
    newcomer.bytes[PF_B_INACTIVE] = 0;
    Tick(START + 10, 0.25);
    const bool fresh = View(&newcomer) && g_view.generation == 2 && !g_view.history.dayCount;
    Pump();
    Load("R4");
    InitType(&other, "shop_other", PF_SHOP, 45, 0);
    Place(&stranger, &other, 2.0f);
    stranger.bytes[PF_B_INACTIVE] = 1;
    g_actors[1].house = &stranger;
    Open(START + 11);
    Tick(START + 11, 0.25);
    Check("a_newcomer_that_is_not_run_takes_over_nothing", gone && fresh && !View(&stranger));

    // Two shops are torn down as a save is loaded, the first before anybody had met it and the
    // second right after. The other two stand there and are not run. Both plots are built on.
    static Street sight;
    static House built[2], stray;
    shops = sight.shops;
    sight.Build("FirstSight");
    strcpy_s(g_epoch, "A1");
    Open(START);
    Days(START, START + 4);
    Tick(START + 5, 0.25);
    Pump();
    Load("A2");
    shops[0].bytes[PF_B_DEMOLISHED] = 1;
    shops[2].bytes[PF_B_INACTIVE] = 1;
    At<void*>(&shops[3], PF_B_REBUILD_JOB) = &shops[3];
    Open(START + 6);
    shops[1].bytes[PF_B_DEMOLISHED] = 1;
    Tick(START + 6, 0.01);
    for (int i = 0; i < 2; ++i)
    {
        Place(&built[i], &sight.type, 1.0f + i);
        Visitors(&built[i], 8 + i, 10);
        built[i].bytes[PF_B_INACTIVE] = 1;
        g_actors[i].house = &built[i];
    }
    for (int i = 0; i < 31; ++i) Tick(START + 6, 0.01);
    built[0].bytes[PF_B_INACTIVE] = built[1].bytes[PF_B_INACTIVE] = shops[2].bytes[PF_B_INACTIVE] = 0;
    At<void*>(&shops[3], PF_B_REBUILD_JOB) = NULL;
    // What is torn down here has the plot of the third, which stands at another address.
    Place(&stray, &sight.type, 3.0f);
    stray.bytes[PF_B_DEMOLISHED] = 1;
    Add(&stray);
    Tick(START + 6, 0.25);
    --g_actorCount;
    Pump();
    House* const now[4] = { &built[0], &built[1], &shops[2], &shops[3] };
    bool ended = true, stood = true;
    auto look = [&](int newDays, int oldDays) {
        for (int i = 0; i < 4; ++i)
        {
            const bool shown = View(now[i]);
            printf("  sight %d: id %d gen %d days %d\n", i, g_view.logicalId, g_view.generation, g_view.history.dayCount);
            bool& right = i < 2 ? ended : stood;
            right = right && shown && g_view.logicalId == i + 1 && g_view.generation == (i < 2 ? 2 : 1) &&
                    g_view.history.dayCount == (i < 2 ? newDays : oldDays) &&
                    (i < 2 ? !DayOf(now[i], START + 1) : Is(DayOf(now[i], START + 1), SERVICE_SERVED, 3 + i, 10));
        }
    };
    look(0, 4);
    Check("torn_down_at_first_sight_is_gone_for_good", ended);
    Check("and_nobody_who_stands_is_taken_for_it", stood);
    Days(START + 7, START + 9);
    Pump();
    Load("A3");
    Open(START + 10);
    Tick(START + 10, 0.25);
    ended = stood = true;
    look(2, 6);
    Check("nor_does_its_chart_return_with_the_next_load", ended && stood &&
          Is(DayOf(&built[0], START + 7), SERVICE_SERVED, 8, 10) &&
          !CountRows("FirstSight", "services", "\"d\":107,\"id\":\"V0001\",\"gen\":1,") &&
          CountRows("FirstSight", "services", "\"d\":107,\"id\":\"V0001\",\"gen\":2,") == 1);
}

// The walk meets a hole in the list on the first tick of a day, before anything of it is known.
void FirstTickOfTheDay()
{
    static Street street;
    street.Build("Rollover");
    Open(START);
    Days(START, START + 3);
    g_actors[3].unreadable = 3;
    Tick(START + 4, 0.25);
    g_actors[3].unreadable = 0;
    Tick(START + 4, 0.75);
    g_actors[3].unreadable = 3;
    Tick(START + 5, 0.0); // paused at midnight
    g_actors[3].unreadable = 0;
    Tick(START + 5, 1.0);
    Tick(START + 6, 0.25);
    Pump();
    const int partial = CountRows("Rollover", "services", "\"y\":1983,\"d\":104,\"id\":\"V0004\"");
    Check("a_day_whose_first_tick_was_missed_is_not_whole", !partial &&
          Missing(DayOf(&street.shops[3], START + 4), SERVICE_SERVED) &&
          Is(DayOf(&street.shops[3], START + 3), SERVICE_SERVED, 6, 10) &&
          Is(DayOf(&street.shops[2], START + 4), SERVICE_SERVED, 5, 10) &&
          CountRows("Rollover", "services", "\"y\":1983,\"d\":104,\"id\":\"V0003\"") == 1);
    Check("a_pause_at_midnight_spoils_nothing", Is(DayOf(&street.shops[3], START + 5), SERVICE_SERVED, 6, 10) &&
          CountRows("Rollover", "services", "\"y\":1983,\"d\":105,\"id\":\"V0004\"") == 1);
}

size_t HeapBytes()
{
    static HANDLE heaps[64];
    size_t bytes = 0;
    const DWORD count = GetProcessHeaps(64, heaps);
    for (DWORD i = 0; i < count && i < 64; ++i)
    {
        PROCESS_HEAP_ENTRY entry = {};
        HeapLock(heaps[i]);
        while (HeapWalk(heaps[i], &entry))
            if (entry.wFlags & PROCESS_HEAP_ENTRY_BUSY) bytes += entry.cbData;
        HeapUnlock(heaps[i]);
    }
    return bytes;
}

// Every id has been given out. The building that finds none asks again on every tick.
void IdsRunOut()
{
    static Street street;
    street.Build("LastId");
    const LaneSpec* spec = PanelFamilySpec(PANEL_FAMILY_SERVICES);
    HistoryPersistenceLane files = {};
    files.baseDir = g_testHost.baseDir;
    files.directory = files.kind = spec->directory;
    files.idPrefix = spec->idPrefix;
    files.lineagePrefix = spec->lineagePrefix;
    files.lineageMagic = spec->lineageMagic;
    files.ownerMagic = spec->ownerMagic;
    files.identityMagic = spec->identityMagic;
    static HistoryPersistenceIdentity nobody[1];
    const bool written = HistoryPersistenceSaveSidecar(&files, "LastId", nobody, 0,
                                                       HISTORY_PERSISTENCE_MAX_LOGICAL_ID + 1);
    Open(START);
    LaneHealth before, after;
    LaneGetHealth(PanelFamilyLane(PANEL_FAMILY_SERVICES), &before);
    const size_t held = HeapBytes();
    for (int i = 0; i < 100; ++i) Tick(START, 0.01);
    const long long grown = (long long)HeapBytes() - (long long)held;
    LaneGetHealth(PanelFamilyLane(PANEL_FAMILY_SERVICES), &after);
    printf("  ids: held %lld, grown %lld, refused %llu\n", (long long)held, grown, after.overflows - before.overflows);
    Check("running_out_of_ids_costs_no_memory", written && held > 0 && after.overflows - before.overflows == 400 &&
          !View(&street.shops[0]) && grown < 100 * 1000);
}

// --- the hook ------------------------------------------------------------------------------------

unsigned char kVanilla[62];
int g_endDraws, g_drawnAtEnd;
void* g_endedPanel;
void FakeEndDraw(void* panel) { ++g_endDraws; g_endedPanel = panel; g_drawnAtEnd = g_textCount; }
int g_printed, g_begun;
void FakePrintAll(void*, const char* technique) { g_printed += strcmp(technique, "Basic") == 0; }
void FakeBeginDraw(void*, const char* technique, bool flag) { g_begun += !technique && !flag; }

typedef unsigned long long (*t_Run)(void* game, void* window);
t_Run g_run;

void InitCode()
{
    static const unsigned char bytes[62] = {
        0x48, 0x8B, 0xD3, 0x48, 0x8B, 0xCF, 0xE8, 0x93, 0xC3, 0x12, 0x00, 0x48, 0x8D, 0x0D, 0xDC, 0x6C,
        0x2E, 0x00, 0xFF, 0x15, 0xFE, 0x05, 0x19, 0x00, 0x48, 0x8D, 0x15, 0x7B, 0x3D, 0x21, 0x00, 0x48,
        0x8D, 0x0D, 0x18, 0xFC, 0x2B, 0x00, 0xFF, 0x15, 0x62, 0x05, 0x19, 0x00, 0x45, 0x33, 0xC0, 0x33,
        0xD2, 0x48, 0x8D, 0x0D, 0xB6, 0x6C, 0x2E, 0x00, 0xFF, 0x15, 0xF8, 0x05, 0x19, 0x00 };
    memcpy(kVanilla, bytes, sizeof(kVanilla));
    memcpy(g_image + P_WINDOW_ENDDRAW_CHECK, bytes, sizeof(bytes));
    // After it, in place of the rest of the renderer: did both registers come through?
    static const unsigned char after[] = {
        0x48, 0x8B, 0xC3, 0x48, 0x03, 0xC7,       // mov rax,rbx; add rax,rdi
        0x48, 0x83, 0xC4, 0x28, 0x5F, 0x5B, 0xC3, // add rsp,28h; pop rdi; pop rbx; ret
    };
    memcpy(g_image + 0x7213C0, after, sizeof(after));
    unsigned char before[] = {
        0x53, 0x57, 0x48, 0x83, 0xEC, 0x28,       // push rbx; push rdi; sub rsp,28h
        0x48, 0x8B, 0xF9, 0x48, 0x8B, 0xDA,       // mov rdi,rcx; mov rbx,rdx
        0xE9, 0, 0, 0, 0,                         // jmp 0x72138D
    };
    int jump = 0x72138D - (0x721300 + (int)sizeof(before));
    memcpy(before + 13, &jump, 4);
    memcpy(g_image + 0x721300, before, sizeof(before));
    DWORD old;
    VirtualProtect(g_image + 0x721000, 0x1000, PAGE_EXECUTE_READWRITE, &old);
    g_run = (t_Run)(g_image + 0x721300);
    At<void*>(g_image, P_PANEL2D_ENDDRAW_IAT) = (void*)FakeEndDraw;
    At<void*>(g_image, P_FONTMGR_PRINTALL_IAT) = (void*)FakePrintAll;
    At<void*>(g_image, P_PANEL2D_BEGINDRAW_IAT) = (void*)FakeBeginDraw;
    memcpy(g_image + P_BASIC_TECHNIQUE, "Basic", 6);
}

int g_gameObject;
// The end of one window's draw, run as the game runs it. True when the game came out unharmed.
bool EndWindow(void* window = g_window)
{
    const int ended = g_endDraws, printed = g_printed, begun = g_begun;
    g_endedPanel = NULL;
    const unsigned long long registers = g_run(&g_gameObject, window);
    return g_endDraws == ended + 1 && g_endedPanel == g_image + P_PANEL2D && g_printed == printed + 1 &&
           g_begun == begun + 1 && registers == (unsigned long long)window + (unsigned long long)&g_gameObject;
}

void ShowHouse(House* house)
{
    PlaceWindow();
    At<float>(g_window, W_FRAME_HEIGHT) = At<float>(g_window, W_FRAME_MAX) = 6000.0f;
    At<void*>(g_window, W_BUILDING) = house;
    Begin();
}
bool Drew() { return g_textCount > 0 && At<float>(g_window, W_BOTTOM) > 600.0f; }
bool Silent() { return !g_textCount && !g_lineCount && At<float>(g_window, W_BOTTOM) == 600.0f; }

int g_builderCalls;
void FakeFactoryBuilder(void*, void*, void*) { ++g_builderCalls; }

void Hook()
{
    // Untouched code first: the call works, and nothing of ours runs.
    static Type types[512];
    static House house;
    InitType(&types[PF_SHOP], "shop", PF_SHOP, 1, 0);
    Place(&house, &types[PF_SHOP], 1.0f);
    ShowHouse(&house);
    const bool vanilla = EndWindow() && Silent();

    // Any other byte, and the site stays as it is.
    bool refused = true;
    for (int i = 0; i < 62; ++i)
    {
        g_image[P_WINDOW_ENDDRAW_CHECK + i] ^= 0x01;
        unsigned char before[62];
        memcpy(before, g_image + P_WINDOW_ENDDRAW_CHECK, 62);
        refused = refused && !InstallUniversalPanelHook() && StatsRenderUniversalHookState() == 0 &&
                  memcmp(before, g_image + P_WINDOW_ENDDRAW_CHECK, 62) == 0;
        g_image[P_WINDOW_ENDDRAW_CHECK + i] ^= 0x01;
    }
    void* end = At<void*>(g_image, P_PANEL2D_ENDDRAW_IAT);
    At<void*>(g_image, P_PANEL2D_ENDDRAW_IAT) = NULL;
    refused = refused && !InstallUniversalPanelHook();
    At<void*>(g_image, P_PANEL2D_ENDDRAW_IAT) = end;
    Check("the_hook_is_refused_unless_every_byte_is_as_pinned", vanilla && refused);

    const bool installed = InstallUniversalPanelHook();
    int changed = 0;
    for (int i = 0; i < 62; ++i) changed += g_image[P_WINDOW_ENDDRAW_CHECK + i] != kVanilla[i];
    // Only the four bytes of the displacement may differ.
    unsigned char now[62];
    memcpy(now, g_image + P_WINDOW_ENDDRAW_CHECK, 62);
    memcpy(now + (P_WINDOW_ENDDRAW - P_WINDOW_ENDDRAW_CHECK) + 2, kVanilla + (P_WINDOW_ENDDRAW - P_WINDOW_ENDDRAW_CHECK) + 2, 4);
    ShowHouse(&house);
    const bool ran = EndWindow();
    Check("the_hooked_call_still_ends_the_draw_once", installed && changed && !memcmp(now, kVanilla, 62) &&
          StatsRenderUniversalHookState() == 1 && ran);
    // What is drawn is in the batch that EndDraw closes.
    Check("panels_are_drawn_before_the_batch_ends", Drew() && g_drawnAtEnd == g_textCount);

    // Which types are drawn here, of all there are.
    bool right = true;
    int drawn = 0;
    for (int type = 0; type < 512; ++type)
    {
        InitType(&types[type], "some_building", type, 1, 0);
        Place(&house, &types[type], 1.0f);
        ShowHouse(&house);
        right = EndWindow() && right;
        const bool ours = type == 3 || type == 4 || type == 9 || type == 10 || (type >= 22 && type <= 25) ||
                          type == 43 || type == 49 || type == 105 || type == 12 || type == 52;
        if (Drew()) ++drawn;
        if (ours ? !Drew() : !Silent()) { printf("  type %d\n", type); right = false; }
    }
    Check("only_the_families_of_the_hook_are_drawn_by_it", right && drawn == 13);

    // Windows that are not the page of a finished building.
    Place(&house, &types[PF_SHOP], 1.0f);
    struct Case { const char* what; void (*spoil)(); void (*mend)(); };
    static House* target = &house;
    const Case cases[] = {
        { "closing", [] { g_window[W_CLOSING] = 1; }, [] {} },
        { "hidden", [] { g_window[W_HIDDEN] = 1; }, [] {} },
        { "another kind", [] { At<int>(g_window, W_WINDOW_KIND) = 0x21; }, [] {} },
        { "a vehicle or a citizen", [] { At<int>(g_window, W_SUBJECT_KIND) = 1; }, [] {} },
        { "another subject", [] { At<int>(g_window, W_SUBJECT_KIND) = 14; }, [] {} },
        { "another page", [] { At<int>(g_window, W_PAGE) = 3; }, [] {} },
        { "no building", [] { At<void*>(g_window, W_BUILDING) = NULL; }, [] {} },
        { "a wild pointer", [] { At<void*>(g_window, W_BUILDING) = (void*)0x1234; }, [] {} },
        { "under construction", [] { At<float>(target, B_COMPLETION) = 0.5f; }, [] { At<float>(target, B_COMPLETION) = 1.0f; } },
        { "being rebuilt", [] { At<void*>(target, PF_B_REBUILD_JOB) = target; }, [] { At<void*>(target, PF_B_REBUILD_JOB) = NULL; } },
        { "inactive", [] { target->bytes[PF_B_INACTIVE] = 1; }, [] { target->bytes[PF_B_INACTIVE] = 0; } },
        { "demolished", [] { target->bytes[PF_B_DEMOLISHED] = 1; }, [] { target->bytes[PF_B_DEMOLISHED] = 0; } },
        { "no definition", [] { At<void*>(target, B_TYPEDESC) = NULL; }, [] { At<void*>(target, B_TYPEDESC) = &types[PF_SHOP]; } },
        { "no bottom", [] { At<float>(g_window, W_BOTTOM) = NAN; }, [] {} },
    };
    bool quiet = true;
    for (const Case& one : cases)
    {
        ShowHouse(&house);
        one.spoil();
        const float bottom = At<float>(g_window, W_BOTTOM);
        const bool ok = EndWindow() && !g_textCount && !g_lineCount &&
                        memcmp(&bottom, &At<float>(g_window, W_BOTTOM), 4) == 0;
        one.mend();
        if (!ok) printf("  %s\n", one.what);
        quiet = quiet && ok;
    }
    ShowHouse(&house);
    Check("other_windows_are_left_alone", EndWindow(NULL) && EndWindow((void*)0x1234) && quiet &&
          (ShowHouse(&house), EndWindow()) && Drew());

    // A window one of the builder hooks has drawn is not drawn again. The next one is.
    ShowHouse(&house);
    StatsRenderNoteWindowSubject("storage", g_window);
    const bool once = EndWindow() && Silent();
    StatsRenderNoteWindowSubject("window", g_window); // the observer that sees every window draws none
    Check("no_window_is_drawn_twice", once && EndWindow() && Drew());

    // Power plants go through the factory builder: drawn there, once.
    static Recipe recipe;
    static const int electric[] = { ELECTRIC };
    InitType(&types[PF_POWER_PLANT], "powerplant_wind2", PF_POWER_PLANT, 0, 0);
    SetRecipe(&types[PF_POWER_PLANT], &recipe, 1, electric, 0, NULL);
    Place(&house, &types[PF_POWER_PLANT], 1.0f);
    ShowHouse(&house);
    g_originalFactoryPanel = FakeFactoryBuilder;
    FactoryPanelHook(&g_gameObject, g_window, NULL);
    const int texts = g_textCount;
    const float bottom = At<float>(g_window, W_BOTTOM);
    Check("a_power_plant_is_drawn_once_by_the_factory_hook", g_builderCalls == 1 && Drew() &&
          Shown(L"Power plant history") && EndWindow() && g_textCount == texts && At<float>(g_window, W_BOTTOM) == bottom);

    // Each family by its own switch.
    PanelFamilyConfig off = {}, on = {};
    on = off = g_familyConfig;
    Place(&house, &types[PF_SHOP], 1.0f);
    static House farm, office, stand, services, yard, rails;
    Place(&farm, &types[PF_FARM], 2.0f);
    Place(&office, &types[PF_DISTRIBUTION], 3.0f);
    Place(&stand, &types[PF_TRASH_STAND], 4.0f);
    Place(&services, &types[PF_TECHNICAL], 5.0f);
    Place(&yard, &types[PF_CONSTRUCTION], 6.0f);
    Place(&rails, &types[PF_RAIL_DISTRIBUTION], 7.0f);
    bool switches = true;
    for (int family = 0; family < PANEL_FAMILIES; ++family)
    {
        off = on;
        off.enabled[family] = 0;
        PanelFamiliesInit(&g_testHost, &off);
        ShowHouse(&house);
        switches = EndWindow() && Drew() == (family != PANEL_FAMILY_SERVICES) && switches;
        ShowHouse(&farm);
        switches = EndWindow() && Drew() == (family != PANEL_FAMILY_FARMS) && switches;
        ShowHouse(&office);
        switches = EndWindow() && Drew() == (family != PANEL_FAMILY_DISTRIBUTION) && switches;
        ShowHouse(&stand);
        switches = EndWindow() && Drew() == (family != PANEL_FAMILY_TRASH_STANDS) && switches;
        ShowHouse(&services);
        switches = EndWindow() && Drew() == (family != PANEL_FAMILY_TECHNICAL) && switches;
        ShowHouse(&yard);
        switches = EndWindow() && Drew() == (family != PANEL_FAMILY_CONSTRUCTION) && switches;
        ShowHouse(&rails);
        switches = EndWindow() && Drew() == (family != PANEL_FAMILY_RAIL_OFFICE) && switches;
        for (int other = 0; other < PANEL_FAMILIES; ++other)
            switches = switches && (PanelFamilyLane(other) != NULL) == (other != family);
    }
    PanelFamiliesInit(&g_testHost, &on);
    Check("one_family_off_leaves_the_others_on", switches);
}

// A load is under way: the same address may already be a building of another republic.
void Unsettled()
{
    static Street street;
    House* shop = &street.shops[0];
    street.Build("Transit");
    Open(START);
    Days(START, START + 4);
    const bool before = View(shop) && g_view.history.dayCount == 4;
    ShowHouse(shop);
    const bool drawn = EndWindow() && Drew() && !Shown(L"Collecting");
    g_settled = false;
    Tick(START + 4, 0.0);
    const bool hidden = !View(shop);
    ShowHouse(shop);
    const bool collecting = EndWindow() && Shown(L"Shop history") && Shown(L"Collecting") && g_textCount == 2;
    g_settled = true;
    Tick(START + 4, 0.0);
    const bool back = View(shop) && g_view.logicalId == 1 && g_view.generation == 1 && g_view.history.dayCount == 4;
    Days(START + 5, START + 6);
    const bool on = Is(DayOf(shop, START + 5), SERVICE_SERVED, 3, 10) && Is(DayOf(shop, START + 1), SERVICE_SERVED, 3, 10);
    // It was a load of something else.
    g_settled = false;
    Tick(START + 6, 0.0);
    const bool left = !View(shop);
    g_settled = true;
    NewTown("Arrival");
    Add(shop);
    Tick(START, 0.0);
    const bool arrived = !View(shop);
    Open(START);
    Check("nothing_is_shown_without_a_settled_context", before && drawn && hidden && collecting && left && arrived);
    Check("a_context_that_comes_back_has_lost_nothing", back && on && View(shop) && !g_view.history.dayCount);
}

bool PowerDrawEscapes(void* window)
{
    __try { DrawPowerHistory(&g_gameObject, (unsigned char*)window); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return true; }
    return false;
}

// Last, because it stands the hook down.
void HookFaults()
{
    // The window of a power plant, or the building it names, goes away while it is looked at.
    static Street street;
    street.Build("Faults");
    void* gone = VirtualAlloc(NULL, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
    bool caught = true;
    for (int i = 0; i < 2; ++i)
    {
        InterlockedExchange(&g_familyRenderEnabled[PANEL_FAMILY_POWER], 1);
        ShowHouse(&street.shops[0]);
        At<void*>(g_window, W_BUILDING) = gone;
        void* window = i ? gone : (void*)g_window;
        LaneHealth before, after;
        LaneGetHealth(PanelFamilyLane(PANEL_FAMILY_POWER), &before);
        g_trustEverything = true;
        g_filtered = 0;
        const bool escaped = PowerDrawEscapes(window);
        const int filtered = g_filtered;
        const bool again = PowerDrawEscapes(window); // it has stood down, and does not even look
        g_trustEverything = false;
        LaneGetHealth(PanelFamilyLane(PANEL_FAMILY_POWER), &after);
        printf("  power: escaped=%d filtered=%d\n", escaped, filtered);
        caught = caught && !escaped && !again && filtered == 1 && g_filtered == 1 && Silent() &&
                 after.renderFaults == before.renderFaults + 1 &&
                 InterlockedCompareExchange(&g_familyRenderEnabled[PANEL_FAMILY_POWER], 0, 0) == -1;
    }
    ShowHouse(&street.shops[0]);
    Check("a_power_window_that_faults_costs_only_its_family", caught && EndWindow() && Drew());

    static Type type;
    static House house;
    InitType(&type, "shop", PF_SHOP, 1, 0);
    Place(&house, &type, 1.0f);
    void* trap = VirtualAlloc(NULL, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
    ShowHouse(&house);
    At<void*>(g_window, W_BUILDING) = trap;
    g_trustEverything = true;
    g_filtered = 0;
    const bool survived = EndWindow() && g_filtered == 1 && Silent();
    g_trustEverything = false;
    ShowHouse(&house);
    Check("a_fault_stands_the_hook_down_and_the_game_goes_on", survived &&
          StatsRenderUniversalHookState() == -1 && EndWindow() && Silent());
}

// --- the panels --------------------------------------------------------------------------------

House g_shop, g_farm, g_plant, g_school, g_field, g_office, g_store, g_yard;
Type g_officeType, g_storeType, g_yardType;
Assignment g_assignments[2];
TruckType g_lorry, g_coach, g_crane, g_engineType, g_wagonType;
Truck g_trucks[4], g_builders[5], g_engines[4], g_wagons[4][2];
House g_rail;
Type g_railType;
YardBox g_yardBox;
Entry g_craneSkill[2];
bool g_onlyHaulers; // the construction office has neither a bus nor a crane
float g_leftOver; // cargo in a vehicle that is home, outside the season
House g_stand, g_services;
Type g_standType, g_servicesType;
TruckType g_refuse, g_sewer, g_plough;
Truck g_crew[3];
bool g_big; // the plant and the stand make more than any of the game does, for the longest figures
int g_overflow; // containers of the stand, of its two, that are full in the season
Type g_shopType, g_farmType, g_plantType, g_schoolType, g_fieldType;
Recipe g_recipe;
PanelTransactions g_made;

ChartInteractionState* State(House* house)
{
    if (!View(house)) return NULL;
    return FindChartInteraction(g_view.loadState, g_view.logicalId, g_view.generation, 11 + FamilyOf(house));
}
void Draw(House* house, int width = 0)
{
    ShowHouse(house);
    if (width)
    {
        At<float>(g_window, W_X) = width * 0.5f;
        At<int>(g_image, P_SCREEN_WIDTH) = width;
    }
    if (house == &g_plant) DrawPowerHistory(&g_gameObject, g_window);
    else EndWindow();
}
void Select(House* house, int preset, int first = 0, int last = 0)
{
    ChartInteractionState* state = State(house);
    if (!state) return;
    state->expanded = 1;
    state->datePreset = preset;
    state->customStartOrdinal = YEAR * 365 + first;
    state->customEndOrdinal = YEAR * 365 + last;
}

// `days` whole days up to July 20, 1984. From day `first` to day `last` of 1984 the shop is
// without food, half the classrooms are full, the plant runs, the crop is ripe and the office,
// which supplies the shop, has three of its four vehicles out, two of them with 5 of 10 t. The
// stand gets half a tonne a day, and the crew of the technical services is out: a refuse truck
// with a load, a sewage truck without and a plough. The construction office has three trucks out,
// with 9 t, 5 t and nothing, a bus with 30 of 40 seats taken, and its crane. The train office, which
// supplies the shop as well, has three of its four trains out, with 18, 10 and 0 of 20 t in two wagons
// each, ordered for no more than they have. The fourth waits, and its wagons are the yard.
void BuildSeason(int days, int first, int last)
{
    static int seasons;
    char folder[32];
    sprintf_s(folder, "Season%d", ++seasons);
    NewTown(folder);
    static const int electric[] = { ELECTRIC }, coals[] = { COAL };
    InitType(&g_shopType, "shop_grocerystore", PF_SHOP, 15, 0);
    InitType(&g_farmType, "farm_large", PF_FARM, 0, 0);
    InitType(&g_plantType, "powerplant_coal", PF_POWER_PLANT, 20, 0);
    InitType(&g_schoolType, "school", PF_SCHOOL, 10, 15);
    InitType(&g_fieldType, "field_big", PF_FIELD, 250, 0);
    SetRecipe(&g_plantType, &g_recipe, 1, electric, 1, coals);
    Place(&g_shop, &g_shopType, 1.0f); Place(&g_farm, &g_farmType, 2.0f); Place(&g_plant, &g_plantType, 3.0f);
    Place(&g_school, &g_schoolType, 4.0f); Place(&g_field, &g_fieldType, 5.0f);
    Shelf(&g_shop, 0, 0, 20.0f);
    Entry* food = Stock(&g_shop, 0, FOOD, 8.0f);
    Stock(&g_shop, 0, CLOTHES, 5.0f); Stock(&g_shop, 0, ALCOHOL, 4.0f); Stock(&g_shop, 0, ELECTRONICS, 3.0f);
    Shelf(&g_shop, 1, 5, 4.0f); Stock(&g_shop, 1, MEAT, 2.0f);
    Staff(&g_shop, 9, 0); Visitors(&g_shop, 50, 40);
    Shelf(&g_farm, 0, 0, 170.0f); Entry* crops = Stock(&g_farm, 0, PLANTS, 0.0f);
    g_farm.fields[0] = &g_field; SetVector(&g_farm, PF_B_FARM_FIELDS_BEGIN, g_farm.fields, 1, 8);
    Shelf(&g_field, 0, 0, 500.0f); Entry* lying = Stock(&g_field, 0, PLANTS, 0.0f);
    Staff(&g_field, 5, 0);
    Staff(&g_plant, 12, 0); At<float>(&g_plant, 0xDDC) = 0.6f;
    Shelf(&g_plant, 0, 4, 100.0f); Stock(&g_plant, 0, COAL, 60.0f);
    Staff(&g_school, 6, 4);
    InitType(&g_officeType, "distribution_office_medium", PF_DISTRIBUTION, 0, 0);
    InitType(&g_storeType, "storage", 5, 0, 0);
    Place(&g_office, &g_officeType, 6.0f); Place(&g_store, &g_storeType, 7.0f);
    Shelf(&g_store, 0, 0, 100.0f); Stock(&g_store, 0, FOOD, 50.0f); Stock(&g_store, 0, CLOTHES, 50.0f);
    Assign(&g_office, 0, &g_assignments[0], &g_store, true, false);
    Assign(&g_office, 1, &g_assignments[1], &g_shop, false, true);
    InitTruckType(&g_lorry, 0, 10.0f);
    Entry* cargo[4];
    for (int i = 0; i < 4; ++i)
    {
        Drive(&g_office, i, &g_trucks[i], &g_lorry, &g_office, &g_office);
        cargo[i] = Load(&g_trucks[i], FOOD, 0.0f);
    }
    InitType(&g_standType, "bigcontainerstand", PF_TRASH_STAND, 0, 0);
    InitType(&g_servicesType, "technical_services_small", PF_TECHNICAL, 0, 0);
    Place(&g_stand, &g_standType, 8.0f); Place(&g_services, &g_servicesType, 9.0f);
    Shelf(&g_stand, 0, PF_S_KIND_REFUSE, 52.0f); Entry* trash = Stock(&g_stand, 0, WASTE, 10.0f);
    Shelf(&g_stand, 1, PF_S_KIND_REFUSE, 10.0f); Entry* bio = Stock(&g_stand, 1, BIO, 1.0f);
    InitTruckType(&g_refuse, PF_S_KIND_REFUSE, 8.0f); InitTruckType(&g_sewer, PF_S_KIND_SEWAGE, 10.0f);
    InitTruckType(&g_plough, PF_VT_KIND_NONE, 1.0f);
    TruckType* const crew[3] = { &g_refuse, &g_sewer, &g_plough };
    for (int i = 0; i < 3; ++i) Drive(&g_services, i, &g_crew[i], crew[i], &g_services, &g_services);
    Entry* carried = Load(&g_crew[0], WASTE, 0.0f); Load(&g_crew[1], SEWAGE, 0.0f);
    InitType(&g_yardType, "construction_office5", PF_CONSTRUCTION, 0, 0);
    Place(&g_yard, &g_yardType, 10.0f);
    InitTruckType(&g_coach, PF_S_KIND_PEOPLE, 40.0f);
    Skills(&g_crane, g_craneSkill, PF_SKILL_CRANE);
    Entry* material[3];
    for (int i = 0; i < (g_onlyHaulers ? 3 : 5); ++i)
    {
        Drive(&g_yard, i, &g_builders[i], i < 3 ? &g_lorry : i == 3 ? &g_coach : &g_crane, &g_yard, &g_yard);
        if (i < 3) material[i] = Load(&g_builders[i], COAL, 0.0f);
    }
    if (!g_onlyHaulers) Board(&g_builders[3], 30);
    InitType(&g_railType, "distribution_office_rail", PF_RAIL_DISTRIBUTION, 0, 0);
    Place(&g_rail, &g_railType, 11.0f);
    static Assignment byRail[2];
    Assign(&g_rail, 0, &byRail[0], &g_store, true, false);
    Assign(&g_rail, 1, &byRail[1], &g_shop, false, true);
    InitTrainType(&g_engineType, PF_VT_CLASS_LOCOMOTIVE, PF_VT_KIND_NONE, 0.0f);
    InitTrainType(&g_wagonType, PF_VT_CLASS_WAGON, 0, 10.0f);
    Entry* freight[4][2];
    void* yard[8];
    for (int i = 0; i < 4; ++i)
    {
        Drive(&g_rail, i, &g_engines[i], &g_engineType, &g_rail, &g_rail);
        for (int w = 0; w < 2; ++w)
        {
            memset(&g_wagons[i][w], 0, sizeof(Truck));
            At<void*>(&g_wagons[i][w], PF_V_TYPE) = &g_wagonType;
            freight[i][w] = Load(&g_wagons[i][w], FOOD, 0.0f, i ? 0.5f : 0.9f);
            yard[i * 2 + w] = &g_wagons[i][w];
        }
    }
    Park(&g_rail, &g_yardBox, 8, yard);
    NameVehicle(&g_trucks[3], L"Road 4");
    NameVehicle(&g_wagons[3][0], L"Wagon 7");
    NameVehicle(&g_crew[0], L"Bin 1");
    Add(&g_shop); Add(&g_farm); Add(&g_plant, &g_made); Add(&g_school); Add(&g_office); Add(&g_stand); Add(&g_services);
    Add(&g_yard); Add(&g_rail);
    const long long end = YEAR * 365 + 200;
    Open(end - days);
    // One tick a day is a whole day as well. The first one is the day before, and has a gap.
    for (long long ordinal = end - days; ordinal <= end + 1; ++ordinal)
    {
        const bool inside = ordinal >= YEAR * 365 + first && ordinal <= YEAR * 365 + last;
        food->a = inside ? 0.0f : 8.0f;
        crops->a = inside ? 100.0f : 10.0f;
        lying->a = inside ? 30.0f : 0.0f;
        At<float>(&g_field, PF_B_FIELD_GROWTH) = inside ? 1.0f : 0.0f;
        Visitors(&g_school, inside ? 50 : 0, 40.0f);
        for (int i = 0; i < 3; ++i) At<void*>(&g_trucks[i], PF_V_STANDS_IN) = inside ? NULL : (void*)&g_office;
        cargo[0]->a = cargo[1]->a = inside ? 5.0f : 0.0f;
        cargo[3]->a = inside ? 0.0f : g_leftOver;
        // Half a tonne a day, all of it fetched on the day after.
        trash->a = !inside ? 10.0f : (g_overflow ? 52.0f : 10.0f) + (g_big ? 1234567.5f : 0.5f) * (float)(ordinal - YEAR * 365 - first + 1);
        bio->a = inside && g_overflow > 1 ? 10.0f : 1.0f;
        for (int i = 0; i < 3; ++i) At<void*>(&g_crew[i], PF_V_STANDS_IN) = inside ? NULL : (void*)&g_services;
        carried->a = inside ? 5.0f : g_leftOver;
        for (int i = 0; i < 5; ++i) At<void*>(&g_builders[i], PF_V_STANDS_IN) = inside ? NULL : (void*)&g_yard;
        material[0]->a = inside ? 9.0f : 0.0f; material[1]->a = inside ? 5.0f : 0.0f;
        for (int i = 0; i < 3; ++i)
        {
            At<void*>(&g_engines[i], PF_V_STANDS_IN) = inside ? NULL : (void*)&g_rail;
            Couple(&g_engines[i], inside ? 2 : 0, &g_wagons[i][0], &g_wagons[i][1]);
            for (int w = 0; w < 2; ++w) freight[i][w]->a = !inside ? 0.0f : i == 0 ? 9.0f : i == 1 ? 5.0f : 0.0f;
        }
        freight[3][0]->a = inside ? 0.0f : g_leftOver;
        SetTransactions(&g_made, 1, ELECTRIC, !inside ? 0.0 : g_big ? 12345678.9 : 700.0, COAL, inside ? 12.0 : 0.0);
        Tick(ordinal, 1.0);
    }
    memset(g_chartInteraction, 0, sizeof(g_chartInteraction));
}

void Seasons()
{
    static House* const houses[9] = { &g_shop, &g_school, &g_farm, &g_plant, &g_office, &g_stand, &g_services, &g_yard, &g_rail };
    static const char* const names[9] = { "shop", "school", "farm", "power", "office", "stand", "technical", "construction", "rail" };
    static const int archives[3] = { 200, 1600, 3200 }, widths[3] = { 4, 32, 64 };
    // What each says of June, and of nothing but June.
    static const wchar_t* const june[9] = {
        L"Food: 0.0 t stored, empty 100% of day", L"Being served  40.0 / 40 people  (latest complete day)",
        L"Crop growth  100.0 %  (latest complete day)", L"Power output  700.0 MWh/day  (latest complete day)",
        L"Empty goods  1.0 / 2 goods  (latest complete day)",
        L"Trash generated  0.50 t/day  (latest complete day)", L"Out with load  50.0 %  (latest complete day)",
        L"Full 33%, part 33%, empty 34%  (latest complete day)", L"Trains out  3.0 / 4 trains  (latest complete day)" };
    char name[96];
    Away();
    for (int a = 0; a < 3; ++a)
    {
        const int days = archives[a];
        BuildSeason(days, 151, 180); // June 1 to 30
        bool binned = View(&g_shop) && g_view.history.span.width == widths[a] && g_view.history.dayCount == LANE_RENDER_DAYS;
        for (int i = 0; i < 9; ++i)
        {
            Select(houses[i], CHART_DEFAULT_DATE_PRESET);
            Draw(houses[i]);
            const DrawnText* tab = Find(L"Last month");
            g_clickX = tab ? tab->x + 7.0f : 0.0f; g_clickY = tab ? tab->y + 11.0f : 0.0f;
            Draw(houses[i]);
            g_clickX = g_clickY = -1.0f;
            Draw(houses[i]);
            sprintf_s(name, "%s_last_month_of_%d_days", names[i], days);
            Dump(name);
            Check(name, binned && NothingOverlaps(name) && Shown(june[i]) && Shown(L"1. June 1984") &&
                  Shown(L"30. June 1984") && !Shown(L"No full day") && !Shown(L"Shown: ") && !Shown(L"~"));
        }
        // July: not a day of it was June.
        Select(&g_shop, 2);
        Draw(&g_shop);
        const DrawnText* tab = Find(L"This month");
        g_clickX = tab ? tab->x + 7.0f : 0.0f; g_clickY = tab ? tab->y + 11.0f : 0.0f;
        Draw(&g_shop);
        g_clickX = g_clickY = -1.0f;
        Draw(&g_shop);
        sprintf_s(name, "shop_july_of_%d_days_has_nothing_of_june", days);
        Check(name, Shown(L"Food: 8.0 t stored, empty 0% of day") && !Shown(L"~"));

        // March is older than the daily tail. Its bins are shown, and the days they cover said.
        BuildSeason(days, 59, 89);
        const long long width = widths[a], from = (YEAR * 365 + 59) / width * width,
                        to = (YEAR * 365 + 89) / width * width + width - 1;
        const int covered = (int)(to - from + 1);
        wchar_t start[40], end[40], shown[160], share[96];
        FormatOrdinalDate(from, start, 40);
        FormatOrdinalDate(to, end, 40);
        swprintf_s(shown, 160, L"Shown: %ls - %ls (%d-day averages)", start, end, (int)width);
        swprintf_s(share, 96, L"empty ~%.0f%% of day", 31 * 100.0 / covered);
        for (int i = 0; i < 9; ++i)
        {
            Select(houses[i], 4, 59, 89);
            Draw(houses[i]);
            sprintf_s(name, "%s_old_month_of_%d_days_says_what_it_covers", names[i], days);
            Dump(name);
            Check(name, NothingOverlaps(name) && Shown(shown) && (i || Shown(share)) && !Shown(L"No full day"));
        }
    }
}

void Panels()
{
    static House* const houses[9] = { &g_shop, &g_school, &g_farm, &g_plant, &g_office, &g_stand, &g_services, &g_yard, &g_rail };
    static const char* const names[9] = { "shop", "school", "farm", "power", "office", "stand", "technical", "construction", "rail" };
    char name[96];
    // Ten days ago the shop had no food for four days, and 1984 is a year of three seasons.
    BuildSeason(800, 187, 190);
    Away();
    Draw(&g_shop);
    const DrawnText* summary = Find(L"Most empty: Food (13% of last 30 days)");
    Check("a_closed_shop_panel_says_what_ran_out", summary && summary->colour == PANEL_LABEL_COLOUR && !Shown(L"This month"));
    Draw(&g_school);
    bool said = Shown(L"Latest day: 0.0 of 40 served, 0.0 waiting");
    Draw(&g_farm);
    said = said && Shown(L"Latest day: 10.0/170 t in storage, 0.0 t left in fields");
    Draw(&g_plant);
    Check("closed_panels_have_one_line_to_say", said &&
          Shown(L"60.0 t fuel stored, none burned in last 7 days"));

    // The whole archive and one year of it: the farm's season is in both.
    Select(&g_farm, 6);
    Draw(&g_farm);
    const DrawnText* all = Find(L"All");
    g_clickX = all ? all->x + 7.0f : 0.0f; g_clickY = all ? all->y + 11.0f : 0.0f;
    Draw(&g_farm);
    g_clickX = g_clickY = -1.0f;
    Draw(&g_farm);
    bool seasons = Shown(L"Farm history - 16-day averages") && !Shown(L"No full day") && g_lineCount > 50;
    Check("a_farm_shows_years_of_seasons", seasons && NothingOverlaps("farm_all"));

    // An office says first what stops it, then who went without, and only then how it does.
    Draw(&g_office);
    const DrawnText* line = Find(L"Latest day: 0.0 of 4 vehicles out (-% carrying cargo)");
    bool speaks = line && line->colour == PANEL_DATA_COLOUR;
    BuildSeason(100, 190, 201);
    Draw(&g_office);
    line = Find(L"Latest day: targets empty 100% of day (1.0 of 2 goods)");
    speaks = speaks && line && line->colour == PANEL_LABEL_COLOUR;
    // Closed or open, and whatever it has to complain of, the loads are said under it.
    line = Find(L"Vehicles out: 0% full (85%+), 67% partial, 33% empty");
    bool loads = line && line->colour == PANEL_DATA_COLOUR && NothingOverlaps("office_closed") && !Shown(L"This month");
    Draw(&g_yard);
    loads = loads && Shown(L"Latest day: 5.0 of 5 vehicles out, buses 75% full, 1.0 of 1 mechanisms out") &&
            Shown(L"Haulers out: 33% full (85%+), 33% partial, 34% empty") &&
            NothingOverlaps("construction_closed");
    g_leftOver = 2.0f;
    BuildSeason(100, 150, 160);
    g_leftOver = 0.0f;
    Draw(&g_office);
    line = Find(L"Latest day: 1.0 of 4 vehicles stuck parked with cargo");
    speaks = speaks && line && line->colour == PANEL_LABEL_COLOUR;
    Draw(&g_rail);
    line = Find(L"Latest day: 1.0 of 8 yard wagons stuck with cargo");
    Check("an_office_says_first_what_stops_it", speaks && line && line->colour == PANEL_LABEL_COLOUR);
    // Nobody was out on the last day. Then nobody was empty either.
    loads = loads && !Shown(L"Vehicles out:");
    Draw(&g_yard);
    Check("a_closed_office_says_how_full_its_vehicles_were", loads && Shown(L"Latest day: 0.0 of 5 vehicles out, 0.0 of 1 mech") &&
          !Shown(L"Haulers out:") && !Shown(L"buses"));

    // A stand says first that it overflows, technical services that a truck is stuck.
    Draw(&g_stand);
    line = Find(L"Latest day: 0.0 t/day new, 0.0 t/day cleared, 18% full");
    speaks = line && line->colour == PANEL_DATA_COLOUR;
    g_overflow = 1; BuildSeason(100, 190, 201); Draw(&g_stand);
    line = Find(L"Latest day: some full 100% of day, 0.50 t/day new trash");
    speaks = speaks && line && line->colour == PANEL_LABEL_COLOUR;
    g_overflow = 2; BuildSeason(100, 190, 201); Draw(&g_stand);
    line = Find(L"Latest day: all full 100% of day, 0.50 t/day new trash");
    g_overflow = 0;
    Check("a_stand_says_first_that_it_overflows", speaks && line && line->colour == PANEL_LABEL_COLOUR);
    BuildSeason(100, 190, 201); Draw(&g_services);
    line = Find(L"Latest day: 3.0 of 3 vehicles out (50% trucks loaded)");
    speaks = line && line->colour == PANEL_DATA_COLOUR;
    BuildSeason(100, 150, 160); Draw(&g_services);
    speaks = speaks && Shown(L"Latest day: 0.0 of 3 vehicles out (-% trucks loaded)");
    g_leftOver = 2.0f; BuildSeason(100, 150, 160); g_leftOver = 0.0f; Draw(&g_services);
    line = Find(L"Latest day: 1.0 of 2 trucks stuck parked with waste");
    Check("technical_services_say_first_what_is_stuck", speaks && line && line->colour == PANEL_LABEL_COLOUR);

    // The summary and the parked lane share a tooltip. These are the vehicles here now,
    // not the names of whoever was here on the date plotted under the cursor.
    struct { House* office; const wchar_t* summary; const wchar_t* row; } parked[] = {
        { &g_office, L"vehicles stuck parked with cargo", L"Road 4 (2.0 t Food)" },
        { &g_rail, L"yard wagons stuck with cargo", L"Wagon 7 (2.0 t Food)" },
        { &g_services, L"trucks stuck parked with waste", L"Bin 1 (2.0 t Waste)" }
    };
    bool named = true;
    for (const auto& item : parked)
    {
        Away();
        Draw(item.office);
        line = Find(item.summary);
        PointAt(line ? line->x + 40.0f : 0.0f, line ? line->y + 5.0f : 0.0f);
        Draw(item.office);
        named = named && Told(L"Stuck vehicles:") && Told(item.row);
    }
    Check("live_parked_tooltips_name_the_truck_wagon_and_collector", named);
    Away();

    // The point under the cursor, the best day there was.
    BuildSeason(200, 187, 190);
    Select(&g_shop, 4, 181, 200);
    Draw(&g_shop);
    const DrawnText* food = Find(L"Food: ");
    PointAt(food ? food->x + 58.0f + 464.0f * 7.0f / 19.0f : 0.0f, food ? food->y + 50.0f : 0.0f);
    Draw(&g_shop);
    bool point = Told(L"8. July 1984: 0.0 t") && Told(L"Thin red line: % of day completely empty");
    Check("the_secondary_curve_names_the_same_day", point && Told(L"Empty: 100%"));
    Dump("shop_tooltip");
    Select(&g_plant, 4, 181, 200);
    Draw(&g_plant);
    const DrawnText* power = Find(L"Power output");
    PointAt(power ? power->x + 58.0f + 464.0f * 7.0f / 19.0f : 0.0f, power ? power->y + 50.0f : 0.0f);
    Draw(&g_plant);
    point = point && Told(L"8. July 1984: 700.0 MWh/day");
    Select(&g_farm, 4, 181, 200);
    Draw(&g_farm);
    const DrawnText* growth = Find(L"Crop growth");
    PointAt(growth ? growth->x + 58.0f + 464.0f * 7.0f / 19.0f : 0.0f, growth ? growth->y + 50.0f : 0.0f);
    Draw(&g_farm);
    Check("tooltips_name_the_day_and_the_value", point && Told(L"8. July 1984: 100.0 %") && Told(L"0% bare soil"));

    Select(&g_stand, 4, 181, 200);
    Draw(&g_stand);
    Dump("stand");
    bool new_ones = Shown(L"Trash in containers  11.0 / 62 t") && Shown(L"Time all containers full  0.0 %");
    static const struct { House* house; const wchar_t *lane, *value, *text; } hover[] = {
        { &g_stand, L"Trash generated", L"8. July 1984: 0.50 t/day", L"Estimated new trash added per day" },
        { &g_stand, L"Trash collected", L"8. July 1984: 0.0 t/day", L"containers will overflow" },
        { &g_stand, L"Trash in containers", L"8. July 1984: 12.0 t", L"out of capacity" },
        { &g_stand, L"Time all containers full", L"8. July 1984: 0.0 %", L"Overflow hurts health" },
        { &g_stand, L"Time any container full", L"8. July 1984: 0.0 %", L"With sorted waste" },
        { &g_services, L"Vehicles out", L"8. July 1984: 3.0 vehicles", L"including snowplows" },
        { &g_services, L"Out with load", L"8. July 1984: 50.0 %", L"Excludes snowplows" },
        { &g_services, L"Parked with waste", L"8. July 1984: 0.0 vehicles", L"full, missing, or unreachable" } };
    for (const auto& one : hover)
    {
        Away(); Select(one.house, 4, 181, 200); Draw(one.house);
        const DrawnText* at = Find(one.lane);
        PointAt(at ? at->x + 58.0f + 464.0f * 7.0f / 19.0f : 0.0f, at ? at->y + 50.0f : 0.0f);
        Draw(one.house);
        const bool said = at && Told(one.value) && Told(one.text);
        if (!said) printf("  no tooltip: %ls\n", one.lane);
        new_ones = new_ones && said;
    }
    Check("stands_and_technical_services_have_tooltips", new_ones);

    // What the panel has queued is drawn before the box, once, and counted for the right panel.
    static const struct { House* house; const wchar_t* lane; } above[PANEL_FAMILIES] = {
        { &g_plant, L"Power output" }, { &g_shop, L"Being served" }, { &g_farm, L"Crop growth" },
        { &g_office, L"Vehicles out" }, { &g_stand, L"Trash generated" }, { &g_services, L"Vehicles out" },
        { &g_yard, L"Vehicles out" }, { &g_rail, L"Trains out" } };
    g_panelEndDraw = (t_PanelEndDraw)FakeEndDraw; g_printAllTexts = (t_PrintAllTexts)FakePrintAll;
    g_panelBeginDraw = (t_PanelBeginDraw)FakeBeginDraw;
    g_basicTechnique = "Basic";
    g_tooltipTopLayer = 1;
    bool on_top = true;
    for (int family = 0; family < PANEL_FAMILIES; ++family)
    {
        LONG before[TT_DOMAIN_COUNT];
        Away(); Select(above[family].house, 4, 181, 200); Draw(above[family].house);
        const DrawnText* at = Find(above[family].lane);
        PointAt(at ? at->x + 58.0f + 200.0f : 0.0f, at ? at->y + 50.0f : 0.0f);
        for (int domain = 0; domain < TT_DOMAIN_COUNT; ++domain) before[domain] = g_ttBarrierRan[domain];
        const int printed = g_printed;
        Draw(above[family].house);
        // The hook's own draw ends with one more, which the factory hook's does not go through here.
        const bool once = g_printed == printed + (family == PANEL_FAMILY_POWER ? 1 : 2);
        bool right = at && once;
        for (int domain = 0; domain < TT_DOMAIN_COUNT; ++domain)
            right = right && g_ttBarrierRan[domain] == before[domain] + (domain == TT_DOMAIN_POWER + family);
        if (!right) printf("  family %d: no barrier of its own\n", family);
        on_top = on_top && right;
    }
    g_tooltipTopLayer = 0;
    Check("every_family_puts_its_tooltip_on_top", on_top);
    Away();

    // Shares are of the vehicles out and of those with cargo, on the days there were any.
    Select(&g_office, 4, 187, 190);
    Draw(&g_office);
    Dump("office_shares");
    bool shares = Shown(L"Vehicles out  3.0 / 4 vehicles") && Shown(L"Out with cargo  66.7 %") &&
                  Shown(L"Avg fill when loaded  50.0 %") && Shown(L"Parked with cargo  0.0 / 4 vehicles") &&
                  Shown(L"Time any good empty  100.0 %");
    Select(&g_office, 4, 181, 200);
    Draw(&g_office);
    const DrawnText* laden = Find(L"Out with cargo");
    PointAt(laden ? laden->x + 58.0f + 464.0f * 7.0f / 19.0f : 0.0f, laden ? laden->y + 50.0f : 0.0f);
    Draw(&g_office);
    shares = shares && Told(L"8. July 1984: 66.66667 %") && Told(L"long empty drives");
    Dump("office_tooltip");
    // Nothing was out on the days after. That is no share, not one of 0%.
    Select(&g_office, 4, 191, 200);
    Draw(&g_office);
    Check("shares_are_of_what_there_was", shares && Shown(L"Out with cargo - No full day"));
    Away();

    // The same of trains, whose cargo at home is in the wagons of the yard.
    Select(&g_rail, 4, 187, 190);
    Draw(&g_rail);
    Dump("rail_shares");
    bool railed = Shown(L"Trains out  3.0 / 4 trains") && Shown(L"Out with cargo  66.7 %") &&
                  Shown(L"Avg fill when loaded  70.0 %") && Shown(L"Full 33%, part 33%, empty 34%") &&
                  Shown(L"Parked with cargo  0.0 / 2 wagons") && Shown(L"Time any good empty  100.0 %");
    const DrawnText* parkedLane = Find(L"Parked with cargo");
    PointAt(parkedLane ? parkedLane->x + 58.0f + 10.0f : 0.0f, parkedLane ? parkedLane->y + 50.0f : 0.0f);
    Draw(&g_rail);
    railed = railed && Told(L"wagons Uncoupled yard wagons");
    Away();
    Check("a_train_office_says_it_of_trains_and_wagons", railed);

    // The loads of the vehicles out, in the caption, under the point, and in the box above the text.
    Select(&g_office, 4, 187, 190);
    Draw(&g_office);
    bool split = Shown(L"Full 0%, part 67%, empty 33%  (latest complete day)") && Shown(L"Part loads  66.7 %");
    Select(&g_yard, 4, 187, 190);
    Draw(&g_yard);
    Dump("construction_loads");
    split = split && Shown(L"Full 33%, part 33%, empty 34%  (latest complete day)") &&
            Shown(L"Vehicles out  5.0 / 5 vehicles") && Shown(L"Avg fill when loaded  70.0 %") &&
            Shown(L"Bus seats filled  75.0 %") && Shown(L"Mechanisms out  1.0 / 1 mechanisms") &&
            Shown(L"Material haulers") && Shown(L"Workers and mechanisms");
    const DrawnText* load = Find(L"Avg fill when loaded");
    PointAt(load ? load->x + 58.0f + 10.0f : 0.0f, load ? load->y + 50.0f : 0.0f);
    Draw(&g_yard);
    split = split && Told(L"70.0 % Full 33%, part 33%, empty 34% How full loaded haulers");
    // The barrier that puts the box above the panel's own text ran once, for this panel.
    InterlockedExchange(&g_tooltipTopLayer, 1);
    g_panelEndDraw = FakeEndDraw; g_printAllTexts = FakePrintAll; g_panelBeginDraw = FakeBeginDraw;
    g_basicTechnique = "Basic";
    const LONG ran = g_ttBarrierRan[TT_DOMAIN_CONSTRUCTION], others = g_ttBarrierRan[TT_DOMAIN_OFFICE];
    const int ended = g_endDraws;
    ShowHouse(&g_yard);
    g_run(&g_gameObject, g_window);
    Check("a_tooltip_of_a_construction_office_is_the_top_layer", Told(L"Full 33%, part") &&
          g_ttBarrierRan[TT_DOMAIN_CONSTRUCTION] == ran + 1 && g_ttBarrierRan[TT_DOMAIN_OFFICE] == others &&
          g_endDraws == ended + 2);
    InterlockedExchange(&g_tooltipTopLayer, 0);
    // Another day than the latest, and the days after, when nothing of it was out.
    Select(&g_yard, 4, 187, 200);
    Draw(&g_yard);
    split = split && Shown(L"Full loads - No full day") == false && !Shown(L"Full 0%, part 0%, empty 100%");
    load = Find(L"Part loads");
    PointAt(load ? load->x + 58.0f + 10.0f : 0.0f, load ? load->y + 50.0f : 0.0f);
    Draw(&g_yard);
    split = split && Told(L"7. July 1984: 33.33333 % Full 33%, part 33%, empty 34%");
    Away();
    Check("the_loads_are_said_in_the_lane_and_over_it", split);
    Select(&g_yard, 4, 191, 200);
    Draw(&g_yard);
    bool nothing = Shown(L"Full loads - No full day") && Shown(L"Bus seats filled - No full day") &&
                   Shown(L"Mechanisms out  0.0 / 1 mechanisms") && !Shown(L", empty ");
    // An office that never had a bus or a crane has no lanes for them, and one that sold its crane
    // has none of none out, which is no 0.
    LaneDay sold = {};
    static LaneHistory history;
    sold.year = YEAR; sold.day = 5;
    for (int i = 0; i < LANE_MAX_METRICS; ++i) sold.values[i].quantity = 0.0f;
    LaneAddDay(&history, &sold);
    static LanePanelSource source;
    source.history = &history; source.laneCount = 1;
    source.lanes[0].metric = CONSTRUCTION_MECHANISMS_OUT;
    source.lanes[0].ofCapacity = source.lanes[0].ofSome = true;
    RenderDay* points[1] = { &g_utilitySeriesScratch[0][0] };
    FillLaneFrame(&source, false, 0, points);
    nothing = nothing && !points[0]->present;
    g_onlyHaulers = true;
    BuildSeason(200, 187, 201);
    g_onlyHaulers = false;
    Select(&g_yard, 6);
    Draw(&g_yard);
    Check("no_buses_and_no_mechanisms_are_no_zero", nothing && Shown(L"Latest day: 3.0 of 3 vehicles out") &&
          !Shown(L"buses") && !Shown(L"mechanisms") && !Shown(L"Mechanisms") && Shown(L"Material haulers"));
    BuildSeason(200, 187, 190);

    // Every lane at every scale, and none over another. The window can grow as far as a station's.
    bool fits = true;
    static const float scales[3] = { 1.0f, 1.5f, 2.0f };
    static const int lanes[9] = { 8, 4, 5, 5, 8, 5, 3, 7, 8 };
    for (int s = 0; s < 3; ++s)
        for (int i = 0; i < 9; ++i)
        {
            SetDpi(scales[s]);
            Select(houses[i], 6);
            Draw(houses[i]);
            sprintf_s(name, "%s_at_%.1f", names[i], scales[s]);
            Dump(name);
            const float grown = At<float>(g_window, W_BOTTOM) - 600.0f;
            const bool ok = NothingOverlaps(name) && !Shown(L"not enough room") && grown <= STATS_STATION_MAX_GROW &&
                            grown > lanes[i] * UTILITY_H_LANE * scales[s];
            if (!ok) printf("  %s grew %.0f\n", name, grown);
            fits = fits && ok;
        }
    SetDpi(1.0f);
    Check("every_lane_fits_at_every_scale", fits);

    NewTown("Corner");
    InitType(&g_standType, "containerstand_small", PF_TRASH_STAND, 0, 0);
    Place(&g_stand, &g_standType, 1.0f);
    Shelf(&g_stand, 0, PF_S_KIND_REFUSE, 0.72f); Stock(&g_stand, 0, WASTE, 0.36f);
    Add(&g_stand);
    Open(START);
    Days(START, START + 3);
    Select(&g_stand, 6);
    Draw(&g_stand);
    Check("a_small_stand_has_its_size_and_one_container", Shown(L"Trash in containers  0.36 / 0.72 t") &&
          Shown(L"Time all containers full") && !Shown(L"Time any container full") &&
          NothingOverlaps("small_stand"));
}

// The three shares as they are printed add up to 100, whatever they are.
void SplitSums()
{
    struct { double full, part; const wchar_t* text; } static const cases[] = {
        { 1.0 / 3, 1.0 / 3, L"Full 33%, part 33%, empty 34%" }, { (float)(1.0 / 3), (float)(1.0 / 3), L"Full 33%, part 33%, empty 34%" },
        { 0.0, 2.0 / 3, L"Full 0%, part 67%, empty 33%" }, { 0.4, 0.599991, L"Full 40%, part 60%, empty 0%" },
        { 1.0, 0.0, L"Full 100%, part 0%, empty 0%" }, { 0.0, 0.0, L"Full 0%, part 0%, empty 100%" },
        { 0.004, 0.996, L"Full 0.4%, part 99.6%, empty 0%" }, { 0.05, 0.5, L"Full 5.0%, part 50%, empty 45%" },
        { 0.0003, 0.4, L"Full <0.1%, part 40%, empty 60%" } };
    wchar_t text[160];
    bool right = true;
    for (const auto& one : cases)
    {
        const LoadSplit split = { true, one.full, one.part };
        if (wcscmp(SplitText(&split, STATS_TEXT_LOAD_SPLIT, text), one.text) == 0) continue;
        printf("  %g and %g are '%ls'\n", one.full, one.part, text);
        right = false;
    }
    for (int full = 0; full <= 211; ++full)
        for (int part = 0; full + part <= 211; ++part)
        {
            const LoadSplit split = { true, (float)full / 211.0f, (float)part / 211.0f };
            double shown[3] = {};
            if (swscanf(SplitText(&split, STATS_TEXT_LOAD_SPLIT, text), L"Full %lf%%, part %lf%%, empty %lf%%",
                        &shown[0], &shown[1], &shown[2]) == 3 && fabs(shown[0] + shown[1] + shown[2] - 100.0) < 1e-6 &&
                fabs(shown[0] - full / 2.11) < 1.0 && fabs(shown[1] - part / 2.11) < 1.0) continue;
            printf("  %d and %d of 211 are '%ls'\n", full, part, text);
            right = false;
        }
    Check("the_shares_of_a_split_make_a_hundred", right);
}

// The game's own words for a few definitions. The third is about as long as a line has room for.
Type g_definitionList[4];
wchar_t* FakeGameText(void*, int id)
{
    static wchar_t texts[2][3][80] = {
        { L"Big grain silo", L"Grocery store", L"Covered warehouse of the old river harbour by the northern bridge" },
        { L"Большой элеватор", L"Продуктовый магазин", L"Крытый склад старого речного порта у северного железнодорожного моста" } };
    static wchar_t vehicle[] = L"SkZ 706";
    if (id == 6004) return vehicle;
    return id > 6000 && id <= 6003 ? texts[g_language[0] == 'r'][id - 6001] : NULL;
}
void InitDefinitions()
{
    static const char* const names[4] = { "shop", "silo_grain", "shop_grocerystore", "storage_harbour" };
    for (int i = 0; i < 4; ++i)
    {
        InitType(&g_definitionList[i], names[i], 5, 0, 0);
        At<int>(&g_definitionList[i], T_BUILDING_NAME) = i ? 6000 + i : 0;
    }
    SetVector(g_image, 0xA30AF0, g_definitionList, 4, sizeof(Type));
    StatsRenderSetDefinitions(0xA30AF0, sizeof(Type), 0);
}

// Six routes with names of every length, driven after the last whole day of a season.
void ManyJobs(House* office, Truck* vehicle, Truck* wagons)
{
    static Type types[3];
    static House places[6];
    // The least full trip ends at the long-named harbour; the button must reserve its space.
    static const char* const names[3] = { "silo_grain", "storage_harbour", "a_definition_of_a_mod_the_player_has_since_removed" };
    const long long day = YEAR * 365 + 201;
    for (int job = 0; job < 6; ++job)
    {
        InitType(&types[job % 3], names[job % 3], 5, 0, 0);
        Place(&places[job], &types[job % 3], 100.0f + job);
        for (int trip = 0; trip <= job; ++trip)
        {
            Entry* cargo = wagons ? &wagons[0].cargo[0] : &vehicle->cargo[0];
            House* const stops[3] = { &places[job], &places[(job + 1) % 6], office };
            Place(&places[(job + 1) % 6], &types[(job + 1) % 3], 100.0f + (job + 1) % 6);
            InitType(&types[(job + 1) % 3], names[(job + 1) % 3], 5, 0, 0);
            for (int i = 0; i < 3; ++i)
            {
                vehicle->route[i] = stops[i];
                memset(vehicle->stops[i], 0, PF_STOP_STRIDE);
                vehicle->stops[i][PF_D_ACTIVE] = i == 0;
                vehicle->stops[i][PF_D_UNLOAD + PF_D_ACTIVE] = i == 1;
            }
            SetVector(vehicle, PF_V_ROUTE_BEGIN, vehicle->route, 3, 8);
            SetVector(vehicle, PF_V_STOPS_BEGIN, vehicle->stops, 3, PF_STOP_STRIDE);
            At<void*>(vehicle, PF_V_STANDS_IN) = NULL;
            if (wagons) Couple(vehicle, 2, &wagons[0], &wagons[1]);
            cargo->a = 0.0f; Tick(day, 0.01);
            cargo->a = 1.0f + job; Tick(day, 0.01);
            cargo->a = 0.0f; Tick(day, 0.01);
            At<void*>(vehicle, PF_V_STANDS_IN) = office;
            if (wagons) Couple(vehicle, 0, &wagons[0], &wagons[1]);
            Tick(day, 0.01);
        }
    }
    if (Tickets(office) != 6) printf("  %d routes\n", Tickets(office));
}

// The line under the summary of both offices, and the list in its tooltip.
void JobPanels(bool trains)
{
    Haulage& h = g_haulage;
    h.Build(trains ? "JobPanelRail" : "JobPanelRoad", trains);
    Away();
    h.NextDay(); h.NextDay();
    Draw(&h.office);
    const bool none = Drew() && !Shown(L"Jobs");
    for (int i = 0; i < 2; ++i) h.Trip(i, &h.silo, &h.shop, PLANTS, 2.4f);
    for (int i = 0; i < 3; ++i) h.Trip(i, &h.depot, &h.shop, FOOD, 9.0f);
    Draw(&h.office);
    const DrawnText* line = Find(L"Jobs: 2, lowest fill: Grocery store (Grain, 24%, 2 trips)");
    CheckOf("the_panel_says_which_%s_route_runs_least_full", trains, none && line && line->small && line->colour == PANEL_DATA_COLOUR &&
            Shown(trains ? L"Train distribution history" : L"Distribution history") && !Shown(trains ? L"Vehicles" : L"Trains") &&
            NothingOverlaps("jobs"));
    PointAt(line ? line->x + 40.0f : 0.0f, line ? line->y + 5.0f : 0.0f);
    Draw(&h.office);
    Dump(trains ? "jobs_rail" : "jobs_road");
    // The busiest first, and each from a line of its own.
    int first = -1, second = -1, about = -1;
    for (int i = 0; i < g_textCount; ++i)
    {
        if (!g_texts[i].tooltip) continue;
        if (!wcsncmp(g_texts[i].text, L"Grocery store, Food", 19)) first = i;
        if (!wcsncmp(g_texts[i].text, L"Grocery store, Grain", 20)) second = i;
        if (!wcsncmp(g_texts[i].text, L"Completed trips", 15)) about = i;
    }
    CheckOf("its_tooltip_lists_the_%s_routes", trains, first >= 0 && second > first && about > second &&
            Told(L"by the northern bridge): 3 trips, avg 9.0 t (90% full: 3 full / 0 part), 2.5 d round-trip") &&
            Told(L"Grocery store, Grain (from Big grain silo): 2 trips, avg 2.4 t (24% full: 0 full / 2 part), 2.5 d round-trip") &&
            BoxInside("jobs", FrameLeft(), FrameRight()));
    Away();

    // Assignment titles are live even for completed jobs. The summary may trim the
    // destination, but hover keeps the whole name and counts sources, not trips.
    static Assignment shop;
    Assign(&h.office, 0, &shop, &h.shop, false, true);
    h.Trip(0, &h.depot, &h.shop, PLANTS, 2.4f);
    wcscpy_s((wchar_t*)(h.shop.bytes + 0x114), 128, L"Corner market at the far eastern end of the industrial district by the canal");
    Draw(&h.office);
    line = Find(L"Jobs: 2, lowest fill: Corner");
    bool named = line && wcsstr(line->text, L"...");
    if (line) PointAt(line->x + 40.0f, line->y + 5.0f);
    Draw(&h.office);
    CheckOf("the_%s_panel_names_the_destination_and_counts_sources", trains, named &&
            Told(L"industrial district by the canal, Grain (from 2 sources): 3 trips"));
    Away();
    wcscpy_s((wchar_t*)(h.shop.bytes + 0x114), 128, L"Building 123");

    // A name too long for the row is cut, and nothing else of it. It stays one row.
    h.Trip(0, &h.silo, &h.depot, FOOD, 1.0f);
    bool one = true;
    for (int shape = 0; shape < 6; ++shape)
    {
        static const float scales[3] = { 1.0f, 1.5f, 2.0f };
        SetDpi(scales[shape % 3]);
        Measure(shape < 3);
        Draw(&h.office);
        line = Find(L"Jobs: 3, lowest fill: Covered w");
        const bool ok = line && wcsstr(line->text, L"... (Food, 10%, 1 trips)") && NothingOverlaps("long job");
        if (!ok) printf("  shape %d: %ls\n", shape, line ? line->text : L"no line");
        one = one && ok;
    }
    SetDpi(1.0f);
    Measure(true);
    CheckOf("a_long_name_leaves_the_%s_routes_on_one_row", trains, one);

    // Two months later: a route nobody drives any more is left out, until there is no other.
    for (int i = 0; i < JOB_RECENT_DAYS + 1; ++i) h.Run(4);
    Draw(&h.office);
    const bool all = Shown(L"Jobs: 3, lowest fill");
    h.Trip(0, &h.silo, &h.shop, CLOTHES, 5.0f);
    Draw(&h.office);
    CheckOf("old_%s_routes_make_room_for_new_ones", trains, all && Shown(L"Jobs: 1, lowest fill: Grocery store (Clothes, 50%, 1 trips)"));
    // Nobody can say how full; and the tickets are off.
    h.Build(trains ? "JobPlainRail" : "JobPlainRoad", trains);
    for (int i = 0; i < 2; ++i) At<void*>(trains ? &h.wagons[0][i] : &h.engines[0], PF_V_TYPE) = &h.broken;
    h.NextDay(); h.NextDay();
    h.Trip(0, &h.silo, &h.shop, FOOD, 5.0f);
    Draw(&h.office);
    const bool plain = Shown(L"Jobs: 1, 1 trips");
    g_statsRuntimeFeatures.doJobTickets = 0;
    Draw(&h.office);
    g_statsRuntimeFeatures.doJobTickets = 1;
    CheckOf("%s_routes_of_unknown_loads_are_only_counted", trains, plain && Drew() && !Shown(L"Jobs"));
}

// --- from the panel of an office to its tickets in the dashboard -------------------------------------
// The window is installed on the bytes the frame of the republic ends with, and drawn by its own hook.
// How it looks after its mouse and its keys is dashboard_harness.cpp's.
bool OverlayContext(DashboardContext* out)
{
    *out = { g_load + g_loadAhead, -1, 0 }; // no calendar: every day on record is recent
    return g_settled;
}
void NoClipping(void*, float, float, float, float) {}
void Overlay(bool on)
{
    memcpy(g_image + DB_FRAME_CHECK, Dash::kFrameEnd, sizeof(Dash::kFrameEnd));
    DashboardConfig config = {};
    config.enabled = on;
    config.hotkey = VK_F8;
    config.maxRows = 12;
    config.context = OverlayContext;
    config.buildingsBeginOffset = 0x11BB8;
    config.buildingsEndOffset = 0x11BC0;
    static void* standing[] = { &g_haulage.office, &g_haulage.spare, &g_office, &g_rail };
    SetVector(g_image, DB_GAME + config.buildingsBeginOffset, standing, 4, sizeof(void*));
    DashboardInit(&g_testHost, g_image, &config);
    DashboardSetDrillDown(StatsJobTicketLine);
    DashboardInstall();
    g_panelEndDraw = FakeEndDraw; g_printAllTexts = FakePrintAll; g_panelBeginDraw = FakeBeginDraw;
    g_panelSetClipping = NoClipping; g_basicTechnique = "Basic";
}
// One frame with nothing in it but the dashboard.
void DrawOverlay()
{
    InterlockedExchange(&g_tooltipTopLayer, 1);
    Begin();
    Dash::FrameEndHook(g_image + P_PANEL2D);
    InterlockedExchange(&g_tooltipTopLayer, 0);
}
void ClickAt(House* house, float x, float y)
{
    g_clickX = x; g_clickY = y;
    Draw(house);
    g_clickX = g_clickY = -1.0f;
}
const wchar_t* ButtonText() { return g_language[0] == 'r' ? L"\x0420\x0435\x0439\x0441\x044B" : L"Tickets"; }
const DrawnText* Button() // the word on it alone, not a line that has it too
{
    for (int i = 0; i < g_textCount; ++i)
        if (!g_texts[i].tooltip && !wcscmp(g_texts[i].text, ButtonText())) return &g_texts[i];
    return NULL;
}

void JobDashboard(bool trains)
{
    Haulage& h = g_haulage;
    h.Build(trains ? "JobBoardRail" : "JobBoardRoad", trains);
    Away();
    h.NextDay(); h.NextDay();
    At<int>(g_image, P_SCREEN_HEIGHT) = 1080;
    Overlay(true);
    Draw(&h.office);
    const bool none = Drew() && !Button(); // nothing to open yet
    for (int i = 0; i < 3; ++i) h.Trip(i, &h.depot, &h.shop, FOOD, 9.0f);
    for (int i = 0; i < 2; ++i) h.Trip(i, &h.silo, &h.shop, PLANTS, 2.4f);
    h.Trip(0, &h.silo, &h.depot, FOOD, 9.0f);
    h.NextDay();
    Draw(&h.office);
    const DrawnText* line = Find(L"Jobs: 3, lowest fill:");
    const DrawnText* button = Button();
    const bool beside = line && button && fabsf(line->y - button->y) < 1.0f && line->x + line->width < button->x - 8.0f && NothingOverlaps("tickets");
    CheckOf("the_%s_panel_has_a_button_beside_its_routes", trains, none && beside);

    // Anywhere on it, and not beside it.
    const float left = button ? button->x - 8.0f : 0.0f, right = button ? button->x + button->width + 8.0f : 0.0f, middle = button ? button->y + 11.0f : 0.0f;
    ClickAt(&h.office, left - 18.0f, middle);
    bool opens = beside && !DashboardIsOpen();
    for (float x = left + 3.0f; x < right; x += (right - left - 6.0f) / 2.0f)
    {
        ClickAt(&h.office, x, middle);
        opens = opens && DashboardIsOpen() && Dash::g_tab == DASHBOARD_TAB_LOGISTICS && Dash::g_detail == &h.office;
        Dash::Close();
    }
    ClickAt(&h.office, (left + right) * 0.5f, middle);
    DrawOverlay();
    // The one with trips that were not full first, then the busier of the others. Nothing to turn a page for.
    const DrawnText* part = Find(L"Grocery store");
    const DrawnText* busy = Find(L"Food \x00B7 3 trips");
    const DrawnText* once = Find(L"Covered warehouse");
    const DrawnText* figures = Find(L"Grain \x00B7 2 trips");
    CheckOf("the_button_opens_the_tickets_of_the_%s_office", trains, opens && DashboardIsOpen() && part && figures &&
            Shown(trains ? L"Distribution Office Rail (R0001)" : L"Distribution Office Small (D0001)") && Shown(L"Page 1/1"));
    CheckOf("%s_tickets_are_listed_with_their_figures", trains, part && busy && once && figures && part->y < busy->y && busy->y < once->y &&
            figures->y == part->y && figures->x > part->x + part->width && Shown(L"Food \x00B7 3 trips") &&
            Shown(L"Food \x00B7 1 trip") && Shown(L"90%") && Shown(L"24%") && Shown(L"9.0") && Shown(L"2.4") &&
            Shown(L"2.5") && Shown(L"3 / 0") && Shown(L"1 / 0") && Shown(L"0 / 2"));
    Dump(trains ? "tickets_rail" : "tickets_road");
    static Assignment shop;
    Assign(&h.office, 0, &shop, &h.shop, false, true);
    wcscpy_s((wchar_t*)(h.shop.bytes + 0x114), 128, L"Market Square");
    DrawOverlay();
    const DrawnText* market = Find(L"Market Square");
    if (market) PointAt(market->x + 5.0f, market->y + 5.0f);
    DrawOverlay();
    CheckOf("the_%s_dashboard_prefers_live_titles", trains, market && Shown(L"From: Big grain silo"));
    Away();
    At<wchar_t>(&h.shop, 0x114) = 0;
    // Another load, on its way or already there, before a tick has told the tickets of it. The office is where it
    // was, and so is its window.
    const auto nothing = [&] {
        DrawOverlay();
        const int rows = Dash::g_tables[Dash::g_shown].count, oldDetail = Shown(L"Grocery store") || Shown(L"Covered warehouse") || Dash::g_detail;
        Draw(&h.office);
        const int oldPanel = Shown(L"Jobs"), button = Button() != NULL;
        if (rows || oldDetail || oldPanel || button) printf("  rows=%d oldDetail=%d oldPanel=%d button=%d\n", rows, oldDetail, oldPanel, button);
        return !rows && !oldDetail && !oldPanel && !button && DashboardIsOpen();
    };
    g_loadAhead = 2;
    bool early = nothing();
    g_loadAhead = 0;
    DashboardOpenForBuilding(&h.office, DASHBOARD_TAB_LOGISTICS);
    DrawOverlay();
    early = early && Shown(L"Grocery store");
    g_settled = false;
    early = nothing() && early;
    CheckOf("before_its_first_tick_a_load_shows_no_%s_tickets", trains, early);
    h.Still(0.0);
    DrawOverlay();
    const bool gone = !Shown(L"Grocery store") && !Shown(L"Covered warehouse") && DashboardIsOpen();
    g_settled = true;
    Open(h.Today());
    // The list behind it: the office, by its kind, with a way back to the tickets. The other has none.
    DashboardOpenForBuilding(&h.spare, DASHBOARD_TAB_LOGISTICS);
    DrawOverlay();
    const Dash::Table* table = &Dash::g_tables[Dash::g_shown];
    int kinds = 0;
    for (int i = 0; i < table->count; ++i) kinds += !wcscmp(table->rows[i].cells[0], trains ? L"Rail DO" : L"Truck DO");
    int buttons = 0;
    for (int i = 0; i < Dash::g_hitCount; ++i) buttons += Dash::g_hits[i].kind == Dash::HIT_JOBS && Dash::g_hits[i].building == &h.office;
    CheckOf("the_%s_office_is_in_the_list_with_its_jobs", trains, gone && kinds == 2 && table->count == 2 && buttons == 1 &&
            Dash::g_hitCount && !Dash::g_detail);

    // Without the dashboard there is no button, and the line and its tooltip are what they were.
    bool plain = true;
    for (int how = 0; how < 3; ++how) // switched off, stood down after a fault, and no control to click on
    {
        Overlay(how != 0);
        if (how == 1) Dash::StandDown("a test");
        if (how == 2) g_interactionEnabled = -1;
        Draw(&h.office);
        line = Find(L"Jobs: 3, lowest fill: Grocery store (Grain, 24%, 2 trips)");
        plain = plain && line && !Button() && NothingOverlaps("no button");
        ClickAt(&h.office, (left + right) * 0.5f, middle);
        plain = plain && !DashboardIsOpen();
        PointAt(line ? line->x + 40.0f : 0.0f, line ? line->y + 5.0f : 0.0f);
        Draw(&h.office);
        plain = plain && Told(L"Grocery store, Grain (from Big grain silo): 2 trips");
        Away();
        g_interactionEnabled = 1;
    }
    CheckOf("without_a_dashboard_the_%s_panel_has_no_button", trains, plain);
    Overlay(false);
    At<int>(g_image, P_SCREEN_HEIGHT) = 4000;
}

// The tickets of both kinds of office at every scale, from the panel and in the window, in both languages.
void JobLayout()
{
    static const float scales[3] = { 1.0f, 1.5f, 2.0f };
    BuildSeason(200, 187, 201);
    ManyJobs(&g_office, &g_trucks[3], NULL);
    ManyJobs(&g_rail, &g_engines[3], g_wagons[3]);
    Overlay(true);
    bool panels = true, windows = true;
    int told = 0;
    for (int shape = 0; shape < 12; ++shape)
        for (int i = 0; i < 2; ++i)
        {
            House* const house = i ? &g_rail : &g_office;
            char name[64];
            sprintf_s(name, "tickets_%s_%d", i ? "rail" : "road", shape);
            Away();
            SetDpi(scales[shape % 3]);
            Measure(shape < 6); // asking the font, and without it
            At<int>(g_image, P_SCREEN_HEIGHT) = 4000;
            Select(house, 6);
            Draw(house);
            const DrawnText* button = Button();
            panels = button && NothingOverlaps(name) && panels;
            if (!button) { printf("  %s: no button\n", name); continue; }
            ClickAt(house, button->x + button->width * 0.5f, button->y + 11.0f * g_dpiNow);
            At<int>(g_image, P_SCREEN_WIDTH) = shape / 3 & 1 ? 1280 : 1920;
            At<int>(g_image, P_SCREEN_HEIGHT) = shape / 3 & 1 ? 720 : 1080;
            DrawOverlay();
            Dump(name);
            const float x = Dash::g_x, y = Dash::g_y, right = x + Dash::g_width, bottom = y + Dash::g_height;
            int figures = 0, cut = -1;
            const int count = g_textCount;
            bool fits = DashboardIsOpen() && Dash::g_detail == house;
            for (int a = 0; a < count; ++a)
            {
                const DrawnText* text = &g_texts[a];
                if (wcschr(text->text, 0xB7)) // cargo and number of trips
                {
                    ++figures;
                    fits = fits && (Dash::g_width / g_dpiNow >= 904 || g_texts[a - 1].y < text->y) && (shape >= 6 || RouteCanBeRead(text)) && !wcsstr(text->text, L"...") && !wcsncmp(text->text, L"Food \x00B7 ", 7);
                }
                else if (cut < 0 && text->y > y + 80.0f * g_dpiNow && wcsstr(text->text, L"...")) cut = a;
                if (text->x < x || text->x + text->width > right + 0.5f || text->y < y || text->y + text->height > bottom)
                { fits = false; printf("  %s: outside: %ls\n", name, text->text); }
                for (int b = a + 1; b < count; ++b)
                {
                    const DrawnText* other = &g_texts[b];
                    if (text->x + text->width <= other->x + 0.5f || other->x + other->width <= text->x + 0.5f ||
                        text->y + text->height * 0.8f <= other->y || other->y + other->height * 0.8f <= text->y) continue;
                    fits = false; printf("  %s: over another: %ls\n", name, text->text);
                }
            }
            if (figures < (Dash::g_pages > 1 ? 4 : 6)) { fits = false; printf("  %s: %d tickets, open %d\n", name, figures, DashboardIsOpen()); }
            if (cut >= 0) // a route that is cut is told whole at the cursor
            {
                wchar_t prefix[9];
                wcsncpy_s(prefix, g_texts[cut].text, 8);
                PointAt(g_texts[cut].x + 5.0f, g_texts[cut].y + 5.0f);
                DrawOverlay();
                wchar_t whole[1024] = {};
                for (int a = count; a < g_textCount; ++a)
                {
                    wcscat_s(whole, 1024, g_texts[a].text);
                    if (g_texts[a].x < 0.0f || g_texts[a].x + g_texts[a].width > At<int>(g_image, P_SCREEN_WIDTH) || g_texts[a].y < 0.0f ||
                        g_texts[a].y + g_texts[a].height > At<int>(g_image, P_SCREEN_HEIGHT)) fits = false;
                }
                if (!wcsstr(whole, prefix) || !wcschr(whole, L'%') || wcsstr(whole, L"...")) { fits = false; printf("  %s: told '%ls'\n", name, whole); }
                ++told;
            }
            if (!fits) printf("  %s does not fit\n", name);
            windows = windows && fits;
            Dash::Close();
        }
    Away();
    SetDpi(1.0f);
    Measure(true);
    Overlay(false);
    At<int>(g_image, P_SCREEN_WIDTH) = 1920;
    At<int>(g_image, P_SCREEN_HEIGHT) = 4000;
    Check("the_button_has_a_place_at_every_scale", panels);
    Check("tickets_fit_the_window_at_every_scale", windows && told > 2);
}

// Every panel in the window the game really gives it, with the widths of the game's font: 200 and
// 3200 days, ordinary and very long figures, three scales, with the font's own measure and without,
// and the mouse on every line of text and in every chart, up to its right end.
void Layout()
{
    static House* const houses[9] = { &g_shop, &g_school, &g_farm, &g_plant, &g_office, &g_stand, &g_services, &g_yard, &g_rail };
    static const float scales[3] = { 1.0f, 1.5f, 2.0f };
    bool aligned = true;
    bool texts = true, frame = true, screen = true, smaller = false, rows = false, normal = true;
    int boxes = 0;
    char name[96];
    for (int season = 0; season < 3; ++season)
    {
        g_big = season == 2;
        BuildSeason(season == 1 ? 3200 : 200, 59, season == 1 ? 195 : 201);
        ManyJobs(&g_office, &g_trucks[3], NULL);
        ManyJobs(&g_rail, &g_engines[3], g_wagons[3]);
        wchar_t basis[64];
        StatsFormat(basis, 64, STATS_TEXT_LATEST_AVERAGE, season == 1 ? L"64" : L"4");
        for (int shape = 0; shape < 6; ++shape)
        {
            SetDpi(scales[shape % 3]);
            Measure(shape < 3);
            for (int i = 0; i < 9; ++i)
                for (int preset = 4; preset <= 6; preset += 2)
                {
                    sprintf_s(name, "layout_%d_%.1f_%d_%d_%d", season, g_dpiNow, shape < 3, i, preset);
                    Away();
                    Select(houses[i], preset, 59, 89);
                    Draw(houses[i]);
                    Dump(name);
                    texts = NothingOverlaps(name) && Drew() && texts;
                    const float left = At<float>(g_window, W_X) - 275.0f * g_dpiNow;
                    aligned &= g_controlCount && fabsf(g_controls[0].x - (left - 20 * g_dpiNow)) < 0.01f;
                    static float lines[64];
                    int count = 0;
                    for (int t = 0; t < g_textCount; ++t)
                    {
                        const DrawnText* text = &g_texts[t];
                        if (fabsf(text->x - left) > 0.5f || count >= 64) continue;
                        lines[count++] = text->y;
                        // A caption ends in what its figure is of. Ordinary ones need no smaller letters.
                        if (shape >= 3 || !text->small || !wcsstr(text->text, basis)) continue;
                        if (g_big) smaller = true;
                        else { normal = false; printf("  %s: small: %ls\n", name, text->text); }
                    }
                    rows = rows || (g_big && houses[i] == &g_stand && count > 2 && lines[2] - lines[1] < 20.0f * g_dpiNow);
                    // Content scrolls vertically, never sideways. Even at 2x on a 720p display
                    // where the window frame itself is wider than the screen, the text fits.
                    static const int widths[] = { 1280, 1920 };
                    for (int width : widths)
                    {
                        At<int>(g_image, P_SCREEN_HEIGHT) = width * 9 / 16;
                        Draw(houses[i], width);
                        texts = NothingOverlaps(name) && Drew() && texts;
                        for (int t = 0; t < g_textCount; ++t)
                            if (g_texts[t].x < 0 || g_texts[t].x + g_texts[t].width > width) texts = false;
                    }
                    At<int>(g_image, P_SCREEN_HEIGHT) = 4000;
                    if (preset == 6 ? shape != 0 : shape > 3) continue;
                    // On the text and in the chart. 1670 at DPI 1 is 445 into the line.
                    static const float across[4] = { 445.0f, 2.0f, 445.0f, 521.0f }, down[4] = { 5.0f, 50.0f, 50.0f, 50.0f };
                    for (int line = 0; line < count; ++line)
                        for (int at = 0; at < 4; ++at)
                        {
                            PointAt(left + across[at] * g_dpiNow, lines[line] + down[at] * g_dpiNow);
                            Draw(houses[i]);
                            if (!g_texts[g_textCount - 1].tooltip) continue;
                            ++boxes;
                            texts = InsideTheFrame(name) && texts;
                            frame = BoxInside(name, FrameLeft(), FrameRight()) && frame;
                            screen = BoxInside(name, 0.0f, 1920.0f) && screen;
                        }
                }
        }
    }
    g_big = false;
    // The shipped copy is now short enough even with very large numbers. A custom
    // translation can still reach the scrollbar: draw one through the same panel.
    UtilityPanel custom = {};
    custom.loadState = custom.logicalId = custom.generation = 1;
    custom.interactionDomain = 9;
    custom.title = L"Power plant history - electricity fed to the grid (last 64-day averages)";
    custom.summary = L"Latest day: 12345678.9 MWh delivered, average of the last 64 days: 12345678.9 MWh";
    custom.summaryKey = TT_POWER_ELECTRICITY;
    Away();
    for (int shape = 0; shape < 6; ++shape)
    {
        SetDpi(scales[shape % 3]);
        Measure(shape < 3);
        ShowHouse(&g_plant);
        DrawUtilityPanel(NULL, g_window, &custom, g_font[0], At<float>(g_window, W_X) + At<float>(g_window, W_OFFX), 600.0f, g_dpiNow);
        texts = NothingOverlaps("custom") && texts;
        smaller = smaller || (g_textCount && g_texts[0].small);
        rows = rows || (g_textCount == 3 && g_texts[2].y > g_texts[1].y);
    }
    SetDpi(1.0f);
    Measure(true);
    Away();
    printf("  %d tooltips\n", boxes);
    Check("history_buttons_share_the_factory_margin", aligned);
    Check("every_text_ends_before_the_scrollbar", texts);
    Check("ordinary_captions_are_in_the_panel_font", normal);
    Check("a_long_caption_is_in_smaller_letters", smaller);
    Check("a_long_summary_takes_two_rows", rows);
    Check("every_tooltip_is_inside_the_frame", frame && boxes > 2000);
    Check("every_tooltip_is_on_the_screen", screen && boxes > 2000);

    // The older panels hang their tooltips on the same box. Each of the fourteen, at the right edge, with
    // the longest text of its own and the window in the middle, over either side, and nearly off it.
    static const struct { int domain; const char* key; } all[] = {
        { TT_DOMAIN_STATION, STATION_FLOW_NAME_SERVED }, { TT_DOMAIN_STORAGE, TT_STORAGE_SUMMARY }, { TT_DOMAIN_FACTORY, TT_FACTORY_LIMIT },
        { TT_DOMAIN_MINE, TT_MINE_EXTRACTION }, { TT_DOMAIN_HEAT, TT_HEAT_GENERATED }, { TT_DOMAIN_WATER, TT_WATER_PROCESSED },
        { TT_DOMAIN_POWER, TT_POWER_ELECTRICITY }, { TT_DOMAIN_SERVICE, TT_SERVICE_GOODS }, { TT_DOMAIN_FARM, TT_FARM_GROWTH },
        { TT_DOMAIN_OFFICE, TT_OFFICE_GONE }, { TT_DOMAIN_TRASH, TT_TRASH_GENERATED }, { TT_DOMAIN_TECHNICAL, TT_TECHNICAL_PARKED },
        { TT_DOMAIN_CONSTRUCTION, TT_CONSTRUCTION_FULL }, { TT_DOMAIN_RAIL, TT_RAIL_LOAD } };
    static_assert(sizeof(all) / sizeof(all[0]) == TT_DOMAIN_COUNT, "a domain is not looked at");
    static const float middles[4] = { 1500.0f, 960.0f, 100.0f, 1850.0f }, places[3] = { 0.05f, 0.5f, 0.95f };
    bool every = true;
    for (int shape = 0; shape < 6; ++shape)
        for (const auto& one : all)
            for (const float middle : middles)
            {
                SetDpi(scales[shape % 3]);
                Measure(shape < 3);
                PlaceWindow();
                At<float>(g_window, W_X) = middle;
                At<float>(g_window, W_FRAME_HEIGHT) = At<float>(g_window, W_FRAME_MAX) = 6000.0f;
                const float from = FrameLeft() > 0.0f ? FrameLeft() : 0.0f, to = FrameRight() < 1920.0f ? FrameRight() : 1920.0f;
                for (const float across : places)
                {
                    Begin();
                    PointAt(from + (to - from) * across, 655.0f);
                    const float scroll = TooltipBeginFrame(g_window, one.domain, true, NULL);
                    TooltipHitTest(one.domain, one.key, L"Gravel", 0.0f, 600.0f, 1920.0f, 700.0f);
                    TooltipEndFrame(g_window, g_dpiNow, g_font[0], 0.0f, scroll);
                    sprintf_s(name, "domain_%d_%.0f_%.1f", one.domain, middle, g_dpiNow);
                    if (BoxInside(name, from, to)) continue;
                    if (!g_textCount) printf("  %s: no tooltip\n", name);
                    every = false;
                }
            }
    SetDpi(1.0f);
    Measure(true);
    Away();
    Check("every_domain_keeps_its_tooltip_in_sight", every);
}

// Compare to the actual mode-2 panel and BMFont advances, not the plugin's
// centering helper. Keep the native clicks and catch overdraw of the scrollbar.
void PanelDossier()
{
    bool centered = true, contained = true, bars = true, names = true;
    BuildSeason(20, 187, 201);
    Select(&g_office, 4, 181, 200);
    const float scales[] = { 0.75f, 1.0f, 1.5f, 2.0f };
    for (float dpi : scales)
        for (int armed = 0; armed < 2; ++armed)
        {
            Away(); SetDpi(dpi); Measure(armed != 0);
            Draw(&g_office);
            const float left = At<float>(g_window, W_X) - dpi * 275.0f;
            auto at = [&](const wchar_t* label, float x, float y) {
                const DrawnText* text = Find(label);
                const float h = floorf((text && text->small ? 17 : 22) * dpi + 0.5f);
                return text && fabsf(text->x + text->width / 2 - x) < 1.5f &&
                       fabsf(text->y + h / 2 - y) < 1.0f;
            };
            centered &= at(L"Distribution history", left + dpi * 561.5f / 2, 600 + dpi * 31);
            const DrawnText* vehicles = Find(L"Vehicles out  ");
            bool fill = false;
            for (int i = 0; i < g_lineCount; ++i)
            {
                const Line& line = g_lines[i];
                contained &= line.x0 <= left + dpi * 561.5f && line.x1 <= left + dpi * 561.5f;
                // Three of the four vehicles out, latest day. The bar lives between the axis labels.
                if (vehicles && line.x0 == left && line.x1 == left + dpi * 33 &&
                    fabsf(line.y0 - vehicles->y - dpi * 52) < 0.5f) fill = true;
            }
            bars &= fill;
            contained &= NothingOverlaps("dossier");
            Begin();
            ChartInteractionState state = {};
            state.datePreset = 1; state.seriesPage = 1;
            DrawDateRangeControls(NULL, g_window, &state, NULL, 0, YEAR * 365, YEAR * 365 + 200,
                                  g_font[1], left, 600, dpi);
            DrawStoragePager(NULL, g_window, &state, 15, 5, g_font[1], left, 600 + dpi * 170, dpi);
            DrawTextButton(NULL, g_window, g_font[1], left + dpi * 400, 600 + dpi * 170, dpi * 100, dpi, L"Tickets");
            centered &= at(L"This month", left + dpi * 45.5f, 600 + dpi * 13.5f) &&
                        at(L"Last month", left + dpi * 140.5f, 600 + dpi * 13.5f) &&
                        at(L"<", left, 600 + dpi * 180) && at(L">", left + dpi * 200, 600 + dpi * 180) &&
                        at(L"Tickets", left + dpi * 450, 600 + dpi * 183.5f);
            contained &= NothingOverlaps("dossier buttons");

            // A name wider than the frame and the tooltip line buffer: every
            // letter survives wrapping even with no spaces and no CalcRect.
            wchar_t name[220];
            wmemset(name, L'W', 210); name[210] = 0;
            Begin();
            PanelLabel(g_font[1], left, 600, 200 * dpi, 24 * dpi, dpi, PANEL_DATA_COLOUR, name);
            names &= Shown(L"...") && InsideTheFrame("clipped name");
            PointAt(left + 10, 605);
            float scroll = TooltipBeginFrame(g_window, TT_DOMAIN_OFFICE, true, NULL);
            TooltipHitTest(TT_DOMAIN_OFFICE, TT_OFFICE_GONE, NULL, left, 600, left + dpi * 200, 625);
            TooltipList(TT_OFFICE_GONE, name);
            TooltipEndFrame(g_window, dpi, g_font[0], 0, scroll);
            int seen = 0;
            for (int i = 0; i < g_textCount; ++i)
                if (g_texts[i].tooltip && g_texts[i].text[0] == L'W') seen += (int)wcsspn(g_texts[i].text, L"W");
            names &= seen == 210 && BoxInside("long name", FrameLeft(), FrameRight());
        }
    SetDpi(1.0f); Measure(true); Away();
    Check("mode_two_dossier_is_centered", centered);
    Check("mode_two_dossier_avoids_the_scrollbar", contained);
    Check("the_office_fill_bar_tracks_vehicles", bars);
    Check("unbroken_names_survive_hover", names);

    // A live snapshot: both kinds of office serve the same named grocery.
    wcscpy_s((wchar_t*)(g_shop.bytes + PF_B_NAME), 128, L"Market 100% East");
    House* offices[] = { &g_office, &g_rail };
    bool known = true, advice = true;
    for (int stock = 1; stock >= 0; --stock)
    {
        g_store.entries[0][0].a = stock ? 50.0f : 0.0f;
        Tick(YEAR * 365 + 202 + (1 - stock), 1.0);
        for (House* office : offices)
        {
            Away(); Select(office, 4, 181, 200); Draw(office);
            const DrawnText* label = Find(L"Empty goods  ");
            PointAt(label ? label->x + 12 : 0, label ? label->y + 4 : 0);
            Draw(office);
            known &= Told(L"Market 100% East: Food") && Told(L"Empty destinations now:") && !Told(L"July");
            advice &= Told(L"Sources had stock") == !!stock && Told(L"add vehicles or check traffic") == !!stock;
        }
    }
    Check("both_offices_name_their_empty_destinations", known);
    Check("only_stocked_sources_suggest_more_vehicles", advice);
    Away();
}

// Definition names may be truncated even when the translation files are valid.
void SurrogateWrap()
{
    wchar_t lines[4][TT_LINE_CAP];
    auto wraps = [&](const wchar_t* input, const wchar_t* expected) {
        void* fonts[] = { g_font[0], NULL };
        for (void* font : fonts)
            if (WrapTooltipMeasured(input, font, 512, lines, 4, NULL, 20) != 1 ||
                wcscmp(lines[0], expected)) return false;
        return true;
    };
    const wchar_t pair[] = L"\u6C34\xD83D\xDE00 ok";
    Check("wrap_keeps_whole_emoji_after_cjk", wraps(pair, pair));
    Check("wrap_skips_lone_high_between_spaces", wraps(L"ab \xD83D x", L"ab x"));
    Check("wrap_advances_past_lone_high_after_cjk",
          wraps(L"\u6C34\xD83D x", L"\u6C34 x") && wraps(L"\u6C34\xD83D", L"\u6C34") &&
          wraps(L"\u6C34\xD83D\u6C34", L"\u6C34\u6C34"));
}

// The small traces are above the game's own rows. Read actual tooltip text, not the
// latest caption or a value taken directly from the helper that chose the point.
void SparklineHovers()
{
    const StatsRuntimeFeatures saved = g_statsRuntimeFeatures;
    g_statsRuntimeFeatures.factoryTooltips = g_statsRuntimeFeatures.heatTooltips = 1;
    g_statsRuntimeFeatures.heatRender = 1;
    g_statsRuntimeFeatures.fullChart = 0;
    OpenWindow(FACTORY_TYPE);
    StatsRenderFactoryRef mill = {};
    mill.building = g_building;
    mill.loadState = 711; mill.logicalId = 11; mill.generation = 1;
    mill.outputCount = 2;
    mill.primaryOutputKey = mill.outputs[1].resourceKey = 42;
    mill.primaryOutputUnit = mill.outputs[1].unitKind = STATS_UNIT_VOLUME;
    StatsRenderResetHistory(mill.loadState);
    StatsRenderPublishFactories(&mill, 1);
    StatsRenderDailyFrame frames[3] = {};
    for (int i = 0; i < 3; ++i)
    {
        StatsRenderDailyFrame& day = frames[i];
        day.year = 1984; day.day = i == 0 ? 0 : i == 1 ? 2 : 10;
        day.outputCount = 2;
        day.outputs[0].quantity = 99.0f;
        day.outputs[1].descriptorSlot = 1;
        day.outputs[1].quantity = i == 0 ? 0.00025f : i == 1 ? 12.375f : 8.5f;
        StatsRenderPublishFrame(&mill, &day);
    }
    auto factory = [](float x, float y) { PointAt(x, y); Begin(); DrawFactorySparkline(NULL, g_window); };
    factory(-1, -1);
    const DrawnText* output = Find(L"Output");
    const float base = At<float>(g_window, W_X) + At<float>(g_window, W_OFFX);
    const float x = base + 665 - 130 - 130, y = output ? output->y : 0.0f;
    // At DPI 1 the title starts at 105 and the graph at 135. No horizontal
    // separator (or title band) should be submitted above the trace.
    bool plain = output && g_lineCount > 0;
    for (int i = 0; i < g_lineCount; ++i)
        if (g_lines[i].y0 < 135 && g_lines[i].y0 == g_lines[i].y1) plain = false;
    Check("compact_output_has_no_rule", plain);
    // Day 2 of a ten-day span is 20% across the trace, NOT halfway across.
    factory(x + 26, y + 50);
    const bool daily = Told(L"3. January 1984: 12.375 m3/day");
    factory(x + 26, y + 4);
    Check("factory_spark_tracks_the_primary_output_by_date", daily && g_ttHave && !Told(L"January"));
    g_statsRuntimeFeatures.fullChart = 1;
    ChartInteractionState* state = FindChartInteraction(mill.loadState, mill.logicalId, mill.generation, 1);
    state->expanded = 1;
    factory(-1, -1);
    const DrawnText* title = Find(L"Modeled primary output");
    factory(base + 30 + 42 + 96, title ? title->y + 55 : 0.0f);
    Check("factory_live_fallback_tracks_the_same_point", Told(L"3. January 1984: 12.375 m3/day"));

    // A selected 202-day range (four-day bins) in a much longer archive. Both
    // edges are clipped. Only two days of each edge measured the product.
    StatsRenderHistoryRequest request = {};
    StatsRenderTakeHistoryRequest(&request); // the initial unfiltered request
    state->expanded = 0;
    const int start = 1984 * 365;
    frames[0].day = 1; frames[1].day = 4; frames[2].day = 200;
    for (auto& frame : frames) { frame.observedDays = 3; frame.outputs[1].observedDays = 2; }
    const bool answered = PublishHistoryRequest(state, &mill, start + 1, start + 202) &&
        StatsRenderTakeHistoryRequest(&request) &&
        StatsRenderReplaceHistory(&request, start - 800, start + 300, frames, 3) == STATS_HISTORY_REPLACE_APPLIED;
    factory(x, y + 50);
    const bool first = Told(L"2. January 1984 - 4. January 1984: avg 0.00025 m3/day (2 of 3 days recorded)");
    factory(x + 130, y + 50);
    Check("factory_spark_uses_the_returned_bins_and_product_coverage", answered && first &&
          Told(L"20. July 1984 - 22. July 1984: avg 8.5 m3/day (2 of 3 days recorded)"));
    StatsRenderPublishFactories(NULL, 0);
    StatsRenderResetHistory(0);

    OpenWindow(HEAT_PLANT_TYPE);
    g_sparkHeat.building = g_building;
    g_sparkHeat.loadState = 711; g_sparkHeat.logicalId = 12; g_sparkHeat.generation = 1;
    for (int i = 0; i <= 202; ++i)
    {
        HeatRenderDay day = {};
        day.year = 1984; day.day = i; day.generatedValid = i != 201; day.generatedGJ = i * 0.25;
        HeatSpanRingAdd(&g_sparkHeat.span, &day);
        if (i >= 199) g_sparkHeat.days[g_sparkHeat.dayCount++] = day;
    }
    auto heat = [](float at, float top) { PointAt(at, top); Begin(); DrawHeatHistory(NULL, g_window); };
    heat(-1, -1);
    title = Find(L"Heat generated");
    const float left = At<float>(g_window, W_X) + At<float>(g_window, W_OFFX) + 665 - 130 - 130;
    const float top = title ? title->y + 50 : 0.0f;
    heat(left + 130, top);
    Check("heat_spark_uses_the_entire_ring_before_refilling_the_lanes",
          Told(L"20. July 1984 - 22. July 1984: avg 50.25 GJ/day (2 of 3 days recorded)"));
    g_sparkHeat.span = {};
    heat(left, top);
    const bool valid = Told(L"19. July 1984: 49.75 GJ/day");
    heat(left + 130 * 2.0f / 3.0f, top);
    Check("heat_spark_distinguishes_daily_values_from_gaps", valid && Told(L"21. July 1984: no full day data"));
    g_sparkHeat = {};
    g_statsRuntimeFeatures = saved;
    Away();
}

// A reactor whose power nobody wants: 40 kg of fuel a workday, and then 250 g.
void PartLoad()
{
    NewTown("PartLoad");
    static const int electric[] = { ELECTRIC }, nuclear[] = { NUCLEAR };
    InitType(&g_plantType, "powerplant_nuclear_single", PF_POWER_PLANT, 40, 20);
    SetRecipe(&g_plantType, &g_recipe, 1, electric, 1, nuclear);
    Place(&g_plant, &g_plantType, 1.0f);
    Staff(&g_plant, 30, 15);
    Shelf(&g_plant, 0, 4, 3.0f); Stock(&g_plant, 0, NUCLEAR, 0.8f);
    Add(&g_plant, &g_made);
    const long long first = YEAR * 365 + 100;
    Open(first);
    for (int day = 0; day <= 21; ++day)
    {
        SetTransactions(&g_made, 1, ELECTRIC, 10.0, NUCLEAR, day < 11 ? 0.04 : 0.00025);
        Tick(first + day, 1.0);
    }
    Away();
    Draw(&g_plant);
    Check("a_reactor_at_part_load_burns_something",
          Shown(L"Fuel for ~3200 days: 0.80 t stored, 0.00025 t burned per day"));
    Select(&g_plant, 6);
    Draw(&g_plant);
    const DrawnText* fuel = Find(L"0.00025 t/day");
    const DrawnText* stock = Find(L"0.80 t ");
    Check("its_chart_says_how_much", fuel && stock && !Shown(L"0.000 t") && NothingOverlaps("part_load"));
    PointAt(fuel ? fuel->x + 58.0f + 464.0f : 0.0f, fuel ? fuel->y + 50.0f : 0.0f);
    Draw(&g_plant);
    bool told = Told(L": 0.00025 t/day");
    fuel = Find(L"0.00025 t/day");
    PointAt(fuel ? fuel->x + 58.0f + 464.0f / 20.0f : 0.0f, fuel ? fuel->y + 50.0f : 0.0f);
    Draw(&g_plant);
    Check("and_so_does_every_point_of_it", told && Told(L": 0.040 t/day"));
    Away();
    struct { double value; const wchar_t* text; } static const numbers[] = {
        { 0.0, L"0.0" }, { 12.5, L"12.5" }, { 1.0, L"1.0" }, { 0.8, L"0.80" }, { 0.04, L"0.040" },
        { 0.00025, L"0.00025" }, { 0.00001, L"0.00001" }, { 0.000004, L"<0.00001" } };
    bool right = true;
    for (const auto& number : numbers)
    {
        const TextNumber text = FineNumber(number.value);
        if (wcscmp(text, number.text) == 0) continue;
        printf("  %g is '%ls'\n", number.value, text.text);
        right = false;
    }
    Check("only_nothing_reads_as_nothing", right);
}

void Translated()
{
    bool clear = true;
    char name[96];
    static House* const houses[9] = { &g_shop, &g_school, &g_farm, &g_plant, &g_office, &g_stand, &g_services, &g_yard, &g_rail };
    static const int archives[2] = { 200, 3200 };
    for (int a = 0; a < 2; ++a)
    {
        BuildSeason(archives[a], 59, 195);
        Away();
        for (int i = 0; i < 9; ++i)
        {
            for (int preset = 4; preset <= 6; ++preset)
            {
                Select(houses[i], preset, 59, 89);
                Draw(houses[i]);
                sprintf_s(name, "translated_%d_%d_%d", archives[a], i, preset);
                Dump(name);
                clear = Drew() && NothingOverlaps(name) && clear;
            }
        }
    }
    Check("translated_panels_do_not_collide", clear && !Shown(L"history") && !Shown(L"workday"));
}
#include "wave9_water_test.h"
} // namespace

int main(int argc, char** argv)
{
    if (argc < 4) return 2;
    g_language = argv[2];
    if (argc > 4) fopen_s(&g_dump, argv[4], "wb");
    g_image = (unsigned char*)VirtualAlloc(NULL, 0xB00000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    static TsmHost host;
    host.apiVersion = TSM_API_VERSION;
    host.structSize = sizeof(host);
    host.exeBase = g_image;
    host.exeSize = 0xB00000;
    host.baseDir = argv[1];
    host.log = Log;
    host.readablePtr = Readable3;
    host.faultFilter = CountFault;
    host.configString = ConfigString;
    host.allocNear = AllocNear;
    g_testHost = host;
    g_testHost.baseDir = argv[3]; // the archives; the strings are read from argv[1]
    StatsRenderInit(&host, g_image, (void*)FakePrint, (void*)FakeGameText);
    StatsRenderSetSettledLoad(SettledLoad);

    static void* vtable[32];
    static void* texture[1] = { vtable };
    vtable[0x70 / 8] = (void*)FakeBind;
    At<void*>(g_image, P_RENDER_CONTEXT) = At<void*>(g_image, P_RENDER_STATE) =
        At<void*>(g_image, P_WHITE_TEXTURE) = texture;
    static void* fontTable[2];
    At<void*>(g_font[0], 0) = At<void*>(g_font[1], 0) = fontTable;
    At<void*>(g_image, P_PANEL_FONT) = g_font[0];
    At<void*>(g_image, P_AXIS_FONT) = g_font[1];
    At<int>(g_image, P_SCREEN_HEIGHT) = 4000;
    LoadFont(argv[1]);
    Measure(true);
    g_drawGraphSegment = FakeSegment;
    g_drawExpandControl = FakeExpand;
    g_printLeftNoArg = FakePrintNoArg;
    g_getMouseSolid = FakeMouse;
    g_mouseObject = texture;
    g_interactionEnabled = g_tooltipEnabled = 1;
    g_renderEnabled = 0; // the factory's own chart is wave2_panel_harness.cpp's
    g_statsRuntimeFeatures.fullChart = g_statsRuntimeFeatures.dateControls = 1;
    g_statsRuntimeFeatures.powerTooltips = g_statsRuntimeFeatures.serviceTooltips =
        g_statsRuntimeFeatures.farmTooltips = g_statsRuntimeFeatures.distributionTooltips =
        g_statsRuntimeFeatures.trashTooltips = g_statsRuntimeFeatures.technicalTooltips =
        g_statsRuntimeFeatures.constructionTooltips = g_statsRuntimeFeatures.railTooltips =
        g_statsRuntimeFeatures.doJobTickets = 1;
    SetDpi(1.0f);
    InitResources();
    InitCode();

    PanelFamilyConfig* config = &g_familyConfig;
    for (int family = 0; family < PANEL_FAMILIES; ++family) config->enabled[family] = 1;
    config->buildingTypeDescOffset = 0x318; config->typeDescTypeOffset = 0x368;
    config->positionXOffset = 0x3A0; config->positionZOffset = 0x3A8; config->completionOffset = 0x604;
    config->factorOffset = 0xDDC; config->workersBeginOffset = 0xBC0; config->workersEndOffset = 0xBC8;
    config->workersNeededOffset = 0xA1C; config->consumptionRecipesOffset = 0x898;
    config->productionRecipesOffset = 0x8C8; config->recipeEntrySize = 16;
    PanelFamiliesInit(&g_testHost, config);
    const bool jobs = DoJobTicketsInit(&g_testHost, true, config);
    InitDefinitions();
    Check("the_lanes_check_themselves", config->enabled[0] && config->enabled[1] && config->enabled[2] &&
          config->enabled[3] && config->enabled[4] && config->enabled[5] && config->enabled[6] &&
          config->enabled[7] && PanelFamiliesSelfTest(&g_testHost));
    Check("job_tickets_check_themselves", jobs && DoJobTicketsSelfTest(&g_testHost));

    if (strcmp(g_language, "en") != 0)
    {
        InstallUniversalPanelHook();
        Translated();
        Layout();
        JobLayout();
    }
    else
    {
        SurrogateWrap();
        SparklineHovers();
        Wave9WaterTest();
        ServiceValues();
        PowerValues();
        ConnectedFuel();
        FarmValues();
        OfficeValues();
        StuckVehicles();
        OfficePairs();
        RailValues();
        JobTrips(false);
        JobTrips(true);
        JobSources(false);
        JobSources(true);
        JobHistory(false);
        JobHistory(true);
        StandValues();
        StandGaps();
        StandWalks();
        TechnicalValues();
        LoadBands();
        ConstructionValues();
        ConstructionLife();
        Gaps();
        OverCap();
        Reload();
        StandReload();
        SuspendedOnLoad();
        FirstTickOfTheDay();
        IdsRunOut();
        Hook();
        Unsettled();
        Seasons();
        Panels();
        PanelDossier();
        PartLoad();
        JobPanels(false);
        JobPanels(true);
        JobDashboard(false);
        JobDashboard(true);
        JobLayout();
        SplitSums();
        Layout();
        HookFaults();
    }
    if (g_dump) fclose(g_dump);
    printf("RESULT %s failures=%d\n", g_failures ? "fail" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
