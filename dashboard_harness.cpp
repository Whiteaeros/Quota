// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// dashboard_harness.cpp - the window over the whole republic (stats_dashboard.cpp).
//
// The end of the game's frame is there with its own 48 bytes at its own offset, patched by the real
// installer and then executed. The input object is filled the way C3D_INPUT::RefreshData fills it
// (C3DDLL64 0x7B9D0: a press is a button held that was not held before), through the import the plugin
// patches, and on a thread of its own, as the game does: it draws on another one. The lanes of offices, stands, shops, farms and power plants are the real ones, with samples
// handed to them; heat, water, mines and stations are stood in for, as their collectors have tests of
// their own. The republic's factories come through the real render cache.
//
// What it does NOT cover: whether the addresses mean what they are used for
// (verify_rvas.py), and anything about pixels.
//
// usage: dashboard_harness DIRECTORY_WITH_plugins\stats_strings.ini en|ru SCRATCH_DIRECTORY [DUMP_FILE]

// The tickets are made up here, for the longest there can be. wave3_harness.cpp opens the window over
// real ones, by the button on the panel.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "stats_sample_range.h"

// Count the cheap axis-slot checks as well as all host readability queries.
static const void* g_axisSlot;
static int g_axisSamples;
static bool CountRange(const void* pointer, size_t bytes)
{
    if (pointer == g_axisSlot) ++g_axisSamples;
    return StatsSampleRange(pointer, bytes);
}
#define StatsSampleRange CountRange
#define DoJobTicketsCopySnapshot FakeTickets
#include "stats_render.cpp" // deliberate: reach the renderer's static state
#undef DoJobTicketsCopySnapshot
#undef StatsSampleRange

#include <stdarg.h>

StatsRuntimeFeatures g_statsRuntimeFeatures;

namespace
{
FARPROC FakeProcAddress(HMODULE, const char* name);
SHORT WINAPI FakeAsyncKey(int key);
HWND WINAPI FakeForeground();
DWORD WINAPI FakeWindowProcess(HWND, DWORD* process);
int FakeHeatAt(int index, HeatRenderBuilding* out, int maxDays);
int FakeWaterAt(int index, WaterRenderBuilding* out, int maxDays);
int FakeMineAt(int index, MineRenderBuilding* out, int maxDays);
int FakeStationRecent(int index, StationRecentBuilding* out);
int FakeLaneRecent(BuildingLane* lane, int slot, LaneRecentBuilding* out, int maxDays);
}
#define GetProcAddress FakeProcAddress
#define GetAsyncKeyState FakeAsyncKey
#define GetForegroundWindow FakeForeground
#define GetWindowThreadProcessId FakeWindowProcess
#define HeatHistoryCopyBuildingAt FakeHeatAt
#define WaterHistoryCopyBuildingAt FakeWaterAt
#define MineHistoryCopyBuildingAt FakeMineAt
#define StationHistoryCopyRecent FakeStationRecent
#define LaneCopyRecent FakeLaneRecent
#include "stats_dashboard.cpp"
#undef GetProcAddress
#undef GetAsyncKeyState
#undef GetForegroundWindow
#undef GetWindowThreadProcessId
#undef LaneCopyRecent

