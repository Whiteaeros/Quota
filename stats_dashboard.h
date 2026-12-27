// Copyright (C) 2026 Kaleb Rounsevel
// SPDX-License-Identifier: GPL-3.0-or-later

// A window of the plugin's own over the whole republic: what is wrong now, how the vehicles run, what
// the plants make, and shops, stations and trash. It opens with a key, whatever else is open.
//
// It collects nothing. All of it is read, on the render thread, out of what the collectors have
// published, every 1.5 s while the window is open and not at all while it is closed. A factory's
// last days come from the reporter thread, which has every closed day in its hands anyway.
//
// Two places of the game are touched, both checked before:
//   * the EndDraw that closes the batch of everything on the screen but the game's own texts at the
//     cursor (0x34AD86), on the render thread. It is reached on every frame that has an interface, with
//     or without windows.
//   * the import of C3D_INPUT::RefreshData, on the game's main thread. After it has run, what was
//     pressed over this window is taken out of the game's input object, so nobody behind it hears of
//     it, and noted for the next frame. The game does the same when it has used a click
//     (GetMouseLeftPressAOff) or the Escape key (0x32C726).
// A fault in here closes the window until the next start and leaves everything else as it is.

#ifndef TESMIO_STATS_DASHBOARD_H
#define TESMIO_STATS_DASHBOARD_H

#include <stddef.h>

struct TsmHost;
struct StatsRenderDailyFrame;

enum
{
    DASHBOARD_TAB_ALERTS = 0,
    DASHBOARD_TAB_LOGISTICS,
    DASHBOARD_TAB_PRODUCTION,
    DASHBOARD_TAB_CIVIC,
    DASHBOARD_TAB_SETTINGS,
    DASHBOARD_TABS
};

struct DashboardContext
{
    long long loadState;
    int year; // -1 when the calendar could not be read
    int day;
    char folder[128];
};

// Percentages are whole numbers, as written in [dashboard]. Fuel is the one pair
// where lower is worse. The defaults also apply to older installations without keys.
struct DashboardLevels
{
    int warn, crit;
    int at(bool critical) const { return critical ? crit : warn; }
};

struct DashboardThresholds
{
    int factoryMinProductivityPct = 80;
    int workerMissingWarnPct = 25;
    int factoryShortMinDays = 2;
    DashboardLevels factoryShortPct = { 40, 75 };
    DashboardLevels fuelRunwayDays = { 5, 2 };
    DashboardLevels trashFullPct = { 20, 50 };
    DashboardLevels shopEmptyPct = { 15, 50 };
    DashboardLevels stationGaveUpPct = { 15, 40 };
    DashboardLevels stationGaveUpPeople = { 5, 20 };
    DashboardLevels doStockoutPct = { 15, 50 };
    DashboardLevels queuePeople = { 5, 10 };
    DashboardLevels queueCapacityPct = { 50, 150 };
    float parkedWarn = 0.05f;
    float parkedCrit = 1.0f;
    int parkedCritPct = 25;
};

struct DashboardConfig
{
    int enabled;
    int hotkey; // a Windows virtual key code
    int maxRows;
    int defaultTab;
    int clickToJump;
    int hideConstruction = 1;
    DashboardThresholds alerts;
    unsigned buildingsBeginOffset; // of the game object
    unsigned buildingsEndOffset;
    unsigned positionXOffset; // of a building; its y and z follow
    // Whose numbers may be shown. False while no republic is settled, also between a load and the
    // first tick after it.
    bool (*context)(DashboardContext* out);
};

void DashboardInit(const TsmHost* host, unsigned char* exeBase, const DashboardConfig* config);
bool DashboardInstall(void);
// 1 installed, 0 off or not yet, -1 refused or stood down after a fault.
int DashboardState(void);
bool DashboardIsOpen(void);

// Reporter thread: a factory's day, once it is closed and complete.
void DashboardNoteFactoryDay(long long loadState, int logicalId, int generation, const char* definition,
                             const StatsRenderDailyFrame* day);

// Render thread. Opens the window on `tab` (DASHBOARD_TAB_*) with that building's row in sight, or on
// what the drill-down has to say of it.
void DashboardOpenForBuilding(void* building, int tab);
// Live title for an assigned ticket endpoint, otherwise its translated building definition.
void DashboardJobLabel(const void* office, const char* definition, int x, int z, wchar_t (&out)[128]);
// More about one building than fits into a row, such as the jobs of a distribution office. Writes
// line `line` and returns how many there are, or -1 if it knows nothing of that building. Called on
// the render thread for the lines in sight, line 0 first. Line -1 only asks whether to show
// the Jobs button: no need to resolve names or format any text.
// Plain lines are accepted. Tickets are tab-separated: destination, cargo/trips, average tonnes,
// fill label, full/part, cycle days, raw fill ratio. A newline starts a hover-only explanation.
// Return -1 as well while the republic the building is of is not the one there is.
// For a ticket, return the displayed snapshot entry, borrowed until the next call.
struct DoJobTicket;
typedef int (*DashboardDrillDown)(void* building, int line, wchar_t* out, size_t capacity, const DoJobTicket** ticket);
void DashboardSetDrillDown(DashboardDrillDown source);

// Optional render-thread providers, registered before installation. Never keep the
// supplied buffer. A negative count means a snapshot was busy; retry next frame.
struct PanelEmptyTarget; // panel_families.h
struct FactoryWaterRow; // stats_render.h
struct DashboardWaterDay { int year, day; float flow, demand; }; // m3/day, not percentages
using DashboardTownLookup = bool (*)(const void*, wchar_t*, size_t);
using DashboardEmptyTargets = int (*)(int family, void*, PanelEmptyTarget*, int, int* sourcesHadStock);
using DashboardWaterConsumers = int (*)(FactoryWaterRow*, int);
using DashboardWaterHistory = int (*)(const FactoryWaterRow*, DashboardWaterDay*, int);
void DashboardSetTownLookup(DashboardTownLookup source);
void DashboardSetEmptyTargets(DashboardEmptyTargets source);
void DashboardSetWaterConsumers(DashboardWaterConsumers source, DashboardWaterHistory history = nullptr);

#endif