namespace
{
#include "panel_harness_game.h"

const long long TODAY = 1984 * 365 + 200;
const long long LOAD = 4;
char g_logged[64][300];
int g_logCount;
void Note(const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    if (g_logCount < 64) _vsnprintf_s(g_logged[g_logCount++], 300, _TRUNCATE, format, arguments);
    va_end(arguments);
}
bool Logged(const char* part)
{
    for (int i = 0; i < g_logCount; ++i) if (strstr(g_logged[i], part)) return true;
    return false;
}

int g_hostQueries;
int Readable4(const void* pointer, size_t size)
{
    ++g_hostQueries;
    const char* at = (const char*)pointer;
    const char* end = at + size;
    while (at && at < end)
    {
        MEMORY_BASIC_INFORMATION page;
        if (!VirtualQuery(at, &page, sizeof(page)) || page.State != MEM_COMMIT || !page.Protect ||
            (page.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return 0;
        at = (const char*)page.BaseAddress + page.RegionSize;
    }
    return pointer != NULL;
}
int g_faults;
long CountFault(const char*, void*) { ++g_faults; return EXCEPTION_EXECUTE_HANDLER; }
unsigned char* AllocNear(unsigned char* anchor, size_t size)
{
    for (size_t distance = 0x1000000; distance < 0x70000000; distance += 0x10000)
        if (void* page = VirtualAlloc((void*)(((ULONG_PTR)anchor + distance) & ~(ULONG_PTR)0xFFFF), size,
                                      MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) return (unsigned char*)page;
    return NULL;
}
TsmHost g_laneHost, g_plugin;

// --- the engine's side ---------------------------------------------------------------------------
int g_barriers, g_endDraws, g_printed, g_begun, g_textsAtEnd;
void* g_ended;
void FakeEndDraw(void* panel) { ++g_endDraws; g_ended = panel; g_textsAtEnd = g_textCount; }
void FakePrintAll(void*, const char* technique) { g_printed += strcmp(technique, "Basic") == 0; }
int g_printFaultIn; // the print of a barrier that faults, counted from the next one
void PrintOrFault(void* manager, const char* technique)
{
    if (g_printFaultIn && !--g_printFaultIn) *(volatile int*)8 = 1;
    FakePrintAll(manager, technique);
}
int g_quadCount, g_quadsAtBarrier, g_textsAtBarrier;
void FakeBeginDraw(void*, const char* technique, bool flag)
{
    g_begun += !technique && !flag;
    ++g_barriers;
    g_quadsAtBarrier = g_quadCount;
    g_textsAtBarrier = g_textCount;
}
unsigned char g_scribble;
float g_clip[4];
void FakeClip(void*, float a, float b, float c, float d) { g_clip[0] = a; g_clip[1] = b; g_clip[2] = c; g_clip[3] = d; }
struct Quad { float x, y, width, height; bool tip; C3DColor color; };
Quad g_quads[2048];
void FakeQuad(void*, const GraphSegmentCommand* command)
{
    memset(g_image + P_PANEL2D + 0x288, ++g_scribble, 0x34); // as the real one leaves its own in there
    if (g_quadCount < 2048 && !command->drawEndpoints)
        g_quads[g_quadCount++] = { (float)command->x0, (float)command->y0 - command->thickness * 0.5f,
                                   (float)(command->x1 - command->x0), command->thickness, g_barriers > 1, command->color };
}
const wchar_t* g_trap; // printing this faults
void PrintOrTrap(void*, void* font, float x, float y, unsigned long colour, const wchar_t* format, ...)
{
    wchar_t text[1024];
    va_list arguments;
    va_start(arguments, format);
    _vsnwprintf_s(text, 1024, _TRUNCATE, format, arguments);
    va_end(arguments);
    if (g_trap && wcsstr(text, g_trap)) *(volatile int*)8 = 1;
    AddText(font, x, y, colour, text, g_barriers > 1); // the tooltip is what comes after the second barrier
}

unsigned char* Input() { return g_image + DB_INPUT; }
bool g_down[8];     // the mouse, as a hand holds it
bool g_keys[256];
float g_wheelTurn;
bool g_mouseFaults;
void FakeRefresh(void* object, void*, void*)
{
    unsigned char* input = (unsigned char*)object;
    for (int i = 0; i < 8; ++i)
    {
        unsigned char* button = input + 0x300 + i * 2;
        button[1] = g_down[i] && !button[0];
        button[0] = g_down[i];
    }
    for (int i = 0; i < 256; ++i)
    {
        input[0x200 + i] = input[i] && !g_keys[i];
        input[0x100 + i] = g_keys[i] && !input[i];
        input[i] = g_keys[i];
    }
    *(float*)(input + 0x330) = g_wheelTurn;
}
void* MouseOrFault(void* object, void* result)
{
    if (g_mouseFaults) *(volatile int*)8 = 1;
    return FakeMouse(object, result);
}

const unsigned char kGetters[6][8] = {
    { 0x0F, 0xB6, 0x81, 0x00, 0x03, 0, 0, 0xC3 }, { 0x0F, 0xB6, 0x81, 0x01, 0x03, 0, 0, 0xC3 }, { 0x0F, 0xB6, 0x81, 0x02, 0x03, 0, 0, 0xC3 },
    { 0x0F, 0xB6, 0x81, 0x03, 0x03, 0, 0, 0xC3 }, { 0x0F, 0xB6, 0x81, 0x04, 0x03, 0, 0, 0xC3 }, { 0x0F, 0xB6, 0x81, 0x05, 0x03, 0, 0, 0xC3 } };
bool g_otherEngine; // a build whose input object is laid out otherwise
FARPROC FakeProcAddress(HMODULE, const char* name)
{
    static const char* const names[6] = { "?GetMouseLeftDown@", "?GetMouseLeftPress@", "?GetMouseRightDown@",
                                          "?GetMouseRightPress@", "?GetMouseMiddleDown@", "?GetMouseMiddlePress@" };
    static const unsigned char held[] = { 0x48, 0x63, 0xC2, 0x0F, 0xB6, 0x04, 0x08, 0xC3 },
        pressed[] = { 0x48, 0x63, 0xC2, 0x0F, 0xB6, 0x84, 0x08, 0x00, 0x01, 0x00, 0x00, 0xC3 },
        moved[] = { 0x8B, 0x81, 0x28, 0x03, 0, 0, 0x89, 0x02, 0x8B, 0x81, 0x2C, 0x03, 0, 0, 0x89, 0x42, 0x04, 0x8B, 0x81, 0x30, 0x03, 0, 0 },
        position[] = { 0x8B, 0x81, 0x80, 0, 0, 0, 0x89, 0x02 }, front[] = { 0x8B, 0x81, 0xB0, 0, 0, 0, 0x89, 0x02 };
    for (int i = 0; i < 6; ++i) if (strstr(name, names[i])) return (FARPROC)kGetters[g_otherEngine && i == 5 ? 0 : i];
    if (strstr(name, "?GetKeyDown@")) return (FARPROC)held;
    if (strstr(name, "?GetKeyPress@")) return (FARPROC)pressed;
    if (strstr(name, "?GetMouseRelative@")) return (FARPROC)moved;
    if (strstr(name, "?ViewGetPosition@")) return (FARPROC)position;
    if (strstr(name, "?ViewGetFrontVector@")) return (FARPROC)front;
    return NULL;
}
bool g_asyncDown, g_atTheBack;
SHORT WINAPI FakeAsyncKey(int key) { return g_asyncDown && key == VK_F8 ? (SHORT)0x8000 : 0; }
HWND WINAPI FakeForeground() { return (HWND)1; }
DWORD WINAPI FakeWindowProcess(HWND, DWORD* process) { *process = GetCurrentProcessId() + (g_atTheBack ? 1 : 0); return 1; }
int FakePatchIat(void*, const char*, const char* name, void* detour, void** original, const char*)
{
    if (!strstr(name, "?RefreshData@C3D_INPUT@@")) return 0;
    *original = At<void*>(g_image, DB_REFRESH_IAT);
    At<void*>(g_image, DB_REFRESH_IAT) = detour;
    return 1;
}
float g_moved[3], g_looked[3];
int g_cameraCalls;
void FakeSetPosition(void* camera, const float* to) { memcpy(g_moved, to, 12); g_cameraCalls += camera == g_image + DB_CAMERA; }
void FakeSetLookAt(void* camera, const float* to) { memcpy(g_looked, to, 12); g_cameraCalls += camera == g_image + DB_CAMERA && g_cameraCalls % 3 == 1; }
void FakeCalculate(void* camera, void* a, void* b) { g_cameraCalls += camera == g_image + DB_CAMERA && !a && !b && g_cameraCalls % 3 == 2; }

typedef unsigned long long (*t_Run)(void* game, unsigned long long other);
t_Run g_run;
void InitCode()
{
    memcpy(g_image + DB_FRAME_CHECK, Dash::kFrameEnd, sizeof(Dash::kFrameEnd));
    memcpy(g_image + DB_REFRESH_CHECK, Dash::kRefreshCall, sizeof(Dash::kRefreshCall));
    memcpy(g_image + DB_CAMERA_CHECK, Dash::kCameraMove, sizeof(Dash::kCameraMove));
    memcpy(g_image + DB_HOVER_TEXT_CHECK, Dash::kHoverText, sizeof(Dash::kHoverText));
    memcpy(g_image + DB_HOVER_BUILDING_CHECK, Dash::kHoverBuilding, sizeof(Dash::kHoverBuilding));
    memcpy(g_image + DB_INTERFACE_CHECK, Dash::kInterface, sizeof(Dash::kInterface));
    memcpy(g_image + DB_SIDEBAR_NAME_CHECK, Dash::kSidebarName, sizeof(Dash::kSidebarName));
    memcpy(g_image + DB_SIDEBAR_NAME, Dash::kSidebarText, sizeof(Dash::kSidebarText));
    memcpy(g_image + DB_SIDEBAR_STORE_CHECK, Dash::kSidebarStore, sizeof(Dash::kSidebarStore));
    memcpy(g_image + DB_MENU_ACTIVE_CHECK, Dash::kMenuActive, sizeof(Dash::kMenuActive));
    memcpy(g_image + DB_IN_GAME_CHECK, Dash::kInGame, sizeof(Dash::kInGame));
    g_image[DB_GAME + DB_G_INTERFACE] = 1;
    g_image[DB_IN_GAME] = 1;
    g_image[0x858D00] = 0xC3; // what is called between the two: nothing here
    unsigned char before[] = {
        0x53, 0x57, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x20, // push rbx; push rdi; push r14; sub rsp,20h
        0x4C, 0x8B, 0xF1, 0x48, 0x8B, 0xDA,             // mov r14,rcx; mov rbx,rdx
        0xE9, 0, 0, 0, 0,                               // jmp to the game's bytes
    };
    static const unsigned char after[] = {
        0x49, 0x8D, 0x04, 0x1E,                         // lea rax,[r14+rbx]: did both come through?
        0x48, 0x83, 0xC4, 0x20, 0x41, 0x5E, 0x5F, 0x5B, 0xC3,
    };
    const int jump = DB_FRAME_CHECK - (0x34A000 + (int)sizeof(before));
    memcpy(before + 15, &jump, 4);
    memcpy(g_image + 0x34A000, before, sizeof(before));
    memcpy(g_image + DB_FRAME_CHECK + sizeof(Dash::kFrameEnd), after, sizeof(after));
    DWORD old;
    VirtualProtect(g_image + 0x34A000, 0x2000, PAGE_EXECUTE_READWRITE, &old);
    VirtualProtect(g_image + 0x858000, 0x1000, PAGE_EXECUTE_READWRITE, &old);
    g_run = (t_Run)(g_image + 0x34A000);
    At<void*>(g_image, DB_ENDDRAW_IAT) = (void*)FakeEndDraw;
    At<void*>(g_image, P_FONTMGR_PRINTALL_IAT) = (void*)FakePrintAll;
    At<void*>(g_image, P_PANEL2D_BEGINDRAW_IAT) = (void*)FakeBeginDraw;
    At<void*>(g_image, DB_REFRESH_IAT) = (void*)FakeRefresh;
    At<void*>(g_image, DB_GETSOLID_IAT) = (void*)MouseOrFault;
    At<void*>(g_image, DB_SETPOSITION_IAT) = (void*)FakeSetPosition;
    At<void*>(g_image, DB_SETLOOKAT_IAT) = (void*)FakeSetLookAt;
    At<void*>(g_image, DB_CALCULATE_IAT) = (void*)FakeCalculate;
    memcpy(g_image + P_BASIC_TECHNIQUE, "Basic", 6);
    memcpy(g_image + 0x34AD93 + *(int*)(Dash::kFrameEnd + 28), "Basic", 6); // the technique of this call
}

// --- the republic --------------------------------------------------------------------------------
DashboardContext g_now = { LOAD, (int)(TODAY / 365), (int)(TODAY % 365) };
bool g_contextSettled = true, g_contextFaults;
int g_refusal; // which of the next questions is answered with no
void (*g_duringFrame)(); // after the render thread's TakeOver, before the window is drawn
bool Context(DashboardContext* out)
{
    if (g_duringFrame) g_duringFrame();
    if (g_contextFaults) *(volatile int*)8 = 1;
    *out = g_now;
    return g_contextSettled && !(g_refusal && !--g_refusal);
}
bool SettledLoad(long long* loadState) { *loadState = g_now.loadState; return g_contextSettled; }
ULONGLONG g_time = 100000;
ULONGLONG WINAPI Clock() { return g_time; }

struct Actor { int family; void* building; LaneSample sample; double level[4]; bool unread; };
Actor g_actors[256];
int g_actorCount;
unsigned char g_places[1024][0xF00];
int g_placeCount;
void* g_standing[1025] = { g_building };
void ListPlaces()
{
    At<void**>(g_image, DB_GAME + 0x11BB8) = g_standing;
    At<void**>(g_image, DB_GAME + 0x11BC0) = g_standing + 1 + g_placeCount;
}
void* Place()
{
    unsigned char* building = g_places[g_placeCount++];
    At<float>(building, B_COMPLETION) = 1.0f;
    g_standing[g_placeCount] = building;
    ListPlaces();
    return building;
}

Actor* Add(int family, int type, const char* definition, void* building = NULL)
{
    Actor* actor = &g_actors[g_actorCount++];
    memset(actor, 0, sizeof(*actor));
    actor->family = family;
    actor->building = building ? building : Place();
    actor->sample.type = type;
    actor->sample.serial = g_actorCount;
    actor->sample.qx = g_actorCount * 10;
    strcpy_s(actor->sample.definition, sizeof(actor->sample.definition), definition);
    return actor;
}
void Set(Actor* actor, int metric, double quantity, double capacity = 1.0) { actor->sample.values[metric] = { quantity, capacity, true }; }

void LaneTick(long long ordinal, double weight, int part, long long load, bool settled, const char* folder)
{
    LaneDispatchContext context = {};
    context.loadState = settled ? load : 0;
    context.contextSettled = settled;
    context.year = (int)(ordinal / 365);
    context.day = (int)(ordinal % 365);
    context.elapsedWeight = weight;
    strcpy_s(context.folder, sizeof(context.folder), folder);
    strcpy_s(context.epoch, sizeof(context.epoch), "E1");
    for (int family = 0; family < PANEL_FAMILIES; ++family)
    {
        BuildingLane* lane = PanelFamilyLane(family);
        LaneBeginDispatch(lane, &context);
        for (int i = 0; i < g_actorCount; ++i)
        {
            Actor* actor = &g_actors[i];
            if (actor->family != family) continue;
            LaneSample sample = actor->sample;
            sample.hasLevel = family == PANEL_FAMILY_TRASH_STANDS;
            sample.level = actor->level[part];
            if (actor->unread && part == 2) LaneRecordUnread(lane, actor->building, true);
            else LaneObserve(lane, actor->building, LANE_SAMPLED, &sample);
        }
        LaneEndDispatch(lane);
    }
}
void Settle(long long load, const char* folder, long long ordinal)
{
    for (int i = 0; i < 4; ++i) { LaneTick(ordinal, 0.0, 3, load, true, folder); PanelFamiliesReporterPump(); }
}
// `days` whole days up to yesterday, and the first tick of today, which closes the last of them.
void Live(int days, long long load = LOAD, const char* folder = "Town")
{
    Settle(load, folder, TODAY - days - 1);
    for (long long ordinal = TODAY - days - 1; ordinal < TODAY; ++ordinal)
        for (int part = 0; part < 4; ++part) LaneTick(ordinal, 0.25, part, load, true, folder);
    LaneTick(TODAY, 0.001, 3, load, true, folder);
}

HeatRenderBuilding g_heat[4];
WaterRenderBuilding g_water[2];
MineRenderBuilding g_mines[2];
StationRecentBuilding g_stations[4];
int g_heatCount, g_waterCount, g_mineCount, g_stationCount, g_reads;
bool g_busy, g_busyLane;
int g_largestHistory, g_laneReads;
int FakeLaneRecent(BuildingLane* lane, int slot, LaneRecentBuilding* out, int maxDays)
{
    ++g_laneReads;
    if (g_busyLane) return -1;
    const int found = LaneCopyRecent(lane, slot, out, maxDays);
    if (found && out->dayCount > g_largestHistory) g_largestHistory = out->dayCount;
    return found;
}
template <typename T> int From(const T* list, int count, int index, T* out)
{
    ++g_reads;
    if (g_busy) return -1;
    if (index >= count) return 0;
    *out = list[index];
    return 1;
}
int FakeHeatAt(int index, HeatRenderBuilding* out, int maxDays) { return From(g_heat, g_heatCount, index, out); }
int FakeWaterAt(int index, WaterRenderBuilding* out, int maxDays) { return From(g_water, g_waterCount, index, out); }
int FakeMineAt(int index, MineRenderBuilding* out, int maxDays) { return From(g_mines, g_mineCount, index, out); }
int FakeStationRecent(int index, StationRecentBuilding* out) { return From(g_stations, g_stationCount, index, out); }

HeatRenderBuilding* AddHeat(const char* definition, double stock, double burned)
{
    HeatRenderBuilding* plant = &g_heat[g_heatCount++];
    memset(plant, 0, sizeof(*plant));
    plant->building = Place();
    plant->loadState = LOAD;
    sprintf_s(plant->displayId, "H%04d", g_heatCount);
    strcpy_s(plant->definition, definition);
    plant->dayCount = 10;
    for (int i = 0; i < 10; ++i)
    {
        HeatRenderDay* day = &plant->days[i];
        const long long ordinal = TODAY - 10 + i;
        day->year = (int)(ordinal / 365); day->day = (int)(ordinal % 365);
        day->generatedGJ = 40.0; day->fuelConsumed = burned; day->fuelStock = stock + (9 - i) * burned;
        day->workers = 20.0; day->workersMax = 25.0; day->factor = 0.5;
        day->generatedValid = day->fuelConsumedValid = day->fuelStockValid = day->staffingValid = day->factorValid = 1;
    }
    return plant;
}
StationRecentBuilding* AddStation(const char* definition, double served, double left)
{
    StationRecentBuilding* station = &g_stations[g_stationCount++];
    memset(station, 0, sizeof(*station));
    station->building = Place();
    station->loadState = LOAD;
    sprintf_s(station->displayId, "S%04d", g_stationCount);
    strcpy_s(station->definition, definition);
    station->dayCount = 7;
    for (int i = 0; i < 7; ++i)
        station->days[i] = { (int)((TODAY - 7 + i) / 365), (int)((TODAY - 7 + i) % 365), (float)served, (float)left, -1, -1 };
    return station;
}

StatsRenderFactoryRef g_factories[80];
int g_factoryCount;
StatsRenderFactoryRef* AddFactory(const char* output, const char* input)
{
    StatsRenderFactoryRef* factory = &g_factories[g_factoryCount++];
    memset(factory, 0, sizeof(*factory));
    factory->building = Place();
    factory->loadState = LOAD;
    factory->logicalId = g_factoryCount;
    factory->outputCount = 1;
    factory->inputCount = 2;
    factory->primaryOutputUnit = STATS_UNIT_MASS;
    strcpy_s(factory->outputs[0].name, output);
    factory->outputs[0].unitKind = STATS_UNIT_MASS;
    strcpy_s(factory->inputs[0].name, input);
    strcpy_s(factory->inputs[1].name, "chemicals");
    factory->inputs[0].nominalRate = factory->inputs[1].nominalRate = 10.0f;
    return factory;
}
enum { FINE, NO_INPUT, NO_WORKERS, NO_POWER, WASTE_BLOCKED };
void FactoryDay(const StatsRenderFactoryRef* factory, long long ordinal, int what, const char* definition,
                float made = 12.0f, float factor = -1.0f)
{
    StatsRenderDailyFrame day = {};
    day.year = (int)(ordinal / 365); day.day = (int)(ordinal % 365);
    day.outputCount = 1;
    day.outputs[0].quantity = made;
    day.stockInputCount = 2;
    day.stockInputs[0] = { 0, 0, what == NO_INPUT ? 0.2f : 50.0f, 0.0f };
    day.stockInputs[1] = { 1, 0, 50.0f, 0.0f };
    day.workersNeeded = 100.0f;
    day.workers = what == NO_WORKERS ? 40.0f : 100.0f;
    day.factor = factor >= 0.0f ? factor : what == FINE ? 1.0f : 0.4f;
    day.powerAvailability = what == NO_POWER ? 60.0f : 100.0f;
    day.wasteFullPercent = what == WASTE_BLOCKED ? 60.0f : 0.0f;
    DashboardNoteFactoryDay(factory->loadState, factory->logicalId, factory->generation, definition, &day);
}
void FactoryWeek(const StatsRenderFactoryRef* factory, const char* definition, int badDays, int what)
{
    for (int i = 0; i < 7; ++i) FactoryDay(factory, TODAY - 7 + i, i < badDays ? what : FINE, definition);
}

void Empty()
{
    At<float>(g_building, B_COMPLETION) = 1.0f;
    ListPlaces();
    g_actorCount = g_heatCount = g_waterCount = g_mineCount = g_stationCount = g_factoryCount = 0;
}

Actor* Office(const char* definition, double parked, double gone, double full, double part, void* building = NULL)
{
    Actor* office = Add(PANEL_FAMILY_DISTRIBUTION, PF_DISTRIBUTION, definition, building);
    Set(office, OFFICE_OUT, 4.0, 8.0);
    Set(office, OFFICE_LADEN, 2.0, 4.0);
    Set(office, OFFICE_LOAD, 1.0, 2.0);
    Set(office, OFFICE_PARKED_LADEN, parked, 8.0);
    Set(office, OFFICE_GONE, gone > 0.0 ? 1.0 : 0.0, 5.0);
    Set(office, OFFICE_ANY_GONE, gone, 1.0);
    Set(office, OFFICE_FULL, full, 4.0);
    Set(office, OFFICE_PART, part, 4.0);
    return office;
}
// The same with trains. What is parked are wagons, of `wagons` in the yard.
Actor* RailOffice(const char* definition, double parked, double wagons, double gone, void* building = NULL)
{
    Actor* office = Office(definition, 0.0, gone, 1.0, 1.0, building);
    office->family = PANEL_FAMILY_RAIL_OFFICE;
    office->sample.type = PF_RAIL_DISTRIBUTION;
    Set(office, OFFICE_PARKED_LADEN, parked, wagons);
    return office;
}

// 48 routes, each driven more often than the next, and every third of them long ago.
void* g_ticketsOf[2]; // a road and a train office
int g_ticketCopies, g_ticketCount = 48;
int g_manyTrips = 1; // with more, the figures are longer than a small window is wide, and the routes short
bool Ticketed(void* building, DoJobTicketSnapshot* out)
{
    ++g_ticketCopies;
    if (!building || (building != g_ticketsOf[0] && building != g_ticketsOf[1])) return false;
    static const char* const places[3] = { "industrial_storage_of_the_northern_harbour_district_large", "shop_small",
                                           "mechanical_components_factory_of_the_southern_railway_yard" };
    static const char* const shortPlaces[3] = { "silo", "shop_small", "mill" };
    static const char* const goods[3] = { "prefabpanels", "mcomponents", "steel" };
    const char* const* const named = g_manyTrips > 1 ? shortPlaces : places;
    memset(out, 0, sizeof(*out));
    out->officeBuilding = building;
    out->loadState = g_now.loadState;
    out->officeType = building == g_ticketsOf[1] ? PF_RAIL_DISTRIBUTION : PF_DISTRIBUTION;
    out->todayOrdinal = TODAY;
    out->ticketCount = g_ticketCount;
    for (int i = 0; i < g_ticketCount; ++i)
    {
        DoJobTicket* ticket = &out->tickets[(i * 7) % 48 % g_ticketCount]; // they lie in no order
        strcpy_s(ticket->sourceName, named[i % 3]);
        ticket->sourceCount = i == 0 ? 2 : 1;
        ticket->destX = 2400 + i; ticket->destZ = -1200;
        strcpy_s(ticket->destName, named[(i / 3 + 1) % 3]);
        strcpy_s(ticket->resourceName, goods[i % 3]);
        ticket->tripsCount = (9999 - i * 100) * g_manyTrips;
        ticket->fullTrips = 5000 * g_manyTrips;
        ticket->partTrips = ticket->tripsCount - ticket->fullTrips;
        ticket->loadSamples = ticket->tripsCount;
        ticket->avgLoadRatio = 0.996 - i * 0.01;
        ticket->totalTons = 1234.4 * ticket->tripsCount;
        ticket->timedTrips = ticket->tripsCount;
        ticket->totalRoundTripWorkdays = 12.3 * ticket->tripsCount;
        ticket->lastDeliveredOrdinal = TODAY - (i % 3 == 2 ? JOB_RECENT_DAYS + 1 : 1);
    }
    return true;
}
// `made` comes in one tick of the day and `taken` goes in another.
Actor* Stand(const char* definition, double made, double taken, double full, double some)
{
    Actor* stand = Add(PANEL_FAMILY_TRASH_STANDS, PF_TRASH_STAND, definition);
    Set(stand, STAND_STORED, 6.0, 12.0);
    Set(stand, STAND_FULL, full, 1.0);
    Set(stand, STAND_SOME_FULL, some, 1.0);
    const double base = 100.0;
    stand->level[0] = base + made; stand->level[1] = base + made; stand->level[2] = base + made - taken; stand->level[3] = base + made - taken;
    return stand;
}
Actor* Shop(const char* definition, double meatGone, double waiting)
{
    Actor* shop = Add(PANEL_FAMILY_SERVICES, PF_SHOP, definition);
    Set(shop, SERVICE_STAFF, 10.0, 15.0);
    Set(shop, SERVICE_SERVED, 30.0, 40.0);
    Set(shop, SERVICE_WAITING, waiting, 0.0);
    for (int good = 0; good < SERVICE_GOODS; ++good) { Set(shop, SERVICE_STOCK + good, 5.0, 10.0); Set(shop, SERVICE_EMPTY + good, 0.0, 1.0); }
    Set(shop, SERVICE_EMPTY + 1, meatGone, 1.0);
    return shop;
}
Actor* PowerPlant(const char* definition, double stock, double burned)
{
    Actor* plant = Add(PANEL_FAMILY_POWER, PF_POWER_PLANT, definition);
    Set(plant, POWER_ELECTRICITY, 480.0, 0.0);
    Set(plant, POWER_FUEL, burned, 0.0);
    Set(plant, POWER_FUEL_STOCK, stock, 0.0);
    Set(plant, POWER_STAFF, 30.0, 40.0);
    Set(plant, POWER_FACTOR, 0.8, 0.0);
    return plant;
}

// --- the screen -----------------------------------------------------------------------------------
int g_gameObject;
void Screen(int width, int height, float dpi)
{
    At<int>(g_image, P_SCREEN_WIDTH) = width;
    At<int>(g_image, P_SCREEN_HEIGHT) = height;
    SetDpi(dpi);
}
// One turn of the game's main loop. False when the game came out of it other than it went in.
bool g_unharmed = true, g_panelKept = true;
struct Seen { bool held, pressed; float wheel; bool escape; } g_seen; // what the game found in its input object
// The game's main thread, which reads the devices. The one all else here runs on is its render thread.
HANDLE g_lookNow, g_lookDone;
DWORD g_mainThread;
void* g_lookAt;
void ReadDevices(void* input) { (*(void (**)(void*, void*, void*))(g_image + DB_REFRESH_IAT))(input, NULL, NULL); }
DWORD WINAPI MainThread(void*)
{
    for (;;)
    {
        WaitForSingleObject(g_lookNow, INFINITE);
        ReadDevices(g_lookAt);
        SetEvent(g_lookDone);
    }
}
bool Look(void* input = Input()) // whether the game finds the left button newly pressed
{
    g_lookAt = input;
    SetEvent(g_lookNow);
    // A look that never comes back is a lock that was never let go of.
    if (WaitForSingleObject(g_lookDone, 20000) != WAIT_OBJECT_0) { printf("CHECK nobody_waits_forever=0\n"); fflush(stdout); ExitProcess(3); }
    return Input()[0x301] != 0;
}
const ULONGLONG GONE = 300; // ms without a frame, after which the window is not on the screen
void Draw() // one frame, and nothing before it
{
    g_textCount = g_quadCount = g_barriers = 0;
    const int ended = g_endDraws, printed = g_printed;
    const unsigned long long other = 0x1122334455667788ULL;
    g_ended = NULL;
    unsigned char before[0x34], after[0x34];
    memset(g_image + P_PANEL2D + 0x288, 0xA5, 0x34);
    memcpy(before, g_image + P_PANEL2D + 0x288, 0x34);
    const unsigned long long back = g_run(&g_gameObject, other);
    memcpy(after, g_image + P_PANEL2D + 0x288, 0x34);
    if (memcmp(before, after, 0x34) != 0) g_panelKept = false;
    if (g_barriers && (g_clip[0] != 0.0f || g_clip[1] != (float)At<int>(g_image, P_SCREEN_HEIGHT) || g_clip[2] != 0.0f || g_clip[3] != 0.0f))
        g_panelKept = false;
    if (back != (unsigned long long)&g_gameObject + other || g_ended != g_image + P_PANEL2D ||
        g_endDraws - ended != g_barriers + 1 || g_printed - printed != g_barriers + 1 || g_textsAtEnd != g_textCount)
        g_unharmed = false;
}
void Frame(int times = 1)
{
    for (int i = 0; i < times; ++i)
    {
        g_time += 16;
        Look();
        g_seen = { Input()[0x300] != 0, Input()[0x301] != 0, *(float*)(Input() + 0x330), Input()[0x101] != 0 };
        Draw();
    }
}
void Tap(int code) { g_keys[code] = true; Frame(); g_keys[code] = false; Frame(); }
const int F8 = 0x42, ESCAPE = 0x01, CTRL = 0x1D;
void Press(float x, float y) { PointAt(x, y); Frame(); g_down[0] = true; Frame(); g_down[0] = false; Frame(); }
bool PressText(const wchar_t* text)
{
    const DrawnText* found = Find(text);
    if (!found) { printf("  not there to press: %ls\n", text); return false; }
    Press(found->x + found->width * 0.5f, found->y + found->height * 0.5f);
    return true;
}
// The table as it is, not as it was before the refresh.
void Fresh() { g_time += 1500; Frame(); }
void Turn(int tab)
{
    PressText(StatsText((StatsTextId)(STATS_TEXT_DASH_TAB_ALERTS + tab)));
    Away();
    Fresh();
}
void OpenIt() { if (!DashboardIsOpen()) Tap(F8); Away(); Fresh(); }
void CloseIt() { if (DashboardIsOpen()) Tap(F8); Away(); Frame(); }

const wchar_t* CellOf(const wchar_t* row, int column) // of the row whose name has `row` in it
{
    const Dash::Table* table = &Dash::g_tables[Dash::g_shown];
    for (int i = 0; i < table->count; ++i)
        if (wcsstr(table->rows[i].name, row)) return table->rows[i].cells[column];
    return L"(no such row)";
}
bool Cell(const wchar_t* row, int column, const wchar_t* text)
{
    const wchar_t* found = CellOf(row, column);
    if (wcscmp(found, text) == 0) return true;
    printf("  %ls, column %d: '%ls' instead of '%ls'\n", row, column, found, text);
    return false;
}
int Place(const wchar_t* text) // among the rows of the list, from the top
{
    const Dash::Table* table = &Dash::g_tables[Dash::g_shown];
    for (int i = 0; i < table->count; ++i)
    {
        const Dash::Row* row = &table->rows[table->order[i]];
        if (wcsstr(row->name, text) || wcsstr(row->cells[1], text)) return i;
    }
    return -1;
}
bool Critical(const wchar_t* text)
{
    const Dash::Table* table = &Dash::g_tables[Dash::g_shown];
    const int at = Place(text);
    return at >= 0 && table->rows[table->order[at]].tones[0] == Dash::TONE_CRITICAL;
}
int Count() { return Dash::g_tables[Dash::g_shown].count; }

DashboardConfig g_wanted;
void Configure() { DashboardInit(&g_plugin, g_image, &g_wanted); Dash::g_clock = Clock; }

// --- what is wrong ----------------------------------------------------------------------------------
bool PressChip(int index);
void Alerts()
{
    Empty();
    Office("road_distribution_office", 2.0, 0.0, 1.0, 1.0);            // stuck
    Office("small_distribution_office", 0.0, 0.3, 2.0, 1.0);           // destinations without
    Office("good_distribution_office", 0.0, 0.14, 3.0, 1.0);           // below the stockout threshold
    Actor* technical = Add(PANEL_FAMILY_TECHNICAL, PF_TECHNICAL, "technical_services");
    Set(technical, TECH_OUT, 3.0, 6.0); Set(technical, TECH_LADEN, 1.0, 3.0); Set(technical, TECH_PARKED_LADEN, 0.5, 5.0);
    Stand("container_stand_full", 2.0, 2.0, 0.5, 0.6);
    Stand("container_stand_part", 1.0, 1.0, 0.0, 0.2);
    Stand("container_stand_fine", 1.0, 1.0, 0.05, 0.05);
    PowerPlant("powerplant_coal", 30.0, 10.0);                         // three days
    PowerPlant("powerplant_gas", 500.0, 10.0);
    AddHeat("heating_plant", 4.0, 4.0);                                // one day
    AddHeat("heating_big", 400.0, 4.0);
    AddHeat("heating_empty", 0.0, 0.0);                                // never burned, nothing there
    Shop("shop_small", 0.6, 0.0);
    Shop("shop_medium", 0.2, 25.0);
    Shop("shop_fine", 0.14, 1.0);
    StationRecentBuilding* stop = AddStation("bus_stop_bad", 50.0, 50.0);
    stop->days[0].waiting = 12; stop->days[1].waiting = 16;
    stop->days[0].busFillPct = 40; stop->days[2].busFillPct = 90;
    AddStation("bus_stop_poor", 80.0, 20.0);
    AddStation("bus_stop_quiet", 4.0, 3.0);                            // hardly anybody
    FactoryWeek(AddFactory("steel", "iron"), "steel_mill", 6, NO_INPUT);
    FactoryWeek(AddFactory("clothes", "fabric"), "clothing_factory", 4, NO_WORKERS);
    FactoryWeek(AddFactory("bricks", "coal"), "brick_factory", 3, NO_POWER);
    FactoryDay(AddFactory("meat", "livestock"), TODAY - 1, NO_INPUT, "meat_factory"); // one day alone is no pattern
    StatsRenderPublishFactories(g_factories, g_factoryCount);
    Live(5);
    OpenIt();

    Check("stuck_vehicles_are_an_alert", Critical(L"2.0 of 8 vehicles stuck with cargo") && Critical(L"Road Distribution") &&
          Place(L"0.5 of 5 trucks stuck with waste") >= 0 && !Critical(L"0.5 of 5 trucks stuck with waste"));
    Check("destinations_without_goods_are_an_alert", Place(L"Targets ran out of goods 30% of day") >= 0 && !Critical(L"Targets ran out of goods"));
    Check("overflowing_containers_are_an_alert", Critical(L"All containers full 50% of day") &&
          Place(L"Container full 20% of day") >= 0 && !Critical(L"Container full"));
    Check("a_low_fuel_store_is_an_alert", Place(L"Only 3.0 days of fuel left") >= 0 && !Critical(L"Only 3.0 days of fuel left") &&
          Critical(L"Only 1.0 days of fuel left"));
    Check("no_fuel_at_all_is_an_alert", Place(L"Out of fuel") >= 0 && Place(L"Heating Empty") >= 0 && !Critical(L"Out of fuel"));
    Check("a_chronic_shortage_is_an_alert", Critical(L"Low on Iron (6/7 days)") && Place(L"Too few workers (4/7 days)") >= 0 &&
          Place(L"Power cuts (3/7 days)") >= 0);
    Check("empty_shelves_are_an_alert", Critical(L"Meat empty 60% of day") && Place(L"Meat empty 20% of day") >= 0 &&
          !Critical(L"Meat empty 20% of day"));
    Check("a_crowd_is_an_alert", Place(L"25.0 waiting (only 40 slots)") >= 0);
    Check("people_who_left_the_queue_are_an_alert", Critical(L"50% gave up waiting (50/day)") &&
          Place(L"20% gave up waiting (20/day)") >= 0 && !Critical(L"20% gave up waiting"));
    Check("what_is_well_is_no_alert", Place(L"Good Distribution") < 0 && Place(L"Container Stand Fine") < 0 && Place(L"Powerplant Gas") < 0 &&
          Place(L"Heating Big") < 0 && Place(L"Shop Fine") < 0 && Place(L"Bus Stop Quiet") < 0 && Place(L"Meat Factory") < 0);
    // All of the first kind, then all of the second, and the heavier first in each.
    const Dash::Table* table = &Dash::g_tables[Dash::g_shown];
    bool ordered = table->count == 16, explained = true;
    int critical = 0;
    for (int i = 0; i < table->count; ++i)
    {
        const Dash::Row* row = &table->rows[table->order[i]];
        const bool first = row->tones[0] == Dash::TONE_CRITICAL;
        critical += first;
        if (!wcsstr(row->detail, first ? L"CRITICAL: " : L"WARNING: ")) explained = false;
        if (first && critical != i + 1) ordered = false;
        if (i && row->weight > table->rows[table->order[i - 1]].weight) ordered = false;
    }
    if (!ordered) printf("  %d alerts, %d of them critical\n", table->count, critical);
    Check("alerts_are_ranked_worst_first", ordered && critical == 6 && Place(L"Heating Plant") < Place(L"Container Stand Full") &&
          Place(L"Only 3.0") < Place(L"Container full"));
    Check("an_alert_is_on_the_screen_with_its_level", Shown(L"CRIT") && Shown(L"WARN") && Shown(L"6 critical, 10 warnings") && Shown(L"Low on Iron (6/7 days)"));
    auto explains = [](const wchar_t* problem, const wchar_t* reason) {
        const Dash::Table& shown = Dash::g_tables[Dash::g_shown];
        const int index = Place(problem);
        return index >= 0 && wcsstr(shown.rows[shown.order[index]].detail, reason);
    };
    Check("each_alert_explains_its_level", explained &&
          explains(L"Only 1.0", L"CRITICAL: below 2.0 days") &&
          explains(L"Only 3.0", L"WARNING: below 5.0 days") &&
          explains(L"Too few workers", L"threshold 40%, minimum 2 days") &&
          explains(L"20% gave up", L"at least 15% gave up and at least 5 people") &&
          explains(L"Container full", L"WARNING: at least 20%"));
    // And what to do about it, in the box.
    const DrawnText* line = Find(L"Low on Iron (6/7 days)");
    if (line) PointAt(line->x + 5.0f, line->y + 5.0f);
    Frame();
    Check("a_row_tells_more_when_pointed_at", Told(L"Steel Mill (F0001) - Factory") && !Told(L"Low on Iron (6/7 days)") &&
          Told(L"CRITICAL: average output") && Told(L"below 80%") && Told(L"threshold 75%") &&
          Told(L"Input stock fell below 10% of daily need") && Told(L"avg of 7 days in last week"));
    Away();
    Turn(1);
    // out, loads, parked and stockouts of an office, and of who has no such thing
    Check("logistics_has_the_figures_of_an_office", Cell(L"Road Distribution", 0, L"Truck DO") && Cell(L"Road Distribution", 1, L"50%") &&
          Cell(L"Road Distribution", 2, L"50%") && Cell(L"Road Distribution", 5, L"25/25/50%") && Cell(L"Road Distribution", 3, L"2.0 / 8") && Cell(L"Road Distribution", 4, L"0%") &&
          Cell(L"Small Distribution", 4, L"30%") && Cell(L"Technical Services", 0, L"Technical") && Cell(L"Technical Services", 2, L"-") &&
          Cell(L"Technical Services", 3, L"0.5 / 5") && Cell(L"Technical Services", 4, L"-") && Count() == 4);
    Check("logistics_begins_with_what_is_stuck", Place(L"Road Distribution") == 0 && Place(L"Technical Services") == 1 &&
          Place(L"Small Distribution") == 2);
    Turn(2);
    Check("production_has_output_rate_and_bottleneck", Cell(L"Steel Mill", 1, L"Steel 12.0 t") && Cell(L"Steel Mill", 2, L"49%") &&
          Cell(L"Steel Mill", 3, L"Inputs 6/7 d") && Cell(L"Clothing Factory", 3, L"Workers 4/7 d") && Cell(L"Brick Factory", 3, L"Power 3/7 d") &&
          Cell(L"Powerplant Coal", 1, L"480 MWh") && Cell(L"Powerplant Coal", 2, L"80%") && Cell(L"Powerplant Coal", 3, L"Fuel 3.0 d") &&
          Cell(L"Heating Plant", 1, L"40.0 GJ") && Cell(L"Heating Plant", 3, L"Fuel 1.0 d") && Cell(L"Heating Empty", 3, L"No fuel"));
    bool issue = false;
    for (int i = 0; i < Dash::g_hitCount; ++i)
    {
        const auto& hit = Dash::g_hits[i];
        if (hit.kind != Dash::HIT_SORT || hit.value != 4) continue;
        const auto centered = [&](const wchar_t* label) {
            const DrawnText* text = Find(label);
            return text && fabsf(text->x + text->width / 2 - hit.x - hit.width / 2) < 0.6f;
        };
        issue = centered(StatsText(STATS_TEXT_DASH_COL_LIMIT)) && centered(L"Fuel 3.0 d") && centered(L"Inputs 6/7 d");
    }
    Check("production_centers_issue_and_fuel", issue);
    Turn(3);
    const bool bins = Shown(L"Republic trash") && !Shown(L"Bus Stop") && !Shown(L"Shop Small") &&
        Cell(L"Container Stand Full", 1, L"2.0 t") && Cell(L"Container Stand Full", 2, L"2.0 t") && Cell(L"Container Stand Full", 3, L"Fill 50%, full 60%");
    bool isolated = bins;
    for (int i = 1; i <= 4; ++i) isolated = PressChip(i) && !Shown(L"Republic trash") && isolated;
    Check("civic_trash_banner_only_on_trash", isolated);
    Check("station_metrics_have_distinct_columns", Shown(L"Waiting") && Shown(L"Served / d") && Shown(L"Gave up %") && Shown(L"Bus fill %") &&
          Cell(L"Bus Stop Bad", 0, L"14") && Cell(L"Bus Stop Bad", 1, L"50") && Cell(L"Bus Stop Bad", 2, L"50%") && Cell(L"Bus Stop Bad", 3, L"65%") &&
          Cell(L"Bus Stop Poor", 0, L"-") && Cell(L"Bus Stop Poor", 2, L"20%") && Cell(L"Bus Stop Poor", 3, L"-"));
    Check("civic_has_stands_shops_and_stations", bins && Cell(L"Bus Stop Bad", 1, L"50") && PressChip(2) && Cell(L"Shop Small", 1, L"30.0") &&
          Cell(L"Shop Small", 3, L"Meat 60%") && Cell(L"Shop Medium", 2, L"25.0"));
    PressChip(0);
    DashboardThresholds& limits = Dash::g_config.alerts;
    const DashboardThresholds original = limits;
    limits.factoryShortPct = { 50, 55 };
    limits.fuelRunwayDays = { 3, 1 };
    limits.trashFullPct = { 30, 65 };
    limits.shopEmptyPct = { 25, 70 };
    limits.stationGaveUpPct = { 25, 60 };
    limits.doStockoutPct = { 20, 30 };
    Turn(0);
    Check("alert_thresholds_are_configurable",
          Critical(L"Too few workers") && Place(L"Power cuts") < 0 &&
          explains(L"Too few workers", L"threshold 55%") &&
          Place(L"Only 3.0") < 0 && explains(L"Only 1.0", L"WARNING: below 3.0 days") &&
          Place(L"Container Stand Part") < 0 && explains(L"Container Stand Full", L"WARNING: at least 30%") &&
          Place(L"Meat empty 20%") < 0 && explains(L"Meat empty 60%", L"WARNING: at least 25%") &&
          Place(L"Bus Stop Poor") < 0 && explains(L"Bus Stop Bad", L"WARNING: at least 25%") &&
          explains(L"Small Distribution", L"CRITICAL: at least 30%"));
    limits = original;
    CloseIt();
}

void AlertMuting()
{
    Empty();
    const char* savedBaseDir = g_plugin.baseDir;
    g_plugin.baseDir = g_laneHost.baseDir;
    const long long savedLoad = g_now.loadState;
    g_now.loadState = LOAD + 55;
    strcpy_s(g_now.folder, sizeof(g_now.folder), "MuteA");
    // Arm the camera so an accidental JumpTo on mute click would actually fire.
    float* camPos = (float*)(g_image + DB_CAMERA + DB_C_POSITION);
    float* camFront = (float*)(g_image + DB_CAMERA + DB_C_FRONT);
    camPos[0] = 100.0f; camPos[1] = 200.0f; camPos[2] = 100.0f;
    camFront[0] = 0.0f; camFront[1] = -0.6f; camFront[2] = 0.8f;

    HeatRenderBuilding* crit = AddHeat("heating_crit", 4.0, 4.0);
    HeatRenderBuilding* warn = AddHeat("heating_warn", 12.0, 4.0);
    crit->loadState = warn->loadState = g_now.loadState;
    At<float>((unsigned char*)crit->building, 0x3A0) = 50.0f;
    At<float>((unsigned char*)warn->building, 0x3A0) = 150.0f;

    auto findMute = [](int rowIndex) -> const Dash::Hit* {
        for (int i = 0; i < Dash::g_hitCount; ++i)
            if (Dash::g_hits[i].kind == Dash::HIT_MUTE && Dash::g_hits[i].value == rowIndex) return &Dash::g_hits[i];
        return NULL;
    };

    OpenIt();
    Turn(DASHBOARD_TAB_ALERTS);
    const bool initial = Count() == 2 && Shown(L"1 critical, 1 warnings") &&
        Place(L"Heating Crit") == 0 && Place(L"Heating Warn") == 1;

    // Hover and click mute on row 0 (Heating Crit) without jumping camera.
    const Dash::Hit* mute0 = findMute(0);
    bool muteTipOk = false;
    int camBefore = g_cameraCalls;
    if (mute0)
    {
        PointAt(mute0->x + mute0->width * 0.5f, mute0->y + mute0->height * 0.5f);
        Frame();
        muteTipOk = Told(L"Mute alerts for this building");
        Press(mute0->x + mute0->width * 0.5f, mute0->y + mute0->height * 0.5f);
        Away();
        Frame();
    }
    const bool noJump = mute0 != NULL && g_cameraCalls == camBefore;
    const bool hiddenAll = Count() == 1 && Place(L"Heating Crit") < 0 && Place(L"Heating Warn") == 0 &&
        Shown(L"0 critical, 1 warnings, 1 muted");
    const bool hiddenCrit = PressChip(1) && Count() == 0 && Shown(L"0 critical, 0 warnings, 1 muted");
    const bool shownWarn = PressChip(2) && Count() == 1 && Place(L"Heating Warn") == 0;
    const bool shownMuted = PressChip(3) && Count() == 1 && Place(L"Heating Crit") == 0 &&
        Shown(L"1 muted") && Shown(L"[X]");
    const Dash::Hit* unmute0 = findMute(0);
    bool unmuteTipOk = false;
    if (unmute0)
    {
        PointAt(unmute0->x + unmute0->width * 0.5f, unmute0->y + unmute0->height * 0.5f);
        Frame();
        unmuteTipOk = Told(L"Unmute alerts for this building");
        Away();
    }

    // Verify per-save file on disk, isolation in MuteB, and reload in MuteA.
    char mutePath[MAX_PATH];
    sprintf_s(mutePath, "%s\\stats\\MuteA\\muted_alerts.txt", g_laneHost.baseDir);
    char savedText[128] = {};
    FILE* f = NULL;
    if (!fopen_s(&f, mutePath, "rb") && f) { fread(savedText, 1, sizeof(savedText) - 1, f); fclose(f); }
    const bool fileWritten = strcmp(savedText, "H0001\r\n") == 0;

    g_now.loadState = LOAD + 56;
    strcpy_s(g_now.folder, sizeof(g_now.folder), "MuteB");
    crit->loadState = warn->loadState = g_now.loadState;
    PressChip(0);
    const bool isolatedB = Count() == 2 && Place(L"Heating Crit") >= 0 && Shown(L"1 critical, 1 warnings");

    g_now.loadState = LOAD + 57;
    strcpy_s(g_now.folder, sizeof(g_now.folder), "MuteA");
    crit->loadState = warn->loadState = g_now.loadState;
    Frame();
    const bool reloadedA = Count() == 1 && Place(L"Heating Crit") < 0 && Shown(L"0 critical, 1 warnings, 1 muted");

    // Mute second alert too, verify summary still shows with 0 active alerts.
    const Dash::Hit* mute1 = findMute(0);
    if (mute1) { Press(mute1->x + mute1->width * 0.5f, mute1->y + mute1->height * 0.5f); Away(); Frame(); }
    const bool allMutedSummary = Count() == 0 && Shown(L"0 critical, 0 warnings, 2 muted");

    // Unmute both from Muted tab; file is removed when last mute is cleared.
    bool unmuted = PressChip(3) && Count() == 2 && Shown(L"2 muted");
    for (int k = 0; k < 2 && unmuted; ++k)
    {
        const Dash::Hit* u = findMute(0);
        if (!u) { unmuted = false; break; }
        Press(u->x + u->width * 0.5f, u->y + u->height * 0.5f);
        Away();
        Frame();
    }
    const bool fileRemoved = GetFileAttributesA(mutePath) == INVALID_FILE_ATTRIBUTES;
    const bool restored = unmuted && Count() == 0 && PressChip(0) && Count() == 2 && Shown(L"1 critical, 1 warnings");

    // Verify shared republic lineage (Save As / autosave) shares mutes, unrelated saves stay isolated,
    // and unmuting in one slot clears it for the other.
    auto writeLineage = [](const char* slot, const char* target) {
        char dir[MAX_PATH], path[MAX_PATH];
        sprintf_s(dir, "%s\\stats", g_laneHost.baseDir);
        CreateDirectoryA(dir, NULL);
        sprintf_s(dir, "%s\\stats\\%s", g_laneHost.baseDir, slot);
        CreateDirectoryA(dir, NULL);
        sprintf_s(path, "%s\\factory_lineage.v1", dir);
        FILE* lf = NULL;
        if (!fopen_s(&lf, path, "wb") && lf)
        {
            fprintf(lf, "FACTLINE1\n%s\n", target);
            fclose(lf);
        }
    };
    writeLineage("save_a", "__factory_lineage_TEST0001");
    writeLineage("save_b", "__factory_lineage_TEST0001");

    g_now.loadState = LOAD + 58;
    strcpy_s(g_now.folder, sizeof(g_now.folder), "save_a");
    crit->loadState = warn->loadState = g_now.loadState;
    Frame();
    const Dash::Hit* muteLineage = findMute(0);
    if (muteLineage) { Press(muteLineage->x + muteLineage->width * 0.5f, muteLineage->y + muteLineage->height * 0.5f); Away(); Frame(); }
    char lineageMutePath[MAX_PATH], lineageText[128] = {};
    sprintf_s(lineageMutePath, "%s\\stats\\__factory_lineage_TEST0001\\muted_alerts.txt", g_laneHost.baseDir);
    FILE* lmf = NULL;
    if (!fopen_s(&lmf, lineageMutePath, "rb") && lmf) { fread(lineageText, 1, sizeof(lineageText) - 1, lmf); fclose(lmf); }
    const bool lineageWritten = strcmp(lineageText, "H0001\r\n") == 0;

    g_now.loadState = LOAD + 59;
    strcpy_s(g_now.folder, sizeof(g_now.folder), "save_b");
    crit->loadState = warn->loadState = g_now.loadState;
    Frame();
    const bool sharedInB = Count() == 1 && Place(L"Heating Crit") < 0 && Shown(L"0 critical, 1 warnings, 1 muted");

    g_now.loadState = LOAD + 60;
    strcpy_s(g_now.folder, sizeof(g_now.folder), "save_c");
    crit->loadState = warn->loadState = g_now.loadState;
    Frame();
    const bool isolatedInC = Count() == 2 && Place(L"Heating Crit") >= 0 && Shown(L"1 critical, 1 warnings");

    g_now.loadState = LOAD + 61;
    strcpy_s(g_now.folder, sizeof(g_now.folder), "save_b");
    crit->loadState = warn->loadState = g_now.loadState;
    bool unmutedInB = PressChip(3) && Count() == 1;
    const Dash::Hit* unmuteB = unmutedInB ? findMute(0) : NULL;
    if (unmuteB) { Press(unmuteB->x + unmuteB->width * 0.5f, unmuteB->y + unmuteB->height * 0.5f); Away(); Frame(); }
    else unmutedInB = false;
    const bool lineageCleared = unmutedInB && GetFileAttributesA(lineageMutePath) == INVALID_FILE_ATTRIBUTES;

    g_now.loadState = LOAD + 62;
    strcpy_s(g_now.folder, sizeof(g_now.folder), "save_a");
    crit->loadState = warn->loadState = g_now.loadState;
    const bool clearedInA = PressChip(0) && Count() == 2 && Place(L"Heating Crit") >= 0 && Shown(L"1 critical, 1 warnings");

    Check("mute_click_does_not_jump_camera", initial && noJump && muteTipOk && unmuteTipOk);
    Check("muting_hides_and_restores_alerts", hiddenAll && hiddenCrit && shownWarn && shownMuted && allMutedSummary && restored);
    Check("mutes_persist_per_republic", fileWritten && isolatedB && reloadedA && fileRemoved);
    Check("mutes_follow_republic_lineage", lineageWritten && sharedInB && isolatedInC && lineageCleared && clearedInA);

    g_now.folder[0] = 0;
    g_now.loadState = savedLoad;
    g_plugin.baseDir = savedBaseDir;
    CloseIt();
}

// Train offices, beside a road office with the same figures.
void Trains()
{
    Empty();
    g_now.loadState = LOAD + 26;
    RailOffice("rail_office_stuck", 3.0, 40.0, 0.0);
    RailOffice("rail_office_starving", 0.0, 12.0, 0.6);
    RailOffice("rail_office_fine", 0.0, 12.0, 0.0);
    RailOffice("rail_office_away", 0.0, 0.0, 0.0); // every wagon under way: nobody can be stuck
    RailOffice("rail_office_some", 0.4, 40.0, 0.0);
    Office("road_office_stuck", 3.0, 0.0, 1.0, 1.0);
    Live(4, g_now.loadState, "Trains");
    OpenIt();
    Check("wagons_left_with_cargo_are_an_alert", Critical(L"3.0 of 40 wagons stuck with cargo") && Critical(L"Rail Office Stuck (R0001)") &&
          Place(L"0.4 of 40 wagons") >= 0 && !Critical(L"0.4 of 40 wagons") && Critical(L"3.0 of 8 vehicles stuck with cargo") && Count() == 4);
    Check("destinations_of_trains_without_goods_are_an_alert", Critical(L"Targets ran out of goods 60% of day") &&
          Critical(L"Rail Office Starving") && Place(L"Rail Office Fine") < 0 && Place(L"Rail Office Away") < 0);
    const DrawnText* line = Find(L"3.0 of 40 wagons");
    if (line) PointAt(line->x + 5.0f, line->y + 5.0f);
    Frame();
    const bool advice = Told(L"Rail Office Stuck (R0001) - Rail DO") && Told(L"The next train should clear these wagons");
    Away();
    Turn(1);
    Check("logistics_has_the_figures_of_a_train_office", Cell(L"Rail Office Stuck", 0, L"Rail DO") && Cell(L"Rail Office Stuck", 1, L"50%") &&
          Cell(L"Rail Office Stuck", 2, L"50%") && Cell(L"Rail Office Stuck", 5, L"25/25/50%") && Cell(L"Rail Office Stuck", 3, L"3.0 / 40") && Cell(L"Rail Office Starving", 4, L"60%") &&
          Cell(L"Rail Office Away", 3, L"-") && Cell(L"Road Office Stuck", 0, L"Truck DO") && Count() == 6);
    line = Find(L"Rail Office Stuck");
    if (line) PointAt(line->x + 5.0f, line->y + 5.0f);
    Frame();
    Check("a_train_office_speaks_of_trains_and_wagons", advice && Told(L"Time trains are away") && Told(L"wagons stuck with cargo") && !Told(L"3.0 / 40") &&
          !Told(L"Vehicles") && !Told(L"Parked with cargo"));
    Away();
    CloseIt();
}

// The tickets as they come out of the renderer, for an office of each kind.
void Tickets()
{
    Empty();
    g_now.loadState = LOAD + 28;
    g_ticketsOf[0] = Office("road_office", 0.0, 0.0, 1.0, 1.0)->building;
    g_ticketsOf[1] = RailOffice("rail_office", 0.0, 40.0, 0.0)->building;
    Office("new_office", 0.0, 0.0, 1.0, 1.0);
    Live(3, g_now.loadState, "Tickets");
    DashboardSetDrillDown(StatsJobTicketLine);
    OpenIt();
    Turn(1);
    int buttons = 0;
    for (int i = 0; i < Dash::g_hitCount; ++i) buttons += Dash::g_hits[i].kind == Dash::HIT_JOBS;
    bool both = buttons == 2, one = true;
    for (int kind = 0; kind < 2; ++kind)
    {
        DashboardOpenForBuilding(g_ticketsOf[kind], DASHBOARD_TAB_LOGISTICS);
        Fresh();
        const DrawnText* first = Find(L"\x00B7 9999 trips");
        const DrawnText* second = Find(L"9899 trips");
        // Of 48 the 32 still driven come first, and twelve are on a page.
        both = both && first && second && first->y < second->y && Shown(L"1234.4") && Shown(L"5000 / 4999") && Shown(L"100%") && Shown(L"12.3") && !Shown(L"9799 trips") && Shown(L"Page 1/4") && Shown(kind ? L"Rail Office (R0001)" : L"Road Office (D0001)");
        int copies = g_ticketCopies;
        Frame();
        one = one && g_ticketCopies - copies == 1; // the count and all the rows, the first as well
        for (int page = 0; page < 3; ++page) PressText(L"Next >");
        Away(); Frame();
        both = both && Shown(L"Page 4/4") && Shown(L" 5299 trips") && !Shown(L" 5399 trips") && !Shown(L"9999 trips");
        copies = g_ticketCopies;
        Frame();
        both = both && g_ticketCopies - copies == 1; // of 20 KB, whatever is on the page
    }
    Check("the_tickets_of_both_kinds_of_office_can_be_read", both);
    Check("a_page_of_tickets_is_of_one_copy", one);
    g_manyTrips = 2; // short place names; the complete route fits without an ellipsis
    DashboardOpenForBuilding(g_ticketsOf[0], DASHBOARD_TAB_LOGISTICS);
    Away(); Fresh();
    const DrawnText* route = Find(L"Shop Small");
    bool fits = route && !wcsstr(route->text, L"...") && Shown(L"19998 trips");
    if (route) { PointAt(route->x + 3, route->y + 5); Frame(); }
    Check("uncut_tickets_explain_the_trip", fits && Told(L"From: 2 sources") && !Told(L"Shop Small") && !Told(L"19998 trips") && !Told(L"1234.4") &&
          !Told(L"100%") && !Told(L"12.3") && Told(L"85%") && Told(L"Last delivery:") &&
          Shown(L"Avg (t)") && Shown(L"Fill %") && Shown(L"Cycle (d)"));
    void* moved[] = { g_ticketsOf[1], g_ticketsOf[0] };
    At<void**>(g_image, DB_GAME + 0x11BB8) = moved;
    At<void**>(g_image, DB_GAME + 0x11BC0) = moved + 2;
    Away(); Frame();
    const bool survives = Dash::g_detail == g_ticketsOf[0] && Shown(L"19998 trips");
    moved[0] = moved[1];
    At<void**>(g_image, DB_GAME + 0x11BC0) = moved + 1;
    Frame();
    Check("jobs_survive_unrelated_removals", survives && Dash::g_detail == g_ticketsOf[0]);
    ListPlaces(); Fresh();
    g_manyTrips = 1;
    Away();
    g_ticketCount = 0; // the office is still there, and its tickets are not
    Frame(2);
    Check("a_list_that_ended_leads_back", !Dash::g_detail && Shown(L"Rail Office") && Shown(L"New Office"));
    g_ticketCount = 48;
    DashboardSetDrillDown(NULL);
    g_ticketsOf[0] = g_ticketsOf[1] = NULL;
    CloseIt();
}

void Healthy()
{
    Empty();
    g_now.loadState = LOAD + 2;
    Office("good_distribution_office", 0.0, 0.0, 3.0, 1.0);
    Stand("container_stand_fine", 1.0, 1.0, 0.0, 0.0);
    Shop("shop_fine", 0.0, 0.0);
    PowerPlant("powerplant_gas", 500.0, 10.0);
    AddHeat("heating_big", 400.0, 4.0)->loadState = g_now.loadState;
    AddStation("bus_stop_fine", 100.0, 2.0)->loadState = g_now.loadState;
    StatsRenderFactoryRef* mill = AddFactory("steel", "iron");
    mill->loadState = g_now.loadState;
    StatsRenderPublishFactories(g_factories, g_factoryCount);
    Live(5, g_now.loadState, "Village");
    OpenIt();
    Turn(2);
    // The mill of the republic before had the same number and a bad week, and this one no day yet.
    const bool fresh = Cell(L"Steel (F0001)", 1, L"-") && Cell(L"Steel (F0001)", 3, L"-");
    FactoryWeek(mill, "steel_mill", 0, FINE);
    Turn(0);
    Check("a_healthy_republic_has_no_alerts", Count() == 0 && Shown(L"No active alerts \x2014 all tracked buildings look healthy.") &&
          !Shown(L"CRITICAL") && !Shown(L"WARNING"));
    Turn(2);
    Check("a_factory_has_the_days_of_its_own_republic", fresh && Cell(L"Steel Mill", 3, L"-") && Cell(L"Steel Mill", 2, L"100%") && Count() == 3);
    // These look short every day, but the fabric factory averaged 90% even
    // though the last day was poor, and staffing did not push the other below 80%.
    StatsRenderFactoryRef* fabric = AddFactory("fabric", "crops");
    StatsRenderFactoryRef* clothes = AddFactory("clothes", "fabric");
    fabric->loadState = clothes->loadState = g_now.loadState;
    for (int i = 0; i < 7; ++i) FactoryDay(fabric, TODAY - 14 + i, NO_INPUT, "fabric_factory"); // not this week
    for (int i = 0; i < 7; ++i)
    {
        FactoryDay(fabric, TODAY - 7 + i, NO_INPUT, "fabric_factory", 12.0f, i == 6 ? 0.3f : 1.0f);
        FactoryDay(clothes, TODAY - 7 + i, NO_WORKERS, "clothes_factory", 12.0f, 0.8f);
    }
    StatsRenderPublishFactories(g_factories, g_factoryCount);
    Turn(0);
    const bool quiet = Count() == 0;
    Dash::g_config.alerts.factoryMinProductivityPct = 90;
    Fresh();
    const bool atFloor = Count() == 1 && Critical(L"Too few workers");
    // Four of ten seats filled: 60% is not MORE than 60%, but exceeds 55%.
    Dash::g_config.alerts.workerMissingWarnPct = 60;
    Fresh();
    const bool atCap = Count() == 0;
    Dash::g_config.alerts.workerMissingWarnPct = 55;
    Fresh();
    StatsRenderDailyFrame shift = {};
    shift.factor = 0.4f; shift.powerAvailability = 100; shift.workersNeeded = 20; shift.workers = 15;
    const bool atDefault = StatsFactoryDayLimit(clothes, &shift, NULL, 25) != FACTORY_LIMIT_WORKERS;
    shift.workers = 19;
    const bool oneMissing = StatsFactoryDayLimit(clothes, &shift, NULL, 0) == FACTORY_LIMIT_WORKERS;
    shift.workersNeeded = shift.workers = 0;
    Check("worker_alert_uses_strict_manual_target_share", atCap && Count() == 1 && Critical(L"Too few workers") &&
          atDefault && oneMissing && StatsFactoryDayLimit(clothes, &shift, NULL, 0) != FACTORY_LIMIT_WORKERS);
    Dash::g_config.alerts.workerMissingWarnPct = g_wanted.alerts.workerMissingWarnPct;
    Dash::g_config.alerts.factoryMinProductivityPct = 95;
    Fresh();
    Check("productive_factories_do_not_cry_shortage", quiet && atFloor && Count() == 2 && Critical(L"Fabric Factory"));
    Dash::g_config.alerts.factoryMinProductivityPct = g_wanted.alerts.factoryMinProductivityPct;
    CloseIt();
}

void FactoryWaste()
{
    Empty();
    g_now.loadState = LOAD + 86;
    StatsRenderFactoryRef* coal = AddFactory("coal", "rawcoal");
    StatsRenderFactoryRef* steel = AddFactory("steel", "iron");
    coal->loadState = steel->loadState = g_now.loadState;
    StatsRenderDailyFrame days[7] = {};
    for (int i = 0; i < 7; ++i)
    {
        StatsRenderDailyFrame& day = days[i];
        day.year = (int)((TODAY - 7 + i) / 365);
        day.day = (int)((TODAY - 7 + i) % 365);
        day.factor = 0.19f;
        day.powerAvailability = 100.0f;
        day.wasteFullPercent = i < 5 ? 60.0f : 5.0f;
        day.stockOutputCount = 1; // a named waste blockage outranks generic storage full
        day.stockOutputs[0] = { 0, 0, 98.0f, 100.0f };
        DashboardNoteFactoryDay(coal->loadState, coal->logicalId, coal->generation, "coal_processing", &day);
        StatsRenderDailyFrame productive = day;
        productive.factor = 0.8f;
        productive.wasteFullPercent = 60.0f;
        DashboardNoteFactoryDay(steel->loadState, steel->logicalId, steel->generation, "steel_mill", &productive);
    }
    StatsRenderPublishFactories(g_factories, g_factoryCount);
    Live(5, g_now.loadState, "Coal");
    OpenIt();
    const DrawnText* problem = Find(L"Waste full (5/7 days)");
    if (problem) PointAt(problem->x + 5.0f, problem->y + 5.0f);
    Frame();
    Check("waste_full_is_a_factory_alert", Count() == 1 && problem && Told(L"WARNING: average output 19.0%") &&
          Told(L"below 80%") && Told(L"clear trash to restore output"));
    const bool quiet = !Shown(L"Waste full (7/7 days)");
    Away(); Turn(2);
    const DrawnText* warning = Find(L"Waste full 5/7 d");
    const DrawnText* plain = Find(L"Waste full 7/7 d");
    const bool recorded = plain && plain->colour == DB_INK;
    const bool highlighted = warning && warning->colour == DB_INK_WARNING;
    if (warning) PointAt(warning->x + 5.0f, warning->y + 5.0f);
    Frame();
    Check("waste_full_beside_the_production_rate", highlighted && Cell(L"Coal Processing", 2, L"19%") &&
          Cell(L"Coal Processing", 3, L"Waste full 5/7 d") && Told(L"Average daily output") && !Told(L"Waste full: 5 days."));
    Dash::g_config.alerts.factoryMinProductivityPct = 81;
    Away(); Fresh();
    const DrawnText* severe = Find(L"Waste full 7/7 d");
    const bool red = severe && severe->colour == DB_INK_CRITICAL;
    Turn(0);
    Check("waste_full_obeys_the_productivity_floor", quiet && recorded && red && Count() == 2 &&
          Critical(L"Waste full (7/7 days)") && Shown(L"Waste full (7/7 days)"));
    Dash::g_config.alerts.factoryMinProductivityPct = g_wanted.alerts.factoryMinProductivityPct;
    CloseIt();
    Begin();
    g_ttFrameEnabled = g_frameCursorValid = true;
    g_ttDomain = TT_DOMAIN_FACTORY;
    g_frameCursorX = g_frameCursorY = 5.0f;
    DrawFactoryLimitLine(coal, days, 7, g_font[1], 0.0f, 0.0f, 1.0f);
    Check("factory_waste_full_line_and_tooltip", Shown(L"Bottleneck: Waste full (5 of 7 days)") &&
          wcsstr(g_ttNote, L"Waste full: 5 days.") && wcsstr(g_ttNote, L"Days: full 2"));
    g_ttFrameEnabled = g_frameCursorValid = g_ttHave = false;
}

void Trash()
{
    Empty();
    g_now.loadState = LOAD + 4;
    Stand("stand_a", 2.0, 2.0, 0.0, 0.0);
    Stand("stand_b", 3.5, 3.5, 0.5, 0.5);
    Stand("stand_c", 0.25, 0.25, 0.0, 0.2);
    Stand("stand_gap", 40.0, 40.0, 0.0, 0.0)->unread = true; // some of every day of it was not seen
    Live(5, g_now.loadState, "Dump");
    OpenIt();
    Turn(3);
    const Dash::Table* table = &Dash::g_tables[Dash::g_shown];
    if (fabs(table->generated - 5.75) > 0.001) printf("  %g made, %g taken, %d of %d\n", table->generated, table->collected, table->measured, table->stands);
    Check("the_trash_of_the_republic_is_the_sum_of_its_stands", fabs(table->generated - 5.75) < 0.001 && fabs(table->collected - 5.75) < 0.001 &&
          Shown(L"Republic trash (est.): 5.8 t/day new, 5.8 t/day cleared"));
    Check("a_stand_without_a_whole_day_is_not_in_the_sum", table->stands == 4 && table->measured == 3 &&
          Shown(L"; 1 still collecting data") && Cell(L"Stand Gap", 1, L"-") && Cell(L"Stand Gap", 2, L"-"));
    Check("overflowing_stands_are_counted", table->overflowing == 2 && Shown(L"2 of 4 stands overflow"));
    CloseIt();
}

void Context_()
{
    // Rows of the last republic are on the screen, and then it is not settled any more.
    Empty();
    g_now.loadState = LOAD + 8;
    Office("old_republic_office", 3.0, 0.0, 1.0, 1.0);
    Live(4, g_now.loadState, "Old");
    OpenIt();
    const bool before = Shown(L"Old Republic Office");
    g_contextSettled = false;
    Frame(); // the very next one, not half a second later
    const bool hidden = !Shown(L"Old Republic Office") && Count() == 0 && Shown(L"Waiting for the republic to load.");
    g_contextSettled = true;
    Frame();
    Check("nothing_is_shown_while_no_republic_is_settled", before && hidden && Shown(L"Old Republic Office"));
    // Another one: its own lanes have said nothing yet, and what is published is of the one before.
    g_now.loadState = LOAD + 10;
    AddHeat("old_heating", 1.0, 4.0)->loadState = LOAD + 8;
    AddStation("old_stop", 1.0, 90.0)->loadState = LOAD + 8;
    StatsRenderFactoryRef* mill = AddFactory("steel", "iron");
    mill->loadState = LOAD + 8;
    FactoryWeek(mill, "old_mill", 7, NO_INPUT);
    StatsRenderPublishFactories(g_factories, g_factoryCount);
    Frame();
    bool clean = Count() == 0 && !Shown(L"Old");
    for (int tab = 1; tab < 4; ++tab) { Turn(tab); clean = clean && Count() == 0 && !Shown(L"Old"); }
    Check("nothing_of_the_republic_before_is_shown", clean);
    // A list that could not be read whole leaves the one on the screen, and is tried again.
    CloseIt();
    g_now.loadState = LOAD + 8;
    OpenIt();
    const int count = Count();
    g_busy = true;
    Fresh();
    const bool kept = count > 0 && Count() == count;
    g_busy = false;
    const int reads = g_reads;
    Frame();
    Check("a_list_being_written_is_read_on_the_next_frame", kept && Count() == count && g_reads > reads);
    CloseIt();
}

void Recent()
{
    // Stuck for longer than the 31-day snapshot, and then not any more for three days.
    Empty();
    g_now.loadState = LOAD + 24;
    Actor* office = Office("office_now", 3.0, 0.0, 2.0, 1.0);
    Settle(g_now.loadState, "Recent", TODAY - 42);
    for (long long ordinal = TODAY - 42; ordinal < TODAY; ++ordinal)
    {
        if (ordinal == TODAY - 3) Set(office, OFFICE_PARKED_LADEN, 0.0, 8.0);
        for (int part = 0; part < 4; ++part) LaneTick(ordinal, 0.25, part, g_now.loadState, true, "Recent");
    }
    LaneTick(TODAY, 0.001, 3, g_now.loadState, true, "Recent");
    g_largestHistory = 0;
    OpenIt();
    Check("alerts_copy_only_the_latest_week", g_largestHistory == DB_RECENT_DAYS + 1);
    const bool calm = Count() == 0;
    Turn(1);
    Check("what_counts_is_the_newest_day", calm && Cell(L"Office Now", 3, L"0.0 / 8"));
    CloseIt();
}

void Cadence()
{
    Tap(F8); // open
    Away();
    Fresh();
    int reads = g_reads;
    Frame(93); // 1,488 ms
    const bool lazy = g_reads == reads;
    Frame();
    const bool refreshed = g_reads > reads;
    Turn(DASHBOARD_TAB_PRODUCTION);
    const int lanes = g_laneReads;
    reads = g_reads;
    const bool selected = PressChip(1); // Factories: no lanes, heat, mines or water
    Fresh();
    Check("filtered_build_skips_unrelated_families", selected && g_reads == reads && g_laneReads == lanes);
    PressChip(0);
    Turn(DASHBOARD_TAB_SETTINGS);
    reads = g_reads;
    const int settingsLanes = g_laneReads;
    Fresh();
    Check("settings_read_no_history", g_reads == reads && g_laneReads == settingsLanes);
    Turn(DASHBOARD_TAB_ALERTS);
    Frame(93); // the closing frame itself would be due for a refresh
    reads = g_reads;
    CloseIt();
    const LONG64 timed = g_statsPerf.renders;
    const int texts = g_textCount;
    Frame(200);
    Check("lists_refresh_after_1500_ms_while_open", lazy && refreshed);
    Check("idle_frames_and_input_skip_timing", timed == g_statsPerf.renders);
    Check("a_closed_window_does_nothing", g_reads == reads && texts == 0 && g_textCount == 0 && g_quadCount == 0 && g_barriers == 0);
}

// --- keys and the mouse -------------------------------------------------------------------------------
void Mouse()
{
    CloseIt();
    PointAt(500.0f, 400.0f);
    Frame();
    g_down[0] = true; g_wheelTurn = 120.0f;
    Frame();
    const bool closed = g_seen.held && g_seen.pressed && g_seen.wheel == 120.0f;
    g_down[0] = false; g_wheelTurn = 0.0f;
    Frame();
    Check("a_closed_window_takes_no_clicks", closed);

    OpenIt();
    const float inX = Dash::g_x + Dash::g_width * 0.5f, inY = Dash::g_y + Dash::g_height * 0.6f, outX = Dash::g_x - 40.0f;
    PointAt(inX, inY);
    Frame();
    g_down[0] = true; g_down[1] = true; g_down[3] = true; g_wheelTurn = -120.0f;
    Frame();
    bool swallowed = !g_seen.held && !g_seen.pressed && g_seen.wheel == 0.0f && !Input()[0x302] && !Input()[0x303] && !Input()[0x306] && !Input()[0x307];
    g_wheelTurn = 0.0f;
    Frame(3); // held: the engine finds it new every time
    swallowed = swallowed && !g_seen.held && !g_seen.pressed;
    PointAt(outX, inY); // off the window with the button still down
    Frame(3);
    const bool captured = !g_seen.held && !g_seen.pressed;
    g_down[0] = g_down[1] = g_down[3] = false;
    Frame();
    Check("a_click_on_the_window_is_not_the_games", swallowed && DashboardIsOpen());
    Check("a_button_taken_stays_taken_until_it_is_let_go", captured);

    g_wheelTurn = 120.0f;
    g_down[0] = true;
    Frame();
    const bool outside = g_seen.held && g_seen.pressed && g_seen.wheel == 120.0f;
    g_wheelTurn = 0.0f;
    PointAt(inX, inY); // a drag of the map that comes over the window
    Frame();
    const bool drag = g_seen.held && !g_seen.pressed;
    g_wheelTurn = 120.0f;
    Frame();
    const bool wheel = g_seen.wheel == 120.0f;
    g_wheelTurn = 0.0f;
    g_down[0] = false;
    Frame();
    Check("a_click_beside_the_window_is_the_games", outside);
    Check("a_drag_begun_elsewhere_goes_on", drag && wheel);

    // Just inside and just outside of each edge.
    bool edges = true;
    const float l = Dash::g_x, t = Dash::g_y, r = l + Dash::g_width, b = t + Dash::g_height;
    const struct { float x, y; bool in; } points[] = { { l + 1, t + 60, true }, { l - 1, t + 60, false }, { r - 1, b - 5, true },
        { r + 1, b - 5, false }, { l + 90, t - 1, false }, { l + 90, b + 1, false }, { l + 90, b - 1, true } };
    for (const auto& point : points)
    {
        PointAt(point.x, point.y);
        Frame();
        g_down[1] = true; // the right one, which nothing here answers to
        Frame();
        if ((Input()[0x302] != 0) == point.in) { edges = false; printf("  edge at %g, %g\n", point.x, point.y); }
        g_down[1] = false;
        Frame();
    }
    Check("the_window_takes_clicks_to_its_edges", edges);

    // What the game was about to print at the cursor.
    wchar_t* hover = (wchar_t*)(g_image + DB_GAME + DB_G_HOVER_TEXT);
    void** box = (void**)(g_image + DB_GAME + DB_G_HOVER_BUILDING);
    PointAt(inX, inY); hover[0] = L'x'; *box = hover;
    Frame();
    const bool quiet = !hover[0] && !*box;
    PointAt(outX, inY); hover[0] = L'x'; *box = hover;
    Frame();
    Check("the_game_says_nothing_at_the_cursor_over_the_window", quiet && hover[0] == L'x' && *box == hover);
    hover[0] = 0; *box = NULL;

    // In the menu and while loading nothing draws the frame. The window is still open, but not there.
    PointAt(inX, inY);
    Frame();
    g_time += GONE;
    g_down[0] = true;
    const bool menu = Look() && Input()[0x300];
    g_down[0] = false;
    Look();
    g_keys[F8] = true;
    Look();
    const bool key = DashboardIsOpen() && Input()[0x100 + F8];
    g_keys[F8] = false;
    Look();
    // Nor another input object.
    static unsigned char other[0x800];
    Frame();
    g_down[0] = true;
    Look(other);
    const bool stranger = other[0x300] && other[0x301];
    g_down[0] = false;
    Check("without_the_republic_on_the_screen_the_input_is_the_games", menu && key && stranger);
    Frame();
    CloseIt();
}

void Keys()
{
    CloseIt();
    g_keys[F8] = true;
    Frame();
    const bool opened = DashboardIsOpen() && !Input()[0x100 + F8];
    Frame(10); // held down is pressed once
    const bool once = DashboardIsOpen();
    g_keys[F8] = false;
    Frame();
    Tap(F8);
    const bool closed = !DashboardIsOpen();
    g_keys[CTRL] = true;
    Tap(F8);
    g_keys[CTRL] = false;
    Frame();
    Check("the_key_opens_and_closes", opened && once && closed);
    Check("with_ctrl_the_key_is_the_games", !DashboardIsOpen());

    Tap(F8);
    g_keys[ESCAPE] = true;
    Frame();
    bool swallowed = !g_seen.escape && !Input()[ESCAPE];
    for (int i = 0; i < 5; ++i) { Frame(); swallowed = swallowed && !g_seen.escape; }
    const bool gone = !DashboardIsOpen();
    g_keys[ESCAPE] = false;
    Frame();
    g_keys[ESCAPE] = true;
    Frame();
    Check("escape_closes_the_window_and_nothing_else", swallowed && gone);
    Check("the_next_escape_is_the_games", g_seen.escape);
    g_keys[ESCAPE] = false;
    Frame();
}

// --- the window ----------------------------------------------------------------------------------------
void Crowd() // 30 offices, the last of them the worst
{
    Empty();
    g_now.loadState = LOAD + 12;
    for (int i = 0; i < 30; ++i)
    {
        char name[32];
        sprintf_s(name, "office_%02d", i);
        Office(name, 0.1 + i * 0.1, 0.0, 2.0, 1.0);
    }
    Live(3, g_now.loadState, "Crowd");
}

void Pages()
{
    Crowd();
    CloseIt();
    OpenIt();
    Turn(1);
    const bool first = Dash::g_pages == 3 && Shown(L"Page 1/3") && Shown(L"Office 29") && Shown(L"Office 18") && !Shown(L"Office 17");
    PressText(L"Next >");
    Away(); Frame();
    const bool second = Shown(L"Page 2/3") && Shown(L"Office 17") && !Shown(L"Office 29");
    PressText(L"Next >"); PressText(L"Next >"); PressText(L"Next >");
    Away(); Frame();
    const bool last = Shown(L"Page 3/3") && Shown(L"Office 05") && Shown(L"Office 00");
    PressText(L"< Prev");
    Away(); Frame();
    Check("pages_turn_and_stop_at_the_ends", first && second && last && Shown(L"Page 2/3"));
    PointAt(Dash::g_x + 200.0f, Dash::g_y + 200.0f);
    g_wheelTurn = -120.0f; Frame(4); g_wheelTurn = 0.0f; Frame(); // further than there are pages
    const bool down = Shown(L"Page 3/3");
    g_wheelTurn = 120.0f; Frame(2); g_wheelTurn = 0.0f; Frame();
    Check("the_wheel_turns_the_pages", down && Shown(L"Page 1/3"));
    PressText(L"Next >");
    Turn(0); // as many pages as there were
    const bool top = Shown(L"Page 1/3");
    Turn(1);
    PressText(L"Next >");
    Turn(2);
    const bool other = top && Dash::g_tab == 2 && Shown(L"Page 1/1") && Shown(L"No data yet");
    Turn(1);
    Check("another_tab_begins_at_its_first_page", other && Shown(L"Page 1/3") && Shown(L"Office 29"));
    // Click a heading: large first, small first, worst first again.
    PressText(L"Stuck cargo");
    Away(); Frame();
    const bool falling = Place(L"Office 29") == 0;
    PressText(L"Stuck cargo");
    Away(); Frame();
    const bool rising = Place(L"Office 00") == 0 && Place(L"Office 29") == 29;
    PressText(L"Building");
    Away(); Frame();
    const bool named = Place(L"Office 00") == 0 && Place(L"Office 01") == 1;
    PressText(L"Building"); PressText(L"Building");
    Away(); Frame();
    Check("a_heading_sorts_the_list", falling && rising && named && Place(L"Office 29") == 0 && Dash::g_sortColumn[1] == -1);
    PressText(L"X");
    Check("the_cross_closes_the_window", !DashboardIsOpen());
    Away();
}

bool OnScreen(const char* scene)
{
    const float width = (float)At<int>(g_image, P_SCREEN_WIDTH), height = (float)At<int>(g_image, P_SCREEN_HEIGHT);
    bool good = true;
    for (int i = 0; i < g_quadCount; ++i)
    {
        const Quad* q = &g_quads[i];
        const float l = q->tip ? 0.0f : Dash::g_x, t = q->tip ? 0.0f : Dash::g_y, r = q->tip ? width : l + Dash::g_width, b = q->tip ? height : t + Dash::g_height;
        if (q->x >= l - 0.01f && q->y >= t - 0.01f && q->x + q->width <= r + 0.05f && q->y + q->height <= b + 0.05f) continue;
        printf("  %s: a quad at %.1f, %.1f, %.1f x %.1f%s\n", scene, q->x, q->y, q->width, q->height, q->tip ? " of the box" : "");
        good = false;
    }
    if (Dash::g_x < 0.0f || Dash::g_y < 0.0f || Dash::g_x + Dash::g_width > width || Dash::g_y + Dash::g_height > height)
    {
        printf("  %s: the window at %.1f, %.1f, %.1f x %.1f\n", scene, Dash::g_x, Dash::g_y, Dash::g_width, Dash::g_height);
        good = false;
    }
    return good;
}

// Every text has a place of its own, inside the window, and the box holds its lines.
bool TextsFit(const char* scene)
{
    bool good = true;
    float l = 1e9f, t = 1e9f, r = -1e9f, b = -1e9f; // of the box
    for (int i = 0; i < g_quadCount; ++i)
        if (g_quads[i].tip && i < g_quadsAtBarrier) // not the pointer in the last batch
        {
            if (g_quads[i].x < l) l = g_quads[i].x;
            if (g_quads[i].y < t) t = g_quads[i].y;
            if (g_quads[i].x + g_quads[i].width > r) r = g_quads[i].x + g_quads[i].width;
            if (g_quads[i].y + g_quads[i].height > b) b = g_quads[i].y + g_quads[i].height;
        }
    for (int i = 0; i < g_textCount; ++i)
    {
        const DrawnText* a = &g_texts[i];
        const bool in = a->tooltip ? a->x >= l && a->x + a->width <= r + 0.5f && a->y >= t && a->y + a->height <= b + 1.0f
            : a->x >= Dash::g_x && a->x + a->width <= Dash::g_x + Dash::g_width + 0.5f && a->y >= Dash::g_y && a->y + a->height <= Dash::g_y + Dash::g_height + 1.0f;
        if (!in) { printf("  %s: outside at %.1f, %.1f, %.1f wide: %ls\n", scene, a->x, a->y, a->width, a->text); good = false; }
        for (int j = i + 1; !a->tooltip && j < g_textCount; ++j)
        {
            const DrawnText* c = &g_texts[j];
            if (c->tooltip || a->x + a->width <= c->x + 0.5f || c->x + c->width <= a->x + 0.5f || a->y + a->height * 0.8f <= c->y ||
                c->y + c->height * 0.8f <= a->y) continue;
            printf("  %s: '%ls' over '%ls'\n", scene, a->text, c->text);
            good = false;
        }
    }
    return good;
}
// Only the name of a building and the words of a problem may be cut short.
bool NothingIsCut(const char* scene)
{
    bool good = true;
    const Dash::Table* table = &Dash::g_tables[Dash::g_shown];
    for (int i = 0; i < g_textCount; ++i)
    {
        const size_t length = wcslen(g_texts[i].text);
        if (g_texts[i].tooltip || length < 4 || wcscmp(g_texts[i].text + length - 3, L"...") != 0) continue;
        bool allowed = false;
        for (int row = 0; row < table->count && !allowed; ++row)
            allowed = wcsncmp(table->rows[row].name, g_texts[i].text, length - 3) == 0 ||
                      (Dash::g_tab == 0 && wcsncmp(table->rows[row].cells[1], g_texts[i].text, length - 3) == 0);
        if (allowed) continue;
        char utf8[600] = {};
        WideCharToMultiByte(CP_UTF8, 0, g_texts[i].text, -1, utf8, 599, NULL, NULL);
        printf("  %s: cut short: %s\n", scene, utf8);
        good = false;
    }
    return good;
}

void LongFigures() // the longest names and figures the game can come up with
{
    Empty();
    g_now.loadState = LOAD + 14;
    Actor* office = Office("industrial_road_distribution_office_of_the_northern_district", 12.3, 0.99, 1.0, 2.0);
    Set(office, OFFICE_OUT, 39.0, 40.0); Set(office, OFFICE_PARKED_LADEN, 12.3, 40.0);
    Set(office, OFFICE_FULL, 13.0, 39.0); Set(office, OFFICE_PART, 14.0, 39.0);
    Set(office, OFFICE_GONE, 12.3, 50.0);
    g_ticketsOf[0] = g_actors[g_actorCount - 1].building;
    Office("full_distribution_office", 0.0, 0.0, 4.0, 0.0);
    g_ticketsOf[1] = RailOffice("industrial_rail_distribution_office_of_the_northern_district", 123.4, 150.0, 0.99)->building;
    Actor* site = Add(PANEL_FAMILY_CONSTRUCTION, PF_CONSTRUCTION, "construction_office_v2");
    Set(site, CONSTRUCTION_OUT, 12.0, 20.0); Set(site, CONSTRUCTION_FULL, 1.0, 9.0); Set(site, CONSTRUCTION_PART, 5.0, 9.0);
    Set(site, CONSTRUCTION_BUS_FILL, 40.0, 90.0); Set(site, CONSTRUCTION_MECHANISMS_OUT, 3.0, 5.0);
    Set(site, CONSTRUCTION_LADEN, 6.0, 9.0); Set(site, CONSTRUCTION_LOAD, 3.0, 6.0);
    Actor* technical = Add(PANEL_FAMILY_TECHNICAL, PF_TECHNICAL, "technical_services_large");
    Set(technical, TECH_OUT, 12.0, 30.0); Set(technical, TECH_LADEN, 6.0, 12.0); Set(technical, TECH_PARKED_LADEN, 12.3, 30.0);
    PowerPlant("powerplant_nuclear_twin_reactor", 0.0012, 0.00025);
    PowerPlant("powerplant_coal_big", 1234.0, 123.4);
    Actor* farm = Add(PANEL_FAMILY_FARMS, PF_FARM, "agricultural_farm_large");
    Set(farm, FARM_STORE, 4990.0, 5000.0); Set(farm, FARM_IN_FIELDS, 123.4, 0.0); Set(farm, FARM_GROWTH, 0.77, 0.0);
    Set(farm, FARM_MACHINES_OUT, 5.0, 10.0); Set(farm, FARM_FIELD_WORKERS, 12.0, 0.0);
    Stand("container_stand_special_large", 123.4, 123.4, 1.0, 1.0);
    Shop("shopping_center_moscow_type_large", 1.0, 1234.0);
    Set(Add(PANEL_FAMILY_SERVICES, PF_HOSPITAL, "district_hospital"), SERVICE_SERVED, 12.0, 50.0);
    Shop("electronics_store", 0.0, 0.0);
    Set(&g_actors[g_actorCount - 1], SERVICE_EMPTY + 3, 0.995, 1.0);
    HeatRenderBuilding* heat = AddHeat("heating_plant_large_with_chimney", 1234.5, 123.4);
    heat->loadState = g_now.loadState;
    for (int i = 0; i < 10; ++i) heat->days[i].generatedGJ = 12345.6;
    WaterRenderBuilding* water = &g_water[g_waterCount++];
    memset(water, 0, sizeof(*water));
    water->building = Place(); water->loadState = g_now.loadState; water->treatmentKind = 98; water->dayCount = 1;
    strcpy_s(water->displayId, "W0001"); strcpy_s(water->definition, "sewage_treatment_large");
    water->days[0] = { (int)(TODAY / 365), (int)(TODAY % 365) - 1, 0, 123456.0, 20.0, 40.0, 0.5, 1, 1, 1 };
    MineRenderBuilding* mine = &g_mines[g_mineCount++];
    memset(mine, 0, sizeof(*mine));
    mine->building = Place(); mine->loadState = g_now.loadState; mine->dayCount = 1; mine->unitKind = STATS_UNIT_MASS;
    strcpy_s(mine->displayId, "M0001"); strcpy_s(mine->definition, "uranium_mine"); strcpy_s(mine->resource, "rawbauxite");
    mine->days[0].year = (int)(TODAY / 365); mine->days[0].day = (int)(TODAY % 365) - 1;
    mine->days[0].extracted = 1234.5; mine->days[0].extractedValid = 1;
    AddStation("passenger_station_central", 12345.0, 12345.0)->loadState = g_now.loadState;
    static const char* const goods[] = { "prefabpanels", "mcomponents", "nuclearfuel", "eletronics" };
    for (int i = 0; i < 12; ++i)
    {
        StatsRenderFactoryRef* mill = AddFactory(goods[i % 4], "chemicals");
        mill->loadState = g_now.loadState;
        for (int day = 0; day < 7; ++day)
            FactoryDay(mill, TODAY - 7 + day, i == 0 ? WASTE_BLOCKED : i % 4, "mechanical_components_factory_large", 1234.5f);
    }
    StatsRenderPublishFactories(g_factories, g_factoryCount);
    Live(5, g_now.loadState, "Metropolis");
}

// For whoever wants to look at it: the quads, then the texts.
void Picture(const char* scene)
{
    if (!g_dump) return;
    Dump(scene);
    for (int i = 0; i < g_quadCount; ++i)
        fprintf(g_dump, "Q %g %g %g %g %g %g %g %d\n", g_quads[i].x, g_quads[i].y, g_quads[i].width, g_quads[i].height,
                g_quads[i].color.r, g_quads[i].color.g, g_quads[i].color.b, g_quads[i].tip ? 1 : 0);
}

bool PressChip(int index)
{
    for (int i = 0; i < Dash::g_hitCount; ++i)
    {
        const Dash::Hit hit = Dash::g_hits[i];
        if (hit.kind != Dash::HIT_FILTER || hit.value != index) continue;
        const wchar_t* label = StatsText(Dash::kFilters[Dash::g_tab][index].label);
        bool shown = false;
        for (int j = 0; j < g_textCount; ++j)
        {
            const DrawnText& text = g_texts[j];
            if (!text.tooltip && !wcscmp(text.text, label) && text.x >= hit.x && text.y >= hit.y &&
                text.x + text.width <= hit.x + hit.width + 0.5f && text.y + text.height <= hit.y + hit.height + 0.5f)
                shown = true;
        }
        if (!shown) return false;
        Press(hit.x + hit.width / 2, hit.y + hit.height / 2);
        Away(); Frame();
        return Dash::g_filter[Dash::g_tab] == index && Dash::g_page == 0;
    }
    return false;
}

// The harness has no native textures. Check against the visible body of the
// 1024 x 850 quad, not its transparent margins. Include disabled footer buttons.
bool InsideParchment(const char* scene)
{
    const float dx = Dash::g_width * (18.0f / 1024), dy = Dash::g_height * (18.0f / 850);
    auto inside = [&](const auto& r) {
        if (r.x > Dash::g_x + dx && r.y > Dash::g_y + dy && r.x + r.width < Dash::g_x + Dash::g_width - dx &&
            r.y + r.height < Dash::g_y + Dash::g_height - dy) return true;
        printf("  %s: outside parchment %.1f %.1f %.1f x %.1f\n", scene, r.x, r.y, r.width, r.height);
        return false;
    };
    for (int i = 0; i < Dash::g_hitCount; ++i)
        if (Dash::g_hits[i].kind != Dash::HIT_TITLE && !inside(Dash::g_hits[i])) return false;
    for (int i = 0; i < g_textCount; ++i) if (!g_texts[i].tooltip && !inside(g_texts[i])) return false;
    for (int i = 0; i < g_quadCount; ++i)
    {
        const Quad& q = g_quads[i];
        if (q.tip || q.color.r == Dash::kBorder[0]) continue;
        if (q.color.r == Dash::kPaper[0] && q.width == Dash::g_width && q.height == Dash::g_height) continue;
        // Title and underline run to the edge of the baked strip, checked below.
        if ((q.color.r == Dash::kTitle[0] || q.color.r == Dash::kDark[0]) && q.width > Dash::g_width * 0.9f) continue;
        if (!inside(q)) return false;
    }
    return true;
}

bool TitleFits()
{
    const Dash::Hit *title = NULL, *close = NULL;
    for (int i = 0; i < Dash::g_hitCount; ++i)
    {
        const auto& hit = Dash::g_hits[i];
        if (hit.kind == Dash::HIT_TITLE) title = &hit;
        if (hit.kind == Dash::HIT_CLOSE) close = &hit;
        if (hit.kind == Dash::HIT_TAB && (!title || hit.y < title->y + title->height - 0.01f)) return false;
    }
    if (!title || !close || close->x <= title->x || close->x + close->width >= title->x + title->width ||
        close->y <= title->y || close->y + close->height >= title->y + title->height) return false;
    // Map the painted quad back to texture pixels. No old red at either edge,
    // no paint beyond the parchment, and the entire title can be dragged.
    for (int i = 0; i < g_quadCount; ++i)
    {
        const auto& q = g_quads[i];
        if (q.color.r != Dash::kTitle[0]) continue;
        const float left = (q.x - Dash::g_x) * 1024 / Dash::g_width, top = (q.y - Dash::g_y) * 850 / Dash::g_height;
        const float right = left + q.width * 1024 / Dash::g_width, bottom = top + q.height * 850 / Dash::g_height;
        return fabsf(left - 13) < 0.01f && fabsf(right - 1006) < 0.01f && top >= 25 && top <= 36.01f && bottom >= 76.99f &&
            fabsf(q.x - title->x) < 0.01f && fabsf(q.y - title->y) < 0.01f && fabsf(q.width - title->width) < 0.01f &&
            fabsf(q.height - title->height) < 0.01f;
    }
    return false;
}

bool CheckFilters(int tab, const char* scene)
{
    const int all = Count();
    const bool civic = tab == DASHBOARD_TAB_CIVIC;
    int together = 0;
    bool fits = true;
    if (tab == DASHBOARD_TAB_PRODUCTION)
    {
        if (Dash::kFilterCount[tab] != 7 || Shown(L"Farms")) return false;
        for (int i = 0; i < all; ++i) together += Dash::g_tables[Dash::g_shown].rows[i].type == STATS_TEXT_DASH_TYPE_FARM;
    }
    if (civic && (Dash::kFilterCount[tab] != 5 || Dash::kFilters[tab][0].type != STATS_TEXT_DASH_TYPE_STAND)) return false;
    for (int i = civic ? 0 : 1; i < Dash::kFilterCount[tab]; ++i)
    {
        if (!PressChip(i)) return false;
        fits = InsideParchment(scene) && OnScreen(scene) && TextsFit(scene) && NothingIsCut(scene) && fits;
        if (Dash::Totals())
        {
            if (!Shown(StatsText(STATS_TEXT_DASH_LAST_MONTH))) return false;
            continue;
        }
        together += Count();
        const Dash::Table& table = Dash::g_tables[Dash::g_shown];
        for (int n = 0; n < Count(); ++n)
        {
            const Dash::Row& row = table.rows[n];
            if (tab == 0)
            {
                if (row.tones[0] != (i == 1 ? Dash::TONE_CRITICAL : Dash::TONE_WARNING)) fits = false;
            }
            else if (row.type != Dash::kFilters[tab][i].type && !(tab == 2 && i == 5 && row.type == STATS_TEXT_DASH_TYPE_SEWAGE)) fits = false;
        }
    }
    return PressChip(0) && Count() == all && (civic ? together == 5 : together == all) && fits;
}

static const struct { int width, height; float dpi; } kScreens[] = {
    { 2560, 1600, 1.0f }, { 2560, 1600, 1.5f }, { 2560, 1600, 2.0f },
    { 1920, 1080, 1.0f }, { 1920, 1080, 1.5f }, { 1920, 1080, 2.0f }, { 1280, 720, 1.0f }, { 1280, 720, 1.5f }, { 1280, 720, 2.0f } };

// Exercise the live snapshot, not just the historical parked averages. These are
// the fields read by PanelFamiliesObserve, including the rail office's wagon yard.
void ParkedNames()
{
    Empty();
    g_now.loadState = LOAD + 87;
    const int types[] = { PF_DISTRIBUTION, PF_RAIL_DISTRIBUTION, PF_TECHNICAL };
    const wchar_t* names[] = { L"Truck 5%", L"Wagon 2", L"Collector 3" };
    static unsigned char offices[3][PF_B_INACTIVE + 8], descriptors[3][PF_T_SPECIALISTS + 8],
                         vehicleTypes[3][PF_VT_CAPACITY + 4], vehicles[3][PANEL_STUCK_LIMIT][PF_V_TYPE + 8];
    static unsigned char goods[3][PF_R_COEFFICIENT + 4], cargo[3][PF_S_ENTRY_STRIDE];
    static void* fleet[3][PANEL_STUCK_LIMIT];
    static unsigned char store[PF_S_STRIDE], yard[PF_Y_ENTRIES_END + 8], entry[PF_Y_ENTRY_STRIDE];
    for (int k = 0; k < 3; ++k)
    {
        void* office = offices[k];
        g_standing[++g_placeCount] = office;
        At<float>(office, B_COMPLETION) = 1.0f;
        At<void*>(office, 0x318) = descriptors[k];
        At<int>(descriptors[k], 0x368) = types[k];
        strcpy_s((char*)descriptors[k], 64, "industrial_transport_office_of_the_northern_district");
        At<int>(vehicleTypes[k], PF_VT_KIND) = k == 2 ? PF_S_KIND_SEWAGE : 0;
        At<float>(vehicleTypes[k], PF_VT_CAPACITY) = 12.0f;
        strcpy_s((char*)goods[k], 64, k == 2 ? "sewage" : "coal");
        At<float>(goods[k], PF_R_COEFFICIENT) = 1.0f;
        At<void*>(cargo[k], 0) = goods[k];
        At<float>(cargo[k], 8) = 2.5f;
        At<float>(cargo[k], 12) = 1.0f;
        const int count = k == 0 ? PANEL_STUCK_LIMIT : 1;
        for (int i = 0; i < count; ++i)
        {
            unsigned char* v = vehicles[k][i];
            fleet[k][i] = v;
            At<void*>(v, PF_V_HOME) = At<void*>(v, PF_V_STANDS_IN) = office;
            At<void*>(v, PF_V_TYPE) = vehicleTypes[k];
            At<void*>(v, PF_V_CARGO_BEGIN) = cargo[k];
            At<void*>(v, PF_V_CARGO_END) = cargo[k] + PF_S_ENTRY_STRIDE;
            v[PF_V_NAMED] = 1;
            wchar_t* name = (wchar_t*)(v + PF_V_NAME);
            if (i == 1) wmemset(name, L'W', 200); // no spaces, still leave room for cargo
            else if (i) swprintf_s(name, PF_V_NAME_CAPACITY, L"Lorry %d", i + 1);
            else wcscpy_s(name, PF_V_NAME_CAPACITY, names[k]);
        }
        if (k == 1)
        {
            At<int>(vehicleTypes[k], PF_VT_CLASS) = PF_VT_CLASS_WAGON;
            At<void*>(office, PF_B_STORAGES) = store;
            At<void*>(office, PF_B_STORAGES + 8) = store + sizeof(store);
            At<void*>(store, PF_S_YARD) = yard;
            At<void*>(yard, PF_Y_ENTRIES_BEGIN) = entry;
            At<void*>(yard, PF_Y_ENTRIES_END) = entry + sizeof(entry);
            At<void*>(entry, PF_Y_ENTRY_VEHICLE) = fleet[k][0];
        }
        else
        {
            At<void*>(office, PF_B_MACHINES_BEGIN) = fleet[k];
            At<void*>(office, PF_B_MACHINES_END) = fleet[k] + count;
        }
    }
    ListPlaces();
    LaneDispatchContext tick = { g_now.loadState, 1, g_now.year, 0, 0.25, "Parked", "E1" };
    Settle(tick.loadState, tick.folder, TODAY - 4);
    auto sample = [&]() {
        PanelFamiliesBeginDispatch(&tick);
        for (int k = 0; k < 3; ++k) PanelFamiliesObserve(offices[k], descriptors[k], types[k], NULL);
        PanelFamiliesEndDispatch();
    };
    for (int i = 0; i <= 12; ++i)
    {
        tick.day = g_now.day - 3 + i / 4;
        sample();
    }
    bool named[2] = { true, true };
    for (int pass = 0; pass < 2; ++pass)
    {
        Measure(pass == 0);
        for (const auto& screen : kScreens)
        {
            Screen(screen.width, screen.height, screen.dpi);
            OpenIt();
            for (int tab = 0; tab < 2; ++tab)
            {
                Turn(tab);
                int seen = 0;
                for (int i = 0; i < Dash::g_hitCount; ++i)
                {
                    const Dash::Hit hit = Dash::g_hits[i];
                    if (hit.kind != Dash::HIT_ROW) continue;
                    PointAt(hit.x + 10, hit.y + 5);
                    Frame();
                    for (int k = 0; k < 3; ++k)
                        if (hit.building == offices[k] && Told(names[k]) && !Told(names[(k + 1) % 3]) &&
                            Told(StatsText(STATS_TEXT_STUCK_NOW)) && Told(L"2.5 ") &&
                            (k || (Told(L"Lorry 8") && Told(L"WWW") && !Told(L"... (2.5 "))) &&
                            OnScreen("parked") && TextsFit("parked")) seen |= 1 << k;
                }
                if (seen != 7)
                {
                    printf("  parked: tab %d %dx%d at %g pass %d, saw %d\n", tab, screen.width, screen.height, screen.dpi, pass, seen);
                    named[tab] = false;
                }
            }
            CloseIt();
        }
    }
    Check("alerts_name_the_parked_vehicles", named[0]);
    Check("logistics_names_the_parked_vehicles", named[1]);
    Measure(true);
    Screen(1920, 1080, 1.0f);
    OpenIt();
    for (int i = 0; i < Dash::g_hitCount; ++i)
    {
        const Dash::Hit hit = Dash::g_hits[i];
        if (hit.kind == Dash::HIT_ROW && hit.building == offices[0]) PointAt(hit.x + 10, hit.y + 5);
    }
    Frame();
    const bool before = Told(names[0]);
    const ULONGLONG built = Dash::g_builtAt;
    At<float>(cargo[0], 8) = 0.0f;
    sample();
    Frame();
    Check("unloaded_vehicles_leave_the_tooltip_immediately", before && Dash::g_builtAt == built &&
          Told(StatsText(STATS_TEXT_DASH_TYPE_OFFICE)) && !Told(StatsText(STATS_TEXT_STUCK_NOW)) && !Told(names[0]));
    CloseIt();
}

bool CenteredControls()
{
    bool ok = true;
    for (int i = 0; i < Dash::g_hitCount; ++i)
    {
        const auto& hit = Dash::g_hits[i];
        if (hit.kind == Dash::HIT_ROW || hit.kind == Dash::HIT_JOBS) continue;
        bool found = false;
        for (int j = 0; j < g_textCount; ++j)
        {
            const auto& text = g_texts[j];
            if (text.tooltip || !Dash::Inside(text.x, text.y, hit.x, hit.y, hit.width, hit.height)) continue;
            // Use the same rounded font em as FakeCalcRect, not the shorter ink extent.
            const float cy = text.y + floorf((text.small ? 17 : 22) * g_dpiNow + 0.5f) / 2;
            const float cx = text.x + text.width / 2;
            if (fabsf(cx - (hit.x + hit.width / 2)) < 0.6f && fabsf(cy - (hit.y + hit.height / 2)) < 0.1f) found = true;
        }
        if (!found) { printf("  off-centre hit %d %d\n", (int)hit.kind, hit.value); ok = false; }
    }
    return ok;
}

bool PressHit(Dash::HitKind kind, int value = 0)
{
    for (int i = 0; i < Dash::g_hitCount; ++i)
    {
        const auto hit = Dash::g_hits[i];
        if (hit.kind != kind || hit.value != value) continue;
        Press(hit.x + hit.width / 2, hit.y + hit.height / 2);
        Away(); Frame();
        return true;
    }
    return false;
}

// A real distribution snapshot: a stocked pickup and a named empty shop.
// The historical samples below exercise the alert threshold independently.
void EmptyShop(void* office)
{
    static unsigned char descriptor[0xE98];
    strcpy_s((char*)descriptor, 64, "alpha");
    At<int>(descriptor, 0x368) = PF_DISTRIBUTION;
    At<void*>(office, 0x318) = descriptor;
    At<float>(office, B_COMPLETION) = 1.0f;
    static unsigned char food[256] = "food";
    At<float>(food, PF_R_COEFFICIENT) = 1.0f;
    static unsigned char shops[2][0x1400], type[0xE98], assignments[2][0x18], stations[2][2 * PF_D_UNLOAD];
    static unsigned char stores[2][PF_S_STRIDE], goods[2][PF_S_ENTRY_STRIDE];
    static void* route[2];
    auto vector = [](void* object, int offset, void* data, size_t bytes) {
        At<void*>(object, offset) = data;
        At<void*>(object, offset + 8) = (unsigned char*)data + bytes;
    };
    At<int>(type, 0x368) = PF_SHOP;
    for (int i = 0; i < 2; ++i)
    {
        route[i] = assignments[i];
        assignments[i][PF_A_VALID] = 1;
        At<void*>(assignments[i], PF_A_BUILDING) = shops[i];
        At<void*>(assignments[i], PF_A_STATION) = stations[i];
        stations[i][i * PF_D_UNLOAD + PF_D_ACTIVE] = 1;
        At<float>(shops[i], B_COMPLETION) = 1.0f;
        At<void*>(shops[i], 0x318) = type;
        vector(shops[i], PF_B_STORAGES, stores[i], PF_S_STRIDE);
        At<float>(stores[i], PF_S_CAPACITY) = 20.0f;
        vector(stores[i], 0, goods[i], PF_S_ENTRY_STRIDE);
        At<void*>(goods[i], 0) = food;
        At<float>(goods[i], 8) = i ? 0.0f : 10.0f;
    }
    wcscpy_s((wchar_t*)(shops[1] + 0x114), 128, L"Uptown shops");
    vector(office, PF_B_ASSIGNMENTS_BEGIN, route, sizeof(route));
    LaneDispatchContext tick = { g_now.loadState, 1, g_now.year, g_now.day - 4, 0.0, "Dossier", "E1" };
    Settle(tick.loadState, tick.folder, TODAY - 4);
    PanelFamiliesBeginDispatch(&tick);
    PanelFamiliesObserve(office, descriptor, PF_DISTRIBUTION, NULL);
    PanelFamiliesEndDispatch();
}

void ConsumerHistory()
{
    StatsRenderFactoryRef* plant = AddFactory("steel", "iron");
    plant->loadState = g_now.loadState;
    wcscpy_s((wchar_t*)((unsigned char*)plant->building + 0x114), 128, L"West mill");
    plant->liveWater = { plant->building, plant->loadState, plant->logicalId, plant->generation, 1984, 200, 12, 98 };
    StatsRenderResetHistory(plant->loadState);
    StatsRenderPublishFactories(g_factories, g_factoryCount);
    for (int i = 0; i < 2; ++i)
    {
        StatsRenderDailyFrame day = {};
        day.year = 1984; day.day = 198 + i;
        day.waterDays = 1; day.waterLowFlowPercent = i ? 100 : 5;
        day.qualityDays = i ? 0 : 1; day.waterQualityPercent = i ? -1 : 96;
        DashboardNoteFactoryDay(plant->loadState, plant->logicalId, plant->generation, "mill", &day);
    }
    DashboardSetWaterConsumers(FactoryCopyWaterConsumers, nullptr);
    Away(); PressChip(0);
    const bool selected = PressChip(1) && Count() == 1 && Shown(L"Water") && Shown(L"West mill") &&
        Shown(L"Low flow %") && Shown(L"Quality %") && !Shown(L"m3/d") && PressHit(Dash::HIT_ROW, 0);
    const float right = Dash::g_x + Dash::g_width - DB_PAD_X - 6 - 308;
    auto point = [&](float offset, const wchar_t* date, const wchar_t* values) {
        PointAt(right - offset, Dash::g_y + Dash::g_height - DB_PAD - 15); Frame();
        return Told(date) && Told(values) && !Told(L"m3/d");
    };
    const bool first = point(168, L"18. July 1984", L"5 % / 96 %");
    const bool dry = point(84, L"19. July 1984", L"100 % / -");
    const bool current = point(0, L"20. July 1984", L"12 % / 98 %");
    Check("factory_consumers_show_pulses_and_missing_quality", selected && first && dry && current);
    StatsRenderPublishFactories(NULL, 0);
}

void CjkWrap()
{
    // Three ideographs leave room for part, but not all, of the Latin word.
    const wchar_t* text = L"供水量Water水质，供水量";
    bool fits = true;
    for (int measured = 0; measured < 2; ++measured)
    {
        Measure(measured != 0);
        wchar_t panel[8][TT_LINE_CAP], dash[8][DB_TIP_WIDTH];
        float width;
        auto intact = [&](auto& lines, int count) {
            wchar_t all[64] = {};
            for (int i = 0; i < count; ++i) wcscat_s(all, 64, lines[i]);
            return count >= 3 && width <= 68 && !wcscmp(all, text) && !wcscmp(lines[0], L"供水量") &&
                   !wcsncmp(lines[1], L"Water", 5);
        };
        fits &= intact(panel, WrapTooltipMeasured(text, measured ? g_font[1] : NULL, 68, panel, 8, &width, 17));
        fits &= intact(dash, Dash::Wrap(text, 68, dash, 8, &width));
    }
    Check("cjk_wrap_preserves_embedded_words_in_both_tooltips", fits);
}

void Dossier()
{
    Empty(); g_now.loadState = LOAD + 96;
    CjkWrap();
    static unsigned char office[0x1400];
    g_standing[++g_placeCount] = office;
    EmptyShop(office);
    auto* alpha = Office("alpha", 0, 0.15, 3.6, 0.4, office);
    Set(alpha, OFFICE_LOAD, 1.8, 2);
    auto* bravo = Office("bravo", 0, 0, 1, 1);
    Set(bravo, OFFICE_LOAD, 0.3, 2);
    auto* stand = Stand("trash_pier", 1.25, 1.25, 0, 0);
    Set(stand, STAND_STORED, 11, 12);
    Live(3, g_now.loadState, "Dossier");
    static void* first; first = alpha->building;
    static unsigned char towns[2][0x110];
    At<void*>(first, 0x108) = towns[0];
    At<void*>(bravo->building, 0x108) = towns[1];
    wcscpy_s((wchar_t*)(towns[0] + 0x10), 128, L"Zulu");
    wcscpy_s((wchar_t*)(towns[1] + 0x10), 128, L"Alba");
    DashboardSetTownLookup(StatsBuildingTown);
    DashboardSetEmptyTargets(PanelFamilyCopyEmptyTargets);
    // Retain coverage for the optional metered provider, not used by the plugin.
    DashboardSetWaterConsumers([](FactoryWaterRow* out, int) {
        out[0] = { first, g_now.loadState, 1, 1, 1984, 199, 30, 88 }; return 1;
    }, [](const FactoryWaterRow*, DashboardWaterDay* out, int) {
        out[0] = { 1984, 198, 0, 4.5 }; out[1] = { 1984, 199, 1.25, 3.5 }; return 2;
    });
    OpenIt(); Turn(1);
    const bool town = Shown(L"Zulu") && Shown(L"Alba") && PressText(L"Town") && Place(L"Bravo") == 0 && PressText(L"Town") && Place(L"Alpha") == 0;
    const DrawnText* a = Find(L"Alpha");
    if (a) { PointAt(a->x + 1, a->y + 3); Frame(); }
    Check("town_orders_the_list_and_empty_targets_are_live", town && Told(L"Uptown shops - Food") && Told(L"Sources had stock") && !Told(L"15%"));
    Away(); PressText(L"Town");
    bool crimson = false, green = false, amber = false, accent = false;
    for (int i = 0; i < g_quadCount; ++i)
    {
        const auto& q = g_quads[i];
        if (q.color.r == 0.584f && q.height == 4) accent = true;
        if (q.height != 3) continue;
        green |= q.color.r == Dash::kGreen[0];
        amber |= q.color.r == Dash::kAmber[0];
        crimson |= q.color.r == Dash::kTitle[0];
    }
    Check("dossier_tones_and_fill_bars", accent && green && amber && crimson && Dash::kPaper[0] == 0.957f);
    Turn(3); PressChip(0);
    bool inverted = false;
    for (int i = 0; i < g_quadCount; ++i)
        if (g_quads[i].color.r == Dash::kTitle[0] && g_quads[i].height == 3 && g_quads[i].width > 100) inverted = true;
    PointAt(Dash::g_x + Dash::g_width - DB_PAD_X - 6, Dash::g_y + DB_PAD + DB_TITLE_H + DB_TABS_H + DB_FILTER_H + 15); Frame();
    Check("republic_trash_plot_has_exact_date_and_values", inverted && Told(L"19. July 1984") && Told(L"1.25 t/d / 1.25 t/d"));
    Away(); PressChip(1);
    const bool water = Count() == 1 && Shown(L"Flow (m3/d)") && Shown(L"3.5") && PressHit(Dash::HIT_ROW, 0);
    PointAt(Dash::g_x + Dash::g_width - DB_PAD_X - 6 - 308, Dash::g_y + Dash::g_height - DB_PAD - 15); Frame();
    Picture("water");
    Check("selected_water_plot_has_flow_and_demand", water && Told(L"19. July 1984") && Told(L"1.25 m3/d / 3.5 m3/d"));
    ConsumerHistory();
    Away(); PressChip(0);
    DashboardSetTownLookup(NULL); DashboardSetWaterConsumers(NULL);
    Turn(0);
    const bool warning = Count() == 1 && Shown(L"WARN");
    a = Find(L"Alpha");
    if (a) { PointAt(a->x + 1, a->y + 3); Frame(); }
    Check("alerts_show_the_empty_good_and_its_source_stock", Told(L"Uptown shops - Food") && Told(L"Sources had stock"));
    Away(); DashboardSetEmptyTargets(NULL);
    Turn(4);
    const char sample[] = "[keep]\r\n; no edits here\r\nother = leave me alone\r\n[dashboard]\r\nmax_rows=9\r\nclick_to_jump=1\r\n"
        "[localization]\r\nlanguage = en ; mine\r\n[more]\r\nunknown = 42\r\n";
    FILE* file = NULL;
    if (!fopen_s(&file, Dash::g_ini, "wb")) { fwrite(sample, 1, sizeof(sample) - 1, file); fclose(file); }
    for (int i = 0; i < 20; ++i) Dash::Adjust(Dash::WORKERS_STEP);
    const bool capped = Dash::g_edit.alerts.workerMissingWarnPct == 95;
    for (int i = 0; i < 20; ++i) Dash::Adjust(-Dash::WORKERS_STEP);
    const bool bounded = capped && Dash::g_edit.alerts.workerMissingWarnPct == 0;
    Dash::g_edit.alerts.workerMissingWarnPct = 25;
    Check("worker_stepper_is_bounded", bounded && PressHit(Dash::HIT_STEP, -Dash::WORKERS_STEP) &&
          Dash::g_edit.alerts.workerMissingWarnPct == 20 && PressHit(Dash::HIT_STEP, Dash::WORKERS_STEP) &&
          PressHit(Dash::HIT_STEP, Dash::WORKERS_STEP) && Dash::g_edit.alerts.workerMissingWarnPct == 30);
    const bool edited = PressHit(Dash::HIT_STEP, -Dash::FLOOR_STEP) && PressHit(Dash::HIT_STEP, Dash::FIRST_PAIR + 6) &&
        PressHit(Dash::HIT_STEP, Dash::JUMP_STEP) && PressHit(Dash::HIT_STEP, Dash::HIDE_STEP) && PressHit(Dash::HIT_STEP, Dash::LANG_STEP);
    const char initial = Dash::g_ini[0];
    Dash::g_ini[0] = 0; // force a rejected save before replacing the real fixture
    Check("failed_save_keeps_the_active_language", PressHit(Dash::HIT_SAVE) && Shown(L"Save failed") &&
          !strcmp(StatsLanguageCode(), "en"));
    Dash::g_ini[0] = initial;
    char temporary[MAX_PATH];
    sprintf_s(temporary, "%s.%lu.tmp", Dash::g_ini, GetCurrentProcessId());
    const bool denied = SetFileAttributesA(Dash::g_ini, FILE_ATTRIBUTE_READONLY) && PressHit(Dash::HIT_SAVE) &&
        Shown(L"Save failed") && GetFileAttributesA(temporary) == INVALID_FILE_ATTRIBUTES &&
        (GetFileAttributesA(Dash::g_ini) & FILE_ATTRIBUTE_READONLY);
    SetFileAttributesA(Dash::g_ini, FILE_ATTRIBUTE_NORMAL);
    Check("read_only_save_cleans_up", denied);
    const bool saved = !strcmp(StatsLanguageCode(), "en") && PressHit(Dash::HIT_SAVE) &&
        !strcmp(StatsLanguageCode(), "ru") && Shown(L"Сохранено");
    char data[4096] = {};
    if (!fopen_s(&file, Dash::g_ini, "rb")) { fread(data, 1, 4095, file); fclose(file); }
    bool crlf = true;
    for (int i = 0; data[i]; ++i) if (data[i] == '\n' && (!i || data[i - 1] != '\r')) crlf = false;
    Check("settings_save_is_surgical", edited && saved && crlf && !strncmp(data, sample, strlen("[keep]\r\n; no edits here\r\nother = leave me alone\r\n")) &&
          strstr(data, "[more]\r\nunknown = 42\r\n") && strstr(data, "max_rows=9") && strstr(data, "language = ru\r\n") && !strstr(data, "; mine") &&
          strstr(data, "worker_missing_warn_pct=30\r\n") && Dash::g_config.alerts.workerMissingWarnPct == 30 &&
          strstr(data, "factory_min_productivity_pct=75") && strstr(data, "click_to_jump=0") && strstr(data, "hide_under_construction=0"));
    Turn(0);
    Check("threshold_changes_take_effect_live", warning && Count() == 0 && !Dash::g_config.clickToJump && !Dash::g_config.hideConstruction);
    Turn(4);
    const bool restored = PressHit(Dash::HIT_RESET) && Shown(L"Defaults applied") && Dash::g_config.alerts.factoryMinProductivityPct == 80 &&
        Dash::g_config.alerts.workerMissingWarnPct == 25 && !strcmp(Dash::kLanguages[Dash::g_language], "en");
    Turn(0);
    Check("reset_restores_the_live_defaults", restored && Count() == 1 && Dash::g_config.clickToJump && Dash::g_config.hideConstruction);
    CloseIt();

    // The redirected writer must not truncate the INI on a late duplicate.
    Dash::IniEdit edit = { "dashboard", "click_to_jump", "1" };
    char* click = strstr(data, "click_to_jump=0");
    if (click) click[strlen("click_to_jump=")] = '1';
    const bool direct = click && Dash::SaveGrmlSettings(&edit, 1);
    const char duplicate[] = "[dashboard]\r\nclick_to_jump=0\r\n";
    if (!fopen_s(&file, Dash::g_ini, "ab")) { fputs(duplicate, file); fclose(file); }
    edit = { "dashboard", "click_to_jump", "0" };
    const bool rejected = !Dash::SaveGrmlSettings(&edit, 1);
    char after[4096] = {};
    if (!fopen_s(&file, Dash::g_ini, "rb")) { fread(after, 1, sizeof(after) - 1, file); fclose(file); }
    Check("grml_validates_before_rewrite", direct && rejected && !strncmp(after, data, strlen(data)) &&
          !strcmp(after + strlen(data), duplicate));
}

void Layouts()
{
    ParkedNames();
    LongFigures();
    DashboardSetTownLookup([](const void*, wchar_t* out, size_t n) { wcscpy_s(out, n, L"Alba"); return true; });
    DashboardSetDrillDown(StatsJobTicketLine); // which also takes its place in the list
    bool inside = true, fits = true, whole = true, boxes = true, rows = true, estimated = true, tickets = true, figures = true;
    int told = 0, long_ = 0;
    bool filters = true, centered = true, settings = true, parchment = true, title = true;
    for (int pass = 0; pass < 2; ++pass) // asking the font, and without it
    {
        Measure(pass == 0);
        for (const auto& screen : kScreens)
        {
            Screen(screen.width, screen.height, screen.dpi);
            CloseIt();
            OpenIt();
            const int maxRows = Dash::g_config.maxRows;
            Dash::g_config.maxRows = 40;
            Frame();
            title = TitleFits() && OnScreen("tall window") && InsideParchment("tall window") && title;
            Dash::g_config.maxRows = maxRows;
            Frame();
            for (int tab = 0; tab < 4; ++tab)
            {
                Turn(tab);
                char scene[64];
                sprintf_s(scene, "%s %dx%d at %g, tab %d%s", g_language, screen.width, screen.height, screen.dpi, tab, pass ? ", estimated" : "");
                filters = CheckFilters(tab, scene) && filters;
                if (!pass) centered = CenteredControls() && centered;
                // Every corner, and beyond it.
                for (int corner = 0; corner < 4; ++corner)
                {
                    PointAt(Dash::g_x + 40.0f * screen.dpi, Dash::g_y + 20.0f * screen.dpi);
                    Frame();
                    g_down[0] = true;
                    Frame();
                    PointAt(corner & 1 ? screen.width + 500.0f : -500.0f, corner & 2 ? screen.height + 500.0f : -500.0f);
                    Frame(2);
                    g_down[0] = false;
                    Frame();
                    Away();
                    Frame();
                    if (pass) estimated = OnScreen(scene) && estimated;
                    inside = OnScreen(scene) && inside;
                    parchment = InsideParchment(scene) && parchment;
                    title = TitleFits() && title;
                    fits = TextsFit(scene) && fits;
                    whole = NothingIsCut(scene) && whole;
                    // Every row that is there, and what it says.
                    int hits = 0;
                    float at[40];
                    for (int i = 0; i < Dash::g_hitCount; ++i)
                        if (Dash::g_hits[i].kind == Dash::HIT_ROW && hits < 40) at[hits++] = Dash::g_hits[i].y + Dash::g_hits[i].height * 0.5f;
                    if (hits < 4 && Count() >= 4) { rows = false; printf("  %s: %d rows\n", scene, hits); }
                    for (int i = 0; i < hits; ++i)
                    {
                        PointAt(Dash::g_x + Dash::g_width * (corner & 1 ? 0.9f : 0.1f), at[i]);
                        Frame();
                        bool tip = false;
                        for (int text = 0; text < g_textCount; ++text) tip = tip || g_texts[text].tooltip;
                        if (!tip) { printf("  %s: row %d says nothing\n", scene, i); boxes = false; }
                        boxes = OnScreen(scene) && TextsFit(scene) && boxes;
                        ++told;
                    }
                    Away();
                    Frame();
                }
                if (!pass && g_dump)
                {
                    PointAt(Dash::g_x + Dash::g_width * 0.4f, Dash::g_y + Dash::g_height * 0.55f);
                    Frame();
                    Picture(scene);
                    Away();
                    Frame();
                }
                if (pass) estimated = TextsFit(scene) && estimated;
            }
            Turn(DASHBOARD_TAB_SETTINGS);
            if (!pass) centered = CenteredControls() && centered;
            parchment = InsideParchment("settings") && parchment;
            settings = TextsFit("settings") && OnScreen("settings") && NothingIsCut("settings") && settings;
            // The tickets of both offices, their first page and their last, with the mouse on every one.
            for (int kind = 0; kind < 4; ++kind)
            {
                char scene[64];
                sprintf_s(scene, "%s %dx%d at %g, tickets %d%s", g_language, screen.width, screen.height, screen.dpi, kind, pass ? ", estimated" : "");
                DashboardOpenForBuilding(g_ticketsOf[kind & 1], DASHBOARD_TAB_LOGISTICS);
                Away();
                Frame();
                if (kind & 2) { Dash::g_page = 1000; Frame(); }
                bool good = Dash::g_detail == g_ticketsOf[kind & 1] && OnScreen(scene) && TextsFit(scene);
                float at[40];
                int lines = 0;
                for (int i = 1; i < g_textCount && lines < 40; ++i)
                    if (wcschr(g_texts[i].text, 0xB7))
                    {
                        at[lines++] = g_texts[i].y + 5.0f;
                        // Whole, in the narrowest window there is as well.
                        // The route immediately precedes its figures. Don't mistake the short
                        // Chinese column heading one line above it for a clipped route.
                        const DrawnText& route = g_texts[i - 1];
                        if (route.tooltip || (wcsstr(route.text, L"...") && route.width < 280 * screen.dpi) ||
                            g_texts[i].y - route.y > 23.5f * screen.dpi || wcsstr(g_texts[i].text, L"...") ||
                            i + 4 >= g_textCount || wcscmp(g_texts[i + 4].text, L"12.3")) { good = false; printf("  %s: %ls\n", scene, g_texts[i].text); }
                    }
                good = good && lines >= 4;
                if (!pass && kind < 2) Picture(scene);
                for (int i = 0; i < lines; ++i)
                {
                    PointAt(Dash::g_x + 30.0f * screen.dpi, at[i]);
                    Frame();
                    good = OnScreen(scene) && TextsFit(scene) && good;
                }
                if (!good) printf("  %s: %d tickets\n", scene, lines);
                tickets = tickets && good;
            }
            // A clipped route is reproduced in full, but not the figures to its right.
            for (int kind = 0; kind < 2; ++kind)
            {
                DashboardOpenForBuilding(g_ticketsOf[kind], DASHBOARD_TAB_LOGISTICS);
                Away(); Frame();
                for (int i = 1; i < g_textCount; ++i)
                {
                    if (!wcschr(g_texts[i].text, 0xB7) || !wcsstr(g_texts[i - 1].text, L"...")) continue;
                    wchar_t prefix[9];
                    wcsncpy_s(prefix, g_texts[i - 1].text, 8);
                    PointAt(g_texts[i - 1].x + 5, g_texts[i - 1].y + 5); Frame();
                    wchar_t tip[2048] = {};
                    for (int j = 0; j < g_textCount; ++j) if (g_texts[j].tooltip) wcscat_s(tip, 2048, g_texts[j].text);
                    if (!wcsstr(tip, prefix) || wcsstr(tip, L"...") || wcsstr(tip, L"1234.4") || wcsstr(tip, L"12.3")) figures = false;
                    ++long_;
                    break;
                }
            }
            g_manyTrips = 1;
        }
    }
    Measure(true);
    Check("every_tab_filters_by_type_or_severity", filters);
    DashboardSetTownLookup(NULL);
    Check("controls_are_centered_on_both_axes", centered);
    Check("settings_fit_at_every_scale", settings);
    Check("the_window_stays_on_the_screen", inside);
    Check("the_window_contents_stay_inside_the_parchment", parchment);
    Check("the_title_covers_the_native_strip", title);
    Check("every_text_has_its_own_place_in_the_window", fits);
    Check("figures_and_headings_are_never_cut", whole);
    Check("every_row_has_a_box_and_it_is_on_the_screen", boxes && told > 200);
    Check("a_small_screen_still_has_rows", rows);
    Check("without_the_font_the_window_still_fits", estimated);
    Check("the_longest_tickets_fit_every_screen", tickets);
    Check("clipped_routes_are_named_without_repeating_figures", figures && long_ >= 2);
    DashboardSetDrillDown(NULL);
    g_ticketsOf[0] = g_ticketsOf[1] = NULL;
    Screen(1920, 1080, 1.0f);
    CloseIt();
}

// Not a claim: what a list costs when every lane is full. For whoever reads the output.
void Cost()
{
    Empty();
    g_now.loadState = LOAD + 22;
    for (int i = 0; i < 80; ++i)
    {
        Office("office", 0.5, 0.5, 2.0, 1.0);
        Stand("stand", 1.0, 1.0, 0.5, 0.5);
        Shop("shop", 0.5, 20.0);
    }
    Live(7, g_now.loadState, "Cost");
    CloseIt();
    OpenIt();
    LARGE_INTEGER rate, from, to;
    QueryPerformanceFrequency(&rate);
    double most[2] = {};
    g_axisSlot = g_image + P_AXIS_FONT;
    g_axisSamples = g_hostQueries = 0;
    const LONG64 timed = g_statsPerf.renders;
    for (int i = 0; i < 40; ++i)
    {
        if (i & 1) g_time += 1500; // every other frame makes the list anew
        QueryPerformanceCounter(&from);
        Frame();
        QueryPerformanceCounter(&to);
        most[i & 1] += (double)(to.QuadPart - from.QuadPart) * 1000.0 / (double)rate.QuadPart / 20.0;
    }
    Check("axis_font_checked_once_per_frame", g_axisSamples == 40 && !g_drawSmallFont);
    Check("only_open_frames_timed_without_page_queries", g_statsPerf.renders == timed + 40 && !g_hostQueries);
    printf("COST %d alerts: a frame %.3f ms, one that makes the list %.3f ms\n", Count(), most[0], most[1]);
    CloseIt();
}

// Inspect actual quads after the last PrintAllTexts, not just whether a pointer was requested.
bool PointerAt(float x, float y, int barriers)
{
    if (g_barriers != barriers || g_textsAtBarrier != g_textCount || g_quadsAtBarrier >= g_quadCount) return false;
    const Quad& tip = g_quads[g_quadsAtBarrier];
    if (tip.x != floorf(x) || tip.y != floorf(y) || tip.color.r != 0.0f || tip.color.a != 1.0f) return false;
    for (int i = g_quadsAtBarrier; i < g_quadCount; ++i)
    {
        const C3DColor& c = g_quads[i].color;
        if (c.r == 1.0f && c.g == 1.0f && c.b == 1.0f && c.a == 1.0f) return true;
    }
    return false;
}

void Dragging()
{
    Crowd();
    CloseIt();
    OpenIt();
    const float x = Dash::g_x, y = Dash::g_y;
    const bool outside = g_barriers == 1;
    bool box = false;
    for (int i = 0; i < Dash::g_hitCount; ++i)
        if (Dash::g_hits[i].kind == Dash::HIT_ROW)
        {
            PointAt(Dash::g_hits[i].x + 10.5f, Dash::g_hits[i].y + 5.5f);
            Frame();
            box = PointerAt(g_mouseX, g_mouseY, 3);
            break;
        }
    PointAt(x + 100.0f, y + DB_PAD + 10.0f);
    Frame();
    Check("the_pointer_is_above_the_window_and_its_box", outside && box && PointerAt(g_mouseX, g_mouseY, 2));
    g_down[0] = true;
    Frame();
    PointAt(x + 160.0f, y + DB_PAD + 40.0f);
    Frame();
    const bool moved = Dash::g_x == x + 60.0f && Dash::g_y == y + 30.0f;
    g_down[0] = false;
    Frame();
    PointAt(x + 500.0f, y + 300.0f);
    Frame();
    const bool let = Dash::g_x == x + 60.0f && Dash::g_y == y + 30.0f;
    // Not by a row.
    g_down[0] = true; Frame(); PointAt(x + 600.0f, y + 350.0f); Frame(); g_down[0] = false; Frame();
    Check("the_title_drags_the_window", moved && let && Dash::g_x == x + 60.0f);
    CloseIt();
    OpenIt();
    Check("it_opens_where_it_was_left", Dash::g_x == x + 60.0f && Dash::g_y == y + 30.0f);
    CloseIt();
}

// --- to a building, and more about it ------------------------------------------------------------------
int Jobs(void* building, int line, wchar_t* out, size_t capacity, const DoJobTicket**)
{
    if (building != g_building) return -1;
    _snwprintf_s(out, capacity, _TRUNCATE, L"Job %d: steel to the mill", line + 1);
    return 40;
}

// What was drawn last is of a republic that is not there any more on the next frame.
void OfTheRepublicBefore()
{
    const auto aim = [] { // at the row of g_building, the button about to go down
        DashboardOpenForBuilding(g_building, DASHBOARD_TAB_LOGISTICS);
        Away();
        Fresh();
        const DrawnText* row = Find(L"Office 02");
        if (row) PointAt(row->x + 5.0f, row->y + 5.0f);
        Frame();
        g_cameraCalls = 0;
        g_down[0] = true;
        return row != NULL && Count() == 20 && Dash::g_focus == g_building;
    };
    const auto empty = [] { return !Count() && !Shown(L"Office 02") && !Dash::g_focus && !Dash::g_detail && DashboardIsOpen(); };
    const auto let = [] { g_down[0] = false; Frame(); };
    const long long load = g_now.loadState;

    bool nowhere = aim();
    Frame();
    nowhere = nowhere && g_cameraCalls == 3; // it is there: so this would go somewhere
    let();
    nowhere = aim() && nowhere;
    g_contextSettled = false;
    Frame();
    if (g_cameraCalls || !empty()) { nowhere = false; printf("  unsettled: %d calls, %d rows\n", g_cameraCalls, Count()); }
    let();
    g_contextSettled = true;
    Fresh();
    nowhere = nowhere && !g_cameraCalls && Count() == 20 && !Dash::g_focus; // nor when it comes back
    nowhere = aim() && nowhere;
    g_now.loadState = load + 2; // the same buildings at the same addresses, listed as before
    Frame();
    if (g_cameraCalls || !empty()) { nowhere = false; printf("  another: %d calls, %d rows\n", g_cameraCalls, Count()); }
    let();
    g_now.loadState = load;
    Fresh();
    Check("a_click_on_the_republic_before_goes_nowhere", nowhere && !g_cameraCalls);

    // The load comes while the list is made: the first look says settled, the second does not.
    bool gone = aim();
    g_down[0] = false;
    g_refusal = 2;
    Fresh();
    int rows = 0;
    for (int i = 0; i < Dash::g_hitCount; ++i) rows += Dash::g_hits[i].building != NULL;
    if (!empty() || rows || g_refusal) { gone = false; printf("  refused: stale_rows=%d, hits %d\n", Count(), rows); }
    gone = gone && Shown(L"Waiting for the republic to load.");
    Frame();
    gone = gone && Count() == 20;
    // While what is only being written leaves the list and its row where they are.
    gone = aim() && gone;
    g_down[0] = false;
    g_busyLane = true;
    Fresh();
    gone = gone && Count() == 20 && Shown(L"Office 02") && Dash::g_focus == g_building;
    g_busyLane = false;
    Fresh();
    Check("a_load_while_the_list_is_made_empties_it", gone);

    // The drill-down of this harness would go on telling.
    DashboardSetDrillDown(Jobs);
    bool closed = true;
    for (int how = 0; how < 3; ++how)
    {
        DashboardOpenForBuilding(g_building, DASHBOARD_TAB_LOGISTICS);
        Away();
        Fresh();
        closed = closed && Shown(L"Job 1: steel to the mill");
        if (how == 0) g_contextSettled = false;
        if (how == 1) g_now.loadState = load + 2;
        if (how == 2) g_refusal = 2;
        Fresh();
        if (!empty() || Shown(L"Job 1:")) { closed = false; printf("  jobs %d stay\n", how); }
        g_contextSettled = true;
        g_now.loadState = load;
        Fresh();
        closed = closed && !Shown(L"Job 1:") && Count() == 20;
    }
    DashboardSetDrillDown(NULL);
    Check("the_jobs_of_the_republic_before_are_closed", closed);

    // The last look, right before the camera.
    const auto jump = [](long long from) { g_cameraCalls = 0; Dash::JumpTo(g_building, from); return g_cameraCalls; };
    bool asks = jump(load) == 3 && !jump(load + 2) && !jump(0);
    g_contextSettled = false;
    asks = asks && !jump(load);
    g_contextSettled = true;
    Check("the_camera_asks_whose_building_it_is", asks);
    g_building[PF_B_DEMOLISHED] = 1; // and still in the list
    const bool marked = !jump(load);
    g_building[PF_B_DEMOLISHED] = 0;
    const float real = At<float>(g_building, 0x3A8);
    At<float>(g_building, 0x3A8) = NAN;
    const bool lost = !jump(load);
    At<float>(g_building, 0x3A8) = real;
    Check("nobody_goes_to_what_is_being_pulled_down", marked && lost && jump(load) == 3);
}

// The game goes on reading its devices when it does not draw the republic. `told`: its own flag says that the
// interface is off, from the first look on. In the menu nobody says so, and it is known one look later.
void OutOfSight()
{
    const auto look = [] { return Look(); };
    const auto aim = [] {
        DashboardOpenForBuilding(g_building, DASHBOARD_TAB_LOGISTICS);
        Away();
        Fresh();
        const DrawnText* row = Find(L"Office 02");
        if (row) PointAt(row->x + 5.0f, row->y + 5.0f);
        Frame();
        g_cameraCalls = 0;
        return row != NULL && Shown(L"Page 2/2");
    };
    unsigned char* const interface_ = g_image + DB_GAME + DB_G_INTERFACE;
    bool passes = true, never = true, quiet = true;
    for (int told = 0; told < 2; ++told)
    {
        passes = aim() && passes;
        *interface_ = !told;
        if (!told) g_time += GONE;
        g_down[0] = true;
        const int menu_press_game = look();
        g_down[0] = false;
        for (int i = 0; i < 6; ++i) look();
        g_wheelTurn = 120.0f; g_keys[ESCAPE] = g_keys[F8] = true;
        look();
        const bool others = *(float*)(Input() + 0x330) == 120.0f && Input()[0x100 + ESCAPE] && Input()[0x100 + F8];
        g_wheelTurn = 0.0f; g_keys[ESCAPE] = g_keys[F8] = false;
        look();
        *interface_ = 1;
        Frame();
        const int calls_after_resume = g_cameraCalls;
        Frame(3);
        if (menu_press_game != 1 || calls_after_resume != 0 || !others)
        {
            passes = false;
            printf("  told %d: menu_press_game=%d calls_after_resume=%d others=%d\n", told, menu_press_game, calls_after_resume, others);
        }
        passes = passes && !g_cameraCalls && DashboardIsOpen() && Shown(L"Page 2/2");

        // Taken while the window was there, on the last look before it went. Nothing comes of it, now or later,
        // and the game does not hear of that button before it has been let go.
        never = aim() && never;
        g_down[0] = true; g_wheelTurn = 120.0f; g_keys[ESCAPE] = true;
        quiet = !look() && !Input()[0x300] && !Input()[0x100 + ESCAPE] && quiet;
        g_wheelTurn = 0.0f;
        *interface_ = !told;
        if (!told) g_time += GONE;
        for (int i = 0; i < 6; ++i) quiet = !look() && !Input()[0x300] && !Input()[0x100 + ESCAPE] && quiet;
        g_down[0] = g_keys[ESCAPE] = false;
        quiet = !look() && quiet;
        g_down[0] = g_keys[ESCAPE] = true;
        quiet = look() && Input()[0x300] && Input()[0x100 + ESCAPE] && quiet; // a new one
        g_down[0] = g_keys[ESCAPE] = false;
        look();
        *interface_ = 1;
        Frame(3);
        if (g_cameraCalls || !DashboardIsOpen() || !Shown(L"Page 2/2")) { never = false; printf("  told %d: %d calls later\n", told, g_cameraCalls); }

        // A window held by its title is let go of as well.
        aim();
        const float x = Dash::g_x, y = Dash::g_y;
        PointAt(x + 100.0f, y + DB_PAD + 10.0f);
        Frame();
        g_down[0] = true;
        Frame();
        *interface_ = !told;
        if (!told) g_time += GONE;
        look(); look();
        *interface_ = 1;
        PointAt(x + 160.0f, y + DB_PAD + 40.0f);
        Frame(2);
        never = never && Dash::g_x == x && Dash::g_y == y;
        g_down[0] = false;
        Frame();
    }
    Check("a_press_out_of_sight_is_the_games", passes);
    Check("nothing_pressed_before_happens_when_it_comes_back", never);
    Check("a_button_taken_in_sight_stays_quiet_out_of_it", quiet);

    // The game reads its devices twice before it draws (0x11D8B0 and 0x11D96C), and what it has not found by the
    // first time it finds by the second. Neither look is one at a window that is gone.
    const auto twice = [&](int which, auto press, auto release) {
        g_time += 16;
        if (which) look();
        press();
        look();
        const bool game = Input()[0x301] || Input()[0x100 + F8] || Input()[0x100 + ESCAPE] || *(float*)(Input() + 0x330) != 0.0f;
        if (!which) look();
        g_wheelTurn = 0.0f;
        Draw();
        release();
        look(); look();
        Draw();
        return !game;
    };
    const auto click = [&](int which) { return twice(which, [] { g_down[0] = true; }, [] { g_down[0] = false; }); };
    const auto key = [&](int which, int code) { return twice(which, [=] { g_keys[code] = true; }, [=] { g_keys[code] = false; }); };
    bool opens = true, clicks = true, drags = true, gone = true;
    CloseIt();
    for (int which = 0; which < 2; ++which)
    {
        opens = key(which, F8) && DashboardIsOpen() && g_textCount && opens;
        opens = key(which, F8) && !DashboardIsOpen() && opens;
        opens = key(which, F8) && key(which, ESCAPE) && !DashboardIsOpen() && opens;
        const bool there = aim();
        const bool taken = click(which);
        if (!there || !taken || g_cameraCalls != 3) { clicks = false; printf("  look %d: there %d taken %d, %d calls\n", which, there, taken, g_cameraCalls); }
        clicks = twice(which, [] { g_wheelTurn = 120.0f; }, [] {}) && Shown(L"Page 1/2") && clicks;

        const float x = Dash::g_x, y = Dash::g_y;
        PointAt(x + 100.0f, y + DB_PAD + 10.0f);
        g_time += 16;
        if (which) look();
        g_down[0] = true;
        look(); look();
        Draw();
        PointAt(x + 130.0f, y + DB_PAD + 30.0f);
        g_time += 16;
        look(); look(); look();
        Draw();
        drags = Dash::g_x == x + 30.0f && Dash::g_y == y + 20.0f && drags;
        g_down[0] = false;
        look();
        Draw();

        // A click for a frame that comes too late, whether or not anybody has looked in between.
        gone = aim() && gone;
        g_down[0] = true;
        look();
        g_down[0] = false;
        if (which) look();
        g_time += GONE;
        if (which) look();
        Draw();
        Frame(3);
        gone = !g_cameraCalls && gone;
        aim();
        g_keys[F8] = true;
        look();
        g_keys[F8] = false;
        g_time += GONE;
        Draw();
        Frame(3);
        gone = DashboardIsOpen() && gone;
        CloseIt();
    }
    Check("the_key_works_however_often_the_devices_are_read", opens);
    Check("clicks_work_however_often_the_devices_are_read", clicks);
    Check("the_title_drags_however_often_the_devices_are_read", drags);
    Check("what_was_pressed_too_long_ago_is_dropped", gone);
}

wchar_t* LocalizedOffice(void*, int id)
{
    static wchar_t label[] = L"District office";
    return id == 6001 ? label : NULL;
}

// The histories still say these buildings are working, even after their live objects say otherwise.
void LiveBuildings()
{
    Empty();
    g_now.loadState = LOAD + 36;
    static unsigned char definition[0x400];
    strcpy_s((char*)definition, 64, "muddy_construction");
    At<int>(definition, T_BUILDING_NAME) = 6001;
    At<void*>(g_image, 0xA30AF0) = definition;
    At<void*>(g_image, 0xA30AF8) = definition + sizeof(definition);
    StatsRenderSetDefinitions(0xA30AF0, sizeof(definition), 0);
    StatsLocalizationInit(&g_plugin, g_image, LocalizedOffice);
    Office("muddy_construction", 2.0, 0.0, 1.0, 1.0, g_building);
    Actor* stand = Stand("stand", 2.0, 2.0, 1.0, 1.0);
    StationRecentBuilding* station = AddStation("bus_stop", 50.0, 50.0);
    HeatRenderBuilding* heat = AddHeat("heating_plant", 1.0, 4.0);
    StatsRenderFactoryRef* mill = AddFactory("steel", "iron");
    WaterRenderBuilding* water = &g_water[g_waterCount++];
    MineRenderBuilding* mine = &g_mines[g_mineCount++];
    memset(water, 0, sizeof(*water));
    memset(mine, 0, sizeof(*mine));
    water->building = Place();
    mine->building = Place();
    station->loadState = heat->loadState = mill->loadState = water->loadState = mine->loadState = g_now.loadState;
    FactoryWeek(mill, "steel_mill", 7, NO_INPUT);
    StatsRenderPublishFactories(g_factories, g_factoryCount);
    Live(5, g_now.loadState, "LiveBuildings");
    void* buildings[] = { g_building, stand->building, station->building, heat->building, mill->building, water->building, mine->building };
    const wchar_t* names[] = { L" \t\x041B\x0435\x0441 7\n ", L"West bins", L"West stop", L"West heat", L"West mill", L"West water", L"West pit" };
    for (int i = 0; i < 7; ++i) wcscpy_s((wchar_t*)((unsigned char*)buildings[i] + 0x114), 128, names[i]);
    OpenIt();
    Turn(DASHBOARD_TAB_ALERTS);
    bool named = Place(L"\x041B\x0435\x0441 7") >= 0 && Place(L"West bins") >= 0 && Place(L"West mill") >= 0;
    Turn(DASHBOARD_TAB_PRODUCTION);
    named = named && Count() == 4 && Place(L"West heat") >= 0 && Place(L"West mill") >= 0 && Place(L"West water") >= 0 && Place(L"West pit") >= 0;
    Turn(DASHBOARD_TAB_CIVIC);
    named = named && Count() == 1 && Place(L"West bins") >= 0 && PressChip(4) && Count() == 1 && Place(L"West stop") >= 0;
    PressChip(0);
    Turn(DASHBOARD_TAB_LOGISTICS);
    const Dash::Table* table = &Dash::g_tables[Dash::g_shown];
    Check("the_players_title_is_used_by_every_source", named && Count() == 1 && !wcscmp(table->rows[0].name, L"\x041B\x0435\x0441 7") &&
          wcsstr(table->rows[0].detail, L"\x041B\x0435\x0441 7") && !Shown(L"District office"));
    wchar_t* title = (wchar_t*)(g_building + 0x114);
    wcscpy_s(title, 128, L"Building 123");
    Fresh();
    bool fallback = Place(L"District office") >= 0 && Place(L"Building 123") < 0;
    wmemset(title, L'X', 128); // no terminator in the field
    Fresh();
    fallback = fallback && Place(L"District office") >= 0;
    title[0] = 0xD800; title[1] = 0; // interrupted surrogate pair
    Fresh();
    fallback = fallback && Place(L"District office") >= 0;
    title[0] = 0;
    Fresh();
    wchar_t faulted[56] = {}, initial[56] = {}, workshop[56] = {};
    At<void*>(mill->building, B_TYPEDESC) = definition;
    At<wchar_t>(mill->building, 0x114) = 0;
    Dash::Name(mill->building, NULL, "F0001", initial, "steel");
    Dash::Name(g_building, "1234/local_factory", "F0002", workshop);
    void* unreadable = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS);
    Dash::Name(unreadable, "muddy_construction", "D0001", faulted);
    if (unreadable) VirtualFree(unreadable, 0, MEM_RELEASE);
    Check("no_player_title_uses_the_localized_definition", fallback && Place(L"District office") >= 0 &&
          wcsstr(faulted, L"District office") && wcsstr(initial, L"District office") &&
          !wcscmp(workshop, L"Local Factory (F0002)") && DashboardState() == 1);
    StatsRenderSetDefinitions(0, 0, 0);
    StatsLocalizationInit(&g_plugin, g_image, NULL);

    g_standing[0] = NULL; // still readable, but no longer in the republic
    Fresh();
    const bool removed = Count() == 0;
    g_standing[0] = g_building;
    g_building[PF_B_DEMOLISHED] = 1;
    Fresh();
    const bool demolished = Count() == 0;
    g_building[PF_B_DEMOLISHED] = 0;
    Fresh();
    Check("the_dashboard_skips_unlisted_and_demolished_buildings", removed && demolished && Count() == 1);

    for (void* building : buildings) At<float>(building, B_COMPLETION) = 0.99999f;
    bool hidden = true;
    for (int tab = 0; tab < DASHBOARD_TABS; ++tab)
    {
        Turn(tab);
        const Dash::Table& shown = Dash::g_tables[Dash::g_shown];
        if (shown.tab != tab || shown.count || shown.stands || shown.generated || shown.collected || shown.overflowing) hidden = false;
    }
    Turn(DASHBOARD_TAB_PRODUCTION);
    const bool totals = PressChip(Dash::kFilterCount[DASHBOARD_TAB_PRODUCTION] - 1);
    hidden = hidden && totals && Dash::Totals() && !Count();
    PressChip(0);
    DashboardSetDrillDown(Jobs);
    DashboardOpenForBuilding(g_building, DASHBOARD_TAB_LOGISTICS);
    Fresh();
    Check("construction_sites_never_appear_in_rows_totals_or_jobs", hidden && !Count() && !Dash::g_detail && !Shown(L"Job 1:"));
    DashboardSetDrillDown(NULL);
    At<float>(g_building, B_COMPLETION) = 1.0f;
    CloseIt();
}

// Use the sorted ticket snapshot and a live building outside the office's assignments.
void TicketJumps()
{
    static char shop[LANE_DEFINITION_CAPACITY] = "shop_small", other[LANE_DEFINITION_CAPACITY] = "mill";
    void* destination = Place();
    At<void*>(destination, 0x318) = shop;
    At<float>(destination, 0x3A0) = 600.25f;
    At<float>(destination, 0x3A8) = -300.0f;
    g_ticketsOf[0] = g_building;
    DashboardSetDrillDown(StatsJobTicketLine);
    Away(); Fresh();
    PressText(L"Jobs");
    Away(); Frame();
    const bool hint = Shown(StatsText(STATS_TEXT_DASH_JUMP_HINT));
    g_cameraCalls = 0;
    // Second row: the first is a different shop with the same definition.
    PressText(L"9899 trips");
    Check("jobs_go_to_the_displayed_destination", g_cameraCalls == 3 && fabsf(g_moved[0] - 600.25f) < 0.01f &&
          fabsf(g_moved[2] + 300.0f + g_moved[1] * 4.0f / 3.0f) < 0.01f && Dash::g_detail == g_building);
    g_cameraCalls = 0;
    PressText(L"9999 trips"); // other coordinates
    At<void*>(destination, 0x318) = other;
    PressText(L"9899 trips"); // replacement on the same plot
    At<void*>(destination, 0x318) = shop;
    At<unsigned char>(destination, PF_B_DEMOLISHED) = 1;
    PressText(L"9899 trips");
    At<unsigned char>(destination, PF_B_DEMOLISHED) = 0;
    At<void**>(g_image, DB_GAME + 0x11BC0) = g_standing + g_placeCount;
    PressText(L"9899 trips"); // still readable, no longer listed
    ListPlaces();
    Check("jobs_ignore_missing_or_demolished_destinations", !g_cameraCalls && DashboardState() == 1);
    Dash::g_config.clickToJump = 0;
    PressText(L"9899 trips");
    Check("jobs_respect_the_jump_switch", hint && !g_cameraCalls && !Shown(StatsText(STATS_TEXT_DASH_JUMP_HINT)));
    Dash::g_config.clickToJump = 1;
    Dash::g_cameraKnown = false;
    PressText(L"9899 trips");
    Check("jobs_require_the_known_camera", !g_cameraCalls && !Shown(StatsText(STATS_TEXT_DASH_JUMP_HINT)));
    Dash::g_cameraKnown = true;
    PressText(L"< Back");
    Away(); Frame();
    Check("back_returns_to_the_office_page", !Dash::g_detail && Dash::g_focus == g_building && Shown(L"Office 02") && Shown(L"Page 2/2"));
    PressText(L"Jobs");
    Away(); Frame();
    const DrawnText* line = Find(L"9899 trips");
    if (line) PointAt(line->x + 1, line->y + 1);
    g_cameraCalls = 0;
    ++g_now.loadState;
    g_down[0] = true; Frame(); g_down[0] = false; Frame();
    Check("a_jobs_click_cannot_cross_a_load", line && !g_cameraCalls && !Dash::g_detail);
    --g_now.loadState;
    DashboardSetDrillDown(NULL);
    g_ticketsOf[0] = NULL;
    Away(); Fresh();
}

void Buildings()
{
    Empty();
    g_now.loadState = LOAD + 16;
    for (int i = 0; i < 20; ++i)
    {
        char name[32];
        sprintf_s(name, "office_%02d", i);
        Office(name, 0.1 + i * 0.1, 0.0, 2.0, 1.0, i == 2 ? g_building : NULL);
    }
    Live(3, g_now.loadState, "Jobs");
    CloseIt();
    DashboardOpenForBuilding(g_building, DASHBOARD_TAB_LOGISTICS);
    Fresh();
    Check("it_opens_with_the_row_of_a_building_in_sight", DashboardIsOpen() && Dash::g_tab == 1 && Shown(L"Page 2/2") && Shown(L"Office 02"));

    // The camera: 500 up, looking 45 degrees down along +x. The building is at 1000, 20, -300.
    static void* standing[3];
    standing[0] = Place(); standing[1] = g_building; standing[2] = Place();
    At<void**>(g_image, DB_GAME + 0x11BB8) = standing;
    At<void**>(g_image, DB_GAME + 0x11BC0) = standing + 3;
    const float target[3] = { 1000.0f, 20.0f, -300.0f }, from[3] = { 0.0f, 320.0f, 0.0f }, slope = 0.70710678f, front[3] = { slope, -slope, 0.0f };
    memcpy(g_building + 0x3A0, target, 12);
    memcpy(g_image + DB_CAMERA + 0x80, from, 12);
    memcpy(g_image + DB_CAMERA + 0xB0, front, 12);
    g_cameraCalls = 0;
    PressText(L"Office 02");
    const bool moved = g_cameraCalls == 3 && fabsf(g_moved[0] - 700.0f) < 0.01f && fabsf(g_moved[1] - 320.0f) < 0.01f && fabsf(g_moved[2] + 300.0f) < 0.01f &&
                       fabsf(g_looked[0] - g_moved[0] - slope) < 0.001f && fabsf(g_looked[1] - g_moved[1] + slope) < 0.001f;
    if (!moved) printf("  %d calls, to %g %g %g\n", g_cameraCalls, g_moved[0], g_moved[1], g_moved[2]);
    Check("a_click_on_a_row_goes_to_the_building", moved && DashboardIsOpen());
    const float flat[3] = { 0.0f, 0.0f, 1.0f }; // along the ground
    memcpy(g_image + DB_CAMERA + 0xB0, flat, 12);
    g_cameraCalls = 0;
    PressText(L"Office 02");
    Check("it_looks_down_on_a_building", g_cameraCalls == 3 && g_moved[1] > 60.0f && g_moved[2] < -300.0f && g_looked[1] < g_moved[1]);
    g_cameraCalls = 0;
    PressText(L"Office 03"); // on no list any more
    standing[1] = standing[0];
    PressText(L"Office 02");
    Check("what_was_pulled_down_is_not_looked_into", g_cameraCalls == 0 && DashboardState() == 1);
    standing[1] = g_building;
    ListPlaces();
    Dash::g_config.clickToJump = 0;
    PressText(L"Office 02");
    Check("the_jump_can_be_switched_off", g_cameraCalls == 0);
    Dash::g_config.clickToJump = 1;
    TicketJumps();
    OfTheRepublicBefore();
    OutOfSight();
    CloseIt();
    OpenIt();
    DashboardOpenForBuilding(g_building, DASHBOARD_TAB_LOGISTICS);

    // The jobs of an office.
    DashboardSetDrillDown(Jobs);
    Away();
    Fresh();
    const bool button = Shown(L"Jobs");
    PressText(L"Jobs");
    Away(); Frame();
    const bool detail = Shown(L"Job 1: steel to the mill") && Shown(L"Office 02") && Shown(L"Page 1/4") && !Shown(L"Office 03");
    PressText(L"Next >");
    Away(); Frame();
    const bool next = Shown(L"Job 13: steel to the mill") && !Shown(L"Job 12:");
    PressText(L"< Back");
    Away(); Frame();
    Check("a_row_leads_to_its_jobs_and_back", button && detail && next && Shown(L"Office 02") && Shown(L"Office 03"));
    CloseIt();
    DashboardOpenForBuilding(g_building, DASHBOARD_TAB_LOGISTICS);
    Fresh();
    const bool direct = Shown(L"Job 1: steel to the mill");
    Tap(ESCAPE);
    Check("a_panel_can_open_the_jobs_of_its_building", direct && DashboardIsOpen() && Shown(L"Office 02") && !Shown(L"Job 1:"));
    CloseIt();
    DashboardOpenForBuilding(standing[0], DASHBOARD_TAB_LOGISTICS);
    Fresh();
    Check("a_building_without_jobs_shows_the_list", DashboardIsOpen() && Shown(L"Page 1/2") && Shown(L"Office 19"));
    DashboardSetDrillDown(NULL);
    CloseIt();
}

void ProductionTotals()
{
    Empty();
    g_now.loadState = LOAD + 45;
    StatsRenderFactoryRef* first = AddFactory("steel", "iron");
    StatsRenderFactoryRef* second = AddFactory("steel", "iron");
    first->loadState = second->loadState = g_now.loadState;
    second->outputCount = 2;
    second->outputs[1].unitKind = STATS_UNIT_MASS;
    strcpy_s(second->outputs[1].name, "gravel");
    for (int age = 34; age > 0; --age) FactoryDay(first, TODAY - age, FINE, "east_mill", 2.0f);
    const int ages[] = { 31, 8, 1 };
    for (int age : ages)
    {
        StatsRenderDailyFrame day = {};
        day.year = (int)((TODAY - age) / 365); day.day = (int)((TODAY - age) % 365);
        day.outputCount = 2;
        day.outputs[0] = { 0, 0, 50.0f };
        day.outputs[1] = { 1, 0, 4.0f };
        day.acceptedOutputCount = 1;
        day.acceptedOutputs[0] = { 0, 0, 3.0f }; // measured, not the recipe's 50 t
        DashboardNoteFactoryDay(second->loadState, second->logicalId, 0, "west_mill", &day);
    }
    StatsRenderPublishFactories(g_factories, g_factoryCount);
    HeatRenderBuilding* heater = AddHeat("heat_plant", 100.0, 1.0);
    heater->loadState = g_now.loadState;
    for (int i = 0; i < 10; ++i) heater->days[i].workdays = 0.25;
    heater->days[9].partial = 1;
    WaterRenderBuilding& water = g_water[g_waterCount++];
    memset(&water, 0, sizeof(water));
    water.building = Place(); water.loadState = g_now.loadState; water.dayCount = 1;
    strcpy_s(water.definition, "water_plant");
    water.days[0] = { g_now.year, g_now.day - 1, 0, 128.0, 0, 0, 0, 1, 0, 0, 0.5 };
    MineRenderBuilding& mine = g_mines[g_mineCount++];
    memset(&mine, 0, sizeof(mine));
    mine.building = Place(); mine.loadState = g_now.loadState; mine.dayCount = 1; mine.unitKind = STATS_UNIT_MASS;
    strcpy_s(mine.definition, "coal_mine"); strcpy_s(mine.resource, "coal");
    mine.days[0].year = g_now.year; mine.days[0].day = g_now.day - 1;
    mine.days[0].extractedValid = 1; mine.days[0].extracted = 18.0;
    PowerPlant("power_plant", 100.0, 1.0);
    Actor* farm = Add(PANEL_FAMILY_FARMS, PF_FARM, "farm");
    Settle(g_now.loadState, "Totals", TODAY - 33);
    for (int age = 33; age >= 0; --age)
    {
        Set(farm, FARM_STORE, 100.0 - age * 2.0, 150.0);
        Set(farm, FARM_IN_FIELDS, (double)age);
        LaneTick(TODAY - age, 0.5, 0, g_now.loadState, true, "Totals");
    }
    OpenIt(); Turn(2);
    const DrawnText* east = Find(L"East Mill");
    if (east) { PointAt(east->x + 3, east->y + 4); Frame(); }
    Check("a_producer_shows_three_periods", east && Shown(L"2.0 t / 14.0 t / 60.0 t") && !Told(L"2.0 t / 14.0 t / 60.0 t"));
    const bool totals = PressChip(6);
    const DrawnText* steel = Find(L"Steel");
    if (steel) { PointAt(steel->x + 3, steel->y + 4); Frame(); }
    Check("republic_totals_use_closed_calendar_days", totals && Count() == 7 && Cell(L"Steel", 0, L"2") &&
          Cell(L"Steel", 1, L"5.0 t") && Cell(L"Steel", 2, L"17.0 t") && Cell(L"Steel", 3, L"66.0 t") &&
          Cell(L"Gravel", 3, L"8.0 t") && Told(L"East Mill") && Told(L"West Mill"));
    Check("utilities_use_measured_workdays", Cell(L"Electricity", 3, L"7200 MWh") && Cell(L"Heat", 1, L"-") &&
          Cell(L"Heat", 2, L"60.0 GJ") && Cell(L"Water", 1, L"64.0 m\x00B3"));
    Check("crops_are_gains_not_stocks", Cell(L"Crops", 3, L"30.0 t") && Cell(L"Coal", 1, L"18.0 t"));
    PressChip(0);
    CloseIt();
}

void FactoryCache()
{
    Empty();
    g_now.loadState = LOAD + 18;
    StatsRenderFactoryRef* mill = AddFactory("steel", "iron");
    mill->loadState = g_now.loadState;
    for (int i = -20; i < 20; ++i) FactoryDay(mill, TODAY - 20 + i, FINE, "steel_mill", (float)(i < 0 ? 1 : i)); // the last seven: 13 to 19
    FactoryDay(mill, TODAY - 3, FINE, "steel_mill", 1000.0f);                                    // told twice
    StatsRenderFactoryRef* old = AddFactory("bricks", "coal");
    old->loadState = g_now.loadState;
    for (int i = 0; i < 7; ++i) FactoryDay(old, TODAY - 40 + i, NO_INPUT, "brick_factory");      // standing still since
    StatsRenderFactoryRef* rebuilt = AddFactory("meat", "livestock");
    rebuilt->loadState = g_now.loadState;
    FactoryWeek(rebuilt, "meat_factory", 7, NO_INPUT);
    rebuilt->generation = 1; // another recipe since; those days are not of it
    for (int i = 3; i < 72; ++i) // more than the render cache keeps days of
    {
        char name[32];
        sprintf_s(name, "mill_%02d", i);
        StatsRenderFactoryRef* other = AddFactory("coal", "iron");
        other->loadState = g_now.loadState;
        FactoryWeek(other, name, 7, NO_INPUT);
    }
    StatsRenderPublishFactories(g_factories, g_factoryCount);
    Live(1, g_now.loadState, "Mills");
    OpenIt();
    Turn(2);
    Check("a_factory_keeps_its_last_week", Cell(L"Steel Mill", 1, L"Steel 16.0 t") && Count() == 72);
    Check("days_long_past_are_not_recent", Cell(L"F0002", 1, L"-") && Cell(L"F0002", 3, L"-"));
    Check("days_before_a_rebuild_are_not_of_the_factory", Cell(L"F0003", 1, L"-") && Cell(L"F0003", 3, L"-"));
    Check("every_factory_has_its_days", Cell(L"Mill 03", 3, L"Inputs 7/7 d") && Cell(L"Mill 71", 3, L"Inputs 7/7 d"));
    PressText(L"Output");
    PressText(L"Next >");
    const bool next = Dash::g_page == 1;
    Check("chips_keep_sort_but_reset_page", next && PressChip(1) && Dash::g_sortColumn[2] == 2 &&
          !Dash::g_sortUp[2] && Count() == 72 && Place(L"Steel Mill") == 0);
    PressChip(0);
    PressText(L"Output"); PressText(L"Output");
    CloseIt();
}

// --- what goes wrong ---------------------------------------------------------------------------------------
bool PanelsStillDraw() // the panel of an office, through the hook that ends every window
{
    static unsigned char game[0x20];
    Begin();
    OpenWindow(PF_DISTRIBUTION);
    At<float>(g_building, B_COMPLETION) = 1.0f;
    InterlockedExchange(&g_universalHook, 1);
    g_textCount = 0;
    g_barriers = 0;
    DrawUniversalPanel(game, g_window);
    return g_textCount >= 3 && Shown(L"Distribution history") && Shown(L"1.0 of 8 vehicles stuck parked with cargo");
}

void Again() // as after a restart of the game
{
    memcpy(g_image + DB_FRAME_CHECK, Dash::kFrameEnd, sizeof(Dash::kFrameEnd));
    At<void*>(g_image, DB_REFRESH_IAT) = (void*)FakeRefresh;
    g_logCount = 0;
    Configure();
    DashboardInstall();
    Frame();
}

void RenderReadFaults()
{
    void* gone = VirtualAlloc(NULL, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
    if (!gone) { Check("render_fault_page", false); return; }
    void*& axis = At<void*>(g_image, P_AXIS_FONT);
    void* savedAxis = axis;
    axis = gone;
    const bool fallback = AxisFontOr(g_font[0]) == g_font[0];
    axis = savedAxis;
    void*& texture = At<void*>(g_image, P_WHITE_TEXTURE);
    void* savedTexture = texture;
    texture = gone;
    const bool skipped = !GraphGlobalsReady();
    texture = savedTexture;
    Check("lost_render_resources_recover", fallback && skipped && GraphGlobalsReady() && AxisFontOr(g_font[0]) == savedAxis);

    void**& begin = At<void**>(g_image + DB_GAME, g_wanted.buildingsBeginOffset);
    void**& end = At<void**>(g_image + DB_GAME, g_wanted.buildingsEndOffset);
    void** oldBegin = begin;
    void** oldEnd = end;
    begin = (void**)gone;
    end = begin + 1;
    Dash::IndexBuildings();
    Dash::Destination destination = {};
    Check("lost_building_vector_is_not_indexed", !Dash::g_indexed && !Dash::FindDestination(destination));
    begin = &gone;
    end = begin + 1;
    Dash::IndexBuildings();
    g_cameraCalls = g_hostQueries = 0;
    Dash::JumpTo(gone, g_now.loadState);
    Check("disappearing_target_cancels_jump", !g_cameraCalls && !g_hostQueries);
    Check("disappearing_rows_and_clicks_are_skipped", Dash::Listed(gone) && !Dash::Eligible(gone) &&
          !Dash::FindDestination(destination));
    begin = oldBegin;
    end = oldEnd;
    Dash::IndexBuildings();

    const int faults = g_faults;
    const LONG64 timed = g_statsPerf.renders;
    g_hostQueries = 0;
    InterlockedExchange(&g_universalHook, 1);
    OpenWindow(PF_DISTRIBUTION);
    At<int>(g_window, W_WINDOW_KIND) = 1;
    At<void*>(g_window, W_BUILDING) = gone;
    DrawUniversalPanel(&g_gameObject, g_window);
    Check("unrelated_windows_skip_subject_and_timing", g_faults == faults && g_statsPerf.renders == timed);
    At<int>(g_window, W_WINDOW_KIND) = 0;
    DrawUniversalPanel(&g_gameObject, g_window);
    Check("wild_panel_reads_stay_guarded", g_faults == faults && StatsRenderUniversalHookState() == 1 &&
          g_statsPerf.renders == timed && !g_hostQueries);
    StatsRenderNoteWindowSubject("window", gone);
    Check("subject_trace_fault_is_diagnostic_only", g_faults == faults + 1 && StatsRenderUniversalHookState() == 1);
    VirtualFree(gone, 0, MEM_RELEASE);
}

void Faults()
{
    Empty();
    g_now.loadState = LOAD + 20;
    Office("office_of_the_panel", 1.0, 0.0, 2.0, 1.0, g_building);
    Live(3, g_now.loadState, "Faults");
    const auto pressed = []() { PointAt(960.0f, 500.0f); Frame(); g_down[0] = true; Frame(); const bool seen = g_seen.pressed; g_down[0] = false; Frame(); return seen; };
    bool down = true, panels = true, clicks = true, key = true;
    for (int kind = 0; kind < 3; ++kind)
    {
        Again();
        OpenIt();
        const bool open = DashboardIsOpen() && Shown(L"Office Of The Panel");
        const int faults = g_faults;
        if (kind == 0) g_contextFaults = true;           // while the list is made
        else if (kind == 1) g_trap = L"Building";        // while it is drawn
        else g_mouseFaults = true;                       // while the mouse is looked at
        g_time += kind == 2 ? 16 : 600; // the mouse is only looked at while the window is in sight
        Frame();
        g_contextFaults = g_mouseFaults = false;
        g_trap = NULL;
        down = down && open && g_faults == faults + 1 && DashboardState() == -1 && !DashboardIsOpen() && Logged("stood down after a fault");
        clicks = clicks && pressed();
        Tap(F8);
        key = key && !DashboardIsOpen() && g_textCount == 0;
        panels = panels && PanelsStillDraw() && StatsRenderUniversalHookState() == 1;
    }
    Check("a_fault_closes_the_window_for_good", down && key);
    Check("after_a_fault_every_click_is_the_games", clicks);
    Check("after_a_fault_the_building_panels_go_on", panels);

    // While the game prints what lies under the window, its box or the pointer: its batch is closed,
    // and nobody has opened another. Frame() counts the same of every frame there is.
    bool batch = true;
    for (int barrier = 1; barrier <= 3; ++barrier)
    {
        Again();
        OpenIt();
        const DrawnText* row = Find(L"Office Of The Panel");
        if (row) PointAt(row->x + 5.0f, row->y + 5.0f);
        Frame();
        const bool box = g_barriers == 3;
        const int ends = g_endDraws, begun = g_begun;
        g_printFaultIn = barrier;
        Frame();
        const int extraEnd = g_endDraws - ends, begin = g_begun - begun;
        if (!box || DashboardState() != -1 || extraEnd != barrier || begin != barrier - 1 || g_printFaultIn)
        {
            batch = false;
            printf("  print %d: box %d state=%d extraEnd=%d begin=%d\n", barrier, box, DashboardState(), extraEnd, begin);
        }
        g_printFaultIn = 0;
        Away();
        Frame(2);
        batch = batch && g_endDraws - ends == extraEnd + 2 && PanelsStillDraw();
    }
    Check("a_batch_a_fault_left_closed_is_not_closed_again", batch && g_unharmed);

    // The left button is down on the window, and it is a fault that takes the window away.
    bool held = true;
    for (int kind = 0; kind < 3; ++kind)
    {
        Again();
        OpenIt();
        PointAt(960.0f, 500.0f);
        Frame();
        g_down[0] = true;
        if (kind) Frame(); // taken before, or on the very frame
        if (kind == 2) g_mouseFaults = true; else g_contextFaults = true;
        Frame();
        g_contextFaults = g_mouseFaults = false;
        bool quiet = DashboardState() == -1 && !g_seen.held && !g_seen.pressed;
        g_down[1] = true; // nothing new is taken
        Frame();
        quiet = quiet && Input()[0x302] && Input()[0x303];
        g_down[1] = false;
        for (int i = 0; i < 3; ++i) { quiet = quiet && !g_seen.held && !g_seen.pressed; Frame(); }
        g_down[0] = false;
        Frame();
        quiet = quiet && !g_seen.held && !g_seen.pressed;
        g_down[0] = true;
        Frame();
        const bool next = g_seen.held && g_seen.pressed;
        g_down[0] = false;
        Frame();
        if (!quiet || !next) { held = false; printf("  held %d: state=%d quiet %d, next_press=%d\n", kind, DashboardState(), quiet, next); }
    }
    Check("a_button_held_through_a_fault_is_never_a_click", held);

    // Another build: one byte is not the one that is known.
    Again();
    CloseIt();
    memcpy(g_image + DB_FRAME_CHECK, Dash::kFrameEnd, sizeof(Dash::kFrameEnd));
    At<void*>(g_image, DB_REFRESH_IAT) = (void*)FakeRefresh;
    bool refused = true;
    static const int kPlaces[] = { 0, 8, 13, 19, 21, 47 };
    for (int place : kPlaces)
    {
        g_image[DB_FRAME_CHECK + place] ^= 1;
        unsigned char before[48];
        memcpy(before, g_image + DB_FRAME_CHECK, 48);
        g_logCount = 0;
        Configure();
        refused = refused && !DashboardInstall() && DashboardState() == -1 && Logged("REFUSED at exe+0x34AD86") &&
                  memcmp(before, g_image + DB_FRAME_CHECK, 48) == 0 && At<void*>(g_image, DB_REFRESH_IAT) == (void*)FakeRefresh;
        g_image[DB_FRAME_CHECK + place] ^= 1;
    }
    Check("another_build_gets_no_window", refused);
    g_wanted.enabled = 0;
    Configure();
    const bool off = !DashboardInstall() && DashboardState() == 0 && memcmp(g_image + DB_FRAME_CHECK, Dash::kFrameEnd, 48) == 0 &&
                     At<void*>(g_image, DB_REFRESH_IAT) == (void*)FakeRefresh;
    g_wanted.enabled = 1;
    Check("switched_off_it_touches_nothing", off);

    // The input object is another one: a window to look at.
    g_otherEngine = true;
    Again();
    g_otherEngine = false;
    const bool told = DashboardState() == 1 && Logged("click swallow REFUSED") && At<void*>(g_image, DB_REFRESH_IAT) == (void*)FakeRefresh;
    bool walked = true;
    for (int tab = 0; tab < DASHBOARD_TABS; ++tab)
    {
        g_asyncDown = true; Frame(3); g_asyncDown = false; Frame();
        walked = walked && DashboardIsOpen() && Dash::g_tab == tab && Shown(L"Mouse clicks are off");
    }
    const bool passes = pressed() && DashboardIsOpen();
    g_asyncDown = true; Frame(); g_asyncDown = false; Frame();
    walked = walked && !DashboardIsOpen();
    g_atTheBack = true; g_asyncDown = true; Frame(); g_asyncDown = g_atTheBack = false; Frame();
    Check("without_the_mouse_the_key_walks_the_tabs", told && walked && passes && !DashboardIsOpen());
    // And the camera another one: rows are marked, nothing moves.
    g_image[DB_CAMERA_CHECK + 100] ^= 1;
    Again();
    g_image[DB_CAMERA_CHECK + 100] ^= 1;
    OpenIt();
    g_cameraCalls = 0;
    PressText(L"Office Of The Panel");
    Check("without_the_camera_nothing_moves", Logged("click_to_jump REFUSED") && g_cameraCalls == 0 && DashboardIsOpen());
    CloseIt();
    Again();
}

// Both threads at once, as fast as they can, and neither waits for the other.
volatile LONG g_hurry;
int g_hurriedKeys;
DWORD WINAPI Hurry(void*)
{
    const float x = Dash::g_x, y = Dash::g_y;
    for (int i = 0; i < 40000; ++i)
    {
        g_keys[F8] = i % 7 == 3;
        g_hurriedKeys += g_keys[F8];
        g_down[0] = i % 5 < 2;
        g_wheelTurn = i % 3 ? 0.0f : 120.0f;
        PointAt(x + 100.0f + (float)(i % 50), y + (i & 64 ? 20.0f : -60.0f)); // by the title, and beside it
        ReadDevices(Input());
    }
    g_keys[F8] = g_down[0] = false;
    g_wheelTurn = 0.0f;
    ReadDevices(Input());
    InterlockedExchange(&g_hurry, 0);
    return 0;
}
void TwoThreads()
{
    Again();
    OpenIt();
    CloseIt();
    OpenIt();
    CloseIt();
    char line[128];
    sprintf_s(line, "input active thread=%lu draw_thread=%lu", g_mainThread, GetCurrentThreadId());
    int active = 0, opened = 0, closed = 0;
    for (int i = 0; i < g_logCount; ++i)
    {
        active += strstr(g_logged[i], "input active") != NULL;
        opened += strstr(g_logged[i], "the key opened the window") != NULL;
        closed += strstr(g_logged[i], "the key closed the window") != NULL;
    }
    Check("the_log_says_once_that_the_input_arrives", g_mainThread != GetCurrentThreadId() && Logged(line) && active == 1 && opened == 1 && closed == 1);

    OpenIt();
    // Look runs the patched RefreshData on the game's main thread. Press and move before the
    // render thread starts; while it is drawing that movement, release farther on and move away.
    // A second read of the input object on the render thread would see *neither* correct position.
    const float x = Dash::g_x, y = Dash::g_y;
    const auto captured = [] { return !Look() && !Input()[0x300]; };
    PointAt(x + 200.0f, y + 20.0f);
    g_down[0] = true;
    bool quiet = captured();
    PointAt(x + 270.0f, y + 55.0f);
    quiet = captured() && quiet;
    g_duringFrame = [] {
        g_duringFrame = NULL;
        PointAt(g_mouseX + 33.0f, g_mouseY + 21.0f);
        g_down[0] = false;
        Look();
        Away();
        Look();
    };
    Draw();
    const bool moving = !g_duringFrame && Dash::g_dragging && Dash::g_x == x + 70.0f && Dash::g_y == y + 35.0f &&
                        PointerAt(x + 270.0f, y + 55.0f, 2);
    g_duringFrame = NULL;
    g_down[0] = false;
    Draw();
    Frame();
    const bool dropped = !Dash::g_dragging && Dash::g_x == x + 103.0f && Dash::g_y == y + 56.0f;
    Check("two_threads_drag_and_drop_at_the_sampled_position", g_mainThread != GetCurrentThreadId() && quiet && moving && dropped);

    // Even from the very edge beside the close button, in one turn of the render loop.
    const float edge = Dash::g_x + Dash::g_width - DB_PAD_X - 1.0f;
    PointAt(edge, Dash::g_y + 20.0f);
    g_down[0] = true;
    quiet = captured();
    PointAt(edge - 103.0f, Dash::g_y - 36.0f);
    quiet = captured() && quiet;
    g_down[0] = false;
    Look();
    Away();
    Look();
    Draw();
    Check("a_quick_drag_beside_the_cross_moves_the_window", quiet && dropped && DashboardIsOpen() && !Dash::g_dragging &&
          Dash::g_x == x && Dash::g_y == y);

    const int faults = g_faults;
    g_hurry = 1;
    HANDLE thread = CreateThread(NULL, 0, Hurry, NULL, 0, NULL);
    int frames = 0;
    for (const ULONGLONG until = GetTickCount64() + 60000; g_hurry && GetTickCount64() < until; ++frames) Draw();
    const bool ended = WaitForSingleObject(thread, 20000) == WAIT_OBJECT_0;
    CloseHandle(thread);
    Draw(); // what the last look has left for it
    // No press of the key is lost and none is counted twice.
    const bool all = ended && DashboardIsOpen() == (g_hurriedKeys % 2 == 0);
    if (!all || g_faults != faults) printf("  %d keys, %d frames: ended %d open %d faults %d\n", g_hurriedKeys, frames, ended, DashboardIsOpen(), g_faults - faults);
    Check("two_threads_at_once_lose_nothing", all && frames > 1 && g_faults == faults && DashboardState() == 1);
    Away();
    CloseIt();
}
void SystemMenus()
{
    static char sysPanel[16] = "\0system";
    static char otherPanel[16] = "\0build";
    void** const sidebar = (void**)(g_image + DB_GAME + DB_G_SIDEBAR);
    unsigned char* const menuActive = g_image + DB_MENU_ACTIVE;
    unsigned char* const inGame = g_image + DB_IN_GAME;

    // Non-system sidebar leaves an open dashboard alone.
    OpenIt();
    *sidebar = otherPanel;
    Frame();
    const bool otherStays = DashboardIsOpen();
    *sidebar = NULL;

    // Opening WRSR's System sidebar does not swallow clicks and closes on the next draw.
    PointAt(Dash::g_x + 40.0f, Dash::g_y + 40.0f);
    Frame();
    *sidebar = sysPanel;
    g_down[0] = true;
    const bool clickPassedSidebar = Look() == 1;
    g_down[0] = false;
    Look();
    Draw();
    const bool closedBySidebar = !DashboardIsOpen() && g_textCount == 0;
    *sidebar = NULL;
    Frame();
    const bool staysClosed = !DashboardIsOpen();

    // Fullscreen Save/Load menu stops swallowing clicks and closes even if FrameEndHook skips menu frames.
    OpenIt();
    PointAt(Dash::g_x + 40.0f, Dash::g_y + 40.0f);
    Frame();
    *menuActive = 1;
    g_down[0] = true;
    const bool clickPassedMenu = Look() == 1;
    g_down[0] = false;
    Look();
    *menuActive = 0;
    Frame();
    const bool closedAfterMenu = !DashboardIsOpen();

    // Leaving the loaded game closes an open dashboard on draw.
    OpenIt();
    *inGame = 0;
    Draw();
    const bool closedByLeave = !DashboardIsOpen();
    *inGame = 1;

    Away();
    CloseIt();
    Check("system_menu_closes_dashboard_without_swallowing_clicks",
          otherStays && clickPassedSidebar && closedBySidebar && staysClosed &&
          clickPassedMenu && closedAfterMenu && closedByLeave);
}
} // namespace

bool FakeTickets(void* building, DoJobTicketSnapshot* out) { return Ticketed(building, out); }

int main(int argc, char** argv)
{
    if (argc < 4) return 2;
    g_language = argv[2];
    if (argc > 4) fopen_s(&g_dump, argv[4], "wb");
    g_image = (unsigned char*)VirtualAlloc(NULL, 0xB00000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    static TsmHost host;
    host.apiVersion = TSM_API_VERSION;
    host.structSize = sizeof(host);
    host.exeModule = g_image;
    host.exeBase = g_image;
    host.exeSize = 0xB00000;
    host.engineModule = g_image;
    host.baseDir = argv[1];
    host.pluginDir = argv[3]; // private to this harness, also for INI writes
    host.log = Note;
    host.readablePtr = Readable4;
    host.faultFilter = CountFault;
    host.configString = ConfigString;
    host.allocNear = AllocNear;
    host.patchIat = FakePatchIat;
    g_plugin = g_laneHost = host;
    g_laneHost.baseDir = argv[3]; // the archives; the strings are read from argv[1]
    StatsRenderInit(&host, g_image, (void*)PrintOrTrap, NULL);
    StatsRenderSetSettledLoad(SettledLoad);

    static void* vtable[32];
    static void* texture[1] = { vtable };
    vtable[0x70 / 8] = (void*)FakeBind;
    At<void*>(g_image, P_RENDER_CONTEXT) = At<void*>(g_image, P_RENDER_STATE) = At<void*>(g_image, P_WHITE_TEXTURE) = texture;
    static void* fontTable[2];
    At<void*>(g_font[0], 0) = At<void*>(g_font[1], 0) = fontTable;
    At<void*>(g_image, P_PANEL_FONT) = g_font[0];
    At<void*>(g_image, P_AXIS_FONT) = g_font[1];
    LoadFont(argv[1]);
    Measure(true);
    InitCode();
    g_drawGraphSegment = FakeQuad;
    g_drawExpandControl = FakeExpand;
    g_printLeftNoArg = FakePrintNoArg;
    g_getMouseSolid = FakeMouse;
    g_mouseObject = Input();
    g_panelEndDraw = FakeEndDraw;
    g_printAllTexts = PrintOrFault;
    g_panelBeginDraw = FakeBeginDraw;
    g_panelSetClipping = FakeClip;
    g_basicTechnique = "Basic";
    g_tooltipTopLayer = g_interactionEnabled = g_tooltipEnabled = 1;
    g_statsRuntimeFeatures.fullChart = g_statsRuntimeFeatures.dateControls = g_statsRuntimeFeatures.dashboard =
        g_statsRuntimeFeatures.doJobTickets = 1;
    Screen(1920, 1080, 1.0f);

    PanelFamilyConfig config = {};
    for (int family = 0; family < PANEL_FAMILIES; ++family) config.enabled[family] = 1;
    config.buildingTypeDescOffset = 0x318; config.typeDescTypeOffset = 0x368; config.positionXOffset = 0x3A0;
    config.positionZOffset = 0x3A8; config.completionOffset = 0x604; config.factorOffset = 0xDDC;
    config.workersBeginOffset = 0xBC0; config.workersEndOffset = 0xBC8; config.workersNeededOffset = 0xA1C;
    config.consumptionRecipesOffset = 0x898; config.productionRecipesOffset = 0x8C8; config.recipeEntrySize = 16;
    PanelFamiliesInit(&g_laneHost, &config);

    g_wanted.enabled = 1;
    g_wanted.hotkey = VK_F8;
    g_wanted.maxRows = 12;
    g_wanted.defaultTab = 0;
    g_wanted.clickToJump = 1;
    g_wanted.buildingsBeginOffset = 0x11BB8;
    g_wanted.buildingsEndOffset = 0x11BC0;
    g_wanted.positionXOffset = 0x3A0;
    g_wanted.context = Context;
    g_lookNow = CreateEventA(NULL, FALSE, FALSE, NULL);
    g_lookDone = CreateEventA(NULL, FALSE, FALSE, NULL);
    CreateThread(NULL, 0, MainThread, NULL, 0, &g_mainThread);
    // Untouched first: the frame ends as it always did.
    Frame(2);
    const bool vanilla = g_unharmed && g_barriers == 0 && g_textCount == 0;
    Configure();
    const bool installed = DashboardInstall();
    Frame(2);
    Check("it_installs_where_the_frame_ends", vanilla && installed && DashboardState() == 1 && !DashboardIsOpen() && g_textCount == 0 &&
          Logged("overlay installed at exe+0x34AD86 hotkey_vk=0x77 key_code=0x42") && Logged("click_swallow=1 cursor_texts=1 click_to_jump=1"));
    if (strcmp(g_language, "en") == 0)
    {
        Alerts();
        AlertMuting();
        Trains();
        Tickets();
        Healthy();
        FactoryWaste();
        Trash();
        Context_();
        Recent();
        Cadence();
        Mouse();
        Keys();
        Pages();
        Dragging();
        LiveBuildings();
        Buildings();
        FactoryCache();
        ProductionTotals();
        Cost();
        Dossier();
        Layouts();
        RenderReadFaults();
        Faults();
        TwoThreads();
        SystemMenus();
    }
    else Layouts();
    if (strcmp(g_language, "en") == 0) Check("nobody_waits_forever", true); // Look() says so when somebody does
    Check("the_game_goes_on_as_it_was", g_unharmed);
    Check("the_games_panel_is_left_as_it_was", g_panelKept);
    if (g_dump) fclose(g_dump);
    printf("RESULT %s failures=%d\n", g_failures ? "fail" : "ok", g_failures);
    return g_failures ? 1 : 0;
}
